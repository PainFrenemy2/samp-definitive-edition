#include "audio.h"

#include <windows.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <endpointvolume.h>
#include <set>
#include <string>
#include <thread>

#include "hooks.h"
#include "log.h"
#include "sound/player.h"
#include "ui/loading.h"
#include "ui/overlay.h"

namespace sampde::audio {
namespace {

std::atomic<bool> g_in_world{false}, g_server_audio{false}, g_server_plays{false};

// While the game loads every buffer of sound it hands to Windows is marked silent (AUDCLNT_BUFFERFLAGS_SILENT): none of
// it is heard, whichever session or device it plays on. A mute of its sessions was not enough, the spray can of the
// game's loading came through it.
std::atomic<bool> g_silent{false};
std::atomic<uint32_t> g_silenced{0};
using ReleaseBufferFn = HRESULT(STDMETHODCALLTYPE*)(IAudioRenderClient*, UINT32, DWORD);
ReleaseBufferFn o_release_buffer = nullptr;

HRESULT STDMETHODCALLTYPE hk_release_buffer(IAudioRenderClient* self, UINT32 frames, DWORD flags) {
    if (frames && g_silent.load(std::memory_order_relaxed) && !sound::is_music()) {
        flags |= AUDCLNT_BUFFERFLAGS_SILENT;
        g_silenced.fetch_add(1, std::memory_order_relaxed);
    }
    return o_release_buffer(self, frames, flags);
}

template <typename T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (p) p->Release();
    }
    T* operator->() const { return p; }
};

// The render client of Windows every shared stream writes through (XAudio2's of the game too), its ReleaseBuffer: taken
// from a stream of ours on the default device, which never starts.
bool hook_streams() {
    if (!hooks::init()) return false;
    Com<IMMDeviceEnumerator> devices;
    Com<IMMDevice> device;
    Com<IAudioClient> client;
    Com<IAudioRenderClient> render;
    WAVEFORMATEX* format = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices.p))) ||
        FAILED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device.p)) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client.p))) ||
        FAILED(client->GetMixFormat(&format)))
        return false;
    const HRESULT made = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, format, nullptr);
    CoTaskMemFree(format);
    if (FAILED(made) || FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render.p))))
        return false;
    void* release = (*reinterpret_cast<void***>(render.p))[4];  // after IUnknown's three and GetBuffer
    return hooks::attach("audio: IAudioRenderClient::ReleaseBuffer", release, "", reinterpret_cast<void*>(&hk_release_buffer),
                         reinterpret_cast<void**>(&o_release_buffer));
}

// The name of a program, for the log.
std::string program(DWORD pid) {
    std::string name = "pid " + std::to_string(pid);
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            const wchar_t* base = wcsrchr(path, L'\\');
            name = log::utf8(base ? base + 1 : path);
        }
        CloseHandle(h);
    }
    return name;
}

// The highest peaks, 0..1: of this process's sessions, and of another program's with the loudest.
struct Heard {
    float mine = 0, other = 0;
    DWORD other_pid = 0;
};

// Mutes or unmutes this process on every output device: the game plays on the default one, which the player may
// change meanwhile. The default session (made now when the game has none yet) and every other session of this
// process: a stream opened with a session of its own is not in the default one. Returns how many sessions took it.
// `on` -1 changes nothing. `heard`: what sounds, for the log.
int set_mute(int on, Heard* heard = nullptr) {
    Com<IMMDeviceEnumerator> devices;
    Com<IMMDeviceCollection> all;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices.p))) ||
        FAILED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all.p)))
        return 0;
    const DWORD me = GetCurrentProcessId();
    UINT count = 0;
    all->GetCount(&count);
    int done = 0;
    for (UINT i = 0; i < count; ++i) {
        Com<IMMDevice> device;
        Com<IAudioSessionManager2> sessions;
        if (FAILED(all->Item(i, &device.p)) ||
            FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&sessions.p))))
            continue;
        {
            Com<ISimpleAudioVolume> volume;
            if (on >= 0 && SUCCEEDED(sessions->GetSimpleAudioVolume(nullptr, FALSE, &volume.p)) &&
                SUCCEEDED(volume->SetMute(on, nullptr)))
                ++done;
        }
        Com<IAudioSessionEnumerator> list;
        int n = 0;
        if (FAILED(sessions->GetSessionEnumerator(&list.p)) || FAILED(list->GetCount(&n))) continue;
        for (int k = 0; k < n; ++k) {
            Com<IAudioSessionControl> control;
            Com<IAudioSessionControl2> control2;
            Com<ISimpleAudioVolume> volume;
            DWORD pid = 0;
            if (FAILED(list->GetSession(k, &control.p)) ||
                FAILED(control->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&control2.p))) ||
                FAILED(control2->GetProcessId(&pid)))
                continue;
            Com<IAudioMeterInformation> meter;
            float peak = 0;
            if (heard && SUCCEEDED(control->QueryInterface(__uuidof(IAudioMeterInformation), reinterpret_cast<void**>(&meter.p))) &&
                FAILED(meter->GetPeakValue(&peak)))
                peak = 0;
            if (pid != me) {
                if (heard && peak > heard->other) {
                    heard->other = peak;
                    heard->other_pid = pid;
                }
                continue;
            }
            if (heard && peak > heard->mine) heard->mine = peak;
            if (on >= 0 && SUCCEEDED(control->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&volume.p))) &&
                SUCCEEDED(volume->SetMute(on, nullptr)))
                ++done;
        }
    }
    return done;
}

void run() {
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    g_silent = !g_server_audio.load();
    const bool hooked = hook_streams();
    std::set<DWORD> others;  // other programs heard meanwhile, in the log once
    // From the start of the process, before the logos of the game make their sounds, until the loading screen is
    // gone. Again and again: the game opens its sound late, and on a device of its choice. Should the overlay never
    // draw, there is no loading screen either.
    bool told = false, covered = false;
    int last = 0, sounds = 0;
    bool sounding = false;
    ULONGLONG shown = 0, in_world = 0;
    const ULONGLONG start = GetTickCount64();
    // When the game plays something, from the peaks of its sessions: what the player hears, or would hear.
    auto listen = [&](float loudest, ULONGLONG now, bool muted) {
        if (!sounding && loudest > 0.05f && sounds < 40) {
            ++sounds;
            SLOG("audio: a sound at %.1f s, peak %.2f%s", (now - start) / 1000.0, loudest, muted ? " (silenced)" : "");
        }
        sounding = loudest > 0.02f;
    };
    while (true) {
        if (g_server_audio.load()) break;
        const ULONGLONG now = GetTickCount64();
        const bool covering = loading::covering();
        covered = covered || covering;
        if (covered && !covering && !shown) shown = now;
        if (g_in_world && !in_world) in_world = now;
        // Until the player is in the world, 1.5 s more: the spray can of the game's loading was still heard after
        // the picture of ours went. 90 s at most after it (a long login).
        if (in_world && now - in_world > 1500) break;
        if (g_server_plays && covered && !covering) break;
        if (shown && now - shown > 90000) break;
        if (!covered && now - start > 20000) break;                       // no loading screen came
        if (covered && !overlay::active() && now - start > 30000) break;  // nothing draws
        Heard heard;
        // Without the hook the old way: a mute of the sessions.
        const int sessions = set_mute(hooked ? -1 : 1, &heard);
        listen(heard.mine, now, true);
        if (heard.other > 0.05f && others.size() < 8 && others.insert(heard.other_pid).second)
            SLOG("audio: %s sounds too, %.1f s in, peak %.2f", program(heard.other_pid).c_str(), (now - start) / 1000.0,
                 heard.other);
        if (!told && hooked) SLOG("audio: the game is silent while it loads (its buffers)");
        if (!told && !hooked && sessions) SLOG("audio: the game is silent while it loads (%d sessions)", sessions);
        if (told && !hooked && sessions != last) SLOG("audio: %d sessions silent now, %.1f s in", sessions, (now - start) / 1000.0);
        told = told || hooked || sessions;
        last = sessions;
        Sleep(covered ? 100 : 40);
    }
    g_silent = false;
    // A mute left behind would stay with the game: Windows keeps it. An older version's too.
    for (int i = 0; i < 3; ++i) {
        set_mute(0);
        Sleep(400);
    }
    SLOG("audio: the game is heard, %.1f s in, %u of its buffers were silent", (GetTickCount64() - start) / 1000.0,
         g_silenced.load());
    // What plays in the next half minute, for the log.
    const ULONGLONG heard = GetTickCount64();
    while (GetTickCount64() - heard < 30000 && sounds < 40) {
        Heard now;
        set_mute(-1, &now);
        listen(now.mine, GetTickCount64(), false);
        Sleep(100);
    }
    if (com) CoUninitialize();
}

}  // namespace

void install() { std::thread(run).detach(); }

void in_the_world() { g_in_world = true; }
void server_audio() {
    g_server_audio = true;
    g_silent = false;
}

void server_plays() {
    if (g_server_plays) return;
    if (loading::covering()) return;
    g_server_plays = true;
    g_silent = false;  // at once, not when the thread looks next
}

}  // namespace sampde::audio
