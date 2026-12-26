#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net/bitstream.h"

namespace sampde::net {

namespace msg {  // net/messages.h
struct Vec;
struct AttachedObject;
}  // namespace msg

struct SpawnInfo {
    uint8_t team = 255;
    uint32_t skin = 0;
    float x = 0, y = 0, z = 0, rot = 0;
    uint32_t weapons[3] = {};
    uint32_t ammo[3] = {};
};

// What somebody on foot stands on when that moves, and where there: whoever sees them puts them at that place on it.
struct Surf {
    static constexpr uint16_t kObjects = 2000;  // from here on objects, below it vehicles
    static constexpr uint16_t kEnd = 3000;
    uint16_t on = 0;                            // 0 = on nothing of the kind
    float x = 0, y = 0, z = 0;                  // from its middle to the right, to the front and up
};

// Another player's on-foot state, as the server relays it (packet 207).
struct FootSync {
    float x = 0, y = 0, z = 0;
    float qw = 1, qx = 0, qy = 0, qz = 0;  // the ped's rotation
    float vx = 0, vy = 0, vz = 0;          // game units per frame (1/50 s)
    uint8_t health = 100, armour = 0;
    uint8_t weapon = 0, special_action = 0;
    uint16_t keys = 0;
    int16_t left_right = 0, up_down = 0;
    uint16_t anim_id = 0, anim_flags = 0;
    Surf surf;

    // Degrees, 0 = north, counter-clockwise like the game. SA-MP's quaternions are conjugated: a turn by h
    // about Z is (cos h/2, 0, 0, -sin h/2), see refs/open.mp/SDK/include/gtaquat.hpp.
    float heading() const;
    void set_heading(float degrees);
};

// The state of a vehicle and its driver: how the server relays another driver (packet 200), and ours.
struct CarSync {
    uint16_t vehicle = 0;
    uint16_t keys = 0;
    int16_t left_right = 0, up_down = 0;
    float qw = 1, qx = 0, qy = 0, qz = 0;  // the vehicle's rotation, conjugated like in FootSync
    float x = 0, y = 0, z = 0;
    float vx = 0, vy = 0, vz = 0;          // game units per frame (1/50 s)
    float car_health = 1000;
    uint8_t health = 100, armour = 0;
    uint8_t weapon = 0;
    uint8_t extra_key = 0;                 // 1 = Y, 2 = N, 3 = H
    bool siren = false;
    bool gear_up = false;                  // planes
    uint32_t special = 0;                  // thrust angle of the Hydra, or the speed of a train
    uint16_t trailer = 0;                  // 0 = none
};

// Somebody on a passenger seat (packet 211).
struct PassengerSync {
    uint16_t vehicle = 0;
    uint8_t seat = 1;        // 1 = next to the driver
    bool drive_by = false;   // leans out of the window
    bool cuffed = false;
    uint8_t weapon = 0;
    uint8_t extra_key = 0;
    uint8_t health = 100, armour = 0;
    int16_t left_right = 0, up_down = 0;
    uint16_t keys = 0;
    float x = 0, y = 0, z = 0;
};

// A vehicle nobody drives, as one player has it: the one nearest to it, or the first passenger in it (packet 209).
struct EmptySync {
    uint16_t vehicle = 0;
    uint8_t seat = 0;                         // where that player sits in it, 0 = not inside
    float right[3] = {1, 0, 0}, front[3] = {0, 1, 0};
    float x = 0, y = 0, z = 0;
    float vx = 0, vy = 0, vz = 0;             // game units per frame (1/50 s)
    float tx = 0, ty = 0, tz = 0;             // how it turns, radians per frame
    float health = 1000;
};

// A trailer, as the player who pulls it has it (packet 210).
struct TrailerSync {
    uint16_t vehicle = 0;                     // 0 = none
    float x = 0, y = 0, z = 0;
    float qw = 1, qx = 0, qy = 0, qz = 0;     // conjugated like in FootSync
    float vx = 0, vy = 0, vz = 0;
    float tx = 0, ty = 0, tz = 0;
};

// Where a player's camera is and looks, and how its weapon aims (packet 203). The numbers are the ones samp.dll sends.
struct AimSync {
    uint8_t camera_mode = 4;           // SA's eCamMode: 4 behind the player, 53 aiming, 7 sniper scope
    float fx = 0, fy = 1, fz = 0;      // the way the camera looks
    float x = 0, y = 0, z = 0;         // where it is
    float pitch = 0;                   // how far up the ped looks with its weapon, radians
    uint8_t zoom = 63;                 // 0..63: a view of 35..70 degrees
    enum : uint8_t { kEmpty, kLastBullet, kLoaded, kReloading };
    uint8_t weapon = kEmpty;           // the weapon in its hands
    uint8_t aspect = 85;               // the screen's width / height, 0..255: 1..2

    float fov() const { return 35.0f + 35.0f * static_cast<float>(zoom) / 63.0f; }
    float ratio() const { return 1.0f + static_cast<float>(aspect) / 255.0f; }
    void set_view(float fov, float ratio);
};

// One shot of a player (packet 206): what it hit.
struct BulletSync {
    enum : uint8_t { kNothing, kPlayer, kVehicle, kObject, kPlayerObject };
    uint8_t hit = kNothing;
    uint16_t id = 0xFFFF;              // of what was hit
    float from[3] = {};                // where the line of the shot starts: the camera or the hand, not the muzzle
    float to[3] = {};                  // where it ended
    float offset[3] = {};              // the same from the middle of what was hit, turned with it
    uint8_t weapon = 0;
};

// What the camera looks at (RPC 168), 0xFFFF: nothing of the kind.
struct CameraTarget {
    uint16_t object = 0xFFFF, vehicle = 0xFFFF, player = 0xFFFF, actor = 0xFFFF;
    bool operator==(const CameraTarget& o) const {
        return object == o.object && vehicle == o.vehicle && player == o.player && actor == o.actor;
    }
    bool operator!=(const CameraTarget& o) const { return !(*this == o); }
};

// Server settings that come with the join (RPC InitGame).
struct ServerInfo {
    bool name_tags = true;
    bool name_tags_through_walls = false;  // DisableNameTagLOS: SA-MP hides the tags behind walls unless it is called
    float name_tag_distance = 70.0f;
    bool zone_names = false;          // EnableZoneNames
    bool cj_walk = false;             // UsePlayerPedAnims: every skin walks like CJ
    uint32_t player_markers = 1;      // ShowPlayerMarkers: 0 none, 1 everybody, 2 the players near us
    uint8_t vehicle_models[212] = {};  // the models 400..611 the server uses
    uint32_t classes = 0;             // AddPlayerClass: how many there are to choose from
    bool stunt_bonus = false;
    bool interior_markers = true;     // the game's own yellow entrance markers
    bool manual_engine = false;       // the server switches engines and lights
    uint32_t foot_rate = 30, car_rate = 30, weapon_rate = 30;  // ms between syncs
    uint32_t lag_comp = 1;  // the server's lagcompmode, SA-MP's ShotCompMode
    float gravity = 0.008f;              // SetGravity
    bool vehicle_friendly_fire = false;  // EnableVehicleFriendlyFire: SA-MP's name for it, it PROTECTS: see damage.h
};

// Something the server wants the game to show or do.
struct GameEvent {
    enum class Kind : uint8_t {
        Chat,          // colour = 0xRRGGBB, text
        Spawn,         // put the local player into the world: spawn
        SpawnInfo,     // where the next spawn will be: spawn
        ChooseClass,   // the player has not spawned and may choose a class: after the join, or a death if the server asks
        Class,         // the answer to request_class(): i[0] = it may be taken, spawn
        SpawnRefused,  // the answer to request_spawn(), if it is not a Spawn
        SetPos,        // f[0..2]
        SetFacing,     // f[0] degrees
        CameraBehind,  //
        CameraPos,     // f[0..2]
        CameraLookAt,  // f[0..2]
        SetHealth,     // f[0]
        SetArmour,     // f[0]
        Controllable,  // i[0] = 0/1
        SetSkin,       // i[0] = model
        SetTime,       // i[0] = hour, i[1] = minute
        SetWeather,    // i[0]
        SetInterior,   // i[0]
        GiveWeapon,    // i[0] = weapon, i[1] = ammo
        ResetWeapons,  //
        GiveMoney,     // i[0]
        ResetMoney,    //
        GameText,      // text, i[0] = time ms, i[1] = style
        Joined,        // text = server name, server = its settings
        Left,          // the session ended, nothing of the server's stays: text = reason
        Closed,        // the server closed the connection while we were in its world, which stays as it is
        Dialog,        // i[0] = id (-1 hides), i[1] = style, text = body, strings = title, button 1, 2
        PlayerAdd,     // another player streamed in: i[0] = id, spawn = team, skin, position, rot; colour; text = name
        PlayerRemove,  // i[0] = id: streamed out or left
        PlayerSync,    // i[0] = id, foot
        PlayerDrive,   // i[0] = id, car
        PlayerRide,    // i[0] = id, ride
        VehicleEmpty,  // i[0] = the player who tells, empty
        VehicleTowed,  // i[0] = the player who pulls it, towed
        PlayerAim,     // i[0] = id, aim
        PlayerShot,    // i[0] = id, shot
        PlayerSkin,    // i[0] = id, i[1] = skin
        World,         // any other RPC of net/messages.h: i[0] = its id, data = its payload
        Kill,          // a line of the kill list: i[0] = the reason, strings = killer, victim, colour and i[1] = theirs 0xRRGGBBAA
        Markers,       // packet ID_MARKERS_SYNC: data = what follows its id
    };
    Kind kind = Kind::Chat;
    uint32_t colour = 0;
    std::string text;
    bool own = false;  // Chat: not of the server, a text of the client itself, UTF-8
    float f[3] = {};
    int32_t i[2] = {};
    std::string strings[3];
    SpawnInfo spawn;
    FootSync foot;
    CarSync car;
    PassengerSync ride;
    EmptySync empty;
    TrailerSync towed;
    AimSync aim;
    BulletSync shot;
    ServerInfo server;
    BitStream data;
    uint64_t time_us = 0;  // of a sync packet: when it came, see net/clock.h
};

// Local player, for our sync. Written by the game thread.
struct LocalState {
    float x = 0, y = 0, z = 0;
    float heading = 0;  // degrees
    float vx = 0, vy = 0, vz = 0;  // game units per frame
    float health = 100, armour = 0;
    uint16_t keys = 0;
    int16_t left_right = 0, up_down = 0;
    uint8_t weapon = 0;
    uint8_t special_action = 0;  // SPECIAL_ACTION_*, 1 = crouching
    uint8_t extra_key = 0;       // 1 = Y, 2 = N, 3 = H
    uint16_t anim_id = 0, anim_flags = 0;  // the animation it plays, see net/animations.h
    Surf surf;
    AimSync aim;
    bool has_aim = false;
    bool turret = false;         // it drives one with a gun of its own: its aim goes out with every packet

    int vehicle = -1;            // the server vehicle it sits in
    uint8_t seat = 0;            // 0 = it drives
    bool drive_by = false;
    CarSync car;                 // while it drives: rotation, position, speed, car_health, siren, gear, trailer
    TrailerSync trailer;         // and the one with car.trailer
};

// Everybody on the server, for the score board and the kill list.
struct PlayerRow {
    int id = 0;
    std::string name;
    uint32_t colour = 0xFFFFFFFF;  // 0xRRGGBBAA
    int32_t score = 0;
    uint32_t ping = 0;
    bool npc = false;
    bool me = false;
};

// How the connection is doing, once a second, for the F5 panel.
struct NetSummary {
    bool online = false;
    uint32_t ping = 0;               // ms
    double in_kb = 0, out_kb = 0;    // per second
    uint64_t received = 0, lost = 0;  // messages of the server since we connected
    uint64_t sent = 0, resent = 0;    // our own
    uint64_t queued = 0;              // of them, not sent yet
};

struct SessionConfig {
    std::string host = "127.0.0.1";
    uint16_t port = 7777;
    std::string name = "Player";
    std::string password;
    std::string client_version = "R2";
    bool auto_spawn = false;  // nobody is there to choose a class (tools): take the first one
};

// One SA-MP session on its own network thread. Events go to the game thread through
// poll(); the game thread reports back with notify_spawned() and set_local_state().
class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void start(const SessionConfig& cfg);
    void stop();
    bool running() const { return thread_.joinable(); }

    void poll(std::vector<GameEvent>& out);
    void notify_spawned();
    void request_class(int index);  // the class selection asks for each one it shows
    void request_spawn();           // and to spawn as the one it shows
    void choose_class_after_death();  // F4: the selection comes again, as when the server asks for it
    void set_local_state(const LocalState& s);
    void send_chat(const std::string& text);
    // response: 1 = first button, 0 = second button or Esc; list_item -1 when there is no list
    void send_dialog_response(int id, int response, int list_item, const std::string& text);
    void send_enter_vehicle(int vehicle, bool as_passenger);  // the local player starts to get in
    void send_exit_vehicle(int vehicle);                      // and out
    void send_vehicle_death(int vehicle);
    void send_vehicle_damage(int vehicle, uint32_t panels, uint32_t doors, uint8_t lights, uint8_t tyres);

    // The local player died: no sync until respawn(), and respawn() once the game has put it back.
    void send_death(int reason, int killer);  // reason: weapon, 255 = unknown; killer: player id or 0xFFFF
    void respawn();
    // RPC 115, OnPlayerTakeDamage (taken) or OnPlayerGiveDamage: SA-MP tells every hurt of the local player, and
    // servers that count the health themselves believe in no death they did not see coming. See game/damage.h.
    void send_damage(bool taken, int player, float amount, int weapon, int bodypart);
    void send_damage_to_actor(int actor, float amount, int weapon, int bodypart);  // RPC 177, OnPlayerGiveDamageActor
    void send_stats(int32_t money, int32_t drunk_level);
    struct WeaponSlot {
        uint8_t weapon = 0;
        uint16_t ammo = 0;
    };
    // The slots that changed since the last time (bit n: slot n), and the player and the actor we aim at, 0xFFFF: none.
    void send_weapons(const WeaponSlot (&slots)[13], uint32_t changed, int player, int actor);
    void send_shot(const BulletSync& shot);  // before the damage it does: the server checks one against the other
    void send_empty(const EmptySync& vehicle);  // where a vehicle nobody drives is, see game/adrift.h
    void send_interior(int interior);       // the player went through an entrance by itself
    void send_pickup(int pickup);           // it picked up one of the server's pickups
    void send_textdraw_click(int textdraw); // 0xFFFF: the selection was cancelled
    void request_scores();                  // for the score board: players() has them a moment later
    std::vector<PlayerRow> players();
    void send_click_player(int player, int source);  // chosen in the score board: source 0
    void send_click_map(float x, float y, float z);  // the mark the player put on the map of the menu
    void send_menu_row(int row);  // chosen in the server's menu
    void send_menu_left();        // or the menu was left without
    // What became of an object or of something worn in the editor: 0 = cancelled, 1 = saved, 2 = on the way.
    void send_edited(int answer, bool player_object, int object, const msg::Vec& at, const msg::Vec& degrees);
    void send_edited(int answer, int slot, const msg::AttachedObject& worn);
    void send_chosen(int object, int model, const msg::Vec& at);  // clicked after SelectObject
    void send_camera_target(const CameraTarget& target);  // what the camera looks at, for a server that has asked
    void send_rcon(const std::string& command);       // CP1251
    NetSummary net_summary();
    int my_id() const { return my_id_.load(); }  // -1 until the server gave us one
    bool accepted() const { return accepted_.load(); }  // the server has let us connect, joining comes next

private:
    void run();
    void queue_rpc(uint8_t id, BitStream&& data);
    void queue_packet(BitStream&& data);
    void push(GameEvent&& e);
    void chat(uint32_t colour, const std::string& text);  // the client's own, UTF-8

    SessionConfig cfg_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> my_id_{-1};
    std::atomic<bool> accepted_{false};

    std::mutex mu_;  // guards the fields below
    NetSummary summary_;
    std::vector<GameEvent> events_;
    bool spawned_ = false;
    bool have_local_ = false;
    uint64_t local_at_ = 0;  // now_ms() of the last set_local_state: the game sends nothing while it is paused
    LocalState local_;
    uint16_t tapped_keys_ = 0;  // pressed since the last sync, even if let go by now
    std::vector<std::string> chat_out_;
    struct DialogResponse {
        int id, response, list_item;
        std::string text;
    };
    std::vector<DialogResponse> dialog_out_;
    struct Rpc {
        uint8_t id;
        BitStream data;
    };
    std::vector<Rpc> rpc_out_;
    std::vector<BitStream> packet_out_;
    std::vector<BitStream> shot_out_;
    std::vector<BitStream> empty_out_;
    std::vector<PlayerRow> rows_;  // the network thread's list of players, copied for players()
    bool died_ = false;    // the game thread reported our death
    bool respawn_ = false;  // and that the game has put us back
    bool force_class_ = false;  // choose_class_after_death()
};

// gpci-style client key: a hex number divisible by 1001, stable for this machine.
std::string make_client_key();

}  // namespace sampde::net
