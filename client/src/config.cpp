#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <ctime>
#include <string>

#include "log.h"
#include "settings.h"

namespace sampde {
namespace {

Config g_config;
std::wstring g_dir;

const char kDefaultIni[] =
    "; samp-de client settings\r\n"
    "\r\n"
    "[server]\r\n"
    "host=127.0.0.1\r\n"
    "port=7777\r\n"
    "name=Player\r\n"
    "password=\r\n"
    "; the release of SA-MP 0.3.7 the server is told, R1 to R5: some servers let only a newer one in\r\n"
    "client_version=R2\r\n"
    "; code page of the server's texts: 0 = by itself (1251, on a Thai Windows 874), or its number: 1250, 1252, 1254,\r\n"
    "; 65001 for UTF-8 ...\r\n"
    "text_code_page=0\r\n"
    "\r\n"
    "[boot]\r\n"
    "; 1 = stop the Rockstar intro movie right away\r\n"
    "skip_intro=1\r\n"
    "; 1 = go straight into the game, no main menu\r\n"
    "autostart=1\r\n"
    "; ms to wait for the game's own auto-start before forcing it (0 = never force)\r\n"
    "autostart_fallback_ms=20000\r\n"
    "; ms after the game UI appears before starting the game ourselves: skips the logo\r\n"
    "; animation and the main menu (-1 = wait for the game's own auto-start)\r\n"
    "fast_start_ms=300\r\n"
    "; 1 = show the SA-MP style loading screen until the world is ready\r\n"
    "loading_screen=1\r\n"
    "; launcher = online only when the launcher starts the game for a server (as SA-MP), the game\r\n"
    "; started by itself is the plain game; always = online whatever starts it\r\n"
    "online=launcher\r\n"
    "\r\n"
    "[game]\r\n"
    "; 1 = open the pause menu when the window loses focus, like the original game\r\n"
    "pause_on_focus_loss=0\r\n"
    "; 1 = keyboard helicopter controls, 0 = game's own controls\r\n"
    "classic_heli_controls=1\r\n"
    "; chat text size in pixels at 1080p\r\n"
    "chat_font_size=18\r\n"
    "; 1 = other players move with the game's own player controls, 0 = the older simple way\r\n"
    "native_players=1\r\n"
    "; 1 = the buildings a server removes go, as in SA-MP; 0 = the map stays whole\r\n"
    "remove_buildings=1\r\n"
    "; folder of the original GTA San Andreas, for text draw pictures (LD_*) this game lacks;\r\n"
    "; empty = where SA-MP has it, without one the client draws simple shapes\r\n"
    "original_game=\r\n"
    "\r\n"
    "[ui]\r\n"
    "; the client's language: auto = that of the game, or the name of a file in samp-de-lang (en, ru, uk ...)\r\n"
    "language=auto\r\n"
    "\r\n"
    "[debug]\r\n"
    "; 1 = samp-de.debug.log: packets, commands and network figures in detail\r\n"
    "log=1\r\n";

std::string read_string(const wchar_t* path, const wchar_t* section, const wchar_t* key, const std::string& def) {
    wchar_t buf[256];
    const std::wstring wdef(def.begin(), def.end());
    GetPrivateProfileStringW(section, key, wdef.c_str(), buf, 256, path);
    return log::utf8(buf);
}

int read_int(const wchar_t* path, const wchar_t* section, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(section, key, def, path));
}

// The release of SA-MP in a setting; `otherwise` when there is none, or no such release.
int release_in(const std::string& text, int otherwise, const char* where) {
    if (text.empty()) return otherwise;
    if (const int release = net::release_of(text)) return release;
    SLOG("config: no SA-MP 0.3.7 '%s' (%s), it stays %s", text.c_str(), where, net::version_name(otherwise).c_str());
    return otherwise;
}

// The value of "-key=value" on the command line, "" when it is not there. A value with spaces goes in quotes.
std::wstring command_line_value(const wchar_t* key) {
    const std::wstring line = GetCommandLineW();
    const std::wstring wanted = std::wstring(L"-") + key + L"=";
    size_t at = 0;
    while ((at = line.find(wanted, at)) != std::wstring::npos) {
        if (at == 0 || iswspace(line[at - 1]) || line[at - 1] == L'"') break;
        at += wanted.size();
    }
    if (at == std::wstring::npos) return {};
    size_t begin = at + wanted.size(), end;
    if (begin < line.size() && line[begin] == L'"') {
        end = line.find(L'"', ++begin);
    } else {
        end = begin;
        while (end < line.size() && !iswspace(line[end]) && line[end] != L'"') ++end;
    }
    return line.substr(begin, end == std::wstring::npos ? std::wstring::npos : end - begin);
}

// The game may start through Steam and the Rockstar Games Launcher first, which may ask to sign in.
constexpr long long kTicketSeconds = 600;
std::wstring g_ticket;  // the launch ticket of this start, deleted once the game joins its server

std::wstring ticket_path() {
    wchar_t local[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return std::wstring(local) + L"\\samp-de\\launch.ini";
}

// The launcher's ticket. False: none, or too old (then it is deleted).
bool take_ticket(Config& c) {
    const std::wstring path = ticket_path();
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    const wchar_t* p = path.c_str();
    const std::string host = read_string(p, L"launch", L"host", "");
    wchar_t when[32] = {};
    GetPrivateProfileStringW(L"launch", L"time", L"0", when, 32, p);
    const long long time = _wtoi64(when);
    Config got = c;
    got.port = read_int(p, L"launch", L"port", 7777);
    got.name = read_string(p, L"launch", L"name", c.name);
    got.password = read_string(p, L"launch", L"password", "");
    got.samp_release = release_in(read_string(p, L"launch", L"version", ""), c.samp_release, "the launcher");
    const long long age = static_cast<long long>(std::time(nullptr)) - time;
    if (host.empty() || age < -60 || age > kTicketSeconds) {
        DeleteFileW(p);  // the next start of the game by itself is the plain game
        SLOG("config: a launch ticket %lld s old%s, not taken", age, host.empty() ? " without a server" : "");
        return false;
    }
    g_ticket = path;
    got.host = host;
    c = got;
    return true;
}

}  // namespace

void switch_world_mod(const std::wstring& win64, bool online) {
    const std::wstring on = win64 + L"\\..\\..\\Content\\Paks\\~mods\\zzz_sampde_world_P.pak", off = on + L".off";
    const bool has_on = GetFileAttributesW(on.c_str()) != INVALID_FILE_ATTRIBUTES;
    const bool has_off = GetFileAttributesW(off.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!has_on && !has_off) {
        SLOG("mods: no world mod in ~mods");
        return;
    }
    if (online) {
        if (has_on) {
            if (has_off) DeleteFileW(off.c_str());  // the .pak is the newer one: an install writes .pak
            SLOG("mods: the world mod is on");
        } else if (MoveFileExW(off.c_str(), on.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            SLOG("mods: the world mod is on again (SA-MP's script)");
        } else {
            SLOG("mods: the world mod could not be turned on (error %lu)", GetLastError());
        }
    } else if (has_on) {
        if (MoveFileExW(on.c_str(), off.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            SLOG("mods: the world mod is off: the game's own script");
        } else {
            SLOG("mods: the world mod could not be turned off (error %lu): SA-MP's script stays", GetLastError());
        }
    }
}

void forget_launch_ticket() {
    if (g_ticket.empty()) return;
    DeleteFileW(g_ticket.c_str());
    g_ticket.clear();
}

void load_config(const std::wstring& dir, int instance) {
    const std::wstring path = dir + L"\\samp-de.ini";
    g_dir = dir;

    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(f, kDefaultIni, sizeof(kDefaultIni) - 1, &written, nullptr);
            CloseHandle(f);
            SLOG("config: wrote default %s", log::utf8(path.c_str()).c_str());
        }
    }

    const wchar_t* p = path.c_str();
    Config& c = g_config;
    c.host = read_string(p, L"server", L"host", c.host);
    c.port = read_int(p, L"server", L"port", c.port);
    c.name = read_string(p, L"server", L"name", c.name);
    c.password = read_string(p, L"server", L"password", c.password);
    c.samp_release = release_in(read_string(p, L"server", L"client_version", ""), c.samp_release, "samp-de.ini");
    c.text_code_page = read_int(p, L"server", L"text_code_page", c.text_code_page);
    if (c.text_code_page && (c.text_code_page < 0 || !IsValidCodePage(static_cast<UINT>(c.text_code_page)))) {
        SLOG("config: this Windows has no code page %d for the server's texts", c.text_code_page);
        c.text_code_page = 0;
    }
    c.skip_intro = read_int(p, L"boot", L"skip_intro", c.skip_intro) != 0;
    c.autostart = read_int(p, L"boot", L"autostart", c.autostart) != 0;
    c.autostart_fallback_ms = read_int(p, L"boot", L"autostart_fallback_ms", c.autostart_fallback_ms);
    c.fast_start_ms = read_int(p, L"boot", L"fast_start_ms", c.fast_start_ms);
    c.loading_screen = read_int(p, L"boot", L"loading_screen", c.loading_screen) != 0;
    c.pause_on_focus_loss = read_int(p, L"game", L"pause_on_focus_loss", c.pause_on_focus_loss) != 0;
    c.classic_heli_controls = read_int(p, L"game", L"classic_heli_controls", c.classic_heli_controls) != 0;
    c.chat_font_size = std::clamp(read_int(p, L"game", L"chat_font_size", c.chat_font_size), 8, 60);
    c.native_players = read_int(p, L"game", L"native_players", c.native_players) != 0;
    c.remove_buildings = read_int(p, L"game", L"remove_buildings", c.remove_buildings) != 0;
    c.original_game = read_string(p, L"game", L"original_game", c.original_game);
    c.debug_log = read_int(p, L"debug", L"log", c.debug_log) != 0;

    settings::load(path);

    const bool always = read_string(p, L"boot", L"online", "launcher") == "always";
    if (take_ticket(c)) {
        c.online = true;
        c.launched_by = "launcher";
    } else if (!command_line_value(L"samp-host").empty()) {
        c.online = true;
        c.launched_by = "command line";
    } else if (always) {
        c.online = true;
        c.launched_by = "ini";
    }

    if (const std::wstring v = command_line_value(L"samp-host"); !v.empty()) c.host = log::utf8(v.c_str());
    if (const std::wstring v = command_line_value(L"samp-port"); !v.empty()) c.port = _wtoi(v.c_str());
    if (const std::wstring v = command_line_value(L"samp-password"); !v.empty()) c.password = log::utf8(v.c_str());
    if (const std::wstring v = command_line_value(L"samp-version"); !v.empty())
        c.samp_release = release_in(log::utf8(v.c_str()), c.samp_release, "the command line");
    if (const std::wstring v = command_line_value(L"samp-name"); !v.empty()) {
        c.name = log::utf8(v.c_str());
    } else if (instance > 1) {
        // SA-MP takes names of up to 20 characters.
        const std::string tail = "_" + std::to_string(instance);
        c.name = c.name.substr(0, 20 - tail.size()) + tail;
    }

    SLOG("config: server=%s:%d name=%s skip_intro=%d autostart=%d fallback_ms=%d fast_start_ms=%d", c.host.c_str(),
         c.port, c.name.c_str(), c.skip_intro, c.autostart, c.autostart_fallback_ms, c.fast_start_ms);
    SLOG("config: %s", c.online ? ("online, started by the " + c.launched_by).c_str() : "offline: the plain game");
    if (c.online) SLOG("config: SA-MP %s for the server, code page %d", net::version_name(c.samp_release).c_str(), c.text_code_page);
}

const Config& config() { return g_config; }

const std::wstring& data_dir() { return g_dir; }

}  // namespace sampde
