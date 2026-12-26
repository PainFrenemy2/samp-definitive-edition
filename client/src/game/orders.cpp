#include "game/orders.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <set>
#include <string>

#include "audio.h"
#include "game/acting.h"
#include "game/bounds.h"
#include "game/car.h"
#include "game/driveby.h"
#include "game/gravity.h"
#include "game/localplayer.h"
#include "game/memory.h"
#include "game/native.h"
#include "game/offsets.h"
#include "game/outdoors.h"
#include "game/ped.h"
#include "game/pillion.h"
#include "game/poses.h"
#include "game/remote.h"
#include "game/singleplayer.h"
#include "game/skins.h"
#include "game/walkstyle.h"
#include "game/worn.h"
#include "hooks.h"
#include "log.h"
#include "ui/textdraws.h"

namespace sampde::orders {
namespace {

using net::GameEvent;
namespace msg = net::msg;

constexpr ULONGLONG kGiveUpMs = 5000;  // a model or an animation file that does not load in this time
constexpr ULONGLONG kSpawnsWithinMs = 30000;
constexpr int32_t kDrunkVisible = 2000;  // SA-MP: below this the player walks straight
constexpr int kForever = 100000000;      // ms, for the tasks that take a time
// The numbers of PlayerPlaySound: below the first one of these pieces of ambience, then sounds, then lines of the story.
constexpr int32_t kFirstSound = 1000, kFirstRecording = 2000, kLastRecording = 45400;
constexpr int32_t kRecordingSlot = 1, kAwardTrackStop = 1098;  // the sound that ends every piece of ambience

// The orders are carried out as they came, and one that waits for a model or a file holds up those behind it. But not:
enum class Turn : uint8_t {
    InOrder,
    Place,     // where the player is, as the server counts on it: only a spawn comes first
    Interior,  // which stays the same at a spawn
    Spawn,     // nobody's turn before the player is there
    Sound,
};

struct Order {
    const char* what;
    std::function<bool(uintptr_t me, int32_t handle)> run;  // false: not yet, again in the next frame
    ULONGLONG since = 0;
    Turn turn = Turn::InOrder;
};

std::deque<Order> g_orders;
bool g_spawning = false;
int32_t g_drunk = 0;
int g_drunk_shown = 0;  // the game's drunkenness, 0..255
bounds::Bounds g_bounds;
acting::Doing g_doing;  // what the server has our player do, without what the game itself knows
int32_t g_stream = -1;  // the effect of kActionPiss
bool g_enter_held = false, g_fire_held = false;
enum class Recording : uint8_t { none, loads, plays } g_recording = Recording::none;

void order(const char* what, std::function<bool(uintptr_t, int32_t)> run, Turn turn = Turn::InOrder) {
    g_orders.push_back({what, std::move(run), 0, turn});
}

int32_t& money() { return mem::at<int32_t>(off::kPlayers + off::kPlayerInfoMoney); }

// Waits until a model is there: the first call asks for it.
struct Model {
    int id = -1;
    bool asked = false;
    bool ready() {
        if (id < 0) return true;
        if (!asked) {
            native::request_model(id);
            asked = true;
        }
        return native::model_loaded(id);
    }
    void done() const {
        if (id >= 0) native::release_model(id);
    }
};

bool is_ped_file(const std::string& name) { return _stricmp(name.c_str(), "PED") == 0; }

// False, and a line in the log once, for a file the game does not have: SA-MP knows a few more than the game.
bool animation_file_exists(const std::string& name) {
    if (native::animations_exist(name.c_str())) return true;
    static std::set<std::string> told;
    if (told.insert(name).second) SLOG("orders: the game has no animation file '%s'", name.c_str());
    return false;
}

// An animation file a ped needs: asked for once, ready when loaded.
struct AnimationFile {
    std::string name;
    bool asked = false;
    bool missing() const { return !animation_file_exists(name); }
    bool ready() {
        if (is_ped_file(name)) return true;
        if (!asked) {
            native::request_animations(name.c_str());
            asked = true;
        }
        return native::animations_loaded(name.c_str());
    }
};

// Files a server loads in advance (an animation "null" of each): one at a time and in the background, as a whole
// list at once makes the game stall, and the orders do not wait for them.
std::deque<std::string> g_preload;
std::set<std::string> g_preload_seen;  // upper case
std::string g_preloading;
ULONGLONG g_preload_at = 0;

void preload(const std::string& file) {
    std::string key = file;
    for (char& c : key) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (g_preload_seen.insert(key).second) g_preload.push_back(file);
}

void preload_step(ULONGLONG now) {
    if (!g_preloading.empty()) {
        if (!native::animations_loaded(g_preloading.c_str()) && now - g_preload_at < kGiveUpMs) return;
        g_preloading.clear();
    }
    while (!g_preload.empty()) {
        std::string next = std::move(g_preload.front());
        g_preload.pop_front();
        if (is_ped_file(next) || !animation_file_exists(next) || native::animations_loaded(next.c_str())) continue;
        native::request_animations(next.c_str());
        g_preloading = std::move(next);
        g_preload_at = now;
        return;
    }
}

// 1: done, 0: not yet, -1: it failed with an exception. The game goes on either way.
int run_guarded(Order& o, uintptr_t me, int32_t handle) {
    __try {
        return o.run(me, handle) ? 1 : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void play(int32_t handle, const char* file, const char* name, float delta, bool loop, bool lock_x, bool lock_y,
          bool freeze, int time) {
    // TASK_PLAY_ANIM_NON_INTERRUPTABLE: the animation name has room for 23 characters, the file for 15
    native::Command(0x0812)
        .i(handle)
        .s(name, 23)
        .s(file, 15)
        .f(delta)
        .i(loop)
        .i(lock_x)
        .i(lock_y)
        .i(freeze)
        .i(time)
        .run();
}

bool g_acts_aboard = false;  // the server gave us an animation while we sat in the vehicle or got into it
bool g_holds_pose = false;   // the last one stays at its end

bool gets_in(uintptr_t ped) {
    return ped::task_running(ped, off::kTaskEnterAsPassenger) || ped::task_running(ped, off::kTaskEnterAsDriver);
}

// Whatever a script had it play in a vehicle. True if there was something.
bool end_aboard(uintptr_t ped, int32_t handle) {
    const bool plays = ped::task_running(ped, off::kTaskNamedAnimation);
    if (plays) native::Command(0x0687).i(handle).run();  // clear_char_tasks: it sits
    return pillion::calm(ped) || plays;
}

// samp.dll ends every action the same way (0x30c0, 0x72c0). tasks: the game's own movements too, while it is on foot.
void end_actions(int32_t handle, bool tasks) {
    if (g_doing.phone) native::Command(0x0729).i(handle).i(0).run();  // task_use_mobile_phone
    if (g_stream >= 0) acting::stop_stream(g_stream);
    if (g_doing.thing) worn::hold(worn::kOwn, nullptr);
    g_doing = {};
    if (tasks) native::Command(0x0792).i(handle).run();  // clear_char_tasks_immediately: off with the jetpack too
}

void special_action(uint8_t action) {
    using namespace acting;
    const bool dance = action >= kActionDance1 && action <= kActionDance4;
    const char* file = dance ? "DANCING" : action == kActionPiss ? "PAULNMAC" : "PED";
    order("special action", [action, dance, file = AnimationFile{file}](uintptr_t me, int32_t handle) mutable {
        if (!file.missing() && !file.ready()) return false;
        const bool riding = ped::vehicle(me) != 0;
        static const char* const kDances[] = {"dnce_M_a", "dnce_M_b", "dnce_M_d", "dnce_M_e"};
        if (action == kActionNone) {
            const bool tasks = g_doing.dance || g_doing.piss || ped::task_running(me, off::kTaskJetpack) ||
                               ped::task_running(me, off::kTaskHandsUp);
            end_actions(handle, tasks && !riding);
        } else if (action == kActionPhoneAway) {
            if (g_doing.phone) native::Command(0x0729).i(handle).i(0).run();
            g_doing.phone = false;
        } else if (action == kActionCuffed || action == kActionCarrying) {
            (action == kActionCuffed ? g_doing.cuffed : g_doing.carrying) = true;
        } else if (riding) {
            return true;  // nothing of the rest goes on in a vehicle
        } else if (dance) {
            g_doing.dance = action;
            play(handle, "DANCING", kDances[action - kActionDance1], 4.1f, true, false, false, false, 0);
        } else if (action == kActionJetpack) {
            if (!ped::task_running(me, off::kTaskJetpack)) native::Command(0x07A7).i(handle).run();  // task_jetpack
        } else if (action == kActionHandsUp) {
            native::Command(0x05C4).i(handle).i(kForever).run();  // task_hands_up
        } else if (action == kActionPhone) {
            if (!g_doing.phone) native::Command(0x0729).i(handle).i(1).run();
            g_doing.phone = true;
        } else if (action == kActionPiss) {
            play(handle, "PAULNMAC", "Piss_loop", 4.0f, true, false, false, false, -1);
            if (!g_doing.piss) g_stream = start_stream(handle);
            g_doing.piss = true;
        } else if (const Thing* thing = thing_of(action)) {
            g_doing.thing = action;
            worn::hold(worn::kOwn, thing);
        } else {
            SLOG("orders: special action %d is not known", action);
        }
        return true;
    });
}

// The fire key with something in the hand: a pull at it, or a sip (samp.dll 0xa8540).
void taste(uintptr_t me) {
    const bool smokes = g_doing.thing == acting::kActionCigarette;
    order("taste", [smokes, file = AnimationFile{smokes ? "GANGS" : "BAR"}, woman = walkstyle::woman(me)](
                       uintptr_t, int32_t handle) mutable {
        if (file.missing() || !g_doing.thing) return true;
        if (!file.ready()) return false;
        if (smokes) play(handle, "GANGS", "smkcig_prtl", 700.0f, false, false, false, false, 2750);
        else play(handle, "BAR", woman ? "dnk_stndF_loop" : "dnk_stndM_loop", 4.0f, false, false, false, false, -1);
        if (!smokes && g_doing.thing != acting::kActionSprunk) g_drunk = std::min(g_drunk + 1250, 50000);
        return true;
    });
}

// Every frame: what ends an action and what it keeps the player from.
void carry_on(uintptr_t me, int32_t handle) {
    const remote::LocalInput input = remote::local_input();
    const uint16_t keys = input.off ? 0 : input.keys;
    const bool enter = (keys & 0x10) && !g_enter_held, fire = (keys & 0x4) && !g_fire_held;
    g_enter_held = (keys & 0x10) != 0;
    g_fire_held = (keys & 0x4) != 0;
    const bool riding = ped::vehicle(me) != 0;
    if (localplayer::dead()) g_doing.cuffed = false;
    if (riding || enter) {
        const bool hands_up = enter && ped::task_running(me, off::kTaskHandsUp);
        const bool moves = g_doing.dance || g_doing.piss || g_doing.thing || hands_up;
        if (g_stream >= 0) acting::stop_stream(g_stream);
        if (g_doing.thing) worn::hold(worn::kOwn, nullptr);
        g_doing.dance = g_doing.thing = 0;
        g_doing.piss = false;
        if (moves && !riding) native::Command(0x0792).i(handle).run();
    }
    poses::set_own(g_doing.cuffed ? poses::Pose::cuffed : g_doing.carrying ? poses::Pose::carrying : poses::Pose::none);
    remote::hold_back(g_doing.carrying ? 0x8 | 0x20 | 0x2 : g_doing.cuffed ? 0x8 : 0);
    if (riding) return;
    const bool tastes = g_doing.thing && fire && !ped::task_running(me, off::kTaskNamedAnimation) && ped::standing(me);
    if (g_doing.cuffed || g_doing.carrying || tastes) {
        const int bare = ped::weapon_in_slot(me, 0).type;
        if (ped::weapon(me) != bare) native::Command(0x01B9).i(handle).i(bare).run();  // set_current_char_weapon
    }
    if (tastes) taste(me);
}

// The drunk level shows from 2000 on, the stronger the higher.
void show_drunkenness() {
    const int want = g_drunk < kDrunkVisible ? 0 : std::min(255, 20 + (g_drunk - kDrunkVisible) / 50);
    if (std::abs(want - g_drunk_shown) < 5 && (want == 0) == (g_drunk_shown == 0)) return;
    g_drunk_shown = want;
    native::Command(0x052C).i(0).i(want).run();  // set_player_drunkenness
}

// SetPlayerWorldBounds: back in, and the speed turned around, like SA-MP.
// Rooms lie anywhere: the bounds are for the world outside (samp.dll 0x3dc0, 0x3e20). On foot the weapon goes away, as
// who aims would walk through them.
void keep_in_bounds(uintptr_t me, int32_t handle) {
    if (mem::at<int32_t>(off::kCurrentArea) != 0) return;
    const uintptr_t c = ped::vehicle(me);
    if (c && car::sitting(c, 0) != me) return;  // the driver does it
    ped::Vec3 p = c ? car::position(c) : ped::position(me);
    ped::Vec3 v = c ? car::speed(c) : ped::speed(me);
    if (!bounds::push_back(g_bounds, p, v)) return;
    if (c) {
        car::set_position(c, p);
        car::set_speed(c, v);
    } else {
        ped::set_position(me, p);
        ped::set_speed(me, v);
        if (ped::weapon(me) != 0) native::Command(0x01B9).i(handle).i(0).run();  // set_current_char_weapon
    }
    textdraws::game_text(5, 1000, "Stay within the ~r~world boundries");  // SA-MP's own words
}

// The game makes a new body with the animations of one who stands. What the old one was doing waits for the end of its
// own animation then, which never comes: SA-MP's player froze when it crouched or did what the server had it do, and
// stood in its seat. So that ends first, and who sits gets its seat back.
void change_skin(uintptr_t me, int32_t handle, int skin) {
    const uintptr_t c = ped::vehicle(me);
    const int seat = c ? car::seat_of(c, me) : -1;
    if (seat >= 0) {
        driveby::sit_back(me);
        car::take_out(me, ped::position(me));
    } else if (ped::ducking(me) || ped::task_in(me, off::kAttackTask) >= 0 || gets_in(me) ||
               ped::task_running(me, off::kTaskNamedAnimation)) {
        native::Command(0x0792).i(handle).run();  // clear_char_tasks_immediately
    }
    native::Command(0x09C7).i(0).i(skin).run();  // change_player_model
    if (seat >= 0 && !car::put(me, c, seat)) SLOG("orders: seat %d is not there for the new skin", seat);
}

void one_off(int32_t sound, float x, float y, float z) { native::Command(0x018C).f(x).f(y).f(z).i(sound).run(); }

// PlayerPlaySound as samp.dll has it from R2 on (R5 0xa22c0). At 0, 0, 0 the game plays a sound without a place: right in
// the player's ears.
void sound_at(int32_t sound, const msg::Vec& at) {
    order("sound", [sound, at](uintptr_t, int32_t) {
        if (sound > 1) audio::server_plays();
        if (sound <= 0) {  // the end of whatever goes on
            if (g_recording != Recording::none) native::Command(0x040D).i(kRecordingSlot).run();  // clear_mission_audio
            g_recording = Recording::none;
            one_off(kAwardTrackStop, 0, 0, 0);
            outdoors::hear(true);
        } else if (sound == 1) {
            outdoors::hear(false);
        } else if (sound < kFirstSound) {
            mem::at<int32_t>(off::kAmbienceTrack) = sound;
        } else if (sound < kFirstRecording) {
            one_off(sound, at.x, at.y, at.z);
        } else if (sound <= kLastRecording) {
            native::Command(0x040D).i(kRecordingSlot).run();
            native::Command(0x03CF).i(kRecordingSlot).i(sound).run();                       // load_mission_audio
            native::Command(0x03D7).i(kRecordingSlot).f(at.x).f(at.y).f(at.z).run();  // set_mission_audio_position
            g_recording = Recording::loads;
        }
        return true;
    }, Turn::Sound);
}

}  // namespace

void reset() {
    g_orders.clear();
    g_preload.clear();
    g_preload_seen.clear();
    g_preloading.clear();
    g_drunk = 0;
    g_bounds = {};
    g_doing = {};
    g_stream = -1;
    g_acts_aboard = g_holds_pose = false;
    g_recording = Recording::none;
    outdoors::hear(true);
}

bool on_event(const GameEvent& e) {
    using K = GameEvent::Kind;
    switch (e.kind) {
    case K::SetHealth: {
        const float health = e.f[0];
        order("health", [health](uintptr_t me, int32_t handle) {
            if (localplayer::dead()) return true;  // it was for the life that is over
            localplayer::life_set_by_server();
            if (health > 0.0f) ped::set_health(me, health);
            else native::Command(0x0223).i(handle).i(0).run();  // set_char_health 0: the game's own death
            return true;
        });
        return true;
    }
    case K::SetArmour: {
        const float armour = std::max(0.0f, e.f[0]);
        order("armour", [armour](uintptr_t me, int32_t) {
            localplayer::life_set_by_server();
            ped::set_armour(me, armour);
            return true;
        });
        return true;
    }
    case K::Controllable: {
        const int on = e.i[0] != 0;
        order("controllable", [on](uintptr_t me, int32_t handle) {
            native::Command(0x01B4).i(0).i(on).run();           // set_player_control
            native::Command(0x04D7).i(handle).i(1 - on).run();  // freeze_char_position
            // SA-MP puts the player down where it stands, and that ends getting into a vehicle. Servers keep players
            // out of vehicles this way: a lock on a bike means nothing to the game.
            if (on && !ped::vehicle(me)) ped::teleport(me, ped::position(me));
            return true;
        });
        return true;
    }
    case K::SetSkin: {
        Model model{skins::shown(e.i[0])};  // a skin without a body here would crash the game
        if (model.id < 0) {
            SLOG("orders: skin %d does not exist here", e.i[0]);
            return true;
        }
        order("skin", [model](uintptr_t me, int32_t handle) mutable {
            if (!model.ready()) return false;
            change_skin(me, handle, model.id);
            model.done();
            return true;
        });
        return true;
    }
    case K::SetInterior: {
        const int area = e.i[0];
        order("interior", [area](uintptr_t, int32_t handle) {
            native::Command(0x04BB).i(area).run();               // select_interior: what is drawn
            native::Command(0x0860).i(handle).i(area).run();     // link_char_to_interior
            return true;
        }, Turn::Interior);
        return true;
    }
    case K::GiveWeapon: {
        const int weapon = e.i[0], ammo = e.i[1];
        Model model{native::weapon_model(weapon)};
        if (weapon <= 0 || weapon > 46 || (model.id < 0 && weapon != 0)) return true;
        order("weapon", [weapon, ammo, model](uintptr_t me, int32_t handle) mutable {
            if (!model.ready()) return false;
            native::Command(0x01B2).i(handle).i(weapon).i(ammo).run();  // give_weapon_to_char
            if (!ped::vehicle(me)) native::Command(0x01B9).i(handle).i(weapon).run();  // and in hand, like SA-MP
            model.done();
            return true;
        });
        return true;
    }
    case K::ResetWeapons:
        order("no weapons", [](uintptr_t, int32_t handle) {
            native::Command(0x048F).i(handle).run();  // remove_all_char_weapons
            return true;
        });
        return true;
    case K::GiveMoney: {
        const int32_t amount = e.i[0];
        order("money", [amount](uintptr_t, int32_t) {
            native::Command(0x0109).i(0).i(amount).run();  // add_score
            return true;
        });
        return true;
    }
    case K::ResetMoney:
        order("no money", [](uintptr_t, int32_t) {
            native::Command(0x0109).i(0).i(-money()).run();
            return true;
        });
        return true;
    default:
        return false;
    }
}

bool on_rpc(uint8_t id, net::BitStream in) {
    switch (id) {
    case msg::ArmedWeapon::kId: {
        msg::ArmedWeapon m;
        if (!m.read(in)) return true;
        const int weapon = static_cast<int>(m.weapon);
        order("armed weapon", [weapon](uintptr_t me, int32_t handle) {
            if (weapon == 0 || ped::has_weapon(me, weapon)) native::Command(0x01B9).i(handle).i(weapon).run();
            return true;
        });
        return true;
    }
    case msg::Ammo::kId: {
        msg::Ammo m;
        if (!m.read(in)) return true;
        const int weapon = m.weapon, ammo = m.ammo;
        order("ammo", [weapon, ammo](uintptr_t me, int32_t handle) {
            if (ped::has_weapon(me, weapon)) native::Command(0x017B).i(handle).i(weapon).i(ammo).run();  // set_char_ammo
            return true;
        });
        return true;
    }
    case msg::SpecialAction::kId: {
        msg::SpecialAction m;
        if (m.read(in)) special_action(m.action);
        return true;
    }
    case msg::PlayerSpeed::kId: {
        msg::PlayerSpeed m;
        if (!m.read(in)) return true;
        const ped::Vec3 v{m.speed.x, m.speed.y, m.speed.z};
        order("speed", [v](uintptr_t me, int32_t) {
            if (!ped::vehicle(me)) ped::set_speed(me, v);
            return true;
        });
        return true;
    }
    case msg::DrunkLevel::kId: {
        msg::DrunkLevel m;
        if (m.read(in)) g_drunk = std::max(0, m.level);
        return true;
    }
    case msg::WantedLevel::kId: {
        msg::WantedLevel m;
        if (!m.read(in)) return true;
        singleplayer::show_stars(std::min<int>(m.level, 6));
        return true;
    }
    case msg::PosFindZ::kId: {
        msg::PosFindZ m;
        if (!m.read(in)) return true;
        const msg::Vec p = m.pos;
        order("on the ground", [p](uintptr_t, int32_t) {
            native::Command(0x04E4).f(p.x).f(p.y).run();  // request_collision
            localplayer::put_on_ground({p.x, p.y, p.z});
            return true;
        }, Turn::Place);
        return true;
    }
    case msg::FightingStyle::kId:
        return false;  // with a player id: online.cpp knows whose ped it is
    case msg::WorldBounds::kId: {
        msg::WorldBounds m;
        if (!m.read(in)) return true;
        g_bounds = {m.max_x, m.min_x, m.max_y, m.min_y};
        return true;
    }
    case msg::Widescreen::kId: {
        msg::Widescreen m;
        if (!m.read(in)) return true;
        const int on = m.on != 0;
        order("widescreen", [on](uintptr_t, int32_t) {
            native::Command(0x02A3).i(on).run();  // switch_widescreen
            return true;
        });
        return true;
    }
    case msg::PlaySound::kId: {
        msg::PlaySound m;
        if (m.read(in)) {
            if (m.sound > 1) audio::server_audio();
            sound_at(static_cast<int32_t>(m.sound), m.pos);
        }
        return true;
    }
    case msg::Explosion::kId: {
        msg::Explosion m;
        if (!m.read(in)) return true;
        const msg::Explosion x = m;
        order("explosion", [x](uintptr_t, int32_t) {
            // add_explosion_variable_shake: samp.dll shakes the camera by the radius the server gives
            native::Command(0x0948).f(x.pos.x).f(x.pos.y).f(x.pos.z).i(static_cast<int32_t>(x.type)).f(x.radius).run();
            return true;
        });
        return true;
    }
    case msg::Gravity::kId: {
        msg::Gravity m;
        if (m.read(in)) gravity::set(m.gravity);
        return true;
    }
    case msg::VirtualWorld::kId:  // the server's own business: it sends what there is in it
        return true;
    default:
        return false;
    }
}

void run(bool in_world, bool spawning) {
    g_spawning = spawning;
    const uintptr_t me = ped::local();
    if (g_drunk > 0) --g_drunk;
    for (auto it = g_orders.begin(); it != g_orders.end();) {
        if (it->turn != Turn::Sound) { ++it; continue; }
        if (run_guarded(*it, me, -1) < 0) SLOG("orders: %s failed with an exception, dropped", it->what);
        it = g_orders.erase(it);
    }
    if (!me) return;
    const int32_t handle = ped::handle_of(me);
    if (handle < 0) return;
    carry_on(me, handle);
    const ULONGLONG now = GetTickCount64();
    while (!g_orders.empty()) {
        Order& o = g_orders.front();
        if (!o.since) o.since = now;
        const int result = run_guarded(o, me, handle);
        if (result < 0) {
            SLOG("orders: %s failed with an exception, dropped", o.what);
        } else if (result == 0) {
            if (now - o.since < (o.turn == Turn::Spawn ? kSpawnsWithinMs : kGiveUpMs)) break;  // the ones behind it wait
            SLOG("orders: gave up on: %s", o.what);
        }
        g_orders.pop_front();
    }
    bool spawns_first = false;
    for (auto it = g_orders.begin(); it != g_orders.end();) {
        spawns_first |= it->turn == Turn::Spawn;
        if (it->turn != Turn::Interior && (it->turn != Turn::Place || spawns_first)) {
            ++it;
            continue;
        }
        if (run_guarded(*it, me, handle) < 0) SLOG("orders: %s failed with an exception, dropped", it->what);
        it = g_orders.erase(it);
    }
    preload_step(now);
    show_drunkenness();
    if (g_recording == Recording::loads && native::Command(0x03D0).i(kRecordingSlot).run()) {  // has_mission_audio_loaded
        native::Command(0x03D1).i(kRecordingSlot).run();                                        // play_mission_audio
        g_recording = Recording::plays;
    }
    if (in_world && me && bounds::any(g_bounds)) keep_in_bounds(me, handle);
    if (g_acts_aboard && me && !ped::vehicle(me) && !gets_in(me)) g_acts_aboard = false;
}

int32_t drunk_level() { return g_drunk; }

acting::Doing doing() { return g_doing; }

void animate(int32_t handle, const msg::ActorAnimation& a) {
    if (_stricmp(a.name.c_str(), "null") == 0) {  // only to load the file in advance
        preload(a.file);
        return;
    }
    order("animation", [handle, a, file = AnimationFile{a.file}](uintptr_t, int32_t) mutable {
        const uintptr_t ped = ped::from_handle(handle);
        if (!ped || file.missing()) return true;  // gone meanwhile, or nothing to play
        if (!file.ready()) return false;
        const bool own = ped == ped::local(), aboard = ped::vehicle(ped) != 0;
        if (own) g_acts_aboard = aboard || gets_in(ped);
        if (own) g_holds_pose = a.freeze && !a.loop;
        // open.mp's ClearAnimations for somebody in a vehicle is this one: whatever plays is to end.
        if (aboard && _stricmp(a.file.c_str(), "PED") == 0 && _stricmp(a.name.c_str(), "CAR_SIT") == 0) {
            end_aboard(ped, handle);
            return true;
        }
        play(handle, a.file.c_str(), a.name.c_str(), a.delta, a.loop, a.lock_x, a.lock_y, a.freeze,
             static_cast<int>(a.time));
        return true;
    });
}

namespace {

// An animation that stays at its end is no task any more, so there is nothing to clear: SA-MP's player kept the pose
// until it walked. Servers know to play a short movement of the arms then, which takes its place.
void let_go_of_pose() {
    g_holds_pose = false;
    order("no pose", [file = AnimationFile{"CARRY"}](uintptr_t me, int32_t handle) mutable {
        if (file.missing() || ped::vehicle(me)) return true;
        if (!file.ready()) return false;
        play(handle, "CARRY", "crry_prtial", 4.0f, false, false, false, false, 0);
        return true;
    });
}

}  // namespace

void stop_animation(int32_t handle) {
    order("no animation", [handle](uintptr_t, int32_t) {
        const uintptr_t ped = ped::from_handle(handle);
        if (!ped) return true;
        if (!ped::vehicle(ped)) {
            // samp.dll puts everybody on the place they stand at (R5 0x18580), which ends at once whatever they do: getting
            // into a vehicle, climbing, the jetpack. For the others their packets say what they do next, so what does not
            // hold them ends as it would by itself.
            if (ped == ped::local()) ped::teleport(ped, ped::position(ped));
            else native::Command(gets_in(ped) ? 0x0792 : 0x0687).i(handle).run();  // clear_char_tasks(_immediately)
            if (ped == ped::local() && g_holds_pose) let_go_of_pose();
            return true;
        }
        // It throws SA-MP's player out of the vehicle, on the spot. Servers make use of that (RemovePlayerFromVehicle with
        // force is this), but mostly they only mean the animation it plays or was given in there: then it stays seated.
        const bool acted = end_aboard(ped, handle) || g_acts_aboard;
        if (ped != ped::local()) return true;
        g_acts_aboard = false;
        if (!acted && !ped::task_running(ped, off::kTaskLeaveVehicle)) car::take_out(ped, ped::position(ped));
        return true;
    });
}

void set_fighting_style(int32_t handle, int style) {
    order("fighting style", [handle, style](uintptr_t, int32_t) {
        if (ped::from_handle(handle)) native::Command(0x07FE).i(handle).i(style).i(6).run();  // give_fighting_style
        return true;
    });
}

// samp.dll 0.3.7-R1: everybody is the best driver, pilot and rider there is (0x9c1c0), and starts with 999 for every
// weapon (0x98630), which is two pistols at once. A new game has 0 for all of it: planes tremble, bikes throw one off.
// And two of the three cities are closed in it: the menu's map takes no mark in Las Venturas and San Fierro.
void start_stats() {
    order("the stats to start with", [](uintptr_t, int32_t) {
        native::Command(0x0629).i(181).i(4).run();  // set_int_stat: all cities open
        for (const int stat : {160, 223, 229, 230})  // driving, flying, bikes, bicycles
            native::Command(0x0629).i(stat).i(1000).run();  // set_int_stat
        for (int stat = 69; stat <= 79; ++stat) native::Command(0x062A).i(stat).f(999.0f).run();
        return true;
    });
}

void set_skill(int skill, int level) {
    if (skill < 0 || skill > 10) return;
    const int stat = 69 + skill;
    const float value = static_cast<float>(std::clamp(level, 0, 999));
    order("skill", [stat, value](uintptr_t, int32_t) {
        native::Command(0x062A).i(stat).f(value).run();  // set_float_stat: the weapon skills are floats
        return true;
    });
}

void play_sound(int sound) {
    order("sound", [sound](uintptr_t me, int32_t) {
        const ped::Vec3 p = ped::position(me);
        one_off(sound, p.x, p.y, p.z);
        return true;
    });
}

void menu_sound(int sound) {
    using SoundFn = void(__fastcall*)(uintptr_t audio, int event, float louder, float speed);
    static const bool there = hooks::check("CAEFrontendAudioEntity::AddAudioEvent", &mem::at<uint8_t>(off::kFnFrontendSound), off::kSigFrontendSound);
    if (there) mem::fn<SoundFn>(off::kFnFrontendSound)(mem::g_base + off::kFrontendAudio, sound, 0, 1);
}

void hold_still() {
    order("class selection", [](uintptr_t me, int32_t handle) {
        native::Command(0x01B4).i(0).i(0).run();       // set_player_control
        native::Command(0x04D7).i(handle).i(1).run();  // freeze_char_position
        native::Command(0x0826).i(0).run();            // display_hud
        native::Command(0x0581).i(0).run();            // display_radar
        ped::set_health(me, 100.0f);
        return true;
    });
}

void stand_at(float x, float y, float z) {
    order("place", [x, y, z](uintptr_t, int32_t) {
        native::Command(0x04E4).f(x).f(y).run();  // request_collision
        localplayer::put_at({x, y, z});
        return true;
    }, Turn::Place);
}

void turn_to(float degrees) {
    order("heading", [degrees](uintptr_t, int32_t handle) {
        native::Command(0x0173).i(handle).f(degrees).run();  // set_char_heading
        return true;
    }, Turn::Place);
}

void zone_names(bool on) {
    order("zone names", [on](uintptr_t, int32_t) {
        native::Command(0x09BA).i(on).run();  // display_zone_names
        return true;
    });
}

void show_class(int skin) {
    order("class", [model = Model{skins::shown(skin)}](uintptr_t, int32_t handle) mutable {
        if (!model.ready()) return false;
        if (model.id >= 0) native::Command(0x09C7).i(0).i(model.id).run();  // change_player_model
        model.done();
        native::Command(0x048F).i(handle).run();       // remove_all_char_weapons
        native::Command(0x0337).i(handle).i(1).run();  // set_char_visible
        return true;
    });
}

void spawn(const net::SpawnInfo& s) {
    order("spawn", [](uintptr_t, int32_t handle) {
        if (g_spawning) return false;
        end_actions(handle, false);
        native::Command(0x048F).i(handle).run();  // remove_all_char_weapons
        return true;
    }, Turn::Spawn);
    for (int i = 2; i >= 0; --i) {  // in SA-MP's order: the last one ends up in hand
        GameEvent e;
        e.kind = GameEvent::Kind::GiveWeapon;
        e.i[0] = static_cast<int32_t>(s.weapons[i]);
        e.i[1] = static_cast<int32_t>(s.ammo[i]);
        if (e.i[0] > 0 && e.i[0] <= 46) on_event(e);
    }
}

void kill(int32_t handle) {
    order("death", [handle](uintptr_t, int32_t) {
        const uintptr_t ped = ped::from_handle(handle);
        if (ped && ped::health(ped) > 0.0f) native::Command(0x0223).i(handle).i(0).run();
        return true;
    });
}

}  // namespace sampde::orders
