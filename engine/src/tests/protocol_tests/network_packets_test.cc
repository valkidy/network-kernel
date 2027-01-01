#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include "protocol/public/network_packets.h"

namespace {

bool nearly_equal(float lhs, float rhs) {
    const float diff = lhs > rhs ? lhs - rhs : rhs - lhs;
    return diff < 0.0001f;
}

}  // namespace

namespace {

// assert() is compiled out under -c opt, which is how this suite is normally
// run, so anything that must actually gate uses this instead.
void require_impl(bool condition, const char* expression, int line) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}

#define require(condition) require_impl((condition), #condition, __LINE__)

// build_snapshot_send_set fills its byte budget using
// estimate_snapshot_entity_size, so an estimator that disagrees with the
// encoder either leaves budget unspent or overruns the packet -- and neither
// failure is visible from the outside. main() covers this too, but with
// assert(), and below an abort that stops the run before reaching it.
//
// Stated as encoder-estimator parity rather than as literal byte counts, so
// that it keeps gating across a record layout change instead of having to be
// rewritten by whoever makes one.
void the_estimator_agrees_with_the_encoder() {
    const auto agrees = [](const network_example::EntitySnapshot& entity) {
        network_example::WorldSnapshot snapshot;
        snapshot.entities.push_back(entity);
        const std::size_t encoded =
            network_example::encode_snapshot_packet(snapshot, 1).size();
        const std::size_t estimated =
            network_example::estimate_snapshot_base_packet_size() +
            network_example::estimate_snapshot_entity_size(entity);
        if (encoded != estimated) {
            std::fprintf(
                stderr,
                "  net_id=%u encoded=%zu estimated=%zu\n",
                entity.net_id,
                encoded,
                estimated);
        }
        return encoded == estimated;
    };

    network_example::EntitySnapshot own_player;
    own_player.net_id = 1;
    own_player.type = network_example::EntityType::kActor;
    own_player.actor_type = network_example::ActorType::kPlayer;
    own_player.owner_peer = 2;
    own_player.hp = 90;
    own_player.max_hp = 100;
    own_player.has_authoritative_movement_state = true;
    own_player.action_template_id = 1001;
    own_player.action_phase = KernelActionPhase_Active;
    require(agrees(own_player));

    network_example::EntitySnapshot idle_player = own_player;
    idle_player.has_authoritative_movement_state = false;
    idle_player.action_template_id = 0;
    idle_player.action_phase = KernelActionPhase_None;
    require(agrees(idle_player));

    network_example::EntitySnapshot armed_player = own_player;
    armed_player.has_owner_weapon_state = true;
    armed_player.active_weapon_slot = 2;
    armed_player.weapon_state_flags =
        network_example::kSnapshotWeaponStateFlagReloading;
    armed_player.active_weapon_ammo = 17;
    require(agrees(armed_player));

    network_example::EntitySnapshot thrown_player = armed_player;
    thrown_player.has_impulse_lockout = true;
    thrown_player.impulse_lockout_until_tick = 128;
    thrown_player.impulse_lockout_armed_tick = 100;
    require(agrees(thrown_player));

    network_example::EntitySnapshot agent;
    agent.net_id = 3;
    agent.type = network_example::EntityType::kActor;
    agent.actor_type = network_example::ActorType::kAgent;
    require(agrees(agent));

    network_example::EntitySnapshot acting_agent = agent;
    acting_agent.action_template_id = 1002;
    acting_agent.action_phase = KernelActionPhase_Active;
    require(agrees(acting_agent));

    network_example::EntitySnapshot compact_projectile;
    compact_projectile.net_id = 4;
    compact_projectile.type = network_example::EntityType::kProjectile;
    require(agrees(compact_projectile));

    network_example::EntitySnapshot hybrid_projectile = compact_projectile;
    hybrid_projectile.net_id = 5;
    hybrid_projectile.state_flags |=
        network_example::kSnapshotStateFlagProjectileHybridCorrection;
    require(agrees(hybrid_projectile));

    network_example::EntitySnapshot beam = compact_projectile;
    beam.net_id = 6;
    beam.state_flags |= network_example::kSnapshotStateFlagProjectileBeam;
    beam.beam_effective_length = 8.0f;
    require(agrees(beam));

    network_example::EntitySnapshot prop;
    prop.net_id = 7;
    prop.type = network_example::EntityType::kProp;
    prop.hp = 50;
    prop.max_hp = 100;
    require(agrees(prop));

    // The locomotion step channel budgets against this, and it is its own
    // packet rather than a snapshot section, so it needs the same parity.
    for (const std::size_t record_count : {std::size_t{1}, std::size_t{7},
                                           std::size_t{40}}) {
        network_example::LocomotionStepBatchPacket batch{};
        batch.server_tick = 900u;
        for (std::size_t index = 0; index < record_count; ++index) {
            batch.records.push_back(network_example::LocomotionStepRecord{
                static_cast<std::uint32_t>(100u + index),
                static_cast<std::uint8_t>(index % 4u),
                3u,
                glm::vec3{1.0f, 2.0f, 3.0f}});
        }
        require(
            network_example::encode_locomotion_step_batch_packet(batch, 1).size() ==
            network_example::estimate_locomotion_step_batch_size(record_count));
    }

    network_example::EntitySnapshot prop_without_health = prop;
    prop_without_health.state_flags |=
        network_example::kSnapshotStateFlagHpUnknown;
    require(agrees(prop_without_health));
}

// Sizes agreeing does not mean the decoder reads what the encoder wrote: two
// fields of the same width swapped between them keeps every size assertion
// happy. This checks the values back out, at the precision the wire actually
// promises.
void an_agent_record_survives_a_round_trip() {
    network_example::EntitySnapshot agent;
    agent.net_id = 4242;
    agent.type = network_example::EntityType::kActor;
    agent.actor_type = network_example::ActorType::kAgent;
    agent.position = glm::vec3{12.5f, 3.25f, -48.125f};
    agent.velocity = glm::vec3{2.5f, -0.75f, 1.25f};
    // Facing +Z, which is the axis a yaw of a quarter turn has to survive.
    agent.rotation = glm::angleAxis(
        -1.5707963267948966f, glm::vec3{0.0f, 1.0f, 0.0f});
    agent.aim_direction = glm::normalize(glm::vec3{0.6f, 0.3f, -0.7f});
    agent.state = 1;
    agent.flags = network_example::kVisualFlagMoving |
        network_example::kVisualFlagFiring;
    agent.action_template_id = 1002;
    agent.action_instance_id = 77;
    agent.action_start_tick = 900;
    agent.action_commit_count = 3;
    agent.action_phase = KernelActionPhase_Active;

    network_example::WorldSnapshot snapshot;
    // After the action started, as every snapshot is: the start tick travels
    // as its low 16 bits and is recovered against this one.
    snapshot.header.server_tick = 1000;
    snapshot.entities.push_back(agent);
    const std::vector<std::uint8_t> packet =
        network_example::encode_snapshot_packet(snapshot, 9);
    network_example::WorldSnapshot decoded;
    require(network_example::decode_snapshot_packet(
        packet.data(), packet.size(), &decoded));
    require(decoded.entities.size() == 1);
    const network_example::EntitySnapshot& out = decoded.entities[0];

    require(out.net_id == agent.net_id);
    require(out.type == network_example::EntityType::kActor);
    require(out.actor_type == network_example::ActorType::kAgent);
    // Alone in its section, the agent is the section's anchor, so its offset
    // is zero and the position comes back exactly. The quantised case is
    // compact_agent_positions_are_measured_from_an_anchor.
    require(out.position == agent.position);
    // Velocity is i16 at 1/256 m/s, so a step is under 4 mm/s.
    require(glm::length(out.velocity - agent.velocity) < 0.005f);
    // Facing is compared as the direction it means, not as the quaternion:
    // only the yaw of the original survives, which is the whole point.
    const glm::vec3 forward = out.rotation * glm::vec3{1.0f, 0.0f, 0.0f};
    const glm::vec3 expected_forward =
        agent.rotation * glm::vec3{1.0f, 0.0f, 0.0f};
    require(glm::length(forward - expected_forward) < 0.001f);
    // Aim pitch is a signed byte over a half turn, so ~0.7 degrees a step.
    require(glm::length(out.aim_direction - agent.aim_direction) < 0.02f);
    require(out.state == agent.state);
    require(out.flags == agent.flags);
    require(out.action_template_id == agent.action_template_id);
    require(out.action_instance_id == agent.action_instance_id);
    require(out.action_start_tick == agent.action_start_tick);
    require(out.action_commit_count == agent.action_commit_count);
    require(out.action_phase == agent.action_phase);

    // And the sizes this whole exercise is for.
    network_example::EntitySnapshot idle = agent;
    idle.action_template_id = 0;
    idle.action_instance_id = 0;
    idle.action_start_tick = 0;
    idle.action_commit_count = 0;
    idle.action_phase = KernelActionPhase_None;
    // net_id 4242 is a two-byte varint: 2 + 22, and 11 more for the timeline.
    require(network_example::estimate_snapshot_entity_size(idle) == 24u);
    require(network_example::estimate_snapshot_entity_size(agent) == 35u);
}

network_example::EntitySnapshot agent_at(network_example::NetId net_id, glm::vec3 position) {
    network_example::EntitySnapshot agent;
    agent.net_id = net_id;
    agent.type = network_example::EntityType::kActor;
    agent.actor_type = network_example::ActorType::kAgent;
    agent.position = position;
    return agent;
}

const network_example::EntitySnapshot* find_decoded(
    const network_example::WorldSnapshot& snapshot,
    network_example::NetId net_id) {
    for (const network_example::EntitySnapshot& entity : snapshot.entities) {
        if (entity.net_id == net_id) return &entity;
    }
    return nullptr;
}

network_example::WorldSnapshot round_trip(const network_example::WorldSnapshot& snapshot) {
    const std::vector<std::uint8_t> packet =
        network_example::encode_snapshot_packet(snapshot, 3);
    require(packet.size() == network_example::estimate_snapshot_packet_size(snapshot));
    network_example::WorldSnapshot decoded;
    require(network_example::decode_snapshot_packet(
        packet.data(), packet.size(), &decoded));
    require(decoded.entities.size() == snapshot.entities.size());
    return decoded;
}

// Several agents share one anchor, so each position is an i16 offset at
// 1/256 m: back within half a step on each axis, net ids of every varint width
// included.
void compact_agent_positions_are_measured_from_an_anchor() {
    network_example::WorldSnapshot snapshot;
    snapshot.header.server_tick = 300;
    snapshot.entities.push_back(agent_at(1, glm::vec3{-39.9f, 0.0f, 12.3456f}));
    snapshot.entities.push_back(agent_at(127, glm::vec3{0.001f, 2.5f, -37.777f}));
    snapshot.entities.push_back(agent_at(128, glm::vec3{38.2f, -1.25f, 0.5f}));
    snapshot.entities.push_back(agent_at(300000, glm::vec3{5.0f, 0.3f, 39.99f}));
    snapshot.entities.push_back(agent_at(0xFFFFFFFFu, glm::vec3{-10.0f, 1.0f, -10.0f}));
    const network_example::WorldSnapshot decoded = round_trip(snapshot);
    for (const network_example::EntitySnapshot& sent : snapshot.entities) {
        const network_example::EntitySnapshot* out = find_decoded(decoded, sent.net_id);
        require(out != nullptr);
        const glm::vec3 error = glm::abs(out->position - sent.position);
        require(std::max({error.x, error.y, error.z}) <= 0.5f / 256.0f + 1e-5f);
    }
    // One byte for ids under 128, three at 300000, five for the largest.
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[1]) == 23u);
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[2]) == 24u);
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[3]) == 25u);
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[4]) == 27u);
}

// Agents spread wider than the i16 range fall back to floats for the whole
// section; the positions survive exactly, at 6 B an agent over the estimate.
void a_section_too_wide_for_offsets_sends_floats() {
    network_example::WorldSnapshot snapshot;
    snapshot.entities.push_back(agent_at(10, glm::vec3{-200.125f, 0.0f, 0.0f}));
    snapshot.entities.push_back(agent_at(11, glm::vec3{200.5f, 0.0f, 0.0f}));
    const std::vector<std::uint8_t> packet =
        network_example::encode_snapshot_packet(snapshot, 3);
    require(packet.size() ==
            network_example::estimate_snapshot_packet_size(snapshot) + 2u * 6u);
    network_example::WorldSnapshot decoded;
    require(network_example::decode_snapshot_packet(
        packet.data(), packet.size(), &decoded));
    require(find_decoded(decoded, 10)->position == snapshot.entities[0].position);
    require(find_decoded(decoded, 11)->position == snapshot.entities[1].position);
}

// The narrow timeline takes what fits; what does not goes in the full form.
void an_agent_timeline_widens_only_when_it_must() {
    const auto acting = [](network_example::NetId net_id,
                           std::uint32_t template_id,
                           std::uint32_t start_tick,
                           std::uint32_t commit_count) {
        network_example::EntitySnapshot agent = agent_at(net_id, glm::vec3{0.0f});
        agent.action_template_id = template_id;
        agent.action_instance_id = 0xDEADBEEFu;
        agent.action_start_tick = start_tick;
        agent.action_commit_count = commit_count;
        agent.action_phase = KernelActionPhase_Recovery;
        return agent;
    };
    network_example::WorldSnapshot snapshot;
    // Past 65536, so the low 16 bits alone are ambiguous without the tick.
    snapshot.header.server_tick = 200000;
    snapshot.entities.push_back(acting(1, 1002, 199990, 3));         // narrow
    snapshot.entities.push_back(acting(2, 1002, 134465, 65535));     // narrow, both at the edge
    snapshot.entities.push_back(acting(3, 70000, 199990, 3));        // template too wide
    snapshot.entities.push_back(acting(4, 1002, 199990, 70000));     // commits too many
    const network_example::WorldSnapshot decoded = round_trip(snapshot);
    for (const network_example::EntitySnapshot& sent : snapshot.entities) {
        const network_example::EntitySnapshot* out = find_decoded(decoded, sent.net_id);
        require(out != nullptr);
        require(out->action_template_id == sent.action_template_id);
        require(out->action_instance_id == sent.action_instance_id);
        require(out->action_start_tick == sent.action_start_tick);
        require(out->action_commit_count == sent.action_commit_count);
        require(out->action_phase == sent.action_phase);
    }
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[0]) == 1u + 22u + 11u);
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[2]) == 1u + 22u + 20u);
    require(network_example::estimate_snapshot_entity_size(snapshot.entities[3]) == 1u + 22u + 20u);

    // A start tick the low bits cannot name -- more than 65535 ticks back, or
    // ahead of the snapshot -- is only known to the encoder, which widens it:
    // 9 B over the estimate, and still exact.
    network_example::WorldSnapshot stale;
    stale.header.server_tick = 200000;
    stale.entities.push_back(acting(5, 1002, 100, 3));
    stale.entities.push_back(acting(6, 1002, 200005, 3));
    const std::vector<std::uint8_t> packet =
        network_example::encode_snapshot_packet(stale, 3);
    require(packet.size() ==
            network_example::estimate_snapshot_packet_size(stale) + 2u * 9u);
    network_example::WorldSnapshot out;
    require(network_example::decode_snapshot_packet(packet.data(), packet.size(), &out));
    require(find_decoded(out, 5)->action_start_tick == 100u);
    require(find_decoded(out, 6)->action_start_tick == 200005u);
}

// A record flag the decoder does not know, or the wide bit without a
// timeline, drops the packet rather than misreading what follows.
void an_agent_record_with_unknown_flags_is_refused() {
    network_example::WorldSnapshot snapshot;
    snapshot.entities.push_back(agent_at(9, glm::vec3{1.0f}));
    const std::vector<std::uint8_t> packet =
        network_example::encode_snapshot_packet(snapshot, 3);
    // Snapshot header 16, the empty actor section's header 4, the agent
    // section's header 4 and preamble 13, the one-byte net id: then its flags.
    const std::size_t flags_at =
        network_example::kPacketHeaderSize + 16u + 4u + 4u + 13u + 1u;
    require(flags_at < packet.size());
    require(packet[flags_at] == 0u);
    // The payload is CRC-checked, so an edited byte has to be resealed, or the
    // refusal below would be the CRC's and prove nothing about the flags.
    const auto resealed = [&packet](std::size_t at, std::uint8_t value) {
        std::vector<std::uint8_t> edited = packet;
        edited[at] = value;
        network_example::PacketHeader header;
        require(network_example::decode_packet_header(
            edited.data(), edited.size(), &header));
        header.payload_crc = network_example::compute_payload_crc(
            edited.data() + network_example::kPacketHeaderSize,
            edited.size() - network_example::kPacketHeaderSize);
        const network_example::EncodedPacketHeader encoded =
            network_example::encode_packet_header(header);
        std::copy(encoded.begin(), encoded.end(), edited.begin());
        return edited;
    };
    network_example::WorldSnapshot out;
    const std::vector<std::uint8_t> control = resealed(flags_at, 0u);
    require(network_example::decode_snapshot_packet(control.data(), control.size(), &out));
    for (const std::uint8_t bad : {std::uint8_t{0x04}, std::uint8_t{0x02}}) {
        const std::vector<std::uint8_t> corrupted = resealed(flags_at, bad);
        require(!network_example::decode_snapshot_packet(
            corrupted.data(), corrupted.size(), &out));
    }
}

// A send set for several packets comes apart into independent snapshots of
// the same tick, each within the packet budget, each entity in exactly one,
// and everything but agents -- the state a client reconciles against -- first.
void a_send_set_splits_into_independent_packets() {
    network_example::WorldSnapshot send;
    send.header.server_tick = 77;
    send.header.last_processed_input_seq = 12;
    for (network_example::NetId id = 100; id < 250; ++id) {
        network_example::EntitySnapshot agent =
            agent_at(id, glm::vec3{static_cast<float>(id % 30), 0.0f, 1.0f});
        if (id % 3 == 0) {
            agent.action_template_id = 1002;
            agent.action_start_tick = 70;
            agent.action_phase = KernelActionPhase_Active;
        }
        send.entities.push_back(agent);
    }
    network_example::EntitySnapshot player;
    player.net_id = 5;
    player.type = network_example::EntityType::kActor;
    player.actor_type = network_example::ActorType::kPlayer;
    player.has_authoritative_movement_state = true;
    send.entities.push_back(player);
    network_example::EntitySnapshot projectile;
    projectile.net_id = 6;
    projectile.type = network_example::EntityType::kProjectile;
    send.entities.push_back(projectile);

    const std::size_t budget = network_example::kSnapshotSendBudgetBytes;
    const std::vector<network_example::WorldSnapshot> packets =
        network_example::split_snapshot_for_packets(send, budget);
    require(packets.size() == 4u);
    std::size_t total = 0;
    for (const network_example::WorldSnapshot& packet : packets) {
        require(packet.header.server_tick == 77u);
        require(packet.header.last_processed_input_seq == 12u);
        const std::vector<std::uint8_t> bytes =
            network_example::encode_snapshot_packet(packet, 1);
        require(bytes.size() <= budget);
        network_example::WorldSnapshot decoded;
        require(network_example::decode_snapshot_packet(bytes.data(), bytes.size(), &decoded));
        total += decoded.entities.size();
    }
    require(total == send.entities.size());
    for (const network_example::EntitySnapshot& sent : send.entities) {
        std::size_t seen = 0;
        for (const network_example::WorldSnapshot& packet : packets) {
            seen += find_decoded(packet, sent.net_id) != nullptr ? 1u : 0u;
        }
        require(seen == 1u);
    }
    require(find_decoded(packets.front(), 5) != nullptr);
    require(find_decoded(packets.front(), 6) != nullptr);
    // What build_snapshot_send_set is handed for four packets packs into four.
    require(network_example::snapshot_send_set_budget(1) == budget);
    require(network_example::estimate_snapshot_packet_size(send) <=
            network_example::snapshot_send_set_budget(4));

    // A set that fits is one packet, unchanged; an empty one is still one,
    // because the header alone acknowledges input.
    network_example::WorldSnapshot small;
    small.header.server_tick = 3;
    small.entities.push_back(agent_at(1, glm::vec3{0.0f}));
    require(network_example::split_snapshot_for_packets(small, budget).size() == 1u);
    network_example::WorldSnapshot empty;
    empty.header.server_tick = 4;
    const std::vector<network_example::WorldSnapshot> none =
        network_example::split_snapshot_for_packets(empty, budget);
    require(none.size() == 1u);
    require(none.front().header.server_tick == 4u);
    require(none.front().entities.empty());
}

}  // namespace

// The own player's knockback lockout rides an 8 B block of its own, so a client
// can replay a throw it did not cause instead of steering through it.
void an_impulse_lockout_block_survives_a_round_trip() {
    network_example::WorldSnapshot snapshot;
    network_example::EntitySnapshot player;
    player.net_id = 4;
    player.type = network_example::EntityType::kActor;
    player.actor_type = network_example::ActorType::kPlayer;
    player.owner_peer = 7;
    player.hp = 90;
    player.max_hp = 100;
    player.has_authoritative_movement_state = true;
    player.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
    player.has_owner_weapon_state = true;
    player.active_weapon_slot = 3;
    player.active_weapon_ammo = 2999;
    snapshot.entities.push_back(player);

    network_example::WorldSnapshot thrown;
    thrown.header.server_tick = 120;
    network_example::EntitySnapshot thrown_player = snapshot.entities[0];
    thrown_player.has_impulse_lockout = true;
    thrown_player.impulse_lockout_until_tick = 128;
    thrown_player.impulse_lockout_armed_tick = 100;
    thrown.entities.push_back(thrown_player);
    require(network_example::estimate_snapshot_entity_size(thrown_player) ==
            network_example::estimate_snapshot_entity_size(
                snapshot.entities[0]) + 8u);
    const std::vector<std::uint8_t> thrown_packet =
        network_example::encode_snapshot_packet(thrown, 44);
    network_example::WorldSnapshot thrown_decoded;
    require(network_example::decode_snapshot_packet(
        thrown_packet.data(),
        thrown_packet.size(),
        &thrown_decoded));
    require(thrown_decoded.entities.size() == 1);
    require(thrown_decoded.entities[0].has_impulse_lockout);
    require(thrown_decoded.entities[0].impulse_lockout_until_tick == 128u);
    require(thrown_decoded.entities[0].impulse_lockout_armed_tick == 100u);
    // The weapon block before it still reads correctly.
    require(thrown_decoded.entities[0].active_weapon_ammo == 2999);

    // A lockout that ends no later than it was armed is not one the server
    // can hold; the decoder refuses it rather than arm it on the client.
    thrown.entities[0].impulse_lockout_armed_tick = 128;
    const std::vector<std::uint8_t> bad_packet =
        network_example::encode_snapshot_packet(thrown, 45);
    network_example::WorldSnapshot bad_decoded;
    require(!network_example::decode_snapshot_packet(
        bad_packet.data(),
        bad_packet.size(),
        &bad_decoded));
}

// A knockback anchor is the one record of the tick an actor was struck, so it
// has to come back exactly: the flight replayed from it is only as good as
// these floats.
void an_actor_impulse_batch_survives_a_round_trip() {
    network_example::ActorImpulseBatchPacket batch;
    batch.server_tick = 4321;
    network_example::ActorImpulseRecord record;
    record.net_id = 77;
    record.position = glm::vec3{1.5f, 0.25f, -3.0f};
    record.velocity = glm::vec3{12.0f, 5.0f, -0.5f};
    record.gravity_y = -9.81f;
    record.floor_y = 0.25f;
    record.lockout_ticks = 40;
    batch.records.push_back(record);
    network_example::ActorImpulseRecord second = record;
    second.net_id = 78;
    second.velocity = glm::vec3{-8.0f, 0.0f, 2.0f};
    // Schema 33: a leap rides the same record, told apart by its flag.
    second.flags = network_example::kActorImpulseFlagLeap;
    batch.records.push_back(second);

    const std::vector<std::uint8_t> encoded =
        network_example::encode_actor_impulse_batch_packet(batch, 9);
    // 28 header + 6 batch header + 39 per record.
    require(encoded.size() == 28u + 6u + 2u * 39u);
    network_example::ActorImpulseBatchPacket decoded;
    require(network_example::decode_actor_impulse_batch_packet(
        encoded.data(), encoded.size(), &decoded));
    require(decoded.server_tick == 4321u);
    require(decoded.records.size() == 2u);
    require(decoded.records[0].net_id == 77u);
    require(decoded.records[0].position == record.position);
    require(decoded.records[0].velocity == record.velocity);
    require(decoded.records[0].gravity_y == record.gravity_y);
    require(decoded.records[0].floor_y == record.floor_y);
    require(decoded.records[0].lockout_ticks == 40u);
    require(decoded.records[0].flags == 0u);
    require(decoded.records[1].net_id == 78u);
    require(decoded.records[1].velocity == second.velocity);
    require(decoded.records[1].flags == network_example::kActorImpulseFlagLeap);

    // Not mistaken for its neighbour on the reliable-event channel, which the
    // client tries first.
    network_example::PropStateChangeBatchPacket prop_state;
    require(!network_example::decode_prop_state_change_batch_packet(
        encoded.data(), encoded.size(), &prop_state));

    // A record with no lockout left is not a flight; the encoder refuses it.
    network_example::ActorImpulseBatchPacket expired = batch;
    expired.records[1].lockout_ticks = 0;
    require(network_example::encode_actor_impulse_batch_packet(expired).empty());

    // Schema 37: a leap whose fall is timed apart says so in six bytes more.
    network_example::ActorImpulseBatchPacket timed = batch;
    timed.records[1].flags |= network_example::kActorImpulseFlagTimedFall;
    timed.records[1].fall_gravity_y = -65.5f;
    timed.records[1].fall_ticks = 15;
    const std::vector<std::uint8_t> timed_encoded =
        network_example::encode_actor_impulse_batch_packet(timed, 10);
    require(timed_encoded.size() == encoded.size() + 6u);
    require(network_example::decode_actor_impulse_batch_packet(
        timed_encoded.data(), timed_encoded.size(), &decoded));
    require(decoded.records[0].fall_ticks == 0u);
    require(decoded.records[1].flags == timed.records[1].flags);
    require(decoded.records[1].fall_gravity_y == -65.5f);
    require(decoded.records[1].fall_ticks == 15u);
    // Only a leap has one, and it is a part of the flight.
    timed.records[1].fall_ticks = timed.records[1].lockout_ticks;
    require(network_example::encode_actor_impulse_batch_packet(timed).empty());
    timed.records[1].fall_ticks = 15;
    timed.records[1].flags = network_example::kActorImpulseFlagTimedFall;
    require(network_example::encode_actor_impulse_batch_packet(timed).empty());

    // Nor a flag this schema does not define.
    network_example::ActorImpulseBatchPacket unknown = batch;
    unknown.records[0].flags = 0x80u;
    require(network_example::encode_actor_impulse_batch_packet(unknown).empty());
}

int main() {
    // Ahead of everything else: main() carries a long-standing abort part way
    // down, and anything below it never runs in a build where assert() is live.
    the_estimator_agrees_with_the_encoder();
    an_actor_impulse_batch_survives_a_round_trip();
    an_impulse_lockout_block_survives_a_round_trip();
    an_agent_record_survives_a_round_trip();
    compact_agent_positions_are_measured_from_an_anchor();
    a_section_too_wide_for_offsets_sends_floats();
    an_agent_timeline_widens_only_when_it_must();
    an_agent_record_with_unknown_flags_is_refused();
    a_send_set_splits_into_independent_packets();

    // Replicated locomotion steps. A step is 22 bytes of payload: the entity,
    // which leg, how many ticks ago the swing began, and where it lands. No
    // lift-off point -- a receiver in sync already has it planted.
    {
        network_example::LocomotionStepBatchPacket steps;
        steps.server_tick = 900;
        steps.records.push_back(network_example::LocomotionStepRecord{
            42u, 0u, 0u, glm::vec3{1.5f, -2.25f, 3.75f}});
        steps.records.push_back(network_example::LocomotionStepRecord{
            42u, 3u, 255u, glm::vec3{-4.0f, 0.5f, 8.125f}});
        const std::vector<std::uint8_t> encoded =
            network_example::encode_locomotion_step_batch_packet(steps, 12u);
        require(!encoded.empty());
        network_example::LocomotionStepBatchPacket decoded;
        require(network_example::decode_locomotion_step_batch_packet(
            encoded.data(), encoded.size(), &decoded));
        require(decoded.server_tick == steps.server_tick);
        require(decoded.records.size() == steps.records.size());
        for (std::size_t index = 0; index < steps.records.size(); ++index) {
            require(decoded.records[index].net_id ==
                   steps.records[index].net_id);
            require(decoded.records[index].leg_index ==
                   steps.records[index].leg_index);
            require(decoded.records[index].start_tick_delta ==
                   steps.records[index].start_tick_delta);
            require(decoded.records[index].landing_target_world ==
                   steps.records[index].landing_target_world);
        }
        // An empty batch is never put on the wire, a leg outside the rig's
        // limit is rejected rather than indexed with, and a truncated payload
        // does not decode.
        require(network_example::encode_locomotion_step_batch_packet(
                   network_example::LocomotionStepBatchPacket{}, 0u).empty());
        network_example::LocomotionStepBatchPacket bad_leg;
        bad_leg.server_tick = 1;
        bad_leg.records.push_back(network_example::LocomotionStepRecord{
            42u, KERNEL_MAX_SKELETON_LEGS, 0u, glm::vec3{0.0f}});
        require(network_example::encode_locomotion_step_batch_packet(
                   bad_leg, 0u).empty());
        network_example::LocomotionStepBatchPacket truncated;
        require(!network_example::decode_locomotion_step_batch_packet(
            encoded.data(), encoded.size() - 1u, &truncated));
        // And a snapshot must not be mistaken for one: they share a channel.
        require(!network_example::decode_snapshot_packet(
            encoded.data(), encoded.size(), nullptr));
    }

    KernelPlayerInput input{};
    input.input_seq = 7;
    input.client_action_time_us = 11000;
    input.move = KernelVec2{0.5f, -0.25f};
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    input.buttons = InputButton_Sprint | InputButton_Dodge | InputButton_Parry;
    input.selected_weapon = 2;
    input.action_intent = KernelActionIntent{
        1234u, KernelActionBinding_PrimaryFire, 0u, 0u};
    input.action_input = KernelActionInput{1234u, 1u, 0u, 0u};

    const std::vector<std::uint8_t> input_packet =
        network_example::encode_player_input_packet(3, input, 42);
    require(input_packet.size() == 85u);
    network_example::PeerId decoded_player = 0;
    KernelPlayerInput decoded_input{};
    require(network_example::decode_player_input_packet(
        input_packet.data(),
        input_packet.size(),
        &decoded_player,
        &decoded_input));
    require(decoded_player == 3);
    require(decoded_input.input_seq == input.input_seq);
    require(decoded_input.client_action_time_us == input.client_action_time_us);
    require(decoded_input.action_intent.action_instance_id ==
           input.action_intent.action_instance_id);
    require(decoded_input.action_intent.binding_id ==
           input.action_intent.binding_id);
    require(decoded_input.action_input.action_instance_id ==
           input.action_input.action_instance_id);
    require(decoded_input.action_input.held == input.action_input.held);
    require(nearly_equal(decoded_input.move.x, input.move.x));
    require(nearly_equal(decoded_input.move.y, input.move.y));
    require(nearly_equal(decoded_input.aim_dir.x, input.aim_dir.x));
    require(decoded_input.buttons == input.buttons);
    require(decoded_input.selected_weapon == input.selected_weapon);

    network_example::WorldSnapshot snapshot;
    snapshot.header.server_tick = 9;
    snapshot.header.server_time_ms = 300;
    snapshot.header.last_processed_input_seq = 7;
    network_example::EntitySnapshot player;
    player.net_id = 4;
    player.type = network_example::EntityType::kActor;
    player.actor_type = network_example::ActorType::kPlayer;
    player.owner_peer = 3;
    player.position = glm::vec3{0.0f, 1.0f, 2.0f};
    player.rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    player.velocity = glm::vec3{0.5f, 0.0f, 0.0f};
    player.hp = 88;
    player.max_hp = 120;
    player.state = 512;
    player.flags = 0x00000004u;
    player.aim_direction = glm::vec3{0.0f, 0.0f, 1.0f};
    player.action_template_id = 1001;
    player.action_instance_id = 7001;
    player.action_phase = KernelActionPhase_Windup;
    player.action_start_tick = 8;
    player.action_commit_count = 0;
    player.has_authoritative_movement_state = true;
    player.ground_state = 1;
    player.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
    player.supporting_entity_net_id = 99;
    player.supporting_collider_id = 123;
    player.has_owner_weapon_state = true;
    player.active_weapon_slot = 3;
    player.weapon_state_flags = network_example::kSnapshotWeaponStateFlagReloading;
    player.active_weapon_ammo = 2999;
    snapshot.entities.push_back(player);
    network_example::EntitySnapshot enemy;
    enemy.net_id = 6;
    enemy.type = network_example::EntityType::kActor;
    enemy.actor_type = network_example::ActorType::kAgent;
    enemy.position = glm::vec3{7.0f, 8.0f, 9.0f};
    enemy.rotation = glm::quat{0.0f, 0.0f, 1.0f, 0.0f};
    enemy.velocity = glm::vec3{1.0f, 0.0f, 0.0f};
    enemy.state = 513;
    enemy.flags = 0x01020304u;
    snapshot.entities.push_back(enemy);
    network_example::EntitySnapshot compact_projectile;
    compact_projectile.net_id = 5;
    compact_projectile.type = network_example::EntityType::kProjectile;
    compact_projectile.position = glm::vec3{1.0f, 2.0f, 3.0f};
    compact_projectile.rotation = glm::quat{0.5f, 0.5f, 0.5f, 0.5f};
    compact_projectile.velocity = glm::vec3{4.0f, 5.0f, 6.0f};
    compact_projectile.state = 514;
    compact_projectile.flags = 0x02030405u;
    snapshot.entities.push_back(compact_projectile);
    network_example::EntitySnapshot hybrid_projectile = compact_projectile;
    hybrid_projectile.net_id = 7;
    hybrid_projectile.owner_peer = 3;
    hybrid_projectile.spawn_tick = 12;
    hybrid_projectile.action_instance_id = 1234;
    hybrid_projectile.state_flags |=
        network_example::kSnapshotStateFlagProjectileHybridCorrection;
    snapshot.entities.push_back(hybrid_projectile);
    network_example::EntitySnapshot item_prop;
    item_prop.net_id = 8;
    item_prop.type = network_example::EntityType::kProp;
    item_prop.item_template_id = 501;
    item_prop.item_instance_id = 9001;
    item_prop.world_item_mode = KernelWorldItemMode_Carrying;
    item_prop.carrier_entity_id = 4;
    item_prop.hp = 50;
    item_prop.max_hp = 100;
    snapshot.entities.push_back(item_prop);

    const std::vector<std::uint8_t> snapshot_packet =
        network_example::encode_snapshot_packet(snapshot, 43);
    require(network_example::estimate_snapshot_packet_size(snapshot) ==
           snapshot_packet.size());
    require(network_example::estimate_snapshot_entity_size(player) == 122u);
    network_example::EntitySnapshot owner_without_action = player;
    owner_without_action.action_template_id = 0;
    owner_without_action.action_instance_id = 0;
    owner_without_action.action_phase = KernelActionPhase_None;
    require(network_example::estimate_snapshot_entity_size(owner_without_action) == 102u);
    // The weapon block is the whole 4 B difference an armed own player costs.
    network_example::EntitySnapshot owner_unarmed = owner_without_action;
    owner_unarmed.has_owner_weapon_state = false;
    require(network_example::estimate_snapshot_entity_size(owner_without_action) ==
            network_example::estimate_snapshot_entity_size(owner_unarmed) + 4u);
    // Agents ride their own, narrower record; see the agent section in
    // network_packets.cc. 23 B, plus the schema 35 high-flags field (2 B):
    // this enemy's flags set bits above 15.
    require(network_example::estimate_snapshot_entity_size(enemy) == 23u + 2u);
    network_example::EntitySnapshot active_enemy = enemy;
    active_enemy.action_template_id = 1002;
    active_enemy.action_phase = KernelActionPhase_Active;
    require(network_example::estimate_snapshot_entity_size(active_enemy) == 34u + 2u);
    require(network_example::estimate_snapshot_entity_size(compact_projectile) == 34u);
    require(network_example::estimate_snapshot_entity_size(hybrid_projectile) == 46u);
    network_example::WorldSnapshot decoded_snapshot;
    require(network_example::decode_snapshot_packet(
        snapshot_packet.data(),
        snapshot_packet.size(),
        &decoded_snapshot));
    require(decoded_snapshot.header.server_tick == 9);
    require(decoded_snapshot.header.server_time_ms == 300);
    require(decoded_snapshot.header.last_processed_input_seq == 7);
    require(decoded_snapshot.entities.size() == 5);
    require(decoded_snapshot.entities[4].item_template_id == 0u);
    require(decoded_snapshot.entities[4].item_instance_id == 0u);
    require(decoded_snapshot.entities[4].hp == 50u);
    require(decoded_snapshot.entities[4].max_hp == 100u);
    require(decoded_snapshot.entities[0].net_id == 4);
    require(decoded_snapshot.entities[0].type == network_example::EntityType::kActor);
    require(decoded_snapshot.entities[0].actor_type ==
           network_example::ActorType::kPlayer);
    require(decoded_snapshot.entities[0].owner_peer == 3);
    require(nearly_equal(decoded_snapshot.entities[0].rotation.w, 1.0f));
    require(decoded_snapshot.entities[0].hp == 88);
    require(decoded_snapshot.entities[0].max_hp == 120);
    require(nearly_equal(decoded_snapshot.entities[0].aim_direction.z, 1.0f));
    require(decoded_snapshot.entities[0].action_template_id == 1001);
    require(decoded_snapshot.entities[0].action_instance_id == 7001);
    require(decoded_snapshot.entities[0].action_phase == KernelActionPhase_Windup);
    require(decoded_snapshot.entities[0].action_start_tick == 8);
    require(decoded_snapshot.entities[0].has_authoritative_movement_state);
    require(decoded_snapshot.entities[0].ground_state == 1);
    require(nearly_equal(decoded_snapshot.entities[0].ground_normal.y, 1.0f));
    require(decoded_snapshot.entities[0].supporting_entity_net_id == 99);
    require(decoded_snapshot.entities[0].supporting_collider_id == 123);
    require((decoded_snapshot.entities[0].state_flags &
            network_example::kSnapshotStateFlagHpUnknown) == 0u);
    require(decoded_snapshot.entities[1].net_id == 6);
    require(decoded_snapshot.entities[1].type == network_example::EntityType::kActor);
    require(decoded_snapshot.entities[1].actor_type ==
           network_example::ActorType::kAgent);
    // The compact agent record may hand back -q, which is the same rotation.
    require(nearly_equal(std::abs(decoded_snapshot.entities[1].rotation.y), 1.0f));
    require((decoded_snapshot.entities[1].state_flags &
            network_example::kSnapshotStateFlagHpUnknown) != 0u);
    require(decoded_snapshot.entities[1].hp == 0);
    require(decoded_snapshot.entities[1].max_hp == 0);
    require(!decoded_snapshot.entities[1].has_authoritative_movement_state);

    // Decoded again under require: the decode above sits inside assert(), which
    // an opt build compiles out along with the call itself.
    network_example::WorldSnapshot weapon_decoded;
    require(network_example::decode_snapshot_packet(
        snapshot_packet.data(),
        snapshot_packet.size(),
        &weapon_decoded));
    require(weapon_decoded.entities.size() == 5);
    require(weapon_decoded.entities[0].net_id == 4);
    require(weapon_decoded.entities[0].has_owner_weapon_state);
    require(weapon_decoded.entities[0].active_weapon_slot == 3);
    require(weapon_decoded.entities[0].weapon_state_flags ==
            network_example::kSnapshotWeaponStateFlagReloading);
    require(weapon_decoded.entities[0].active_weapon_ammo == 2999);
    require(weapon_decoded.entities[1].net_id == 6);
    require(!weapon_decoded.entities[1].has_owner_weapon_state);


    // Every slot a combat state can hold decodes, the last included.
    for (std::uint8_t slot = 4; slot < KERNEL_MAX_WEAPON_SLOTS; ++slot) {
        network_example::WorldSnapshot slot_snapshot;
        network_example::EntitySnapshot slot_player = player;
        slot_player.active_weapon_slot = slot;
        slot_snapshot.entities.push_back(slot_player);
        const std::vector<std::uint8_t> slot_packet =
            network_example::encode_snapshot_packet(slot_snapshot, 44);
        network_example::WorldSnapshot slot_decoded;
        require(network_example::decode_snapshot_packet(
            slot_packet.data(), slot_packet.size(), &slot_decoded));
        require(slot_decoded.entities.size() == 1u);
        require(slot_decoded.entities[0].active_weapon_slot == slot);
    }

    // A slot past the eight a combat state can hold is not a weapon anyone owns;
    // the decoder refuses the packet rather than hand the client an index it
    // would read out of bounds.
    network_example::WorldSnapshot bad_slot_snapshot;
    network_example::EntitySnapshot bad_slot_player = player;
    bad_slot_player.active_weapon_slot = KERNEL_MAX_WEAPON_SLOTS;
    bad_slot_snapshot.entities.push_back(bad_slot_player);
    const std::vector<std::uint8_t> bad_slot_packet =
        network_example::encode_snapshot_packet(bad_slot_snapshot, 44);
    network_example::WorldSnapshot bad_slot_decoded;
    require(!network_example::decode_snapshot_packet(
        bad_slot_packet.data(),
        bad_slot_packet.size(),
        &bad_slot_decoded));
    require(decoded_snapshot.entities[2].net_id == 5);
    require(decoded_snapshot.entities[2].type == network_example::EntityType::kProjectile);
    require(decoded_snapshot.entities[2].owner_peer == 0);
    require(nearly_equal(decoded_snapshot.entities[2].position.x, 1.0f));
    require(!nearly_equal(decoded_snapshot.entities[2].rotation.w, 0.5f));
    require(nearly_equal(decoded_snapshot.entities[2].velocity.z, 6.0f));
    require(decoded_snapshot.entities[2].spawn_tick == 0);
    require(decoded_snapshot.entities[2].action_instance_id == 0);
    require(decoded_snapshot.entities[3].net_id == 7);
    require(decoded_snapshot.entities[3].type == network_example::EntityType::kProjectile);
    require(decoded_snapshot.entities[3].owner_peer == 3);
    require(decoded_snapshot.entities[3].spawn_tick == 12);
    require(decoded_snapshot.entities[3].action_instance_id == 1234);
    require((decoded_snapshot.entities[3].state_flags &
            network_example::kSnapshotStateFlagProjectileHybridCorrection) != 0u);
    require(decoded_snapshot.entities[4].net_id == 8);
    // Item identity and world mode are not snapshot fields: they ride the
    // spawn packet and PropStateChangeBatchPacket.

    KernelEvent reliable_event{};
    reliable_event.type = KernelEventType_PlayerLeft;
    reliable_event.tick = 19;
    reliable_event.net_id = 23;
    reliable_event.peer_id = 4;
    reliable_event.code = 99;
    reliable_event.event_time_us = 123456;
    reliable_event.presentation_time_us = 234567;
    const std::vector<std::uint8_t> reliable_event_packet =
        network_example::encode_reliable_event_packet(reliable_event, 44);
    KernelEvent decoded_event{};
    require(network_example::decode_reliable_event_packet(
        reliable_event_packet.data(),
        reliable_event_packet.size(),
        &decoded_event));
    require(decoded_event.type == KernelEventType_PlayerLeft);
    require(decoded_event.tick == 19);
    require(decoded_event.net_id == 23);
    require(decoded_event.peer_id == 4);
    require(decoded_event.code == 99);
    require(decoded_event.event_time_us == 123456);
    require(decoded_event.presentation_time_us == 234567);
    require(!network_example::decode_reliable_event_packet(
        input_packet.data(),
        input_packet.size(),
        &decoded_event));

    network_example::EntitySpawnPacket spawn{};
    spawn.net_id = 41;
    spawn.entity_type = network_example::EntityType::kActor;
    spawn.actor_type = network_example::ActorType::kAgent;
    spawn.owner_peer = 9;
    spawn.server_tick = 12;
    spawn.actor_template_id = 2;
    spawn.position = glm::vec3{3.0f, 4.0f, 5.0f};
    spawn.rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    spawn.entity_template_id = 200;
    spawn.collider_template_id = 300;
    spawn.item_template_id = 501;
    spawn.item_instance_id = 9001;
    spawn.world_item_mode = KernelWorldItemMode_Carrying;
    spawn.carrier_entity_id = 4;
    const std::vector<std::uint8_t> spawn_packet =
        network_example::encode_entity_spawn_packet(spawn, 45);
    require(spawn_packet.size() == 105u);
    network_example::EntitySpawnPacket decoded_spawn{};
    require(network_example::decode_entity_spawn_packet(
        spawn_packet.data(),
        spawn_packet.size(),
        &decoded_spawn));
    require(decoded_spawn.net_id == 41);
    require(decoded_spawn.entity_type == network_example::EntityType::kActor);
    require(decoded_spawn.actor_type == network_example::ActorType::kAgent);
    require(decoded_spawn.owner_peer == 9);
    require(decoded_spawn.server_tick == 12);
    require(decoded_spawn.actor_template_id == 2);
    require(decoded_spawn.entity_template_id == 200);
    require(decoded_spawn.collider_template_id == 300);
    require(decoded_spawn.item_template_id == 501);
    require(decoded_spawn.item_instance_id == 9001);
    require(decoded_spawn.world_item_mode == KernelWorldItemMode_Carrying);
    require(decoded_spawn.carrier_entity_id == 4);
    require(nearly_equal(decoded_spawn.position.y, 4.0f));
    require(nearly_equal(decoded_spawn.rotation.w, 1.0f));
    require(!network_example::decode_entity_spawn_packet(
        reliable_event_packet.data(),
        reliable_event_packet.size(),
        &decoded_spawn));

    network_example::EntityDespawnPacket despawn{};
    despawn.net_id = 41;
    despawn.server_tick = 18;
    despawn.reason = KernelDespawnReason_OutOfRange;
    const std::vector<std::uint8_t> despawn_packet =
        network_example::encode_entity_despawn_packet(despawn, 46);
    network_example::EntityDespawnPacket decoded_despawn{};
    require(network_example::decode_entity_despawn_packet(
        despawn_packet.data(),
        despawn_packet.size(),
        &decoded_despawn));
    require(decoded_despawn.net_id == 41);
    require(decoded_despawn.server_tick == 18);
    require(decoded_despawn.reason == KernelDespawnReason_OutOfRange);

    network_example::EntityTemplateUpdatePacket template_update{};
    template_update.net_id = 41;
    template_update.server_tick = 21;
    template_update.actor_template_id = 2;
    const std::vector<std::uint8_t> template_update_packet =
        network_example::encode_entity_template_update_packet(template_update, 49);
    network_example::EntityTemplateUpdatePacket decoded_template_update{};
    require(network_example::decode_entity_template_update_packet(
        template_update_packet.data(),
        template_update_packet.size(),
        &decoded_template_update));
    require(decoded_template_update.net_id == 41);
    require(decoded_template_update.server_tick == 21);
    require(decoded_template_update.actor_template_id == 2);
    require(!network_example::decode_entity_template_update_packet(
        despawn_packet.data(),
        despawn_packet.size(),
        &decoded_template_update));

    network_example::ProjectileSpawnBatchPacket batch{};
    batch.server_tick = 77;
    batch.server_time_us = 77000;
    batch.catalog_hash = 0x8877665544332211ull;
    network_example::ProjectileSpawnGroup group{};
    group.projectile_template_id = 3;
    group.records.push_back(network_example::ProjectileSpawnRecord{
        101,
        11,
        7,
        1234,
        glm::vec3{1.0f, 2.0f, 3.0f},
        glm::vec3{4.0f, 5.0f, 6.0f},
    });
    batch.groups.push_back(group);
    const std::vector<std::uint8_t> batch_packet =
        network_example::encode_projectile_spawn_batch_packet(batch, 47);
    network_example::ProjectileSpawnBatchPacket decoded_batch{};
    require(network_example::decode_projectile_spawn_batch_packet(
        batch_packet.data(),
        batch_packet.size(),
        &decoded_batch));
    require(decoded_batch.server_tick == 77);
    require(decoded_batch.server_time_us == 77000);
    require(decoded_batch.catalog_hash == 0x8877665544332211ull);
    require(decoded_batch.groups.size() == 1);
    require(decoded_batch.groups[0].projectile_template_id == 3);
    require(decoded_batch.groups[0].records.size() == 1);
    require(decoded_batch.groups[0].records[0].projectile_net_id == 101);
    require(decoded_batch.groups[0].records[0].owner_net_id == 11);
    require(decoded_batch.groups[0].records[0].owner_peer == 7);
    require(decoded_batch.groups[0].records[0].action_instance_id == 1234);
    require(nearly_equal(decoded_batch.groups[0].records[0].spawn_position.y, 2.0f));
    require(nearly_equal(decoded_batch.groups[0].records[0].initial_velocity.z, 6.0f));

    std::vector<std::uint8_t> bad_batch_crc = batch_packet;
    bad_batch_crc.back() ^= 0xffu;
    require(!network_example::decode_projectile_spawn_batch_packet(
        bad_batch_crc.data(),
        bad_batch_crc.size(),
        &decoded_batch));

    network_example::LocalActionResultBatchPacket local_results{};
    local_results.server_tick = 44;
    local_results.records.push_back(KernelLocalActionResult{
        7001,
        2,
        KernelLocalActionResultType_Corrected,
        KernelLocalActionResultReason_Cancelled,
        43,
    });
    const std::vector<std::uint8_t> local_result_packet =
        network_example::encode_local_action_result_batch_packet(
            local_results,
            21);
    require(local_result_packet.size() == 28u + 8u + 12u);
    network_example::LocalActionResultBatchPacket decoded_local_results{};
    require(network_example::decode_local_action_result_batch_packet(
        local_result_packet.data(),
        local_result_packet.size(),
        &decoded_local_results));
    require(decoded_local_results.server_tick == 44);
    require(decoded_local_results.records.size() == 1);
    require(decoded_local_results.records[0].action_instance_id == 7001);
    require(decoded_local_results.records[0].confirmed_commit_count == 2);
    require(decoded_local_results.records[0].result ==
           KernelLocalActionResultType_Corrected);
    local_results.records.resize(97u);
    require(network_example::encode_local_action_result_batch_packet(
               local_results, 22).size() == 1200u);
    local_results.records.resize(98u);
    require(network_example::encode_local_action_result_batch_packet(
               local_results, 23).size() == 1212u);

    network_example::RemoteActionPresentationBatchPacket presentation{};
    presentation.server_tick = 50;
    presentation.records.push_back(KernelRemoteActionPresentationEvent{
        101,
        9,
        7001,
        1,
        3,
        KernelRemoteActionPresentationEventType_FireCommit,
        0,
        2,
    });
    const std::vector<std::uint8_t> presentation_packet =
        network_example::encode_remote_action_presentation_batch_packet(
            presentation,
            22);
    require(presentation_packet.size() == 28u + 8u + 32u);
    network_example::RemoteActionPresentationBatchPacket decoded_presentation{};
    require(network_example::decode_remote_action_presentation_batch_packet(
        presentation_packet.data(),
        presentation_packet.size(),
        &decoded_presentation));
    require(decoded_presentation.records.size() == 1);
    require(decoded_presentation.records[0].actor_net_id == 101);
    require(decoded_presentation.records[0].commit_count == 3);
    require(decoded_presentation.records[0].server_tick_delta == 2);
    require(decoded_presentation.records[0].status_effect_id == 0u);
    require(decoded_presentation.records[0].duration_ticks == 0u);

    presentation.records.clear();
    presentation.records.push_back(KernelRemoteActionPresentationEvent{
        101,
        0,
        0,
        1,
        1,
        KernelRemoteActionPresentationEventType_StatusApplied,
        0,
        0,
        1001,
        77,
        7,
        30,
        1,
    });
    const std::vector<std::uint8_t> status_presentation_packet =
        network_example::encode_remote_action_presentation_batch_packet(
            presentation,
            23);
    require(status_presentation_packet.size() == 28u + 8u + 32u);
    require(network_example::decode_remote_action_presentation_batch_packet(
        status_presentation_packet.data(),
        status_presentation_packet.size(),
        &decoded_presentation));
    require(decoded_presentation.records.size() == 1u);
    require(decoded_presentation.records[0].event_type ==
           KernelRemoteActionPresentationEventType_StatusApplied);
    require(decoded_presentation.records[0].status_effect_id == 1001u);
    require(decoded_presentation.records[0].status_instance_id == 77u);
    require(decoded_presentation.records[0].status_channel_id == 0u);
    require(decoded_presentation.records[0].duration_ticks == 0u);

    presentation.records.clear();
    presentation.records.push_back(KernelRemoteActionPresentationEvent{
        101,
        0,
        0,
        1,
        1,
        KernelRemoteActionPresentationEventType_StatusApplied,
        0,
        0,
        1001,
        0,
        7,
        30,
    });
    const std::vector<std::uint8_t> invalid_status_presentation_packet =
        network_example::encode_remote_action_presentation_batch_packet(
            presentation,
            24);
    require(!network_example::decode_remote_action_presentation_batch_packet(
        invalid_status_presentation_packet.data(),
        invalid_status_presentation_packet.size(),
        &decoded_presentation));

    presentation.records.clear();
    presentation.records.push_back(KernelRemoteActionPresentationEvent{
        101,
        9,
        7001,
        1,
        3,
        KernelRemoteActionPresentationEventType_FireCommit,
        0,
        2,
    });
    presentation.records.resize(58u);
    require(network_example::encode_remote_action_presentation_batch_packet(
               presentation, 25).size() == 1892u);
    presentation.records.resize(59u);
    require(network_example::encode_remote_action_presentation_batch_packet(
               presentation, 26).size() == 1924u);

    std::vector<std::uint8_t> bad_presentation_count = presentation_packet;
    bad_presentation_count[32] = 2u;
    require(!network_example::decode_remote_action_presentation_batch_packet(
        bad_presentation_count.data(),
        bad_presentation_count.size(),
        &decoded_presentation));

    KernelGameplayRequest gameplay_request{};
    gameplay_request.struct_size = sizeof(gameplay_request);
    gameplay_request.requester_peer = 3;
    gameplay_request.request_id = 10001;
    gameplay_request.instigator_net_id = 4;
    gameplay_request.domain_action = KernelDomainAction_Consume;
    gameplay_request.selected_item_instance_id = 9001;
    gameplay_request.target_net_id = 6;
    gameplay_request.requested_quantity = 2;
    gameplay_request.placement_position = KernelVec3{1.0f, 2.0f, 3.0f};
    gameplay_request.throw_direction = KernelVec3{0.0f, 1.0f, 0.0f};
    const std::vector<std::uint8_t> gameplay_request_packet =
        network_example::encode_gameplay_request_packet(gameplay_request, 26);
    KernelGameplayRequest decoded_gameplay_request{};
    require(network_example::decode_gameplay_request_packet(
        gameplay_request_packet.data(),
        gameplay_request_packet.size(),
        &decoded_gameplay_request));
    require(decoded_gameplay_request.request_id == 10001);
    require(decoded_gameplay_request.domain_action == KernelDomainAction_Consume);
    require(decoded_gameplay_request.selected_item_instance_id == 9001);
    require(decoded_gameplay_request.requested_quantity == 2);

    KernelGameplayRequestOutcome gameplay_outcome{};
    gameplay_outcome.struct_size = sizeof(gameplay_outcome);
    gameplay_outcome.requester_peer = 3;
    gameplay_outcome.request_id = 10001;
    gameplay_outcome.status = KernelGameplayRequestStatus_Committed;
    gameplay_outcome.graph_outcome = KernelGameplayGraphOutcome_Succeeded;
    gameplay_outcome.domain_action = KernelDomainAction_Consume;
    gameplay_outcome.item_instance_id = 9001;
    gameplay_outcome.committed_quantity = 2;
    const std::vector<std::uint8_t> gameplay_outcome_packet =
        network_example::encode_gameplay_request_outcome_packet(
            gameplay_outcome, 27);
    KernelGameplayRequestOutcome decoded_gameplay_outcome{};
    require(network_example::decode_gameplay_request_outcome_packet(
        gameplay_outcome_packet.data(),
        gameplay_outcome_packet.size(),
        &decoded_gameplay_outcome));
    require(decoded_gameplay_outcome.status ==
           KernelGameplayRequestStatus_Committed);
    require(decoded_gameplay_outcome.graph_outcome ==
           KernelGameplayGraphOutcome_Succeeded);
    require(decoded_gameplay_outcome.committed_quantity == 2);

    network_example::InventoryDeltaBatchPacket inventory_batch;
    inventory_batch.inventory_container_id = 70;
    inventory_batch.first_revision = 4;
    network_example::InventoryDeltaRecord add;
    add.type = KernelInventoryDeltaType_Add;
    add.slot = 2;
    add.item.item_instance_id = 9001;
    add.item.item_template_id = 501;
    add.item.quantity = 3;
    add.item.next_use_tick = 44;
    add.item.portable_values = {12u, 1u};
    inventory_batch.records.push_back(add);
    network_example::InventoryDeltaRecord remove;
    remove.type = KernelInventoryDeltaType_Remove;
    remove.slot = 3;
    remove.item.item_instance_id = 9002;
    inventory_batch.records.push_back(remove);
    const auto inventory_packet =
        network_example::encode_inventory_delta_batch_packet(inventory_batch, 28);
    require(inventory_packet.size() == 98u);
    network_example::InventoryDeltaBatchPacket decoded_inventory;
    require(network_example::decode_inventory_delta_batch_packet(
        inventory_packet.data(), inventory_packet.size(), &decoded_inventory));
    require(decoded_inventory.first_revision == 4);
    require(decoded_inventory.records.size() == 2);
    require(decoded_inventory.records[0].item.portable_values[0] == 12u);

    network_example::InventorySnapshotRequestPacket snapshot_request{70, 3};
    const auto snapshot_request_bytes =
        network_example::encode_inventory_snapshot_request_packet(
            snapshot_request, 29);
    require(snapshot_request_bytes.size() == 44u);
    network_example::InventorySnapshotRequestPacket decoded_snapshot_request;
    require(network_example::decode_inventory_snapshot_request_packet(
        snapshot_request_bytes.data(), snapshot_request_bytes.size(),
        &decoded_snapshot_request));
    require(decoded_snapshot_request.client_revision == 3);

    network_example::InventorySnapshotPagePacket inventory_snapshot;
    inventory_snapshot.inventory_container_id = 70;
    inventory_snapshot.owner_entity_id = 4;
    inventory_snapshot.revision = 5;
    inventory_snapshot.slot_capacity = 8;
    inventory_snapshot.page_count = 1;
    inventory_snapshot.entries.push_back({2, add.item});
    const auto inventory_snapshot_bytes =
        network_example::encode_inventory_snapshot_page_packet(
            inventory_snapshot, 30);
    require(inventory_snapshot_bytes.size() == 91u);
    network_example::InventorySnapshotPagePacket decoded_inventory_snapshot;
    require(network_example::decode_inventory_snapshot_page_packet(
        inventory_snapshot_bytes.data(), inventory_snapshot_bytes.size(),
        &decoded_inventory_snapshot));
    require(decoded_inventory_snapshot.entries.size() == 1);
    require(decoded_inventory_snapshot.entries[0].slot == 2);

    network_example::PropStateChangeBatchPacket prop_changes;
    prop_changes.server_tick = 50;
    network_example::PropStateChangeRecord prop_change;
    prop_change.net_id = 12;
    prop_change.changed_fields = network_example::kPropStateChangeMode |
        network_example::kPropStateChangeTransform |
        network_example::kPropStateChangeVelocity |
        network_example::kPropStateChangeHealth;
    prop_change.world_mode = KernelWorldItemMode_InFlight;
    prop_change.position = glm::vec3{1.0f, 2.0f, 3.0f};
    prop_change.rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    prop_change.velocity = glm::vec3{4.0f, 5.0f, 6.0f};
    prop_change.hp = 3;
    prop_change.max_hp = 5;
    prop_changes.records.push_back(prop_change);
    const auto prop_change_bytes =
        network_example::encode_prop_state_change_batch_packet(prop_changes, 31);
    require(prop_change_bytes.size() == 88u);
    network_example::PropStateChangeBatchPacket decoded_prop_changes;
    require(network_example::decode_prop_state_change_batch_packet(
        prop_change_bytes.data(), prop_change_bytes.size(),
        &decoded_prop_changes));
    require(decoded_prop_changes.records[0].world_mode ==
        KernelWorldItemMode_InFlight);
    require(decoded_prop_changes.records[0].hp == 3u);
    require(decoded_prop_changes.records[0].max_hp == 5u);
    network_example::PropStateChangeBatchPacket invalid_prop_health = prop_changes;
    invalid_prop_health.records[0].hp = 6;
    require(network_example::encode_prop_state_change_batch_packet(
               invalid_prop_health, 32).empty());

    std::vector<std::uint8_t> bad_header = input_packet;
    bad_header[0] = 0;
    require(!network_example::decode_player_input_packet(
        bad_header.data(),
        bad_header.size(),
        &decoded_player,
        &decoded_input));

    std::vector<std::uint8_t> bad_crc = input_packet;
    bad_crc.back() ^= 0xffu;
    require(!network_example::decode_player_input_packet(
        bad_crc.data(),
        bad_crc.size(),
        &decoded_player,
        &decoded_input));
    std::vector<std::uint8_t> bad_reliable_crc = reliable_event_packet;
    bad_reliable_crc.back() ^= 0xffu;
    require(!network_example::decode_reliable_event_packet(
        bad_reliable_crc.data(),
        bad_reliable_crc.size(),
        &decoded_event));

    std::vector<std::uint8_t> bad_size = input_packet;
    bad_size.pop_back();
    require(!network_example::decode_player_input_packet(
        bad_size.data(),
        bad_size.size(),
        &decoded_player,
        &decoded_input));
    std::vector<std::uint8_t> bad_reliable_size = reliable_event_packet;
    bad_reliable_size.pop_back();
    require(!network_example::decode_reliable_event_packet(
        bad_reliable_size.data(),
        bad_reliable_size.size(),
        &decoded_event));
    return 0;
}
