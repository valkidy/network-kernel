// Snapshot schema 34: an own player's sprint stamina -- its value and whether
// it ran dry -- survives the wire, and costs its 3 bytes only when sent. An
// agent carrying one is written as a full actor record. The SPRINTING flag
// (0x10000) survives a full actor record, and since schema 35 a compact agent
// record too (its high-flags field; slip_roundtrip_test covers that field).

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

ne::EntitySnapshot actor(ne::ActorType type, bool with_stamina) {
    ne::EntitySnapshot entity;
    entity.net_id = type == ne::ActorType::kPlayer ? 7u : 9u;
    entity.type = ne::EntityType::kActor;
    entity.actor_type = type;
    entity.owner_peer = type == ne::ActorType::kPlayer ? 1u : 0u;
    entity.position = glm::vec3{1.0f, 3.0f, 2.0f};
    entity.has_stamina = with_stamina;
    entity.stamina = with_stamina ? 517u : 0u;
    entity.stamina_exhausted = with_stamina;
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

}  // namespace

int main() {
    for (const auto type : {ne::ActorType::kPlayer, ne::ActorType::kAgent}) {
        ne::EntitySnapshot with;
        require(decodes(actor(type, true), &with));
        require(with.has_stamina);
        require(with.stamina == 517u);
        require(with.stamina_exhausted);
        require(with.actor_type == type);

        ne::EntitySnapshot without;
        require(decodes(actor(type, false), &without));
        require(!without.has_stamina);
    }

    // Three bytes when sent, none otherwise; the estimate agrees.
    const auto with = actor(ne::ActorType::kPlayer, true);
    const auto without = actor(ne::ActorType::kPlayer, false);
    require(ne::encode_snapshot_packet(snapshot_of(with), 1).size() ==
            ne::encode_snapshot_packet(snapshot_of(without), 1).size() + 3u);
    require(ne::estimate_snapshot_entity_size(with) ==
            ne::estimate_snapshot_entity_size(without) + 3u);

    // The flag: kept on a player's full record and on a compact agent's.
    ne::EntitySnapshot sprinting_player = without;
    sprinting_player.flags = ne::kVisualFlagSprinting | ne::kVisualFlagGrounded;
    ne::EntitySnapshot decoded;
    require(decodes(sprinting_player, &decoded));
    require((decoded.flags & ne::kVisualFlagSprinting) != 0u);
    ne::EntitySnapshot sprinting_agent = actor(ne::ActorType::kAgent, false);
    sprinting_agent.flags = ne::kVisualFlagSprinting | ne::kVisualFlagGrounded;
    require(decodes(sprinting_agent, &decoded));
    require((decoded.flags & ne::kVisualFlagSprinting) != 0u);
    require((decoded.flags & ne::kVisualFlagGrounded) != 0u);

    // An exhausted byte the encoder never writes is refused. The byte is the
    // one payload place an exhausted and a not-exhausted encoding differ (the
    // header's payload_crc, the last 4 of its 28 bytes, differs too, and is
    // re-sealed after each edit so only the value is under test).
    ne::EntitySnapshot rested = with;
    rested.stamina_exhausted = false;
    const std::vector<std::uint8_t> tired_packet =
        ne::encode_snapshot_packet(snapshot_of(with), 1);
    std::vector<std::uint8_t> packet = ne::encode_snapshot_packet(snapshot_of(rested), 1);
    require(packet.size() == tired_packet.size());
    std::size_t differing = 0;
    std::size_t at = 0;
    for (std::size_t index = ne::kPacketHeaderSize; index < packet.size(); ++index) {
        if (packet[index] != tired_packet[index]) {
            ++differing;
            at = index;
        }
    }
    require(differing == 1u);
    require(packet[at] == 0u && tired_packet[at] == 1u);
    const auto reseal = [](std::vector<std::uint8_t>* bytes) {
        const std::uint32_t crc = ne::compute_payload_crc(
            bytes->data() + ne::kPacketHeaderSize,
            bytes->size() - ne::kPacketHeaderSize);
        for (std::size_t index = 0; index < 4u; ++index) {
            (*bytes)[ne::kPacketHeaderSize - 4u + index] =
                static_cast<std::uint8_t>(crc >> (8u * index));
        }
    };
    // Control: the re-seal reproduces the encoder's own crc, and an edit the
    // encoder could have made (0 -> 1) decodes.
    std::vector<std::uint8_t> resealed = packet;
    reseal(&resealed);
    require(resealed == packet);
    packet[at] = 1u;
    reseal(&packet);
    require(packet == tired_packet);
    ne::WorldSnapshot control;
    require(ne::decode_snapshot_packet(packet.data(), packet.size(), &control));
    require(control.entities.size() == 1u && control.entities[0].stamina_exhausted);
    packet[at] = 2u;
    reseal(&packet);
    ne::WorldSnapshot ignored;
    require(!ne::decode_snapshot_packet(packet.data(), packet.size(), &ignored));

    std::printf("stamina_roundtrip_test: PASS\n");
    return 0;
}
