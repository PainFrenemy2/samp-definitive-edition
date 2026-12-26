#pragma once

#include <string>

#include "net/sampversion.h"

namespace sampde {

struct Config {
    // [server]
    std::string host = "127.0.0.1";
    int port = 7777;
    std::string name = "Player";
    std::string password;
    int samp_release = net::kUsualRelease;  // of SA-MP 0.3.7, what the server is told: 1..5
    int text_code_page = 0;                 // of the server's texts; 0 = by itself, see servertext.h

    // [boot]
    bool skip_intro = true;       // stop the Rockstar intro movie as soon as it starts
    bool autostart = true;        // start a new game right after the legal screens, no main menu
    int autostart_fallback_ms = 20000;  // if the native auto-start never fires, start it ourselves (0 = off)
    // ms after the game's UI comes up before we start the game ourselves, which skips the
    // logo animation and the main menu; -1 = leave it to the game's own auto-start
    int fast_start_ms = 300;
    bool loading_screen = true;   // our loading screen instead of the logos and the black world load

    // [game]
    bool pause_on_focus_loss = false;  // the game's own behaviour; off, the server does not wait
    bool classic_heli_controls = true;
    int chat_font_size = 18;           // pixels at 1080p
    bool native_players = true;        // other players as the game's own player peds; off = script chars
    bool remove_buildings = true;      // RemoveBuildingForPlayer as SA-MP does it; off = the map stays whole
    std::string original_game;         // the folder of the original GTA San Andreas, for the LD_* sprites of text
                                       // draws; empty = where SA-MP's own client has it

    // [debug]
    bool debug_log = true;             // samp-de.debug.log: what the client does in detail, network figures

    // As SA-MP: the game goes online only when a launcher started it for a server (its launch ticket, or the
    // -samp-host= command line); started by itself (its exe, Steam) it is the plain game.
    bool online = false;
    std::string launched_by;  // "launcher", "command line", "ini"; empty: offline
};

// Reads <dir>\samp-de.ini, writing a default file first if there is none. The command line may override the
// server settings: -samp-name=, -samp-host=, -samp-port=, -samp-password=, -samp-version=. Without -samp-name= the second copy
// of the game on this PC (instance 2) plays as <name>_2, and so on.
// A launcher's ticket (%LOCALAPPDATA%\samp-de\launch.ini, [launch] time= host= port= name= password= version=, at most
// kTicketSeconds old) puts the game online with its server. It stays until the game joins (forget_launch_ticket):
// the Steam copy started by its exe first starts itself again through Steam, and that second process needs it too.
// Then it is deleted, so the next start of the game by itself is the plain game again. [boot] online=always in the
// ini: online whatever started it.
void load_config(const std::wstring& dir, int instance = 1);
const Config& config();

// The game is joining the server of its launch ticket: the ticket is used up. Nothing without a ticket.
void forget_launch_ticket();

// The world mod (Content\Paks\~mods\zzz_sampde_world_P.pak, see worldmod.h: SA-MP's script instead of the story's,
// SA-MP's population) is on only for a game started for a server: off, it is renamed to .pak.off, which the engine does not
// mount. Call before the engine mounts its paks (DllMain). win64: the folder of SanAndreas.exe.
void switch_world_mod(const std::wstring& win64, bool online);

// The folder of the client with its settings and logs, empty before load_config.
const std::wstring& data_dir();

}  // namespace sampde
