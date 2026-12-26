#include "net/messages.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "net/strcomp.h"

namespace sampde::net::msg {
namespace {

bool read(BitStream& in, Vec& v) { return in.read_float(v.x) && in.read_float(v.y) && in.read_float(v.z); }

std::string format(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
}

template <typename T>
bool parse(BitStream& in, T& message, std::string& out) {
    if (message.read(in)) return true;
    out = format("rpc %u does not parse (%zu bits)", T::kId, in.bits());
    return false;
}

}  // namespace

bool PlayerColour::read(BitStream& in) { return in.read_u16(player) && in.read_u32(colour); }

bool PlayerName::read(BitStream& in) {
    return in.read_u16(player) && in.read_str8(name) && name.size() <= 24 && in.read_u8(success);
}

bool ShowNameTag::read(BitStream& in) { return in.read_u16(player) && in.read_u8(show); }

bool ChatBubble::read(BitStream& in) {
    return in.read_u16(player) && in.read_u32(colour) && in.read_float(distance) && in.read_u32(time_ms) &&
           in.read_str8(text);
}

bool LabelShow::read(BitStream& in) {
    return in.read_u16(id) && in.read_u32(colour) && msg::read(in, pos) && in.read_float(distance) &&
           in.read_u8(test_los) && in.read_u16(player) && in.read_u16(vehicle) && read_compressed_string(in, text);
}

bool LabelHide::read(BitStream& in) { return in.read_u16(id); }

bool TextDrawShow::read(BitStream& in) {
    uint8_t flags = 0;
    uint16_t c1 = 0, c2 = 0;
    const bool ok = in.read_u16(id) && in.read_u8(flags) && in.read_float(letter_w) && in.read_float(letter_h) &&
                    in.read_u32(letter_colour) && in.read_float(size_x) && in.read_float(size_y) &&
                    in.read_u32(box_colour) && in.read_u8(shadow) && in.read_u8(outline) && in.read_u32(back_colour) &&
                    in.read_u8(font) && in.read_u8(selectable) && in.read_float(x) && in.read_float(y) &&
                    in.read_u16(model) && msg::read(in, rotation) && in.read_float(zoom) && in.read_u16(c1) &&
                    in.read_u16(c2) && in.read_str16(text);
    box = (flags & 1) != 0;
    align = (flags & 0x2) ? 1 : (flags & 0x8) ? 2 : (flags & 0x4) ? 3 : 1;
    proportional = (flags & 0x10) != 0;
    colour1 = static_cast<int16_t>(c1);
    colour2 = static_cast<int16_t>(c2);
    return ok;
}

bool TextDrawHide::read(BitStream& in) { return in.read_u16(id); }

bool TextDrawText::read(BitStream& in) { return in.read_u16(id) && in.read_str16(text); }

bool VehicleAdd::read(BitStream& in) {
    return in.read_u16(id) && in.read_u32(model) && msg::read(in, pos) && in.read_float(angle) && in.read_u8(colour1) &&
           in.read_u8(colour2) && in.read_float(health) && in.read_u8(interior) && in.read_u32(doors) &&
           in.read_u32(panels) && in.read_u8(lights) && in.read_u8(tyres) && in.read_u8(siren) &&
           in.read_bytes(mods, sizeof(mods)) && in.read_u8(paintjob) && in.read_u32(body_colour1) &&
           in.read_u32(body_colour2);
}

bool VehicleRemove::read(BitStream& in) { return in.read_u16(id); }

bool PutInVehicle::read(BitStream& in) { return in.read_u16(vehicle) && in.read_u8(seat); }

bool PlayerEntersVehicle::read(BitStream& in) {
    return in.read_u16(player) && in.read_u16(vehicle) && in.read_u8(passenger);
}

bool PlayerLeavesVehicle::read(BitStream& in) { return in.read_u16(player) && in.read_u16(vehicle); }

bool VehiclePos::read(BitStream& in) { return in.read_u16(id) && msg::read(in, pos); }

bool VehicleAngle::read(BitStream& in) { return in.read_u16(id) && in.read_float(angle); }

bool VehicleHealth::read(BitStream& in) { return in.read_u16(id) && in.read_float(health); }

bool VehicleParams::read(BitStream& in) {
    return in.read_u16(id) && in.read_u8(engine) && in.read_u8(lights) && in.read_u8(alarm) && in.read_u8(doors) &&
           in.read_u8(bonnet) && in.read_u8(boot) && in.read_u8(objective) && in.read_u8(siren) &&
           in.read_bytes(door, sizeof(door)) && in.read_bytes(window, sizeof(window));
}

bool VehicleForPlayer::read(BitStream& in) { return in.read_u16(id) && in.read_u8(objective) && in.read_u8(locked); }

bool VehicleInterior::read(BitStream& in) { return in.read_u16(id) && in.read_u8(interior); }

bool VehicleDamage::read(BitStream& in) {
    return in.read_u16(id) && in.read_u32(panels) && in.read_u32(doors) && in.read_u8(lights) && in.read_u8(tyres);
}

bool VehicleSpeed::read(BitStream& in) { return in.read_u8(turn) && msg::read(in, speed); }

bool VehicleTuning::read(BitStream& in) {
    return in.read_u16(player) && in.read_u32(event) && in.read_u32(vehicle) && in.read_u32(arg1) && in.read_u32(arg2);
}

bool VehicleComponentGone::read(BitStream& in) { return in.read_u16(id) && in.read_u16(component); }

bool VehiclePlate::read(BitStream& in) { return in.read_u16(id) && in.read_str8(text); }

bool VehicleCollisions::read(BitStream& in) { return in.read_bit(off); }

namespace {
// A text of 32 bytes, filled up with zeros.
bool read_fixed(BitStream& in, std::string& text) {
    char raw[32];
    if (!in.read_bytes(raw, sizeof(raw))) return false;
    text.assign(raw, strnlen(raw, sizeof(raw)));
    return true;
}
}  // namespace

bool MenuCreate::read(BitStream& in) {
    uint32_t two = 0, on = 0;
    if (!(in.read_u8(id) && in.read_u32(two) && read_fixed(in, title) && in.read_float(x) && in.read_float(y) &&
          in.read_float(width[0])))
        return false;
    columns = two ? 2 : 1;
    if (two && !in.read_float(width[1])) return false;
    if (!in.read_u32(on)) return false;
    enabled = on != 0;
    for (bool& row : row_enabled) {
        if (!in.read_u32(on)) return false;
        row = on != 0;
    }
    for (int c = 0; c < columns; ++c) {
        uint8_t count = 0;
        if (!read_fixed(in, header[c]) || !in.read_u8(count) || count > kRows) return false;
        rows[c].resize(count);
        for (std::string& row : rows[c])
            if (!read_fixed(in, row)) return false;
    }
    return true;
}

bool AudioStream::read(BitStream& in) {
    return in.read_str8(url) && msg::read(in, pos) && in.read_float(distance) && in.read_u8(around);
}

bool MenuShow::read(BitStream& in) { return in.read_u8(id); }

bool MenuHide::read(BitStream& in) { return in.read_u8(id); }

bool CameraOnObject::read(BitStream& in) { return in.read_u16(object); }

bool ObjectNoCamera::read(BitStream& in) { return in.read_u16(object); }

bool CameraTargeting::read(BitStream& in) { return in.read_bit(on); }

bool TrailerAttach::read(BitStream& in) { return in.read_u16(trailer) && in.read_u16(vehicle); }

bool TrailerDetach::read(BitStream& in) { return in.read_u16(vehicle); }

bool ObjectCreate::read(BitStream& in) {
    uint32_t m = 0;
    if (!(in.read_u16(id) && in.read_u32(m) && msg::read(in, pos) && msg::read(in, rot) && in.read_float(distance) &&
          in.read_u8(no_camera_collision) && in.read_u16(vehicle) && in.read_u16(object)))
        return false;
    model = static_cast<int32_t>(m);
    if ((vehicle != kNobody || object != kNobody) &&
        !(msg::read(in, offset) && msg::read(in, offset_rot) && in.read_u8(sync_rotation)))
        return false;
    if (!in.read_u8(materials)) return false;
    for (uint8_t i = 0; i < materials; ++i) {
        ObjectMaterial material;
        if (!material.read(in)) return false;
        material_list.push_back(std::move(material));
    }
    return true;
}

bool ObjectMaterial::read(BitStream& in) {
    if (!(in.read_u8(type) && in.read_u8(index))) return false;
    if (type == 1) return in.read_u16(model) && in.read_str8(txd) && in.read_str8(texture) && in.read_u32(colour);
    if (type == 2)
        return in.read_u8(size) && in.read_str8(font) && in.read_u8(font_size) && in.read_u8(bold) &&
               in.read_u32(font_colour) && in.read_u32(back_colour) && in.read_u8(align) &&
               read_compressed_string(in, text, 2048);
    return false;
}

bool ObjectMaterialSet::read(BitStream& in) { return in.read_u16(object) && material.read(in); }

bool ObjectDestroy::read(BitStream& in) { return in.read_u16(id); }

bool ObjectPos::read(BitStream& in) { return in.read_u16(id) && msg::read(in, pos); }

bool ObjectRot::read(BitStream& in) { return in.read_u16(id) && msg::read(in, rot); }

bool ObjectMove::read(BitStream& in) {
    return in.read_u16(id) && msg::read(in, from) && msg::read(in, to) && in.read_float(speed) && msg::read(in, rot);
}

bool ObjectStop::read(BitStream& in) { return in.read_u16(id); }

bool PickupCreate::read(BitStream& in) {
    return in.read_u32(id) && in.read_u32(model) && in.read_u32(type) && msg::read(in, pos);
}

bool PickupDestroy::read(BitStream& in) { return in.read_u32(id); }

bool MapIconSet::read(BitStream& in) {
    return in.read_u8(id) && msg::read(in, pos) && in.read_u8(type) && in.read_u32(colour) && in.read_u8(style);
}

bool MapIconRemove::read(BitStream& in) { return in.read_u8(id); }

bool CheckpointSet::read(BitStream& in) { return msg::read(in, pos) && in.read_float(size); }

bool ActorShow::read(BitStream& in) {
    return in.read_u16(id) && in.read_u32(skin) && msg::read(in, pos) && in.read_float(angle) &&
           in.read_float(health) && in.read_u8(invulnerable);
}

bool ActorHide::read(BitStream& in) { return in.read_u16(id); }

bool ActorAnimation::read(BitStream& in) {
    return in.read_u16(id) && in.read_str8(file) && in.read_str8(name) && in.read_float(delta) && in.read_bit(loop) &&
           in.read_bit(lock_x) && in.read_bit(lock_y) && in.read_bit(freeze) && in.read_u32(time);
}

bool ActorStop::read(BitStream& in) { return in.read_u16(id); }

bool ActorAngle::read(BitStream& in) { return in.read_u16(id) && in.read_float(angle); }

bool ActorPos::read(BitStream& in) { return in.read_u16(id) && msg::read(in, pos); }

bool ActorHealth::read(BitStream& in) { return in.read_u16(id) && in.read_float(health); }

bool ArmedWeapon::read(BitStream& in) { return in.read_u32(weapon); }

bool Ammo::read(BitStream& in) { return in.read_u8(weapon) && in.read_u16(ammo); }

bool SpecialAction::read(BitStream& in) { return in.read_u8(action); }

bool PlayerSpeed::read(BitStream& in) { return msg::read(in, speed); }

bool DrunkLevel::read(BitStream& in) {
    uint32_t v = 0;
    const bool ok = in.read_u32(v);
    level = static_cast<int32_t>(v);
    return ok;
}

bool WantedLevel::read(BitStream& in) { return in.read_u8(level); }

bool PosFindZ::read(BitStream& in) { return msg::read(in, pos); }

bool FightingStyle::read(BitStream& in) { return in.read_u16(player) && in.read_u8(style); }

bool SkillLevel::read(BitStream& in) { return in.read_u16(player) && in.read_u32(skill) && in.read_u16(level); }

bool PlayerTeam::read(BitStream& in) { return in.read_u16(player) && in.read_u8(team); }

bool WorldBounds::read(BitStream& in) {
    return in.read_float(max_x) && in.read_float(min_x) && in.read_float(max_y) && in.read_float(min_y);
}

bool WorldTime::read(BitStream& in) { return in.read_u8(hour); }

bool Clock::read(BitStream& in) { return in.read_u8(show); }

bool Gravity::read(BitStream& in) { return in.read_float(gravity); }

bool VirtualWorld::read(BitStream& in) {
    uint32_t v = 0;
    const bool ok = in.read_u32(v);
    world = static_cast<int32_t>(v);
    return ok;
}

bool Widescreen::read(BitStream& in) { return in.read_u8(on); }

bool PlaySound::read(BitStream& in) { return in.read_u32(sound) && msg::read(in, pos); }

bool Explosion::read(BitStream& in) { return msg::read(in, pos) && in.read_u32(type) && in.read_float(radius); }

bool PlayerDeath::read(BitStream& in) { return in.read_u16(player); }

bool DeathMessage::read(BitStream& in) { return in.read_u16(killer) && in.read_u16(player) && in.read_u8(reason); }

bool InterpolateCamera::read(BitStream& in) {
    return in.read_bit(position) && msg::read(in, from) && msg::read(in, to) && in.read_u32(time) && in.read_u8(cut);
}

bool Spectating::read(BitStream& in) { return in.read_u32(on); }

bool SpectatePlayer::read(BitStream& in) { return in.read_u16(player) && in.read_u8(mode); }

bool SpectateVehicle::read(BitStream& in) { return in.read_u16(vehicle) && in.read_u8(mode); }

bool RemoveBuilding::read(BitStream& in) { return in.read_u32(model) && msg::read(in, pos) && in.read_float(radius); }

bool RaceCheckpointSet::read(BitStream& in) {
    return in.read_u8(type) && msg::read(in, pos) && msg::read(in, next) && in.read_float(size);
}

bool GangZoneShow::read(BitStream& in) {
    return in.read_u16(id) && in.read_float(min_x) && in.read_float(min_y) && in.read_float(max_x) &&
           in.read_float(max_y) && in.read_u32(colour);
}

bool GangZoneHide::read(BitStream& in) { return in.read_u16(id); }

bool GangZoneFlash::read(BitStream& in) { return in.read_u16(id) && in.read_u32(colour); }

bool GangZoneStop::read(BitStream& in) { return in.read_u16(id); }

bool AttachObjectToPlayer::read(BitStream& in) {
    return in.read_u16(object) && in.read_u16(player) && msg::read(in, offset) && msg::read(in, rot);
}

bool AttachedObject::read(BitStream& in) {
    if (!(in.read_u16(player) && in.read_u32(index) && in.read_bit(create))) return false;
    if (!create) return true;
    return in.read_u32(model) && in.read_u32(bone) && msg::read(in, offset) && msg::read(in, rot) &&
           msg::read(in, scale) && in.read_u32(colour1) && in.read_u32(colour2);
}

bool TextDrawSelect::read(BitStream& in) { return in.read_bit(on) && in.read_u32(hover_colour); }

bool EditWorn::read(BitStream& in) {
    uint32_t v = 0;
    if (!in.read_u32(v)) return false;
    slot = static_cast<int32_t>(v);
    return true;
}

bool EditObject::read(BitStream& in) { return in.read_bit(player_object) && in.read_u16(object); }

bool Scores::read(BitStream& in) {
    rows.clear();
    while (in.unread_bits() >= 80) {
        Row r;
        uint32_t score = 0;
        if (!(in.read_u16(r.player) && in.read_u32(score) && in.read_u32(r.ping))) return false;
        r.score = static_cast<int32_t>(score);
        rows.push_back(r);
    }
    return true;
}

namespace {
std::string describe(const ObjectMaterial& m) {
    if (m.type == 1)
        return format("material %u: model %u %s:%s colour %08X", m.index, m.model, m.txd.c_str(), m.texture.c_str(),
                      m.colour);
    return format("material %u: text size %u font '%s' %u%s colour %08X back %08X align %u, %zu letters", m.index,
                  m.size, m.font.c_str(), m.font_size, m.bold ? " bold" : "", m.font_colour, m.back_colour, m.align,
                  m.text.size());
}
}  // namespace

bool is_world_rpc(uint8_t id) {
    switch (id) {
    case PlayerColour::kId: case PlayerName::kId: case ShowNameTag::kId: case ChatBubble::kId:
    case LabelShow::kId: case LabelHide::kId:
    case TextDrawShow::kId: case TextDrawHide::kId: case TextDrawText::kId:
    case VehicleAdd::kId: case VehicleRemove::kId: case PutInVehicle::kId: case PlayerEntersVehicle::kId:
    case PlayerLeavesVehicle::kId: case VehiclePos::kId: case VehicleAngle::kId: case VehicleHealth::kId:
    case VehicleParams::kId: case VehicleInterior::kId: case VehicleDamage::kId: case VehicleSpeed::kId:
    case VehicleForPlayer::kId:
    case VehicleTuning::kId: case VehicleComponentGone::kId: case TrailerAttach::kId: case TrailerDetach::kId:
    case VehicleCollisions::kId: case VehiclePlate::kId:
    case kLeaveVehicle:
    case ObjectCreate::kId: case ObjectDestroy::kId: case ObjectPos::kId: case ObjectRot::kId: case ObjectMove::kId:
    case ObjectStop::kId: case ObjectMaterialSet::kId:
    case PickupCreate::kId: case PickupDestroy::kId: case MapIconSet::kId: case MapIconRemove::kId:
    case CheckpointSet::kId: case 37:
    case ActorShow::kId: case ActorHide::kId: case ActorAnimation::kId: case ActorAnimation::kPlayerId:
    case ActorStop::kId: case ActorStop::kPlayerId: case ActorAngle::kId: case ActorPos::kId: case ActorHealth::kId:
    case ArmedWeapon::kId: case Ammo::kId: case SpecialAction::kId: case PlayerSpeed::kId: case DrunkLevel::kId:
    case WantedLevel::kId: case PosFindZ::kId: case FightingStyle::kId: case SkillLevel::kId: case PlayerTeam::kId:
    case WorldBounds::kId: case WorldTime::kId: case Clock::kId: case Gravity::kId: case VirtualWorld::kId:
    case Widescreen::kId: case PlaySound::kId: case Explosion::kId: case PlayerDeath::kId: case DeathMessage::kId:
    case InterpolateCamera::kId: case Spectating::kId: case SpectatePlayer::kId: case SpectateVehicle::kId:
    case RemoveBuilding::kId: case RaceCheckpointSet::kId: case kRaceCheckpointHide: case GangZoneShow::kId:
    case GangZoneHide::kId: case GangZoneFlash::kId: case GangZoneStop::kId: case AttachObjectToPlayer::kId:
    case AttachedObject::kId: case TextDrawSelect::kId: case Scores::kId:
    case MenuCreate::kId: case MenuShow::kId: case MenuHide::kId:
    case CameraOnObject::kId: case ObjectNoCamera::kId: case CameraTargeting::kId:
    case AudioStream::kId: case kAudioStreamStop:
    case kObjectSelect: case kEditCancel: case EditWorn::kId: case EditObject::kId:
        return true;
    default:
        return false;
    }
}

std::string describe(uint8_t id, BitStream& in) {
    std::string out;
    switch (id) {
    case PlayerColour::kId: {
        PlayerColour m;
        if (parse(in, m, out)) out = format("player %u colour %08X", m.player, m.colour);
        break;
    }
    case PlayerName::kId: {
        PlayerName m;
        if (parse(in, m, out)) out = format("player %u name '%s' ok %u", m.player, m.name.c_str(), m.success);
        break;
    }
    case ShowNameTag::kId: {
        ShowNameTag m;
        if (parse(in, m, out)) out = format("player %u name tag %u", m.player, m.show);
        break;
    }
    case ChatBubble::kId: {
        ChatBubble m;
        if (parse(in, m, out))
            out = format("bubble player %u colour %08X distance %.1f time %u text '%s'", m.player, m.colour, m.distance,
                         m.time_ms, m.text.c_str());
        break;
    }
    case LabelShow::kId: {
        LabelShow m;
        if (parse(in, m, out))
            out = format("label %u colour %08X at %.2f %.2f %.2f distance %.1f los %u player %u vehicle %u text '%s'", m.id,
                         m.colour, m.pos.x, m.pos.y, m.pos.z, m.distance, m.test_los, m.player, m.vehicle, m.text.c_str());
        break;
    }
    case LabelHide::kId: {
        LabelHide m;
        if (parse(in, m, out)) out = format("label %u gone", m.id);
        break;
    }
    case TextDrawShow::kId: {
        TextDrawShow m;
        if (parse(in, m, out))
            out = format("textdraw %u at %.1f %.1f letter %.2f %.2f size %.1f %.1f font %u align %u box %d prop %d shadow %u "
                         "outline %u colours %08X %08X %08X selectable %u model %u rot %.1f %.1f %.1f zoom %.2f vehicle %d %d "
                         "text '%s'",
                         m.id, m.x, m.y, m.letter_w, m.letter_h, m.size_x, m.size_y, m.font, m.align, m.box, m.proportional,
                         m.shadow, m.outline, m.letter_colour, m.box_colour, m.back_colour, m.selectable, m.model,
                         m.rotation.x, m.rotation.y, m.rotation.z, m.zoom, m.colour1, m.colour2, m.text.c_str());
        break;
    }
    case TextDrawHide::kId: {
        TextDrawHide m;
        if (parse(in, m, out)) out = format("textdraw %u hidden", m.id);
        break;
    }
    case TextDrawText::kId: {
        TextDrawText m;
        if (parse(in, m, out)) out = format("textdraw %u text '%s'", m.id, m.text.c_str());
        break;
    }
    case VehicleAdd::kId: {
        VehicleAdd m;
        if (parse(in, m, out))
            out = format("vehicle %u model %u at %.2f %.2f %.2f angle %.1f colours %u %u health %.0f interior %u siren %u "
                         "paintjob %u mod0 %u damage panels %08X doors %08X lights %02X tyres %02X",
                         m.id, m.model, m.pos.x, m.pos.y, m.pos.z, m.angle, m.colour1, m.colour2, m.health, m.interior,
                         m.siren, m.paintjob, m.mods[0], m.panels, m.doors, m.lights, m.tyres);
        break;
    }
    case VehicleRemove::kId: {
        VehicleRemove m;
        if (parse(in, m, out)) out = format("vehicle %u gone", m.id);
        break;
    }
    case PutInVehicle::kId: {
        PutInVehicle m;
        if (parse(in, m, out)) out = format("put in vehicle %u seat %u", m.vehicle, m.seat);
        break;
    }
    case PlayerEntersVehicle::kId: {
        PlayerEntersVehicle m;
        if (parse(in, m, out)) out = format("player %u enters vehicle %u passenger %u", m.player, m.vehicle, m.passenger);
        break;
    }
    case PlayerLeavesVehicle::kId: {
        PlayerLeavesVehicle m;
        if (parse(in, m, out)) out = format("player %u leaves vehicle %u", m.player, m.vehicle);
        break;
    }
    case VehiclePos::kId: {
        VehiclePos m;
        if (parse(in, m, out)) out = format("vehicle %u moved to %.2f %.2f %.2f", m.id, m.pos.x, m.pos.y, m.pos.z);
        break;
    }
    case VehicleAngle::kId: {
        VehicleAngle m;
        if (parse(in, m, out)) out = format("vehicle %u angle %.1f", m.id, m.angle);
        break;
    }
    case VehicleHealth::kId: {
        VehicleHealth m;
        if (parse(in, m, out)) out = format("vehicle %u health %.0f", m.id, m.health);
        break;
    }
    case VehicleParams::kId: {
        VehicleParams m;
        if (parse(in, m, out))
            out = format("vehicle %u params engine %u lights %u alarm %u locked %u bonnet %u boot %u objective %u siren %u "
                         "doors %u %u %u %u windows %u %u %u %u",
                         m.id, m.engine, m.lights, m.alarm, m.doors, m.bonnet, m.boot, m.objective, m.siren, m.door[0],
                         m.door[1], m.door[2], m.door[3], m.window[0], m.window[1], m.window[2], m.window[3]);
        break;
    }
    case VehicleForPlayer::kId: {
        VehicleForPlayer m;
        if (parse(in, m, out)) out = format("vehicle %u for us: objective %u locked %u", m.id, m.objective, m.locked);
        break;
    }
    case VehicleInterior::kId: {
        VehicleInterior m;
        if (parse(in, m, out)) out = format("vehicle %u interior %u", m.id, m.interior);
        break;
    }
    case VehicleDamage::kId: {
        VehicleDamage m;
        if (parse(in, m, out))
            out = format("vehicle %u damage panels %08X doors %08X lights %02X tyres %02X", m.id, m.panels, m.doors,
                         m.lights, m.tyres);
        break;
    }
    case VehicleSpeed::kId: {
        VehicleSpeed m;
        if (parse(in, m, out))
            out = format("our vehicle gets %s speed %.3f %.3f %.3f", m.turn ? "turn" : "move", m.speed.x, m.speed.y,
                         m.speed.z);
        break;
    }
    case VehicleTuning::kId: {
        VehicleTuning m;
        if (parse(in, m, out))
            out = format("vehicle %u tuning %u: %d %d by player %u", m.vehicle, m.event, static_cast<int>(m.arg1),
                         static_cast<int>(m.arg2), m.player);
        break;
    }
    case VehicleComponentGone::kId: {
        VehicleComponentGone m;
        if (parse(in, m, out)) out = format("vehicle %u loses component %u", m.id, m.component);
        break;
    }
    case VehiclePlate::kId: {
        VehiclePlate m;
        if (parse(in, m, out)) out = format("vehicle %u has the number '%s'", m.id, m.text.c_str());
        break;
    }
    case VehicleCollisions::kId: {
        VehicleCollisions m;
        if (parse(in, m, out)) out = m.off ? "vehicles with drivers do not collide" : "vehicles with drivers collide";
        break;
    }
    case TrailerAttach::kId: {
        TrailerAttach m;
        if (parse(in, m, out)) out = format("trailer %u attached to vehicle %u", m.trailer, m.vehicle);
        break;
    }
    case TrailerDetach::kId: {
        TrailerDetach m;
        if (parse(in, m, out)) out = format("vehicle %u without a trailer", m.vehicle);
        break;
    }
    case kLeaveVehicle:
        out = "get out of the vehicle";
        break;
    case ObjectCreate::kId: {
        ObjectCreate m;
        if (parse(in, m, out))
            out = format("object %u model %d at %.2f %.2f %.2f rot %.1f %.1f %.1f distance %.1f vehicle %u object %u materials %u",
                         m.id, m.model, m.pos.x, m.pos.y, m.pos.z, m.rot.x, m.rot.y, m.rot.z, m.distance, m.vehicle,
                         m.object, m.materials);
        for (const ObjectMaterial& t : m.material_list) out += "; " + describe(t);
        break;
    }
    case ObjectMaterialSet::kId: {
        ObjectMaterialSet m;
        if (parse(in, m, out)) out = format("object %u ", m.object) + describe(m.material);
        break;
    }
    case ObjectDestroy::kId: {
        ObjectDestroy m;
        if (parse(in, m, out)) out = format("object %u gone", m.id);
        break;
    }
    case ObjectPos::kId: {
        ObjectPos m;
        if (parse(in, m, out)) out = format("object %u put at %.2f %.2f %.2f", m.id, m.pos.x, m.pos.y, m.pos.z);
        break;
    }
    case ObjectRot::kId: {
        ObjectRot m;
        if (parse(in, m, out)) out = format("object %u turned to %.1f %.1f %.1f", m.id, m.rot.x, m.rot.y, m.rot.z);
        break;
    }
    case ObjectMove::kId: {
        ObjectMove m;
        if (parse(in, m, out))
            out = format("object %u moves from %.2f %.2f %.2f to %.2f %.2f %.2f speed %.2f rot %.1f %.1f %.1f", m.id, m.from.x,
                         m.from.y, m.from.z, m.to.x, m.to.y, m.to.z, m.speed, m.rot.x, m.rot.y, m.rot.z);
        break;
    }
    case ObjectStop::kId: {
        ObjectStop m;
        if (parse(in, m, out)) out = format("object %u stops", m.id);
        break;
    }
    case PickupCreate::kId: {
        PickupCreate m;
        if (parse(in, m, out))
            out = format("pickup %u model %u type %u at %.2f %.2f %.2f", m.id, m.model, m.type, m.pos.x, m.pos.y, m.pos.z);
        break;
    }
    case PickupDestroy::kId: {
        PickupDestroy m;
        if (parse(in, m, out)) out = format("pickup %u gone", m.id);
        break;
    }
    case MapIconSet::kId: {
        MapIconSet m;
        if (parse(in, m, out))
            out = format("icon %u at %.2f %.2f %.2f type %u colour %08X style %u", m.id, m.pos.x, m.pos.y, m.pos.z, m.type,
                         m.colour, m.style);
        break;
    }
    case MapIconRemove::kId: {
        MapIconRemove m;
        if (parse(in, m, out)) out = format("icon %u gone", m.id);
        break;
    }
    case CheckpointSet::kId: {
        CheckpointSet m;
        if (parse(in, m, out)) out = format("checkpoint at %.2f %.2f %.2f size %.1f", m.pos.x, m.pos.y, m.pos.z, m.size);
        break;
    }
    case 37:
        out = "checkpoint gone";
        break;
    case ActorShow::kId: {
        ActorShow m;
        if (parse(in, m, out))
            out = format("actor %u skin %u at %.2f %.2f %.2f angle %.1f health %.0f invulnerable %u", m.id, m.skin, m.pos.x,
                         m.pos.y, m.pos.z, m.angle, m.health, m.invulnerable);
        break;
    }
    case ActorHide::kId: {
        ActorHide m;
        if (parse(in, m, out)) out = format("actor %u gone", m.id);
        break;
    }
    case ActorAnimation::kId:
    case ActorAnimation::kPlayerId: {
        ActorAnimation m;
        if (m.read(in))
            out = format("%s %u animation %s/%s delta %.1f loop %d lock %d %d freeze %d time %u",
                         id == ActorAnimation::kId ? "actor" : "player", m.id, m.file.c_str(), m.name.c_str(), m.delta,
                         m.loop, m.lock_x, m.lock_y, m.freeze, m.time);
        else
            out = format("rpc %u does not parse", id);
        break;
    }
    case ActorStop::kId:
    case ActorStop::kPlayerId: {
        ActorStop m;
        if (m.read(in)) out = format("%s %u stops its animation", id == ActorStop::kId ? "actor" : "player", m.id);
        else out = format("rpc %u does not parse", id);
        break;
    }
    case ActorAngle::kId: {
        ActorAngle m;
        if (parse(in, m, out)) out = format("actor %u angle %.1f", m.id, m.angle);
        break;
    }
    case ActorPos::kId: {
        ActorPos m;
        if (parse(in, m, out)) out = format("actor %u at %.2f %.2f %.2f", m.id, m.pos.x, m.pos.y, m.pos.z);
        break;
    }
    case ActorHealth::kId: {
        ActorHealth m;
        if (parse(in, m, out)) out = format("actor %u health %.0f", m.id, m.health);
        break;
    }
    case ArmedWeapon::kId: {
        ArmedWeapon m;
        if (parse(in, m, out)) out = format("armed weapon %u", m.weapon);
        break;
    }
    case Ammo::kId: {
        Ammo m;
        if (parse(in, m, out)) out = format("ammo of weapon %u: %u", m.weapon, m.ammo);
        break;
    }
    case SpecialAction::kId: {
        SpecialAction m;
        if (parse(in, m, out)) out = format("special action %u", m.action);
        break;
    }
    case PlayerSpeed::kId: {
        PlayerSpeed m;
        if (parse(in, m, out)) out = format("player speed %.2f %.2f %.2f", m.speed.x, m.speed.y, m.speed.z);
        break;
    }
    case DrunkLevel::kId: {
        DrunkLevel m;
        if (parse(in, m, out)) out = format("drunk level %d", m.level);
        break;
    }
    case WantedLevel::kId: {
        WantedLevel m;
        if (parse(in, m, out)) out = format("wanted level %u", m.level);
        break;
    }
    case PosFindZ::kId: {
        PosFindZ m;
        if (parse(in, m, out)) out = format("put on the ground at %.2f %.2f %.2f", m.pos.x, m.pos.y, m.pos.z);
        break;
    }
    case FightingStyle::kId: {
        FightingStyle m;
        if (parse(in, m, out)) out = format("player %u fighting style %u", m.player, m.style);
        break;
    }
    case SkillLevel::kId: {
        SkillLevel m;
        if (parse(in, m, out)) out = format("player %u skill %u level %u", m.player, m.skill, m.level);
        break;
    }
    case PlayerTeam::kId: {
        PlayerTeam m;
        if (parse(in, m, out)) out = format("player %u team %u", m.player, m.team);
        break;
    }
    case WorldBounds::kId: {
        WorldBounds m;
        if (parse(in, m, out))
            out = format("world bounds x %.1f..%.1f y %.1f..%.1f", m.min_x, m.max_x, m.min_y, m.max_y);
        break;
    }
    case WorldTime::kId: {
        WorldTime m;
        if (parse(in, m, out)) out = format("world time %u", m.hour);
        break;
    }
    case Clock::kId: {
        Clock m;
        if (parse(in, m, out)) out = format("clock %u", m.show);
        break;
    }
    case Gravity::kId: {
        Gravity m;
        if (parse(in, m, out)) out = format("gravity %.4f", m.gravity);
        break;
    }
    case VirtualWorld::kId: {
        VirtualWorld m;
        if (parse(in, m, out)) out = format("virtual world %d", m.world);
        break;
    }
    case Widescreen::kId: {
        Widescreen m;
        if (parse(in, m, out)) out = format("widescreen %u", m.on);
        break;
    }
    case PlaySound::kId: {
        PlaySound m;
        if (parse(in, m, out)) out = format("sound %u at %.2f %.2f %.2f", m.sound, m.pos.x, m.pos.y, m.pos.z);
        break;
    }
    case Explosion::kId: {
        Explosion m;
        if (parse(in, m, out))
            out = format("explosion type %u at %.2f %.2f %.2f radius %.1f", m.type, m.pos.x, m.pos.y, m.pos.z, m.radius);
        break;
    }
    case PlayerDeath::kId: {
        PlayerDeath m;
        if (parse(in, m, out)) out = format("player %u died", m.player);
        break;
    }
    case DeathMessage::kId: {
        DeathMessage m;
        if (parse(in, m, out)) out = format("kill list: %u killed %u, reason %u", m.killer, m.player, m.reason);
        break;
    }
    case InterpolateCamera::kId: {
        InterpolateCamera m;
        if (parse(in, m, out))
            out = format("camera %s from %.2f %.2f %.2f to %.2f %.2f %.2f in %u ms cut %u",
                         m.position ? "moves" : "turns", m.from.x, m.from.y, m.from.z, m.to.x, m.to.y, m.to.z, m.time, m.cut);
        break;
    }
    case MenuCreate::kId: {
        MenuCreate m;
        if (parse(in, m, out))
            out = format("menu %u '%s' at %.1f %.1f, %d columns of %.0f and %.0f, headed '%s' '%s', %zu and %zu rows, the first "
                         "'%s' '%s'%s%s", m.id, m.title.c_str(), m.x, m.y, m.columns, m.width[0], m.width[1],
                         m.header[0].c_str(), m.header[1].c_str(), m.rows[0].size(), m.rows[1].size(),
                         m.rows[0].empty() ? "" : m.rows[0][0].c_str(), m.rows[1].empty() ? "" : m.rows[1][0].c_str(),
                         m.row_enabled[0] ? "" : " closed", m.enabled ? "" : ", off");
        break;
    }
    case AudioStream::kId: {
        AudioStream m;
        if (parse(in, m, out))
            out = format("music '%s'%s", m.url.c_str(),
                         m.around ? format(" around %.2f %.2f %.2f as far as %.1f", m.pos.x, m.pos.y, m.pos.z, m.distance).c_str() : "");
        break;
    }
    case kAudioStreamStop: out = "the music stops"; break;
    case MenuShow::kId: {
        MenuShow m;
        if (parse(in, m, out)) out = format("menu %u is shown", m.id);
        break;
    }
    case MenuHide::kId: {
        MenuHide m;
        if (parse(in, m, out)) out = format("menu %u is hidden", m.id);
        break;
    }
    case CameraOnObject::kId: {
        CameraOnObject m;
        if (parse(in, m, out)) out = format("camera on object %u", m.object);
        break;
    }
    case ObjectNoCamera::kId: {
        ObjectNoCamera m;
        if (parse(in, m, out)) out = format("object %u lets the camera through", m.object);
        break;
    }
    case CameraTargeting::kId: {
        CameraTargeting m;
        if (parse(in, m, out)) out = m.on ? "the server wants the camera's target" : "the camera's target is not wanted";
        break;
    }
    case Spectating::kId: {
        Spectating m;
        if (parse(in, m, out)) out = format("spectating %u", m.on);
        break;
    }
    case SpectatePlayer::kId: {
        SpectatePlayer m;
        if (parse(in, m, out)) out = format("spectate player %u mode %u", m.player, m.mode);
        break;
    }
    case SpectateVehicle::kId: {
        SpectateVehicle m;
        if (parse(in, m, out)) out = format("spectate vehicle %u mode %u", m.vehicle, m.mode);
        break;
    }
    case RemoveBuilding::kId: {
        RemoveBuilding m;
        if (parse(in, m, out))
            out = format("remove building %d at %.2f %.2f %.2f radius %.1f", static_cast<int32_t>(m.model), m.pos.x,
                         m.pos.y, m.pos.z, m.radius);
        break;
    }
    case RaceCheckpointSet::kId: {
        RaceCheckpointSet m;
        if (parse(in, m, out))
            out = format("race checkpoint type %u at %.2f %.2f %.2f next %.2f %.2f %.2f size %.1f", m.type, m.pos.x,
                         m.pos.y, m.pos.z, m.next.x, m.next.y, m.next.z, m.size);
        break;
    }
    case kRaceCheckpointHide:
        out = "race checkpoint gone";
        break;
    case GangZoneShow::kId: {
        GangZoneShow m;
        if (parse(in, m, out))
            out = format("gang zone %u from %.1f %.1f to %.1f %.1f colour %08X", m.id, m.min_x, m.min_y, m.max_x, m.max_y,
                         m.colour);
        break;
    }
    case GangZoneHide::kId: {
        GangZoneHide m;
        if (parse(in, m, out)) out = format("gang zone %u gone", m.id);
        break;
    }
    case GangZoneFlash::kId: {
        GangZoneFlash m;
        if (parse(in, m, out)) out = format("gang zone %u flashes %08X", m.id, m.colour);
        break;
    }
    case GangZoneStop::kId: {
        GangZoneStop m;
        if (parse(in, m, out)) out = format("gang zone %u stops flashing", m.id);
        break;
    }
    case AttachObjectToPlayer::kId: {
        AttachObjectToPlayer m;
        if (parse(in, m, out))
            out = format("object %u attached to player %u at %.2f %.2f %.2f", m.object, m.player, m.offset.x, m.offset.y,
                         m.offset.z);
        break;
    }
    case AttachedObject::kId: {
        AttachedObject m;
        if (parse(in, m, out)) {
            out = m.create ? format("player %u attached object %u: model %u bone %u at %.2f %.2f %.2f", m.player, m.index,
                                    m.model, m.bone, m.offset.x, m.offset.y, m.offset.z)
                           : format("player %u attached object %u gone", m.player, m.index);
        }
        break;
    }
    case TextDrawSelect::kId: {
        TextDrawSelect m;
        if (parse(in, m, out)) out = format("text draw selection %d colour %08X", m.on, m.hover_colour);
        break;
    }
    case Scores::kId: {
        Scores m;
        if (parse(in, m, out)) out = format("scores of %zu players", m.rows.size());
        break;
    }
    case 12:     // SetPlayerPos
    case 157:    // SetPlayerCameraPos
    case 158: {  // SetPlayerCameraLookAt
        float x = 0, y = 0, z = 0;
        uint8_t cut = 0;
        if (in.read_float(x) && in.read_float(y) && in.read_float(z)) {
            out = format("%s %.2f %.2f %.2f", id == 12 ? "player to" : id == 157 ? "camera to" : "camera looks at", x, y, z);
            if (id == 158 && in.read_u8(cut)) out += format(" cut %u", cut);
        }
        break;
    }
    case 14:    // SetPlayerHealth
    case 66: {  // SetPlayerArmour
        float value = 0;
        if (in.read_float(value)) out = format("%s %g", id == 14 ? "health" : "armour", value);
        break;
    }
    case 15:     // TogglePlayerControllable
    case 156: {  // SetPlayerInterior
        uint8_t value = 0;
        if (in.read_u8(value)) out = format("%s %u", id == 15 ? "player may move:" : "interior", value);
        break;
    }
    default:
        break;
    }
    return out;
}

}  // namespace sampde::net::msg
