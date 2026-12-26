#include "game/remote.h"

#include "debuglog.h"
#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

#include "game/aboard.h"
#include "game/airborne.h"
#include "game/car.h"
#include "game/crouch.h"
#include "game/crowd.h"
#include "game/enginesound.h"
#include "game/fists.h"
#include "game/follow.h"
#include "game/footing.h"
#include "game/frozen.h"
#include "game/heads.h"
#include "game/legs.h"
#include "game/rotor.h"
#include "game/memory.h"
#include "game/native.h"
#include "game/offsets.h"
#include "game/ped.h"
#include "game/pillion.h"
#include "game/pilot.h"
#include "game/skins.h"
#include "game/surfing.h"
#include "game/vehicles.h"
#include "hooks.h"
#include "input.h"
#include "log.h"
#include "net/animations.h"
#include "net/clock.h"

namespace sampde::remote {

using mem::at;
using mem::field;
using ped::Vec3;

// SA-MP key bits (on foot).
constexpr uint16_t kKeyCrouch = 0x2;
constexpr uint16_t kKeyFire = 0x4;
constexpr uint16_t kKeySprint = 0x8;
constexpr uint16_t kKeyEnterExit = 0x10;  // in a vehicle too
constexpr uint16_t kKeyJump = 0x20;
constexpr uint16_t kKeyAim = 0x80;
constexpr uint16_t kKeyWalk = 0x400;
constexpr uint8_t kActionDuck = 1;  // SPECIAL_ACTION_DUCK
constexpr uint8_t kActionJetpack = 2;
// The same in a vehicle.
constexpr uint16_t kCarAction = 0x1;  // a bicycle hops, an aircraft fires its gun
constexpr uint16_t kCarHorn = 0x2;
constexpr uint16_t kCarFire = 0x4;
constexpr uint16_t kCarAccelerate = 0x8;
constexpr uint16_t kCarBrake = 0x20;
constexpr uint16_t kCarLookRight = 0x40;
constexpr uint16_t kCarHandbrake = 0x80;
constexpr uint16_t kCarLookLeft = 0x100;

struct Input {
    uint16_t keys = 0;
    uint16_t pressed = 0;     // keys that went down since the last frame
    int16_t left_right = 0, up_down = 0;

    void set(uint16_t now, uint16_t& previous, int16_t lr, int16_t ud) {
        keys = now;
        pressed = static_cast<uint16_t>(now & ~previous);
        previous = now;
        left_right = std::clamp<int16_t>(lr, -128, 128);
        up_down = std::clamp<int16_t>(ud, -128, 128);
    }
};

struct Player {
    uintptr_t ped = 0;
    int32_t handle = -1;
    int skin = 0;
    net::FootSync last;       // in a vehicle: only the position, health, armour and weapon are kept up
    net::CarSync car;         // as a driver
    uint64_t received_us = 0;
    follow::Track track;      // its way on foot
    bool stops = false;       // it has let go of the keys that move it
    airborne::Flight flight;  // its jumps and falls
    Frozen frozen;            // by its server: its keys are no steps
    aboard::Stand stand;      // on something that moves,
    bool says = false;        // its packets tell when it does,
    int carried = 0;          // and with that it goes in this frame, see carried()
    bool have_sync = false;
    bool riding = false;      // the last packet came from inside a vehicle
    uint16_t out_keys = 0;    // the keys of one who leans out of it
    bool out = false;         // it does
    bool busy = false;        // see set_busy
    bool placed = false;      // it has been put at a synced position once
    bool on_foot = true;      // this frame we move it
    bool dead = false;        // see kill: the game plays its death, the sync does not move it any more
    bool broken = false;      // the game failed on its ped: it is left alone and made again
    uint16_t prev_keys = 0, prev_car_keys = 0;
    Input walk;               // this frame's input on foot, empty in a vehicle
    Input drive;              // and at the wheel, or on foot with a jetpack
    net::AimSync aim;
    bool aimed = false;       // `aim` has come
    float skills[off::kWeaponSkillCount];
    poses::Pose pose = poses::Pose::none;
    follow::Gaze gaze;        // `aim` made even, for as long as it aims
    gunvoice::Gun gun;
    legs::Key sprint;
    alignas(16) uint8_t data[off::kPlayerDataSize] = {};  // its CPlayerPedData, the ped points here
    uint32_t looked_at = 0;   // when its head was told where, see heads.h
};

namespace {

constexpr double kTickUs = follow::kTickUs;  // the game counts speed per 1/50 s
constexpr uint64_t kInputStaleUs = 200000;  // no control frames for so long: the game is paused
constexpr uint64_t kStaleUs = 3000000;    // without a packet for so long it stands still
constexpr float kPull = 0.1f;             // part of the position error the speed makes up for, per tick
constexpr float kSlower = 0.9f;           // so much of its speed is left at most from packet to packet while it stops
constexpr float kSnapXY = 2.0f;           // beyond this it is put there instead
constexpr float kSnapZ = 1.0f;
constexpr float kSnapZFalls = 4.0f;       // who falls is soon so far below one who comes a moment later
constexpr float kFarAway = 30.0f;
constexpr float kFalls = -0.15f;          // whatever its owner is told to do, there is no ground under those feet
constexpr float kCameraReach = 10.0f;     // a camera that follows its player is not farther off
constexpr float kHealth = 1000.0f;
constexpr float kPi = 3.14159265f;

std::vector<Player*> g_players;
std::vector<Player*> g_carried;  // of them
Player* g_active = nullptr;  // whose ProcessControl runs right now, or the one of their vehicle
bool g_installed = false;
LocalInput g_local;
crouch::Key g_crouch_key;  // ours
uint64_t g_local_at = 0;     // when it was read
uint16_t g_held_back = 0;    // see hold_back
bool g_blow_held = false;    // the local player's key for a blow, at the end of the last frame
legs::Key g_sprint[off::kSprintKinds];

// --- the game's functions ---------------------------------------------------------------------

using ControlFn = void(__fastcall*)(uintptr_t ped);
using WalkFn = int32_t(__fastcall*)(uintptr_t pad, uint8_t slow, int32_t layer);
using FireFn = int32_t(__fastcall*)(uintptr_t pad, uintptr_t ped, uint8_t flag);
using SprintFn = uint8_t(__fastcall*)(uintptr_t pad, int32_t layer, uint8_t flag);
using SprintButtonFn = float(__fastcall*)(uintptr_t ped, int32_t what, uint8_t no_key);
using PadBoolFn = uint8_t(__fastcall*)(uintptr_t pad);
using MeleeFn = uint8_t(__fastcall*)(uintptr_t pad, uint8_t flag);
using EnterDownFn = uint8_t(__fastcall*)(uintptr_t pad, uint8_t on_foot, uintptr_t vehicle, uint8_t arg, const void* place);
using DuckFn = uint8_t(__fastcall*)(uintptr_t pad, uintptr_t ped);
using TaskControlFn = void(__fastcall*)(uintptr_t task, uintptr_t ped);
using PadAxisFn = int32_t(__fastcall*)(uintptr_t pad);  // int16 in the low half
using SpecialBrakeFn = uint8_t(__fastcall*)(uintptr_t pad, int32_t who);
using SirenFn = void(__fastcall*)(uintptr_t vehicle, uint8_t flag);

ControlFn o_process_control = nullptr;
WalkFn o_walk_lr = nullptr;
WalkFn o_walk_ud = nullptr;
FireFn o_fire = nullptr;
FireFn o_fire_down = nullptr;
PadAxisFn o_car_fire = nullptr;
SprintFn o_sprint = nullptr;
SprintButtonFn o_sprint_button = nullptr;
ControlFn o_real_move_anim = nullptr;
ControlFn o_bunny_hop = nullptr;
PadBoolFn o_pad_hop = nullptr;
PadBoolFn o_target = nullptr;
MeleeFn o_melee = nullptr;
EnterDownFn o_enter_down = nullptr;
PadBoolFn o_block = nullptr;
PadBoolFn o_jump_down = nullptr;
DuckFn o_duck_down = nullptr;
TaskControlFn o_control_ducked = nullptr;
TaskControlFn o_control_fighter = nullptr;
TaskControlFn o_control_gun = nullptr;
constexpr size_t kVehicleClasses = std::size(off::kVehicleControls);
ControlFn o_vehicle_control[kVehicleClasses] = {};
PadAxisFn o_steer_lr = nullptr;
PadAxisFn o_steer_ud = nullptr;
using HeliInputsFn = void(__fastcall*)(uintptr_t heli, uint8_t pad);
HeliInputsFn o_heli_inputs = nullptr;
bool with_gamepad();
PadAxisFn o_accelerate = nullptr;
PadAxisFn o_brake = nullptr;
PadAxisFn o_handbrake = nullptr;
SpecialBrakeFn o_special_brake = nullptr;
PadBoolFn o_horn = nullptr;
PadBoolFn o_horn_down = nullptr;
SirenFn o_siren_and_horn = nullptr;

uintptr_t& second_player() { return at<uintptr_t>(off::kPlayers + off::kPlayerInfoSize + off::kPlayerInfoPed); }
// Controls of the second pad are off except while an on-foot player runs: the reads we do not answer ourselves
// give 0 then, instead of the local player's keys.
uint16_t& second_pad_off() { return at<uint16_t>(off::kPads + off::kPadSize + off::kPadDisabled); }
// Cars and bikes ask the first one, whoever drives them: while it is off they brake, and go 50 km/h at most.
uint16_t& first_pad_off() { return at<uint16_t>(off::kPads + off::kPadDisabled); }
uint8_t& second_player_state() { return at<uint8_t>(off::kPlayers + off::kPlayerInfoSize + off::kPlayerInfoState); }

float wrap(float radians) {
    while (radians > kPi) radians -= 2.0f * kPi;
    while (radians < -kPi) radians += 2.0f * kPi;
    return radians;
}

float sync_heading(const Player& p) { return wrap(p.last.heading() * kPi / 180.0f); }

// CGeneral::GetRadianAngleBetweenPoints(0, 0, x, y)
float stick_angle(float x, float y) {
    if (y == 0.0f) y = 0.0001f;
    const float a = std::atan2(x / y, 1.0f);
    if (y > 0.0f) return x > 0.0f ? kPi - a : -(kPi + a);
    return -a;
}

Player* find(uintptr_t ped) {
    for (Player* p : g_players) {
        // The data pointer tells a ped the game has put in the place of one of ours.
        if (p->ped == ped && field<uint8_t*>(ped, off::kPedPlayerData) == p->data) return p;
    }
    return nullptr;
}

// --- a remote player's controls in place of ours ----------------------------------------------

// Everything the player control reads about "the" player or leaves behind for them.
struct Saved {
    uint8_t keys[off::kKeyStatesSize];
    uintptr_t devices[2];
    float orientation;
    uint8_t focus[std::size(off::kGtFocus)][0x14];
    uint8_t timers[std::size(off::kPlayerTimers)][8];
};

int32_t& key_state(uintptr_t offset) { return at<int32_t>(off::kKeyStates + offset); }

// The keyboard the game sees: 1 = up, 3 = held. All up for somebody in a vehicle.
void fake_keys(const Input& in) {
    for (uintptr_t k = 0; k < 0x1fc; k += 4) key_state(k) = 1;
    for (uintptr_t k : {0x308, 0x30c, 0x310, 0x320, 0x338, 0x350}) key_state(k) = 1;
    if (in.up_down < 0) key_state(0x74) = 3;     // W
    if (in.up_down > 0) key_state(0xac) = 3;     // S
    if (in.left_right < 0) key_state(0xa8) = 3;  // A
    if (in.left_right > 0) key_state(0xb0) = 3;  // D
    if (in.keys & kKeySprint) key_state(0xd8) = 3;
    if (in.keys & kKeyWalk) key_state(0x108) = 3;
    if (in.keys & kKeyFire) key_state(0x308) = 3;
    if (in.keys & kKeyAim) key_state(0x30c) = 3;
    if (in.pressed & kKeyJump) key_state(0x110) = 0;  // the edge the jump waits for
}

// What a player ped aims and shoots by: the camera, and its skills with weapons.
struct View {
    uintptr_t cam;
    int16_t mode;
    Vec3 front, place, up;
    uint8_t weapon_mode[12];
    Vec3 aims_at;
    float fov, aspect;
    float skills[off::kWeaponSkillCount];
};

// samp.dll puts these in place whenever the game's code runs for another player: in its ProcessControl (0x9dca0), where
// its gun fires (0x9e0c0) and for its bullets (0xaa340). shot: it is for one of those. Else the aim goes evenly from one
// packet to the next, and with the player.
void enter_view(View& v, const Player& p, float heading, bool shot = false) {
    v.cam = std::min<uint8_t>(at<uint8_t>(off::kCameraActiveCam), 2) * off::kCamSize;
    int16_t& mode = at<int16_t>(off::kCamMode + v.cam);
    Vec3 &front = at<Vec3>(off::kCamFront + v.cam), &place = at<Vec3>(off::kCamPlace + v.cam),
         &up = at<Vec3>(off::kCamUp + v.cam);
    v.mode = mode;
    v.front = front;
    v.place = place;
    v.up = up;
    memcpy(v.weapon_mode, &at<uint8_t>(off::kCameraWeaponMode), sizeof(v.weapon_mode));
    v.aims_at = at<Vec3>(off::kCameraAimsAt);
    v.fov = at<float>(off::kFov);
    v.aspect = at<float>(off::kAspect);
    memcpy(v.skills, &at<float>(off::kWeaponSkills), sizeof(v.skills));

    memcpy(&at<float>(off::kWeaponSkills), p.skills, sizeof(p.skills));
    mode = off::kCamModeFollowPed;
    front = {-std::sin(heading), std::cos(heading), 0.0f};
    at<int16_t>(off::kCameraWeaponMode) = 0;
    // Only while it aims: a ped on foot would turn to where its camera looks.
    const bool aims = shot || (p.on_foot ? (p.walk.keys & kKeyAim) != 0 : p.riding && p.out);
    if (!p.aimed || !aims || p.aim.camera_mode == off::kCamModeFollowPed) return;
    mode = p.aim.camera_mode;
    at<int16_t>(off::kCameraWeaponMode) = mode;
    front = {p.aim.fx, p.aim.fy, p.aim.fz};
    place = {p.aim.x, p.aim.y, p.aim.z};
    if (!shot && p.gaze.any) follow::camera_of(p.gaze.now, ped::position(p.ped), front, place);
    // Its right is level, as samp.dll makes it (0xb0920).
    const float flat = std::sqrt(front.x * front.x + front.y * front.y);
    up = flat > 0.001f ? Vec3{-front.x * front.z / flat, -front.y * front.z / flat, flat} : Vec3{0, 0, 1};
    at<float>(off::kFov) = p.aim.fov();
    at<float>(off::kAspect) = p.aim.ratio();
}

void leave_view(const View& v) {
    memcpy(&at<float>(off::kWeaponSkills), v.skills, sizeof(v.skills));
    at<float>(off::kAspect) = v.aspect;
    at<float>(off::kFov) = v.fov;
    at<Vec3>(off::kCameraAimsAt) = v.aims_at;
    memcpy(&at<uint8_t>(off::kCameraWeaponMode), v.weapon_mode, sizeof(v.weapon_mode));
    at<Vec3>(off::kCamUp + v.cam) = v.up;
    at<Vec3>(off::kCamPlace + v.cam) = v.place;
    at<Vec3>(off::kCamFront + v.cam) = v.front;
    at<int16_t>(off::kCamMode + v.cam) = v.mode;
}

// heading: where it looks, radians.
void enter(Saved& s, const Input& in, float heading) {
    memcpy(s.keys, &at<uint8_t>(off::kKeyStates), sizeof(s.keys));
    memcpy(s.devices, &at<uintptr_t>(off::kInputDevices), sizeof(s.devices));
    s.orientation = at<float>(off::kCameraOrientation);
    if (const uintptr_t gt = at<uintptr_t>(off::kGameInstance)) {
        for (size_t k = 0; k < std::size(off::kGtFocus); ++k)
            memcpy(s.focus[k], &field<uint8_t>(gt, off::kGtFocus[k]), off::kGtFocusSize[k]);
    }
    for (size_t k = 0; k < std::size(off::kPlayerTimers); ++k)
        memcpy(s.timers[k], &at<uint8_t>(off::kPlayerTimers[k]), sizeof(s.timers[k]));

    fake_keys(in);
    at<uintptr_t>(off::kInputDevices) = 0;
    at<uintptr_t>(off::kInputDevices + 8) = 0;
    // The walk keys turn the ped to (stick angle - camera heading): pick the camera that ends at the heading.
    const bool walking = in.left_right != 0 || in.up_down != 0;
    const float stick = walking ? stick_angle(-static_cast<float>(in.left_right), in.up_down) : 0.0f;
    at<float>(off::kCameraOrientation) = wrap(stick - heading);
}

void leave(const Saved& s) {
    for (size_t k = 0; k < std::size(off::kPlayerTimers); ++k)
        memcpy(&at<uint8_t>(off::kPlayerTimers[k]), s.timers[k], sizeof(s.timers[k]));
    if (const uintptr_t gt = at<uintptr_t>(off::kGameInstance)) {
        for (size_t k = 0; k < std::size(off::kGtFocus); ++k)
            memcpy(&field<uint8_t>(gt, off::kGtFocus[k]), s.focus[k], off::kGtFocusSize[k]);
    }
    at<float>(off::kCameraOrientation) = s.orientation;
    memcpy(&at<uintptr_t>(off::kInputDevices), s.devices, sizeof(s.devices));
    memcpy(&at<uint8_t>(off::kKeyStates), s.keys, sizeof(s.keys));
}

// --- following the sync -----------------------------------------------------------------------

follow::Walk target_now(const Player& p, uint64_t now, bool falling) {
    return follow::walk(p.track, static_cast<double>(now) / kTickUs, p.stops, falling);
}

void set_carried(Player& p, int by) {
    if (!by) p.stand.shows = false;
    if (p.carried == by) return;
    if (!p.carried) g_carried.push_back(&p);
    if (!by) g_carried.erase(std::remove(g_carried.begin(), g_carried.end(), &p), g_carried.end());
    p.carried = by;
}

// It has left the ground, by the animation it plays.
bool aloft(const net::FootSync& s) {
    static const int kSuch[] = {net::animations::find("PED", "JUMP_LAUNCH"), net::animations::find("PED", "JUMP_LAUNCH_R"),
                                net::animations::find("PED", "JUMP_GLIDE"), net::animations::find("PED", "FALL_GLIDE"),
                                net::animations::find("PED", "FALL_FALL")};
    return s.anim_id && std::find(std::begin(kSuch), std::end(kSuch), s.anim_id) != std::end(kSuch);
}

// It stands, by the animation it plays.
bool stands(const net::FootSync& s) {
    static const std::set<int> kSuch = [] {
        std::set<int> such;
        for (const char* name : {"IDLE_STANCE", "WOMAN_IDLESTANCE", "IDLESTANCE_FAT", "IDLESTANCE_OLD", "IDLE_ARMED",
                                 "IDLE_CHAT", "IDLE_CSAW", "IDLE_GANG1", "IDLE_HBHB", "IDLE_ROCKET", "IDLE_TIRED"})
            such.insert(net::animations::find("PED", name));
        for (const char* name : {"FATIDLE", "FATIDLE_ARMED", "FATIDLE_CSAW", "FATIDLE_ROCKET"})
            such.insert(net::animations::find("FAT", name));
        for (const char* name : {"MUSCLEIDLE", "MUSCLEIDLE_ARMED", "MUSCLEIDLE_CSAW", "MUSCLEIDLE_ROCKET"})
            such.insert(net::animations::find("MUSCULAR", name));
        such.erase(0);
        return such;
    }();
    return kSuch.count(s.anim_id) != 0;
}

float aimed_heading(const Player& p, uint64_t now) {
    return follow::face(ped::heading(p.ped), p.track, static_cast<double>(now) / kTickUs, at<float>(off::kTimeStep), true);
}

void before_control(Player& p, uint64_t now) {
    if (p.dead) {
        set_carried(p, 0);
        p.on_foot = false;
        p.walk.set(0, p.prev_keys, 0, 0);
        return;
    }
    const bool stale = now > p.received_us && now - p.received_us > kStaleUs;
    const bool walked = p.on_foot;
    p.on_foot = !p.riding && !p.busy && !ped::in_vehicle(p.ped);
    const bool input = p.on_foot && !stale;
    const uint16_t fires = p.riding && p.out && !stale ? static_cast<uint16_t>(p.out_keys & kKeyFire) : uint16_t{0};
    const bool steps = input && !p.frozen.now();
    p.walk.set(input ? p.last.keys : fires, p.prev_keys, steps ? p.last.left_right : 0, steps ? p.last.up_down : 0);
    if (input && p.flight.jumps(static_cast<double>(now) / kTickUs)) p.walk.pressed |= kKeyJump;

    if (p.on_foot) p.drive = p.walk;  // a jetpack flies by these
    else if (walked) p.drive = Input();
    follow::gaze(p.gaze, static_cast<double>(now) / kTickUs, at<float>(off::kTimeStep));
    if (p.aimed) *reinterpret_cast<float*>(p.data + off::kPlayerDataLookPitch) = p.gaze.any ? p.gaze.now.tilt : p.aim.pitch;

    // What hits it here is seen and told to the server, but its life is its owner's: samp.dll gives it as much.
    field<float>(p.ped, off::kPedHealth) = kHealth;
    field<float>(p.ped, off::kPedArmour) = 0;
    *reinterpret_cast<float*>(p.data + off::kPlayerDataSprint) = 1000.0f;  // its owner runs out of breath, not it

    set_carried(p, p.on_foot && surfing::carries(p.stand) ? p.stand.on : 0);
    if (p.carried) {
        p.placed = true;
        if (p.walk.keys & kKeyAim) ped::set_heading(p.ped, aimed_heading(p, now));
        return;
    }
    if (!p.on_foot) return;
    const bool falls = p.flight.falls(), stands = ped::standing(p.ped);
    follow::Walk t = target_now(p, now, falls && !stands);
    if (falls && stands) t.position.z = p.last.z;
    const Vec3 pos = ped::position(p.ped);
    const float dx = t.position.x - pos.x, dy = t.position.y - pos.y, dz = t.position.z - pos.z;
    if (!p.placed || std::fabs(dx) > kFarAway || std::fabs(dy) > kFarAway || std::fabs(dz) > kFarAway) {
        ped::teleport(p.ped, t.position);
        ped::set_heading(p.ped, sync_heading(p));
        p.placed = true;
        return;
    }
    if (!p.flight.alone() &&
        (std::fabs(dx) > kSnapXY || std::fabs(dy) > kSnapXY || std::fabs(dz) > (falls ? kSnapZFalls : kSnapZ))) {
        ped::set_position(p.ped, t.position);
    }
    ped::set_heading(p.ped, follow::face(ped::heading(p.ped), p.track, static_cast<double>(now) / kTickUs, at<float>(off::kTimeStep),
                                         (p.walk.keys & kKeyAim) != 0));
}

// The walk animation has just set the ped's speed; what moves it this frame is the synced speed instead.
void after_control(Player& p, uint64_t now) {
    if (!p.on_foot) return;
    const airborne::Task task = airborne::task_of(p.ped);
    if (p.carried) {
        p.flight.sees(task);
        ped::set_speed(p.ped, surfing::speed_at(p.stand, ped::position(p.ped)));
        return;
    }
    const bool falls = p.flight.falls();
    airborne::Now n;
    n.time = static_cast<double>(now) / kTickUs;
    n.task = task;
    n.stands = ped::standing(p.ped);
    n.swims = !n.stands && ped::task_running(p.ped, off::kTaskSwim);
    const follow::Walk t = target_now(p, now, falls && !n.stands), up = falls && n.stands ? target_now(p, now, true) : t;
    const Vec3 pos = ped::position(p.ped);
    Vec3 v = ped::speed(p.ped);
    n.z = pos.z;
    n.up = v.z;
    n.to = up.position.z;
    n.to_up = up.speed.z;
    const airborne::Step s = p.flight.step(n, [&](float down) {
        float height = 0;
        return footing::floor_under(pos, down, height, p.ped);
    });
    if (s.leaps) airborne::leap(p.ped);
    if (s.takes_off) airborne::take_off(p.ped);
    if (s.lifts) airborne::lift(p.ped);
    if (!s.alone) {
        v.x = t.speed.x + (t.position.x - pos.x) * kPull;
        v.y = t.speed.y + (t.position.y - pos.y) * kPull;
    }
    v.z = s.up;
    ped::set_speed(p.ped, v);
}

// Runs a ProcessControl of the game for `p`: its ped's, or the one of the vehicle it drives. False: the game's code
// failed on it (an access violation, caught here so the game goes on); `p` is broken from then on.
bool run_control(Player& p, ControlFn original, uintptr_t object, float heading) {
    Saved saved;
    View view;
    enter(saved, p.walk, heading);
    enter_view(view, p, heading);
    uintptr_t& second = second_player();
    const uintptr_t old = second;
    second = p.ped;
    second_pad_off() = p.on_foot ? 0 : 1;
    const uint16_t ours_off = first_pad_off();
    if (!p.on_foot) first_pad_off() = 0;
    g_active = &p;
    DWORD failure = 0;
    __try {
        original(object);
    } __except (failure = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
    g_active = nullptr;
    first_pad_off() = ours_off;
    second_pad_off() = 1;
    second = old;
    leave_view(view);
    leave(saved);
    if (failure) {
        p.broken = true;
        SLOG("remote: the game failed (%#lx) on player ped %d, it gets a new one", failure, p.handle);
    }
    return failure == 0;
}

// --- our own controls ---------------------------------------------------------------------------

bool action_held(int32_t action) {
    static const bool ok = hooks::check("a key is held", &at<uint8_t>(off::kFnActionHeld), off::kSigActionHeld);
    return ok && mem::fn<uint8_t(__fastcall*)(int32_t, float*)>(off::kFnActionHeld)(action, nullptr) != 0;
}

bool action_let_go(int32_t action) {
    static const bool ok = hooks::check("a key is let go", &at<uint8_t>(off::kFnActionLetGo), off::kSigActionLetGo);
    return ok && mem::fn<uint8_t(__fastcall*)(int32_t)>(off::kFnActionLetGo)(action) != 0;
}

template <typename T>
T weapon_info(int weapon, uintptr_t offset) {
    return at<T>(off::kWeaponInfos + static_cast<uintptr_t>(weapon) * off::kWeaponInfoSize + offset);
}

bool without_gun(int weapon) { return weapon_info<int32_t>(weapon, off::kWeaponInfoFires) == 0; }

constexpr int kTaskGetsInBeside = 700, kTaskGetsIn = 701;  // TASK_COMPLEX_ENTER_CAR_AS_PASSENGER, ..._DRIVER

bool gets_in(uintptr_t ped) { return ped::task_running(ped, kTaskGetsIn) || ped::task_running(ped, kTaskGetsInBeside); }

// UE input actions of the game, see tools/re/actions.py
constexpr int32_t kActionFire = 0x1;
constexpr int32_t kActionJump = 0x3;
constexpr int32_t kActionCrouch = 0x4;
constexpr int32_t kActionEnterExit = 0x5;
constexpr int32_t kActionBlow = 0x68;  // without a gun; the same key as to fire, but on a gamepad
constexpr int32_t kActionWalk = 0x6d;
// Of an aircraft: its gun and rockets, and what tips it, the arrow keys unless the player has set others.
constexpr int32_t kActionGun = 0x4e, kActionRocket = 0x4f, kActionNoseUp = 0x52, kActionNoseDown = 0x53;

// The helicopter the player flies, as the game has it from the keys.
struct Flight {
    uintptr_t heli = 0;
    uint64_t at = 0;  // us
    pilot::Stick stick;
};
Flight g_flight;

pilot::Stick stick_of(uintptr_t heli) {
    return {field<float>(heli, off::kHeliYaw), field<float>(heli, off::kHeliPitch), field<float>(heli, off::kHeliRoll),
            field<float>(heli, off::kHeliLift)};
}

void read_local_driving(uintptr_t pad, uintptr_t vehicle) {
    auto axis = [pad](PadAxisFn fn) { return static_cast<int16_t>(fn(pad)); };
    auto held = [pad](uintptr_t rva) { return mem::fn<PadBoolFn>(rva)(pad) != 0; };
    g_local.left_right = std::clamp<int16_t>(axis(o_steer_lr), -128, 128);
    g_local.up_down = std::clamp<int16_t>(axis(o_steer_ud), -128, 128);
    const auto add = [](bool is, uint16_t key) {
        if (is) g_local.keys |= key;
    };
    add(axis(o_handbrake) > 0, kCarHandbrake);
    add(o_horn(pad), kCarHorn);
    const car::Kind kind = vehicle && car::sitting(vehicle, 0) == ped::local() ? car::kind(vehicle) : car::Kind::Automobile;
    const bool flies = kind == car::Kind::Heli || kind == car::Kind::Plane;
    if (flies) {  // a mouse button takes it up, or holds its stick: the weapons have keys of their own here
        add(action_held(kActionRocket), kCarFire);
        add(action_held(kActionGun), kCarAction);
        const pilot::Stick tips = pilot::tipped({}, action_held(kActionNoseDown), action_held(kActionNoseUp));
        if (!g_local.up_down) g_local.up_down = pilot::told(tips).up_down;
    } else {
        add(action_held(kActionFire), kCarFire);
    }
    if (g_flight.heli == vehicle && kind == car::Kind::Heli && g_local_at - g_flight.at < kInputStaleUs) {
        const pilot::Told t = pilot::told(g_flight.stick);
        g_local.left_right = t.left_right;
        g_local.up_down = t.up_down;
        add(t.up, kCarAccelerate);
        add(t.down, kCarBrake);
        add(t.turns_left, kCarLookLeft);
        add(t.turns_right, kCarLookRight);
        return;
    }
    add(axis(o_accelerate) > 0, kCarAccelerate);
    add(axis(o_brake) > 0, kCarBrake);
    add(held(off::kFnPadLookLeft), kCarLookLeft);
    add(held(off::kFnPadLookRight), kCarLookRight);
}

// The game's functions answer with nothing while the controls are off. SA-MP reads the pad itself, and a server that
// has frozen the player asks for its keys just then: to move a chip about a table, or to leave it.
class ControlsOn {
  public:
    ControlsOn() : before_(first_pad_off()) { first_pad_off() = 0; }
    ~ControlsOn() { first_pad_off() = before_; }
    ControlsOn(const ControlsOn&) = delete;
    ControlsOn& operator=(const ControlsOn&) = delete;
    bool were_off() const { return before_ != 0; }

  private:
    const uint16_t before_;
};

void read_local_input(uintptr_t ped) {
    const uintptr_t pad = reinterpret_cast<uintptr_t>(&at<uint8_t>(off::kPads));
    g_local = LocalInput();
    g_local_at = net::now_us();
    g_local.ducking = ped::ducking(ped);
    g_crouch_key.frame(action_held(kActionCrouch));
    const ControlsOn on;
    g_local.off = on.were_off();
    if (action_held(kActionEnterExit)) g_local.keys |= kKeyEnterExit;
    if (ped::in_vehicle(ped)) {
        const uintptr_t vehicle = ped::vehicle(ped);
        read_local_driving(pad, vehicle);
        if (vehicle && car::kind(vehicle) == car::Kind::Bmx && o_pad_hop && o_pad_hop(pad)) g_local.keys |= kCarAction;
        return;
    }
    auto stick = [pad](WalkFn fn) {
        return static_cast<int16_t>(std::clamp<int32_t>(static_cast<int16_t>(fn(pad, 0, 0)), -128, 128));
    };
    g_local.left_right = stick(o_walk_lr);
    g_local.up_down = stick(o_walk_ud);
    const bool fire = action_held(kActionFire), blow = action_held(kActionBlow);
    g_blow_held = fire || blow;
    if (fire || (blow && without_gun(ped::weapon(ped)))) g_local.keys |= kKeyFire;
    if (!(g_held_back & kKeySprint) && (o_sprint(pad, 0, 0) & 1)) g_local.keys |= kKeySprint;
    if (action_held(kActionJump)) g_local.keys |= kKeyJump;
    if (action_held(kActionCrouch)) g_local.keys |= kKeyCrouch;
    if (o_target(pad) & 1) g_local.keys |= kKeyAim;
    if (action_held(kActionWalk)) g_local.keys |= kKeyWalk;
}

// --- hooks ------------------------------------------------------------------------------------

uintptr_t g_controlled = 0;  // the player ped that was the last to be controlled, or is it now

// The game's ProcessControl of a player ped that is not one of ours: the local player, or one the game was making when
// it failed. False: the game's code failed on it, caught here so the game goes on (seen 2026-12-21: a new ped the game
// had failed to give skin 288, without its picture, crashed CPed::PlayFootSteps).
bool control_safely(uintptr_t ped) {
    __try {
        o_process_control(ped);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void __fastcall hk_process_control(uintptr_t ped) {
    g_controlled = ped;
    Player* p = g_active ? nullptr : find(ped);
    const pillion::Marks marks = pillion::before(ped);
    if (!p) {
        if (control_safely(ped)) {
            pillion::after(ped, marks);
            if (ped == ped::local()) {
                crowd::after_control(ped);
                read_local_input(ped);
                poses::bend(ped, poses::own());
            }
        } else {
            static int told = 0;
            if (told < 5 && ++told)
                SLOG("remote: the game failed on %s player ped", ped == ped::local() ? "the local" : "a stray");
        }
        return;
    }
    if (!p->have_sync || p->broken) return;
    if (!p->dead && ped::dying(ped)) {  // of something here; its owner lives on
        p->broken = true;
        SLOG("remote: player ped %d died here by weapon %d, it gets a new one", p->handle, ped::last_damage_weapon(ped));
        return;
    }
    const uintptr_t second = second_player();
    if (second && second != ped) return;  // a real second player: no room for this one
    debuglog::count(debuglog::Counter::RemotePed);
    const uint64_t now = net::now_us();
    before_control(*p, now);
    // On foot the game's code turns to where the keys go: that is where we have just turned it.
    if (!run_control(*p, o_process_control, ped, p->on_foot ? ped::heading(ped) : sync_heading(*p))) return;
    pillion::after(ped, marks);
    after_control(*p, now);
    poses::bend(ped, p->pose);
    if (p->aimed && !p->dead)
        heads::look(ped, {p->aim.fx, p->aim.fy, p->aim.fz}, heads::kTheirsMs, p->riding ? 0 : p->last.special_action, p->looked_at);
}

// Where a gun fires, some time after the control of its ped.
using GunPositionFn = uint64_t(__fastcall*)(uintptr_t task, uintptr_t ped);
GunPositionFn o_gun_position = nullptr;

bool gun_position_safely(uintptr_t task, uintptr_t ped, uint64_t& result) {
    __try {
        result = o_gun_position(task, ped);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint64_t __fastcall hk_gun_position(uintptr_t task, uintptr_t ped) {
    Player* p = g_active ? nullptr : find(ped);
    if (!p) return o_gun_position(task, ped);
    View view;
    enter_view(view, *p, sync_heading(*p));
    uint64_t result = 0;
    if (!p->broken && !gun_position_safely(task, ped, result)) {
        p->broken = true;  // it is made anew
        SLOG("remote: the game failed on the gun of another player, weapon %d", ped::weapon(ped));
    }
    leave_view(view);
    return result;
}

// A helicopter of another player is a player's while the game's code for it runs: the game stops the engine of one
// that is not (CHeli 0x13b1db0: unless its status is player, physics or heli and bit 3 of its flags is clear), so its
// rotor stood, it fell between the syncs and was not heard. Its own status and flag again afterwards.
struct AsPlayers {
    uint8_t* status = nullptr;
    uint8_t was = 0, flag = 0;
    uintptr_t heli = 0;
    explicit AsPlayers(uintptr_t vehicle) {
        if (car::kind(vehicle) != car::Kind::Heli) return;
        heli = vehicle;
        uint8_t& s = field<uint8_t>(vehicle, off::kEntityStatus);
        const int state = s >> 3;
        flag = field<uint8_t>(vehicle, off::kHeliFlags) & 8;
        const bool player_status = state == 0 || state == 3 || state == 8;
        const bool change = state != off::kStatusWrecked && (!player_status || flag);
        // What the game had made of a helicopter: at first sight, 3 s and 10 s after (has its rotor come up to speed?).
        struct Told {
            ULONGLONG first;
            int times;
        };
        static std::map<uintptr_t, Told> told;
        const ULONGLONG now = GetTickCount64();
        auto it = told.find(vehicle);
        if (it == told.end() && told.size() < 64) it = told.emplace(vehicle, Told{now, 0}).first;
        if (it != told.end() && it->second.times < 3 &&
            now - it->second.first >= (it->second.times == 0 ? 0u : it->second.times == 1 ? 3000u : 10000u)) {
            SLOG("remote: helicopter %d of a player%s: status %d, flag %d, engine %d, rotor %.3f%s", vehicles::id_of(vehicle),
                 it->second.times == 0 ? "" : it->second.times == 1 ? " 3 s after" : " 10 s after", state, flag ? 1 : 0,
                 car::engine(vehicle) ? 1 : 0, field<float>(vehicle, off::kHeliRotorSpeed),
                 change ? ": a player's while it is driven" : "");
            ++it->second.times;
        }
        if (!change) return;
        field<uint8_t>(vehicle, off::kHeliFlags) &= static_cast<uint8_t>(~8);
        if (player_status) return;
        status = &s;
        was = s;
        s = static_cast<uint8_t>(s & 7);  // STATUS_PLAYER
    }
    ~AsPlayers() {
        if (heli) field<uint8_t>(heli, off::kHeliFlags) |= flag;
        if (status && *status >> 3 == 0) *status = static_cast<uint8_t>((*status & 7) | (was & 0xF8));
    }
    AsPlayers(const AsPlayers&) = delete;
    AsPlayers& operator=(const AsPlayers&) = delete;
};

// A helicopter with its engine off, whoever sits in it: nobody's meanwhile, see rotor.h.
struct AsNobodys {
    uint8_t* status = nullptr;
    uint8_t was = 0, shown = 0;
    explicit AsNobodys(uintptr_t vehicle) {
        if (car::kind(vehicle) != car::Kind::Heli) return;
        uint8_t& s = field<uint8_t>(vehicle, off::kEntityStatus);
        const int show = rotor::status(s >> 3, car::engine(vehicle));
        if (show == s >> 3) return;
        status = &s;
        was = s;
        shown = s = static_cast<uint8_t>((s & 7) | show << 3);
    }
    ~AsNobodys() {
        if (status && *status >> 3 == shown >> 3) *status = static_cast<uint8_t>((*status & 7) | (was & 0xF8));
    }
    AsNobodys(const AsNobodys&) = delete;
    AsNobodys& operator=(const AsNobodys&) = delete;
};

void drive(uintptr_t vehicle, ControlFn original) {
    Player* p = g_active ? nullptr : find(field<uintptr_t>(vehicle, off::kVehicleDriver));
    const uintptr_t second = second_player();
    if (!p || (second && second != p->ped)) {
        const AsNobodys engine_off(vehicle);
        original(vehicle);
        return;
    }
    if (p->broken) return;
    debuglog::count(debuglog::Counter::RemoteVehicle);
    const uint64_t now = net::now_us();
    const bool input = p->riding && !(now > p->received_us && now - p->received_us > kStaleUs);
    const net::CarSync& s = p->car;
    p->drive.set(input ? s.keys : 0, p->prev_car_keys, input ? s.left_right : 0, input ? s.up_down : 0);
    p->walk = Input();
    p->on_foot = false;
    const rot::Vec3 front = rot::to_basis(car::rotation(vehicle)).forward;
    const AsPlayers as_players(vehicle);
    const AsNobodys engine_off(vehicle);
    run_control(*p, original, vehicle, std::atan2(-front.x, front.y));
}

// The game does everything for a vehicle that glides, but its speed stays: weight, lift and drag are in its driver's
// packets already, and a helicopter or plane whose pilot's pad is off (all those of other players) is held down to 0.28
// per tick, 50 km/h (CHeli 0x13b1cb7, CPlane 0x13b75eb): it fell behind and was put 8 m and more ahead, again and again.
void vehicle_control(uintptr_t vehicle, ControlFn original) {
    const bool glides = vehicles::gliding(vehicle);
    const Vec3 speed = car::speed(vehicle);
    float* const rotor = car::kind(vehicle) == car::Kind::Heli ? &field<float>(vehicle, off::kHeliRotorSpeed) : nullptr;
    const float turned = rotor ? *rotor : 0.0f;
    drive(vehicle, original);
    if (rotor) *rotor = rotor::speed(turned, *rotor, at<float>(off::kTimeStep));
    if (!glides) return;
    car::set_speed(vehicle, speed);
    car::set_turn_speed(vehicle, {});
}

template <size_t N>
void __fastcall hk_vehicle_control(uintptr_t vehicle) {
    vehicle_control(vehicle, o_vehicle_control[N]);
}

// The game asks the local player's keys about every vehicle with a player at the wheel.
void __fastcall hk_siren_and_horn(uintptr_t vehicle, uint8_t flag) {
    const Player* p = find(field<uintptr_t>(vehicle, off::kVehicleDriver));
    if (!p) {
        o_siren_and_horn(vehicle, flag);
        return;
    }
    // Its siren comes with the sync, see vehicles.cpp.
    field<int32_t>(vehicle, off::kVehicleHorn) = (p->drive.keys & kCarHorn) ? 1 : 0;
}

// With a keyboard the game asks its device here and not the pad, so one's own keys went into the helicopters of other
// players, and a pilot whom the server holds still flew on. And only planes listen to the keys that tip them.
void __fastcall hk_heli_inputs(uintptr_t heli, uint8_t pad_index) {
    o_heli_inputs(heli, pad_index);
    const uintptr_t pad = reinterpret_cast<uintptr_t>(&at<uint8_t>(off::kPads));
    const pilot::Stick game = stick_of(heli);
    pilot::Stick s = game;
    if (g_active) {
        const Input& keys = g_active->drive;
        s = pilot::flown({keys.left_right, keys.up_down, (keys.keys & kCarAccelerate) != 0, (keys.keys & kCarBrake) != 0,
                          (keys.keys & kCarLookLeft) != 0, (keys.keys & kCarLookRight) != 0});
        if (keys.keys & kCarHorn) s = {game.yaw, game.pitch, game.roll, s.lift};  // the game levels it out
    } else if (field<uintptr_t>(heli, off::kVehicleDriver) != ped::local()) {
        return;
    } else if (first_pad_off()) {
        s = pilot::Stick();
    } else if (config().classic_heli_controls && !with_gamepad()) {
        const auto axis = [](bool positive, bool negative) { return float(positive) - float(negative); };
        s.yaw = axis(input::down('E'), input::down('Q'));
        s.lift = axis(input::down('W'), input::down('S'));
        s.roll = axis(input::down(VK_LEFT) || input::down(VK_NUMPAD4), input::down(VK_RIGHT) || input::down(VK_NUMPAD6));
        s.pitch = axis(input::down(VK_DOWN) || input::down(VK_NUMPAD2), input::down(VK_UP) || input::down(VK_NUMPAD8));
    } else if (!o_horn(pad)) {
        s = pilot::tipped(s, action_held(kActionNoseDown) || input::down(VK_NUMPAD8),
                          action_held(kActionNoseUp) || input::down(VK_NUMPAD2));
    }
    if (!g_active && !first_pad_off()) g_flight = {heli, net::now_us(), s};
    field<float>(heli, off::kHeliPitch) = s.pitch;
    field<float>(heli, off::kHeliRoll) = s.roll;
    if (car::health(heli) < off::kHeliFalls) return;
    field<float>(heli, off::kHeliYaw) = s.yaw;
    field<float>(heli, off::kHeliLift) = s.lift;
}

int32_t __fastcall hk_steer_lr(uintptr_t pad) { return g_active ? g_active->drive.left_right : o_steer_lr(pad); }

int32_t __fastcall hk_steer_ud(uintptr_t pad) { return g_active ? g_active->drive.up_down : o_steer_ud(pad); }

int32_t pedal(uint16_t key) { return (g_active->drive.keys & key) ? 255 : 0; }

// SA's vehicles do not drive with the engine off (SA-MP's SetVehicleParamsEx). This game still gives a motorbike or
// a quad the gas, so the player's own pad gives none then, and no brake either, as samp.dll has it (0x9e839): the
// vehicle rolls on, the handbrake holds it. Bicycles have no engine.
bool stalled() {
    const uintptr_t me = ped::local();
    const uintptr_t c = me ? ped::vehicle(me) : 0;
    if (!c || car::sitting(c, 0) != me || car::kind(c) == car::Kind::Bmx) return false;
    return !car::engine(c) && !car::wrecked(c);
}

int32_t __fastcall hk_accelerate(uintptr_t pad) {
    if (g_active) return pedal(kCarAccelerate);
    return stalled() ? 0 : o_accelerate(pad);
}

int32_t __fastcall hk_brake(uintptr_t pad) {
    if (g_active) return pedal(kCarBrake);
    return stalled() ? 0 : o_brake(pad);
}

int32_t __fastcall hk_handbrake(uintptr_t pad) { return g_active ? pedal(kCarHandbrake) : o_handbrake(pad); }

uint8_t __fastcall hk_special_brake(uintptr_t pad, int32_t who) { return g_active ? 0 : o_special_brake(pad, who); }

uint8_t __fastcall hk_horn(uintptr_t pad) {
    if (!g_active) return o_horn(pad);
    return (g_active->drive.keys & kCarHorn) ? 1 : 0;
}

uint8_t __fastcall hk_horn_down(uintptr_t pad) {
    if (!g_active) return o_horn_down(pad);
    return (g_active->drive.pressed & kCarHorn) ? 1 : 0;
}

// The walk key makes the stick a quarter of its way, like the original getters do.
int32_t stick_value(int16_t v, uint8_t slow) {
    return slow && (g_active->walk.keys & kKeyWalk) ? v / 4 : v;
}

int32_t __fastcall hk_walk_lr(uintptr_t pad, uint8_t slow, int32_t layer) {
    return g_active ? stick_value(g_active->walk.left_right, slow) : o_walk_lr(pad, slow, layer);
}

int32_t __fastcall hk_walk_ud(uintptr_t pad, uint8_t slow, int32_t layer) {
    return g_active ? stick_value(g_active->walk.up_down, slow) : o_walk_ud(pad, slow, layer);
}

int32_t __fastcall hk_fire(uintptr_t pad, uintptr_t ped, uint8_t flag) {
    if (!g_active) return o_fire(pad, ped, flag);
    return (g_active->walk.keys & kKeyFire) ? 1 : 0;
}

// The drive-by asks for this one instead of the above when the local player drives, whoever leans out.
int32_t __fastcall hk_car_fire(uintptr_t pad) {
    if (!g_active) return o_car_fire(pad);
    return (g_active->walk.keys & kKeyFire) ? 1 : 0;
}

int32_t __fastcall hk_fire_down(uintptr_t pad, uintptr_t ped, uint8_t flag) {
    if (!g_active) return o_fire_down(pad, ped, flag);
    return flag && (g_active->walk.pressed & kKeyFire) ? 1 : 0;
}

bool with_gamepad() {
    const uint32_t which = at<uint32_t>(off::kInputDevice);
    const uintptr_t device = which < 2 ? at<uintptr_t>(off::kInputDevices + which * sizeof(uintptr_t)) : 0;
    using KindFn = int32_t(__fastcall*)(uintptr_t);
    return device && field<KindFn>(field<uintptr_t>(device, 0), off::kVtDeviceKind)(device) == 1;
}

uint8_t __fastcall hk_sprint(uintptr_t pad, int32_t layer, uint8_t flag) {
    if (!g_active) {
        // On a bicycle it is the gas, the same button in San Andreas. This game asks for the key one runs with: with a
        // keyboard that is the handbrake there.
        if (layer == off::kSprintBicycle && !with_gamepad()) return o_accelerate(pad) > 0 ? 1 : 0;
        return g_held_back & kKeySprint ? 0 : o_sprint(pad, layer, flag);
    }
    return ((g_active->walk.keys & kKeySprint) | (g_active->drive.keys & kCarAccelerate)) ? 1 : 0;
}

// The taps of the sprint key, which this game no longer counts, see legs.h.
float __fastcall hk_sprint_button(uintptr_t ped, int32_t what, uint8_t no_key) {
    const uintptr_t data = field<uintptr_t>(ped, off::kPedPlayerData);
    if (!data || what < 0 || what >= off::kSprintKinds) return o_sprint_button(ped, what, no_key);
    float& effort = field<float>(data, off::kPlayerDataEffort);
    const float ticks = at<float>(off::kTimeStep);
    const double now = static_cast<double>(net::now_us()) / 1000.0;
    if (g_active && g_active->ped == ped) {
        Player& p = *g_active;  // no_key: it has no input device here, like a touch screen
        const bool held = hk_sprint(0, what, 0) != 0;
        const bool tap = p.sprint.tapped(held, now);
        effort = legs::next(effort, held, tap, p.sprint.tapping(now), ticks);
        if (p.on_foot && !p.walk.left_right && !p.walk.up_down) return 0;  // the game's own: standing is no sprint
        return legs::pace(effort, at<float>(off::kSprintBonus + what * off::kSprintBonusStep));
    }
    if (!no_key && ped == ped::local()) {
        const uintptr_t pad = reinterpret_cast<uintptr_t>(&at<uint8_t>(off::kPads));
        if (g_sprint[what].tapped(hk_sprint(pad, what, 0) & 1, now) && !field<uint8_t>(data, off::kPlayerDataNoSprint) &&
            !legs::tap(effort, field<float>(data, off::kPlayerDataSprint), ticks) && what == off::kSprintBicycle) {
            if (const uintptr_t bicycle = ped::vehicle(ped))
                field<float>(bicycle, off::kBicyclePedals) = legs::kPedals + legs::kTires;  // tired: one more turn of them
        }
    }
    return o_sprint_button(ped, what, no_key);
}

uintptr_t playing(uintptr_t ped, int animation) {
    const uintptr_t actor = field<uintptr_t>(ped, off::kEntityRwObject);
    const uintptr_t clump = actor ? field<uintptr_t>(actor, off::kActorClump) : 0;
    int most = 64;
    for (uintptr_t link = clump ? field<uintptr_t>(clump, 0) : 0; link && most > 0; link = field<uintptr_t>(link, 0), --most) {
        if (field<int16_t>(link - off::kAnimationLink, off::kAnimationId) == animation) return link - off::kAnimationLink;
    }
    return 0;
}

// The original has the sprint's animation go as fast as the key is worked (0x60B42C), here it goes at one speed.
void __fastcall hk_real_move_anim(uintptr_t ped) {
    o_real_move_anim(ped);
    const uintptr_t data = field<uintptr_t>(ped, off::kPedPlayerData);
    const float pace = data ? legs::pace(field<float>(data, off::kPlayerDataEffort), at<float>(off::kSprintBonus)) : 0;
    if (pace <= 1) return;
    const uintptr_t sprint = playing(ped, off::kAnimSprint);
    if (sprint && field<float>(sprint, off::kAnimationSpeed) == 1.0f) field<float>(sprint, off::kAnimationSpeed) = pace;
}

// Another player's bicycle hops with that player's key, ours with this game's own.
uint8_t __fastcall hk_pad_hop(uintptr_t pad) {
    if (g_active) return (g_active->drive.keys & kCarAction) ? 1 : 0;
    return o_pad_hop(pad);
}

// The hop of another player's bicycle: its rider's movement. The leap itself comes with the packets, and what else the
// game does with the pads and the pace of its first player is not meant for ours.
void __fastcall hk_bunny_hop(uintptr_t bicycle) {
    if (!g_active) {
        o_bunny_hop(bicycle);
        return;
    }
    const uintptr_t me = ped::local(), mine = me ? field<uintptr_t>(me, off::kPedPlayerData) : 0;
    const float effort = mine ? field<float>(mine, off::kPlayerDataEffort) : 0;
    uint8_t& no_hop = at<uint8_t>(off::kPads + off::kPadSize + off::kPadNoHop);
    const uint8_t old = no_hop;
    const uint16_t was_off = second_pad_off();
    no_hop = 1;
    second_pad_off() = 0;
    o_bunny_hop(bicycle);
    second_pad_off() = was_off;
    no_hop = old;
    if (mine) field<float>(mine, off::kPlayerDataEffort) = effort;
    const uintptr_t hop = playing(g_active->ped, off::kAnimHop);
    if (hop && field<uintptr_t>(hop, off::kAnimationCalls) == reinterpret_cast<uintptr_t>(&at<uint8_t>(off::kFnHopLeaps)))
        field<int32_t>(hop, off::kAnimationCallsWhen) = 0;
}

uint8_t __fastcall hk_target(uintptr_t pad) {
    if (!g_active) return o_target(pad);
    return (g_active->walk.keys & kKeyAim) ? 1 : 0;
}

// Whoever fights without a gun: with the keys as in San Andreas, see fists.h.
fists::Keys fist_keys(const Input& in) {
    fists::Keys k;
    k.aim = (in.keys & kKeyAim) != 0;
    k.jump = (in.keys & kKeyJump) != 0;
    k.fire_held = (in.keys & kKeyFire) != 0;
    k.fire = (in.pressed & kKeyFire) != 0;
    k.enter = (in.pressed & kKeyEnterExit) != 0;
    return k;
}

uint8_t __fastcall hk_melee(uintptr_t pad, uint8_t flag) {
    fists::Keys k;
    uintptr_t ped = 0;
    if (g_active) {
        ped = g_active->ped;
        k = fist_keys(g_active->walk);
    } else {
        // The game has more to say than its keys: no blows while one gets into a vehicle or has the hands full.
        const uint8_t held = o_melee(pad, flag);
        ped = ped::local();
        if (!ped || first_pad_off()) return held;
        k.aim = o_target(pad) & 1;
        k.jump = action_held(kActionJump);
        // Only a key of ours begins a blow: the game also asks a button for touch screens.
        k.fire_held = held != fists::kNothing && (action_held(kActionFire) || action_held(kActionBlow));
        k.fire = k.fire_held && !g_blow_held;
        if (k.fire) DLOG("fists: a blow of ours with weapon %d", ped::weapon(ped));
        k.enter = action_held(kActionEnterExit) && !(g_local.keys & kKeyEnterExit) && !gets_in(ped);
    }
    const int weapon = ped::weapon(ped);
    return static_cast<uint8_t>(fists::blow(k, weapon, (weapon_info<uint32_t>(weapon, off::kWeaponInfoFlags) & off::kWeaponIsHeavy) != 0));
}

uint8_t __fastcall hk_block(uintptr_t pad) {
    if (!g_active) return o_block(pad);
    return fists::blocks(fist_keys(g_active->walk)) ? 1 : 0;
}

// San Andreas does not look for a vehicle when one who aims presses the enter/exit key (0x5702B6): it is a move there.
uint8_t __fastcall hk_enter_down(uintptr_t pad, uint8_t on_foot, uintptr_t vehicle, uint8_t arg, const void* place) {
    const uintptr_t me = g_active ? 0 : ped::local();
    if (me && !ped::in_vehicle(me) && (o_target(pad) & 1)) return 0;
    return o_enter_down(pad, on_foot, vehicle, arg, place);
}

uint8_t __fastcall hk_jump_down(uintptr_t pad) {
    if (!g_active) return g_held_back & kKeyJump ? 0 : o_jump_down(pad);
    return (g_active->walk.pressed & kKeyJump) && !(g_active->walk.keys & kKeyAim) ? 1 : 0;
}

// GetSprint of this game says no to one who crouches and stands still. San Andreas' asks the key alone.
bool sprint_held(uintptr_t pad, uintptr_t ped) {
    if (g_held_back & kKeySprint) return false;
    uint32_t& flags = field<uint32_t>(ped, off::kPedFlags);
    const uint32_t before = flags;
    flags &= ~off::kPedDucking;
    const bool held = (o_sprint(pad, 0, 0) & 1) != 0;
    flags = before;
    return held;
}

uint8_t own_crouch(uintptr_t pad, uintptr_t ped) {
    if (g_held_back & kKeyCrouch) return 0;
    // The game's own conditions.
    if (field<uint16_t>(pad, off::kPadDisabled) || field<uint8_t>(pad, off::kPadNoCrouch) || at<int32_t>(off::kPadsWait) ||
        field<uintptr_t>(ped, off::kPedAttachedTo))
        return 0;
    crouch::Now now{ped::ducking(ped)};
    now.key = g_crouch_key.goes_down(action_held(kActionCrouch), action_let_go(kActionCrouch));
    now.sprint = now.ducking && sprint_held(pad, ped);
    now.enter = action_held(kActionEnterExit) && !(g_local.keys & kKeyEnterExit);
    now.move_state = field<int32_t>(ped, off::kPedMoveState);
    return crouch::turns(now) ? 1 : 0;
}

uint8_t __fastcall hk_duck_down(uintptr_t pad, uintptr_t ped) {
    if (!g_active) return ped && ped == ped::local() ? own_crouch(pad, ped) : o_duck_down(pad, ped);
    if (!g_active->on_foot) return 0;
    const bool wanted = g_active->last.special_action == kActionDuck;
    return wanted != ped::ducking(g_active->ped) ? 1 : 0;
}

// With two players in the world these keep them close to each other: hide the second one.
void alone(TaskControlFn fn, uintptr_t task, uintptr_t ped) {
    uintptr_t& second = second_player();
    const uintptr_t old = second;
    const bool hide = g_active && g_active->ped == ped && old == ped;
    if (hide) second = 0;
    fn(task, ped);
    if (hide) second = old;
}

void __fastcall hk_control_ducked(uintptr_t task, uintptr_t ped) { alone(o_control_ducked, task, ped); }
void __fastcall hk_control_fighter(uintptr_t task, uintptr_t ped) { alone(o_control_fighter, task, ped); }
void __fastcall hk_control_gun(uintptr_t task, uintptr_t ped) { alone(o_control_gun, task, ped); }

// --- the game's look-ups of its players ----------------------------------------------------------

bool in_players_table(uintptr_t ped) {
    for (uintptr_t k = 0; k < 2; ++k) {
        if (at<uintptr_t>(off::kPlayers + k * off::kPlayerInfoSize + off::kPlayerInfoPed) == ped) return true;
    }
    return false;
}

// Some functions take every player ped for one of the game's two players and use its CPlayerInfo without a check:
// getting into a vehicle and the drive-by. Other players' peds are in the table only while their own
// ProcessControl runs: while this lives, `ped` is the second player.
class AsPlayer {
public:
    explicit AsPlayer(uintptr_t ped) {
        if (!ped || field<uint32_t>(ped, off::kPedType) > 1 || in_players_table(ped)) return;
        uintptr_t& second = second_player();
        old_ = second;
        second = ped;
        swapped_ = true;
    }
    ~AsPlayer() {
        if (swapped_) second_player() = old_;
    }
    AsPlayer(const AsPlayer&) = delete;
    AsPlayer& operator=(const AsPlayer&) = delete;

private:
    uintptr_t old_ = 0;
    bool swapped_ = false;
};

using RemoveWeaponFn = uint64_t(__fastcall*)(uintptr_t ped, int32_t arg);
using DriveByAbortableFn = uint64_t(__fastcall*)(uintptr_t task, uintptr_t ped, int32_t priority, uintptr_t event);
using DriveByAimFn = uint64_t(__fastcall*)(uintptr_t task, uintptr_t ped);
using CrouchBonesFn = uint64_t(__fastcall*)(uintptr_t anim, uintptr_t bones, float blend);
RemoveWeaponFn o_remove_weapon = nullptr;
DriveByAbortableFn o_driveby_abortable = nullptr;
DriveByAimFn o_driveby_aim = nullptr;
CrouchBonesFn o_crouch_bones = nullptr;
using VehicleAudioFn = void(__fastcall*)(uintptr_t audio);
VehicleAudioFn o_vehicle_audio = nullptr;
bool g_crouch_failed = false;

uint64_t __fastcall hk_remove_weapon(uintptr_t ped, int32_t arg) {
    AsPlayer as(ped);
    return o_remove_weapon(ped, arg);
}

uint64_t __fastcall hk_driveby_abortable(uintptr_t task, uintptr_t ped, int32_t priority, uintptr_t event) {
    AsPlayer as(ped);
    return o_driveby_abortable(task, ped, priority, event);
}

uint64_t __fastcall hk_driveby_aim(uintptr_t task, uintptr_t ped) {
    AsPlayer as(ped);
    return o_driveby_aim(task, ped);
}

// The game bends CJ's bones while he crouches, by a list in his actor. The actors of all other skins are of another
// class and have something else at that place.
uint64_t __fastcall hk_crouch_bones(uintptr_t anim, uintptr_t bones, float blend) {
    if (!g_controlled || field<int16_t>(g_controlled, off::kEntityModel) != 0) return 0;
    if (!field<uintptr_t>(bones, 0)) return 0;
    __try {
        return o_crouch_bones(anim, bones, blend);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (!g_crouch_failed) SLOG("remote: the crouch blend of a player ped failed, skipped (logged once)");
        g_crouch_failed = true;
        return 0;
    }
}

// The engine of the vehicle the player drives, stopped by the server: the game's own code stops its sounds (for a
// player at the wheel ProcessPlayerVehicleEngine, 0x1020e60), as SA's did under SA-MP, which only cleared the flag;
// but it returns at once while the engine's sound bank is not in its place. Sounds still there half a second on are
// stopped as that code stops them, and the first times are told with what the game had.
using StopEngineSoundFn = void(__fastcall*)(uintptr_t entity, int16_t slot, bool fade);

bool stop_engine_sound_known() {
    static const bool ok = hooks::check("CAEVehicleAudioEntity::StopEngineSound", &at<uint8_t>(off::kFnStopEngineSound),
                                        off::kSigStopEngineSound);
    return ok;
}

bool stop_engine_sounds(uintptr_t audio, int16_t keep) {
    if (!stop_engine_sound_known()) return false;
    __try {
        const auto stop = mem::fn<StopEngineSoundFn>(off::kFnStopEngineSound);
        for (int16_t slot = 0; slot < off::kAudioEngineSoundCount; ++slot)
            if (slot != keep) stop(audio, slot, false);  // a player's go to the old ones
        enginesound::end_old(audio);
        field<int8_t>(audio, off::kAudioEngineState) = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct QuietEngine {
    uintptr_t audio = 0;
    uint64_t checked_us = 0;
    bool told = false;
};
QuietEngine g_quiet;
int g_quiet_told = 0;

void quiet_stopped_engine(uintptr_t audio, uintptr_t vehicle) {
    if (vehicles::engine_wish(vehicle) != 0 || car::engine(vehicle)) {
        if (g_quiet.audio == audio) g_quiet = QuietEngine();
        return;
    }
    const uint64_t now = net::now_us();
    if (g_quiet.audio != audio) g_quiet = QuietEngine{audio, now, false};
    if (now - g_quiet.checked_us < 500000) return;
    g_quiet.checked_us = now;
    // In state 0 the game's code leaves sound 9 to end by itself (0x1021d50).
    const int8_t state = field<int8_t>(audio, off::kAudioEngineState);
    const int16_t keep = state == 0 ? 9 : -1;
    std::string alive;
    for (int i = 0; i < off::kAudioEngineSoundCount; ++i)
        if (i != keep && field<uintptr_t>(audio, off::kAudioEngineSounds + static_cast<uintptr_t>(i) * off::kAudioEngineSoundStep))
            alive += " " + std::to_string(i);
    const bool tell = !g_quiet.told && g_quiet_told < 10;
    if (tell) {
        g_quiet.told = true;
        ++g_quiet_told;
        SLOG("remote: our vehicle %d, its engine off: its sound in state %d, a player at the wheel %d, engine sounds%s",
             vehicles::id_of(vehicle), state, field<uint8_t>(audio, off::kAudioPlayerDriver),
             alive.empty() ? " none" : alive.c_str());
    }
    if (alive.empty()) return;
    const bool stopped = stop_engine_sounds(audio, keep);
    if (tell) SLOG("remote: our vehicle's engine sounds %s", stopped ? "stopped" : "could not be stopped");
}

// A helicopter without our own player at the controls, see rotor::sound.
void empty_heli_audio(uintptr_t audio, uintptr_t vehicle) {
    const uintptr_t banks = at<uintptr_t>(off::kAudioBanks);
    const uintptr_t own = banks ? field<uintptr_t>(banks, off::kAudioOwnEngineBank) : 0;
    const bool holds = own && field<int32_t>(own, off::kAudioBankId) == field<int16_t>(audio, off::kAudioOwnEngine);
    bool any = false;
    for (int i = 0; i < off::kAudioEngineSoundCount; ++i)
        any |= field<uintptr_t>(audio, off::kAudioEngineSounds + static_cast<uintptr_t>(i) * off::kAudioEngineSoundStep) != 0;
    uint8_t& state = field<uint8_t>(vehicle, off::kEntityStatus);
    const uint8_t was = state;
    switch (rotor::sound(was >> 3 == off::kStatusWrecked, holds, field<float>(vehicle, off::kHeliRotorSpeed), any)) {
        case rotor::Sound::TheGames:
            return o_vehicle_audio(audio);
        case rotor::Sound::ByRotor:
            state = static_cast<uint8_t>((was & 7) | off::kStatusPhysics << 3);
            o_vehicle_audio(audio);
            state = was;
            return;
        case rotor::Sound::End:
            const bool ended = stop_engine_sounds(audio, -1);
            static int told = 0;
            if (told < 20 && ++told) SLOG("remote: helicopter %d, its rotor standing: its sounds %s", vehicles::id_of(vehicle),
                                          ended ? "ended" : "could not be ended");
            return o_vehicle_audio(audio);
    }
}

// The game takes every vehicle with a player at the wheel for the one its own player drives: the engine goes into the
// only place for that and the radio comes on. A dozen of them throw each other out all the time, and the sound
// stutters. With a passer-by at the wheel they sound like the traffic does.
// And as samp.dll does it, the vehicle is one that drives itself meanwhile (STATUS_PHYSICS): only those have the
// sound of a helicopter's rotor and engine; the others want the one place of the player's own.
void __fastcall hk_vehicle_audio(uintptr_t audio) {
    const uintptr_t vehicle = field<uintptr_t>(audio, off::kVehicleAudioOwner);
    // An engine the server has stopped is silent, as in SA-MP: the game starts it again now and then (getting in,
    // its own driving), and its sound would run on till the next frame of ours took it back. Off before the sound.
    if (vehicle && car::engine(vehicle) && vehicles::engine_wish(vehicle) == 0) {
        field<uint8_t>(vehicle, off::kVehicleEngine) &= static_cast<uint8_t>(~0x10);
        static int told = 0;
        if (told < 20 && ++told) SLOG("remote: vehicle %d had its engine running against the server: off before its sound",
                                      vehicles::id_of(vehicle));
    }
    const uintptr_t driver = vehicle ? field<uintptr_t>(vehicle, off::kVehicleDriver) : 0;
    if (!driver || driver == ped::local() || field<uint32_t>(driver, off::kPedType) > 1) {
        if (vehicle && driver != ped::local() && field<int8_t>(audio, off::kAudioKind) == off::kAudioHelicopter)
            return empty_heli_audio(audio, vehicle);
        o_vehicle_audio(audio);
        // A helicopter sounds by its rotor, and the game starts those sounds again as soon as they are gone: stopped
        // twice a second they stuttered for as long as the engine was off. They fade by themselves, see rotor.h.
        if (driver && driver == ped::local() && car::kind(vehicle) != car::Kind::Heli) {
            if (!car::engine(vehicle)) enginesound::end_old(audio);
            quiet_stopped_engine(audio, vehicle);
        }
        return;
    }
    const uint32_t type = field<uint32_t>(driver, off::kPedType);
    uint8_t& state = field<uint8_t>(vehicle, off::kEntityStatus);
    const uint8_t was = state;
    field<uint32_t>(driver, off::kPedType) = off::kPedTypeCivilian;
    if (was >> 3 != off::kStatusWrecked) state = static_cast<uint8_t>((was & 7) | off::kStatusPhysics << 3);
    o_vehicle_audio(audio);
    if (was >> 3 != off::kStatusWrecked) state = was;
    field<uint32_t>(driver, off::kPedType) = type;
}

// --- the second player slot ---------------------------------------------------------------------

// Creating and removing a player ped puts group 0, the local player's, under that ped. Put ours back.
void restore_local_group() {
    const int32_t me = ped::handle_of(ped::local());
    if (me < 0) return;
    native::Command get(0x07AF);  // get_player_group
    get.i(0).out().run();
    const int32_t group = get.out_int();
    if (!native::Command(0x07FD).i(group).run()) {  // does_group_exist
        native::Command make(0x062F);               // create_group
        make.i(5).out().run();
        if (make.out_int() != group) {
            native::Command(0x0632).i(make.out_int()).run();  // remove_group
            SLOG("remote: the player's group %d is gone", group);
            return;
        }
    }
    native::Command(0x0630).i(group).i(me).run();  // set_group_leader
}

template <size_t... N>
constexpr auto vehicle_hooks(std::index_sequence<N...>) {
    struct Table {
        ControlFn hook[sizeof...(N)];
    };
    return Table{{&hk_vehicle_control<N>...}};
}

}  // namespace

bool install() {
    auto hook = [](const char* name, uintptr_t rva, const char* sig, auto detour, auto& original) {
        return hooks::attach(name, &at<uint8_t>(rva), sig, reinterpret_cast<void*>(detour),
                             reinterpret_cast<void**>(&original));
    };
    hook("CAEVehicleAudioEntity::Service", off::kFnVehicleAudio, off::kSigVehicleAudio, &hk_vehicle_audio,
         o_vehicle_audio);
    bool ok = hook("CPad::GetPedWalkLeftRight", off::kFnPadWalkLR, off::kSigPadWalk, &hk_walk_lr, o_walk_lr);
    ok &= hook("CPad::GetPedWalkUpDown", off::kFnPadWalkUD, off::kSigPadWalk, &hk_walk_ud, o_walk_ud);
    ok &= hook("CPad::GetWeapon", off::kFnPadFire, off::kSigPadFire, &hk_fire, o_fire);
    ok &= hook("CPad::WeaponJustDown", off::kFnPadFireDown, off::kSigPadFire, &hk_fire_down, o_fire_down);
    ok &= hook("CPad::GetCarGunFired", off::kFnPadCarFire, off::kSigPadCarFire, &hk_car_fire, o_car_fire);
    ok &= hook("CPad::GetSprint", off::kFnPadSprint, off::kSigPadSprint, &hk_sprint, o_sprint);
    if (hook("CPlayerPed::ControlButtonSprint", off::kFnSprintButton, off::kSigSprintButton, &hk_sprint_button, o_sprint_button)) {
        constexpr uint8_t kNone[] = {0x45, 0x31, 0xF6, 0x90}, kNothing[] = {0x0F, 0x1F, 0x40, 0x00};  // xor r14d, r14d; nop
        hooks::patch("a bicycle's pedals, gamepad", &at<uint8_t>(off::kPedalsByPad), off::kSigPedalsByPad, kNone, sizeof(kNone));
        hooks::patch("a bicycle's pedals, keyboard", &at<uint8_t>(off::kPedalsByKeys), off::kSigPedalsByKeys, kNothing, sizeof(kNothing));
        hook("CPlayerPed::SetRealMoveAnim", off::kFnRealMoveAnim, off::kSigRealMoveAnim, &hk_real_move_anim, o_real_move_anim);
    }
    if (hooks::check("a bicycle's leap", &at<uint8_t>(off::kFnHopLeaps), off::kSigHopLeaps) &&
        hook("CPad hop of a bicycle", off::kFnPadHop, off::kSigPadHop, &hk_pad_hop, o_pad_hop))
        hook("CBmx::ProcessBunnyHop", off::kFnBunnyHop, off::kSigBunnyHop, &hk_bunny_hop, o_bunny_hop);
    ok &= hook("CPad::GetTarget", off::kFnPadTarget, off::kSigPadTarget, &hk_target, o_target);
    ok &= hook("CPad::GetMeleeAttack", off::kFnPadMelee, off::kSigPadMelee, &hk_melee, o_melee);
    ok &= hook("CPad::GetBlock", off::kFnPadBlock, off::kSigPadBlock, &hk_block, o_block);
    hook("CPad::ExitVehicleJustDown", off::kFnPadEnterDown, off::kSigPadEnterDown, &hk_enter_down, o_enter_down);
    ok &= hook("CPad::JumpJustDown", off::kFnPadJumpDown, off::kSigPadJumpDown, &hk_jump_down, o_jump_down);
    ok &= hook("CPad::DuckJustDown", off::kFnPadDuckDown, off::kSigPadDuckDown, &hk_duck_down, o_duck_down);
    ok &= hook("PlayerControlDucked", off::kFnControlDucked, off::kSigControlDucked, &hk_control_ducked,
               o_control_ducked);
    ok &= hook("PlayerControlFighter", off::kFnControlFighter, off::kSigControlFighter, &hk_control_fighter,
               o_control_fighter);
    ok &= hook("PlayerControlZeldaWeapon", off::kFnControlGun, off::kSigControlGun, &hk_control_gun, o_control_gun);
    ok &= hook("CPad::GetSteeringLeftRight", off::kFnPadSteerLR, off::kSigPadSteerLR, &hk_steer_lr, o_steer_lr);
    ok &= hook("CPad::GetSteeringUpDown", off::kFnPadSteerUD, off::kSigPadSteerUD, &hk_steer_ud, o_steer_ud);
    hook("CHeli::ProcessControlInputs", off::kFnHeliInputs, off::kSigHeliInputs, &hk_heli_inputs, o_heli_inputs);
    ok &= hook("CPad::GetAccelerate", off::kFnPadAccelerate, off::kSigPadPedal, &hk_accelerate, o_accelerate);
    ok &= hook("CPad::GetBrake", off::kFnPadBrake, off::kSigPadPedal, &hk_brake, o_brake);
    ok &= hook("CPad::GetHandBrake", off::kFnPadHandbrake, off::kSigPadHandbrake, &hk_handbrake, o_handbrake);
    ok &= hook("CPad::SpecialBrake", off::kFnPadSpecialBrake, off::kSigPadSpecialBrake, &hk_special_brake,
               o_special_brake);
    ok &= hook("CPad::GetHorn", off::kFnPadHorn, off::kSigPadHorn, &hk_horn, o_horn);
    ok &= hook("CPad::HornJustDown", off::kFnPadHornDown, off::kSigPadHorn, &hk_horn_down, o_horn_down);
    ok &= hook("CVehicle::ProcessSirenAndHorn", off::kFnSirenAndHorn, off::kSigSirenAndHorn, &hk_siren_and_horn,
               o_siren_and_horn);
    constexpr auto vehicle = vehicle_hooks(std::make_index_sequence<kVehicleClasses>());
    for (size_t k = 0; k < kVehicleClasses; ++k) {
        const off::VehicleControl& c = off::kVehicleControls[k];
        ok = ok && hook(c.name, c.rva, c.signature, vehicle.hook[k], o_vehicle_control[k]);
    }
    ok = ok && hook("CPed::RemoveWeaponWhenEnteringVehicle", off::kFnRemoveWeaponEnteringVehicle,
                    off::kSigRemoveWeaponEnteringVehicle, &hk_remove_weapon, o_remove_weapon);
    ok = ok && hook("CTaskSimpleGangDriveBy::MakeAbortable", off::kFnDriveByAbortable, off::kSigDriveByAbortable,
                    &hk_driveby_abortable, o_driveby_abortable);
    ok = ok && hook("CTaskSimpleGangDriveBy aim", off::kFnDriveByAim, off::kSigDriveByAim, &hk_driveby_aim,
                    o_driveby_aim);
    ok = ok && hook("player crouch bones", off::kFnCrouchBones, off::kSigCrouchBones, &hk_crouch_bones,
                    o_crouch_bones);
    ok = ok && hook("CTaskSimpleUseGun::SetPedPosition", off::kFnGunSetPedPosition, off::kSigGunSetPedPosition,
                    &hk_gun_position, o_gun_position);
    airborne::install();
    // Last: it uses all of the above.
    ok = ok && hook("CPlayerPed::ProcessControl", off::kFnPlayerProcessControl, off::kSigPlayerProcessControl,
                    &hk_process_control, o_process_control);
    g_installed = ok;
    if (ok) second_pad_off() = 1;
    SLOG("remote: native players %s", ok ? "ready" : "not available");
    return ok;
}

bool available() { return g_installed; }

const uint16_t* running_keys() { return g_active ? &g_active->drive.keys : nullptr; }

namespace {
bool remove_ped_safely(Player* p);
}

Player* create(int skin, float x, float y, float z, float heading) {
    uintptr_t& second = second_player();
    if (second || !ped::pool_has_room() || !ped::local()) return nullptr;
    uint8_t& state = second_player_state();
    const uint8_t old_state = state;
    native::Command make(0x0053);  // create_player
    make.i(1).f(x).f(y).f(z).out().run();
    const uintptr_t ped = second;
    const int32_t handle = ped ? ped::handle_of(ped) : -1;
    if (make.out_int() != 1 || handle < 0) {
        SLOG("remote: create_player failed (%d, ped %p, handle %d)", make.out_int(), reinterpret_cast<void*>(ped),
             handle);
        if (ped) native::Command(0x06DF).i(1).run();  // delete_player
        second = 0;
        state = old_state;
        restore_local_group();
        return nullptr;
    }
    // The next player gets the same slot, so this one takes its data along.
    auto* p = new Player();
    p->ped = ped;
    p->handle = handle;
    std::fill(std::begin(p->skills), std::end(p->skills), 999.0f);  // as samp.dll begins (0x98290)
    memcpy(p->data, &at<uint8_t>(off::kPlayers + off::kPlayerInfoSize + off::kPlayerInfoData), sizeof(p->data));
    field<uint8_t*>(ped, off::kPedPlayerData) = p->data;
    second = 0;
    state = old_state;
    restore_local_group();
    // set_char_proofs: only against explosions, as samp.dll makes them (0xab580). A ped that is proof against bullets does
    // not flinch, and the game never gets to where the hit is told to the server.
    native::Command(0x02AB).i(handle).i(0).i(0).i(1).i(0).i(0).run();
    native::Command(0x0446).i(handle).i(0).run();  // set_char_suffers_critical_hits: a katana does not take its head off
    if (skin != 0 && !set_skin(p, skin)) {
        // Its model is half made: out of the world with it. Should even that fail, it stays, broken and unprocessed,
        // until it is made again.
        if (remove_ped_safely(p)) {
            delete p;
            return nullptr;
        }
        g_players.push_back(p);
        return p;
    }
    ped::set_position(ped, {x, y, z});
    ped::set_heading(ped, wrap(heading * kPi / 180.0f));
    g_players.push_back(p);
    return p;
}

namespace {

void remove_ped(Player* p) {
    if (ped::in_vehicle(p->ped)) car::take_out(p->ped, ped::position(p->ped));
    uintptr_t& second = second_player();
    const uintptr_t old = second;
    uint8_t& state = second_player_state();
    const uint8_t old_state = state;
    second = p->ped;
    native::Command(0x06DF).i(1).run();  // delete_player
    second = old == p->ped ? 0 : old;
    state = old_state;
}

// False: the game's code failed on it (a broken ped).
bool remove_ped_safely(Player* p) {
    __try {
        remove_ped(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void destroy(Player* p) {
    if (!p) return;
    set_carried(*p, 0);
    g_players.erase(std::remove(g_players.begin(), g_players.end(), p), g_players.end());
    bool still_there = false;
    if (alive(p)) {
        const uintptr_t old = second_player();
        const uint8_t old_state = second_player_state();
        if (!remove_ped_safely(p)) {
            second_player() = old == p->ped ? 0 : old;
            second_player_state() = old_state;
            SLOG("remote: the game failed removing ped %d", p->handle);
        }
        still_there = ped::from_handle(p->handle) == p->ped;
        restore_local_group();
    }
    if (still_there) {
        SLOG("remote: ped %d was not removed", p->handle);
        return;  // it still uses our data block
    }
    delete p;
}

namespace {

void run_set_player_model(int skin) { native::Command(0x09C7).i(1).i(skin).run(); }  // set_player_model

// False: the game's code failed on it (an access violation, caught here so the game goes on).
bool set_player_model_safely(int skin) {
    __try {
        run_set_player_model(skin);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool set_skin(Player* p, int skin) {
    if (!alive(p)) return false;
    if (ped::in_vehicle(p->ped)) car::take_out(p->ped, ped::position(p->ped));  // it gets back in by itself
    uintptr_t& second = second_player();
    const uintptr_t old = second;
    second = p->ped;
    const bool ok = set_player_model_safely(skin);
    second = old;
    if (!ok) {
        p->broken = true;  // made again, in another skin
        skins::failed(skin);
        SLOG("remote: the game failed to put skin %d on a player ped", skin);
        return false;
    }
    p->skin = skin;
    return true;
}

void set_area(Player* p, int area) {
    if (alive(p)) field<uint8_t>(p->ped, off::kEntityArea) = static_cast<uint8_t>(area);
}

bool alive(const Player* p) { return p && ped::from_handle(p->handle) == p->ped; }

void kill(Player* p) {
    if (!alive(p) || p->dead) return;
    p->dead = true;
    native::Command(0x02AB).i(p->handle).i(0).i(0).i(0).i(0).i(0).run();  // no proofs: it may die now
    native::Command(0x0223).i(p->handle).i(0).run();                     // set_char_health 0: the game's death
}

bool dead(const Player* p) { return p && p->dead; }

bool broken(const Player* p) { return p && p->broken; }

uintptr_t ped(const Player* p) { return p ? p->ped : 0; }

void peds(std::vector<uintptr_t>& out) {
    out.clear();
    for (const Player* p : g_players)
        if (alive(p) && !p->broken) out.push_back(p->ped);
}

bool may_fall(uintptr_t ped) {
    const Player* p = find(ped);
    return !p || p->dead || !p->on_foot || (!p->carried && (p->flight.falls() || p->last.vz < kFalls));
}

int carried(uintptr_t ped) {
    for (const Player* p : g_carried)
        if (p->ped == ped) return p->carried;
    return 0;
}

void carry() {
    for (Player* p : g_carried) {
        if (!alive(p) || p->broken || !surfing::carries(p->stand)) continue;
        const aboard::Place to = surfing::place(p->stand, ped::position(p->ped));
        ped::set_position(p->ped, to.position);
        ped::set_speed(p->ped, to.speed);
        ped::set_heading(p->ped, p->walk.keys & kKeyAim ? ped::heading(p->ped) : to.heading);
        // For the game there is nothing under it. It stands all the same, until its owner jumps.
        uint32_t& flags = field<uint32_t>(p->ped, off::kPedFlags);
        flags = aloft(p->last) ? flags & ~off::kPedStanding : flags | off::kPedStanding;
        ped::update_actor(p->ped);
    }
}

void sync(Player* p, const net::FootSync& s, uint64_t received_us) {
    if (!p) return;
    const bool moves = s.left_right != 0 || s.up_down != 0, moved = p->last.left_right != 0 || p->last.up_down != 0;
    // One that something else moves, an animation or ice, does not slow down without the keys.
    p->stops = !moves && p->track.any && (moved || (p->stops && std::hypot(s.vx, s.vy) < kSlower * std::hypot(p->last.vx, p->last.vy)));
    p->flight.packet({s.anim_id, s.vz, (s.keys & ~p->last.keys & kKeyJump) != 0, s.special_action == kActionJetpack,
                      static_cast<double>(received_us) / kTickUs});
    p->frozen.packet(moves, std::hypot(s.vx, s.vy, s.vz), stands(s), static_cast<double>(received_us) / 1e6);
    p->last = s;
    const float half = sync_heading(*p) / 2;
    follow::add(p->track, {{s.x, s.y, s.z}, {std::cos(half), 0, 0, std::sin(half)}, {s.vx, s.vy, s.vz}},
                static_cast<double>(received_us) / kTickUs, follow::kWalks, p->flight.took());
    surfing::packet(p->stand, p->says, s, 2 * half, p->track.due, std::fmod(static_cast<float>(p->handle) * 0.618f, 1.0f));
    p->riding = p->out = false;
    p->received_us = received_us;
    p->have_sync = true;
}

namespace {

// What both kinds of packets from inside a vehicle have in common.
template <typename Sync>
void sync_inside(Player* p, const Sync& s, uint64_t received_us) {
    p->last = net::FootSync();
    p->track = {};
    p->flight = {};
    p->frozen = {};
    p->stops = false;
    p->stand = {};
    p->last.x = s.x;
    p->last.y = s.y;
    p->last.z = s.z;
    p->last.health = s.health;
    p->last.armour = s.armour;
    p->last.weapon = s.weapon;
    p->riding = true;
    p->received_us = received_us;
    p->have_sync = true;
}

}  // namespace

void sync(Player* p, const net::CarSync& s, uint64_t received_us) {
    if (!p) return;
    sync_inside(p, s, received_us);
    p->car = s;
    p->out = false;
}

void sync(Player* p, const net::PassengerSync& s, uint64_t received_us) {
    if (!p) return;
    sync_inside(p, s, received_us);
    p->car = net::CarSync();
    p->out = s.drive_by;
    p->out_keys = s.keys;
}

void set_busy(Player* p, bool busy) {
    if (p) p->busy = busy;
}

bool busy(const Player* p) { return p && p->busy; }

void aim(Player* p, const net::AimSync& a, uint64_t received_us) {
    if (!alive(p) || p->broken) return;
    const bool begins = !p->aimed || p->aim.camera_mode == off::kCamModeFollowPed;
    p->aim = a;
    if (!(std::fabs(a.pitch) <= 100.0f)) p->aim.pitch = 0.0f;
    p->aimed = true;
    const double now = static_cast<double>(received_us) / kTickUs;
    const Vec3 at = !p->riding && p->track.any ? follow::walk(p->track, now, p->stops, false).position : ped::position(p->ped);
    const follow::Look seen = follow::look_of({a.fx, a.fy, a.fz}, {a.x, a.y, a.z}, p->aim.pitch, at);
    const float off = std::sqrt(seen.from.x * seen.from.x + seen.from.y * seen.from.y + seen.from.z * seen.from.z);
    if (a.camera_mode != off::kCamModeFollowPed && off < kCameraReach && std::isfinite(seen.heading + seen.up))
        follow::look(p->gaze, seen, now, begins);
    else
        p->gaze.any = false;
    if (p->riding && !p->out) return;  // its gun is put away
    // How its weapon is loaded (0x12080): it reloads when its owner does.
    const int slot = field<int8_t>(p->ped, off::kPedWeaponSlot);
    if (slot < 0 || slot >= off::kWeaponSlots) return;
    const uintptr_t weapon = p->ped + off::kPedWeapons + static_cast<uintptr_t>(slot) * off::kWeaponSize;
    int32_t& clip = field<int32_t>(weapon, off::kWeaponClip);
    if (a.weapon == net::AimSync::kReloading) field<int32_t>(weapon, off::kWeaponState) = 2;
    else if (a.weapon == net::AimSync::kLoaded) clip = std::max(clip, 2);
    else clip = a.weapon;
}

void set_skill(Player* p, int skill, int level) {
    if (p && skill >= 0 && skill < off::kWeaponSkillCount) p->skills[skill] = static_cast<float>(std::clamp(level, 0, 999));
}

void set_pose(Player* p, poses::Pose pose) {
    if (p) p->pose = pose;
}

bool plays(uintptr_t ped) { return ped && find(ped); }

gunvoice::Gun* gun(uintptr_t ped) {
    Player* p = ped ? find(ped) : nullptr;
    return p ? &p->gun : nullptr;
}

namespace {

bool run_safely(void (*fn)(uintptr_t ped, void* context), uintptr_t ped, void* context) {
    __try {
        fn(ped, context);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

bool as_shooter(Player* p, void (*fire)(uintptr_t ped, void* context), void* context) {
    if (!alive(p) || p->broken || p->dead || !p->have_sync || g_active) return false;
    View view;
    enter_view(view, *p, sync_heading(*p), true);
    const bool ok = run_safely(fire, p->ped, context);
    leave_view(view);
    if (!ok) {
        p->broken = true;
        SLOG("remote: the game failed on a shot of player ped %d, it gets a new one", p->handle);
    }
    return ok;
}

void hold_back(uint16_t keys) { g_held_back = keys; }

LocalInput local_input() { return net::now_us() - g_local_at < kInputStaleUs ? g_local : LocalInput(); }

}  // namespace sampde::remote
