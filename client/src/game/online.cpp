#include "game/online.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <thread>
#include <mutex>
#include <string>
#include <vector>

#include "audio.h"
#include "config.h"
#include "crashlog.h"
#include "debuglog.h"
#include "game/acting.h"
#include "game/actors.h"
#include "game/arrival.h"
#include "game/bridge.h"
#include "game/bones.h"
#include "game/buildings.h"
#include "game/camera.h"
#include "game/cameratarget.h"
#include "game/car.h"
#include "game/commands.h"
#include "game/crowd.h"
#include "game/damage.h"
#include "game/edit.h"
#include "game/localplayer.h"
#include "game/entrances.h"
#include "game/firstperson.h"
#include "game/gangzones.h"
#include "game/gravity.h"
#include "game/mapmark.h"
#include "game/grass.h"
#include "game/native.h"
#include "game/materials.h"
#include "game/memory.h"
#include "game/modeltable.h"
#include "game/music.h"
#include "game/objects.h"
#include "game/offsets.h"
#include "game/pakindex.h"
#include "game/orders.h"
#include "game/ped.h"
#include "game/pickups.h"
#include "game/pool.h"
#include "game/radar.h"
#include "game/remote.h"
#include "game/riders.h"
#include "game/rotation.h"
#include "game/sacamera.h"
#include "game/shotrules.h"
#include "game/shots.h"
#include "game/skins.h"
#include "game/sky.h"
#include "game/tags.h"
#include "game/vehicles.h"
#include "game/walkstyle.h"
#include "game/ue.h"
#include "game/worn.h"
#include "game/world.h"
#include "game/worldmap.h"
#include "perf.h"
#include "hooks.h"
#include "input.h"
#include "lang.h"
#include "log.h"
#include "net/clock.h"
#include "net/messages.h"
#include "game/gamefiles.h"
#include "settings.h"
#include "ui/menu.h"
#include "ui/netstats.h"
#include "ui/safont.h"
#include "ui/scoreboard.h"
#include "ui/classic.h"
#include "ui/sprites.h"
#include "ui/utexture.h"
#include "ui/text.h"
#include "ui/textdraws.h"
#include "ui/txd.h"
#include "net/netlog.h"
#include "net/samp.h"
#include "ui/chat.h"
#include "ui/classselect.h"
#include "ui/dialog.h"
#include "ui/kills.h"
#include "ui/loading.h"
#include "ui/servermenu.h"

namespace sampde::online {
namespace {

using lang::Id;
using lang::tr;

// A script command waiting for the bridge: the script runs one per frame.
struct Cmd {
    int32_t code;
    int32_t arg[5];  // raw 32-bit values: float bits or ints, per command
};

// Never deleted: at process exit Windows has already killed the network thread.
net::Session* g_session = nullptr;
std::deque<Cmd> g_cmds;
// Queued: the spawn command waits in g_cmds; Issued: the script is spawning the player.
enum class SpawnState { None, Queued, Issued, Done } g_spawn = SpawnState::None;
bool g_been_in_world = false;  // since we joined: things around us stay while we respawn
net::SpawnInfo g_spawn_info;    // of the spawn under way: its weapons come once the player is there

int32_t bits_of(float f) {
    int32_t i;
    memcpy(&i, &f, sizeof(i));
    return i;
}

float float_of(int32_t i) {
    float f;
    memcpy(&f, &i, sizeof(f));
    return f;
}

// The network thread's copies of chat lines are left out: the chat logs them itself, readable.
void net_log(const char* line) {
    if (strncmp(line, "chat: ", 6) != 0) SLOG("%s", line);
}

// --- remote players ---------------------------------------------------------------------------

constexpr int kFallbackSkin = 7;          // a plain ped, when the player's skin does not load
constexpr ULONGLONG kCreateTimeoutMs = 4000;
constexpr ULONGLONG kWalkEveryMs = 200;   // how often a moving char gets a fresh destination
constexpr float kLookAhead = 0.5f;        // seconds of movement the destination leads the sync by

constexpr int kNoTeam = 255;

constexpr std::array<int, 11> all_skills() {  // what samp.dll takes for granted (0x98290)
    std::array<int, 11> s{};
    for (int& level : s) level = 999;
    return s;
}

struct Remote {
    bool streamed = false;  // the server shows us this player
    int slot = -1;
    int skin = 0;
    int team = kNoTeam;
    bool skin_changed = false;
    std::string name;
    uint32_t rgb = 0xFFFFFF;
    net::FootSync sync;    // in a vehicle only its place, health, armour and weapon
    net::CarSync car;
    net::PassengerSync ride;
    enum class From { Foot, Wheel, Seat } from = From::Foot;  // which of them came last
    bool silent = false;   // none of them has come since it is in view
    ULONGLONG sync_time = 0;
    uint64_t sync_us = 0;  // the same moment for the native players
    remote::Player* native = nullptr;
    riders::Rider rider;
    acting::Act act;
    net::AimSync aim;
    bool aimed = false;    // `aim` has come
    std::array<int, 11> skills = all_skills();
    int model_asked = -1;  // the model requested for the native player
    ULONGLONG create_time = 0;
    ULONGLONG next_walk = 0;
    bool walking = false;
    float last_heading = 0;
    bool died = false;      // the server says so: its ped plays the death in the scripts' turn
    bool recreate = false;  // it lives again after a death: a fresh ped
};

// A bullet of another player's, until it is its turn. Late ones would be seen as shots nobody fires any more.
struct Shot {
    int by = -1;
    ULONGLONG at = 0;
    double due = 0;  // see shots::came
    net::BulletSync bullet;
};
constexpr ULONGLONG kShotKeptMs = 500;
constexpr size_t kMostShots = 256;
std::vector<Shot> g_shots;

std::string g_server_name;  // CP1251, for the score board
net::ServerInfo g_info;     // what the server said at the join
int g_team = kNoTeam;       // the local player's: only SetPlayerTeam sets it, not the spawn (samp.dll 14390)
constexpr ULONGLONG kPausedAfterMs = 2500;  // no sync for this long: SA-MP's paused sign
constexpr ULONGLONG kGuessMs = 5000;        // a silent player's vehicle comes into view with it, or never
ULONGLONG g_script_at = 0;  // the last turn of the scripts: they stand still while the game is paused
std::map<int, Remote> g_remotes;  // by player id
int g_slot_owner[bridge::kSlotCount];
bool g_slots_ready = false;

int slot_get(int slot, int field) { return bridge::get(bridge::slot_var(slot, field)); }
float slot_getf(int slot, int field) { return bridge::get_float(bridge::slot_var(slot, field)); }
void slot_set(int slot, int field, int32_t v) { bridge::set(bridge::slot_var(slot, field), v); }
void slot_setf(int slot, int field, float v) { bridge::set_float(bridge::slot_var(slot, field), v); }

float angle_diff(float a, float b) {
    float d = std::fmod(std::fabs(a - b), 360.0f);
    return d > 180.0f ? 360.0f - d : d;
}

void slot_target(int s, float x, float y, float z, float heading) {
    slot_setf(s, bridge::kSlotX, x);
    slot_setf(s, bridge::kSlotY, y);
    slot_setf(s, bridge::kSlotZ, z);
    slot_setf(s, bridge::kSlotHeading, heading);
}

void create_char(Remote& r, ULONGLONG now) {
    const int s = r.slot;
    const net::FootSync& f = r.sync;
    const int skin = skins::shown(r.skin);
    slot_set(s, bridge::kSlotSkin, skin >= 0 ? skin : kFallbackSkin);
    slot_target(s, f.x, f.y, f.z, f.heading());
    slot_setf(s, bridge::kSlotPx, f.x);  // until the script reports the real position
    slot_setf(s, bridge::kSlotPy, f.y);
    slot_setf(s, bridge::kSlotPz, f.z);
    slot_set(s, bridge::kSlotCmd, bridge::kSlotCreate);
    r.create_time = now;
    r.walking = false;
    r.last_heading = f.heading();
}

void teleport_char(Remote& r) {
    const net::FootSync& f = r.sync;
    slot_target(r.slot, f.x, f.y, f.z, f.heading());
    slot_set(r.slot, bridge::kSlotCmd, bridge::kSlotTeleport);
    r.walking = false;
    r.last_heading = f.heading();
}

// Follows the synced position: walks or runs after it, teleports when it falls too far behind.
void move_char(Remote& r, ULONGLONG now) {
    const int s = r.slot;
    const net::FootSync& f = r.sync;
    const float dx = f.x - slot_getf(s, bridge::kSlotPx);
    const float dy = f.y - slot_getf(s, bridge::kSlotPy);
    const float dz = f.z - slot_getf(s, bridge::kSlotPz);
    const float dist = std::sqrt(dx * dx + dy * dy);
    const float speed = std::sqrt(f.vx * f.vx + f.vy * f.vy) * 50.0f;  // m/s
    const bool fresh = now - r.sync_time < 1500;
    if (dist > 5.0f || std::fabs(dz) > 3.0f) {
        teleport_char(r);
        return;
    }
    if (speed > 0.4f && fresh) {
        if (dist > 2.5f) {
            teleport_char(r);
            return;
        }
        if (now >= r.next_walk) {
            slot_target(s, f.x + f.vx * 50.0f * kLookAhead, f.y + f.vy * 50.0f * kLookAhead, f.z, f.heading());
            slot_set(s, bridge::kSlotMove, speed < 2.5f ? 4 : speed < 5.5f ? 6 : 7);  // walk, run, sprint
            slot_set(s, bridge::kSlotCmd, bridge::kSlotWalk);
            r.next_walk = now + kWalkEveryMs;
            r.walking = true;
        }
        return;
    }
    if (r.walking || angle_diff(f.heading(), r.last_heading) > 15.0f) {
        slot_setf(s, bridge::kSlotHeading, f.heading());
        slot_set(s, bridge::kSlotCmd, bridge::kSlotStop);
        r.walking = false;
        r.last_heading = f.heading();
        return;
    }
    if (dist > 0.35f) teleport_char(r);
}

// Keeps a char in the world for every player the server streamed in to us. Game thread, every frame.
void update_remotes(bool in_world) {
    if (!g_slots_ready) {
        for (int& owner : g_slot_owner) owner = -1;
        g_slots_ready = true;
    }
    const ULONGLONG now = GetTickCount64();
    for (auto it = g_remotes.begin(); it != g_remotes.end();) {
        Remote& r = it->second;
        const int id = it->first;
        const bool wanted = r.streamed && in_world;
        if (r.slot < 0) {
            if (!r.streamed) {
                it = g_remotes.erase(it);
                continue;
            }
            if (wanted) {
                for (int s = 0; s < bridge::kSlotCount; ++s) {
                    if (g_slot_owner[s] < 0 && slot_get(s, bridge::kSlotState) == 0 &&
                        slot_get(s, bridge::kSlotCmd) == 0) {
                        r.slot = s;
                        g_slot_owner[s] = id;
                        create_char(r, now);
                        SLOG("online: player %d '%s' gets slot %d, skin %d", id, r.name.c_str(), s, r.skin);
                        break;
                    }
                }
            }
            ++it;
            continue;
        }
        const int s = r.slot;
        const int cmd = slot_get(s, bridge::kSlotCmd);
        const int state = slot_get(s, bridge::kSlotState);
        if (cmd != 0) {  // the script has not run the last command yet
            if (cmd == bridge::kSlotCreate && now - r.create_time > kCreateTimeoutMs &&
                slot_get(s, bridge::kSlotSkin) != kFallbackSkin) {
                SLOG("online: skin %d of player %d does not load, using %d", r.skin, id, kFallbackSkin);
                slot_set(s, bridge::kSlotSkin, kFallbackSkin);
            }
            ++it;
            continue;
        }
        if (!wanted || r.skin_changed) {
            if (state != 0) {
                slot_set(s, bridge::kSlotCmd, bridge::kSlotDelete);
                ++it;
                continue;
            }
            r.skin_changed = false;
            if (!wanted) {
                g_slot_owner[s] = -1;
                r.slot = -1;
                if (!r.streamed) {
                    it = g_remotes.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
        }
        if (state == 0) {
            create_char(r, now);  // new skin, or the game removed the char
        } else {
            move_char(r, now);
        }
        ++it;
    }
}

void hand_sync(const Remote& r) {
    if (!r.native) return;
    if (r.from == Remote::From::Wheel) remote::sync(r.native, r.car, r.sync_us);
    else if (r.from == Remote::From::Seat) remote::sync(r.native, r.ride, r.sync_us);
    else remote::sync(r.native, r.sync, r.sync_us);
}

// What a packet from inside a vehicle says about the player itself.
template <typename Sync>
void sync_inside(Remote& r, const Sync& s, uint64_t time_us) {
    r.sync = net::FootSync();
    r.sync.x = s.x;
    r.sync.y = s.y;
    r.sync.z = s.z;
    r.sync.health = s.health;
    r.sync.armour = s.armour;
    r.sync.weapon = s.weapon;
    r.sync_time = GetTickCount64();
    r.sync_us = time_us;
}

// Has another player, or the local one, this seat? By what they say themselves, or `guesses` too.
bool seat_taken(const Remote& but, int vehicle, int seat, bool guesses) {
    const uintptr_t c = vehicles::find(vehicle), me = ped::local();
    if (c && me && car::seat_of(c, me) == seat) return true;
    for (const auto& [id, r] : g_remotes)
        if (&r != &but && r.streamed && (guesses || !r.silent) && r.rider.vehicle == vehicle && r.rider.seat == seat) return true;
    return false;
}

// Sits somebody down of whom nothing is known but a place, see seats::guess. Whoever speaks up later has the first say.
void seat_silent(int id, Remote& r) {
    int vehicle = r.rider.vehicle, seat = r.rider.seat;
    const bool sits = vehicle >= 0;
    if (sits && !seat_taken(r, vehicle, seat, false)) return;
    if (!sits && (vehicle = vehicles::with_seat_at({r.sync.x, r.sync.y, r.sync.z}, seat)) < 0) return;
    const uintptr_t c = vehicles::find(vehicle);
    const int seats = c ? car::passenger_seats(c) : -1;
    while (seat <= seats && seat_taken(r, vehicle, seat, true)) ++seat;
    if (seat > seats) {
        if (sits) riders::gone(r.rider);  // everybody else has one, so this one does not sit there
        r.silent = !sits;
        r.from = Remote::From::Foot;
        if (sits) hand_sync(r);
        return;
    }
    const uint64_t now = net::now_us();
    riders::sits(r.rider, vehicle, seat, now);
    if (seat == 0) {
        r.car = net::CarSync();
        r.car.vehicle = static_cast<uint16_t>(vehicle);
        r.car.x = r.sync.x, r.car.y = r.sync.y, r.car.z = r.sync.z;
        r.car.car_health = car::health(c);
        r.from = Remote::From::Wheel;
    } else {
        r.ride = net::PassengerSync();
        r.ride.vehicle = static_cast<uint16_t>(vehicle);
        r.ride.seat = static_cast<uint8_t>(seat);
        r.ride.x = r.sync.x, r.ride.y = r.sync.y, r.ride.z = r.sync.z;
        r.from = Remote::From::Seat;
    }
    hand_sync(r);
    DLOG("online: player %d has not said a word and is where vehicle %d is: seat %d", id, vehicle, seat);
}

Remote* streamed(int player) {
    auto it = g_remotes.find(player);
    return it != g_remotes.end() && it->second.streamed ? &it->second : nullptr;
}

// The same for the native player peds. Runs among the scripts: it creates and removes peds.
void update_native_remotes(bool in_world) {
    const ULONGLONG now = GetTickCount64();
    const uint64_t now_us = net::now_us();
    bool created = false;  // one per frame, each takes a while
    for (auto it = g_remotes.begin(); it != g_remotes.end();) {
        Remote& r = it->second;
        const int id = it->first;
        if (r.native && !remote::alive(r.native)) {
            SLOG("online: the game has removed the ped of player %d", id);
            acting::gone(id, r.act);
            remote::destroy(r.native);
            r.native = nullptr;
        }
        if (r.native && remote::broken(r.native)) r.recreate = true;
        if (r.native && (!(r.streamed && in_world) || r.recreate)) {
            acting::gone(id, r.act);
            remote::destroy(r.native);
            r.native = nullptr;
        }
        r.recreate = false;
        if (r.died) {
            r.died = false;
            if (r.native && !remote::dead(r.native) && !ped::vehicle(remote::ped(r.native))) remote::kill(r.native);
        }
        if (!r.streamed) {
            it = g_remotes.erase(it);
            continue;
        }
        ++it;
        // A body on the ground keeps its skin: the new one comes with its next life, and SA-MP's game crashed on it.
        if (!in_world || (r.native && (!r.skin_changed || remote::dead(r.native))) || created) continue;

        const int skin = skins::shown(r.skin);
        int model = skin >= 0 ? skin : kFallbackSkin;
        if (r.model_asked >= 0 && now - r.create_time > kCreateTimeoutMs && model != kFallbackSkin) {
            if (r.model_asked != kFallbackSkin)
                SLOG("online: skin %d of player %d does not load, using %d", r.skin, id, kFallbackSkin);
            model = kFallbackSkin;
        }
        if (r.model_asked != model) {
            if (r.model_asked < 0) r.create_time = now;
            r.model_asked = model;
            native::request_model(model);
        }
        if (!native::model_loaded(model)) continue;
        if (r.native) {
            remote::set_skin(r.native, model);
        } else {
            r.native = remote::create(model, r.sync.x, r.sync.y, r.sync.z, r.sync.heading());
            if (!r.native) continue;
            hand_sync(r);
            if (r.aimed) remote::aim(r.native, r.aim, net::now_us());
            for (int skill = 0; skill < static_cast<int>(r.skills.size()); ++skill)
                remote::set_skill(r.native, skill, r.skills[skill]);
            created = true;
            SLOG("online: player %d '%s' is a native ped now, skin %d", id, r.name.c_str(), model);
        }
        r.skin_changed = false;
        r.model_asked = -1;
        native::release_model(model);
    }
    const uintptr_t me = ped::local();
    for (auto& [id, r] : g_remotes)
        if (r.silent && r.streamed && (r.rider.vehicle >= 0 || now - r.sync_time < kGuessMs)) seat_silent(id, r);
    for (auto& [id, r] : g_remotes) {
        if (!r.native) continue;
        // Everybody is in our interior, as far as drawing goes: the server decides who sees whom.
        if (me) remote::set_area(r.native, ped::area(me));
        riders::update(r.rider, r.native, {r.sync.x, r.sync.y, r.sync.z}, now_us);
        if (r.from != Remote::From::Foot) acting::in_vehicle(id, r.act, r.native, r.from == Remote::From::Seat ? &r.ride : nullptr);
        else if (!remote::busy(r.native)) acting::on_foot(id, r.act, r.native, r.sync, r.sync_us);
    }
}

bool native_players() { return config().native_players && remote::available(); }

// The other players' shots, in the scripts' turn: by now their peds stand and hold what the packets before said.
void replay_shots(bool in_world) {
    std::vector<Shot> shots;
    shots.swap(g_shots);
    if (!in_world || !g_session) return;
    for (const auto& [id, r] : g_remotes)
        if (r.native) shots::listen(r.native);
    const ULONGLONG now = GetTickCount64();
    // In the frame nearest to its time.
    const double turn = static_cast<double>(net::now_us()) / 1000.0 + std::clamp(mem::at<float>(off::kTimeStep), 0.0f, 2.0f) * 10.0;
    const int me = g_session->my_id();
    for (const Shot& s : shots) {
        const Remote* r = streamed(s.by);
        if (!r || !r->native || now - s.at > kShotKeptMs) continue;
        if (s.due > turn) {
            g_shots.push_back(s);
            continue;
        }
        using Bullet = net::BulletSync;
        uintptr_t target = 0;
        if (s.bullet.hit == Bullet::kPlayer) {
            if (s.bullet.id == s.by) continue;
            target = s.bullet.id == me ? ped::local() : ped_of(s.bullet.id);
        } else if (s.bullet.hit == Bullet::kVehicle) {
            target = vehicles::find(s.bullet.id);
        } else if (s.bullet.hit == Bullet::kObject) {
            target = objects::find(s.bullet.id);
        }
        shots::replay(r->native, s.bullet, target);
    }
}

// Name tags and 3D texts over the world.
// The score board (TAB) and the figures of the connection (F5), while they are shown.
void update_panels() {
    const ULONGLONG now = GetTickCount64();
    static ULONGLONG asked_at = 0, shown_at = 0;
    if (scoreboard::is_open()) {
        if (!asked_at || now - asked_at >= 3100) {  // servers answer every 3 s at most
            g_session->request_scores();
            asked_at = now;
        }
        if (now - shown_at >= 250) {
            shown_at = now;
            std::vector<scoreboard::Row> rows;
            for (const net::PlayerRow& p : g_session->players())
                rows.push_back({p.id, p.name, p.colour >> 8, static_cast<int>(p.score), p.ping, p.me});
            scoreboard::publish(g_server_name, std::move(rows));
        }
    } else {
        asked_at = shown_at = 0;
    }
    static ULONGLONG named_at = 0;
    if (chat::typing() && now - named_at >= 1000) {  // a click on one of them in the chat copies it
        named_at = now;
        std::vector<std::string> names;
        for (const net::PlayerRow& p : g_session->players()) names.push_back(p.name);
        chat::set_names(std::move(names));
    }
    std::vector<int> picked;
    scoreboard::take_clicks(picked);
    for (int id : picked) g_session->send_click_player(id, 0);
    ped::Vec3 mark;
    if (mapmark::put(mark)) g_session->send_click_map(mark.x, mark.y, mark.z);
    // F5 shows the last minute, so the network is looked at all the time; what is around only while it is open.
    static ULONGLONG looked_at = 0;
    if (netstats::visible() || now - looked_at >= 1000) {
        looked_at = now;
        const net::NetSummary s = g_session->net_summary();
        static netstats::Figures n;
        n.online = s.online;
        n.ping = s.ping;
        n.in_kb = static_cast<float>(s.in_kb);
        n.out_kb = static_cast<float>(s.out_kb);
        n.received = s.received;
        n.lost = s.lost;
        n.sent = s.sent;
        n.resent = s.resent;
        n.queued = s.queued;
        static ULONGLONG counted_at = 0;
        if (netstats::visible() && now - counted_at >= 500) {
            counted_at = now;
            int models = 0;
            vehicles::counts(n.vehicles, models);
            n.objects = objects::made();
            const pool::Pool* peds = mem::at<pool::Pool*>(off::kPedPool);
            n.people = peds ? std::max(0, peds->size - pool::free_slots(peds) - 1) : 0;  // without the player
            n.shot_comp = shots::shot_comp_mode(g_info.lag_comp);
            const uintptr_t me = ped::local();
            n.send_rate = me && ped::in_vehicle(me) ? g_info.car_rate : g_info.foot_rate;
        }
        netstats::publish(n, now);
    }
}

// What a crash report says about the session, and a line in the chat when one was written.
void tell_crashlog(bool in_world) {
    std::string report;
    if (crashlog::take_report(report)) chat::say(tr(Id::say_crash_report, {{"file", report}}));
    static ULONGLONG told_at = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - told_at < 1000) return;
    told_at = now;
    const Config& cfg = config();
    crashlog::set_state(tr(Id::crash_session_text, {{"server", cfg.host + ":" + std::to_string(cfg.port)},
                                                    {"name", cfg.name},
                                                    {"where", tr(in_world ? Id::crash_in_world : Id::crash_not_in_world)},
                                                    {"count", std::to_string(g_remotes.size())}}));
}

constexpr float kHeadHeight = 0.65f, kHeadHeightDucked = 0.2f;  // over a ped's middle, while its bones are not there

void update_tags(bool in_world) {
    if (!in_world) {
        tags::clear();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    std::vector<tags::PlayerView> players;
    for (const auto& [id, r] : g_remotes) {
        if (!r.streamed) continue;
        tags::PlayerView v;
        v.id = id;
        v.head = {r.sync.x, r.sync.y, r.sync.z + kHeadHeight};
        if (r.native && remote::alive(r.native)) {
            const uintptr_t p = remote::ped(r.native);
            if (!bones::head(p, v.head)) {
                v.head = ped::position(p);
                v.head.z += ped::ducking(p) ? kHeadHeightDucked : kHeadHeight;
            }
        }
        v.health = r.sync.health;
        v.armour = r.sync.armour;
        v.rgb = r.rgb;
        v.name = r.name;
        v.paused = r.sync_time && now - r.sync_time > kPausedAfterMs;
        players.push_back(std::move(v));
    }
    std::vector<tags::VehicleNote> notes;
    if (settings::get(settings::Key::VehicleLabels) && ped::local()) {
        for (const vehicles::Nearby& n : vehicles::around(ped::position(ped::local()), 30.0f)) {
            // SA-MP's own text, in the middle of the vehicle.
            const int slot = n.model - 400;
            const unsigned preloaded = slot >= 0 && slot < 212 && g_info.vehicle_models[slot] ? 1u : 0u;
            char text[512];
            snprintf(text, sizeof(text),
                     "[id: %d, type: %d subtype: %d Health: %.1f preloaded: %u]\nDistance: %.2fm\nPassengerSeats: %d\n"
                     "cPos: %.3f,%.3f,%.3f\nsPos: %.3f,%.3f,%.3f",
                     n.id, n.model, n.kind, n.health, preloaded, n.distance, n.seats, n.position.x, n.position.y,
                     n.position.z, n.spawn.x, n.spawn.y, n.spawn.z);
            tags::VehicleNote note;
            note.id = n.id;
            note.position = n.position;
            note.text = text;
            notes.push_back(std::move(note));
        }
    }
    int below = 0;  // of the vehicles' numbers
    for (const cameratarget::Note& n : cameratarget::notes()) notes.push_back({--below, n.position, n.text, 0xD47B75});
    tags::update(players, notes);
}

void queue(int32_t code, int32_t a0 = 0, int32_t a1 = 0, int32_t a2 = 0, int32_t a3 = 0, int32_t a4 = 0) {
    g_cmds.push_back(Cmd{code, {a0, a1, a2, a3, a4}});
}

// The handle of a player's ped: ours, or the native one of another player; -1 = none here.
int32_t handle_of_player(int player) {
    if (g_session && player == g_session->my_id()) return ped::handle_of(ped::local());
    const Remote* r = streamed(player);
    return r && r->native && remote::alive(r->native) ? ped::handle_of(remote::ped(r->native)) : -1;
}

void update_editor(bool in_world) {
    static std::vector<edit::Answer> answers;
    edit::update(in_world, answers);
    if (!g_session) return;
    const auto vec = [](const ped::Vec3& v) { return net::msg::Vec{v.x, v.y, v.z}; };
    for (const edit::Answer& a : answers) {
        if (a.kind == edit::Answer::Kind::Worn) g_session->send_edited(a.response, a.id, a.worn);
        else if (a.kind == edit::Answer::Kind::Chosen) g_session->send_chosen(a.id, a.model, vec(a.position));
        else g_session->send_edited(a.response, a.player_object, a.id, vec(a.position), vec(a.degrees));
    }
}

// The RPCs of net/messages.h.
void apply_world(uint8_t id, const net::BitStream& data) {
    if (tags::on_rpc(id, data) || vehicles::on_rpc(id, data) || localplayer::on_rpc(id, data) ||
        orders::on_rpc(id, data) || camera::on_rpc(id, data) || objects::on_rpc(id, data) || pickups::on_rpc(id, data) ||
        actors::on_rpc(id, data) || worn::on_rpc(id, data) || cameratarget::on_rpc(id, data) || music::on_rpc(id, data) ||
        radar::on_rpc(id, data) || gangzones::on_rpc(id, data) || buildings::on_rpc(id, data) || edit::on_rpc(id, data))
        return;
    net::BitStream in = data;
    namespace msg = net::msg;
    const int me = g_session ? g_session->my_id() : -1;
    if (id == msg::ActorAnimation::kPlayerId) {
        msg::ActorAnimation m;
        if (!m.read(in)) return;
        const bool preloads = _stricmp(m.name.c_str(), "null") == 0;
        Remote* r = preloads || m.id == me ? nullptr : streamed(m.id);
        if (r) {
            acting::order(r->act, m);
        } else if (m.id == me || preloads) {
            const int32_t handle = handle_of_player(m.id);
            if (handle >= 0 || preloads) orders::animate(handle, m);
        }
        return;
    }
    if (id == msg::ActorStop::kPlayerId) {
        msg::ActorStop m;
        if (!m.read(in)) return;
        if (Remote* r = m.id == me ? nullptr : streamed(m.id)) acting::stop(r->act, r->native);
        else if (const int32_t handle = handle_of_player(m.id); handle >= 0) orders::stop_animation(handle);
        return;
    }
    if (id == msg::FightingStyle::kId) {
        msg::FightingStyle m;
        const int32_t handle = m.read(in) ? handle_of_player(m.player) : -1;
        if (handle >= 0) orders::set_fighting_style(handle, m.style);
        return;
    }
    if (id == msg::SkillLevel::kId) {
        msg::SkillLevel m;
        if (!m.read(in)) return;
        if (m.player == me) {
            orders::set_skill(static_cast<int>(m.skill), m.level);
        } else if (Remote* r = m.skill < 11 ? streamed(m.player) : nullptr) {
            r->skills[m.skill] = m.level;
            remote::set_skill(r->native, static_cast<int>(m.skill), m.level);
        }
        return;
    }
    if (id == msg::PlayerTeam::kId) {
        msg::PlayerTeam m;
        if (!m.read(in)) return;
        if (m.player == me) g_team = m.team;
        else if (auto it = g_remotes.find(m.player); it != g_remotes.end()) it->second.team = m.team;
        return;
    }
    if (id == msg::PlayerDeath::kId) {
        msg::PlayerDeath m;
        Remote* r = m.read(in) ? streamed(m.player) : nullptr;
        if (r) r->died = true;
        return;
    }
    if (id == msg::MenuCreate::kId) {
        msg::MenuCreate m;
        if (m.read(in)) servermenu::create(m);
        return;
    }
    if (id == msg::MenuShow::kId) {
        msg::MenuShow m;
        if (m.read(in)) servermenu::show(m.id);
        return;
    }
    if (id == msg::MenuHide::kId) {
        msg::MenuHide m;
        if (m.read(in)) servermenu::hide(m.id);
        return;
    }
    if (id == msg::TextDrawShow::kId) {
        msg::TextDrawShow m;
        if (!m.read(in)) return;
        textdraws::Def d;
        d.box = m.box;
        d.proportional = m.proportional;
        d.align = m.align;
        d.letter_w = m.letter_w;
        d.letter_h = m.letter_h;
        d.letter_colour = m.letter_colour;
        d.size_x = m.size_x;
        d.size_y = m.size_y;
        d.box_colour = m.box_colour;
        d.shadow = m.shadow;
        d.outline = m.outline;
        d.back_colour = m.back_colour;
        d.font = m.font;
        d.selectable = m.selectable != 0;
        d.x = m.x;
        d.y = m.y;
        d.model = m.model;
        d.rot[0] = m.rotation.x;
        d.rot[1] = m.rotation.y;
        d.rot[2] = m.rotation.z;
        d.zoom = m.zoom;
        d.colour1 = m.colour1;
        d.colour2 = m.colour2;
        d.text = m.text;
        textdraws::show(m.id, d);
        return;
    }
    if (id == msg::TextDrawHide::kId) {
        msg::TextDrawHide m;
        if (m.read(in)) textdraws::hide(m.id);
        return;
    }
    if (id == msg::TextDrawText::kId) {
        msg::TextDrawText m;
        if (m.read(in)) textdraws::set_text(m.id, m.text);
        return;
    }
    if (id == msg::TextDrawSelect::kId) {
        msg::TextDrawSelect m;
        if (!m.read(in)) return;
        edit::leave();
        textdraws::select(m.on, _byteswap_ulong(m.hover_colour));
        return;
    }
    if (id == msg::WorldTime::kId) {
        msg::WorldTime m;
        if (m.read(in)) sky::set_hour(m.hour);
        return;
    }
    if (id == msg::Clock::kId) {
        msg::Clock m;
        if (m.read(in)) sky::let_run(m.show != 0);
        return;
    }
    if (id == net::msg::PlayerColour::kId) {
        net::msg::PlayerColour m;
        auto it = m.read(in) ? g_remotes.find(m.player) : g_remotes.end();
        if (it != g_remotes.end()) it->second.rgb = m.colour >> 8;  // 0 is black here, not "none"
    } else if (id == net::msg::PlayerName::kId) {
        net::msg::PlayerName m;
        auto it = m.read(in) ? g_remotes.find(m.player) : g_remotes.end();
        if (it != g_remotes.end() && m.counts(false)) it->second.name = m.name;
    } else if (id == net::msg::PlayerEntersVehicle::kId) {
        net::msg::PlayerEntersVehicle m;
        Remote* r = m.read(in) ? streamed(m.player) : nullptr;
        if (r) riders::enters(r->rider, m.vehicle, m.passenger != 0, net::now_us());
    } else if (id == net::msg::PlayerLeavesVehicle::kId) {
        net::msg::PlayerLeavesVehicle m;
        Remote* r = m.read(in) ? streamed(m.player) : nullptr;
        if (r) riders::leaves(r->rider, net::now_us());
    } else {
        static bool told[256] = {};
        if (!told[id]) SLOG("online: not supported yet: %s", net::msg::describe(id, in).c_str());
        told[id] = true;
    }
}

}  // namespace

bool in_session() { return g_session != nullptr; }

bool same_team(int player) {
    const auto it = g_remotes.find(player);
    return g_team != kNoTeam && it != g_remotes.end() && it->second.team == g_team;
}

uintptr_t ped_of(int player) {
    const Remote* r = streamed(player);
    return r && r->native && remote::alive(r->native) ? remote::ped(r->native) : 0;
}

int player_of(uintptr_t entity) {
    if (!entity) return -1;
    for (const auto& [id, r] : g_remotes) {
        if (r.streamed && r.native && remote::alive(r.native) && remote::ped(r.native) == entity) return id;
    }
    // A vehicle: its driver.
    if (vehicles::id_of(entity) >= 0) {
        const uintptr_t driver = car::sitting(entity, 0);
        for (const auto& [id, r] : g_remotes) {
            if (driver && r.streamed && r.native && remote::alive(r.native) && remote::ped(r.native) == driver) return id;
        }
    }
    return -1;
}

namespace {

// --- leaving on exit --------------------------------------------------------------------------

using RtlExitUserProcessFn = void(NTAPI*)(LONG);
using TerminateProcessFn = BOOL(WINAPI*)(HANDLE, UINT);
RtlExitUserProcessFn o_exit_user_process = nullptr;
TerminateProcessFn o_terminate_process = nullptr;
std::atomic<bool> g_leaving{false};

void leave_server() {
    if (g_leaving.exchange(true) || !g_session) return;
    SLOG("online: the game is closing, leaving the server");
    g_session->stop();  // the network thread sends the disconnect notification
    debuglog::flush();
}

void NTAPI hk_exit_user_process(LONG code) {
    leave_server();
    o_exit_user_process(code);
}

BOOL WINAPI hk_terminate_process(HANDLE process, UINT code) {
    if (process == GetCurrentProcess() || GetProcessId(process) == GetCurrentProcessId()) leave_server();
    return o_terminate_process(process, code);
}

void apply(const net::GameEvent& e) {
    using K = net::GameEvent::Kind;
    // Commands queued behind a spawn run after it, so they may come before it finished.
    const bool in_world = g_spawn != SpawnState::None;
    arrival::on_event(e, in_world);
    if (orders::on_event(e) || camera::on_event(e)) return;
    switch (e.kind) {
    case K::Chat:
        if (e.own) chat::say(e.text, e.colour);
        else chat::add(e.colour, e.text.c_str());
        break;
    case K::Joined:
        SLOG("online: joined '%s'", e.text.c_str());
        g_server_name = e.text;
        g_info = e.server;
        loading::network(loading::Net::Joined);
        tags::configure(e.server);
        vehicles::configure(e.server);
        radar::configure(e.server);
        walkstyle::configure(e.server.cj_walk);
        acting::configure(e.server.cj_walk);
        shots::configure(e.server.lag_comp);
        damage::spare_vehicles(e.server.vehicle_friendly_fire);
        servermenu::clear();
        kills::clear();
        entrances::configure(e.server);
        buildings::configure(config().remove_buildings);
        objects::set_player_handles(&handle_of_player);
        sky::begin();
        orders::start_stats();
        orders::zone_names(e.server.zone_names);
        gravity::set(e.server.gravity);
        break;
    case K::World:
        apply_world(static_cast<uint8_t>(e.i[0]), e.data);
        break;
    case K::Kill:
        kills::add(e.strings[0], e.colour >> 8, e.strings[1], static_cast<uint32_t>(e.i[1]) >> 8, e.i[0], e.own);
        break;
    case K::Spawn: {
        // A (re)spawn resets the player: drop position commands meant for the old life.
        g_cmds.clear();
        classselect::end();
        const net::SpawnInfo& s = e.spawn;
        localplayer::stay_out();
        orders::spawn(s);
        camera::spawn();
        queue(bridge::kCmdSpawn, bits_of(s.x), bits_of(s.y), bits_of(s.z), bits_of(s.rot), static_cast<int32_t>(s.skin));
        g_spawn = SpawnState::Queued;
        walkstyle::respawned();
        g_spawn_info = s;
        localplayer::set_spawn_info(s);
        SLOG("online: spawning, skin %u at %.2f %.2f %.2f", s.skin, s.x, s.y, s.z);
        break;
    }
    case K::SetPos:
        if (!in_world && !classselect::on()) break;
        localplayer::stay_out();
        orders::stand_at(e.f[0], e.f[1], e.f[2]);
        break;
    case K::SetFacing:
        if (in_world || classselect::on()) orders::turn_to(e.f[0]);
        break;
    case K::SpawnInfo:
        localplayer::set_spawn_info(e.spawn);
        break;
    case K::ChooseClass:
        SLOG("online: the player chooses a class, there are %u", g_info.classes);
        g_cmds.clear();
        g_spawn = SpawnState::None;
        classselect::begin(static_cast<int>(g_info.classes), g_been_in_world);
        if (g_been_in_world) orders::hold_still();
        break;
    case K::Class:
        classselect::answer(e.i[0] != 0);
        if (e.i[0] && classselect::on()) orders::show_class(static_cast<int>(e.spawn.skin));
        break;
    case K::SpawnRefused:
        classselect::refused();
        break;
    case K::GameText:
        textdraws::game_text(e.i[1], e.i[0], e.text);
        break;
    case K::SetTime:
        sky::set_time(e.i[0], e.i[1]);
        break;
    case K::SetWeather:
        sky::set_weather(e.i[0]);
        break;
    case K::Dialog:
        DLOG("dialog text: %s", text::utf8_from_server(e.text.substr(0, 600)).c_str());
        dialog::show(e.i[0], e.i[1], e.strings[0], e.strings[1], e.strings[2], e.text);
        break;
    case K::PlayerAdd: {
        Remote& r = g_remotes[e.i[0]];
        const int skin = static_cast<int>(e.spawn.skin);
        if ((r.slot >= 0 || r.native) && r.skin != skin) r.skin_changed = true;
        r.streamed = true;
        r.skin = skin;
        r.team = e.spawn.team;
        r.name = e.text;
        if (e.colour >> 8) r.rgb = e.colour >> 8;
        r.sync = net::FootSync();
        r.sync.x = e.spawn.x;
        r.sync.y = e.spawn.y;
        r.sync.z = e.spawn.z;
        r.sync.set_heading(e.spawn.rot);
        r.from = Remote::From::Foot;
        r.silent = true;
        r.sync_time = GetTickCount64();
        r.sync_us = net::now_us();
        if (r.native && remote::dead(r.native)) r.recreate = true;  // it spawned again
        r.died = false;
        riders::gone(r.rider);
        hand_sync(r);
        break;
    }
    case K::PlayerAim:
        if (Remote* r = streamed(e.i[0])) {
            r->aim = e.aim;
            r->aimed = true;
            if (r->native) remote::aim(r->native, e.aim, e.time_us);
        }
        break;
    case K::PlayerShot:
        if (const Remote* r = streamed(e.i[0]); r && r->native && g_shots.size() < kMostShots)
            g_shots.push_back({e.i[0], GetTickCount64(), shots::came(r->native, e.shot, e.time_us), e.shot});
        break;
    case K::PlayerRemove:
        worn::gone(e.i[0]);
        if (Remote* r = streamed(e.i[0])) {
            r->streamed = false;
            riders::gone(r->rider);
        }
        break;
    case K::PlayerSync:
        if (Remote* r = streamed(e.i[0])) {
            if (r->native && remote::dead(r->native) && e.foot.health > 0) r->recreate = true;
            r->sync = e.foot;
            r->silent = false;
            r->from = Remote::From::Foot;
            r->sync_time = GetTickCount64();
            r->sync_us = e.time_us;
            riders::walks(r->rider, e.foot.special_action, e.foot.left_right != 0 || e.foot.up_down != 0,
                          std::hypot(e.foot.vx, e.foot.vy), e.time_us);
            hand_sync(*r);
        }
        break;
    case K::PlayerDrive:
        if (Remote* r = streamed(e.i[0])) {
            sync_inside(*r, e.car, e.time_us);
            r->car = e.car;
            r->silent = false;
            r->from = Remote::From::Wheel;
            riders::sits(r->rider, e.car.vehicle, 0, e.time_us);
            if (r->rider.vehicle == e.car.vehicle) vehicles::driven(e.car, e.time_us);
            hand_sync(*r);
        }
        break;
    case K::PlayerRide:
        if (Remote* r = streamed(e.i[0])) {
            sync_inside(*r, e.ride, e.time_us);
            r->ride = e.ride;
            r->silent = false;
            r->from = Remote::From::Seat;
            riders::sits(r->rider, e.ride.vehicle, e.ride.seat, e.time_us);
            hand_sync(*r);
        }
        break;
    case K::VehicleEmpty:
        vehicles::empty_at(e.empty, e.time_us);
        break;
    case K::VehicleTowed:
        if (Remote* r = streamed(e.i[0]); r && r->from == Remote::From::Wheel) vehicles::trailer_at(r->car.vehicle, e.towed);
        break;
    case K::PlayerSkin: {
        auto it = g_remotes.find(e.i[0]);
        if (it != g_remotes.end() && it->second.skin != e.i[1]) {
            it->second.skin = e.i[1];
            it->second.skin_changed = it->second.slot >= 0 || it->second.native;
        }
        break;
    }
    case K::Left:
        SLOG("online: left the server (%s)", e.text.c_str());
        loading::network(loading::Net::Failed);
        g_cmds.clear();
        queue(bridge::kCmdView);
        scoreboard::close();
        sky::begin();
        gravity::set(gravity::kGames);
        g_spawn = SpawnState::None;
        g_been_in_world = false;
        classselect::end();
        dialog::hide();
        textdraws::clear();
        edit::reset();
        for (auto& [id, r] : g_remotes) {
            r.streamed = false;
            riders::gone(r.rider);
        }
        g_team = kNoTeam;
        tags::reset();
        vehicles::reset();
        localplayer::reset();
        orders::reset();
        shots::reset();
        camera::reset();
        cameratarget::reset();
        music::reset();
        servermenu::clear();
        kills::clear();
        damage::spare_vehicles(false);
        objects::reset();
        pickups::reset();
        actors::reset();
        worn::reset();
        radar::reset();
        gangzones::reset();
        walkstyle::reset();
        entrances::reset();
        arrival::reset();
        break;
    case K::Closed:
        SLOG("online: the server closed the connection, its world stays");
        loading::network(loading::Net::Failed);
        scoreboard::close();
        break;
    case K::Markers:
        radar::on_markers(e.data);
        break;
    default:
        break;  // not supported yet
    }
}

// Big compressed fonts become BGRA8 of at most 2048: the GPU makes their smaller levels, so small text stays smooth.
void prepare(std::vector<txd::Image>& images, int side) {
    for (txd::Image& image : images) {
        if (txd::to_bgra(image)) txd::shrink_to(image, side);
    }
}

// This game's picture of a sprite of SA: SanAndreas/Textures/txd/T_<name>_BC, else a texture of that name elsewhere.
int game_sprite(const std::string& name, txd::Image& out, std::string& from) {
    if (!pakindex::ready()) return -1;
    const std::vector<std::string>& found = pakindex::find("t_" + name + "_bc");
    if (found.empty()) return 0;
    std::string path = found.front();
    for (const std::string& p : found) {
        if (p.rfind("SanAndreas/Textures/txd/", 0) == 0) path = p;
    }
    const std::vector<uint8_t> uasset = gamefiles::content(path + ".uasset"), uexp = gamefiles::content(path + ".uexp");
    const std::vector<uint8_t> ubulk = gamefiles::content_if_there(path + ".ubulk");
    std::string why;
    if (!utexture::parse(uasset.data(), uasset.size(), uexp.data(), uexp.size(), ubulk.empty() ? nullptr : ubulk.data(),
                         ubulk.size(), out, why)) {
        SLOG("online: %s: %s", path.c_str(), why.c_str());
        return 0;
    }
    from = "this game's " + path;
    return 1;
}

// The widths SA-MP lays text draws out by: the original game's fonts.dat the way it runs it (a Mod Loader mod's
// first, often a russified one), so texts stand where the player's SA-MP puts them; else SA's own, kept by safont.
// Read off the game thread: the first look into the original game's folders takes a moment.
struct Widths {
    std::mutex mutex;
    int state = 0;  // 0 not asked, 1 reading, 2 read; under mutex
    uint8_t metrics[2][0xd2] = {};
};
Widths g_widths;

void read_widths() {
    std::string from;
    const std::vector<uint8_t> file = classic::file("data\\fonts.dat", &from, 1u << 20);
    uint8_t metrics[2][0xd2] = {};
    if (safont::parse_metrics(file.data(), file.size(), metrics)) {
        SLOG("online: text draws laid out by %s%s", from.c_str(), safont::russified(metrics) ? " (russified)" : "");
    } else {
        safont::original_metrics(metrics);
        SLOG("online: text draws laid out by SA's own widths");
    }
    std::lock_guard<std::mutex> lock(g_widths.mutex);
    memcpy(g_widths.metrics, metrics, sizeof(metrics));
    g_widths.state = 2;
}

// SA's fonts for text draws: this game's faces of them (see overlay), SA's widths, this game's fonts.txd for a letter
// a face lacks and its hud.txd for the hud sprites. The indexes of its paks and of the original models start here too.
void load_text_assets() {
    static int tries = 0;
    static ULONGLONG next = 0;
    pakindex::start();
    materials::start();
    sprites::load_wanted(&gamefiles::read, &game_sprite);
    if (tries >= 5 || safont::have_assets() || GetTickCount64() < next) return;
    uint8_t metrics[2][0xd2];
    {
        std::lock_guard<std::mutex> lock(g_widths.mutex);
        if (g_widths.state == 0) {
            g_widths.state = 1;
            std::thread(read_widths).detach();
        }
        if (g_widths.state != 2) return;
        memcpy(metrics, g_widths.metrics, sizeof(metrics));
    }
    uint8_t own[2][0xd2];
    if (!gamefiles::font_metrics(own)) return;  // the game has not read its fonts yet
    ++tries;
    next = GetTickCount64() + 2000;
    const std::vector<uint8_t> fonts_file = gamefiles::read("MODELS\\FONTS.TXD");
    const std::vector<uint8_t> hud_file = gamefiles::read("MODELS\\HUD.TXD");
    std::vector<txd::Image> fonts = txd::parse(fonts_file.data(), fonts_file.size());
    std::vector<txd::Image> hud = txd::parse(hud_file.data(), hud_file.size());
    prepare(fonts, 2048);
    prepare(hud, 1024);
    SLOG("online: fonts.txd %zu bytes, %zu textures; hud.txd %zu bytes, %zu textures", fonts_file.size(), fonts.size(),
         hud_file.size(), hud.size());
    if (!fonts.empty()) safont::set_assets(metrics, std::move(fonts), std::move(hud));
}

// Hands the next queued command to the script once it has finished the previous one.
void pump_commands() {
    if (g_cmds.empty() || bridge::get(bridge::kCmd) != 0) return;
    const Cmd c = g_cmds.front();
    g_cmds.pop_front();
    if (c.code == bridge::kCmdSpawn) {
        localplayer::spawning(g_spawn_info);
        bridge::set(bridge::kState, 0);  // the script sets "spawned" when it is done
        const int skin = skins::shown(c.arg[4]);  // a skin without a body here would crash the game
        // SA-MP's spawn is half a metre above the place (samp.dll 0.3.7-R1 0x3c8b); the script's command adds a whole one.
        bridge::request_spawn(float_of(c.arg[0]), float_of(c.arg[1]), float_of(c.arg[2]) - 0.5f, float_of(c.arg[3]),
                              skin >= 0 ? skin : c.arg[4]);
        g_spawn = SpawnState::Issued;
        return;
    }
    bridge::set(bridge::kArg0, c.arg[0]);
    bridge::set(bridge::kArg1, c.arg[1]);
    bridge::set(bridge::kArg2, c.arg[2]);
    bridge::set(bridge::kCmd, c.code);
}

}  // namespace

// The skins' walks and the radar, in the scripts' turn: both are commands of the game.
void update_walks_and_radar() {
    std::vector<uintptr_t> peds;
    const uintptr_t me = ped::local();
    if (me) peds.push_back(me);
    for (const auto& [id, r] : g_remotes) {
        if (r.native && remote::alive(r.native) && !remote::dead(r.native)) peds.push_back(remote::ped(r.native));
    }
    walkstyle::update(peds);

    static std::vector<net::PlayerRow> rows;
    static ULONGLONG rows_at = 0;
    const ULONGLONG now = GetTickCount64();
    if (!g_session) {
        rows.clear();
    } else if (now - rows_at > 500) {
        rows = g_session->players();
        rows_at = now;
    }
    std::vector<radar::Player> players;
    players.reserve(rows.size());
    for (const net::PlayerRow& row : rows) {
        if (row.me) continue;
        radar::Player p;
        p.id = row.id;
        p.colour = row.colour;
        p.handle = handle_of_player(row.id);
        players.push_back(p);
    }
    radar::run(players, me ? ped::handle_of(me) : -1, me ? ped::position(me) : ped::Vec3{});
}

// Once a second for the debug log: where we are, as the game has it.
void log_me() {
    static ULONGLONG logged_at = 0;
    const uintptr_t me = ped::local();
    const ULONGLONG now = GetTickCount64();
    if (!debuglog::enabled() || !me || now - logged_at < 1000) return;
    logged_at = now;
    const ped::Vec3 p = ped::position(me), v = ped::speed(me), c = camera::position();
    DLOG("me: at %.2f %.2f %.2f speed %.3f %.3f %.3f health %.0f armour %.0f interior %d vehicle %d %s, camera at %.2f %.2f %.2f",
         p.x, p.y, p.z, v.x, v.y, v.z, ped::health(me), ped::armour(me), ped::area(me),
         vehicles::id_of(ped::vehicle(me)), ped::standing(me) ? "standing" : "not standing", c.x, c.y, c.z);
}

// This game blurs what is not near the camera (depth of field) and smears it while the camera turns: SA did neither.
void classic_view() {
    static ULONGLONG at = 0;
    const ULONGLONG now = GetTickCount64();
    const uintptr_t me = ped::local();
    const uintptr_t actor = me ? mem::field<uintptr_t>(me, off::kEntityRwObject) : 0;
    if (!actor || now - at < 10000) return;  // again now and then: the game's settings may put them back
    const bool first = !at;
    at = now;
    // r.MotionBlur.Amount overrides what the camera's post process asks for, which the quality alone did not stop.
    // gta.worldcomp.highwayribbons: the DE's bands of headlights that run along far roads, traffic SA never had;
    // with 0 each quadrant drops its HeadlightRibbonProxy (0xbda84e).
    bool ok = true;
    for (const wchar_t* command : {L"r.DepthOfFieldQuality 0", L"r.MotionBlurQuality 0", L"r.MotionBlur.Amount 0",
                                   L"r.MotionBlur.Max 0", L"gta.worldcomp.highwayribbons 0"})
        ok = ue::console(actor, command) && ok;
    if (first) SLOG("view: depth of field, motion blur and the far roads' headlights off: %s", ok ? "done" : "not done");
}

bool game_paused();

// Where the vehicles are that roll with nobody at the wheel, when our player is the one to tell.
void tell_of_vehicles() {
    const uintptr_t me = ped::local();
    if (!me) return;
    const bool heard = g_spawn == SpawnState::Done && !ped::dying(me) && !camera::spectating() && !game_paused();
    std::vector<ped::Vec3> others;
    for (const auto& [id, r] : g_remotes)
        if (r.streamed) others.push_back({r.sync.x, r.sync.y, r.sync.z});
    vehicles::tell(others, *g_session, heard);
}

// A menu of the server is steered with the game's own controls, also while the server has the player stand still.
void use_menu() {
    constexpr uint16_t kSprint = 8, kEnterExit = 0x10;
    constexpr int kPushed = 15;  // of 128
    const remote::LocalInput now = remote::local_input();
    const int way = now.up_down ? now.up_down : input::arrows().up_down;
    servermenu::Keys keys;
    keys.up = way < -kPushed;
    keys.down = way > kPushed;
    keys.take = (now.keys & kSprint) != 0;
    keys.leave = (now.keys & kEnterExit) != 0;
    const servermenu::Asks asks = servermenu::update(keys);
    if (asks.row >= 0) g_session->send_menu_row(asks.row);
    if (asks.left) g_session->send_menu_left();
    for (const int sound : asks.sounds)
        if (sound) orders::menu_sound(sound);
}

void script_tick() {
    static bool mended = false;
    if (!mended) mended = modeltable::mend();  // before the first object
    skins::prepare();
    log_me();
    classic_view();
    firstperson::update();
    sky::update();
    // While the player respawns, what is around stays; before its first spawn a spectator sees the server's world, and
    // who chooses a class.
    const bool in_world = g_spawn == SpawnState::Done || (g_been_in_world && g_spawn != SpawnState::None) ||
                          classselect::on() || camera::spectating();
    debuglog::count(debuglog::Counter::Scripts);
    g_script_at = GetTickCount64();
    using perf::Part;
    { perf::Scope t(Part::Vehicles); vehicles::update(in_world); }
    {
        perf::Scope t(Part::Players);
        if (native_players()) {
            update_native_remotes(in_world);
            crowd::update(in_world);
            replay_shots(in_world);
        }
    }
    {
        perf::Scope t(Part::Objects);
        update_editor(in_world);
        objects::update(in_world);
        materials::slide(world::time_ms() / 1000.0);
    }
    { perf::Scope t(Part::Actors); actors::update(in_world); }
    { perf::Scope t(Part::Worn); worn::update(g_session ? g_session->my_id() : -1, &handle_of_player); }
    {
        perf::Scope t(Part::Buildings);
        const uintptr_t me = ped::local();
        const ped::Vec3 at = me ? ped::position(me) : ped::Vec3{};
        buildings::update(me ? &at : nullptr);
        grass::update();
        worldmap::update();
    }
    { perf::Scope t(Part::Pickups); if (g_session) pickups::update(*g_session); }
    { perf::Scope t(Part::Entrances); entrances::update(); }
    { perf::Scope t(Part::Walks); update_walks_and_radar(); }
    const bool spawning = g_spawn == SpawnState::Queued || g_spawn == SpawnState::Issued;
    {
        perf::Scope t(Part::Camera);
        camera::run(spawning);
        sacamera::update();
        if (g_session) cameratarget::update(*g_session);
    }
    {
        perf::Scope t(Part::Orders);
        orders::run(g_spawn == SpawnState::Done, spawning);
    }
    {
        perf::Scope t(Part::Local);
        if (g_session) {
            use_menu();
            localplayer::update(g_spawn == SpawnState::Done, *g_session);
            tell_of_vehicles();
        }
    }
    { perf::Scope t(Part::Arrival); arrival::update(); }
}

// The class selection asks, the server answers with events.
void choose_class() {
    const classselect::Asks asks = classselect::update(dialog::is_open(), camera::spectating(), GetTickCount64());
    if (asks.cls >= 0) g_session->request_class(asks.cls);
    if (asks.spawn) g_session->request_spawn();
    if (asks.sound) orders::play_sound(asks.sound);
    if (classselect::take_ask_again() && g_spawn == SpawnState::Done) {
        g_session->choose_class_after_death();
        chat::say(tr(Id::say_class_after_death));
    }
}

// The local player, or its vehicle, still moves (more than 0.25 m/s).
bool still_moving() {
    const uintptr_t me = ped::local();
    if (!me) return false;
    const uintptr_t c = ped::vehicle(me);
    const ped::Vec3 v = c ? car::speed(c) : ped::speed(me);  // game units per 1/50 s
    return v.x * v.x + v.y * v.y + v.z * v.z > 0.005f * 0.005f;
}

// Like SA-MP, a paused game sends no sync: its menu is open, or another window is in front. The others see the
// paused sign at our name, and the server stops hearing from us. But SA stood still behind other windows and this
// game goes on: while the player or its car still moves there, the server hears of it, or it would see a jump when
// the window comes back (an anticheat kicked for a teleport in a car that rolled on 107 m unheard).
bool game_paused() {
    if (GetTickCount64() - g_script_at > 500) return true;  // the game itself stands still: its menu
    DWORD process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    return process != GetCurrentProcessId() && !still_moving();
}

void tick() {
    if (!g_session) {
        // Connect once the script shows the connecting view, like SA-MP after the game loads.
        if (bridge::get(bridge::kState) != bridge::kStateView || !loading::scene_ready()) return;
        const Config& cfg = config();
        net::set_log_sink(&net_log);
        net::SessionConfig sc;
        sc.host = cfg.host;
        sc.port = static_cast<uint16_t>(cfg.port);
        sc.name = cfg.name;
        sc.password = cfg.password;
        sc.release = cfg.samp_release;
        g_session = new net::Session();
        g_session->start(sc);
        forget_launch_ticket();  // the next start of the game by itself is the plain game
        SLOG("online: session started for %s:%d as %s", cfg.host.c_str(), cfg.port, cfg.name.c_str());
    }

    std::vector<net::GameEvent> events;
    g_session->poll(events);
    if (g_session->accepted()) loading::network(loading::Net::Joining);
    for (const auto& e : events) apply(e);

    std::vector<std::string> typed;
    chat::take_typed(typed);
    for (const auto& text : typed) {
        if (!commands::run(text, g_session)) g_session->send_chat(text);
    }
    std::vector<dialog::Response> answers;
    dialog::take_responses(answers);
    for (const auto& a : answers) {
        if (a.id >= dialog::kLocal) menu::answered(a);
        else g_session->send_dialog_response(a.id, a.button, a.list_item, a.text);
    }
    menu::tick();
    choose_class();
    update_panels();
    std::vector<uint16_t> clicks;
    textdraws::take_clicks(clicks);
    for (uint16_t id : clicks) g_session->send_textdraw_click(id);
    load_text_assets();

    if (g_spawn == SpawnState::Issued && bridge::get(bridge::kState) == bridge::kStateSpawned &&
        bridge::get(bridge::kCmd) == 0) {
        g_spawn = SpawnState::Done;
        g_been_in_world = true;
        g_session->notify_spawned();
        SLOG("online: the player is in the world");
        audio::in_the_world();
    }
    pump_commands();
    if (!native_players()) update_remotes(g_spawn == SpawnState::Done);
    update_tags(g_spawn == SpawnState::Done);
    music::update(GetTickCount64() - g_script_at > 500 && !classselect::on());
    tell_crashlog(g_spawn == SpawnState::Done);

    if (g_spawn == SpawnState::Done || camera::spectating()) {
        net::LocalState s;
        s.x = bridge::get_float(bridge::kPosX);
        s.y = bridge::get_float(bridge::kPosY);
        s.z = bridge::get_float(bridge::kPosZ);
        s.heading = bridge::get_float(bridge::kPosA);
        s.health = static_cast<float>(bridge::get(bridge::kHealth));
        s.vx = bridge::get_float(bridge::kVelX);
        s.vy = bridge::get_float(bridge::kVelY);
        s.vz = bridge::get_float(bridge::kVelZ);
        localplayer::fill(s);
        if (camera::spectating()) {  // where the camera is: the server shows us the world around it
            const ped::Vec3 at = camera::position();
            s.x = at.x;
            s.y = at.y;
            s.z = at.z;
        }
        if ((s.x != 0.0f || s.y != 0.0f || s.z != 0.0f) && !game_paused()) g_session->set_local_state(s);
    }
}

void install_exit_hooks() {
    hooks::attach_api(L"ntdll.dll", "RtlExitUserProcess", reinterpret_cast<void*>(&hk_exit_user_process),
                      reinterpret_cast<void**>(&o_exit_user_process));
    hooks::attach_api(L"kernelbase.dll", "TerminateProcess", reinterpret_cast<void*>(&hk_terminate_process),
                      reinterpret_cast<void**>(&o_terminate_process));
}

}  // namespace sampde::online
