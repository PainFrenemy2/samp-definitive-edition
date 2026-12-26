#pragma once

// The game stays silent behind the loading screen: its menu sounds and the world it builds are not heard before
// the picture is shown. Works on the game's own audio session in Windows, so nothing of the game is touched. The music a
// server plays is heard all the time.
namespace sampde::audio {

void install();       // once, at start
void in_the_world();  // the player is in the world: the game may be heard a moment later
void server_audio();   // a server sound or stream must be audible even before the first spawn
void server_plays();  // the server has the game play a sound (its login, its menus): it is heard from now on

}  // namespace sampde::audio
