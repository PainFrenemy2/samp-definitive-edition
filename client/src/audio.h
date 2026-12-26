#pragma once

// The game stays silent behind the loading screen: its menu sounds and the world it builds are not heard before
// the picture is shown. Works on the game's own audio session in Windows, so nothing of the game is touched.
namespace sampde::audio {

void install();       // once, at start
void in_the_world();  // the player is in the world: the game may be heard a moment later
void server_audio();   // a server sound or stream must be audible even before the first spawn

}  // namespace sampde::audio
