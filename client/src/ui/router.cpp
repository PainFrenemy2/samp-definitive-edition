#include "ui/router.h"

#include "ui/chat.h"
#include "ui/classselect.h"
#include "ui/dialog.h"
#include "ui/editor.h"
#include "ui/keyboard.h"
#include "ui/menu.h"
#include "ui/overlay.h"
#include "ui/palette.h"
#include "ui/pointer.h"
#include "ui/scoreboard.h"
#include "ui/textdraws.h"

namespace sampde::router {

namespace {

// G gets the player in as a passenger, as in SA-MP (the client reads the key itself): the game must not see it, or
// it zooms its radar out.
bool passenger_key(const MSG& msg) {
    return (msg.message == WM_KEYDOWN || msg.message == WM_KEYUP) && msg.wParam == 'G';
}

}  // namespace

bool handle_message(const MSG& msg) {
    keyboard::note(msg);
    if (pointer::handle_message(msg) || menu::handle_message(msg) || palette::handle_message(msg)) return true;
    if (dialog::is_open()) {
        if (chat::handle_message(msg) || dialog::handle_message(msg)) return true;
    } else if (dialog::handle_message(msg)) {
        return true;  // a key released after the dialog closed
    }
    // The open player list takes what is typed, T too, unless the chat was opened first.
    const bool search = scoreboard::is_open() && !chat::typing();
    return (search ? scoreboard::handle_message(msg) || chat::handle_message(msg)
                   : chat::handle_message(msg) || scoreboard::handle_message(msg)) ||
           classselect::handle_message(msg) || editor::handle_message(msg) || textdraws::handle_message(msg) || passenger_key(msg);
}

bool wants_pointer() {
    return (dialog::wants_pointer() || palette::wants_pointer() || scoreboard::is_open() || chat::typing() ||
            textdraws::selecting() || editor::wants_pointer() || classselect::wants_pointer()) &&
           overlay::hud_visible();
}

}  // namespace sampde::router
