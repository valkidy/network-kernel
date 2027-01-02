#include "protocol/public/network_packets.h"

#include <algorithm>
#include <cstddef>
#include <cmath>
#include <utility>

#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>

#include "protocol/src/packet_codec.h"

namespace network_example {
namespace {

constexpr std::size_t kInputPayloadSize = 57;
constexpr std::size_t kSnapshotHeaderPayloadSize = 16;
constexpr std::size_t kSnapshotSectionHeaderPayloadSize = 4;
// Sections present in every snapshot; the beam section is optional on top.
constexpr std::uint16_t kSnapshotSectionCount = 5;
constexpr std::size_t kActorSnapshotBasePayloadSize = 52;
// record flags 1 + position 6 + velocity 6 + facing 2 + aim 3 +
// animation state 2 + visual flags 2, after a varint net_id of 1-5 bytes.
//
// An agent is an actor that is never the receiving session's own player, which
// removes most of what the shared actor record spends its bytes on. Its type
// and actor type are implied by the section. Its facing is a quaternion holding
// one live axis -- it stands on the ground -- so a turn in a u16 says the same
// thing in an eighth of the space, and the aim vector goes the same way.
//
// Agents are what a crowded snapshot runs out of room for, so every byte here
// is a share of an agent more per packet (remote_actor_error_bench, plan doc
// section 10.4). The net_id is a varint: ids are handed out from 1 upwards, so
// they take two or three bytes rather than four, and the size still follows
// from the id alone, which the send budget needs. The position is three i16
// against an anchor the section carries once (see AgentPositionFrame).
constexpr std::size_t kAgentSnapshotBasePayloadSize = 22;
// The agent section's preamble, once per snapshot whether or not it holds an
// agent, so the base size stays one number: position anchor 12 + mode 1.
constexpr std::size_t kAgentSectionPreamblePayloadSize = 13;
// 1/256 m a step: at most 2 mm of rounding on each axis (3.4 mm in all), and
// +-128 m around the anchor, which covers the 80 m a relevance sphere spans
// several times over.
constexpr float kAgentPositionWireScale = 256.0f;
constexpr std::size_t kActorActionTimelinePayloadSize = 20;
// An agent's action timeline, narrowed: template u16 2 + instance u32 4 +
// start tick's low 16 bits 2 + commit count u16 2 + phase u8 1. The start tick
// is recovered against the snapshot's own tick, which it never runs ahead of --
// an action starts on the tick it is begun -- so the low bits name it for 65536
// ticks, half an hour at 30 Hz. Anything that does not fit is sent in the full
// 20 B form under kAgentSnapshotHasWideActionTimeline instead.
constexpr std::size_t kAgentActionTimelinePayloadSize = 11;
constexpr std::size_t kActorOwnerPeerPayloadSize = 4;
constexpr std::size_t kActorRotationPayloadSize = 16;
constexpr std::size_t kActorHealthPayloadSize = 4;
constexpr std::size_t kActorMovementPayloadSize = 22;
// active slot 1 + state flags 1 + ammo 2.
constexpr std::size_t kActorWeaponStatePayloadSize = 4;
constexpr std::size_t kActorImpulseLockoutPayloadSize = 8;
constexpr std::size_t kActorSuspensionPayloadSize = 16;
// Schema 32: clearance and vertical speed (two f32) and end tick (u32).
constexpr std::size_t kActorHoverPayloadSize = 12u;
// Schema 34: stamina (u16) and exhausted (u8).
constexpr std::size_t kActorStaminaPayloadSize = 3u;
// Schema 35: meter f32 + locked u8 + velocity x, z (two f32) + remaining f32 +
// until tick u32 + recover-until tick u32 + recover ticks u16.
// Schema 37 appends the slide's start tick and length, the immunity and the
// phase: 13 bytes.
constexpr std::size_t kActorSlipPayloadSize = 40u;
// Schema 38: bits u8 + flight weapon u8 + carried weapon u8 + ammo u16 +
// reserve u16 + refill tick u32 + next tick u32.
constexpr std::size_t kActorJumpPayloadSize = 15u;
constexpr std::uint8_t kActorJumpBitInFlight = 1u << 0;
constexpr std::uint8_t kActorJumpBitCarried = 1u << 1;
// Schema 35: visual flags 16-31 (u16), only while one of them is set.
constexpr std::size_t kAgentHighFlagsPayloadSize = 2u;
constexpr std::size_t kActorShelterPayloadSize = 5;
constexpr std::size_t kActorHeldWeaponPayloadSize = 1;
constexpr std::size_t kActorPlayerNumberPayloadSize = 1;
constexpr std::size_t kProjectileCompactSnapshotPayloadSize = 34;
// net_id 4 + effective_length 2. No position, rotation or velocity: a beam does
// not move, and its origin and aim are the shooter's, which every snapshot
// already carries in the actor section. No state or flags either -- beam
// templates author speed 0 and carry neither ReplicationState nor HomingState,
// so both were always zero on the wire. Only the reach is genuinely the beam's
// own, and only because the server is what decides where it stops.
constexpr std::size_t kProjectileBeamSnapshotPayloadSize = 6;
// Beam reach on the wire: centimetres in a u16. Templates author 8 m and 14 m
// beams today and the u16 still covers 655.35 m, while 1 cm is far below what
// the presentation can resolve at any of those ranges.
constexpr float kBeamLengthWireScale = 100.0f;
constexpr float kBeamLengthWireMax = 65535.0f / kBeamLengthWireScale;
constexpr std::size_t kProjectileHybridCorrectionSnapshotPayloadSize = 46;
constexpr std::size_t kGenericSnapshotPayloadSize = 44;
constexpr std::size_t kGenericHealthPayloadSize = 4;
// server_tick 4 + record count 2.
constexpr std::size_t kLocomotionStepBatchHeaderPayloadSize = 6;
// net_id 4 + leg_index 1 + start_tick_delta 1 + landing target 12.
constexpr std::size_t kLocomotionStepRecordPayloadSize = 18;
constexpr std::size_t kReliableEventPayloadSize = 34;
constexpr std::size_t kEntitySpawnPayloadSize = 77;
constexpr std::size_t kEntityDespawnPayloadSize = 16;
constexpr std::size_t kEntityTemplateUpdatePayloadSize = 12;
constexpr std::size_t kProjectileSpawnBatchHeaderPayloadSize = 24;
constexpr std::size_t kProjectileSpawnGroupHeaderPayloadSize = 8;
// Four ids 16 + commit_index 2 + burst_index 1 + reserved 1 + two vec3 24.
constexpr std::size_t kProjectileSpawnRecordPayloadSize = 44;
constexpr std::size_t kActionBatchHeaderPayloadSize = 8;
constexpr std::size_t kLocalActionResultPayloadSize = 12;
constexpr std::size_t kRemoteActionPresentationPayloadSize = 32;
constexpr std::size_t kStatusEffectStateHeaderPayloadSize = 16;
constexpr std::size_t kStatusEffectStateRecordPayloadSize = 24;
constexpr std::size_t kGameplayRequestPayloadSize = 60;
constexpr std::size_t kGameplayRequestOutcomePayloadSize = 32;
// request_id, agent, target, route, behavior, flags, position.
constexpr std::size_t kAgentCommandPayloadSize = 32;
// request_id, agent, status, rejection, reserved.
constexpr std::size_t kAgentCommandOutcomePayloadSize = 16;
constexpr std::size_t kInventorySnapshotRequestPayloadSize = 16;
constexpr std::size_t kInventoryContainerClosedPayloadSize = 8;
constexpr std::size_t kMaxInventoryPacketPayloadSize = 16u * 1024u;

constexpr float kTwoPi = 6.283185307179586f;
constexpr float kHalfPi = 1.5707963267948966f;
constexpr float kYawWireSteps = 65536.0f;
// A turn in a u16 is 0.005 degrees a step, which no presentation resolves, and
// it replaces a four-component quaternion carrying one live axis.
std::uint16_t yaw_to_wire(float radians) {
    float turns = radians / kTwoPi;
    turns -= std::floor(turns);
    return static_cast<std::uint16_t>(
        static_cast<std::uint32_t>(std::lround(turns * kYawWireSteps)) & 0xFFFFu);
}

float yaw_from_wire(std::uint16_t value) {
    return static_cast<float>(value) / kYawWireSteps * kTwoPi;
}

// Pitch in a signed byte over a half turn: 0.7 degrees a step. Aim only has to
// point a muzzle for presentation here -- the server hits what it hits from its
// own state, never from this.
std::int8_t pitch_to_wire(float radians) {
    const float clamped = std::clamp(radians, -kHalfPi, kHalfPi);
    return static_cast<std::int8_t>(std::lround(clamped / kHalfPi * 127.0f));
}

float pitch_from_wire(std::int8_t value) {
    return static_cast<float>(value) / 127.0f * kHalfPi;
}

// Velocity in i16 at 1/256 m/s: 4 mm/s a step against a walking 2.5 m/s, and
// 128 m/s of range. Quantised rather than dropped, because the client feeds it
// into the render state and interpolates it between snapshots -- unlike the
// rotation's three dead axes, something downstream can see this one.
constexpr float kVelocityWireScale = 256.0f;

std::uint16_t velocity_to_wire(float value) {
    const float clamped =
        std::clamp(value * kVelocityWireScale, -32768.0f, 32767.0f);
    return static_cast<std::uint16_t>(
        static_cast<std::int16_t>(std::lround(clamped)));
}

float velocity_from_wire(std::uint16_t value) {
    return static_cast<float>(static_cast<std::int16_t>(value)) /
        kVelocityWireScale;
}

// +X is forward, the same convention update_vision_states resolves a vision
// cone with.
float yaw_of_direction(const glm::vec3& direction) {
    if (std::fabs(direction.x) < 1e-6f && std::fabs(direction.z) < 1e-6f) {
        return 0.0f;
    }
    return std::atan2(direction.z, direction.x);
}

glm::quat rotation_from_yaw(float yaw) {
    // Negated because a positive turn about +Y takes +X towards -Z, and
    // yaw_of_direction measures towards +Z.
    return glm::angleAxis(-yaw, glm::vec3{0.0f, 1.0f, 0.0f});
}

std::uint16_t beam_length_to_wire(float length) {
    const float clamped = std::clamp(length, 0.0f, kBeamLengthWireMax);
    return static_cast<std::uint16_t>(
        std::lround(clamped * kBeamLengthWireScale));
}

float beam_length_from_wire(std::uint16_t value) {
    return static_cast<float>(value) / kBeamLengthWireScale;
}

bool valid_wire_item(const InventoryWireItem& item) {
    return item.item_instance_id != 0u && item.item_template_id != 0u &&
        item.quantity != 0u &&
        item.portable_values.size() <= KERNEL_MAX_PORTABLE_STATE_FIELDS &&
        item.drop_tag <= KERNEL_DROP_TAG_MAP_WEAPON;
}

void write_wire_item(
    protocol_internal::PacketWriter* writer,
    const InventoryWireItem& item,
    bool include_template,
    std::uint16_t changed_fields) {
    writer->write_u64(item.item_instance_id);
    if (include_template) writer->write_u32(item.item_template_id);
    if ((changed_fields & kInventoryChangeQuantity) != 0u) {
        writer->write_u32(item.quantity);
    }
    if ((changed_fields & kInventoryChangeCooldown) != 0u) {
        writer->write_u32(item.next_use_tick);
    }
    if ((changed_fields & kInventoryChangePortableState) != 0u) {
        writer->write_u8(
            static_cast<std::uint8_t>(item.portable_values.size()));
        for (const std::uint32_t value : item.portable_values) {
            writer->write_u32(value);
        }
    }
    if ((changed_fields & kInventoryChangeDropTag) != 0u) {
        writer->write_u8(item.drop_tag);
    }
}

bool read_wire_item(
    protocol_internal::PacketReader* reader,
    InventoryWireItem* item,
    bool include_template,
    std::uint16_t changed_fields) {
    if (!reader->read_u64(&item->item_instance_id)) return false;
    if (include_template && !reader->read_u32(&item->item_template_id)) {
        return false;
    }
    if ((changed_fields & kInventoryChangeQuantity) != 0u &&
        !reader->read_u32(&item->quantity)) {
        return false;
    }
    if ((changed_fields & kInventoryChangeCooldown) != 0u &&
        !reader->read_u32(&item->next_use_tick)) {
        return false;
    }
    if ((changed_fields & kInventoryChangePortableState) != 0u) {
        std::uint8_t count = 0;
        if (!reader->read_u8(&count) ||
            count > KERNEL_MAX_PORTABLE_STATE_FIELDS) {
            return false;
        }
        item->portable_values.resize(count);
        for (std::uint32_t& value : item->portable_values) {
            if (!reader->read_u32(&value)) return false;
        }
    }
    if ((changed_fields & kInventoryChangeDropTag) != 0u &&
        (!reader->read_u8(&item->drop_tag) ||
         item->drop_tag > KERNEL_DROP_TAG_MAP_WEAPON)) {
        return false;
    }
    return item->item_instance_id != 0u;
}

enum class SnapshotSectionType : std::uint16_t {
    kActor = 1,
    kProjectileCompact = 2,
    kProjectileHybridCorrection = 3,
    kGeneric = 4,
    kProjectileBeam = 5,
    kActorAgent = 6,
    // Snapshot schema 30. Lock-on missiles, not entities: written only when
    // there is one, like the beam section.
    kLockMissile = 7,
    // Snapshot schema 31. An action graph's instant lock_strikes, likewise.
    kLockStrike = 8,
};

// A missile without an origin; one with adds a vec3 and its shot's id.
constexpr std::size_t kSnapshotLockMissilePayloadSize = 13;
constexpr std::size_t kSnapshotLockMissileOriginPayloadSize = 16;
// A strike before its targets, which are 4 B each.
constexpr std::size_t kSnapshotLockStrikePayloadSize = 35;

std::uint16_t quantize_unit(float value) {
    const float clamped = std::clamp(value, -1.0f, 1.0f);
    return static_cast<std::uint16_t>(
        static_cast<std::int16_t>(std::lround(clamped * 32767.0f)));
}

float dequantize_unit(std::uint16_t bits) {
    return static_cast<float>(static_cast<std::int16_t>(bits)) / 32767.0f;
}

enum AgentSnapshotRecordFlag : std::uint8_t {
    kAgentSnapshotHasActionTimeline = 1u << 0,
    // Only with the timeline: it is in the full 20 B form.
    kAgentSnapshotHasWideActionTimeline = 1u << 1,
    // Schema 35. Visual flags 16-31 (KERNEL_VISUAL_FLAG_SPRINTING,
    // _SLIPPING, ...) as a u16 after the low 16, only while one is set.
    kAgentSnapshotHasHighFlags = 1u << 2,
};
constexpr std::uint8_t kAgentSnapshotKnownRecordFlags =
    kAgentSnapshotHasActionTimeline | kAgentSnapshotHasWideActionTimeline |
    kAgentSnapshotHasHighFlags;

enum AgentPositionMode : std::uint8_t {
    kAgentPositionCompact = 0,
    // The section's agents span more than the i16 range: full floats, and the
    // packet is 6 B an agent larger than its estimate. A relevance sphere
    // cannot get there; this is so that an unusual one still decodes.
    kAgentPositionFull = 1,
};

enum ActorSnapshotRecordFlag : std::uint16_t {
    kActorSnapshotHasOwnerPeer = 1u << 0,
    kActorSnapshotHasRotation = 1u << 1,
    kActorSnapshotHasHealth = 1u << 2,
    kActorSnapshotHasActionTimeline = 1u << 3,
    kActorSnapshotHasMovementState = 1u << 4,
    kActorSnapshotHasWeaponState = 1u << 5,
    kActorSnapshotHasImpulseLockout = 1u << 6,
    // Schema 23. Only with kActorSnapshotHasImpulseLockout: that lockout is the
    // actor's knockdown recovery.
    kActorSnapshotImpulseLockoutRecovering = 1u << 7,
    // Schema 26. The building the actor is inside, only while it is inside
    // one. Schema 27 appends its seat (u8) and sends it for every actor, not
    // only the receiving session's own player.
    kActorSnapshotHasShelter = 1u << 8,
    // Schema 28. The weapon a player holds (u8, KERNEL_HELD_WEAPON_NONE when
    // unarmed), on every player record.
    kActorSnapshotHasHeldWeapon = 1u << 9,
    // Schema 29. The status suspension holding the actor: its velocity (three
    // f32) and end tick (u32). The receiving session's own player only.
    kActorSnapshotHasSuspension = 1u << 10,
    // Schema 32. The status hover the actor has: its clearance and vertical
    // speed (two f32) and end tick (u32). The receiving session's own player
    // only.
    kActorSnapshotHasHover = 1u << 11,
    // Schema 33. Which player this is on the server (u8, 1..N), on every
    // player record that has one.
    kActorSnapshotHasPlayerNumber = 1u << 12,
    // Schema 34. The actor's sprint stamina: value (u16) and exhausted (u8).
    // The receiving session's own player only.
    kActorSnapshotHasStamina = 1u << 13,
    // Schema 35. The actor's slip state (kActorSlipPayloadSize). The
    // receiving session's own player only.
    kActorSnapshotHasSlip = 1u << 14,
    // Schema 38. The actor's MoveJump (kActorJumpPayloadSize): the jump it is
    // in and the jump weapon it carries. The receiving session's own player
    // only. The last bit of these flags.
    kActorSnapshotHasJump = 1u << 15,
};

bool is_actor_entity_type(EntityType type) {
    return type == EntityType::kActor;
}

std::uint16_t actor_record_flags(const EntitySnapshot& entity) {
    std::uint16_t flags = kActorSnapshotHasRotation;
    if (entity.actor_type == ActorType::kPlayer) {
        flags |= kActorSnapshotHasOwnerPeer;
        if ((entity.state_flags & kSnapshotStateFlagHpUnknown) == 0u) {
            flags |= kActorSnapshotHasHealth;
        }
    }
    if (entity.action_template_id != 0u ||
        entity.action_phase != KernelActionPhase_None) {
        flags |= kActorSnapshotHasActionTimeline;
    }
    if (entity.has_authoritative_movement_state) {
        flags |= kActorSnapshotHasMovementState;
    }
    if (entity.has_owner_weapon_state) {
        flags |= kActorSnapshotHasWeaponState;
    }
    if (entity.has_impulse_lockout) {
        flags |= kActorSnapshotHasImpulseLockout;
        if (entity.impulse_lockout_recovering) {
            flags |= kActorSnapshotImpulseLockoutRecovering;
        }
    }
    if (entity.shelter_net_id != 0u) {
        flags |= kActorSnapshotHasShelter;
    }
    if (entity.actor_type == ActorType::kPlayer && entity.has_held_weapon) {
        flags |= kActorSnapshotHasHeldWeapon;
    }
    if (entity.has_suspension) {
        flags |= kActorSnapshotHasSuspension;
    }
    if (entity.has_hover) {
        flags |= kActorSnapshotHasHover;
    }
    if (entity.has_stamina) {
        flags |= kActorSnapshotHasStamina;
    }
    if (entity.has_slip) {
        flags |= kActorSnapshotHasSlip;
    }
    if (entity.in_jump || entity.has_jump_weapon) {
        flags |= kActorSnapshotHasJump;
    }
    if (entity.actor_type == ActorType::kPlayer && entity.player_number != 0u) {
        flags |= kActorSnapshotHasPlayerNumber;
    }
    return flags;
}

// What the send budget can see from the entity alone. The encoder may add
// kAgentSnapshotHasWideActionTimeline for a start tick out of reach of the
// snapshot's (agent_timeline_is_wide).
std::uint8_t agent_record_flags(const EntitySnapshot& entity) {
    std::uint8_t flags = 0;
    if (entity.action_template_id != 0u ||
        entity.action_phase != KernelActionPhase_None) {
        flags |= kAgentSnapshotHasActionTimeline;
        if (entity.action_template_id > 0xFFFFu ||
            entity.action_commit_count > 0xFFFFu) {
            flags |= kAgentSnapshotHasWideActionTimeline;
        }
    }
    if ((entity.flags >> 16) != 0u) {
        flags |= kAgentSnapshotHasHighFlags;
    }
    return flags;
}

bool agent_timeline_is_wide(
    const EntitySnapshot& entity,
    std::uint32_t snapshot_tick) {
    return entity.action_start_tick > snapshot_tick ||
        snapshot_tick - entity.action_start_tick > 0xFFFFu;
}

std::uint32_t agent_start_tick_from_wire(
    std::uint16_t low_bits,
    std::uint32_t snapshot_tick) {
    const std::uint16_t back = static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(snapshot_tick) - low_bits);
    return snapshot_tick >= back ? snapshot_tick - back : 0u;
}

std::size_t varint_size(std::uint32_t value) {
    std::size_t size = 1;
    while (value >= 0x80u) {
        value >>= 7;
        ++size;
    }
    return size;
}

void write_varint(protocol_internal::PacketWriter& payload, std::uint32_t value) {
    while (value >= 0x80u) {
        payload.write_u8(static_cast<std::uint8_t>(value | 0x80u));
        value >>= 7;
    }
    payload.write_u8(static_cast<std::uint8_t>(value));
}

bool read_varint(protocol_internal::PacketReader& reader, std::uint32_t* out_value) {
    std::uint32_t value = 0;
    for (std::uint32_t shift = 0; shift < 35u; shift += 7u) {
        std::uint8_t byte = 0;
        if (!reader.read_u8(&byte)) {
            return false;
        }
        // The fifth byte holds the top four bits of a u32 and nothing more.
        if (shift == 28u && (byte & 0xF0u) != 0u) {
            return false;
        }
        value |= static_cast<std::uint32_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0u) {
            *out_value = value;
            return true;
        }
    }
    return false;
}

// The point the agent section's positions are measured from: the middle of
// their bounding box, so a section spanning up to 256 m on each axis fits.
struct AgentPositionFrame {
    glm::vec3 anchor{0.0f};
    std::uint8_t mode = kAgentPositionCompact;
};

std::int16_t agent_offset_to_wire(float offset_meters) {
    return static_cast<std::int16_t>(
        std::lround(offset_meters * kAgentPositionWireScale));
}

AgentPositionFrame agent_position_frame(
    const std::vector<const EntitySnapshot*>& agents) {
    AgentPositionFrame frame;
    if (agents.empty()) {
        return frame;
    }
    glm::vec3 low = agents.front()->position;
    glm::vec3 high = low;
    for (const EntitySnapshot* agent : agents) {
        low = glm::min(low, agent->position);
        high = glm::max(high, agent->position);
    }
    frame.anchor = (low + high) * 0.5f;
    for (const EntitySnapshot* agent : agents) {
        const glm::vec3 offset =
            (agent->position - frame.anchor) * kAgentPositionWireScale;
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(offset[axis]) ||
                std::lround(offset[axis]) < -32768 ||
                std::lround(offset[axis]) > 32767) {
                frame.mode = kAgentPositionFull;
                return frame;
            }
        }
    }
    return frame;
}

bool is_hybrid_correction_projectile(const EntitySnapshot& entity) {
    return entity.type == EntityType::kProjectile &&
           (entity.state_flags & kSnapshotStateFlagProjectileHybridCorrection) != 0u;
}

glm::quat projectile_rotation_from_velocity(const glm::vec3& velocity) {
    const float speed = glm::length(velocity);
    if (speed <= 0.001f) {
        return glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    }
    const glm::vec3 from{1.0f, 0.0f, 0.0f};
    const glm::vec3 to = velocity / speed;
    const float dot = std::clamp(glm::dot(from, to), -1.0f, 1.0f);
    if (dot > 0.999f) {
        return glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    }
    if (dot < -0.999f) {
        return glm::quat{0.0f, 0.0f, 1.0f, 0.0f};
    }
    const glm::vec3 axis = glm::normalize(glm::cross(from, to));
    return glm::angleAxis(std::acos(dot), axis);
}

SnapshotSectionType snapshot_section_type(EntityType type) {
    if (is_actor_entity_type(type)) {
        return SnapshotSectionType::kActor;
    }
    if (type == EntityType::kProjectile) {
        return SnapshotSectionType::kProjectileCompact;
    }
    return SnapshotSectionType::kGeneric;
}

SnapshotSectionType snapshot_section_type(const EntitySnapshot& entity) {
    if (is_actor_entity_type(entity.type)) {
        // Movement and weapon state are written for the receiving session's own
        // player and nothing else, so an actor carrying either is never
        // eligible for the agent record however its actor type reads.
        return entity.actor_type == ActorType::kAgent &&
                !entity.has_authoritative_movement_state &&
                !entity.has_owner_weapon_state &&
                !entity.has_impulse_lockout &&
                !entity.has_suspension &&
                !entity.has_hover &&
                !entity.has_stamina &&
                !entity.has_slip &&
                !entity.in_jump &&
                !entity.has_jump_weapon &&
                entity.shelter_net_id == 0u
            ? SnapshotSectionType::kActorAgent
            : SnapshotSectionType::kActor;
    }
    if (is_hybrid_correction_projectile(entity)) {
        return SnapshotSectionType::kProjectileHybridCorrection;
    }
    if (entity.type == EntityType::kProjectile &&
        (entity.state_flags & kSnapshotStateFlagProjectileBeam) != 0u) {
        return SnapshotSectionType::kProjectileBeam;
    }
    if (entity.type == EntityType::kProjectile) {
        return SnapshotSectionType::kProjectileCompact;
    }
    return SnapshotSectionType::kGeneric;
}

std::vector<const EntitySnapshot*> section_entities(
    const WorldSnapshot& snapshot,
    SnapshotSectionType section_type) {
    std::vector<const EntitySnapshot*> entities;
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (snapshot_section_type(entity) == section_type) {
            entities.push_back(&entity);
        }
    }
    return entities;
}

}  // namespace

std::vector<std::uint8_t> encode_player_input_packet(
    PeerId player_id,
    const KernelPlayerInput& input,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kInputPayloadSize);
    payload.write_u32(player_id);
    payload.write_u32(input.input_seq);
    payload.write_u64(input.client_action_time_us);
    payload.write_float(input.move.x);
    payload.write_float(input.move.y);
    payload.write_float(input.aim_dir.x);
    payload.write_float(input.aim_dir.y);
    payload.write_float(input.aim_dir.z);
    payload.write_u32(input.buttons);
    payload.write_u8(input.selected_weapon);
    payload.write_u32(input.action_intent.action_instance_id);
    payload.write_u16(input.action_intent.binding_id);
    payload.write_u8(input.action_intent.flags);
    payload.write_u8(input.action_intent.reserved);
    payload.write_u32(input.action_input.action_instance_id);
    payload.write_u8(input.action_input.held);
    payload.write_u8(input.action_input.flags);
    payload.write_u16(input.action_input.reserved);
    return protocol_internal::wrap_packet(
        MessageType::kPlayerInputPacket,
        payload.bytes(),
        sequence);
}

bool decode_player_input_packet(
    const std::uint8_t* data,
    std::size_t size,
    PeerId* out_player_id,
    KernelPlayerInput* out_input) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_player_id == nullptr || out_input == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kPlayerInputPacket,
            &payload,
            &payload_size) ||
        payload_size != kInputPayloadSize) {
        return false;
    }

    KernelPlayerInput input{};
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(out_player_id) ||
        !reader.read_u32(&input.input_seq) ||
        !reader.read_u64(&input.client_action_time_us) ||
        !reader.read_float(&input.move.x) ||
        !reader.read_float(&input.move.y) ||
        !reader.read_float(&input.aim_dir.x) ||
        !reader.read_float(&input.aim_dir.y) ||
        !reader.read_float(&input.aim_dir.z) ||
        !reader.read_u32(&input.buttons) ||
        !reader.read_u8(&input.selected_weapon) ||
        !reader.read_u32(&input.action_intent.action_instance_id) ||
        !reader.read_u16(&input.action_intent.binding_id) ||
        !reader.read_u8(&input.action_intent.flags) ||
        !reader.read_u8(&input.action_intent.reserved) ||
        !reader.read_u32(&input.action_input.action_instance_id) ||
        !reader.read_u8(&input.action_input.held) ||
        !reader.read_u8(&input.action_input.flags) ||
        !reader.read_u16(&input.action_input.reserved) ||
        !reader.done()) {
        return false;
    }
    *out_input = input;
    return true;
}

std::vector<std::uint8_t> encode_snapshot_packet(
    const WorldSnapshot& snapshot,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(estimate_snapshot_packet_size(snapshot) - kPacketHeaderSize);
    payload.write_u32(snapshot.header.server_tick);
    payload.write_u32(snapshot.header.server_time_ms);
    payload.write_u32(snapshot.header.last_processed_input_seq);
    // Beams are rare, so their section is written only when one exists rather
    // than costing every snapshot in every game an empty 4-byte header. The
    // reader is driven by this count, so a variable number of sections is fine.
    const bool has_beam_section =
        !section_entities(snapshot, SnapshotSectionType::kProjectileBeam).empty();
    const bool has_missile_section = !snapshot.lock_missiles.empty() &&
        snapshot.lock_missiles.size() <= UINT16_MAX;
    const bool has_strike_section = !snapshot.lock_strikes.empty() &&
        snapshot.lock_strikes.size() <= UINT16_MAX;
    payload.write_u16(static_cast<std::uint16_t>(
        kSnapshotSectionCount + (has_beam_section ? 1u : 0u) +
        (has_missile_section ? 1u : 0u) + (has_strike_section ? 1u : 0u)));
    payload.write_u16(0);

    for (const SnapshotSectionType section_type : {
             SnapshotSectionType::kActor,
             SnapshotSectionType::kActorAgent,
             SnapshotSectionType::kProjectileCompact,
             SnapshotSectionType::kProjectileHybridCorrection,
             SnapshotSectionType::kProjectileBeam,
             SnapshotSectionType::kGeneric,
         }) {
        if (section_type == SnapshotSectionType::kProjectileBeam &&
            !has_beam_section) {
            continue;
        }
        const std::vector<const EntitySnapshot*> entities =
            section_entities(snapshot, section_type);
        payload.write_u16(static_cast<std::uint16_t>(section_type));
        payload.write_u16(static_cast<std::uint16_t>(entities.size()));
        AgentPositionFrame agent_frame;
        if (section_type == SnapshotSectionType::kActorAgent) {
            agent_frame = agent_position_frame(entities);
            payload.write_vec3(agent_frame.anchor);
            payload.write_u8(agent_frame.mode);
        }
        for (const EntitySnapshot* entity : entities) {
            if (section_type == SnapshotSectionType::kActorAgent) {
                write_varint(payload, entity->net_id);
            } else {
                payload.write_u32(entity->net_id);
            }
            switch (section_type) {
                case SnapshotSectionType::kActor: {
                    const std::uint16_t record_flags = actor_record_flags(*entity);
                    payload.write_u16(static_cast<std::uint16_t>(entity->type));
                    payload.write_u16(static_cast<std::uint16_t>(entity->actor_type));
                    payload.write_u16(record_flags);
                    payload.write_vec3(entity->position);
                    payload.write_vec3(entity->velocity);
                    payload.write_u16(entity->state);
                    payload.write_u32(entity->flags);
                    payload.write_vec3(entity->aim_direction);
                    if ((record_flags & kActorSnapshotHasOwnerPeer) != 0u) {
                        payload.write_u32(entity->owner_peer);
                    }
                    if ((record_flags & kActorSnapshotHasRotation) != 0u) {
                        payload.write_quat(entity->rotation);
                    }
                    if ((record_flags & kActorSnapshotHasHealth) != 0u) {
                        payload.write_u16(entity->hp);
                        payload.write_u16(entity->max_hp);
                    }
                    if ((record_flags & kActorSnapshotHasActionTimeline) != 0u) {
                        payload.write_u32(entity->action_template_id);
                        payload.write_u32(entity->action_instance_id);
                        payload.write_u32(entity->action_start_tick);
                        payload.write_u32(entity->action_commit_count);
                        payload.write_u16(entity->action_phase);
                        payload.write_u16(0u);
                    }
                    if ((record_flags & kActorSnapshotHasMovementState) != 0u) {
                        payload.write_u16(entity->ground_state);
                        payload.write_vec3(entity->ground_normal);
                        payload.write_u32(entity->supporting_entity_net_id);
                        payload.write_u32(entity->supporting_collider_id);
                    }
                    if ((record_flags & kActorSnapshotHasWeaponState) != 0u) {
                        payload.write_u8(entity->active_weapon_slot);
                        payload.write_u8(entity->weapon_state_flags);
                        payload.write_u16(entity->active_weapon_ammo);
                    }
                    if ((record_flags & kActorSnapshotHasImpulseLockout) != 0u) {
                        payload.write_u32(entity->impulse_lockout_until_tick);
                        payload.write_u32(entity->impulse_lockout_armed_tick);
                    }
                    if ((record_flags & kActorSnapshotHasShelter) != 0u) {
                        payload.write_u32(entity->shelter_net_id);
                        payload.write_u8(entity->shelter_seat);
                    }
                    if ((record_flags & kActorSnapshotHasHeldWeapon) != 0u) {
                        payload.write_u8(entity->held_weapon_id);
                    }
                    if ((record_flags & kActorSnapshotHasSuspension) != 0u) {
                        payload.write_vec3(entity->suspension_velocity);
                        payload.write_u32(entity->suspension_until_tick);
                    }
                    if ((record_flags & kActorSnapshotHasHover) != 0u) {
                        payload.write_float(entity->hover_height_meters);
                        payload.write_float(entity->hover_vertical_speed);
                        payload.write_u32(entity->hover_until_tick);
                    }
                    if ((record_flags & kActorSnapshotHasStamina) != 0u) {
                        payload.write_u16(entity->stamina);
                        payload.write_u8(entity->stamina_exhausted ? 1u : 0u);
                    }
                    if ((record_flags & kActorSnapshotHasSlip) != 0u) {
                        payload.write_float(entity->slip_meter_meters);
                        payload.write_u8(entity->slip_locked ? 1u : 0u);
                        payload.write_float(entity->slip_velocity.x);
                        payload.write_float(entity->slip_velocity.z);
                        payload.write_float(entity->slip_remaining_meters);
                        payload.write_u32(entity->slip_until_tick);
                        payload.write_u32(entity->slip_recover_until_tick);
                        payload.write_u16(entity->slip_recover_ticks);
                        payload.write_u32(entity->slip_slide_start_tick);
                        payload.write_u16(entity->slip_slide_ticks);
                        payload.write_u16(entity->slip_immune_ticks);
                        payload.write_u32(entity->slip_immune_until_tick);
                        payload.write_u8(entity->slip_phase);
                    }
                    if ((record_flags & kActorSnapshotHasJump) != 0u) {
                        payload.write_u8(static_cast<std::uint8_t>(
                            (entity->in_jump ? kActorJumpBitInFlight : 0u) |
                            (entity->has_jump_weapon ? kActorJumpBitCarried : 0u)));
                        payload.write_u8(entity->jump_flight_weapon_id);
                        payload.write_u8(entity->jump_weapon_id);
                        payload.write_u16(entity->jump_ammo);
                        payload.write_u16(entity->jump_reserve_magazines);
                        payload.write_u32(entity->jump_refill_tick);
                        payload.write_u32(entity->jump_next_tick);
                    }
                    if ((record_flags & kActorSnapshotHasPlayerNumber) != 0u) {
                        payload.write_u8(entity->player_number);
                    }
                    break;
                }
                case SnapshotSectionType::kActorAgent: {
                    std::uint8_t record_flags = agent_record_flags(*entity);
                    if ((record_flags & kAgentSnapshotHasActionTimeline) != 0u &&
                        agent_timeline_is_wide(*entity, snapshot.header.server_tick)) {
                        record_flags |= kAgentSnapshotHasWideActionTimeline;
                    }
                    payload.write_u8(record_flags);
                    if (agent_frame.mode == kAgentPositionCompact) {
                        const glm::vec3 offset = entity->position - agent_frame.anchor;
                        payload.write_u16(static_cast<std::uint16_t>(
                            agent_offset_to_wire(offset.x)));
                        payload.write_u16(static_cast<std::uint16_t>(
                            agent_offset_to_wire(offset.y)));
                        payload.write_u16(static_cast<std::uint16_t>(
                            agent_offset_to_wire(offset.z)));
                    } else {
                        payload.write_vec3(entity->position);
                    }
                    payload.write_u16(velocity_to_wire(entity->velocity.x));
                    payload.write_u16(velocity_to_wire(entity->velocity.y));
                    payload.write_u16(velocity_to_wire(entity->velocity.z));
                    payload.write_u16(yaw_to_wire(yaw_of_direction(
                        entity->rotation * glm::vec3{1.0f, 0.0f, 0.0f})));
                    const glm::vec3 aim = entity->aim_direction;
                    const float aim_length = glm::length(aim);
                    // A zero aim cannot be carried as angles at all. It decodes
                    // as +X, which is what EntitySnapshot defaults to and what
                    // an agent with no ActionInputState already reports.
                    payload.write_u16(yaw_to_wire(yaw_of_direction(aim)));
                    payload.write_u8(static_cast<std::uint8_t>(pitch_to_wire(
                        aim_length > 1e-6f
                            ? std::asin(std::clamp(aim.y / aim_length, -1.0f, 1.0f))
                            : 0.0f)));
                    payload.write_u16(entity->state);
                    payload.write_u16(static_cast<std::uint16_t>(entity->flags));
                    if ((record_flags & kAgentSnapshotHasHighFlags) != 0u) {
                        payload.write_u16(
                            static_cast<std::uint16_t>(entity->flags >> 16));
                    }
                    if ((record_flags & kAgentSnapshotHasWideActionTimeline) != 0u) {
                        payload.write_u32(entity->action_template_id);
                        payload.write_u32(entity->action_instance_id);
                        payload.write_u32(entity->action_start_tick);
                        payload.write_u32(entity->action_commit_count);
                        payload.write_u16(entity->action_phase);
                        payload.write_u16(0u);
                    } else if ((record_flags & kAgentSnapshotHasActionTimeline) != 0u) {
                        payload.write_u16(
                            static_cast<std::uint16_t>(entity->action_template_id));
                        payload.write_u32(entity->action_instance_id);
                        payload.write_u16(
                            static_cast<std::uint16_t>(entity->action_start_tick));
                        payload.write_u16(
                            static_cast<std::uint16_t>(entity->action_commit_count));
                        payload.write_u8(entity->action_phase);
                    }
                    break;
                }
                case SnapshotSectionType::kProjectileCompact:
                    payload.write_vec3(entity->position);
                    payload.write_vec3(entity->velocity);
                    payload.write_u16(entity->state);
                    payload.write_u32(entity->flags);
                    break;
                case SnapshotSectionType::kProjectileBeam:
                    payload.write_u16(
                        beam_length_to_wire(entity->beam_effective_length));
                    break;
                case SnapshotSectionType::kProjectileHybridCorrection:
                    payload.write_u32(entity->owner_peer);
                    payload.write_vec3(entity->position);
                    payload.write_vec3(entity->velocity);
                    payload.write_u16(entity->state);
                    payload.write_u32(entity->flags);
                    payload.write_u32(entity->spawn_tick);
                    payload.write_u32(entity->action_instance_id);
                    break;
                case SnapshotSectionType::kGeneric:
                    payload.write_u16(static_cast<std::uint16_t>(entity->type));
                    payload.write_u32(entity->owner_peer);
                    payload.write_vec3(entity->position);
                    payload.write_vec3(entity->velocity);
                    payload.write_u16(entity->state);
                    payload.write_u32(entity->flags);
                    payload.write_u32(entity->state_flags);
                    if ((entity->state_flags & kSnapshotStateFlagHpUnknown) == 0u) {
                        payload.write_u16(entity->hp);
                        payload.write_u16(entity->max_hp);
                    }
                    break;
            }
        }
    }

    if (has_missile_section) {
        payload.write_u16(static_cast<std::uint16_t>(SnapshotSectionType::kLockMissile));
        payload.write_u16(static_cast<std::uint16_t>(snapshot.lock_missiles.size()));
        for (const SnapshotLockMissile& missile : snapshot.lock_missiles) {
            payload.write_u32(missile.shooter_net_id);
            payload.write_u32(missile.target_net_id);
            payload.write_u16(missile.commit_index);
            payload.write_u8(missile.launch_tick_delta);
            payload.write_u8(missile.flight_ticks);
            payload.write_u8(missile.flags);
            if ((missile.flags & kSnapshotLockRecordHasOrigin) != 0u) {
                payload.write_vec3(missile.origin);
                payload.write_u32(missile.projectile_template_id);
            }
        }
    }
    if (has_strike_section) {
        payload.write_u16(static_cast<std::uint16_t>(SnapshotSectionType::kLockStrike));
        payload.write_u16(static_cast<std::uint16_t>(snapshot.lock_strikes.size()));
        for (const SnapshotLockStrike& strike : snapshot.lock_strikes) {
            payload.write_vec3(strike.origin);
            payload.write_u16(quantize_unit(strike.direction.x));
            payload.write_u16(quantize_unit(strike.direction.y));
            payload.write_u16(quantize_unit(strike.direction.z));
            payload.write_u32(strike.collider_template_id);
            payload.write_u32(strike.projectile_template_id);
            payload.write_u32(strike.instigator_net_id);
            payload.write_u16(strike.strike_index);
            payload.write_u8(strike.launch_tick_delta);
            payload.write_u8(strike.arc_count);
            payload.write_u8(static_cast<std::uint8_t>(strike.target_net_ids.size()));
            for (const NetId target : strike.target_net_ids) {
                payload.write_u32(target);
            }
        }
    }

    return protocol_internal::wrap_packet(
        MessageType::kSnapshotPacket,
        payload.bytes(),
        sequence);
}

bool decode_snapshot_packet(
    const std::uint8_t* data,
    std::size_t size,
    WorldSnapshot* out_snapshot) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_snapshot == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kSnapshotPacket,
            &payload,
            &payload_size) ||
        payload_size < kSnapshotHeaderPayloadSize) {
        return false;
    }

    WorldSnapshot snapshot;
    protocol_internal::PacketReader reader(payload, payload_size);
    std::uint16_t section_count = 0;
    std::uint16_t reserved = 0;
    if (!reader.read_u32(&snapshot.header.server_tick) ||
        !reader.read_u32(&snapshot.header.server_time_ms) ||
        !reader.read_u32(&snapshot.header.last_processed_input_seq) ||
        !reader.read_u16(&section_count) ||
        !reader.read_u16(&reserved)) {
        return false;
    }

    // The beam section is only written when a beam exists, so a snapshot carries
    // either the four sections every packet always has or those plus the beam
    // one. Requiring exactly four here rejected the entire packet the moment
    // anything fired a beam, which drops every entity in it, not just the beam.
    // Plus the beam, missile and strike sections, each written only when it
    // has something in it.
    if (section_count < kSnapshotSectionCount ||
        section_count > kSnapshotSectionCount + 3 ||
        reserved != 0) {
        return false;
    }

    for (std::uint16_t section_index = 0; section_index < section_count; ++section_index) {
        std::uint16_t raw_section_type = 0;
        std::uint16_t entity_count = 0;
        if (!reader.read_u16(&raw_section_type) ||
            !reader.read_u16(&entity_count)) {
            return false;
        }
        const SnapshotSectionType section_type =
            static_cast<SnapshotSectionType>(raw_section_type);
        if (section_type == SnapshotSectionType::kLockMissile) {
            if (entity_count == 0u || !snapshot.lock_missiles.empty()) {
                return false;
            }
            snapshot.lock_missiles.reserve(entity_count);
            for (std::uint16_t index = 0; index < entity_count; ++index) {
                SnapshotLockMissile missile;
                if (!reader.read_u32(&missile.shooter_net_id) ||
                    !reader.read_u32(&missile.target_net_id) ||
                    !reader.read_u16(&missile.commit_index) ||
                    !reader.read_u8(&missile.launch_tick_delta) ||
                    !reader.read_u8(&missile.flight_ticks) ||
                    !reader.read_u8(&missile.flags) ||
                    (missile.flags & ~kSnapshotLockRecordHasOrigin) != 0u ||
                    ((missile.flags & kSnapshotLockRecordHasOrigin) != 0u &&
                     (!reader.read_vec3(&missile.origin) ||
                      !reader.read_u32(&missile.projectile_template_id) ||
                      missile.projectile_template_id == 0u)) ||
                    // A shooter is what a missile without an origin is drawn
                    // from; one with an origin needs none.
                    (missile.shooter_net_id == 0u &&
                     (missile.flags & kSnapshotLockRecordHasOrigin) == 0u) ||
                    missile.target_net_id == 0u ||
                    missile.flight_ticks == 0u) {
                    return false;
                }
                snapshot.lock_missiles.push_back(missile);
            }
            continue;
        }
        if (section_type == SnapshotSectionType::kLockStrike) {
            if (entity_count == 0u || !snapshot.lock_strikes.empty()) {
                return false;
            }
            snapshot.lock_strikes.reserve(entity_count);
            for (std::uint16_t index = 0; index < entity_count; ++index) {
                SnapshotLockStrike strike;
                std::uint16_t axis[3] = {};
                std::uint8_t target_count = 0;
                if (!reader.read_vec3(&strike.origin) ||
                    !reader.read_u16(&axis[0]) || !reader.read_u16(&axis[1]) ||
                    !reader.read_u16(&axis[2]) ||
                    !reader.read_u32(&strike.collider_template_id) ||
                    !reader.read_u32(&strike.projectile_template_id) ||
                    !reader.read_u32(&strike.instigator_net_id) ||
                    !reader.read_u16(&strike.strike_index) ||
                    !reader.read_u8(&strike.launch_tick_delta) ||
                    !reader.read_u8(&strike.arc_count) ||
                    !reader.read_u8(&target_count) ||
                    strike.collider_template_id == 0u ||
                    strike.projectile_template_id == 0u ||
                    strike.arc_count == 0u || strike.arc_count > 16u ||
                    target_count > strike.arc_count ||
                    !std::isfinite(strike.origin.x) ||
                    !std::isfinite(strike.origin.y) ||
                    !std::isfinite(strike.origin.z)) {
                    return false;
                }
                strike.direction = glm::vec3{
                    dequantize_unit(axis[0]),
                    dequantize_unit(axis[1]),
                    dequantize_unit(axis[2])};
                strike.target_net_ids.resize(target_count);
                for (NetId& target : strike.target_net_ids) {
                    if (!reader.read_u32(&target) || target == 0u) {
                        return false;
                    }
                }
                snapshot.lock_strikes.push_back(std::move(strike));
            }
            continue;
        }
        AgentPositionFrame agent_frame;
        if (section_type == SnapshotSectionType::kActorAgent) {
            if (!reader.read_vec3(&agent_frame.anchor) ||
                !reader.read_u8(&agent_frame.mode) ||
                agent_frame.mode > kAgentPositionFull) {
                return false;
            }
        }
        for (std::uint16_t index = 0; index < entity_count; ++index) {
            EntitySnapshot entity;
            if (section_type == SnapshotSectionType::kActorAgent
                    ? !read_varint(reader, &entity.net_id)
                    : !reader.read_u32(&entity.net_id)) {
                return false;
            }
            switch (section_type) {
                case SnapshotSectionType::kActor: {
                    std::uint16_t entity_type = 0;
                    std::uint16_t actor_type = 0;
                    std::uint16_t record_flags = 0;
                    if (!reader.read_u16(&entity_type) ||
                        !reader.read_u16(&actor_type) ||
                        !reader.read_u16(&record_flags) ||
                        !reader.read_vec3(&entity.position) ||
                        !reader.read_vec3(&entity.velocity) ||
                        !reader.read_u16(&entity.state) ||
                        !reader.read_u32(&entity.flags) ||
                        !reader.read_vec3(&entity.aim_direction)) {
                        return false;
                    }
                    entity.type = static_cast<EntityType>(entity_type);
                    entity.actor_type = static_cast<ActorType>(actor_type);
                    if ((record_flags & kActorSnapshotHasOwnerPeer) != 0u &&
                        !reader.read_u32(&entity.owner_peer)) {
                        return false;
                    }
                    if ((record_flags & kActorSnapshotHasRotation) != 0u &&
                        !reader.read_quat(&entity.rotation)) {
                        return false;
                    }
                    if ((record_flags & kActorSnapshotHasHealth) != 0u) {
                        if (!reader.read_u16(&entity.hp) ||
                            !reader.read_u16(&entity.max_hp)) {
                            return false;
                        }
                    } else {
                        entity.state_flags |= kSnapshotStateFlagHpUnknown;
                    }
                    if ((record_flags & kActorSnapshotHasActionTimeline) != 0u) {
                        std::uint16_t action_phase = 0;
                        std::uint16_t action_reserved = 0;
                        if (!reader.read_u32(&entity.action_template_id) ||
                            !reader.read_u32(&entity.action_instance_id) ||
                            !reader.read_u32(&entity.action_start_tick) ||
                            !reader.read_u32(&entity.action_commit_count) ||
                            !reader.read_u16(&action_phase) ||
                            !reader.read_u16(&action_reserved) ||
                            action_phase > KernelActionPhase_Recovery ||
                            action_reserved != 0u) {
                            return false;
                        }
                        entity.action_phase =
                            static_cast<std::uint8_t>(action_phase);
                    }
                    if ((record_flags & kActorSnapshotHasMovementState) != 0u) {
                        if (!reader.read_u16(&entity.ground_state) ||
                            entity.ground_state > 2u ||
                            !reader.read_vec3(&entity.ground_normal) ||
                            !reader.read_u32(&entity.supporting_entity_net_id) ||
                            !reader.read_u32(&entity.supporting_collider_id)) {
                            return false;
                        }
                        entity.has_authoritative_movement_state = true;
                    }
                    if ((record_flags & kActorSnapshotHasWeaponState) != 0u) {
                        if (!reader.read_u8(&entity.active_weapon_slot) ||
                            entity.active_weapon_slot >= KERNEL_MAX_WEAPON_SLOTS ||
                            !reader.read_u8(&entity.weapon_state_flags) ||
                            (entity.weapon_state_flags &
                             ~kSnapshotWeaponStateFlagReloading) != 0u ||
                            !reader.read_u16(&entity.active_weapon_ammo)) {
                            return false;
                        }
                        entity.has_owner_weapon_state = true;
                    }
                    if ((record_flags & kActorSnapshotHasImpulseLockout) != 0u) {
                        if (!reader.read_u32(&entity.impulse_lockout_until_tick) ||
                            !reader.read_u32(&entity.impulse_lockout_armed_tick) ||
                            entity.impulse_lockout_armed_tick >=
                                entity.impulse_lockout_until_tick) {
                            return false;
                        }
                        entity.has_impulse_lockout = true;
                        entity.impulse_lockout_recovering =
                            (record_flags & kActorSnapshotImpulseLockoutRecovering) != 0u;
                    } else if (
                        (record_flags & kActorSnapshotImpulseLockoutRecovering) != 0u) {
                        return false;
                    }
                    if ((record_flags & kActorSnapshotHasShelter) != 0u) {
                        if (!reader.read_u32(&entity.shelter_net_id) ||
                            entity.shelter_net_id == 0u ||
                            !reader.read_u8(&entity.shelter_seat) ||
                            entity.shelter_seat >= KERNEL_MAX_SHELTER_CAPACITY) {
                            return false;
                        }
                    }
                    if ((record_flags & kActorSnapshotHasHeldWeapon) != 0u) {
                        if (entity.actor_type != ActorType::kPlayer ||
                            !reader.read_u8(&entity.held_weapon_id)) {
                            return false;
                        }
                        entity.has_held_weapon = true;
                    }
                    if ((record_flags & kActorSnapshotHasSuspension) != 0u) {
                        if (!reader.read_vec3(&entity.suspension_velocity) ||
                            !reader.read_u32(&entity.suspension_until_tick) ||
                            !std::isfinite(entity.suspension_velocity.x) ||
                            !std::isfinite(entity.suspension_velocity.y) ||
                            !std::isfinite(entity.suspension_velocity.z)) {
                            return false;
                        }
                        entity.has_suspension = true;
                    }
                    if ((record_flags & kActorSnapshotHasHover) != 0u) {
                        if (!reader.read_float(&entity.hover_height_meters) ||
                            !reader.read_float(&entity.hover_vertical_speed) ||
                            !reader.read_u32(&entity.hover_until_tick) ||
                            !(entity.hover_height_meters > 0.0f) ||
                            !(entity.hover_height_meters <= KERNEL_MAX_HOVER_HEIGHT) ||
                            !(entity.hover_vertical_speed > 0.0f) ||
                            !(entity.hover_vertical_speed <= KERNEL_MAX_SUSPEND_SPEED)) {
                            return false;
                        }
                        entity.has_hover = true;
                    }
                    if ((record_flags & kActorSnapshotHasStamina) != 0u) {
                        std::uint8_t exhausted = 0;
                        if (!reader.read_u16(&entity.stamina) ||
                            !reader.read_u8(&exhausted) || exhausted > 1u) {
                            return false;
                        }
                        entity.stamina_exhausted = exhausted != 0u;
                        entity.has_stamina = true;
                    }
                    if ((record_flags & kActorSnapshotHasSlip) != 0u) {
                        std::uint8_t locked = 0;
                        float velocity_x = 0.0f;
                        float velocity_z = 0.0f;
                        if (!reader.read_float(&entity.slip_meter_meters) ||
                            !reader.read_u8(&locked) || locked > 1u ||
                            !reader.read_float(&velocity_x) ||
                            !reader.read_float(&velocity_z) ||
                            !reader.read_float(&entity.slip_remaining_meters) ||
                            !reader.read_u32(&entity.slip_until_tick) ||
                            !reader.read_u32(&entity.slip_recover_until_tick) ||
                            !reader.read_u16(&entity.slip_recover_ticks) ||
                            !reader.read_u32(&entity.slip_slide_start_tick) ||
                            !reader.read_u16(&entity.slip_slide_ticks) ||
                            !reader.read_u16(&entity.slip_immune_ticks) ||
                            !reader.read_u32(&entity.slip_immune_until_tick) ||
                            !reader.read_u8(&entity.slip_phase) ||
                            entity.slip_phase > 3u ||
                            !std::isfinite(entity.slip_meter_meters) ||
                            !std::isfinite(velocity_x) ||
                            !std::isfinite(velocity_z) ||
                            !std::isfinite(entity.slip_remaining_meters)) {
                            return false;
                        }
                        entity.slip_locked = locked != 0u;
                        entity.slip_velocity = glm::vec3{velocity_x, 0.0f, velocity_z};
                        entity.has_slip = true;
                    }
                    if ((record_flags & kActorSnapshotHasJump) != 0u) {
                        std::uint8_t bits = 0;
                        if (!reader.read_u8(&bits) || bits == 0u ||
                            (bits & ~(kActorJumpBitInFlight |
                                      kActorJumpBitCarried)) != 0u ||
                            !reader.read_u8(&entity.jump_flight_weapon_id) ||
                            !reader.read_u8(&entity.jump_weapon_id) ||
                            !reader.read_u16(&entity.jump_ammo) ||
                            !reader.read_u16(&entity.jump_reserve_magazines) ||
                            !reader.read_u32(&entity.jump_refill_tick) ||
                            !reader.read_u32(&entity.jump_next_tick)) {
                            return false;
                        }
                        entity.in_jump = (bits & kActorJumpBitInFlight) != 0u;
                        entity.has_jump_weapon = (bits & kActorJumpBitCarried) != 0u;
                        // A jump is a lockout, and never one being recovered from.
                        if (entity.in_jump && (!entity.has_impulse_lockout ||
                                               entity.impulse_lockout_recovering)) {
                            return false;
                        }
                    }
                    if ((record_flags & kActorSnapshotHasPlayerNumber) != 0u) {
                        if (entity.actor_type != ActorType::kPlayer ||
                            !reader.read_u8(&entity.player_number) ||
                            entity.player_number == 0u) {
                            return false;
                        }
                    }
                    break;
                }
                case SnapshotSectionType::kActorAgent: {
                    std::uint8_t record_flags = 0;
                    std::uint16_t velocity_x = 0;
                    std::uint16_t velocity_y = 0;
                    std::uint16_t velocity_z = 0;
                    std::uint16_t facing_yaw = 0;
                    std::uint16_t aim_yaw = 0;
                    std::uint8_t aim_pitch = 0;
                    std::uint16_t visual_flags = 0;
                    if (!reader.read_u8(&record_flags) ||
                        (record_flags & ~kAgentSnapshotKnownRecordFlags) != 0u ||
                        ((record_flags & kAgentSnapshotHasWideActionTimeline) != 0u &&
                         (record_flags & kAgentSnapshotHasActionTimeline) == 0u)) {
                        return false;
                    }
                    if (agent_frame.mode == kAgentPositionCompact) {
                        std::uint16_t offset_x = 0;
                        std::uint16_t offset_y = 0;
                        std::uint16_t offset_z = 0;
                        if (!reader.read_u16(&offset_x) ||
                            !reader.read_u16(&offset_y) ||
                            !reader.read_u16(&offset_z)) {
                            return false;
                        }
                        entity.position = agent_frame.anchor +
                            glm::vec3{
                                static_cast<float>(static_cast<std::int16_t>(offset_x)),
                                static_cast<float>(static_cast<std::int16_t>(offset_y)),
                                static_cast<float>(static_cast<std::int16_t>(offset_z))} /
                                kAgentPositionWireScale;
                    } else if (!reader.read_vec3(&entity.position)) {
                        return false;
                    }
                    if (!reader.read_u16(&velocity_x) ||
                        !reader.read_u16(&velocity_y) ||
                        !reader.read_u16(&velocity_z) ||
                        !reader.read_u16(&facing_yaw) ||
                        !reader.read_u16(&aim_yaw) ||
                        !reader.read_u8(&aim_pitch) ||
                        !reader.read_u16(&entity.state) ||
                        !reader.read_u16(&visual_flags)) {
                        return false;
                    }
                    entity.type = EntityType::kActor;
                    entity.actor_type = ActorType::kAgent;
                    entity.state_flags |= kSnapshotStateFlagHpUnknown;
                    entity.velocity = glm::vec3{
                        velocity_from_wire(velocity_x),
                        velocity_from_wire(velocity_y),
                        velocity_from_wire(velocity_z)};
                    entity.rotation = rotation_from_yaw(yaw_from_wire(facing_yaw));
                    const float aim_yaw_radians = yaw_from_wire(aim_yaw);
                    const float aim_pitch_radians =
                        pitch_from_wire(static_cast<std::int8_t>(aim_pitch));
                    const float aim_cos_pitch = std::cos(aim_pitch_radians);
                    entity.aim_direction = glm::vec3{
                        aim_cos_pitch * std::cos(aim_yaw_radians),
                        std::sin(aim_pitch_radians),
                        aim_cos_pitch * std::sin(aim_yaw_radians)};
                    entity.flags = visual_flags;
                    if ((record_flags & kAgentSnapshotHasHighFlags) != 0u) {
                        std::uint16_t high_flags = 0;
                        if (!reader.read_u16(&high_flags) || high_flags == 0u) {
                            return false;
                        }
                        entity.flags |= static_cast<std::uint32_t>(high_flags) << 16;
                    }
                    if ((record_flags & kAgentSnapshotHasWideActionTimeline) != 0u) {
                        std::uint16_t action_phase = 0;
                        std::uint16_t padding = 0;
                        if (!reader.read_u32(&entity.action_template_id) ||
                            !reader.read_u32(&entity.action_instance_id) ||
                            !reader.read_u32(&entity.action_start_tick) ||
                            !reader.read_u32(&entity.action_commit_count) ||
                            !reader.read_u16(&action_phase) ||
                            !reader.read_u16(&padding) ||
                            action_phase > KernelActionPhase_Recovery ||
                            padding != 0u) {
                            return false;
                        }
                        entity.action_phase =
                            static_cast<std::uint8_t>(action_phase);
                    } else if ((record_flags & kAgentSnapshotHasActionTimeline) != 0u) {
                        std::uint16_t template_id = 0;
                        std::uint16_t start_low_bits = 0;
                        std::uint16_t commit_count = 0;
                        std::uint8_t action_phase = 0;
                        if (!reader.read_u16(&template_id) ||
                            !reader.read_u32(&entity.action_instance_id) ||
                            !reader.read_u16(&start_low_bits) ||
                            !reader.read_u16(&commit_count) ||
                            !reader.read_u8(&action_phase) ||
                            action_phase > KernelActionPhase_Recovery) {
                            return false;
                        }
                        entity.action_template_id = template_id;
                        entity.action_start_tick = agent_start_tick_from_wire(
                            start_low_bits, snapshot.header.server_tick);
                        entity.action_commit_count = commit_count;
                        entity.action_phase = action_phase;
                    }
                    break;
                }
                case SnapshotSectionType::kProjectileCompact:
                    entity.type = EntityType::kProjectile;
                    entity.state_flags |= kSnapshotStateFlagHpUnknown;
                    if (!reader.read_vec3(&entity.position) ||
                        !reader.read_vec3(&entity.velocity) ||
                        !reader.read_u16(&entity.state) ||
                        !reader.read_u32(&entity.flags)) {
                        return false;
                    }
                    entity.rotation = projectile_rotation_from_velocity(entity.velocity);
                    break;
                case SnapshotSectionType::kProjectileBeam: {
                    entity.type = EntityType::kProjectile;
                    entity.state_flags |= kSnapshotStateFlagHpUnknown;
                    entity.state_flags |= kSnapshotStateFlagProjectileBeam;
                    std::uint16_t reach = 0;
                    if (!reader.read_u16(&reach)) {
                        return false;
                    }
                    entity.beam_effective_length = beam_length_from_wire(reach);
                    // position and rotation stay at their defaults: only the
                    // owner knows where this beam starts and which way it
                    // points, and the decoder cannot see the shooter. The
                    // kernel fills both in before the snapshot is rendered.
                    break;
                }
                case SnapshotSectionType::kProjectileHybridCorrection:
                    entity.type = EntityType::kProjectile;
                    entity.state_flags |= kSnapshotStateFlagHpUnknown;
                    entity.state_flags |= kSnapshotStateFlagProjectileHybridCorrection;
                    if (!reader.read_u32(&entity.owner_peer) ||
                        !reader.read_vec3(&entity.position) ||
                        !reader.read_vec3(&entity.velocity) ||
                        !reader.read_u16(&entity.state) ||
                        !reader.read_u32(&entity.flags) ||
                        !reader.read_u32(&entity.spawn_tick) ||
                        !reader.read_u32(&entity.action_instance_id)) {
                        return false;
                    }
                    entity.rotation = projectile_rotation_from_velocity(entity.velocity);
                    break;
                case SnapshotSectionType::kGeneric: {
                    std::uint16_t entity_type = 0;
                    if (!reader.read_u16(&entity_type) ||
                        !reader.read_u32(&entity.owner_peer) ||
                        !reader.read_vec3(&entity.position) ||
                        !reader.read_vec3(&entity.velocity) ||
                        !reader.read_u16(&entity.state) ||
                        !reader.read_u32(&entity.flags) ||
                        !reader.read_u32(&entity.state_flags)) {
                        return false;
                    }
                    if ((entity.state_flags & kSnapshotStateFlagHpUnknown) == 0u &&
                        (!reader.read_u16(&entity.hp) ||
                         !reader.read_u16(&entity.max_hp))) {
                        return false;
                    }
                    entity.type = static_cast<EntityType>(entity_type);
                    break;
                }
                default:
                    return false;
            }
            snapshot.entities.push_back(entity);
        }
    }

    if (!reader.done()) {
        return false;
    }

    *out_snapshot = std::move(snapshot);
    return true;
}

std::size_t estimate_locomotion_step_batch_size(std::size_t record_count) {
    return kPacketHeaderSize + kLocomotionStepBatchHeaderPayloadSize +
           record_count * kLocomotionStepRecordPayloadSize;
}

std::size_t estimate_snapshot_base_packet_size() {
    return kPacketHeaderSize + kSnapshotHeaderPayloadSize +
           kSnapshotSectionCount * kSnapshotSectionHeaderPayloadSize +
           kAgentSectionPreamblePayloadSize;
}

std::size_t estimate_snapshot_entity_size(EntityType type) {
    switch (type) {
        case EntityType::kActor:
            return kActorSnapshotBasePayloadSize +
                   kActorRotationPayloadSize;
        case EntityType::kProjectile:
            return kProjectileCompactSnapshotPayloadSize;
        default:
            return kGenericSnapshotPayloadSize;
    }
}

std::size_t estimate_snapshot_entity_size(const EntitySnapshot& entity) {
    switch (snapshot_section_type(entity)) {
        case SnapshotSectionType::kActor:
            return kActorSnapshotBasePayloadSize +
                   ((actor_record_flags(entity) & kActorSnapshotHasOwnerPeer) != 0u
                        ? kActorOwnerPeerPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasRotation) != 0u
                        ? kActorRotationPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasHealth) != 0u
                        ? kActorHealthPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) &
                     kActorSnapshotHasActionTimeline) != 0u
                        ? kActorActionTimelinePayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) &
                     kActorSnapshotHasMovementState) != 0u
                        ? kActorMovementPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) &
                     kActorSnapshotHasWeaponState) != 0u
                        ? kActorWeaponStatePayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) &
                     kActorSnapshotHasImpulseLockout) != 0u
                        ? kActorImpulseLockoutPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasShelter) != 0u
                        ? kActorShelterPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasHeldWeapon) != 0u
                        ? kActorHeldWeaponPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasSuspension) != 0u
                        ? kActorSuspensionPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasHover) != 0u
                        ? kActorHoverPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasStamina) != 0u
                        ? kActorStaminaPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasSlip) != 0u
                        ? kActorSlipPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasJump) != 0u
                        ? kActorJumpPayloadSize
                        : 0u) +
                   ((actor_record_flags(entity) & kActorSnapshotHasPlayerNumber) != 0u
                        ? kActorPlayerNumberPayloadSize
                        : 0u);
        case SnapshotSectionType::kActorAgent: {
            const std::uint8_t flags = agent_record_flags(entity);
            return varint_size(entity.net_id) + kAgentSnapshotBasePayloadSize +
                   ((flags & kAgentSnapshotHasHighFlags) != 0u
                        ? kAgentHighFlagsPayloadSize
                        : 0u) +
                   ((flags & kAgentSnapshotHasWideActionTimeline) != 0u
                        ? kActorActionTimelinePayloadSize
                        : (flags & kAgentSnapshotHasActionTimeline) != 0u
                            ? kAgentActionTimelinePayloadSize
                            : 0u);
        }
        case SnapshotSectionType::kProjectileCompact:
            return kProjectileCompactSnapshotPayloadSize;
        case SnapshotSectionType::kProjectileBeam:
            // Plus the section header, which only exists because this beam does.
            // Charging it to every beam rather than only the first over-counts
            // slightly, which keeps the send budget on the conservative side.
            return kProjectileBeamSnapshotPayloadSize +
                   kSnapshotSectionHeaderPayloadSize;
        case SnapshotSectionType::kProjectileHybridCorrection:
            return kProjectileHybridCorrectionSnapshotPayloadSize;
        case SnapshotSectionType::kGeneric:
        default:
            return kGenericSnapshotPayloadSize +
                ((entity.state_flags & kSnapshotStateFlagHpUnknown) == 0u
                    ? kGenericHealthPayloadSize
                    : 0u);
    }
}

std::size_t snapshot_send_set_budget(std::size_t packet_count) {
    const std::size_t packets = std::max<std::size_t>(1u, packet_count);
    return packets * kSnapshotSendBudgetBytes -
        (packets - 1u) * estimate_snapshot_base_packet_size();
}

std::vector<WorldSnapshot> split_snapshot_for_packets(
    const WorldSnapshot& snapshot,
    std::size_t packet_budget) {
    std::vector<const EntitySnapshot*> ordered;
    ordered.reserve(snapshot.entities.size());
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (snapshot_section_type(entity) != SnapshotSectionType::kActorAgent) {
            ordered.push_back(&entity);
        }
    }
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (snapshot_section_type(entity) == SnapshotSectionType::kActorAgent) {
            ordered.push_back(&entity);
        }
    }
    std::vector<WorldSnapshot> packets(1);
    packets.back().header = snapshot.header;
    std::size_t packet_bytes = estimate_snapshot_base_packet_size();
    for (const EntitySnapshot* entity : ordered) {
        const std::size_t size = estimate_snapshot_entity_size(*entity);
        // One entity larger than a whole packet still has to go somewhere; it
        // goes alone rather than being dropped.
        if (packet_bytes + size > packet_budget && !packets.back().entities.empty()) {
            packets.emplace_back();
            packets.back().header = snapshot.header;
            packet_bytes = estimate_snapshot_base_packet_size();
        }
        packets.back().entities.push_back(*entity);
        packet_bytes += size;
    }
    return packets;
}

std::size_t estimate_snapshot_packet_size(const WorldSnapshot& snapshot) {
    std::size_t size = estimate_snapshot_base_packet_size();
    for (const EntitySnapshot& entity : snapshot.entities) {
        size += estimate_snapshot_entity_size(entity);
    }
    return size + snapshot_lock_record_bytes(snapshot);
}

std::size_t snapshot_lock_missile_bytes(const SnapshotLockMissile& missile) {
    return kSnapshotLockMissilePayloadSize +
        ((missile.flags & kSnapshotLockRecordHasOrigin) != 0u
             ? kSnapshotLockMissileOriginPayloadSize
             : 0u);
}

std::size_t snapshot_lock_strike_bytes(const SnapshotLockStrike& strike) {
    return kSnapshotLockStrikePayloadSize + 4u * strike.target_net_ids.size();
}

std::size_t snapshot_lock_record_bytes(const WorldSnapshot& snapshot) {
    std::size_t size = 0;
    if (!snapshot.lock_missiles.empty()) {
        size += kSnapshotSectionHeaderPayloadSize;
        for (const SnapshotLockMissile& missile : snapshot.lock_missiles) {
            size += snapshot_lock_missile_bytes(missile);
        }
    }
    if (!snapshot.lock_strikes.empty()) {
        size += kSnapshotSectionHeaderPayloadSize;
        for (const SnapshotLockStrike& strike : snapshot.lock_strikes) {
            size += snapshot_lock_strike_bytes(strike);
        }
    }
    return size;
}

std::vector<std::uint8_t> encode_reliable_event_packet(
    const KernelEvent& event,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kReliableEventPayloadSize);
    payload.write_u16(static_cast<std::uint16_t>(event.type));
    payload.write_u32(event.tick);
    payload.write_u32(event.net_id);
    payload.write_u32(event.peer_id);
    payload.write_u32(event.code);
    payload.write_u64(event.event_time_us);
    payload.write_u64(event.presentation_time_us);
    return protocol_internal::wrap_packet(
        MessageType::kReliableEventPacket,
        payload.bytes(),
        sequence);
}

bool decode_reliable_event_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelEvent* out_event) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_event == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kReliableEventPacket,
            &payload,
            &payload_size) ||
        payload_size != kReliableEventPayloadSize) {
        return false;
    }

    KernelEvent event{};
    std::uint16_t event_type = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u16(&event_type) ||
        !reader.read_u32(&event.tick) ||
        !reader.read_u32(&event.net_id) ||
        !reader.read_u32(&event.peer_id) ||
        !reader.read_u32(&event.code) ||
        !reader.read_u64(&event.event_time_us) ||
        !reader.read_u64(&event.presentation_time_us) ||
        !reader.done()) {
        return false;
    }

    event.type = static_cast<KernelEventType>(event_type);
    *out_event = event;
    return true;
}

std::vector<std::uint8_t> encode_entity_spawn_packet(
    const EntitySpawnPacket& packet,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kEntitySpawnPayloadSize);
    payload.write_u32(packet.net_id);
    payload.write_u16(static_cast<std::uint16_t>(packet.entity_type));
    payload.write_u16(static_cast<std::uint16_t>(packet.actor_type));
    payload.write_u32(packet.owner_peer);
    payload.write_u32(packet.server_tick);
    payload.write_u32(packet.actor_template_id);
    payload.write_vec3(packet.position);
    payload.write_quat(packet.rotation);
    payload.write_u32(packet.entity_template_id);
    payload.write_u32(packet.collider_template_id);
    payload.write_u32(packet.item_template_id);
    payload.write_u64(packet.item_instance_id);
    payload.write_u8(packet.world_item_mode);
    payload.write_u32(packet.carrier_entity_id);
    payload.write_u32(packet.spawn_tick);
    return protocol_internal::wrap_packet(
        MessageType::kEntitySpawn,
        payload.bytes(),
        sequence);
}

bool decode_entity_spawn_packet(
    const std::uint8_t* data,
    std::size_t size,
    EntitySpawnPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kEntitySpawn,
            &payload,
            &payload_size) ||
        payload_size != kEntitySpawnPayloadSize) {
        return false;
    }

    EntitySpawnPacket packet{};
    std::uint16_t entity_type = 0;
    std::uint16_t actor_type = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.net_id) ||
        !reader.read_u16(&entity_type) ||
        !reader.read_u16(&actor_type) ||
        !reader.read_u32(&packet.owner_peer) ||
        !reader.read_u32(&packet.server_tick) ||
        !reader.read_u32(&packet.actor_template_id) ||
        !reader.read_vec3(&packet.position) ||
        !reader.read_quat(&packet.rotation) ||
        !reader.read_u32(&packet.entity_template_id) ||
        !reader.read_u32(&packet.collider_template_id) ||
        !reader.read_u32(&packet.item_template_id) ||
        !reader.read_u64(&packet.item_instance_id) ||
        !reader.read_u8(&packet.world_item_mode) ||
        packet.world_item_mode > KernelWorldItemMode_InFlight ||
        !reader.read_u32(&packet.carrier_entity_id) ||
        !reader.read_u32(&packet.spawn_tick) ||
        !reader.done()) {
        return false;
    }
    packet.entity_type = static_cast<EntityType>(entity_type);
    packet.actor_type = static_cast<ActorType>(actor_type);
    *out_packet = packet;
    return true;
}

std::vector<std::uint8_t> encode_entity_despawn_packet(
    const EntityDespawnPacket& packet,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kEntityDespawnPayloadSize);
    payload.write_u32(packet.net_id);
    payload.write_u32(packet.server_tick);
    payload.write_u32(packet.reason);
    payload.write_u32(packet.instigator_net_id);
    return protocol_internal::wrap_packet(
        MessageType::kEntityDespawn,
        payload.bytes(),
        sequence);
}

bool decode_entity_despawn_packet(
    const std::uint8_t* data,
    std::size_t size,
    EntityDespawnPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kEntityDespawn,
            &payload,
            &payload_size) ||
        payload_size != kEntityDespawnPayloadSize) {
        return false;
    }

    EntityDespawnPacket packet{};
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.net_id) ||
        !reader.read_u32(&packet.server_tick) ||
        !reader.read_u32(&packet.reason) ||
        !reader.read_u32(&packet.instigator_net_id) ||
        !reader.done()) {
        return false;
    }
    *out_packet = packet;
    return true;
}

std::vector<std::uint8_t> encode_entity_template_update_packet(
    const EntityTemplateUpdatePacket& packet,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kEntityTemplateUpdatePayloadSize);
    payload.write_u32(packet.net_id);
    payload.write_u32(packet.server_tick);
    payload.write_u32(packet.actor_template_id);
    return protocol_internal::wrap_packet(
        MessageType::kEntityTemplateUpdate,
        payload.bytes(),
        sequence);
}

bool decode_entity_template_update_packet(
    const std::uint8_t* data,
    std::size_t size,
    EntityTemplateUpdatePacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kEntityTemplateUpdate,
            &payload,
            &payload_size) ||
        payload_size != kEntityTemplateUpdatePayloadSize) {
        return false;
    }

    EntityTemplateUpdatePacket packet{};
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.net_id) ||
        !reader.read_u32(&packet.server_tick) ||
        !reader.read_u32(&packet.actor_template_id) ||
        !reader.done()) {
        return false;
    }
    *out_packet = packet;
    return true;
}

std::vector<std::uint8_t> encode_projectile_spawn_batch_packet(
    const ProjectileSpawnBatchPacket& packet,
    std::uint32_t sequence) {
    std::size_t record_count = 0;
    for (const ProjectileSpawnGroup& group : packet.groups) {
        record_count += group.records.size();
    }

    protocol_internal::PacketWriter payload;
    payload.reserve(
        kProjectileSpawnBatchHeaderPayloadSize +
        packet.groups.size() * kProjectileSpawnGroupHeaderPayloadSize +
        record_count * kProjectileSpawnRecordPayloadSize);
    payload.write_u32(packet.server_tick);
    payload.write_u64(packet.server_time_us);
    payload.write_u64(packet.catalog_hash);
    payload.write_u32(static_cast<std::uint32_t>(packet.groups.size()));

    for (const ProjectileSpawnGroup& group : packet.groups) {
        payload.write_u32(group.projectile_template_id);
        payload.write_u32(static_cast<std::uint32_t>(group.records.size()));
        for (const ProjectileSpawnRecord& record : group.records) {
            payload.write_u32(record.projectile_net_id);
            payload.write_u32(record.owner_net_id);
            payload.write_u32(record.owner_peer);
            payload.write_u32(record.action_instance_id);
            payload.write_u16(record.commit_index);
            payload.write_u8(record.burst_index);
            payload.write_u8(0u);
            payload.write_vec3(record.spawn_position);
            payload.write_vec3(record.initial_velocity);
        }
    }

    return protocol_internal::wrap_packet(
        MessageType::kProjectileSpawnBatch,
        payload.bytes(),
        sequence);
}

bool decode_projectile_spawn_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    ProjectileSpawnBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kProjectileSpawnBatch,
            &payload,
            &payload_size) ||
        payload_size < kProjectileSpawnBatchHeaderPayloadSize) {
        return false;
    }

    ProjectileSpawnBatchPacket packet;
    std::uint32_t group_count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) ||
        !reader.read_u64(&packet.server_time_us) ||
        !reader.read_u64(&packet.catalog_hash) ||
        !reader.read_u32(&group_count)) {
        return false;
    }

    packet.groups.reserve(group_count);
    for (std::uint32_t group_index = 0; group_index < group_count; ++group_index) {
        ProjectileSpawnGroup group;
        std::uint32_t record_count = 0;
        if (!reader.read_u32(&group.projectile_template_id) ||
            !reader.read_u32(&record_count)) {
            return false;
        }
        group.records.reserve(record_count);
        for (std::uint32_t record_index = 0; record_index < record_count; ++record_index) {
            ProjectileSpawnRecord record;
            std::uint8_t reserved = 0;
            if (!reader.read_u32(&record.projectile_net_id) ||
                !reader.read_u32(&record.owner_net_id) ||
                !reader.read_u32(&record.owner_peer) ||
                !reader.read_u32(&record.action_instance_id) ||
                !reader.read_u16(&record.commit_index) ||
                !reader.read_u8(&record.burst_index) ||
                !reader.read_u8(&reserved) ||
                !reader.read_vec3(&record.spawn_position) ||
                !reader.read_vec3(&record.initial_velocity)) {
                return false;
            }
            group.records.push_back(record);
        }
        packet.groups.push_back(std::move(group));
    }
    if (!reader.done()) {
        return false;
    }

    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_local_action_result_batch_packet(
    const LocalActionResultBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.records.size() > UINT16_MAX) {
        return {};
    }
    protocol_internal::PacketWriter payload;
    payload.reserve(
        kActionBatchHeaderPayloadSize +
        packet.records.size() * kLocalActionResultPayloadSize);
    payload.write_u32(packet.server_tick);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    payload.write_u16(0u);
    for (const KernelLocalActionResult& record : packet.records) {
        payload.write_u32(record.action_instance_id);
        payload.write_u16(record.confirmed_commit_count);
        payload.write_u8(record.result);
        payload.write_u8(record.reason);
        payload.write_u32(record.authoritative_tick);
    }
    return protocol_internal::wrap_packet(
        MessageType::kLocalActionResultBatch,
        payload.bytes(),
        sequence);
}

bool decode_local_action_result_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    LocalActionResultBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kLocalActionResultBatch,
            &payload,
            &payload_size) ||
        payload_size < kActionBatchHeaderPayloadSize) {
        return false;
    }
    LocalActionResultBatchPacket packet;
    std::uint16_t record_count = 0;
    std::uint16_t reserved = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) ||
        !reader.read_u16(&record_count) ||
        !reader.read_u16(&reserved) || reserved != 0u ||
        payload_size != kActionBatchHeaderPayloadSize +
                            static_cast<std::size_t>(record_count) *
                                kLocalActionResultPayloadSize) {
        return false;
    }
    packet.records.reserve(record_count);
    for (std::uint16_t index = 0; index < record_count; ++index) {
        KernelLocalActionResult record{};
        if (!reader.read_u32(&record.action_instance_id) ||
            !reader.read_u16(&record.confirmed_commit_count) ||
            !reader.read_u8(&record.result) ||
            !reader.read_u8(&record.reason) ||
            !reader.read_u32(&record.authoritative_tick) ||
            record.action_instance_id == 0u ||
            record.result > KernelLocalActionResultType_Rejected) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) {
        return false;
    }
    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_remote_action_presentation_batch_packet(
    const RemoteActionPresentationBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.records.size() > UINT16_MAX) {
        return {};
    }
    protocol_internal::PacketWriter payload;
    payload.reserve(
        kActionBatchHeaderPayloadSize +
        packet.records.size() * kRemoteActionPresentationPayloadSize);
    payload.write_u32(packet.server_tick);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    payload.write_u16(0u);
    for (const KernelRemoteActionPresentationEvent& record : packet.records) {
        const bool is_status_event =
            record.event_type == KernelRemoteActionPresentationEventType_StatusApplied ||
            record.event_type == KernelRemoteActionPresentationEventType_StatusRemoved ||
            record.event_type == KernelRemoteActionPresentationEventType_StatusUpdated;
        if ((is_status_event &&
             (record.stack_count == 0u ||
              record.stack_count > kMaxActiveStatusEffects)) ||
            (!is_status_event && record.stack_count != 0u)) {
            return {};
        }
        payload.write_u32(record.actor_net_id);
        payload.write_u32(record.action_template_id);
        payload.write_u32(record.action_instance_id);
        payload.write_u16(record.first_commit_index);
        payload.write_u16(record.commit_count);
        payload.write_u8(record.event_type);
        payload.write_u8(record.flags);
        payload.write_u16(record.server_tick_delta);
        payload.write_u32(record.status_effect_id);
        payload.write_u32(record.status_instance_id);
        payload.write_u16(record.stack_count);
        payload.write_u16(0u);
    }
    return protocol_internal::wrap_packet(
        MessageType::kRemoteActionPresentationBatch,
        payload.bytes(),
        sequence);
}

bool decode_remote_action_presentation_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    RemoteActionPresentationBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kRemoteActionPresentationBatch,
            &payload,
            &payload_size) ||
        payload_size < kActionBatchHeaderPayloadSize) {
        return false;
    }
    RemoteActionPresentationBatchPacket packet;
    std::uint16_t record_count = 0;
    std::uint16_t reserved = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) ||
        !reader.read_u16(&record_count) ||
        !reader.read_u16(&reserved) || reserved != 0u ||
        payload_size != kActionBatchHeaderPayloadSize +
                            static_cast<std::size_t>(record_count) *
                                kRemoteActionPresentationPayloadSize) {
        return false;
    }
    packet.records.reserve(record_count);
    for (std::uint16_t index = 0; index < record_count; ++index) {
        KernelRemoteActionPresentationEvent record{};
        std::uint16_t reserved1 = 0u;
        if (!reader.read_u32(&record.actor_net_id) ||
            !reader.read_u32(&record.action_template_id) ||
            !reader.read_u32(&record.action_instance_id) ||
            !reader.read_u16(&record.first_commit_index) ||
            !reader.read_u16(&record.commit_count) ||
            !reader.read_u8(&record.event_type) ||
            !reader.read_u8(&record.flags) ||
            !reader.read_u16(&record.server_tick_delta) ||
            !reader.read_u32(&record.status_effect_id) ||
            !reader.read_u32(&record.status_instance_id) ||
            !reader.read_u16(&record.stack_count) ||
            !reader.read_u16(&reserved1) || reserved1 != 0u ||
            record.actor_net_id == 0u ||
            record.first_commit_index == 0u || record.commit_count == 0u ||
            static_cast<std::uint32_t>(record.first_commit_index) +
                    static_cast<std::uint32_t>(record.commit_count) - 1u >
                UINT16_MAX ||
            record.event_type >
                KernelRemoteActionPresentationEventType_StatusUpdated ||
            ((record.event_type == KernelRemoteActionPresentationEventType_StatusApplied ||
              record.event_type == KernelRemoteActionPresentationEventType_StatusRemoved ||
              record.event_type == KernelRemoteActionPresentationEventType_StatusUpdated) &&
             (record.action_template_id != 0u ||
              record.action_instance_id != 0u ||
              record.status_effect_id == 0u ||
              record.status_instance_id == 0u ||
              record.stack_count == 0u ||
              record.stack_count > kMaxActiveStatusEffects ||
              record.first_commit_index != 1u ||
              record.commit_count != 1u)) ||
            (record.event_type != KernelRemoteActionPresentationEventType_StatusApplied &&
             record.event_type != KernelRemoteActionPresentationEventType_StatusRemoved &&
             record.event_type != KernelRemoteActionPresentationEventType_StatusUpdated &&
             (record.action_instance_id == 0u ||
              record.status_effect_id != 0u ||
              record.status_instance_id != 0u ||
              record.stack_count != 0u ||
              record.status_channel_id != 0u ||
              record.duration_ticks != 0u))) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) {
        return false;
    }
    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_status_effect_state_packet(
    const StatusEffectStatePacket& packet,
    std::uint32_t sequence) {
    if (packet.target_net_id == 0u || packet.revision == 0u ||
        packet.records.size() > kMaxActiveStatusEffects) {
        return {};
    }
    protocol_internal::PacketWriter payload;
    payload.reserve(
        kStatusEffectStateHeaderPayloadSize +
        packet.records.size() * kStatusEffectStateRecordPayloadSize);
    payload.write_u32(packet.server_tick);
    payload.write_u32(packet.target_net_id);
    payload.write_u32(packet.revision);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    payload.write_u16(0u);
    for (const StatusEffectStateRecord& record : packet.records) {
        if (record.status_effect_id == 0u || record.status_instance_id == 0u ||
            record.instigator_net_id == 0u ||
            record.stack_count == 0u ||
            record.stack_count > kMaxActiveStatusEffects ||
            record.expire_tick <= record.applied_tick) {
            return {};
        }
        payload.write_u32(record.status_effect_id);
        payload.write_u32(record.status_instance_id);
        payload.write_u32(record.instigator_net_id);
        payload.write_u32(record.applied_tick);
        payload.write_u32(record.expire_tick);
        payload.write_u16(record.stack_count);
        payload.write_u16(0u);
    }
    return protocol_internal::wrap_packet(
        MessageType::kStatusEffectState, payload.bytes(), sequence);
}

bool decode_status_effect_state_packet(
    const std::uint8_t* data,
    std::size_t size,
    StatusEffectStatePacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kStatusEffectState,
            &payload,
            &payload_size) ||
        payload_size < kStatusEffectStateHeaderPayloadSize) {
        return false;
    }
    StatusEffectStatePacket packet;
    std::uint16_t record_count = 0;
    std::uint16_t reserved = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) ||
        !reader.read_u32(&packet.target_net_id) ||
        !reader.read_u32(&packet.revision) ||
        !reader.read_u16(&record_count) ||
        !reader.read_u16(&reserved) ||
        packet.target_net_id == 0u || packet.revision == 0u ||
        reserved != 0u || record_count > kMaxActiveStatusEffects ||
        payload_size != kStatusEffectStateHeaderPayloadSize +
                            static_cast<std::size_t>(record_count) *
                                kStatusEffectStateRecordPayloadSize) {
        return false;
    }
    packet.records.reserve(record_count);
    for (std::uint16_t index = 0u; index < record_count; ++index) {
        StatusEffectStateRecord record;
        std::uint16_t reserved_record = 0u;
        if (!reader.read_u32(&record.status_effect_id) ||
            !reader.read_u32(&record.status_instance_id) ||
            !reader.read_u32(&record.instigator_net_id) ||
            !reader.read_u32(&record.applied_tick) ||
            !reader.read_u32(&record.expire_tick) ||
            !reader.read_u16(&record.stack_count) ||
            !reader.read_u16(&reserved_record) || reserved_record != 0u ||
            record.status_effect_id == 0u || record.status_instance_id == 0u ||
            record.instigator_net_id == 0u ||
            record.stack_count == 0u ||
            record.stack_count > kMaxActiveStatusEffects ||
            record.expire_tick <= record.applied_tick ||
            std::any_of(
                packet.records.begin(),
                packet.records.end(),
                [&](const StatusEffectStateRecord& existing) {
                    return existing.status_instance_id ==
                        record.status_instance_id;
                })) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) {
        return false;
    }
    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_game_message_packet(
    const GameMessagePacket& message,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(8u + message.payload.size());
    payload.write_u32(message.message_type);
    payload.write_u32(static_cast<std::uint32_t>(message.payload.size()));
    if (!message.payload.empty()) {
        payload.write_bytes(message.payload.data(), message.payload.size());
    }
    return protocol_internal::wrap_packet(
        MessageType::kGameMessage, payload.bytes(), sequence);
}

bool decode_game_message_packet(
    const std::uint8_t* data,
    std::size_t size,
    GameMessagePacket* out_message) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_message == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kGameMessage, &payload, &payload_size)) {
        return false;
    }
    protocol_internal::PacketReader reader(payload, payload_size);
    GameMessagePacket message;
    std::uint32_t body_size = 0;
    if (!reader.read_u32(&message.message_type) ||
        !reader.read_u32(&body_size) ||
        body_size > KERNEL_MAX_GAME_MESSAGE_BYTES ||
        payload_size != 8u + body_size) {
        return false;
    }
    message.payload.resize(body_size);
    if (body_size != 0u && !reader.read_bytes(message.payload.data(), body_size)) {
        return false;
    }
    if (!reader.done()) {
        return false;
    }
    *out_message = std::move(message);
    return true;
}

std::vector<std::uint8_t> encode_agent_command_packet(
    const KernelAgentCommand& command,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kAgentCommandPayloadSize);
    payload.write_u64(command.request_id);
    payload.write_u32(command.agent_net_id);
    payload.write_u32(command.target_net_id);
    payload.write_u16(command.route_id);
    payload.write_u8(command.behavior);
    payload.write_u8(command.flags);
    payload.write_float(command.position.x);
    payload.write_float(command.position.y);
    payload.write_float(command.position.z);
    return protocol_internal::wrap_packet(
        MessageType::kAgentCommand, payload.bytes(), sequence);
}

bool decode_agent_command_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelAgentCommand* out_command) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_command == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kAgentCommand, &payload, &payload_size) ||
        payload_size != kAgentCommandPayloadSize) {
        return false;
    }
    KernelAgentCommand command{};
    command.struct_size = sizeof(command);
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u64(&command.request_id) ||
        !reader.read_u32(&command.agent_net_id) ||
        !reader.read_u32(&command.target_net_id) ||
        !reader.read_u16(&command.route_id) ||
        !reader.read_u8(&command.behavior) ||
        !reader.read_u8(&command.flags) ||
        !reader.read_float(&command.position.x) ||
        !reader.read_float(&command.position.y) ||
        !reader.read_float(&command.position.z) ||
        !reader.done()) {
        return false;
    }
    *out_command = command;
    return true;
}

std::vector<std::uint8_t> encode_agent_command_outcome_packet(
    const KernelAgentCommandOutcome& outcome,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kAgentCommandOutcomePayloadSize);
    payload.write_u64(outcome.request_id);
    payload.write_u32(outcome.agent_net_id);
    payload.write_u8(outcome.status);
    payload.write_u8(outcome.rejection_reason);
    payload.write_u16(0u);
    return protocol_internal::wrap_packet(
        MessageType::kAgentCommandOutcome, payload.bytes(), sequence);
}

bool decode_agent_command_outcome_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelAgentCommandOutcome* out_outcome) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_outcome == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kAgentCommandOutcome, &payload, &payload_size) ||
        payload_size != kAgentCommandOutcomePayloadSize) {
        return false;
    }
    KernelAgentCommandOutcome outcome{};
    outcome.struct_size = sizeof(outcome);
    std::uint16_t reserved0 = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u64(&outcome.request_id) ||
        !reader.read_u32(&outcome.agent_net_id) ||
        !reader.read_u8(&outcome.status) ||
        !reader.read_u8(&outcome.rejection_reason) ||
        !reader.read_u16(&reserved0) ||
        reserved0 != 0u || !reader.done()) {
        return false;
    }
    *out_outcome = outcome;
    return true;
}

std::vector<std::uint8_t> encode_gameplay_request_packet(
    const KernelGameplayRequest& request,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kGameplayRequestPayloadSize);
    payload.write_u32(request.requester_peer);
    payload.write_u64(request.request_id);
    payload.write_u32(request.instigator_net_id);
    payload.write_u8(request.domain_action);
    payload.write_u8(request.flags);
    payload.write_u16(0u);
    payload.write_u64(request.selected_item_instance_id);
    payload.write_u32(request.target_net_id);
    payload.write_u32(request.requested_quantity);
    payload.write_float(request.placement_position.x);
    payload.write_float(request.placement_position.y);
    payload.write_float(request.placement_position.z);
    payload.write_float(request.throw_direction.x);
    payload.write_float(request.throw_direction.y);
    payload.write_float(request.throw_direction.z);
    return protocol_internal::wrap_packet(
        MessageType::kGameplayRequest, payload.bytes(), sequence);
}

bool decode_gameplay_request_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelGameplayRequest* out_request) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_request == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kGameplayRequest, &payload, &payload_size) ||
        payload_size != kGameplayRequestPayloadSize) {
        return false;
    }
    KernelGameplayRequest request{};
    request.struct_size = sizeof(request);
    std::uint16_t reserved1 = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&request.requester_peer) ||
        !reader.read_u64(&request.request_id) ||
        !reader.read_u32(&request.instigator_net_id) ||
        !reader.read_u8(&request.domain_action) ||
        !reader.read_u8(&request.flags) ||
        !reader.read_u16(&reserved1) ||
        !reader.read_u64(&request.selected_item_instance_id) ||
        !reader.read_u32(&request.target_net_id) ||
        !reader.read_u32(&request.requested_quantity) ||
        !reader.read_float(&request.placement_position.x) ||
        !reader.read_float(&request.placement_position.y) ||
        !reader.read_float(&request.placement_position.z) ||
        !reader.read_float(&request.throw_direction.x) ||
        !reader.read_float(&request.throw_direction.y) ||
        !reader.read_float(&request.throw_direction.z) ||
        (request.flags & ~KERNEL_GAMEPLAY_REQUEST_FLAG_AIMED_PICKUP) != 0u ||
        reserved1 != 0u || !reader.done()) {
        return false;
    }
    *out_request = request;
    return true;
}

std::vector<std::uint8_t> encode_gameplay_request_outcome_packet(
    const KernelGameplayRequestOutcome& outcome,
    std::uint32_t sequence) {
    protocol_internal::PacketWriter payload;
    payload.reserve(kGameplayRequestOutcomePayloadSize);
    payload.write_u32(outcome.requester_peer);
    payload.write_u64(outcome.request_id);
    payload.write_u8(outcome.status);
    payload.write_u8(outcome.graph_outcome);
    payload.write_u8(outcome.domain_action);
    payload.write_u8(outcome.rejection_reason);
    payload.write_u64(outcome.item_instance_id);
    payload.write_u32(outcome.prop_entity_id);
    payload.write_u32(outcome.committed_quantity);
    return protocol_internal::wrap_packet(
        MessageType::kGameplayRequestOutcome, payload.bytes(), sequence);
}

bool decode_gameplay_request_outcome_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelGameplayRequestOutcome* out_outcome) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_outcome == nullptr ||
        !protocol_internal::unwrap_packet(
            data,
            size,
            MessageType::kGameplayRequestOutcome,
            &payload,
            &payload_size) ||
        payload_size != kGameplayRequestOutcomePayloadSize) {
        return false;
    }
    KernelGameplayRequestOutcome outcome{};
    outcome.struct_size = sizeof(outcome);
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&outcome.requester_peer) ||
        !reader.read_u64(&outcome.request_id) ||
        !reader.read_u8(&outcome.status) ||
        !reader.read_u8(&outcome.graph_outcome) ||
        !reader.read_u8(&outcome.domain_action) ||
        !reader.read_u8(&outcome.rejection_reason) ||
        !reader.read_u64(&outcome.item_instance_id) ||
        !reader.read_u32(&outcome.prop_entity_id) ||
        !reader.read_u32(&outcome.committed_quantity) ||
        !reader.done()) {
        return false;
    }
    *out_outcome = outcome;
    return true;
}

std::vector<std::uint8_t> encode_inventory_delta_batch_packet(
    const InventoryDeltaBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.inventory_container_id == 0u || packet.first_revision == 0u ||
        packet.records.empty() || packet.records.size() > UINT16_MAX) {
        return {};
    }
    protocol_internal::PacketWriter payload;
    payload.write_u64(packet.inventory_container_id);
    payload.write_u64(packet.first_revision);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    for (const InventoryDeltaRecord& record : packet.records) {
        if (record.type > KernelInventoryDeltaType_Move ||
            record.changed_fields > kInventoryChangeAll ||
            ((record.type == KernelInventoryDeltaType_Add ||
              record.type == KernelInventoryDeltaType_Update) &&
             !valid_wire_item(record.item))) {
            return {};
        }
        payload.write_u8(static_cast<std::uint8_t>(record.type));
        payload.write_u16(record.slot);
        payload.write_u16(record.previous_slot);
        payload.write_u16(record.changed_fields);
        if (record.type == KernelInventoryDeltaType_Add) {
            write_wire_item(&payload, record.item, true, kInventoryChangeAll);
        } else if (record.type == KernelInventoryDeltaType_Update) {
            write_wire_item(
                &payload, record.item, false, record.changed_fields);
        } else {
            payload.write_u64(record.item.item_instance_id);
        }
    }
    if (payload.bytes().size() > kMaxInventoryPacketPayloadSize) return {};
    return protocol_internal::wrap_packet(
        MessageType::kInventoryDeltaBatch, payload.bytes(), sequence);
}

bool decode_inventory_delta_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventoryDeltaBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr || payload_size > kMaxInventoryPacketPayloadSize ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kInventoryDeltaBatch, &payload, &payload_size) ||
        payload_size < 18u || payload_size > kMaxInventoryPacketPayloadSize) {
        return false;
    }
    InventoryDeltaBatchPacket packet;
    std::uint16_t count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u64(&packet.inventory_container_id) ||
        !reader.read_u64(&packet.first_revision) || !reader.read_u16(&count) ||
        packet.inventory_container_id == 0u || packet.first_revision == 0u ||
        count == 0u) {
        return false;
    }
    packet.records.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        InventoryDeltaRecord record;
        std::uint8_t type = 0;
        if (!reader.read_u8(&type) || !reader.read_u16(&record.slot) ||
            !reader.read_u16(&record.previous_slot) ||
            !reader.read_u16(&record.changed_fields) ||
            type > KernelInventoryDeltaType_Move ||
            record.changed_fields > kInventoryChangeAll) {
            return false;
        }
        record.type = static_cast<KernelInventoryDeltaType>(type);
        if (record.type == KernelInventoryDeltaType_Add) {
            if (!read_wire_item(
                    &reader, &record.item, true, kInventoryChangeAll) ||
                record.item.item_template_id == 0u || record.item.quantity == 0u) {
                return false;
            }
        } else if (record.type == KernelInventoryDeltaType_Update) {
            if (!read_wire_item(
                    &reader, &record.item, false, record.changed_fields)) {
                return false;
            }
        } else if (!reader.read_u64(&record.item.item_instance_id) ||
                   record.item.item_instance_id == 0u) {
            return false;
        }
        packet.records.push_back(std::move(record));
    }
    if (!reader.done()) return false;
    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_inventory_snapshot_request_packet(
    const InventorySnapshotRequestPacket& packet,
    std::uint32_t sequence) {
    if (packet.inventory_container_id == 0u) return {};
    protocol_internal::PacketWriter payload;
    payload.write_u64(packet.inventory_container_id);
    payload.write_u64(packet.client_revision);
    return protocol_internal::wrap_packet(
        MessageType::kInventorySnapshotRequest, payload.bytes(), sequence);
}

bool decode_inventory_snapshot_request_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventorySnapshotRequestPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    InventorySnapshotRequestPacket packet;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kInventorySnapshotRequest,
            &payload, &payload_size) ||
        payload_size != kInventorySnapshotRequestPayloadSize) {
        return false;
    }
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u64(&packet.inventory_container_id) ||
        !reader.read_u64(&packet.client_revision) ||
        packet.inventory_container_id == 0u || !reader.done()) {
        return false;
    }
    *out_packet = packet;
    return true;
}

std::vector<std::uint8_t> encode_inventory_container_closed_packet(
    const InventoryContainerClosedPacket& packet,
    std::uint32_t sequence) {
    if (packet.inventory_container_id == 0u) return {};
    protocol_internal::PacketWriter payload;
    payload.write_u64(packet.inventory_container_id);
    return protocol_internal::wrap_packet(
        MessageType::kInventoryContainerClosed, payload.bytes(), sequence);
}

bool decode_inventory_container_closed_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventoryContainerClosedPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    InventoryContainerClosedPacket packet;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kInventoryContainerClosed,
            &payload, &payload_size) ||
        payload_size != kInventoryContainerClosedPayloadSize) {
        return false;
    }
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u64(&packet.inventory_container_id) ||
        packet.inventory_container_id == 0u || !reader.done()) {
        return false;
    }
    *out_packet = packet;
    return true;
}

std::vector<std::uint8_t> encode_inventory_snapshot_page_packet(
    const InventorySnapshotPagePacket& packet,
    std::uint32_t sequence) {
    if (packet.inventory_container_id == 0u || packet.owner_entity_id == 0u ||
        packet.slot_capacity == 0u || packet.page_count == 0u ||
        packet.page_index >= packet.page_count || packet.entries.size() > UINT16_MAX) {
        return {};
    }
    protocol_internal::PacketWriter payload;
    payload.write_u64(packet.inventory_container_id);
    payload.write_u32(packet.owner_entity_id);
    payload.write_u64(packet.revision);
    payload.write_u32(packet.slot_capacity);
    payload.write_u16(packet.page_index);
    payload.write_u16(packet.page_count);
    payload.write_u8(packet.container_kind);
    payload.write_u16(static_cast<std::uint16_t>(packet.entries.size()));
    for (const InventorySnapshotEntry& entry : packet.entries) {
        if (entry.slot >= packet.slot_capacity || !valid_wire_item(entry.item)) {
            return {};
        }
        payload.write_u16(entry.slot);
        write_wire_item(&payload, entry.item, true, kInventoryChangeAll);
    }
    if (payload.bytes().size() > kMaxInventoryPacketPayloadSize) return {};
    return protocol_internal::wrap_packet(
        MessageType::kInventorySnapshotPage, payload.bytes(), sequence);
}

bool decode_inventory_snapshot_page_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventorySnapshotPagePacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kInventorySnapshotPage,
            &payload, &payload_size) ||
        payload_size < 31u || payload_size > kMaxInventoryPacketPayloadSize) {
        return false;
    }
    InventorySnapshotPagePacket packet;
    std::uint16_t count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u64(&packet.inventory_container_id) ||
        !reader.read_u32(&packet.owner_entity_id) ||
        !reader.read_u64(&packet.revision) ||
        !reader.read_u32(&packet.slot_capacity) ||
        !reader.read_u16(&packet.page_index) ||
        !reader.read_u16(&packet.page_count) ||
        !reader.read_u8(&packet.container_kind) || !reader.read_u16(&count) ||
        packet.container_kind > KernelInventoryContainerKind_Stock ||
        packet.inventory_container_id == 0u || packet.owner_entity_id == 0u ||
        packet.slot_capacity == 0u || packet.page_count == 0u ||
        packet.page_index >= packet.page_count) {
        return false;
    }
    packet.entries.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        InventorySnapshotEntry entry;
        if (!reader.read_u16(&entry.slot) || entry.slot >= packet.slot_capacity ||
            !read_wire_item(&reader, &entry.item, true, kInventoryChangeAll) ||
            entry.item.item_template_id == 0u || entry.item.quantity == 0u) {
            return false;
        }
        packet.entries.push_back(std::move(entry));
    }
    if (!reader.done()) return false;
    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_locomotion_step_batch_packet(
    const LocomotionStepBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.records.empty() || packet.records.size() > UINT16_MAX) return {};
    protocol_internal::PacketWriter payload;
    payload.write_u32(packet.server_tick);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    for (const LocomotionStepRecord& record : packet.records) {
        if (record.net_id == 0u ||
            record.leg_index >= KERNEL_MAX_SKELETON_LEGS ||
            !std::isfinite(record.landing_target_world.x) ||
            !std::isfinite(record.landing_target_world.y) ||
            !std::isfinite(record.landing_target_world.z)) {
            return {};
        }
        payload.write_u32(record.net_id);
        payload.write_u8(record.leg_index);
        payload.write_u8(record.start_tick_delta);
        payload.write_float(record.landing_target_world.x);
        payload.write_float(record.landing_target_world.y);
        payload.write_float(record.landing_target_world.z);
    }
    return protocol_internal::wrap_packet(
        MessageType::kLocomotionStepBatch, payload.bytes(), sequence);
}

bool decode_locomotion_step_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    LocomotionStepBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kLocomotionStepBatch,
            &payload, &payload_size) || payload_size < 6u) {
        return false;
    }
    LocomotionStepBatchPacket packet;
    std::uint16_t count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) || !reader.read_u16(&count) ||
        count == 0u) {
        return false;
    }
    packet.records.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        LocomotionStepRecord record;
        if (!reader.read_u32(&record.net_id) ||
            !reader.read_u8(&record.leg_index) ||
            !reader.read_u8(&record.start_tick_delta) ||
            !reader.read_float(&record.landing_target_world.x) ||
            !reader.read_float(&record.landing_target_world.y) ||
            !reader.read_float(&record.landing_target_world.z) ||
            record.net_id == 0u ||
            record.leg_index >= KERNEL_MAX_SKELETON_LEGS ||
            !std::isfinite(record.landing_target_world.x) ||
            !std::isfinite(record.landing_target_world.y) ||
            !std::isfinite(record.landing_target_world.z)) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) return false;
    *out_packet = std::move(packet);
    return true;
}

std::vector<std::uint8_t> encode_prop_state_change_batch_packet(
    const PropStateChangeBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.records.empty() || packet.records.size() > UINT16_MAX) return {};
    protocol_internal::PacketWriter payload;
    payload.write_u32(packet.server_tick);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    for (const PropStateChangeRecord& record : packet.records) {
        if (record.net_id == 0u || record.changed_fields == 0u ||
            (record.changed_fields & ~(kPropStateChangeMode |
                kPropStateChangeTransform | kPropStateChangeVelocity |
                kPropStateChangeHealth)) != 0u ||
            ((record.changed_fields & kPropStateChangeHealth) != 0u &&
             (record.max_hp == 0u || record.hp > record.max_hp))) {
            return {};
        }
        payload.write_u32(record.net_id);
        payload.write_u8(record.changed_fields);
        if ((record.changed_fields & kPropStateChangeMode) != 0u) {
            payload.write_u8(static_cast<std::uint8_t>(record.world_mode));
            payload.write_u32(record.carrier_entity_id);
        }
        if ((record.changed_fields & kPropStateChangeTransform) != 0u) {
            payload.write_float(record.position.x);
            payload.write_float(record.position.y);
            payload.write_float(record.position.z);
            payload.write_float(record.rotation.x);
            payload.write_float(record.rotation.y);
            payload.write_float(record.rotation.z);
            payload.write_float(record.rotation.w);
        }
        if ((record.changed_fields & kPropStateChangeVelocity) != 0u) {
            payload.write_float(record.velocity.x);
            payload.write_float(record.velocity.y);
            payload.write_float(record.velocity.z);
        }
        if ((record.changed_fields & kPropStateChangeHealth) != 0u) {
            payload.write_u16(record.hp);
            payload.write_u16(record.max_hp);
        }
    }
    return protocol_internal::wrap_packet(
        MessageType::kPropStateChangeBatch, payload.bytes(), sequence);
}

bool decode_prop_state_change_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    PropStateChangeBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kPropStateChangeBatch,
            &payload, &payload_size) || payload_size < 6u) {
        return false;
    }
    PropStateChangeBatchPacket packet;
    std::uint16_t count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) || !reader.read_u16(&count) ||
        count == 0u) {
        return false;
    }
    packet.records.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        PropStateChangeRecord record;
        if (!reader.read_u32(&record.net_id) ||
            !reader.read_u8(&record.changed_fields) || record.net_id == 0u ||
            record.changed_fields == 0u ||
            (record.changed_fields & ~(kPropStateChangeMode |
                kPropStateChangeTransform | kPropStateChangeVelocity |
                kPropStateChangeHealth)) != 0u) {
            return false;
        }
        if ((record.changed_fields & kPropStateChangeMode) != 0u) {
            std::uint8_t mode = 0;
            if (!reader.read_u8(&mode) ||
                !reader.read_u32(&record.carrier_entity_id) ||
                mode > KernelWorldItemMode_InFlight) {
                return false;
            }
            record.world_mode = static_cast<KernelWorldItemMode>(mode);
        }
        if ((record.changed_fields & kPropStateChangeTransform) != 0u &&
            (!reader.read_float(&record.position.x) ||
             !reader.read_float(&record.position.y) ||
             !reader.read_float(&record.position.z) ||
             !reader.read_float(&record.rotation.x) ||
             !reader.read_float(&record.rotation.y) ||
             !reader.read_float(&record.rotation.z) ||
             !reader.read_float(&record.rotation.w))) {
            return false;
        }
        if ((record.changed_fields & kPropStateChangeVelocity) != 0u &&
            (!reader.read_float(&record.velocity.x) ||
             !reader.read_float(&record.velocity.y) ||
             !reader.read_float(&record.velocity.z))) {
            return false;
        }
        if ((record.changed_fields & kPropStateChangeHealth) != 0u &&
            (!reader.read_u16(&record.hp) ||
             !reader.read_u16(&record.max_hp) ||
             record.max_hp == 0u || record.hp > record.max_hp)) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) return false;
    *out_packet = std::move(packet);
    return true;
}

namespace {

bool finite_vec3(const glm::vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
        std::isfinite(value.z);
}

bool valid_actor_impulse_record(const ActorImpulseRecord& record) {
    return record.net_id != 0u && record.lockout_ticks != 0u &&
        finite_vec3(record.position) && finite_vec3(record.velocity) &&
        std::isfinite(record.gravity_y) && std::isfinite(record.floor_y) &&
        (record.flags &
         ~(kActorImpulseFlagLeap | kActorImpulseFlagTimedFall)) == 0u &&
        ((record.flags & kActorImpulseFlagTimedFall) == 0u ||
         ((record.flags & kActorImpulseFlagLeap) != 0u &&
          std::isfinite(record.fall_gravity_y) && record.fall_ticks != 0u &&
          record.fall_ticks < record.lockout_ticks));
}

}  // namespace

std::vector<std::uint8_t> encode_actor_impulse_batch_packet(
    const ActorImpulseBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.records.empty() || packet.records.size() > UINT16_MAX) return {};
    protocol_internal::PacketWriter payload;
    payload.write_u32(packet.server_tick);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    for (const ActorImpulseRecord& record : packet.records) {
        if (!valid_actor_impulse_record(record)) return {};
        payload.write_u32(record.net_id);
        payload.write_vec3(record.position);
        payload.write_vec3(record.velocity);
        payload.write_float(record.gravity_y);
        payload.write_float(record.floor_y);
        payload.write_u16(record.lockout_ticks);
        payload.write_u8(record.flags);
        if ((record.flags & kActorImpulseFlagTimedFall) != 0u) {
            payload.write_float(record.fall_gravity_y);
            payload.write_u16(record.fall_ticks);
        }
    }
    return protocol_internal::wrap_packet(
        MessageType::kActorImpulseBatch, payload.bytes(), sequence);
}

bool decode_actor_impulse_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    ActorImpulseBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kActorImpulseBatch,
            &payload, &payload_size) || payload_size < 6u) {
        return false;
    }
    ActorImpulseBatchPacket packet;
    std::uint16_t count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) || !reader.read_u16(&count) ||
        count == 0u) {
        return false;
    }
    packet.records.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        ActorImpulseRecord record;
        if (!reader.read_u32(&record.net_id) ||
            !reader.read_vec3(&record.position) ||
            !reader.read_vec3(&record.velocity) ||
            !reader.read_float(&record.gravity_y) ||
            !reader.read_float(&record.floor_y) ||
            !reader.read_u16(&record.lockout_ticks) ||
            !reader.read_u8(&record.flags) ||
            ((record.flags & kActorImpulseFlagTimedFall) != 0u &&
             (!reader.read_float(&record.fall_gravity_y) ||
              !reader.read_u16(&record.fall_ticks))) ||
            !valid_actor_impulse_record(record)) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) return false;
    *out_packet = std::move(packet);
    return true;
}


std::vector<std::uint8_t> encode_actor_teleport_batch_packet(
    const ActorTeleportBatchPacket& packet,
    std::uint32_t sequence) {
    if (packet.records.empty() || packet.records.size() > UINT16_MAX) return {};
    protocol_internal::PacketWriter payload;
    payload.write_u32(packet.server_tick);
    payload.write_u16(static_cast<std::uint16_t>(packet.records.size()));
    for (const ActorTeleportRecord& record : packet.records) {
        // A portal template of zero is a blink (packet schema 35): the decoder
        // takes it, and refusing it here failed every blink's send.
        if (record.net_id == 0u) return {};
        payload.write_u32(record.net_id);
        payload.write_u32(record.portal_entity_template_id);
        payload.write_u32(record.portal_net_id);
    }
    return protocol_internal::wrap_packet(
        MessageType::kActorTeleportBatch, payload.bytes(), sequence);
}

bool decode_actor_teleport_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    ActorTeleportBatchPacket* out_packet) {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
    if (out_packet == nullptr ||
        !protocol_internal::unwrap_packet(
            data, size, MessageType::kActorTeleportBatch,
            &payload, &payload_size) || payload_size < 6u) {
        return false;
    }
    ActorTeleportBatchPacket packet;
    std::uint16_t count = 0;
    protocol_internal::PacketReader reader(payload, payload_size);
    if (!reader.read_u32(&packet.server_tick) || !reader.read_u16(&count) ||
        count == 0u) {
        return false;
    }
    packet.records.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        ActorTeleportRecord record;
        if (!reader.read_u32(&record.net_id) ||
            !reader.read_u32(&record.portal_entity_template_id) ||
            !reader.read_u32(&record.portal_net_id) ||
            record.net_id == 0u) {
            return false;
        }
        packet.records.push_back(record);
    }
    if (!reader.done()) return false;
    *out_packet = std::move(packet);
    return true;
}

}  // namespace network_example
