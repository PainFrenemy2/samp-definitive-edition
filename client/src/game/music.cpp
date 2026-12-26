#include "game/music.h"

#include <windows.h>

#include <cmath>
#include <string>

#include "audio.h"
#include "game/memory.h"
#include "game/offsets.h"
#include "game/ped.h"
#include "hooks.h"
#include "lang.h"
#include "log.h"
#include "net/messages.h"
#include "settings.h"
#include "sound/player.h"
#include "ui/chat.h"
#include "ui/nowplaying.h"
#include "ui/text.h"

namespace sampde::music {
namespace {

namespace msg = net::msg;

constexpr float kMostVolume = 10;  // of the game's setting

// Never taken down: when the game ends, Windows has ended the music's thread already, perhaps with the lock in its hand.
sound::Player& g_player = *new sound::Player;
msg::AudioStream g_wanted;  // without an address: nothing
bool g_playing = false;

// The setting of the game's menu, 0..1. Read every frame: the player moves it while the music plays.
float radio_volume() {
    static const bool known = hooks::check("the game's settings", &mem::at<uint8_t>(off::kFnGameSettings), off::kSigGameSettings);
    if (!known) return 1;
    const uintptr_t engine = mem::at<uintptr_t>(off::kGameEngine);
    const uintptr_t holder = engine ? mem::field<uintptr_t>(engine, off::kEngineSettings) : 0;
    const uintptr_t settings = holder ? mem::field<uintptr_t>(holder, off::kSettingsMade) : 0;
    const float volume = settings ? mem::field<float>(settings, off::kMusicVolume) : 0;
    return volume > 0 ? std::fmin(volume / kMostVolume, 1.0f) : 0;  // NaN too
}

// The game's own radio is silent meanwhile. SA-MP stops it every frame, as the vehicles start it again.
void stop_the_radio() {
    static const bool known = hooks::check("CAERadioTrackManager::StopRadio", &mem::at<uint8_t>(off::kFnRadioStop), off::kSigRadioStop);
    if (known && mem::at<int32_t>(off::kRadioState) <= 2)
        mem::fn<void(__fastcall*)(uintptr_t, uintptr_t, bool)>(off::kFnRadioStop)(mem::g_base + off::kRadio, 0, false);
}

bool in_front() {
    DWORD process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    return process == GetCurrentProcessId();
}

float away_from(const msg::Vec& place) {
    const uintptr_t me = ped::local();
    if (!me) return -1;
    const ped::Vec3 p = ped::position(me);
    return std::hypot(p.x - place.x, p.y - place.y, p.z - place.z);
}

// Titles come in the letters of the station: UTF-8, or the ones of the server's country.
std::string readable(const std::string& text) {
    if (text.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0) > 0) return text;
    return text::utf8_from_server(text);
}

void stop() {
    g_player.stop();
    g_playing = false;
    g_wanted = {};
    nowplaying::set({}, {});
}

}  // namespace

bool on_rpc(uint8_t id, net::BitStream in) {
    if (id == msg::kAudioStreamStop) {
        stop();
        return true;
    }
    if (id != msg::AudioStream::kId) return false;
    msg::AudioStream m;
    if (!m.read(in)) {
        SLOG("music: invalid audio stream request");
        return true;
    }
    stop();
    g_wanted = m;
    if (!m.url.empty()) audio::server_audio();
    SLOG("music: audio stream requested (spatial %d, radius %.1f, address %s)",
         m.around != 0, m.distance, m.url.empty() ? "empty" : "present");
    return true;
}

void reset() { stop(); }

void update(bool menu) {
    if (g_wanted.url.empty()) return;
    // samp.dll drops the music when the volume is 0. Here it waits: it begins once the player turns the volume up.
    const float radio = radio_volume();
    if (!g_playing) {
        if (radio <= 0) {
            static bool reported = false;
            if (!reported) SLOG("music: waiting for game music volume above zero"), reported = true;
            return;
        }
        g_playing = true;
        if (settings::get(settings::Key::MusicMessages))
            chat::say(lang::tr(lang::Id::say_music, {{"url", readable(g_wanted.url)}}));
        g_player.play(g_wanted.url);
    }
    g_player.volume(menu || !in_front() ? 0 : loudness(radio, g_wanted.around != 0, away_from(g_wanted.pos), g_wanted.distance));
    const sound::Player::State state = g_player.state();
    if (!state.on) {  // over, or nothing to play: the radio of the vehicles may be heard again
        stop();
        return;
    }
    if (!menu) stop_the_radio();
    nowplaying::set(readable(state.title), readable(state.station));
}

}  // namespace sampde::music
