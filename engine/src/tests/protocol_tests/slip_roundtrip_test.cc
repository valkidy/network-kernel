// Snapshot schema 35 (docs/SLIP_SPRINT_STAMINA_PLAN.md P2):
//
//   - an own player's slip state -- meter, locked, slide velocity, distance
//     left, tick ceiling, recover-until tick and recover length -- survives
//     the wire, costs its 27 bytes only when sent, and an agent carrying one
//     is written as a full actor record;
//   - a locked byte the encoder never writes is refused;
//   - the compact agent record carries visual flags 16-31 (SPRINTING,
//     SLIPPING) in its high-flags field, which costs 2 bytes only while one
//     of them is set; the estimate agrees.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <glm/glm.hpp>

#include "protocol/public/network_packets.h"
#include "protocol/public/packet_header.h"
#include "sync/public/snapshot.h"
#include "world/public/components.h"

namespace {

namespace ne = network_example;

void require_impl(bool condition, const char* expression, int line) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}
#define require(condition) require_impl((condition), #condition, __LINE__)

ne::EntitySnapshot actor(ne::ActorType type, bool with_slip) {
    ne::EntitySnapshot entity;
    entity.net_id = type == ne::ActorType::kPlayer ? 7u : 9u;
    entity.type = ne::EntityType::kActor;
    entity.actor_type = type;
    entity.owner_peer = type == ne::ActorType::kPlayer ? 1u : 0u;
    entity.position = glm::vec3{1.0f, 3.0f, 2.0f};
    entity.flags = ne::kVisualFlagGrounded;
    if (with_slip) {
        entity.has_slip = true;
        entity.slip_meter_meters = 1.25f;
        entity.slip_locked = true;
        entity.slip_velocity = glm::vec3{-3.5f, 0.0f, 2.25f};
        entity.slip_remaining_meters = 2.75f;
        entity.slip_until_tick = 180u;
        entity.slip_recover_until_tick = 171u;
        entity.slip_recover_ticks = 15u;
        entity.slip_slide_start_tick = 150u;
        entity.slip_slide_ticks = 30u;
        entity.slip_immune_ticks = 30u;
        entity.slip_immune_until_tick = 201u;
        entity.slip_phase = 2u;
    }
    return entity;
}

ne::WorldSnapshot snapshot_of(const ne::EntitySnapshot& entity) {
    ne::WorldSnapshot snapshot;
    snapshot.header.server_tick = 120;
    snapshot.entities.push_back(entity);
    return snapshot;
}

bool decodes(const ne::EntitySnapshot& entity, ne::EntitySnapshot* out) {
    const std::vector<std::uint8_t> packet =
        ne::encode_snapshot_packet(snapshot_of(entity), 1);
    ne::WorldSnapshot decoded;
    if (!ne::decode_snapshot_packet(packet.data(), packet.size(), &decoded) ||
        decoded.entities.size() != 1u) {
        return false;
    }
    *out = decoded.entities[0];
    return true;
}

std::size_t encoded_size(const ne::EntitySnapshot& entity) {
    return ne::encode_snapshot_packet(snapshot_of(entity), 1).size();
}

void reseal(std::vector<std::uint8_t>* bytes) {
    const std::uint32_t crc = ne::compute_payload_crc(
        bytes->data() + ne::kPacketHeaderSize, bytes->size() - ne::kPacketHeaderSize);
    for (std::size_t index = 0; index < 4u; ++index) {
        (*bytes)[ne::kPacketHeaderSize - 4u + index] =
            static_cast<std::uint8_t>(crc >> (8u * index));
    }
}

}  // namespace

int main() {
    // The slip block, on a player and on an agent (which it makes a full
    // record: the compact agent record has no room for it, so an agent that
    // decodes with it was written as one).
    for (const auto type : {ne::ActorType::kPlayer, ne::ActorType::kAgent}) {
        ne::EntitySnapshot with;
        require(decodes(actor(type, true), &with));
        require(with.has_slip);
        require(with.actor_type == type);
        require(with.slip_meter_meters == 1.25f);
        require(with.slip_locked);
        require(with.slip_velocity == glm::vec3(-3.5f, 0.0f, 2.25f));
        require(with.slip_remaining_meters == 2.75f);
        require(with.slip_until_tick == 180u);
        require(with.slip_recover_until_tick == 171u);
        require(with.slip_recover_ticks == 15u);
        require(with.slip_slide_start_tick == 150u);
        require(with.slip_slide_ticks == 30u);
        require(with.slip_immune_ticks == 30u);
        require(with.slip_immune_until_tick == 201u);
        require(with.slip_phase == 2u);

        ne::EntitySnapshot without;
        require(decodes(actor(type, false), &without));
        require(!without.has_slip);
    }
    {
        const auto with = actor(ne::ActorType::kPlayer, true);
        const auto without = actor(ne::ActorType::kPlayer, false);
        require(encoded_size(with) == encoded_size(without) + 40u);
        require(ne::estimate_snapshot_entity_size(with) ==
                ne::estimate_snapshot_entity_size(without) + 40u);
    }

    // A locked byte other than 0 or 1 is refused. Found as the one payload
    // byte a locked and an unlocked encoding differ in; the header crc is
    // re-sealed after each edit so only the value is under test.
    {
        const auto locked = actor(ne::ActorType::kPlayer, true);
        auto unlocked = locked;
        unlocked.slip_locked = false;
        const std::vector<std::uint8_t> locked_packet =
            ne::encode_snapshot_packet(snapshot_of(locked), 1);
        std::vector<std::uint8_t> packet =
            ne::encode_snapshot_packet(snapshot_of(unlocked), 1);
        require(packet.size() == locked_packet.size());
        std::size_t differing = 0;
        std::size_t at = 0;
        for (std::size_t index = ne::kPacketHeaderSize; index < packet.size(); ++index) {
            if (packet[index] != locked_packet[index]) {
                ++differing;
                at = index;
            }
        }
        require(differing == 1u);
        require(packet[at] == 0u && locked_packet[at] == 1u);
        // Control: the re-seal reproduces the encoder's crc, and 0 -> 1 is
        // the locked encoding exactly.
        std::vector<std::uint8_t> resealed = packet;
        reseal(&resealed);
        require(resealed == packet);
        packet[at] = 1u;
        reseal(&packet);
        require(packet == locked_packet);
        ne::WorldSnapshot control;
        require(ne::decode_snapshot_packet(packet.data(), packet.size(), &control));
        packet[at] = 2u;
        reseal(&packet);
        ne::WorldSnapshot ignored;
        require(!ne::decode_snapshot_packet(packet.data(), packet.size(), &ignored));
    }

    // A phase past kDown (3) is refused, found the same way.
    {
        auto down = actor(ne::ActorType::kPlayer, true);
        down.slip_phase = 3u;
        const auto sliding = actor(ne::ActorType::kPlayer, true);
        const std::vector<std::uint8_t> down_packet =
            ne::encode_snapshot_packet(snapshot_of(down), 1);
        std::vector<std::uint8_t> packet =
            ne::encode_snapshot_packet(snapshot_of(sliding), 1);
        std::size_t differing = 0;
        std::size_t at = 0;
        for (std::size_t index = ne::kPacketHeaderSize; index < packet.size(); ++index) {
            if (packet[index] != down_packet[index]) {
                ++differing;
                at = index;
            }
        }
        require(differing == 1u);
        require(packet[at] == 2u && down_packet[at] == 3u);
        packet[at] = 4u;
        reseal(&packet);
        ne::WorldSnapshot ignored;
        require(!ne::decode_snapshot_packet(packet.data(), packet.size(), &ignored));
    }

    // The agent high-flags field.
    {
        const auto plain = actor(ne::ActorType::kAgent, false);
        auto slipping = plain;
        slipping.flags |= ne::kVisualFlagSlipping;
        auto sprinting = plain;
        sprinting.flags |= ne::kVisualFlagSprinting;
        auto both = plain;
        both.flags |= ne::kVisualFlagSprinting | ne::kVisualFlagSlipping;
        for (const auto& entity : {plain, slipping, sprinting, both}) {
            ne::EntitySnapshot decoded;
            require(decodes(entity, &decoded));
            require(decoded.actor_type == ne::ActorType::kAgent);
            require(decoded.flags == entity.flags);
        }
        // Two bytes while a high flag is set, none otherwise -- which also
        // says these went out as compact agent records, a full record being
        // far larger and its flags a u32 at no extra cost; the estimate
        // agrees.
        require(encoded_size(slipping) == encoded_size(plain) + 2u);
        require(encoded_size(both) == encoded_size(plain) + 2u);
        require(ne::estimate_snapshot_entity_size(slipping) ==
                ne::estimate_snapshot_entity_size(plain) + 2u);
    }

    std::printf("slip_roundtrip_test: PASS\n");
    return 0;
}
