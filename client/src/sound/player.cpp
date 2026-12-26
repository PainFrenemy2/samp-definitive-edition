#include "sound/player.h"

#include <windows.h>
#include <xaudio2.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

#include "log.h"
#include "sound/decode.h"
#include "sound/download.h"

namespace sampde::sound {
namespace {

constexpr int kPieceMs = 200;
constexpr UINT32 kMostPieces = 10;
constexpr UINT32 kFirstPieces = 2;
constexpr size_t kMostList = 64 * 1024;

// The game's own engine is the same code of Windows in the end, so the callers of a buffer do not tell the two apart. The
// thread does: an engine makes its pass and hands the result to Windows on one.
thread_local bool t_pass = false;

struct Passes : IXAudio2EngineCallback {
    void STDMETHODCALLTYPE OnProcessingPassStart() override { t_pass = true; }
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT) override {}
} g_passes;

HMODULE xaudio() {  // Windows 10 has 2.9, 8 had 2.8; both speak alike. The game has one of its own (XAudio2_9redist)
    static const HMODULE dll = [] {
        for (const wchar_t* name : {L"XAudio2_9.dll", L"XAudio2_8.dll"}) {
            if (const HMODULE h = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) return h;
        }
        return HMODULE{};
    }();
    return dll;
}

}  // namespace

struct Player::Music : Sink {
    struct Piece {
        std::vector<int16_t> samples;
        std::string title;  // from here on
    };

    std::string url;
    std::atomic<bool> stopped{false}, over{false}, heard{false};

    mutable std::mutex mutex;  // of all below
    std::string title, station;
    float volume = 0;
    IXAudio2* engine = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
    std::deque<Piece> pieces;  // handed over, the first of them may have been played

    // The thread of the music alone.
    Piece next;
    size_t wanted = 0;  // samples in a piece
    int channels = 0;
    bool running = false;

    ~Music() override { close(); }

    void close() {
        std::lock_guard<std::mutex> lock(mutex);
        if (voice) voice->DestroyVoice();
        voice = nullptr;
        if (engine) engine->Release();  // its other voice goes with it
        engine = nullptr;
        pieces.clear();
    }

    // How many pieces wait or play; those behind them are done with. Under the mutex.
    UINT32 ahead() {
        if (!voice) return 0;
        XAUDIO2_VOICE_STATE now = {};
        voice->GetState(&now, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        while (pieces.size() > now.BuffersQueued) pieces.pop_front();
        if (!pieces.empty() && !pieces.front().title.empty()) title = std::move(pieces.front().title), pieces.front().title.clear();
        return now.BuffersQueued;
    }

    UINT32 waiting() {
        std::lock_guard<std::mutex> lock(mutex);
        return ahead();
    }

    bool format(int rate, int count) override {
        if (voice) {  // another kind of sound in the same stream: the rest of the old one first
            hand_over();
            while (waiting() && !stopped) Sleep(20);
            close();
            running = false;
        }
        using Create = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
        const Create create = xaudio() ? reinterpret_cast<Create>(GetProcAddress(xaudio(), "XAudio2Create")) : nullptr;
        std::lock_guard<std::mutex> lock(mutex);
        IXAudio2MasteringVoice* master = nullptr;
        if (!create || FAILED(create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR)) || FAILED(engine->CreateMasteringVoice(&master))) {
            SLOG("music: no sound device");
            return false;
        }
        engine->RegisterForCallbacks(&g_passes);
        WAVEFORMATEX f = {};
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = static_cast<WORD>(count);
        f.nSamplesPerSec = static_cast<DWORD>(rate);
        f.wBitsPerSample = 16;
        f.nBlockAlign = static_cast<WORD>(count * 2);
        f.nAvgBytesPerSec = f.nSamplesPerSec * f.nBlockAlign;
        if (FAILED(engine->CreateSourceVoice(&voice, &f, 0, 2.0f))) {
            voice = nullptr;
            SLOG("music: %d Hz with %d channels are refused", rate, count);
            return false;
        }
        const HRESULT volume_result = voice->SetVolume(volume);
        if (FAILED(volume_result)) SLOG("music: initial volume failed (%#lx)", volume_result);
        channels = count;
        wanted = static_cast<size_t>(rate * kPieceMs / 1000 * count);
        SLOG("music: %d Hz, %d channels", rate, count);
        return !stopped;
    }

    bool write(const int16_t* samples, size_t frames) override {
        next.samples.insert(next.samples.end(), samples, samples + frames * static_cast<size_t>(channels));
        return next.samples.size() < wanted ? !stopped : hand_over();
    }

    bool hand_over() {
        while (waiting() >= kMostPieces && !stopped) Sleep(20);
        std::lock_guard<std::mutex> lock(mutex);
        if (stopped || !voice) return false;
        if (next.samples.empty()) return true;
        if (running && !ahead()) {  // it ran dry
            voice->Stop();
            running = false;
        }
        pieces.push_back(std::move(next));
        next = Piece();
        next.samples.reserve(wanted * 5 / 4);
        XAUDIO2_BUFFER b = {};
        b.AudioBytes = static_cast<UINT32>(pieces.back().samples.size() * 2);
        b.pAudioData = reinterpret_cast<const BYTE*>(pieces.back().samples.data());  // stays there, whatever the queue does
        if (FAILED(voice->SubmitSourceBuffer(&b))) {
            pieces.pop_back();
            return false;
        }
        if (!running && ahead() >= kFirstPieces) start();
        return true;
    }

    void start() {
        voice->Start();
        running = true;
        heard = true;
    }

    void play_out() {
        hand_over();
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (voice && !running && !stopped) start();
        }
        while (waiting() && !stopped) Sleep(20);
    }

    void run() {
        Download from(stopped);
        std::string at = url;
        for (int lists = 0; lists < 3 && !stopped; ++lists) {
            if (!from.open(at)) {
                SLOG("music: it cannot be loaded: %s", from.error().c_str());
                return;
            }
            const Answer& answer = from.answer();
            const std::string type(answer.line("content-type"));
            if (is_playlist(at, type)) {
                std::string text;
                uint8_t part[4096];
                while (text.size() < kMostList) {
                    const size_t n = from.read(part, sizeof(part));
                    if (!n) break;
                    text.append(reinterpret_cast<const char*>(part), n);
                }
                at = resolve(from.address(), first_of_playlist(text));
                if (at.empty()) {
                    SLOG("music: a list without an address");
                    return;
                }
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                station = std::string(answer.line("icy-name"));
            }
            const Titled titled = [this](const std::string& t) { next.title = t; };
            Read read = [&from](uint8_t* to, size_t most) { return from.read(to, most); };
            const int every = atoi(std::string(answer.line("icy-metaint")).c_str());
            if (every > 0) read = IcyFilter(read, static_cast<size_t>(every), titled);
            const Result result = decode(read, *this, titled);
            if (result == Result::Unknown) SLOG("music: no sound known here (%s)", type.c_str());
            if (result == Result::Ended) play_out();
            return;
        }
    }

    void run_and_close() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            run();
        } catch (const std::exception& e) {
            SLOG("music: %s", e.what());
        }
        close();
        CoUninitialize();
    }

    // Bytes of a stranger go through the decoders: whatever they do ends this music, not the game.
    static void guarded(Music* m) {
        __try {
            m->run_and_close();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            SLOG("music: it failed with an exception");
        }
        m->over = true;
    }
};

bool is_music() {
    const bool was = t_pass;
    t_pass = false;  // the thread may be Windows' own and serve another engine next
    return was;
}

Player::Player() = default;

Player::~Player() { stop(); }

void Player::play(const std::string& url) {
    stop();
    music_ = std::make_shared<Music>();
    music_->url = url;
    music_->volume = volume_;
    std::thread([m = music_] { Music::guarded(m.get()); }).detach();
}

void Player::stop() {
    if (!music_) return;
    music_->stopped = true;
    if (std::unique_lock<std::mutex> lock(music_->mutex); music_->voice) music_->voice->Stop();  // silent now, its thread ends when the net lets it
    music_.reset();
}

void Player::volume(float v) {
    if (v == volume_) return;
    volume_ = v;
    if (!music_) return;
    std::lock_guard<std::mutex> lock(music_->mutex);
    music_->volume = v;
    if (music_->voice) {
        const HRESULT result = music_->voice->SetVolume(v);
        if (FAILED(result)) SLOG("music: volume %.3f failed (%#lx)", v, result);
    }
}

Player::State Player::state() const {
    State s;
    if (!music_) return s;
    s.on = !music_->over;
    s.heard = music_->heard;
    std::lock_guard<std::mutex> lock(music_->mutex);
    music_->ahead();
    s.title = music_->title;
    s.station = music_->station;
    return s;
}

}  // namespace sampde::sound
