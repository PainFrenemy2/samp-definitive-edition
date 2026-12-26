#include "net/samp.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <map>
#include <string>

#include "debuglog.h"
#include "keynames.h"
#include "lang.h"
#include "net/aimrate.h"
#include "net/bitstream.h"
#include "net/clock.h"
#include "net/messages.h"
#include "net/netlog.h"
#include "net/rak.h"
#include "net/strcomp.h"
#include "servertext.h"

namespace sampde::net {
namespace {

using lang::Id;
using lang::tr;

constexpr uint8_t kServerTimeRpc = 60;  // open.mp SendGameTimeUpdate: int32 ms

constexpr uint32_t kVersion037 = 4057;  // LegacyClientVersion_037
constexpr uint32_t kStatusColour = 0xA9C4E4;  // SA-MP client messages
constexpr uint32_t kInfoColour = 0x88AA62;    // and its own remarks
constexpr uint64_t kReconnectMs = 3000;
// After a restart it was told of, SA-MP's client waits for the server for good, also when the connection was closed
// meanwhile. This one looks whether the server is back.
constexpr uint64_t kLookAgainMs = 10000;
constexpr uint32_t kSyncMovingMs = 30;   // SA-MP's default onfoot_rate, the server sends its own
constexpr uint32_t kSyncFastestMs = 20;
constexpr uint64_t kSyncIdleMs = 250;
// No fresh state from the game for this long: it is paused (its menu, another window), and like SA-MP the
// client sends no sync then, which the others see as the paused sign.
constexpr uint64_t kPausedAfterMs = 1000;

// RPC ids (open.mp Shared/NetCode).
namespace rpc {
// server -> client
constexpr uint8_t kSetPlayerPos = 12;
constexpr uint8_t kSetHealth = 14;
constexpr uint8_t kControllable = 15;
constexpr uint8_t kGiveMoney = 18;
constexpr uint8_t kSetFacing = 19;
constexpr uint8_t kResetMoney = 20;
constexpr uint8_t kResetWeapons = 21;
constexpr uint8_t kGiveWeapon = 22;
constexpr uint8_t kSetTime = 29;
constexpr uint8_t kModeRestart = 40;
constexpr uint8_t kSetArmour = 66;
constexpr uint8_t kSetSpawnInfo = 68;
constexpr uint8_t kGameText = 73;
constexpr uint8_t kShowDialog = 61;
constexpr uint8_t kClientMessage = 93;
constexpr uint8_t kChat = 101;
constexpr uint8_t kRequestClass = 128;
constexpr uint8_t kRequestSpawn = 129;
constexpr uint8_t kConnectionRejected = 130;
constexpr uint8_t kPlayerJoin = 137;
constexpr uint8_t kPlayerQuit = 138;
constexpr uint8_t kInitGame = 139;
constexpr uint8_t kSetWeather = 152;
constexpr uint8_t kSetSkin = 153;
constexpr uint8_t kSetInterior = 156;
constexpr uint8_t kCameraPos = 157;
constexpr uint8_t kCameraLookAt = 158;
constexpr uint8_t kCameraBehind = 162;
constexpr uint8_t kPlayerStreamIn = 32;
constexpr uint8_t kPlayerStreamOut = 163;
// client -> server
constexpr uint8_t kPlayerConnect = 25;
constexpr uint8_t kCommand = 50;
constexpr uint8_t kSpawn = 52;
constexpr uint8_t kDialogResponse = 62;
constexpr uint8_t kEnterVehicle = 26;
constexpr uint8_t kExitVehicle = 154;
constexpr uint8_t kVehicleDeath = 136;
constexpr uint8_t kVehicleDamage = 106;
constexpr uint8_t kDeath = 53;
constexpr uint8_t kGiveTakeDamage = 115;
constexpr uint8_t kDamageActor = 177;
constexpr uint8_t kInteriorChange = 118;
constexpr uint8_t kClickMap = 119;
constexpr uint8_t kPickedUp = 131;
constexpr uint8_t kMenuRow = 132;
constexpr uint8_t kMenuLeft = 140;
constexpr uint8_t kCameraTarget = 168;
constexpr uint8_t kTextDrawClick = 83;
constexpr uint8_t kScores = 155;
// both ways
constexpr uint8_t kForceClassSelection = 74;
constexpr uint8_t kSpectating = 124;
constexpr uint8_t kClickPlayer = 23;
}  // namespace rpc

constexpr uint8_t kWeaponsUpdate = 204;
constexpr uint8_t kRconCommand = 201;
constexpr uint8_t kStatsSync = 205;
constexpr uint8_t kSpectatorSync = 212;

uint64_t now_ms() { return GetTickCount64(); }

bool read_spawn(BitStream& in, SpawnInfo& s) {
    uint8_t unused = 0;
    bool ok = in.read_u8(s.team) && in.read_u32(s.skin) && in.read_u8(unused) && in.read_float(s.x) &&
              in.read_float(s.y) && in.read_float(s.z) && in.read_float(s.rot);
    for (int k = 0; ok && k < 3; ++k) ok = in.read_u32(s.weapons[k]);
    for (int k = 0; ok && k < 3; ++k) ok = in.read_u32(s.ammo[k]);
    return ok;
}

uint8_t unpack_percent(uint8_t nibble) { return nibble >= 15 ? 100 : static_cast<uint8_t>(nibble * 7); }

bool read_i16(BitStream& in, int16_t& value) {
    uint16_t v = 0;
    if (!in.read_u16(v)) return false;
    value = static_cast<int16_t>(v);
    return true;
}

// RakNet WriteNormQuat: four sign bits (w, x, y, z), then |x|, |y|, |z| as 16-bit fractions.
template <typename Sync>
bool read_rotation(BitStream& in, Sync& s) {
    bool negative[4] = {};
    uint16_t c[3] = {};
    for (bool& b : negative) {
        if (!in.read_bit(b)) return false;
    }
    for (uint16_t& x : c) {
        if (!in.read_u16(x)) return false;
    }
    s.qx = c[0] / 65535.0f * (negative[1] ? -1.0f : 1.0f);
    s.qy = c[1] / 65535.0f * (negative[2] ? -1.0f : 1.0f);
    s.qz = c[2] / 65535.0f * (negative[3] ? -1.0f : 1.0f);
    s.qw = std::sqrt(std::max(0.0f, 1.0f - s.qx * s.qx - s.qy * s.qy - s.qz * s.qz)) * (negative[0] ? -1.0f : 1.0f);
    return true;
}

template <typename Sync>
bool read_position(BitStream& in, Sync& s) {
    return in.read_float(s.x) && in.read_float(s.y) && in.read_float(s.z);
}

// writeCompressedVEC3: the length, then the direction as three 16-bit values in -1..1.
template <typename Sync>
bool read_speed(BitStream& in, Sync& s) {
    float length = 0;
    if (!in.read_float(length)) return false;
    if (length <= 0.00001f) return true;
    uint16_t d[3] = {};
    for (uint16_t& x : d) {
        if (!in.read_u16(x)) return false;
    }
    s.vx = (d[0] / 32767.5f - 1.0f) * length;
    s.vy = (d[1] / 32767.5f - 1.0f) * length;
    s.vz = (d[2] / 32767.5f - 1.0f) * length;
    return true;
}

// Both in one byte, in steps of 7 percent.
template <typename Sync>
bool read_health_armour(BitStream& in, Sync& s) {
    uint8_t both = 0;
    if (!in.read_u8(both)) return false;
    s.health = unpack_percent(both >> 4);
    s.armour = unpack_percent(both & 15);
    return true;
}

// The server's relay of other players. PlayerFootSync::write (open.mp Shared/NetCode/core.hpp).
bool read_foot_sync(BitStream& in, uint16_t& player, FootSync& s) {
    bool has = false;
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_bit(has)) return false;
    if (has && !read_i16(in, s.left_right)) return false;
    if (!in.read_bit(has)) return false;
    if (has && !read_i16(in, s.up_down)) return false;
    if (!in.read_u16(s.keys) || !read_position(in, s) || !read_rotation(in, s) || !read_health_armour(in, s) ||
        !in.read_u8(s.weapon) || !in.read_u8(s.special_action) || !read_speed(in, s) || !in.read_bit(has))
        return false;
    s.weapon &= 0x3F;
    if (has) {
        Surf& f = s.surf;
        if (!in.read_u16(f.on) || !in.read_float(f.x) || !in.read_float(f.y) || !in.read_float(f.z)) return false;
        const auto sane = [](float v) { return v > -100.0f && v < 100.0f; };  // samp.dll 0x11130
        if (f.on >= Surf::kEnd || !sane(f.x) || !sane(f.y) || !sane(f.z)) f = {};
    }
    if (!in.read_bit(has)) return false;
    return !has || (in.read_u16(s.anim_id) && in.read_u16(s.anim_flags));
}

// PlayerVehicleSync::write (open.mp Shared/NetCode/vehicle.hpp).
bool read_car_sync(BitStream& in, uint16_t& player, CarSync& s) {
    uint16_t car_health = 0;
    uint8_t weapon = 0;
    bool has = false;
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_u16(s.vehicle) || !read_i16(in, s.left_right) ||
        !read_i16(in, s.up_down) || !in.read_u16(s.keys) || !read_rotation(in, s) || !read_position(in, s) ||
        !read_speed(in, s) || !in.read_u16(car_health) || !read_health_armour(in, s) || !in.read_u8(weapon) ||
        !in.read_bit(s.siren) || !in.read_bit(s.gear_up) || !in.read_bit(has))
        return false;
    s.car_health = car_health;
    s.weapon = weapon & 0x3F;
    s.extra_key = weapon >> 6;
    if (has && !in.read_u32(s.special)) return false;
    if (!in.read_bit(has)) return false;
    return !has || in.read_u16(s.trailer);
}

// PlayerPassengerSync::write
bool read_passenger_sync(BitStream& in, uint16_t& player, PassengerSync& s) {
    uint8_t seat = 0, weapon = 0;
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_u16(s.vehicle) || !in.read_u8(seat) ||
        !in.read_u8(weapon) || !in.read_u8(s.health) || !in.read_u8(s.armour) || !read_i16(in, s.left_right) ||
        !read_i16(in, s.up_down) || !in.read_u16(s.keys) || !read_position(in, s))
        return false;
    s.seat = seat & 0x3F;
    s.drive_by = (seat & 0x40) != 0;
    s.cuffed = (seat & 0x80) != 0;
    s.weapon = weapon & 0x3F;
    s.extra_key = weapon >> 6;
    return true;
}

// PlayerAimSync::write and PlayerBulletSync::write (open.mp Shared/NetCode/core.hpp).
bool read_aim_sync(BitStream& in, uint16_t& player, AimSync& s) {
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_u8(s.camera_mode)) return false;
    for (float* v : {&s.fx, &s.fy, &s.fz, &s.x, &s.y, &s.z, &s.pitch}) {
        if (!in.read_float(*v)) return false;
    }
    uint8_t both = 0;
    if (!in.read_u8(both) || !in.read_u8(s.aspect)) return false;
    s.zoom = both & 0x3F;
    s.weapon = both >> 6;
    return true;
}

bool read_bullet_sync(BitStream& in, uint16_t& player, BulletSync& s) {
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_u8(s.hit) || !in.read_u16(s.id)) return false;
    for (float(*place)[3] : {&s.from, &s.to, &s.offset}) {
        for (float& v : *place) {
            if (!in.read_float(v)) return false;
        }
    }
    return in.read_u8(s.weapon);
}

// PlayerUnoccupiedSync::write and PlayerTrailerSync::write (open.mp Shared/NetCode/vehicle.hpp).
bool read_empty_sync(BitStream& in, uint16_t& player, EmptySync& s) {
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_u16(s.vehicle) || !in.read_u8(s.seat)) return false;
    for (float* v : {&s.right[0], &s.right[1], &s.right[2], &s.front[0], &s.front[1], &s.front[2], &s.x, &s.y, &s.z, &s.vx,
                     &s.vy, &s.vz, &s.tx, &s.ty, &s.tz, &s.health}) {
        if (!in.read_float(*v)) return false;
    }
    return true;
}

bool read_trailer_sync(BitStream& in, uint16_t& player, TrailerSync& s) {
    if (!in.skip_bits(8) || !in.read_u16(player) || !in.read_u16(s.vehicle)) return false;
    for (float* v : {&s.x, &s.y, &s.z, &s.qw, &s.qx, &s.qy, &s.qz, &s.vx, &s.vy, &s.vz, &s.tx, &s.ty, &s.tz}) {
        if (!in.read_float(*v)) return false;
    }
    return true;
}

uint8_t percent(float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f)); }

uint8_t weapon_byte(const LocalState& local) {
    return static_cast<uint8_t>((local.weapon & 0x3F) | (local.extra_key << 6));
}

// What we send about ourselves, see PlayerFootSync::read and the others.
BitStream foot_packet(const LocalState& local) {
    BitStream s;
    s.write_u8(id::kPlayerSync);
    s.write_u16(static_cast<uint16_t>(local.left_right));
    s.write_u16(static_cast<uint16_t>(local.up_down));
    s.write_u16(local.keys);
    for (float v : {local.x, local.y, local.z}) s.write_float(v);
    FootSync rotation;
    rotation.set_heading(local.heading);
    for (float v : {rotation.qw, rotation.qx, rotation.qy, rotation.qz}) s.write_float(v);
    s.write_u8(percent(local.health));
    s.write_u8(percent(local.armour));
    s.write_u8(weapon_byte(local));
    s.write_u8(local.special_action);
    for (float v : {local.vx, local.vy, local.vz}) s.write_float(v);
    for (float v : {local.surf.x, local.surf.y, local.surf.z}) s.write_float(v);
    s.write_u16(local.surf.on);
    s.write_u16(local.anim_id);
    s.write_u16(local.anim_flags);
    return s;
}

BitStream aim_packet(const AimSync& a) {
    BitStream s;
    s.write_u8(id::kAimSync);
    s.write_u8(a.camera_mode);
    for (float v : {a.fx, a.fy, a.fz, a.x, a.y, a.z, a.pitch}) s.write_float(v);
    s.write_u8(static_cast<uint8_t>((a.zoom & 0x3F) | a.weapon << 6));
    s.write_u8(a.aspect);
    return s;
}

BitStream bullet_packet(const BulletSync& b) {
    BitStream s;
    s.write_u8(id::kBulletSync);
    s.write_u8(b.hit);
    s.write_u16(b.id);
    for (const float(*place)[3] : {&b.from, &b.to, &b.offset}) {
        for (float v : *place) s.write_float(v);
    }
    s.write_u8(b.weapon);
    return s;
}

bool same_bytes(const BitStream& a, const BitStream& b) {
    return a.bytes() == b.bytes() && memcmp(a.data(), b.data(), a.bytes()) == 0;
}

BitStream car_packet(const LocalState& local) {
    const CarSync& c = local.car;
    BitStream s;
    s.write_u8(id::kVehicleSync);
    s.write_u16(static_cast<uint16_t>(local.vehicle));
    s.write_u16(static_cast<uint16_t>(local.left_right));
    s.write_u16(static_cast<uint16_t>(local.up_down));
    s.write_u16(local.keys);
    for (float v : {c.qw, c.qx, c.qy, c.qz, c.x, c.y, c.z, c.vx, c.vy, c.vz, c.car_health}) s.write_float(v);
    s.write_u8(percent(local.health));
    s.write_u8(percent(local.armour));
    s.write_u8(weapon_byte(local));
    s.write_u8(c.siren ? 1 : 0);
    s.write_u8(c.gear_up ? 1 : 0);
    s.write_u16(c.trailer);
    s.write_u32(c.special);
    return s;
}

BitStream trailer_packet(const TrailerSync& t) {
    BitStream s;
    s.write_u8(id::kTrailerSync);
    s.write_u16(t.vehicle);
    for (float v : {t.x, t.y, t.z, t.qw, t.qx, t.qy, t.qz, t.vx, t.vy, t.vz, t.tx, t.ty, t.tz}) s.write_float(v);
    return s;
}

BitStream empty_packet(const EmptySync& e) {
    BitStream s;
    s.write_u8(id::kUnoccupiedSync);
    s.write_u16(e.vehicle);
    s.write_u8(e.seat);
    for (float v : {e.right[0], e.right[1], e.right[2], e.front[0], e.front[1], e.front[2], e.x, e.y, e.z, e.vx, e.vy, e.vz,
                    e.tx, e.ty, e.tz, e.health})
        s.write_float(v);
    return s;
}

// While spectating: where the camera is, and the keys.
BitStream spectator_packet(const LocalState& local) {
    BitStream s;
    s.write_u8(kSpectatorSync);
    s.write_u16(static_cast<uint16_t>(local.left_right));
    s.write_u16(static_cast<uint16_t>(local.up_down));
    s.write_u16(local.keys);
    for (float v : {local.x, local.y, local.z}) s.write_float(v);
    return s;
}

BitStream passenger_packet(const LocalState& local) {
    BitStream s;
    s.write_u8(id::kPassengerSync);
    s.write_u16(static_cast<uint16_t>(local.vehicle));
    s.write_u8(static_cast<uint8_t>((local.seat & 0x3F) | (local.drive_by ? 0x40 : 0)));
    s.write_u8(weapon_byte(local));
    s.write_u8(percent(local.health));
    s.write_u8(percent(local.armour));
    s.write_u16(static_cast<uint16_t>(local.left_right));
    s.write_u16(static_cast<uint16_t>(local.up_down));
    s.write_u16(local.keys);
    for (float v : {local.x, local.y, local.z}) s.write_float(v);
    return s;
}

// A key is down or something moves: goes out at the full rate.
bool busy(const LocalState& s) {
    if (s.keys != 0 || s.left_right != 0 || s.up_down != 0 || s.extra_key != 0) return true;
    if (s.vehicle >= 0 && s.seat > 0) return false;  // a passenger just sits
    const bool drives = s.vehicle >= 0;
    const float x = drives ? s.car.vx : s.vx, y = drives ? s.car.vy : s.vy, z = drives ? s.car.vz : s.vz;
    return std::fabs(x) + std::fabs(y) + std::fabs(z) > 0.001f;
}

// Nothing new since the last packet. Small tremors do not count.
bool same(const LocalState& a, const LocalState& b) {
    auto close = [](float x, float y, float tolerance) { return std::fabs(x - y) <= tolerance; };
    const CarSync &c = a.car, &d = b.car;
    return a.keys == b.keys && a.left_right == b.left_right && a.up_down == b.up_down && a.weapon == b.weapon &&
           a.special_action == b.special_action && a.extra_key == b.extra_key && a.vehicle == b.vehicle &&
           a.anim_id == b.anim_id && a.anim_flags == b.anim_flags &&
           a.seat == b.seat && a.drive_by == b.drive_by && c.siren == d.siren && c.gear_up == d.gear_up &&
           c.trailer == d.trailer && c.special == d.special && a.surf.on == b.surf.on &&
           close(a.surf.x, b.surf.x, 0.01f) && close(a.surf.y, b.surf.y, 0.01f) && close(a.surf.z, b.surf.z, 0.01f) &&
           close(a.vx, b.vx, 0.001f) && close(a.vy, b.vy, 0.001f) && close(a.vz, b.vz, 0.001f) &&
           close(c.vx, d.vx, 0.001f) && close(c.vy, d.vy, 0.001f) && close(c.vz, d.vz, 0.001f) &&
           close(a.health, b.health, 0.5f) && close(a.armour, b.armour, 0.5f) &&
           close(a.x, b.x, 0.01f) && close(a.y, b.y, 0.01f) && close(a.z, b.z, 0.01f) &&
           close(a.heading, b.heading, 0.5f) && close(c.x, d.x, 0.01f) && close(c.y, d.y, 0.01f) &&
           close(c.z, d.z, 0.01f) && close(c.qw, d.qw, 0.002f) && close(c.qx, d.qx, 0.002f) &&
           close(c.qy, d.qy, 0.002f) && close(c.qz, d.qz, 0.002f) && close(c.car_health, d.car_health, 0.5f);
}

// Another key than in the last packet: SA-MP tells at once then, whatever the rate (samp.dll 0x4120).
bool other_keys(const LocalState& a, const LocalState& b) {
    return a.keys != b.keys || a.left_right != b.left_right || a.up_down != b.up_down || a.extra_key != b.extra_key;
}

// What the network does, for the debug log: once a second the network thread writes it out.
struct NetFigures {
    struct Sender {  // another player: how evenly its sync comes
        uint32_t count = 0;
        uint64_t last_ms = 0, gap_sum = 0, gap_max = 0;
        uint32_t gaps = 0;
    };
    uint32_t in[256] = {};
    uint32_t out[256] = {};
    std::map<uint16_t, Sender> senders;
    RakClient::Stats last;
    uint64_t next_ms = 0;

    void got_sync(uint16_t player, uint64_t now) {
        Sender& s = senders[player];
        ++s.count;
        if (s.last_ms && now - s.last_ms < 5000) {
            const uint64_t gap = now - s.last_ms;
            s.gap_sum += gap;
            ++s.gaps;
            s.gap_max = std::max(s.gap_max, gap);
        }
        s.last_ms = now;
    }

    static std::string ids(const uint32_t (&counts)[256]) {
        std::string text;
        for (int i = 0; i < 256; ++i) {
            if (counts[i]) text += " " + std::to_string(i) + "x" + std::to_string(counts[i]);
        }
        return text.empty() ? " -" : text;
    }

    // Once a second: the figures for the F5 panel, and with the debug log on, the details there.
    bool write(RakClient& rak, uint64_t now, NetSummary& summary) {
        if (now < next_ms) return false;
        const double seconds = next_ms ? (now - next_ms + 1000) / 1000.0 : 1.0;
        next_ms = now + 1000;
        const RakClient::Stats s = rak.take_stats();
        summary.online = true;
        summary.ping = rak.ping_ms();
        summary.in_kb = static_cast<double>(s.bytes_in - last.bytes_in) / 1024.0 / seconds;
        summary.out_kb = static_cast<double>(s.bytes_out - last.bytes_out) / 1024.0 / seconds;
        summary.received = s.messages_in;
        summary.lost = s.lost_in;
        summary.sent = s.messages_out;
        summary.resent = s.resent;
        summary.queued = s.queued;
        if (!debuglog::enabled()) {
            last = s;
            std::fill(std::begin(in), std::end(in), 0u);
            std::fill(std::begin(out), std::end(out), 0u);
            return true;
        }
        auto d = [](uint64_t a, uint64_t b) { return static_cast<unsigned long long>(a - b); };
        DLOG("net: ping %u ms (acks %u..%u ms) | out %llu datagrams %llu B, %llu messages, %llu sent again | "
             "in %llu datagrams %llu B, %llu messages, %llu lost, %llu late, %llu twice, %llu too old | "
             "%zu without ack | %.1f s",
             rak.ping_ms(), s.ack_min_ms, s.ack_max_ms, d(s.datagrams_out, last.datagrams_out),
             d(s.bytes_out, last.bytes_out), d(s.messages_out, last.messages_out), d(s.resent, last.resent),
             d(s.datagrams_in, last.datagrams_in), d(s.bytes_in, last.bytes_in), d(s.messages_in, last.messages_in),
             d(s.lost_in, last.lost_in), d(s.late_in, last.late_in), d(s.twice_in, last.twice_in),
             d(s.too_old, last.too_old), s.unacked, seconds);
        DLOG("net: packets in%s | out%s", ids(in).c_str(), ids(out).c_str());
        for (auto& [player, x] : senders) {
            if (!x.count) continue;
            DLOG("net: player %u sync %u, between packets %llu ms on average, at most %llu ms", player, x.count,
                 static_cast<unsigned long long>(x.gaps ? x.gap_sum / x.gaps : 0),
                 static_cast<unsigned long long>(x.gap_max));
            x.count = x.gaps = 0;
            x.gap_sum = x.gap_max = 0;
        }
        last = s;
        std::fill(std::begin(in), std::end(in), 0u);
        std::fill(std::begin(out), std::end(out), 0u);
        return true;
    }
};

}  // namespace

float FootSync::heading() const {
    float h = -2.0f * std::atan2(qz, qw) * 57.29578f;
    while (h < 0) h += 360.0f;
    while (h >= 360.0f) h -= 360.0f;
    return h;
}

void FootSync::set_heading(float degrees) {
    const float half = degrees * 3.14159265f / 360.0f;
    qw = std::cos(half);
    qx = qy = 0.0f;
    qz = -std::sin(half);
}

void AimSync::set_view(float fov, float ratio) {
    // samp.dll cuts both numbers down to whole ones and then to the bits there is room for.
    zoom = static_cast<uint8_t>(static_cast<int>((fov - 35.0f) / 35.0f * 63.0f) & 0x3F);
    aspect = static_cast<uint8_t>(static_cast<int>((ratio - 1.0f) * 255.0f));
}

std::string make_client_key() {
    char name[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD len = sizeof(name);
    GetComputerNameA(name, &len);
    uint64_t h = 1469598103934665603ull;  // FNV-1a
    for (const char* p = "samp-de"; *p; ++p) h = (h ^ static_cast<uint8_t>(*p)) * 1099511628211ull;
    for (DWORD i = 0; i < len; ++i) h = (h ^ static_cast<uint8_t>(name[i])) * 1099511628211ull;
    uint64_t hi = 0;
    const uint64_t lo = _umul128(h, 1001, &hi);  // the server checks key % 1001 == 0
    char buf[48];
    if (hi)
        snprintf(buf, sizeof(buf), "%llX%016llX", static_cast<unsigned long long>(hi),
                 static_cast<unsigned long long>(lo));
    else
        snprintf(buf, sizeof(buf), "%llX", static_cast<unsigned long long>(lo));
    return buf;
}

Session::~Session() { stop(); }

void Session::start(const SessionConfig& cfg) {
    if (thread_.joinable()) return;
    cfg_ = cfg;
    stop_ = false;
    thread_ = std::thread([this] { run(); });
}

void Session::stop() {
    if (!thread_.joinable()) return;
    stop_ = true;
    thread_.join();
}

void Session::poll(std::vector<GameEvent>& out) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& e : events_) out.push_back(std::move(e));
    events_.clear();
}

void Session::notify_spawned() {
    std::lock_guard<std::mutex> lock(mu_);
    spawned_ = true;
    have_local_ = false;  // where we were before is not where we spawned
    tapped_keys_ = 0;
}

void Session::set_local_state(const LocalState& s) {
    std::lock_guard<std::mutex> lock(mu_);
    local_ = s;
    tapped_keys_ |= s.keys;
    have_local_ = true;
    local_at_ = now_ms();
}

void Session::send_chat(const std::string& text) {
    std::lock_guard<std::mutex> lock(mu_);
    chat_out_.push_back(text);
}

void Session::send_dialog_response(int id, int response, int list_item, const std::string& text) {
    std::lock_guard<std::mutex> lock(mu_);
    dialog_out_.push_back({id, response, list_item, text});
}

void Session::queue_rpc(uint8_t id, BitStream&& data) {
    std::lock_guard<std::mutex> lock(mu_);
    rpc_out_.push_back({id, std::move(data)});
}

void Session::send_enter_vehicle(int vehicle, bool as_passenger) {
    BitStream bs;
    bs.write_u16(static_cast<uint16_t>(vehicle));
    bs.write_u8(as_passenger ? 1 : 0);
    queue_rpc(rpc::kEnterVehicle, std::move(bs));
}

void Session::send_exit_vehicle(int vehicle) {
    BitStream bs;
    bs.write_u16(static_cast<uint16_t>(vehicle));
    queue_rpc(rpc::kExitVehicle, std::move(bs));
}

void Session::send_vehicle_death(int vehicle) {
    BitStream bs;
    bs.write_u16(static_cast<uint16_t>(vehicle));
    queue_rpc(rpc::kVehicleDeath, std::move(bs));
}

void Session::send_vehicle_damage(int vehicle, uint32_t panels, uint32_t doors, uint8_t lights, uint8_t tyres) {
    BitStream bs;
    bs.write_u16(static_cast<uint16_t>(vehicle));
    bs.write_u32(panels);
    bs.write_u32(doors);
    bs.write_u8(lights);
    bs.write_u8(tyres);
    queue_rpc(rpc::kVehicleDamage, std::move(bs));
}

void Session::queue_packet(BitStream&& data) {
    std::lock_guard<std::mutex> lock(mu_);
    packet_out_.push_back(std::move(data));
}

void Session::send_death(int reason, int killer) {
    BitStream bs;
    bs.write_u8(static_cast<uint8_t>(reason));
    bs.write_u16(static_cast<uint16_t>(killer));
    queue_rpc(rpc::kDeath, std::move(bs));
    std::lock_guard<std::mutex> lock(mu_);
    died_ = true;
}

void Session::send_damage(bool taken, int player, float amount, int weapon, int bodypart) {
    BitStream bs;
    bs.write_bit(taken);
    bs.write_u16(static_cast<uint16_t>(player));
    bs.write_float(amount);
    bs.write_u32(static_cast<uint32_t>(weapon));
    bs.write_u32(static_cast<uint32_t>(bodypart));
    queue_rpc(rpc::kGiveTakeDamage, std::move(bs));
}

void Session::send_damage_to_actor(int actor, float amount, int weapon, int bodypart) {
    BitStream bs;
    bs.write_bit(false);
    bs.write_u16(static_cast<uint16_t>(actor));
    bs.write_float(amount);
    bs.write_u32(static_cast<uint32_t>(weapon));
    bs.write_u32(static_cast<uint32_t>(bodypart));
    queue_rpc(rpc::kDamageActor, std::move(bs));
}

void Session::respawn() {
    std::lock_guard<std::mutex> lock(mu_);
    respawn_ = true;
}

void Session::send_stats(int32_t money, int32_t drunk_level) {
    BitStream bs;
    bs.write_u8(kStatsSync);
    bs.write_u32(static_cast<uint32_t>(money));
    bs.write_u32(static_cast<uint32_t>(drunk_level));
    queue_packet(std::move(bs));
}

void Session::send_shot(const BulletSync& shot) {
    std::lock_guard<std::mutex> lock(mu_);
    shot_out_.push_back(bullet_packet(shot));
}

void Session::send_empty(const EmptySync& vehicle) {
    std::lock_guard<std::mutex> lock(mu_);
    empty_out_.push_back(empty_packet(vehicle));
}

void Session::send_weapons(const WeaponSlot (&slots)[13], uint32_t changed, int player, int actor) {
    BitStream bs;
    bs.write_u8(kWeaponsUpdate);
    bs.write_u16(static_cast<uint16_t>(player));
    bs.write_u16(static_cast<uint16_t>(actor));
    for (uint8_t k = 0; k < 13; ++k) {
        if (!(changed >> k & 1)) continue;
        bs.write_u8(k);
        bs.write_u8(slots[k].weapon);
        bs.write_u16(slots[k].ammo);
    }
    queue_packet(std::move(bs));
}

void Session::request_class(int index) {
    BitStream bs;
    bs.write_u32(static_cast<uint32_t>(index));
    queue_rpc(rpc::kRequestClass, std::move(bs));
}

void Session::request_spawn() { queue_rpc(rpc::kRequestSpawn, BitStream()); }

void Session::choose_class_after_death() {
    std::lock_guard<std::mutex> lock(mu_);
    force_class_ = true;
}

void Session::send_interior(int interior) {
    BitStream bs;
    bs.write_u8(static_cast<uint8_t>(interior));
    queue_rpc(rpc::kInteriorChange, std::move(bs));
}

void Session::send_pickup(int pickup) {
    BitStream bs;
    bs.write_u32(static_cast<uint32_t>(pickup));
    queue_rpc(rpc::kPickedUp, std::move(bs));
}

void Session::send_textdraw_click(int textdraw) {
    BitStream bs;
    bs.write_u16(static_cast<uint16_t>(textdraw));
    queue_rpc(rpc::kTextDrawClick, std::move(bs));
}

namespace {
void write(BitStream& bs, const msg::Vec& v) {
    for (const float f : {v.x, v.y, v.z}) bs.write_float(f);
}
}  // namespace

void Session::send_edited(int answer, bool player_object, int object, const msg::Vec& at, const msg::Vec& degrees) {
    BitStream bs;
    bs.write_bit(player_object);
    bs.write_u16(static_cast<uint16_t>(object));
    bs.write_u32(static_cast<uint32_t>(answer));
    write(bs, at);
    write(bs, degrees);
    queue_rpc(msg::EditObject::kId, std::move(bs));
}

void Session::send_edited(int answer, int slot, const msg::AttachedObject& w) {
    BitStream bs;
    bs.write_u32(static_cast<uint32_t>(answer));
    bs.write_u32(static_cast<uint32_t>(slot));
    bs.write_u32(w.model);
    bs.write_u32(w.bone);
    write(bs, w.offset);
    write(bs, w.rot);
    write(bs, w.scale);
    bs.write_u32(w.colour1);
    bs.write_u32(w.colour2);
    queue_rpc(msg::EditWorn::kId, std::move(bs));
}

void Session::send_chosen(int object, int model, const msg::Vec& at) {
    BitStream bs;
    bs.write_u32(0);  // samp.dll always says so, also of an object only this player has
    bs.write_u16(static_cast<uint16_t>(object));
    bs.write_u32(static_cast<uint32_t>(model));
    write(bs, at);
    queue_rpc(msg::kObjectSelect, std::move(bs));
}

void Session::request_scores() { queue_rpc(rpc::kScores, BitStream()); }

void Session::send_click_player(int player, int source) {
    BitStream bs;
    bs.write_u16(static_cast<uint16_t>(player));
    bs.write_u8(static_cast<uint8_t>(source));
    queue_rpc(rpc::kClickPlayer, std::move(bs));
}

void Session::send_click_map(float x, float y, float z) {
    BitStream bs;
    bs.write_float(x);
    bs.write_float(y);
    bs.write_float(z);
    queue_rpc(rpc::kClickMap, std::move(bs));
}

void Session::send_menu_row(int row) {
    BitStream bs;
    bs.write_u8(static_cast<uint8_t>(row));
    queue_rpc(rpc::kMenuRow, std::move(bs));
}

void Session::send_menu_left() { queue_rpc(rpc::kMenuLeft, BitStream()); }

void Session::send_camera_target(const CameraTarget& target) {
    BitStream bs;
    bs.write_u16(target.object);
    bs.write_u16(target.vehicle);
    bs.write_u16(target.player);
    bs.write_u16(target.actor);
    queue_rpc(rpc::kCameraTarget, std::move(bs));
}

void Session::send_rcon(const std::string& command) {
    BitStream bs;
    bs.write_u8(kRconCommand);
    bs.write_u32(static_cast<uint32_t>(command.size()));
    bs.write_bytes(command.data(), command.size());
    queue_packet(std::move(bs));
}

NetSummary Session::net_summary() {
    std::lock_guard<std::mutex> lock(mu_);
    return summary_;
}

std::vector<PlayerRow> Session::players() {
    std::lock_guard<std::mutex> lock(mu_);
    return rows_;
}

void Session::push(GameEvent&& e) {
    std::lock_guard<std::mutex> lock(mu_);
    events_.push_back(std::move(e));
}

void Session::chat(uint32_t colour, const std::string& text) {
    NLOG("chat: %s", text.c_str());
    GameEvent e;
    e.kind = GameEvent::Kind::Chat;
    e.colour = colour;
    e.text = text;
    e.own = true;
    push(std::move(e));
}

void Session::run() {
    RakClient rak;
    std::vector<Packet> packets;
    std::map<uint16_t, PlayerRow> players;
    enum class Phase { Connecting, Joining, InGame, Spawned, Dead, Over } phase = Phase::Connecting;
    SpawnInfo spawn;
    bool have_spawn = false;
    bool spawn_sent = false;  // the game was told to spawn: the class answer must not ask again
    bool spawn_asked = false; // RequestSpawn is on its way: only then does the server's plain "yes" count
    bool force_class = false; // ForceClassSelection: after the next death the class selection comes again
    bool spectating = false;
    uint16_t my_id = 0xFFFF;
    uint64_t reconnect_at = now_ms();
    bool first_attempt = true;
    bool restarting = false;  // the server's mode ended and no new one has begun
    uint64_t next_sync = 0;
    uint64_t idle_until = 0;
    uint32_t foot_rate = kSyncMovingMs, car_rate = kSyncMovingMs;  // ms between our syncs, the server says
    ServerInfo server;
    uint64_t aim_looked_at = 0, aim_told_at = 0;  // the last look at our aim, and the last time it or a sync went out
    BitStream last_aim;
    std::bitset<256> unhandled;       // RPCs already reported in the log
    std::bitset<256> bad_sync;        // packets of other players that did not parse, the same
    LocalState last_sent;
    const std::string key = make_client_key();

    auto publish_players = [&] {
        std::vector<PlayerRow> rows;
        rows.reserve(players.size());
        for (const auto& [id, row] : players) rows.push_back(row);
        std::lock_guard<std::mutex> lock(mu_);
        rows_.swap(rows);
    };
    auto event = [&](GameEvent::Kind kind) {
        GameEvent e;
        e.kind = kind;
        return e;
    };
    // A packet about another player.
    NetFigures figures;
    auto on_sync = [&](uint8_t pid, GameEvent::Kind kind, const uint8_t* data, size_t size, auto read,
                       bool place = true) {
        BitStream bs(data, size);
        uint16_t from = 0xFFFF;
        GameEvent e = event(kind);
        if (!read(bs, from, e)) {
            if (!bad_sync.test(pid)) NLOG("samp: packet %u did not parse (%zu bytes)", pid, size);
            bad_sync.set(pid);
            return;
        }
        if (from == my_id) return;
        if (place) figures.got_sync(from, now_ms());
        e.i[0] = from;
        e.time_us = now_us();
        push(std::move(e));
    };
    auto send_rpc = [&](uint8_t id, const BitStream& bs) {
        DLOG("rpc out %u, %zu bits", id, bs.bits());
        rak.send_rpc(id, bs, Reliability::Reliable);
    };
    auto tell_spawn_info = [&] {
        GameEvent e = event(GameEvent::Kind::SpawnInfo);
        e.spawn = spawn;
        push(std::move(e));
    };
    auto spawn_again = [&] {  // at the last spawn info, like SA-MP after a death or spectating
        GameEvent e = event(GameEvent::Kind::Spawn);
        e.spawn = spawn;
        push(std::move(e));
        spawn_sent = true;
    };
    auto choose_class = [&] {
        push(event(GameEvent::Kind::ChooseClass));
        if (!cfg_.auto_spawn) return;
        BitStream first;
        first.write_u32(0);
        send_rpc(rpc::kRequestClass, first);
    };
    auto forget = [&] {
        players.clear();
        publish_players();
        have_spawn = false;
        spawn_sent = spawn_asked = false;
        force_class = false;
        spectating = false;
    };
    auto leave = [&](const char* reason) {
        phase = Phase::Over;
        GameEvent e = event(GameEvent::Kind::Left);
        e.text = reason;
        push(std::move(e));
    };

    auto on_rpc = [&](uint8_t rpc_id, BitStream& in) {
        switch (rpc_id) {
        case rpc::kInitGame: {
            bool b = false;
            float f = 0;
            uint32_t u = 0;
            uint8_t hour = 12, weather = 1;
            std::string server_name;
            // PlayerInit::write order (open.mp NetCode/core.hpp)
            ServerInfo info;
            bool no_markers = false;
            bool tags_need_sight = true;  // SA-MP's m_bNameTagLOS, false after DisableNameTagLOS
            bool ok = in.read_bit(info.zone_names) && in.read_bit(info.cj_walk) && in.read_bit(b) && in.read_bit(b) &&
                      in.read_float(f) && in.read_bit(info.stunt_bonus) && in.read_float(info.name_tag_distance) &&
                      in.read_bit(no_markers) && in.read_bit(tags_need_sight) && in.read_bit(info.manual_engine) &&
                      in.read_u32(info.classes) && in.read_u16(my_id) && in.read_bit(info.name_tags) &&
                      in.read_u32(info.player_markers) &&
                      in.read_u8(hour) && in.read_u8(weather) && in.read_float(info.gravity) && in.read_bit(b) &&
                      in.read_u32(u) && in.read_bit(b) && in.read_u32(info.foot_rate) && in.read_u32(info.car_rate) &&
                      in.read_u32(info.weapon_rate) && in.read_u32(u) && in.read_u32(info.lag_comp) &&
                      in.read_str8(server_name);
            info.interior_markers = !no_markers;
            info.name_tags_through_walls = !tags_need_sight;
            if (ok && !in.read_bytes(info.vehicle_models, sizeof(info.vehicle_models)))
                memset(info.vehicle_models, 0, sizeof(info.vehicle_models));
            uint32_t protects = 0;
            info.vehicle_friendly_fire = ok && in.read_u32(protects) && protects != 0;
            if (!ok) {
                NLOG("samp: InitGame did not parse fully");
                info = ServerInfo();
            }
            server = info;
            foot_rate = std::clamp<uint32_t>(info.foot_rate, kSyncFastestMs, 200);
            car_rate = std::clamp<uint32_t>(info.car_rate, kSyncFastestMs, 200);
            NLOG("samp: name tags %d up to %.0f m%s, markers %u, CJ walk %d, zone names %d, entrances %d, sync every "
                 "%u / %u / %u ms",
                 info.name_tags, info.name_tag_distance, info.name_tags_through_walls ? " through walls" : "",
                 info.player_markers, info.cj_walk, info.zone_names, info.interior_markers, info.foot_rate, info.car_rate,
                 info.weapon_rate);
            phase = Phase::InGame;
            restarting = false;
            {  // the others may have come before this: forget() has emptied the list
                PlayerRow me;
                me.id = my_id;
                me.name = cfg_.name;
                me.me = true;
                players[my_id] = me;
            }
            publish_players();
            NLOG("samp: joined '%s' as player %u", server_name.c_str(), my_id);
            my_id_ = my_id;
            chat(kStatusColour, tr(Id::net_joined, {{"server", text::utf8_from_server(server_name.substr(0, 64))}}));
            GameEvent j = event(GameEvent::Kind::Joined);
            j.text = server_name;
            j.server = info;
            push(std::move(j));
            GameEvent t = event(GameEvent::Kind::SetTime);
            t.i[0] = hour;
            push(std::move(t));
            GameEvent w = event(GameEvent::Kind::SetWeather);
            w.i[0] = weather;
            push(std::move(w));
            choose_class();
            break;
        }
        case rpc::kModeRestart:  // the connection stays, a new InitGame follows when the next mode is up
            NLOG("samp: the server's mode restarts");
            forget();
            leave("restart");
            restarting = true;
            chat(kInfoColour, tr(Id::net_restarting));
            break;
        case rpc::kClientMessage: {
            uint32_t colour = 0;
            std::string text;
            if (in.read_u32(colour) && in.read_str32(text, 1024)) {
                NLOG("chat: %s", text.c_str());
                GameEvent e = event(GameEvent::Kind::Chat);
                e.colour = colour >> 8;
                e.text = keynames::insert(text);
                push(std::move(e));
            }
            break;
        }
        case rpc::kChat: {
            uint16_t from = 0;
            std::string text;
            if (in.read_u16(from) && in.read_str8(text)) {
                auto it = players.find(from);
                std::string line = (it != players.end() ? it->second.name : std::string("?")) + ": " + text;
                NLOG("chat: %s", line.c_str());
                GameEvent e = event(GameEvent::Kind::Chat);
                e.colour = 0xFFFFFF;
                e.text = std::move(line);
                push(std::move(e));
            }
            break;
        }
        case rpc::kPlayerJoin: {
            uint16_t pid = 0;
            uint32_t colour = 0;
            uint8_t npc = 0;
            std::string name;
            if (in.read_u16(pid) && in.read_u32(colour) && in.read_u8(npc) && in.read_str8(name)) {
                PlayerRow& row = players[pid];
                row.id = pid;
                row.name = name;
                row.colour = colour;
                row.npc = npc != 0;
                publish_players();
                NLOG("samp: player %u '%s' is here", pid, name.c_str());
            }
            break;
        }
        case rpc::kPlayerQuit: {
            uint16_t pid = 0;
            if (in.read_u16(pid)) {
                players.erase(pid);
                publish_players();
                GameEvent e = event(GameEvent::Kind::PlayerRemove);
                e.i[0] = pid;
                push(std::move(e));
            }
            break;
        }
        case rpc::kPlayerStreamIn: {
            uint16_t pid = 0;
            uint32_t colour = 0;
            GameEvent e = event(GameEvent::Kind::PlayerAdd);
            SpawnInfo& s = e.spawn;
            if (in.read_u16(pid) && in.read_u8(s.team) && in.read_u32(s.skin) && in.read_float(s.x) &&
                in.read_float(s.y) && in.read_float(s.z) && in.read_float(s.rot) && in.read_u32(colour)) {
                e.i[0] = pid;
                e.colour = colour;
                auto it = players.find(pid);
                if (it != players.end()) e.text = it->second.name;
                NLOG("samp: player %u '%s' streamed in: skin %u at %.1f %.1f %.1f", pid, e.text.c_str(), s.skin, s.x,
                     s.y, s.z);
                push(std::move(e));
            }
            break;
        }
        case rpc::kPlayerStreamOut: {
            uint16_t pid = 0;
            if (in.read_u16(pid)) {
                NLOG("samp: player %u streamed out", pid);
                GameEvent e = event(GameEvent::Kind::PlayerRemove);
                e.i[0] = pid;
                push(std::move(e));
            }
            break;
        }
        case rpc::kRequestClass: {
            uint8_t selectable = 0;
            SpawnInfo s;
            if (in.read_u8(selectable) && read_spawn(in, s)) {
                NLOG("samp: class: skin %u at %.1f %.1f %.1f, selectable %u", s.skin, s.x, s.y, s.z, selectable);
                if (selectable) {  // SA-MP forgets one that may not be taken
                    spawn = s;
                    have_spawn = true;
                    tell_spawn_info();
                }
                GameEvent e = event(GameEvent::Kind::Class);
                e.i[0] = selectable != 0;
                e.spawn = s;
                push(std::move(e));
                if (selectable && cfg_.auto_spawn && phase == Phase::InGame && !spawn_sent) {
                    spawn_asked = true;
                    send_rpc(rpc::kRequestSpawn, BitStream());
                }
            }
            break;
        }
        case rpc::kSetSpawnInfo: {
            SpawnInfo s;
            if (read_spawn(in, s)) {
                spawn = s;
                have_spawn = true;
                tell_spawn_info();
                NLOG("samp: spawn info: skin %u at %.1f %.1f %.1f", s.skin, s.x, s.y, s.z);
            }
            break;
        }
        case rpc::kRequestSpawn: {
            // A byte from SA-MP's server, a u32 from open.mp. 2 = the server's SpawnPlayer: spawn without asking.
            uint8_t allow = 0;
            if (!in.read_u8(allow)) break;
            const bool spawns = allow == 2 || (allow && spawn_asked);
            NLOG("samp: spawn %s (%u)%s", allow ? "allowed" : "refused", allow,
                 !spawns && allow ? ", but nobody asked" : spawns && !have_spawn ? ", but there is no spawn info" : "");
            spawn_asked = false;
            if (spawns && have_spawn) spawn_again();
            else push(event(GameEvent::Kind::SpawnRefused));
            break;
        }
        case rpc::kConnectionRejected: {
            uint8_t reason = 0;
            in.read_u8(reason);
            switch (reason) {
            case 1:
                chat(kStatusColour, tr(Id::net_rejected_version));
                break;
            case 2:
                chat(kStatusColour, tr(Id::net_rejected_name));
                chat(kStatusColour, tr(Id::net_rejected_name_length));
                chat(kStatusColour, tr(Id::net_rejected_name_letters));
                break;
            case 3:
                chat(kStatusColour, tr(Id::net_rejected_mod));
                break;
            default:
                chat(kStatusColour, tr(Id::net_rejected_slot));
                break;
            }
            leave("rejected");
            break;
        }
        case rpc::kSetPlayerPos:
        case rpc::kCameraPos: {
            GameEvent e = event(rpc_id == rpc::kSetPlayerPos ? GameEvent::Kind::SetPos : GameEvent::Kind::CameraPos);
            if (in.read_float(e.f[0]) && in.read_float(e.f[1]) && in.read_float(e.f[2])) push(std::move(e));
            break;
        }
        case rpc::kCameraLookAt: {
            GameEvent e = event(GameEvent::Kind::CameraLookAt);
            uint8_t cut = 0;
            if (!in.read_float(e.f[0]) || !in.read_float(e.f[1]) || !in.read_float(e.f[2])) break;
            if (in.read_u8(cut)) e.i[0] = cut;  // CAMERA_MOVE, CAMERA_CUT
            push(std::move(e));
            break;
        }
        case rpc::kSetFacing:
        case rpc::kSetHealth:
        case rpc::kSetArmour: {
            GameEvent e = event(rpc_id == rpc::kSetFacing   ? GameEvent::Kind::SetFacing
                                : rpc_id == rpc::kSetHealth ? GameEvent::Kind::SetHealth
                                                            : GameEvent::Kind::SetArmour);
            if (in.read_float(e.f[0])) push(std::move(e));
            break;
        }
        case rpc::kCameraBehind:
            push(event(GameEvent::Kind::CameraBehind));
            break;
        case rpc::kControllable:
        case rpc::kSetWeather:
        case rpc::kSetInterior: {
            uint8_t v = 0;
            if (in.read_u8(v)) {
                GameEvent e = event(rpc_id == rpc::kControllable ? GameEvent::Kind::Controllable
                                    : rpc_id == rpc::kSetWeather ? GameEvent::Kind::SetWeather
                                                                 : GameEvent::Kind::SetInterior);
                e.i[0] = v;
                push(std::move(e));
            }
            break;
        }
        case rpc::kSetTime: {
            uint8_t h = 0, m = 0;
            if (in.read_u8(h) && in.read_u8(m)) {
                GameEvent e = event(GameEvent::Kind::SetTime);
                e.i[0] = h;
                e.i[1] = m;
                push(std::move(e));
            }
            break;
        }
        case rpc::kSetSkin: {
            uint32_t pid = 0, skin = 0;
            if (in.read_u32(pid) && in.read_u32(skin)) {
                GameEvent e = event(pid == my_id ? GameEvent::Kind::SetSkin : GameEvent::Kind::PlayerSkin);
                if (pid == my_id) {
                    e.i[0] = static_cast<int32_t>(skin);
                } else {
                    e.i[0] = static_cast<int32_t>(pid);
                    e.i[1] = static_cast<int32_t>(skin);
                }
                push(std::move(e));
            }
            break;
        }
        case rpc::kGiveWeapon: {
            uint32_t weapon = 0, ammo = 0;
            if (in.read_u32(weapon) && in.read_u32(ammo)) {
                GameEvent e = event(GameEvent::Kind::GiveWeapon);
                e.i[0] = static_cast<int32_t>(weapon);
                e.i[1] = static_cast<int32_t>(ammo);
                push(std::move(e));
            }
            break;
        }
        case rpc::kResetWeapons:
            push(event(GameEvent::Kind::ResetWeapons));
            break;
        case rpc::kGiveMoney: {
            uint32_t money = 0;
            if (in.read_u32(money)) {
                GameEvent e = event(GameEvent::Kind::GiveMoney);
                e.i[0] = static_cast<int32_t>(money);
                push(std::move(e));
            }
            break;
        }
        case rpc::kResetMoney:
            push(event(GameEvent::Kind::ResetMoney));
            break;
        case rpc::kGameText: {
            uint32_t style = 0, time = 0;
            std::string text;
            if (in.read_u32(style) && in.read_u32(time) && in.read_str32(text, 1024)) {
                NLOG("samp: game text (style %u, %u ms): %s", style, time, text.c_str());
                GameEvent e = event(GameEvent::Kind::GameText);
                e.text = std::move(text);
                e.i[0] = static_cast<int32_t>(time);
                e.i[1] = static_cast<int32_t>(style);
                push(std::move(e));
            }
            break;
        }
        case rpc::kShowDialog: {
            uint16_t dialog_id = 0;
            uint8_t style = 0;
            GameEvent e = event(GameEvent::Kind::Dialog);
            if (in.read_u16(dialog_id) && in.read_u8(style) && in.read_str8(e.strings[0]) && in.read_str8(e.strings[1]) &&
                in.read_str8(e.strings[2]) && read_compressed_string(in, e.text)) {
                e.i[0] = static_cast<int16_t>(dialog_id);
                e.i[1] = style;
                NLOG("samp: dialog %d, style %u, '%s', %zu chars", e.i[0], style, e.strings[0].c_str(), e.text.size());
                push(std::move(e));
            } else {
                NLOG("samp: dialog did not parse");
            }
            break;
        }
        case rpc::kForceClassSelection:
            force_class = true;
            NLOG("samp: the class selection comes again after the next death");
            break;
        default:
            if (rpc_id == rpc::kSpectating) {
                BitStream copy = in;
                uint32_t on = 0;
                if (copy.read_u32(on)) {
                    // SA-MP's client spawns when the spectating ends, also if it never spawned before: servers show
                    // their intro this way right after the login.
                    if (spectating && !on && have_spawn &&
                        (phase == Phase::InGame || phase == Phase::Spawned || phase == Phase::Dead))
                        spawn_again();
                    spectating = on != 0;
                    NLOG("samp: spectating %s", spectating ? "on" : "off");
                }
            }
            if (msg::is_world_rpc(rpc_id)) {
                if (rpc_id == msg::PlayerName::kId) {
                    BitStream copy = in;
                    msg::PlayerName m;
                    if (m.read(copy) && m.success == 1 && players.count(m.player)) {
                        players[m.player].name = m.name;
                        publish_players();
                    }
                } else if (rpc_id == msg::PlayerColour::kId) {
                    BitStream copy = in;
                    msg::PlayerColour m;
                    if (m.read(copy) && players.count(m.player)) {
                        players[m.player].colour = m.colour;
                        publish_players();
                    }
                } else if (rpc_id == msg::Scores::kId) {
                    BitStream copy = in;
                    msg::Scores m;
                    if (m.read(copy)) {
                        for (const msg::Scores::Row& r : m.rows) {
                            auto it = players.find(r.player);
                            if (it == players.end()) continue;
                            it->second.score = r.score;
                            it->second.ping = r.ping;
                        }
                        publish_players();
                    }
                    break;  // the game needs nothing else from it
                } else if (rpc_id == msg::DeathMessage::kId) {
                    msg::DeathMessage m;
                    if (!m.read(in)) break;
                    // The names now: who has just left is not there any more when the game gets to it.
                    GameEvent e = event(GameEvent::Kind::Kill);
                    e.i[0] = m.reason;
                    if (const auto it = players.find(m.killer); it != players.end()) {
                        e.strings[0] = it->second.name;
                        e.colour = it->second.colour;
                    }
                    if (const auto it = players.find(m.player); it != players.end()) {
                        e.strings[1] = it->second.name;
                        e.i[1] = static_cast<int32_t>(it->second.colour);
                    }
                    push(std::move(e));
                    break;
                }
                GameEvent e = event(GameEvent::Kind::World);
                e.i[0] = rpc_id;
                e.data = in;
                push(std::move(e));
                break;
            }
            if (rpc_id == kServerTimeRpc) break;  // open.mp: the server's clock in ms, a minute apart; nothing needs it
            if (!unhandled.test(rpc_id)) NLOG("samp: rpc %u (%zu bits) not handled", rpc_id, in.bits());
            unhandled.set(rpc_id);
            break;
        }
    };

    while (!stop_) {
        const uint64_t now = now_ms();
        if (reconnect_at && now >= reconnect_at) {
            reconnect_at = 0;
            phase = Phase::Connecting;
            forget();
            my_id = 0xFFFF;
            my_id_ = -1;
            accepted_ = false;
            const std::string address = cfg_.host + ":" + std::to_string(cfg_.port);
            if (!first_attempt) chat(kStatusColour, tr(Id::net_connecting, {{"server", address}}));
            first_attempt = false;
            if (!rak.connect(cfg_.host, cfg_.port, cfg_.password)) {
                chat(kStatusColour, tr(Id::net_cannot_connect, {{"server", address}}));
                reconnect_at = now + kReconnectMs;
            }
        }

        packets.clear();
        rak.update(packets, 5);
        if (NetSummary summary; rak.state() == RakClient::State::Connected && figures.write(rak, now, summary)) {
            std::lock_guard<std::mutex> lock(mu_);
            summary_ = summary;
        }
        for (Packet& p : packets) {
            if (p.data.empty()) continue;
            size_t skip = 0;
            uint8_t pid = p.data[0];
            if (pid == id::kTimestamp && p.data.size() > 5) {
                skip = 5;
                pid = p.data[5];
            }
            ++figures.in[pid];
            switch (pid) {
            case id::kConnectionRequestAccepted: {
                chat(kStatusColour, tr(Id::net_joining));
                phase = Phase::Joining;
                accepted_ = true;
                BitStream bs;
                bs.write_u32(kVersion037);
                bs.write_u8(1);
                bs.write_str8(cfg_.name);
                bs.write_u32(rak.token() ^ kVersion037);
                bs.write_str8(key);
                const std::string version = cfg_.client_version == "R3" || cfg_.client_version == "R5"
                                                ? cfg_.client_version : "R2";
                bs.write_str8("0.3.7-" + version);
                NLOG("samp: reporting client version 0.3.7-%s", version.c_str());
                send_rpc(rpc::kPlayerConnect, bs);
                break;
            }
            case id::kConnectionAttemptFailed:
                chat(kStatusColour, tr(Id::net_no_answer));
                break;
            case id::kNoFreeIncomingConnections:
                chat(kStatusColour, tr(Id::net_full));
                break;
            case id::kDisconnectionNotification:
                chat(kStatusColour, tr(Id::net_closed));
                // Its world stays around the player, who walks on in it, as in SA-MP.
                if (phase == Phase::InGame || phase == Phase::Spawned || phase == Phase::Dead)
                    push(event(GameEvent::Kind::Closed));
                else if (phase != Phase::Over)
                    leave("closed");
                if (restarting) reconnect_at = now + kLookAgainMs;
                break;
            case id::kConnectionBanned:
                chat(kStatusColour, tr(Id::net_banned));
                leave("banned");
                break;
            case id::kInvalidPassword:
                chat(kStatusColour, tr(Id::net_wrong_password));
                leave("password");
                break;
            case id::kConnectionLost:
                chat(kStatusColour, tr(Id::net_lost));
                forget();
                leave("lost");
                chat(kInfoColour, tr(Id::net_restarting));
                reconnect_at = now + kReconnectMs;
                break;
            case id::kMarkersSync: {
                GameEvent e = event(GameEvent::Kind::Markers);
                e.data = BitStream(p.data.data() + skip + 1, p.data.size() - skip - 1);
                if (p.data.size() > skip) push(std::move(e));
                break;
            }
            case id::kPlayerSync:
                on_sync(pid, GameEvent::Kind::PlayerSync, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_foot_sync(in, from, e.foot); });
                break;
            case id::kVehicleSync:
                on_sync(pid, GameEvent::Kind::PlayerDrive, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_car_sync(in, from, e.car); });
                break;
            case id::kPassengerSync:
                on_sync(pid, GameEvent::Kind::PlayerRide, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_passenger_sync(in, from, e.ride); });
                break;
            case id::kUnoccupiedSync:
                on_sync(pid, GameEvent::Kind::VehicleEmpty, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_empty_sync(in, from, e.empty); },
                        false);
                break;
            case id::kTrailerSync:
                on_sync(pid, GameEvent::Kind::VehicleTowed, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_trailer_sync(in, from, e.towed); },
                        false);
                break;
            case id::kAimSync:
                on_sync(pid, GameEvent::Kind::PlayerAim, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_aim_sync(in, from, e.aim); }, false);
                break;
            case id::kBulletSync:
                on_sync(pid, GameEvent::Kind::PlayerShot, p.data.data() + skip, p.data.size() - skip,
                        [](BitStream& in, uint16_t& from, GameEvent& e) { return read_bullet_sync(in, from, e.shot); },
                        false);
                break;
            case id::kRpc: {
                BitStream bs(p.data.data() + skip, p.data.size() - skip);
                uint8_t rpc_id = 0;
                uint32_t bits = 0;
                if (!bs.skip_bits(8) || !bs.read_u8(rpc_id) || !bs.read_compressed_u32(bits)) break;
                std::vector<uint8_t> raw((bits + 7) / 8 + 1, 0);
                if (bits && !bs.read_bits(raw.data(), bits, false)) {
                    NLOG("samp: rpc %u is shorter than its %u bits", rpc_id, bits);
                    break;
                }
                BitStream in = BitStream::from_bits(raw.data(), bits);
                if (debuglog::enabled()) {
                    BitStream copy = in;
                    const std::string what = msg::describe(rpc_id, copy);
                    DLOG("rpc in %u, %u bits%s%s", rpc_id, bits, what.empty() ? "" : ": ", what.c_str());
                }
                on_rpc(rpc_id, in);
                break;
            }
            default:
                break;
            }
        }

        bool spawned = false, died = false, respawn = false;
        bool have_local = false;
        uint64_t local_at = 0;
        LocalState local;
        std::vector<std::string> outgoing;
        std::vector<DialogResponse> responses;
        std::vector<Rpc> rpcs;
        std::vector<BitStream> out_packets, shots, empties;
        {
            std::lock_guard<std::mutex> lock(mu_);
            spawned = spawned_;
            spawned_ = false;
            died = died_;
            died_ = false;
            respawn = respawn_;
            respawn_ = false;
            if (std::exchange(force_class_, false)) force_class = true;
            out_packets.swap(packet_out_);
            shots.swap(shot_out_);
            empties.swap(empty_out_);
            have_local = have_local_;
            local_at = local_at_;
            local = local_;
            local.keys |= tapped_keys_;
            outgoing.swap(chat_out_);
            responses.swap(dialog_out_);
            rpcs.swap(rpc_out_);
        }
        const bool connected = rak.state() == RakClient::State::Connected;
        if (died && phase == Phase::Spawned) {
            phase = Phase::Dead;
            NLOG("samp: we died");
        }
        if (!connected) {  // in the world the server left behind: the player spawns where it did the last time
            if (respawn && phase == Phase::Dead && have_spawn) spawn_again();
            if (spawned && phase == Phase::Dead) phase = Phase::Spawned;
            continue;
        }
        if (respawn && phase == Phase::Dead) {
            if (force_class) {  // the server asks for a class again, its answer leads to the spawn
                force_class = false;
                spawn_sent = spawn_asked = false;
                phase = Phase::InGame;
                choose_class();
                NLOG("samp: back to the class selection");
            } else {
                spawn_again();
                NLOG("samp: spawning again at %.1f %.1f %.1f", spawn.x, spawn.y, spawn.z);
            }
        }
        if (spawned && (phase == Phase::InGame || phase == Phase::Spawned || phase == Phase::Dead)) {
            send_rpc(rpc::kSpawn, BitStream());
            phase = Phase::Spawned;
            NLOG("samp: told the server we spawned");
        }
        for (const DialogResponse& r : responses) {
            BitStream bs;
            bs.write_u16(static_cast<uint16_t>(r.id));
            bs.write_u8(static_cast<uint8_t>(r.response));
            bs.write_u16(static_cast<uint16_t>(r.list_item));
            bs.write_str8(r.text);
            send_rpc(rpc::kDialogResponse, bs);
            NLOG("samp: dialog %d answered: button %d, item %d", r.id, r.response, r.list_item);
        }
        if (server.lag_comp && phase == Phase::Spawned) {
            for (const BitStream& b : shots) {
                ++figures.out[id::kBulletSync];
                rak.send(b, Reliability::UnreliableSequenced);
            }
        }
        for (const Rpc& r : rpcs) {
            if (r.id == rpc::kRequestSpawn) spawn_asked = true;
            send_rpc(r.id, r.data);
        }
        for (const BitStream& b : out_packets) {
            if (b.bytes()) ++figures.out[b.data()[0]];
            rak.send(b, Reliability::Reliable);
        }
        for (const std::string& text : outgoing) {
            BitStream bs;
            if (!text.empty() && text[0] == '/') {
                bs.write_str32(text);
                send_rpc(rpc::kCommand, bs);
            } else {
                bs.write_str8(text);
                send_rpc(rpc::kChat, bs);
            }
        }
        // A spectator tells where its camera is: the server streams the world around it.
        const bool paused = now > local_at && now - local_at >= kPausedAfterMs;  // the game may have set it after `now`
        if (!(phase == Phase::Spawned || (spectating && phase != Phase::Over)) || !have_local || paused) continue;
        const bool drives = !spectating && local.vehicle >= 0 && local.seat == 0;
        bool told = false;
        if ((now >= next_sync || (local.vehicle < 0 && other_keys(local, last_sent))) &&
            (busy(local) || !same(local, last_sent) || now >= idle_until)) {
            told = true;
            next_sync = now + (local.vehicle >= 0 ? car_rate : foot_rate);
            idle_until = now + kSyncIdleMs;
            last_sent = local;
            {
                std::lock_guard<std::mutex> lock(mu_);
                tapped_keys_ &= ~local.keys;  // not the ones pressed since we looked
            }
            const BitStream packet = spectating          ? spectator_packet(local)
                                     : local.vehicle < 0 ? foot_packet(local)
                                     : local.seat == 0   ? car_packet(local)
                                                         : passenger_packet(local);
            ++figures.out[packet.data()[0]];
            rak.send(packet, Reliability::UnreliableSequenced, 1);
            if (packet.data()[0] == id::kPlayerSync) aim_told_at = now;
            // Right after the driver's own packet with its number: the server believes no other.
            if (drives && local.car.trailer && local.trailer.vehicle == local.car.trailer) {
                ++figures.out[id::kTrailerSync];
                rak.send(trailer_packet(local.trailer), Reliability::UnreliableSequenced, 1);
            }
        }
        if (!spectating) {
            for (const BitStream& b : empties) {
                ++figures.out[id::kUnoccupiedSync];
                rak.send(b, Reliability::UnreliableSequenced, 1);
            }
        }
        const uint64_t wait = aim_wait(local, spectating, server);
        if (!local.has_aim || (drives && wait == 0 ? !told : now - aim_looked_at <= wait)) continue;
        aim_looked_at = now;
        BitStream aim = aim_packet(local.aim);
        if (now - aim_told_at <= kAimAgainMs && same_bytes(aim, last_aim)) continue;
        aim_told_at = now;
        ++figures.out[id::kAimSync];
        rak.send(aim, Reliability::UnreliableSequenced, 1);
        last_aim = std::move(aim);
    }
    rak.disconnect();
}

}  // namespace sampde::net
