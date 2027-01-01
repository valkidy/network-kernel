#ifndef PROTOCOL_PUBLIC_NETWORK_PACKETS_H_
#define PROTOCOL_PUBLIC_NETWORK_PACKETS_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "kernel/public/kernel_types.h"
#include "protocol/public/packet_header.h"
#include "sync/public/snapshot.h"
#include "world/public/components.h"

namespace network_example {

struct EntitySpawnPacket {
    NetId net_id = 0;
    EntityType entity_type = EntityType::kUnknown;
    ActorType actor_type = ActorType::kUnknown;
    PeerId owner_peer = 0;
    std::uint32_t server_tick = 0;
    std::uint32_t actor_template_id = 0;
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    std::uint32_t entity_template_id = 0;
    std::uint32_t collider_template_id = 0;
    std::uint32_t item_template_id = 0;
    KernelItemInstanceId item_instance_id = 0;
    std::uint8_t world_item_mode = KernelWorldItemMode_Placed;
    std::uint32_t carrier_entity_id = 0;
    // The tick a prop with a lifecycle was spawned on; 0 for everything else.
    // server_tick above is when this packet was sent -- a later join, or the
    // prop coming into range, sends it long after the spawn -- so it cannot
    // stand in for this. With the template's lifetime_ticks it says when the
    // prop expires, which a client counting a tent down has no other way to
    // learn: snapshots carry spawn_tick for projectiles only.
    std::uint32_t spawn_tick = 0;
};

struct EntityDespawnPacket {
    NetId net_id = 0;
    std::uint32_t server_tick = 0;
    std::uint32_t reason = 0;
    // Who picked it up, for KernelDespawnReason_AimedPickup; 0 otherwise
    // (packet schema 36).
    NetId instigator_net_id = 0;
};

struct EntityTemplateUpdatePacket {
    NetId net_id = 0;
    std::uint32_t server_tick = 0;
    std::uint32_t actor_template_id = 0;
};

struct ProjectileSpawnRecord {
    NetId projectile_net_id = 0;
    NetId owner_net_id = 0;
    PeerId owner_peer = 0;
    std::uint32_t action_instance_id = 0;
    glm::vec3 spawn_position{0.0f, 0.0f, 0.0f};
    glm::vec3 initial_velocity{0.0f, 0.0f, 0.0f};
    // Which commit of the action fired it and which of that commit's pellets
    // it is (packet schema 31): what lets the owner's client bind each shot
    // of a held or burst fire to the one it predicted. Last here so the
    // positional initializers above still read as before; on the wire they
    // follow action_instance_id.
    std::uint16_t commit_index = 0;
    std::uint8_t burst_index = 0;
};

struct ProjectileSpawnGroup {
    std::uint32_t projectile_template_id = 0;
    std::vector<ProjectileSpawnRecord> records;
};

struct ProjectileSpawnBatchPacket {
    std::uint32_t server_tick = 0;
    std::uint64_t server_time_us = 0;
    std::uint64_t catalog_hash = 0;
    std::vector<ProjectileSpawnGroup> groups;
};

struct LocalActionResultBatchPacket {
    std::uint32_t server_tick = 0;
    std::vector<KernelLocalActionResult> records;
};

struct RemoteActionPresentationBatchPacket {
    std::uint32_t server_tick = 0;
    std::vector<KernelRemoteActionPresentationEvent> records;
};

struct StatusEffectStateRecord {
    std::uint32_t status_effect_id = 0;
    std::uint32_t status_instance_id = 0;
    NetId instigator_net_id = 0;
    std::uint32_t applied_tick = 0;
    std::uint32_t expire_tick = 0;
    std::uint16_t stack_count = 1u;
};

struct StatusEffectStatePacket {
    std::uint32_t server_tick = 0;
    NetId target_net_id = 0;
    std::uint32_t revision = 0;
    std::vector<StatusEffectStateRecord> records;
};

inline constexpr std::uint16_t kInventoryChangeQuantity = 1u << 0;
inline constexpr std::uint16_t kInventoryChangeCooldown = 1u << 1;
inline constexpr std::uint16_t kInventoryChangePortableState = 1u << 2;
// Packet schema 29.
inline constexpr std::uint16_t kInventoryChangeDropTag = 1u << 3;
inline constexpr std::uint16_t kInventoryChangeAll =
    kInventoryChangeQuantity |
    kInventoryChangeCooldown |
    kInventoryChangePortableState |
    kInventoryChangeDropTag;

struct InventoryWireItem {
    KernelItemInstanceId item_instance_id = 0;
    std::uint32_t item_template_id = 0;
    std::uint32_t quantity = 0;
    std::uint32_t next_use_tick = 0;
    std::vector<std::uint32_t> portable_values;
    std::uint8_t drop_tag = 0;
};

struct InventoryDeltaRecord {
    KernelInventoryDeltaType type = KernelInventoryDeltaType_Add;
    std::uint16_t slot = 0;
    std::uint16_t previous_slot = 0;
    std::uint16_t changed_fields = kInventoryChangeAll;
    InventoryWireItem item;
};

struct InventoryDeltaBatchPacket {
    KernelInventoryContainerId inventory_container_id = 0;
    std::uint64_t first_revision = 0;
    std::vector<InventoryDeltaRecord> records;
};

struct InventorySnapshotRequestPacket {
    KernelInventoryContainerId inventory_container_id = 0;
    std::uint64_t client_revision = 0;
};

struct InventoryContainerClosedPacket {
    KernelInventoryContainerId inventory_container_id = 0;
};

struct InventorySnapshotEntry {
    std::uint16_t slot = 0;
    InventoryWireItem item;
};

struct InventorySnapshotPagePacket {
    KernelInventoryContainerId inventory_container_id = 0;
    std::uint32_t owner_entity_id = 0;
    std::uint64_t revision = 0;
    std::uint32_t slot_capacity = 0;
    std::uint16_t page_index = 0;
    std::uint16_t page_count = 0;
    // Packet schema 28: KernelInventoryContainerKind.
    std::uint8_t container_kind = 0;
    std::vector<InventorySnapshotEntry> entries;
};

inline constexpr std::uint8_t kPropStateChangeMode = 1u << 0;
inline constexpr std::uint8_t kPropStateChangeTransform = 1u << 1;
inline constexpr std::uint8_t kPropStateChangeVelocity = 1u << 2;
inline constexpr std::uint8_t kPropStateChangeHealth = 1u << 3;

struct PropStateChangeRecord {
    NetId net_id = 0;
    std::uint8_t changed_fields = 0;
    KernelWorldItemMode world_mode = KernelWorldItemMode_Placed;
    NetId carrier_entity_id = 0;
    glm::vec3 position{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 velocity{0.0f};
    std::uint16_t hp = 0;
    std::uint16_t max_hp = 0;
};

struct PropStateChangeBatchPacket {
    std::uint32_t server_tick = 0;
    std::vector<PropStateChangeRecord> records;
};

// A knockback, sent the tick it lands so the client can draw the flight
// instead of waiting for the send set to get round to the actor. For as long
// as the ImpulseLockout stands the authority ignores the actor's controller:
// horizontal velocity carries, gravity pulls, and nothing else moves it short
// of a collision. So this state, at the end of server_tick, is the whole of
// the flight -- knockback_flight_position_at replays it.
//
// Reliable, on the reliable-event channel beside prop state, and filtered by
// the same relevance: a lost anchor would leave the flight to the starved
// snapshot, which is the thing this exists to route around.
struct ActorImpulseRecord {
    NetId net_id = 0;
    glm::vec3 position{0.0f};
    glm::vec3 velocity{0.0f};
    float gravity_y = 0.0f;
    // The height the actor was standing at when it was struck. The flight
    // never draws below it: a flat knockback slides along the ground it was
    // hit on rather than falling through it, and a launched one comes back
    // down to it.
    float floor_y = 0.0f;
    // Ticks after server_tick at which the lockout expires. Landing can end
    // it sooner. For a leap, exactly the ticks until the step that lands it.
    std::uint16_t lockout_ticks = 0;
    // Schema 33. kActorImpulseFlagLeap: the actor's own leap
    // (Kernel_ServerEnqueueEntityLeap), not a knockback. floor_y is then the
    // ground it lands on, which may be above where it took off, so the flight
    // is floored only on its way down; and it ends on lockout_ticks exactly.
    std::uint8_t flags = 0;
    // On the wire only with kActorImpulseFlagTimedFall, a leap whose fall is
    // timed apart from its rise: the last fall_ticks of lockout_ticks are
    // under fall_gravity_y instead of gravity_y.
    float fall_gravity_y = 0.0f;
    std::uint16_t fall_ticks = 0;
};

inline constexpr std::uint8_t kActorImpulseFlagLeap = 1u << 0;
inline constexpr std::uint8_t kActorImpulseFlagTimedFall = 1u << 1;

struct ActorImpulseBatchPacket {
    std::uint32_t server_tick = 0;
    std::vector<ActorImpulseRecord> records;
};

// An actor a portal moved (packet schema 32). Where to and which way it faces
// are the portal template's own, which every client has in its catalog; the
// position itself arrives in the snapshot stamped with the same tick.
struct ActorTeleportRecord {
    std::uint32_t net_id = 0;
    std::uint32_t portal_entity_template_id = 0;
    std::uint32_t portal_net_id = 0;
};

struct ActorTeleportBatchPacket {
    std::uint32_t server_tick = 0;
    std::vector<ActorTeleportRecord> records;
};

// One procedural step an authoritative actor's leg took, addressed to the
// entity that took it. Both swing endpoints are frozen at lift-off, so this is
// the whole of a step: a receiver reproduces the swing from it without the
// terrain, the gait, or the actor's bones. The lift-off position is absent on
// purpose -- a receiver in sync already has it as the foot's planted position.
//
// Deliberately unreliable. The landing position is absolute rather than a
// delta, so a lost step leaves that leg wrong only until its next step, and a
// baseline is sent when an entity first becomes relevant. Reliable ordered
// delivery would instead risk head-of-line blocking freezing every leg for a
// round trip, which is the worse failure.
struct LocomotionStepRecord {
    NetId net_id = 0;
    std::uint8_t leg_index = 0;
    // Ticks before the batch's server_tick that the swing began. Steps are
    // collected as they are committed and flushed with the next snapshot, so
    // this spans a snapshot interval, not a session. A step committed on a tick
    // that carries no snapshot waits for the one that does, which is what makes
    // this field non-zero.
    std::uint8_t start_tick_delta = 0;
    glm::vec3 landing_target_world{0.0f};
};

struct LocomotionStepBatchPacket {
    std::uint32_t server_tick = 0;
    std::vector<LocomotionStepRecord> records;
};

std::vector<std::uint8_t> encode_locomotion_step_batch_packet(
    const LocomotionStepBatchPacket& packet,
    std::uint32_t sequence = 0);

bool decode_locomotion_step_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    LocomotionStepBatchPacket* out_packet);

std::vector<std::uint8_t> encode_player_input_packet(
    PeerId player_id,
    const KernelPlayerInput& input,
    std::uint32_t sequence = 0);

bool decode_player_input_packet(
    const std::uint8_t* data,
    std::size_t size,
    PeerId* out_player_id,
    KernelPlayerInput* out_input);

std::vector<std::uint8_t> encode_snapshot_packet(
    const WorldSnapshot& snapshot,
    std::uint32_t sequence = 0);

bool decode_snapshot_packet(
    const std::uint8_t* data,
    std::size_t size,
    WorldSnapshot* out_snapshot);

// The per-client snapshot send budget, and the size past which a snapshot is
// warned about. One constant because they are the same number: the budget is
// what the sender fills to, and anything larger than it got there by a path that
// did not consult the budget.
//
// Deliberately not configurable. It is bounded above by the path MTU -- 1,200
// plus the 28-byte packet header still fits one datagram with room to spare --
// and snapshots travel unreliably, so a value that fragments multiplies the
// effective loss rate rather than buying throughput. Exposed here so that a
// server can report what it will cost per client, not so that it can be dialled.
constexpr std::size_t kSnapshotSendBudgetBytes = 1200;

// How many snapshot packets one interval may use, each an independent snapshot
// of the same tick within kSnapshotSendBudgetBytes. The budget above bounds a
// packet, not an interval: a crowd needs more agents per interval than one MTU
// holds, and an agent left out of even one send set is extrapolated and then
// snapped back. Measured with remote_actor_error_bench (plan doc sections 10.6,
// 10.7): four packets keep the near and mid bands of 200 fighting agents clean
// (580 kbit/s); the fifth takes the far band from 13-16 jumps a minute to under
// 1.3 (729 kbit/s), and a sixth buys 0.5 more for 143 kbit/s. Only as many
// packets as the send set fills are sent, so a quiet scene still costs one.
//
// Independent, not fragments: each decodes on its own, so a lost one costs
// only the agents in it, and the client merges whatever arrives for a tick.
constexpr std::size_t kSnapshotMaxPacketsPerInterval = 5;

// The byte budget build_snapshot_send_set fills for `packet_count` packets:
// every packet after the first spends its own header and section preamble.
std::size_t snapshot_send_set_budget(std::size_t packet_count);

// Splits a send set into snapshots of the same header that each encode within
// `packet_budget` bytes. Everything that is not an agent goes first -- the
// receiving player's own record, projectiles, props -- so the state a client
// reconciles against rides the first packet; agents fill the rest in order.
// A set that fits comes back as one snapshot, and an empty one as one empty
// snapshot, since the header alone is what a client acknowledges input by.
std::vector<WorldSnapshot> split_snapshot_for_packets(
    const WorldSnapshot& snapshot,
    std::size_t packet_budget);

// Encoded size of a locomotion step batch carrying `record_count` records,
// including the packet header. Kept beside the encoder for the same reason the
// snapshot estimators are: a sender that budgets against a number the encoder
// does not agree with either leaves budget unspent or overruns the packet.
std::size_t estimate_locomotion_step_batch_size(std::size_t record_count);

std::size_t estimate_snapshot_base_packet_size();
std::size_t estimate_snapshot_entity_size(EntityType type);
std::size_t estimate_snapshot_entity_size(const EntitySnapshot& entity);
std::size_t estimate_snapshot_packet_size(const WorldSnapshot& snapshot);

// What a snapshot's lock records -- the missile and strike sections, headers
// included -- add to it on the wire: exact, not an estimate. Zero with none.
std::size_t snapshot_lock_record_bytes(const WorldSnapshot& snapshot);
// One record's share of that, without its section's header.
std::size_t snapshot_lock_missile_bytes(const SnapshotLockMissile& missile);
std::size_t snapshot_lock_strike_bytes(const SnapshotLockStrike& strike);

// The most a snapshot's lock records may add (docs/LOCK_STRIKE_ACTION_PLAN.md
// D14). The first packet of an interval leaves this much of its budget for
// them; what does not fit waits for the next snapshot.
constexpr std::size_t kSnapshotLockRecordBudgetBytes = 400;

std::vector<std::uint8_t> encode_reliable_event_packet(
    const KernelEvent& event,
    std::uint32_t sequence = 0);

bool decode_reliable_event_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelEvent* out_event);

std::vector<std::uint8_t> encode_entity_spawn_packet(
    const EntitySpawnPacket& packet,
    std::uint32_t sequence = 0);

bool decode_entity_spawn_packet(
    const std::uint8_t* data,
    std::size_t size,
    EntitySpawnPacket* out_packet);

std::vector<std::uint8_t> encode_entity_despawn_packet(
    const EntityDespawnPacket& packet,
    std::uint32_t sequence = 0);

bool decode_entity_despawn_packet(
    const std::uint8_t* data,
    std::size_t size,
    EntityDespawnPacket* out_packet);

std::vector<std::uint8_t> encode_entity_template_update_packet(
    const EntityTemplateUpdatePacket& packet,
    std::uint32_t sequence = 0);

bool decode_entity_template_update_packet(
    const std::uint8_t* data,
    std::size_t size,
    EntityTemplateUpdatePacket* out_packet);

std::vector<std::uint8_t> encode_projectile_spawn_batch_packet(
    const ProjectileSpawnBatchPacket& packet,
    std::uint32_t sequence = 0);

bool decode_projectile_spawn_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    ProjectileSpawnBatchPacket* out_packet);

std::vector<std::uint8_t> encode_local_action_result_batch_packet(
    const LocalActionResultBatchPacket& packet,
    std::uint32_t sequence = 0);

bool decode_local_action_result_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    LocalActionResultBatchPacket* out_packet);

std::vector<std::uint8_t> encode_remote_action_presentation_batch_packet(
    const RemoteActionPresentationBatchPacket& packet,
    std::uint32_t sequence = 0);

bool decode_remote_action_presentation_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    RemoteActionPresentationBatchPacket* out_packet);

std::vector<std::uint8_t> encode_status_effect_state_packet(
    const StatusEffectStatePacket& packet,
    std::uint32_t sequence = 0);

bool decode_status_effect_state_packet(
    const std::uint8_t* data,
    std::size_t size,
    StatusEffectStatePacket* out_packet);

// The kernel's view of a game message on the wire: a game-defined type and an
// opaque body of at most KERNEL_MAX_GAME_MESSAGE_BYTES.
struct GameMessagePacket {
    std::uint32_t message_type = 0;
    std::vector<std::uint8_t> payload;
};

std::vector<std::uint8_t> encode_game_message_packet(
    const GameMessagePacket& message,
    std::uint32_t sequence = 0);

bool decode_game_message_packet(
    const std::uint8_t* data,
    std::size_t size,
    GameMessagePacket* out_message);

// Client -> server. The requester fields are not sent: the server takes them
// from the session.
std::vector<std::uint8_t> encode_agent_command_packet(
    const KernelAgentCommand& command,
    std::uint32_t sequence = 0);

bool decode_agent_command_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelAgentCommand* out_command);

// Server -> client. requester_peer is not sent: the client is the requester.
std::vector<std::uint8_t> encode_agent_command_outcome_packet(
    const KernelAgentCommandOutcome& outcome,
    std::uint32_t sequence = 0);

bool decode_agent_command_outcome_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelAgentCommandOutcome* out_outcome);

std::vector<std::uint8_t> encode_gameplay_request_packet(
    const KernelGameplayRequest& request,
    std::uint32_t sequence = 0);

bool decode_gameplay_request_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelGameplayRequest* out_request);

std::vector<std::uint8_t> encode_gameplay_request_outcome_packet(
    const KernelGameplayRequestOutcome& outcome,
    std::uint32_t sequence = 0);

bool decode_gameplay_request_outcome_packet(
    const std::uint8_t* data,
    std::size_t size,
    KernelGameplayRequestOutcome* out_outcome);

std::vector<std::uint8_t> encode_inventory_delta_batch_packet(
    const InventoryDeltaBatchPacket& packet,
    std::uint32_t sequence = 0);
bool decode_inventory_delta_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventoryDeltaBatchPacket* out_packet);

std::vector<std::uint8_t> encode_inventory_snapshot_request_packet(
    const InventorySnapshotRequestPacket& packet,
    std::uint32_t sequence = 0);
bool decode_inventory_snapshot_request_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventorySnapshotRequestPacket* out_packet);

std::vector<std::uint8_t> encode_inventory_container_closed_packet(
    const InventoryContainerClosedPacket& packet,
    std::uint32_t sequence = 0);
bool decode_inventory_container_closed_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventoryContainerClosedPacket* out_packet);

std::vector<std::uint8_t> encode_inventory_snapshot_page_packet(
    const InventorySnapshotPagePacket& packet,
    std::uint32_t sequence = 0);
bool decode_inventory_snapshot_page_packet(
    const std::uint8_t* data,
    std::size_t size,
    InventorySnapshotPagePacket* out_packet);

std::vector<std::uint8_t> encode_prop_state_change_batch_packet(
    const PropStateChangeBatchPacket& packet,
    std::uint32_t sequence = 0);
bool decode_prop_state_change_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    PropStateChangeBatchPacket* out_packet);

std::vector<std::uint8_t> encode_actor_impulse_batch_packet(
    const ActorImpulseBatchPacket& packet,
    std::uint32_t sequence = 0);
bool decode_actor_impulse_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    ActorImpulseBatchPacket* out_packet);

std::vector<std::uint8_t> encode_actor_teleport_batch_packet(
    const ActorTeleportBatchPacket& packet,
    std::uint32_t sequence);

bool decode_actor_teleport_batch_packet(
    const std::uint8_t* data,
    std::size_t size,
    ActorTeleportBatchPacket* out_packet);

}  // namespace network_example

#endif  // PROTOCOL_PUBLIC_NETWORK_PACKETS_H_
