#include "kernel/src/kernel.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <utility>

#include <fmt/format.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <spdlog/spdlog.h>

#include "kernel/public/kernel_api.h"
#include "kernel/src/build_info.h"
#include "kernel/src/render_state_builder.h"
#include "protocol/public/network_packets.h"
#include "protocol/public/packet_header.h"
#include "protocol/public/session_packets.h"
#include "protocol/public/sha256.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/collision_filter.h"
#include "simulation/public/ground_follow.h"
#include "simulation/public/lock_strike.h"
#include "simulation/public/lock_target_selection.h"
#include "simulation/public/move_jump.h"
#include "simulation/public/movement_solver.h"
#include "simulation/src/command_dispatcher.h"
#include "simulation/src/systems.h"
#include "simulation/src/item_gameplay_system.h"
#include "transport/public/gns_transport.h"
#include "transport/public/listen_server_transport.h"
#include "transport/public/network_simulator_transport.h"

namespace network_example {
namespace {

constexpr std::uint32_t kClientSnapshotMetadataGraceTicks = 2;
// How long an actor may be named by snapshots without its spawn before the
// prediction gives up. The spawn is reliable, so it does arrive: a lost packet
// comes back a round trip or two later, and under 100 ms of lag and 1% loss
// that happened within a minute of play -- the 2-tick grace above used to fail
// the whole session on it. Only something that never arrives is a fault.
constexpr std::uint32_t kClientActorMetadataFailTicks = 150;
constexpr bool kDropStaleClientSnapshotsMissingMetadata = true;
constexpr std::uint64_t kLocalActionResultTimeoutUs = UINT64_C(1000000);
constexpr std::uint64_t kInputIntentTimeoutUs = UINT64_C(250000);
constexpr std::uint32_t kDefaultActionPacketBudgetBytes = 1200;
constexpr std::uint32_t kDefaultRemotePresentationExpiryMs = 250;
constexpr std::uint32_t kDefaultRemotePresentationClientBudgetBytesPerSecond = 8192;
constexpr std::uint32_t kDefaultRemotePresentationServerBudgetBytesPerSecond = 262144;
constexpr std::size_t kActionBatchFixedBytes = 36;
constexpr std::size_t kLocalActionResultRecordBytes = 12;
constexpr std::size_t kRemotePresentationRecordBytes = 32;
constexpr std::size_t kRemotePresentationDedupCapacity = 256;
constexpr std::size_t kRecentActionResultCapacity = 256;
constexpr std::size_t kMaxPendingClientActionIntents = 32;
constexpr float kPredictionCorrectionHalfLifeSeconds = 0.05f;
constexpr float kPredictionCorrectionEpsilonMeters = 0.001f;
constexpr float kPredictionCorrectionSnapDistanceMeters = 2.0f;
constexpr float kPredictionPresentationMinSpeedMetersPerSecond = 0.001f;
constexpr std::size_t kInventoryDeltaRecordsPerPacket = 64u;
constexpr std::size_t kInventorySnapshotEntriesPerPage = 128u;

std::uint32_t portable_state_word(
    const KernelPortableStateFieldDefinition& field) {
    if (field.type == KernelPortableStateType_Float) {
        return std::bit_cast<std::uint32_t>(field.float_default);
    }
    if (field.type == KernelPortableStateType_Bool) {
        return field.bool_default != 0u ? 1u : 0u;
    }
    return field.uint32_default;
}

InventoryWireItem inventory_wire_item(const KernelItemInstanceView& view) {
    InventoryWireItem item;
    item.item_instance_id = view.item_instance_id;
    item.item_template_id = view.item_template_id;
    item.quantity = view.quantity;
    item.next_use_tick = view.next_use_tick;
    item.portable_values.reserve(view.portable_state_field_count);
    for (std::uint32_t index = 0;
         index < view.portable_state_field_count;
         ++index) {
        item.portable_values.push_back(
            portable_state_word(view.portable_state_fields[index]));
    }
    item.drop_tag = view.drop_tag;
    return item;
}

bool inventory_view_from_wire(
    const ItemStore& store,
    const InventoryWireItem& wire,
    KernelInventoryContainerId container_id,
    std::uint16_t slot,
    KernelItemInstanceView* out_view) {
    if (out_view == nullptr || wire.item_instance_id == 0u ||
        wire.item_template_id == 0u || wire.quantity == 0u) {
        return false;
    }
    const KernelItemTemplateDefinition* item_template =
        store.find_template(wire.item_template_id);
    if (item_template == nullptr || wire.portable_values.size() !=
            item_template->portable_state_field_count) {
        return false;
    }
    KernelItemInstanceView view{};
    view.struct_size = sizeof(view);
    view.item_instance_id = wire.item_instance_id;
    view.item_template_id = wire.item_template_id;
    view.quantity = wire.quantity;
    view.residency = KernelItemResidency_Inventory;
    view.world_mode = KernelWorldItemMode_Placed;
    view.slot = slot;
    view.inventory_container_id = container_id;
    view.next_use_tick = wire.next_use_tick;
    view.drop_tag = wire.drop_tag;
    view.portable_state_field_count =
        item_template->portable_state_field_count;
    for (std::uint32_t index = 0;
         index < item_template->portable_state_field_count;
         ++index) {
        view.portable_state_fields[index] =
            item_template->portable_state_fields[index];
        const std::uint32_t word = wire.portable_values[index];
        if (view.portable_state_fields[index].type ==
            KernelPortableStateType_Float) {
            view.portable_state_fields[index].float_default =
                std::bit_cast<float>(word);
        } else if (view.portable_state_fields[index].type ==
                   KernelPortableStateType_Bool) {
            view.portable_state_fields[index].bool_default = word != 0u;
        } else {
            view.portable_state_fields[index].uint32_default = word;
        }
    }
    *out_view = view;
    return true;
}

KernelConfig with_kernel_defaults(KernelConfig config) {
    config.tick = with_tick_defaults(config.tick);
    if (config.max_render_states == 0) {
        config.max_render_states = 2048;
    }
    if (config.max_events == 0) {
        config.max_events = 2048;
    }
    if (config.network_stats.mode == KernelNetworkStatsMode_Default ||
        config.network_stats.mode > KernelNetworkStatsMode_Detailed) {
        config.network_stats.mode = KernelNetworkStatsMode_Basic;
    }
    if (config.network_stats.action_packet_budget_bytes == 0) {
        config.network_stats.action_packet_budget_bytes =
            kDefaultActionPacketBudgetBytes;
    }
    if (config.network_stats.remote_presentation_expiry_ms == 0) {
        config.network_stats.remote_presentation_expiry_ms =
            kDefaultRemotePresentationExpiryMs;
    }
    if (config.network_stats.remote_presentation_client_budget_bytes_per_second == 0) {
        config.network_stats.remote_presentation_client_budget_bytes_per_second =
            kDefaultRemotePresentationClientBudgetBytesPerSecond;
    }
    if (config.network_stats.remote_presentation_server_budget_bytes_per_second == 0) {
        config.network_stats.remote_presentation_server_budget_bytes_per_second =
            kDefaultRemotePresentationServerBudgetBytesPerSecond;
    }
    return config;
}

KernelVec3 to_kernel_vec3(const glm::vec3& value) {
    return KernelVec3{value.x, value.y, value.z};
}

KernelQuat to_kernel_quat(const glm::quat& value) {
    return KernelQuat{value.x, value.y, value.z, value.w};
}

glm::vec3 from_kernel_vec3(const KernelVec3& value) {
    return glm::vec3{value.x, value.y, value.z};
}

glm::quat from_kernel_quat(const KernelQuat& value) {
    return glm::quat{value.w, value.x, value.y, value.z};
}

bool is_server_mode(KernelMode mode) {
    return mode == KernelMode_DedicatedServer || mode == KernelMode_ListenServer;
}

bool to_simulation_command_source(
    std::uint32_t command_source,
    simulation::CommandSource* out_source) {
    if (out_source == nullptr) {
        return false;
    }
    switch (command_source) {
        case KernelCommandSource_Internal:
            *out_source = simulation::CommandSource::kInternal;
            return true;
        case KernelCommandSource_PlayerInput:
            *out_source = simulation::CommandSource::kPlayerInput;
            return true;
        case KernelCommandSource_AI:
            *out_source = simulation::CommandSource::kAi;
            return true;
        case KernelCommandSource_ControlPlane:
            *out_source = simulation::CommandSource::kControlPlane;
            return true;
        case KernelCommandSource_Test:
            *out_source = simulation::CommandSource::kTest;
            return true;
        default:
            return false;
    }
}

bool is_valid_content_namespace(const char* value) {
    if (value == nullptr || value[0] == '\0' ||
        std::strcmp(value, ".") == 0 || std::strcmp(value, "..") == 0) {
        return false;
    }
    for (const char* cursor = value; *cursor != '\0'; ++cursor) {
        const unsigned char character = static_cast<unsigned char>(*cursor);
        if (!std::isalnum(character) && character != '-' && character != '_' &&
            character != '.') {
            return false;
        }
    }
    return true;
}

bool is_valid_bundle_entry_path(const char* value) {
    if (value == nullptr || value[0] == '\0' || value[0] == '/' ||
        std::strchr(value, '\\') != nullptr) {
        return false;
    }
    const char* segment = value;
    for (const char* cursor = value;; ++cursor) {
        if (*cursor != '/' && *cursor != '\0') {
            continue;
        }
        const std::size_t segment_size = static_cast<std::size_t>(cursor - segment);
        if (segment_size == 0 ||
            (segment_size == 1 && segment[0] == '.') ||
            (segment_size == 2 && segment[0] == '.' && segment[1] == '.')) {
            return false;
        }
        if (*cursor == '\0') {
            return true;
        }
        segment = cursor + 1;
    }
}

bool is_authoritative_combat_event(KernelEventType type) {
    return type == KernelEventType_FireConfirmed ||
           type == KernelEventType_HitConfirmed ||
           type == KernelEventType_DamageApplied ||
           type == KernelEventType_Explosion;
}

bool is_valid_agent_camp(std::uint8_t camp) {
    return camp <= KernelAgentCamp_Neutral;
}

std::uint8_t classify_agent_relation(
    NetId self_id,
    std::uint8_t self_camp,
    NetId candidate_id,
    std::uint8_t candidate_camp) {
    if (self_id == candidate_id) {
        return KernelAgentRelation_Self;
    }
    if (self_camp == KernelAgentCamp_Neutral ||
        candidate_camp == KernelAgentCamp_Neutral) {
        return KernelAgentRelation_Neutral;
    }
    if (self_camp == KernelAgentCamp_PlayerSide &&
        candidate_camp == KernelAgentCamp_EnemySide) {
        return KernelAgentRelation_Hostile;
    }
    if (self_camp == KernelAgentCamp_EnemySide &&
        candidate_camp == KernelAgentCamp_PlayerSide) {
        return KernelAgentRelation_Hostile;
    }
    if (self_camp != KernelAgentCamp_Unknown &&
        self_camp == candidate_camp) {
        return KernelAgentRelation_Ally;
    }
    return KernelAgentRelation_Unknown;
}

bool is_zero_vec3(const glm::vec3& value) {
    return glm::length(value) <= 0.0001f;
}

glm::vec3 normalized_or_forward(const glm::vec3& value) {
    if (is_zero_vec3(value)) {
        return glm::vec3{1.0f, 0.0f, 0.0f};
    }
    return glm::normalize(value);
}

std::uint64_t elapsed_cost_us(
    std::chrono::steady_clock::time_point start_time) {
    const auto elapsed =
        std::chrono::steady_clock::now() - start_time;
    const auto elapsed_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    if (elapsed_ns <= 0) {
        return 0;
    }
    return std::max<std::uint64_t>(
        1,
        static_cast<std::uint64_t>(elapsed_ns) / 1000u);
}

// Steady-clock microseconds, never zero (zero means unset).
std::uint64_t steady_now_us() {
    const auto since_epoch =
        std::chrono::steady_clock::now().time_since_epoch();
    return std::max<std::uint64_t>(
        1,
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(since_epoch)
                .count()));
}

constexpr PeerId kLocalListenPeerId = 1;
static_assert(kHeldWeaponNone == KERNEL_HELD_WEAPON_NONE);
constexpr PeerId kServerPeerId = 0;
constexpr std::uint32_t kClientNonce = 0x4d330001u;
constexpr std::uint32_t kMaxCompensationWindowUs = 100000u;
constexpr std::uint64_t kClockSyncIntervalUs = 1000000u;
constexpr double kClientClockOffsetSmoothingFactor = 0.25;
constexpr float kMaxHomingVisualExtrapolationSeconds = 0.2f;
// How long a predicted projectile that ended on its lifetime stays hidden before
// it is forgotten. The despawn normally takes it first, a round trip after the
// end; this is only for the one it never comes for -- a deterministic
// projectile that left relevance keeps flying here and has no other ending.
constexpr float kPredictedProjectileEndedRetentionSeconds = 1.0f;
// A predicted projectile hidden in another actor waits a round trip plus this
// for the despawn, and never longer than the cap, before it is shown again.
// The margin covers a snapshot interval at 15 Hz and some jitter.
constexpr std::uint64_t kPredictedActorHitConfirmMarginUs = 150000u;
constexpr std::uint64_t kPredictedActorHitConfirmMaxUs = 600000u;
// Where a throw leaves the thrower: item_gameplay_system's kThrowMuzzleOffset,
// which the authority adds to the thrower's position. The two must agree, or
// the predicted flight starts somewhere the authority's never does.
constexpr glm::vec3 kPredictedThrowMuzzleOffset{0.0f, 1.0f, 0.0f};
// A throw whose outcome never comes is forgotten after this.
constexpr std::uint64_t kPredictedThrowOutcomeTimeoutUs = 2000000u;
// Nothing thrown flies this long; a prediction still up after it has lost its
// prop somewhere, and is dropped rather than drawn forever.
constexpr std::uint64_t kPredictedThrowMaxLifetimeUs = 10000000u;
// How far past its newest sample a remote actor is carried along its last
// velocity before it is held. The send set starves actors for several
// snapshots at a time once a crowd outgrows the budget (measured at 80 acting
// agents: half of all intervals, even 10 m away), and the one-interval
// interpolation delay cannot hide a gap that long. Beyond this the guess is
// worth less than the jump it would save: a quarter second at run speed is a
// metre and a quarter, and an agent that turned inside it lands that far off.
constexpr float kMaxRemoteActorExtrapolationSeconds = 0.25f;
// How far the world timeline may run past the newest snapshot when the stream
// is late. Everything drawn there has a way to carry on -- a remote actor is
// extrapolated for the same quarter second, a knockback or a thrown prop
// follows its curve -- and past it they would all be guessing.
constexpr float kRenderClockOverrunCapSeconds = kMaxRemoteActorExtrapolationSeconds;
// How far the render clock may bend toward its target -- a tenth either way is
// not something the eye picks up -- and how far off it gives up bending and
// jumps.
constexpr double kRenderClockCatchUpRate = 1.1;
constexpr double kRenderClockSlowDownRate = 0.9;
constexpr std::uint64_t kRenderClockHardResetUs = 1000000u;
// The interpolation delay is two snapshot intervals -- room for the next sample
// and for an entity left out of one send set -- plus how late the stream runs
// against the clock-sync estimate: the 95th percentile over the packets of the
// last kSnapshotLatenessWindowUs, so a jittery link keeps its slack and a
// steady one -- or one past a burst of late packets -- gives it back. Never below the
// two intervals, never more than kMaxInterpolationDelayExtraUs above them: past
// that the stream is broken, not late, and the overrun cap is what covers it.
constexpr std::uint64_t kSnapshotLatenessWindowUs = 2000000u;
constexpr std::size_t kMaxSnapshotLatenessSamples = 512;
constexpr double kSnapshotLatenessPercentile = 0.95;
constexpr std::uint64_t kMaxInterpolationDelayExtraUs = 200000u;
// Lateness at or under this is left to the two intervals: a steady link still
// shows a frame of it -- arrivals are only seen once a frame, 33 ms on a 30 fps
// host -- plus the packets queued behind the first of their interval, and
// paying for that buys nothing (measured: 16.4 -> 14.0 far-band jumps a minute
// at 20 +- 5 ms, for 13 ms more delay). And the delay only moves when the percentile has moved by more than
// kInterpolationDelayHysteresisUs, so the window sliding by one packet does not
// wobble the target the render clock is bending toward.
constexpr std::int64_t kSnapshotLatenessDeadbandUs = 35000;
constexpr std::uint64_t kInterpolationDelayHysteresisUs = 10000u;
constexpr float kDefaultEntityRelevanceDistanceMeters = 40.0f;
// The radius an entity has to pass to STOP being relevant, as opposed to the
// one it has to pass to start. Leaving costs a reliable despawn and returning
// costs a reliable spawn plus a locomotion baseline, so a single threshold
// turns an entity idling on the boundary into a packet source: it flips on
// every snapshot its position happens to jitter across the line. The band has
// to outlast that jitter, not merely exceed it -- at a walking 2.5 m/s it is
// over a second of travel.
constexpr float kDefaultEntityRelevanceExitDistanceMeters = 44.0f;
constexpr float kDefaultProjectileRelevanceDistanceMeters = 80.0f;
// The side of a cell in the grid update_vision_states files candidates in. A
// cone only ever reads the cells its range overlaps, so the cell wants to be
// near a typical cone's range: much smaller and a cone walks many empty cells,
// much larger and it reads candidates it is about to reject on distance.
constexpr float kVisionCandidateCellMeters = 16.0f;
// Slots go to whoever has waited longest, scaled by how much the receiving
// player is likely to notice. Without the weights every relevant agent gets the
// same share, which at 200 agents and 32 slots is 1.8 Hz each whether it is
// firing in the player's face or idling at the edge of the relevance sphere.
//
// The bands are deliberately coarse rather than a curve: what an entity's turn
// costs its neighbours should be obvious from reading the constants, and a
// discrete factor is something a test can pin.
// A teammate standing next to you is the most noticeable thing on screen after
// yourself, and one 35 m away is not. Players used to be written before the
// rotation ran at all, unconditionally, which spent budget on both alike. The
// bonus keeps a near teammate ahead of the agents around it while letting a
// distant one fall back to roughly what a near agent gets.
constexpr std::uint64_t kSnapshotPriorityPlayerWeight = 4;
constexpr float kSnapshotPriorityNearMeters = 10.0f;
constexpr float kSnapshotPriorityMidMeters = 25.0f;
constexpr std::uint64_t kSnapshotPriorityNearWeight = 4;
constexpr std::uint64_t kSnapshotPriorityMidWeight = 2;
constexpr std::uint64_t kSnapshotPriorityActingWeight = 2;
// An actor's snapshot record is the only thing that tells the client where it
// is. A projectile's is a correction on top of a reliable spawn that already
// carried its position and velocity, which the client dead-reckons between
// corrections -- so what a projectile needs is a prompt first delivery, not a
// high sustained rate, and `wait * weight` only buys the latter.
//
// Left neutral, the queue splits by population: measured at 192 relevant agents
// against 228 relevant projectiles it gave 13 agent slots to 12 projectile ones,
// taking agents from 30 a snapshot to 13. This is the multiplier that says an
// actor's turn is worth eight projectile turns.
constexpr std::uint64_t kSnapshotPriorityActorWeight = 8;
constexpr std::uint64_t kSnapshotPriorityProjectileWeight = 1;
// The backstop under the weights. A weighted queue serves in proportion to
// weight, so a crowd that is mostly high-weight can hold a low-weight entity off
// for far longer than the unweighted rotation ever did. Anything that has gone
// this many snapshots without a turn jumps ahead of the weighting entirely.
//
// At 15 snapshots per second this is a one second floor, and it holds as long as
// the budget can still carry the whole relevant population inside that window --
// past roughly 480 agents at the current record size there are not enough slots
// for any rule to promise it.
constexpr std::uint64_t kMaxSnapshotsWithoutSend = 15;
// What one flush of the locomotion step channel may cost. It is its own packet
// and the snapshot budget does not reach it, so until this existed the channel
// was bounded by nothing but how many legged rigs happened to be relevant --
// measured at 18 B a step and 2.7 steps a second a quadruped, 200 of them want
// about 680 B a flush and would simply take it.
//
// A third of the snapshot budget holds 20 records. Against the spread the
// benchmarks use that covers the near and mid bands of a 200-rig crowd and cuts
// the far tail, which is the trade this is for. It reaches the *average* demand
// at about 110 rigs, but steps do not arrive evenly -- measured at 64 rigs, an
// 11.5-a-flush average against a cap of 20 still trims 2% of steps off the burst
// peaks. Re-derive it from the locomotion table in agent_cpu_bench rather than
// adjusting it by feel.
constexpr std::size_t kLocomotionStepBudgetBytes = kSnapshotSendBudgetBytes / 3;
// Step flushes after its own on which a leg's newest step goes out again. A
// step is then lost only when all 1 + N packets are, so for N = 3 a random 5%
// loss drops about one step in 160 000 rather than one in 20. Re-sends only
// fill what the budget leaves after this flush's new steps, so they can never
// cost a fresh footfall its place.
constexpr std::uint32_t kLocomotionStepResends = 3u;
// Reorders a distance band from flush to flush. Without it a budget that cuts
// into a band cuts the same rigs every time, and their legs hold the pose the
// baseline planted while their bodies keep moving -- skating, which is worse
// than the lag a dropped step normally costs.
//
// A mixer rather than `net_id + tick`: adding the tick shifts every id by the
// same amount, which leaves the relative order intact everywhere except the
// wrap, so the rigs at the front stay at the front. This is deterministic and
// needs no per-session state -- the tick is the whole seed.
std::uint32_t locomotion_step_rotation(NetId net_id, std::uint32_t tick) {
    std::uint32_t value = net_id ^ (tick * 0x9E3779B9u);
    value ^= value >> 16;
    value *= 0x7FEB352Du;
    value ^= value >> 15;
    return value;
}
// How many entities one session may be introduced to in a single snapshot.
// Every introduction is a reliable entity spawn plus a locomotion baseline, and
// none of it is charged to the snapshot byte budget -- so a player who rounds a
// corner onto a crowd used to produce one reliable packet per crowd member, all
// in the same snapshot, however large the crowd was.
constexpr std::size_t kMaxEntitySpawnsPerSnapshot = 16;

KernelEntityLifecycleEventType lifecycle_type_for_despawn_reason(
    std::uint32_t reason) {
    if (reason == KernelDespawnReason_OutOfRange) {
        return KernelEntityLifecycleEventType_OutOfRange;
    }
    if (reason == KernelDespawnReason_Destroyed) {
        return KernelEntityLifecycleEventType_Destroyed;
    }
    return KernelEntityLifecycleEventType_Despawned;
}

const char* disconnect_reason_name(std::uint32_t reason_code) {
    switch (reason_code) {
        case kDisconnectReasonProtocolVersionMismatch:
            return "ProtocolVersionMismatch";
        case kDisconnectReasonSnapshotSchemaMismatch:
            return "SnapshotSchemaMismatch";
        case kDisconnectReasonPacketSchemaMismatch:
            return "PacketSchemaMismatch";
        case kDisconnectReasonCatalogMismatch:
            return "CatalogMismatch";
        default:
            return "Unknown";
    }
}

const char* channel_name(ChannelId channel) {
    switch (channel) {
        case ChannelId::kInput:
            return "Input";
        case ChannelId::kSnapshot:
            return "Snapshot";
        case ChannelId::kReliableEvent:
            return "ReliableEvent";
        case ChannelId::kSession:
            return "Session";
    }
    return "Unknown";
}

const char* send_mode_name(SendMode mode) {
    switch (mode) {
        case SendMode::kUnreliable:
            return "Unreliable";
        case SendMode::kReliable:
            return "Reliable";
    }
    return "Unknown";
}

std::uint32_t handshake_reject_reason(
    const HandshakePacket& handshake,
    std::uint32_t local_catalog_version,
    std::uint64_t local_catalog_hash) {
    if (handshake.protocol_version != kProtocolVersion) {
        return kDisconnectReasonProtocolVersionMismatch;
    }
    if (handshake.snapshot_schema_version != kSnapshotSchemaVersion) {
        return kDisconnectReasonSnapshotSchemaMismatch;
    }
    if (handshake.packet_schema_version != kPacketSchemaVersion) {
        return kDisconnectReasonPacketSchemaMismatch;
    }
    if (handshake.catalog_version != local_catalog_version ||
        handshake.catalog_hash != local_catalog_hash) {
        return kDisconnectReasonCatalogMismatch;
    }
    return 0;
}

void copy_handshake_text(char* destination, std::size_t size, const char* source) {
    if (destination == nullptr || size == 0) {
        return;
    }
    std::snprintf(destination, size, "%s", source == nullptr ? "unknown" : source);
}

HandshakePacket make_client_handshake(
    std::uint32_t catalog_version,
    std::uint64_t catalog_hash) {
    const KernelBuildInfo build_info = current_build_info();
    HandshakePacket handshake;
    handshake.client_nonce = kClientNonce;
    handshake.protocol_version = static_cast<std::uint16_t>(build_info.protocol_version);
    handshake.snapshot_schema_version =
        static_cast<std::uint16_t>(build_info.snapshot_schema_version);
    handshake.packet_schema_version =
        static_cast<std::uint16_t>(build_info.packet_schema_version);
    handshake.catalog_version = catalog_version;
    handshake.catalog_hash = catalog_hash;
    copy_handshake_text(
        handshake.module_version,
        sizeof(handshake.module_version),
        build_info.module_version);
    copy_handshake_text(
        handshake.git_commit,
        sizeof(handshake.git_commit),
        build_info.git_commit);
    return handshake;
}

void log_snapshot_decode_failure(const TransportEvent& transport_event) {
    PacketHeader header;
    const bool has_header = decode_packet_header(
        transport_event.payload.data(),
        transport_event.payload.size(),
        &header);
    const KernelBuildInfo build_info = current_build_info();
    spdlog::error(
        "[NetworkExample] decode_snapshot_packet failed error_code=6 "
        "local_module_version={} local_protocol_version={} "
        "local_snapshot_schema_version={} local_packet_schema_version={} "
        "local_git_commit={} packet_size={} packet_type={} peer_id={} channel={}",
        build_info.module_version,
        build_info.protocol_version,
        build_info.snapshot_schema_version,
        build_info.packet_schema_version,
        build_info.git_commit,
        transport_event.payload.size(),
        has_header ? header.message_type : 0,
        transport_event.peer,
        static_cast<int>(transport_event.channel));
}

// Zero threshold is "not staggerable" and needs nothing else; a live profile
// needs a real duration and bounded windows. Mirrors the catalog loader.
bool stagger_profile_is_authorable(const KernelEntityTemplateDefinition& entity_template) {
    const auto finite_non_negative = [](float value) {
        return std::isfinite(value) && value >= 0.0f;
    };
    if (!finite_non_negative(entity_template.stagger_threshold)) {
        return false;
    }
    if (entity_template.stagger_threshold == 0.0f) {
        return true;
    }
    return finite_non_negative(entity_template.stagger_per_damage) &&
        finite_non_negative(entity_template.stagger_decay_per_tick) &&
        entity_template.stagger_ticks != 0u &&
        entity_template.stagger_ticks <= KERNEL_MAX_STAGGER_TICKS &&
        entity_template.stagger_immunity_ticks <= KERNEL_MAX_STAGGER_TICKS;
}

// A trigger volume is a prop's, and its three triggers come with it: any one
// of them needs the volume and a camp to count, and a camp with no trigger to
// run is a template that says something nothing reads. The collider's own
// shape and purpose are checked with the other collider references.
bool overlap_trigger_is_authorable(const KernelEntityTemplateDefinition& entity_template) {
    const bool any_trigger =
        entity_template.enter_trigger.struct_size != 0u ||
        entity_template.overlap_trigger.struct_size != 0u ||
        entity_template.exit_trigger.struct_size != 0u;
    if (entity_template.overlap_trigger_instigators >
            KernelOverlapInstigators_Players ||
        (entity_template.overlap_trigger_mask & ~KERNEL_COLLISION_MASK_ACTOR) != 0u) {
        return false;
    }
    if (!any_trigger) {
        return entity_template.overlap_trigger_mask == 0u &&
            entity_template.overlap_trigger_instigators == 0u &&
            (entity_template.trigger_collider_template_id == 0u ||
             entity_template.entity_type == KernelEntityType_Prop);
    }
    return entity_template.entity_type == KernelEntityType_Prop &&
        entity_template.trigger_collider_template_id != 0u &&
        entity_template.overlap_trigger_mask != 0u;
}

// A portal sends an actor somewhere it can arrive: a finite destination and a
// unit forward that is level or points down -- an arrival facing up has
// nowhere to go. The exit template is checked with the other references.
bool portal_is_authorable(const KernelEntityTemplateDefinition& entity_template) {
    const KernelPortalDefinition& portal = entity_template.portal;
    if (portal.struct_size == 0u) {
        return portal.exit_entity_template_id == 0u &&
            portal.arrival_grace_ticks == 0u &&
            portal.arrival_immunity_ticks == 0u;
    }
    const auto finite = [](const KernelVec3& value) {
        return std::isfinite(value.x) && std::isfinite(value.y) &&
            std::isfinite(value.z);
    };
    const float length = std::sqrt(
        portal.forward.x * portal.forward.x +
        portal.forward.y * portal.forward.y +
        portal.forward.z * portal.forward.z);
    return portal.struct_size >= sizeof(KernelPortalDefinition) &&
        entity_template.entity_type == KernelEntityType_Prop &&
        finite(portal.destination) && finite(portal.forward) &&
        std::abs(length - 1.0f) < 0.001f && portal.forward.y <= 0.0f;
}

glm::vec3 input_aim_to_world(const KernelPlayerInput& input) {
    glm::vec3 aim{input.aim_dir.x, input.aim_dir.y, input.aim_dir.z};
    if (glm::length(aim) <= 0.0001f) {
        return glm::vec3{1.0f, 0.0f, 0.0f};
    }
    return glm::normalize(aim);
}

std::uint64_t tick_time_us(std::uint32_t tick, float fixed_delta_seconds) {
    return static_cast<std::uint64_t>(
        static_cast<double>(tick) * static_cast<double>(fixed_delta_seconds) *
        1000000.0);
}

std::uint64_t offset_time_us(std::uint64_t time_us, std::int64_t offset_us) {
    if (offset_us >= 0) {
        return time_us + static_cast<std::uint64_t>(offset_us);
    }
    const std::uint64_t absolute_offset =
        static_cast<std::uint64_t>(-offset_us);
    return time_us > absolute_offset ? time_us - absolute_offset : 0;
}

std::int64_t time_delta_us(std::uint64_t lhs, std::uint64_t rhs) {
    if (lhs >= rhs) {
        return static_cast<std::int64_t>(lhs - rhs);
    }
    return -static_cast<std::int64_t>(rhs - lhs);
}

std::uint32_t tick_for_time_us(
    std::uint64_t time_us,
    float fixed_delta_seconds) {
    const double tick =
        static_cast<double>(time_us) /
        (static_cast<double>(fixed_delta_seconds) * 1000000.0);
    return static_cast<std::uint32_t>(tick + 0.0001);
}

bool debug_filter_matches(
    const KernelDebugRecordFilter* filter,
    const KernelDebugInfo& record) {
    if (filter == nullptr) {
        return true;
    }
    if (filter->struct_size < sizeof(KernelDebugRecordFilter)) {
        return false;
    }
    if (filter->record_type_mask != 0 &&
        (filter->record_type_mask & record.record_type) == 0) {
        return false;
    }
    if (filter->min_tick != 0 || filter->max_tick != 0) {
        if (record.tick < filter->min_tick) {
            return false;
        }
        if (filter->max_tick != 0 && record.tick > filter->max_tick) {
            return false;
        }
    }
    if (record.record_type == KernelDebugRecordType_Projectile) {
        const KernelProjectileDebugInfo& projectile = record.data.projectile;
        if (filter->projectile_net_id != 0 &&
            filter->projectile_net_id != projectile.projectile_net_id) {
            return false;
        }
        if (filter->source_net_id != 0 &&
            filter->source_net_id != projectile.owner_net_id) {
            return false;
        }
        if (filter->weapon_id != KERNEL_DEBUG_WILDCARD_U8 &&
            filter->weapon_id != projectile.weapon_id) {
            return false;
        }
        if (filter->motion_model != KERNEL_DEBUG_WILDCARD_U8 &&
            filter->motion_model != projectile.motion_model) {
            return false;
        }
        if (filter->sync_mode != KERNEL_DEBUG_WILDCARD_U8 &&
            filter->sync_mode != projectile.sync_mode) {
            return false;
        }
    }
    if (record.record_type == KernelDebugRecordType_Hit) {
        const KernelHitDebugInfo& hit = record.data.hit;
        if (filter->source_net_id != 0 &&
            filter->source_net_id != hit.source_net_id) {
            return false;
        }
        if (filter->target_net_id != 0 &&
            filter->target_net_id != hit.target_net_id) {
            return false;
        }
        if (filter->weapon_id != KERNEL_DEBUG_WILDCARD_U8 &&
            filter->weapon_id != hit.weapon_id) {
            return false;
        }
    }
    return true;
}

const KernelColliderTemplateDefinition* find_collider_template(
    const std::vector<KernelColliderTemplateDefinition>& templates,
    std::uint32_t template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [template_id](const KernelColliderTemplateDefinition& collider_template) {
            return collider_template.template_id == template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

const KernelProjectileTemplateDefinition* find_projectile_template(
    const std::vector<KernelProjectileTemplateDefinition>& templates,
    std::uint32_t projectile_template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [projectile_template_id](
            const KernelProjectileTemplateDefinition& projectile_template) {
            return projectile_template.projectile_template_id == projectile_template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

bool valid_throw_trajectory(
    const std::vector<KernelProjectileTemplateDefinition>& templates,
    std::uint32_t projectile_template_id) {
    const KernelProjectileTemplateDefinition* projectile_template =
        find_projectile_template(templates, projectile_template_id);
    if (projectile_template == nullptr) return false;
    const KernelProjectileMechanicsDefinition& mechanics =
        projectile_template->mechanics;
    return mechanics.projectile_type == KernelProjectileType_Standard &&
        (mechanics.motion_model == KernelProjectileMotionModel_Linear ||
         mechanics.motion_model == KernelProjectileMotionModel_Parabolic) &&
        std::isfinite(mechanics.speed) && mechanics.speed > 0.0f &&
        std::isfinite(mechanics.gravity.x) &&
        std::isfinite(mechanics.gravity.y) &&
        std::isfinite(mechanics.gravity.z);
}

bool valid_throw_collider(
    const KernelColliderTemplateDefinition* collider_template) {
    return collider_template != nullptr &&
        (collider_template->purpose_flags & KernelColliderPurpose_Hit) != 0u &&
        (collider_template->shape_type == KernelColliderShapeType_Aabb ||
         collider_template->shape_type ==
             KernelColliderShapeType_OrientedBox ||
         collider_template->shape_type == KernelColliderShapeType_Sphere ||
         collider_template->shape_type == KernelColliderShapeType_Capsule);
}

const KernelActorTemplateDefinition* find_actor_template(
    const std::vector<KernelActorTemplateDefinition>& templates,
    std::uint32_t actor_template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [actor_template_id](const KernelActorTemplateDefinition& actor_template) {
            return actor_template.actor_template_id == actor_template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

const KernelEntityTemplateDefinition* find_entity_template(
    const std::vector<KernelEntityTemplateDefinition>& templates,
    std::uint32_t entity_template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [entity_template_id](const KernelEntityTemplateDefinition& entity_template) {
            return entity_template.entity_template_id == entity_template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

const RuntimeSkeletonAsset* find_skeleton_asset(
    const std::vector<RuntimeSkeletonAsset>& assets,
    std::uint32_t skeleton_asset_id) {
    const auto found = std::find_if(
        assets.begin(),
        assets.end(),
        [skeleton_asset_id](const RuntimeSkeletonAsset& asset) {
            return asset.skeleton_asset_id == skeleton_asset_id;
        });
    return found == assets.end() ? nullptr : &*found;
}

glm::vec3 collider_template_half_extents(
    const KernelColliderTemplateDefinition& collider_template) {
    return glm::vec3{
        collider_template.shape_params.x,
        collider_template.shape_params.y,
        collider_template.shape_params.z,
    };
}

float collider_template_radius(
    const KernelColliderTemplateDefinition& collider_template) {
    return collider_template.shape_type == KernelColliderShapeType_Capsule ||
            collider_template.shape_type == KernelColliderShapeType_Cylinder
        ? collider_template.shape_params.y
        : collider_template.shape_params.x;
}

// The box bounding a collider template, for volumes that are boxes whatever the
// shape is -- a history hitbox. Zero for shapes it does not size.
glm::vec3 collider_template_bounding_half_extents(
    const KernelColliderTemplateDefinition& collider_template) {
    switch (collider_template.shape_type) {
        case KernelColliderShapeType_Aabb:
        case KernelColliderShapeType_OrientedBox:
            return collider_template_half_extents(collider_template);
        case KernelColliderShapeType_Sphere:
            return glm::vec3{collider_template.shape_params.x};
        case KernelColliderShapeType_Cylinder:
            return glm::vec3{
                collider_template.shape_params.y,
                collider_template.shape_params.x,
                collider_template.shape_params.y};
        default:
            return glm::vec3{0.0f};
    }
}

float collider_template_cone_range(
    const KernelColliderTemplateDefinition& collider_template) {
    return collider_template.shape_params.x;
}

float collider_template_cone_fov_degrees(
    const KernelColliderTemplateDefinition& collider_template) {
    return collider_template.shape_params.y;
}

KernelVec4 collider_instance_shape_params(const ColliderInstance& collider) {
    if (collider.shape_type == ColliderShapeType::kSphere) {
        return KernelVec4{collider.radius, 0.0f, 0.0f, 0.0f};
    }
    if (collider.shape_type == ColliderShapeType::kSegment) {
        const float length =
            glm::length(collider.segment_end - collider.segment_start);
        return KernelVec4{length, collider.radius, 0.0f, 0.0f};
    }
    if (collider.shape_type == ColliderShapeType::kCapsule ||
        collider.shape_type == ColliderShapeType::kCylinder) {
        return KernelVec4{
            collider.capsule_half_height,
            collider.radius,
            0.0f,
            0.0f};
    }
    return KernelVec4{
        collider.half_extents.x,
        collider.half_extents.y,
        collider.half_extents.z,
        0.0f,
    };
}

std::vector<std::uint32_t> spawned_projectile_ids(
    const KernelActionTriggerDefinition& trigger) {
    std::vector<std::uint32_t> ids;
    if (trigger.action_count == 0u) {
        if (trigger.action_type ==
            KernelEntityTriggerActionType_SpawnProjectile) {
            ids.push_back(trigger.spawn_projectile_template_id);
        }
        return ids;
    }
    ids.reserve(trigger.action_count);
    for (std::uint32_t index = 0;
         index < trigger.action_count &&
         index < KERNEL_MAX_ACTION_GRAPH_ACTIONS;
         ++index) {
        if (trigger.actions[index].action_type ==
            KernelEntityTriggerActionType_SpawnProjectile) {
            ids.push_back(
                trigger.actions[index].spawn_projectile_template_id);
        }
    }
    return ids;
}

bool spawned_entities_exist(
    const KernelActionTriggerDefinition& trigger,
    const std::vector<KernelEntityTemplateDefinition>& templates) {
    for (std::uint32_t index = 0;
         index < trigger.action_count && index < KERNEL_MAX_ACTION_GRAPH_ACTIONS;
         ++index) {
        const KernelActionDefinition& action = trigger.actions[index];
        if (action.action_type == KernelEntityTriggerActionType_SpawnEntity &&
            find_entity_template(templates, action.spawn_entity_template_id) ==
                nullptr) {
            return false;
        }
    }
    return true;
}

bool projectile_trigger_is_valid(
    const KernelActionTriggerDefinition& trigger,
    const std::vector<KernelProjectileTemplateDefinition>& templates) {
    if (trigger.struct_size == 0u) {
        return true;
    }
    if (trigger.struct_size < sizeof(KernelActionTriggerDefinition) ||
        trigger.action_count > KERNEL_MAX_ACTION_GRAPH_ACTIONS) {
        return false;
    }
    const std::vector<std::uint32_t> spawned_ids =
        spawned_projectile_ids(trigger);
    const std::uint32_t expected_count = trigger.action_count == 0u
        ? (trigger.action_type == KernelEntityTriggerActionType_None ? 0u : 1u)
        : trigger.action_count;
    // Only the spawn actions have to name a projectile. Requiring every action
    // to be one rejected the impulse-on-impact triggers an area effect authors
    // (rocket_explosion), even though simulate_projectiles implements exactly
    // that -- the shape of the trigger is checked by validate_projectile_
    // mechanics, and this function only owns the spawn references.
    for (std::uint32_t index = 0; index < expected_count; ++index) {
        const std::uint32_t condition_type = trigger.action_count == 0u
            ? trigger.condition_type
            : trigger.actions[index].condition_type;
        if (condition_type > KernelActionConditionType_EventHasTarget) {
            return false;
        }
    }
    return std::all_of(
        spawned_ids.begin(),
        spawned_ids.end(),
        [&](std::uint32_t id) {
            return id != 0u && find_projectile_template(templates, id) != nullptr;
        });
}

bool projectile_template_has_trigger_cycle(
    const std::vector<KernelProjectileTemplateDefinition>& templates,
    std::uint32_t projectile_template_id,
    std::unordered_set<std::uint32_t>* path) {
    if (projectile_template_id == 0u || path == nullptr) {
        return false;
    }
    if (!path->insert(projectile_template_id).second) {
        return true;
    }
    const KernelProjectileTemplateDefinition* projectile_template =
        find_projectile_template(templates, projectile_template_id);
    if (projectile_template != nullptr) {
        const KernelProjectileMechanicsDefinition& mechanics =
            projectile_template->mechanics;
        for (const KernelActionTriggerDefinition* trigger : {
                 &mechanics.projectile_impact_trigger,
                 &mechanics.expired_trigger,
             }) {
            for (const std::uint32_t next_id :
                 spawned_projectile_ids(*trigger)) {
                if (projectile_template_has_trigger_cycle(
                        templates, next_id, path)) {
                    return true;
                }
            }
        }
    }
    path->erase(projectile_template_id);
    return false;
}

bool projectile_template_has_trigger_cycle(
    const std::vector<KernelProjectileTemplateDefinition>& templates,
    std::uint32_t projectile_template_id) {
    std::unordered_set<std::uint32_t> path;
    return projectile_template_has_trigger_cycle(
        templates, projectile_template_id, &path);
}

ColliderShapeType to_collider_shape_type(std::uint8_t shape_type) {
    if (shape_type == KernelColliderShapeType_Sphere) {
        return ColliderShapeType::kSphere;
    }
    if (shape_type == KernelColliderShapeType_OrientedBox) {
        return ColliderShapeType::kOrientedBox;
    }
    if (shape_type == KernelColliderShapeType_Segment) {
        return ColliderShapeType::kSegment;
    }
    if (shape_type == KernelColliderShapeType_Cone) {
        return ColliderShapeType::kCone;
    }
    if (shape_type == KernelColliderShapeType_Capsule) {
        return ColliderShapeType::kCapsule;
    }
    if (shape_type == KernelColliderShapeType_Cylinder) {
        return ColliderShapeType::kCylinder;
    }
    return ColliderShapeType::kAabb;
}

std::uint8_t to_kernel_collider_shape_type(ColliderShapeType shape_type) {
    switch (shape_type) {
        case ColliderShapeType::kSphere:
            return KernelColliderShapeType_Sphere;
        case ColliderShapeType::kOrientedBox:
            return KernelColliderShapeType_OrientedBox;
        case ColliderShapeType::kSegment:
            return KernelColliderShapeType_Segment;
        case ColliderShapeType::kCone:
            return KernelColliderShapeType_Cone;
        case ColliderShapeType::kCapsule:
            return KernelColliderShapeType_Capsule;
        case ColliderShapeType::kCylinder:
            return KernelColliderShapeType_Cylinder;
        case ColliderShapeType::kAabb:
        default:
            return KernelColliderShapeType_Aabb;
    }
}

ColliderWorldBounds collider_world_bounds(const ColliderInstance& collider);

// The one rule that turns a solved bone frame into a collider, shared verbatim
// by the authoritative path and the client's follower path.
//
// It is deliberately a free function taking the root explicitly, rather than
// two methods reading two different transforms. The whole argument for spending
// zero snapshot bytes on limbs is that both sides derive them the same way from
// the same inputs; if the derivation lived twice, that would be a claim about
// two pieces of code staying in step rather than a property of one.
//
// The root to pass is the one the solve itself used and published --
// last_root_position and applied_root_rotation -- not the entity's current
// transform. They are equal today on both sides, but the published pair is what
// the feet were actually placed with, so it cannot drift out from under the
// colliders.
ColliderInstance make_limb_collider(
    NetId entity_net_id,
    EntityType entity_type,
    ActorType actor_type,
    const KernelSkeletonColliderDefinition& limb,
    const SolvedColliderPose& pose,
    std::span<const KernelBoneLocalTransform> bind_pose,
    const glm::vec3& root_position,
    const glm::quat& root_rotation) {
    // Half the bone's own rest scale, which is where the size lives; the solved
    // rotation had that scale divided out, so it has to come back in here or
    // the box would be a unit cube in the right place.
    const glm::vec3 half_extents =
        locomotion_collider_half_extents(bind_pose, limb);
    ColliderInstance collider{};
    collider.collider_template_id = 0u;
    collider.owner_net_id = entity_net_id;
    collider.entity_net_id = entity_net_id;
    collider.entity_type = entity_type;
    collider.actor_type = actor_type;
    collider.shape_type = to_collider_shape_type(limb.shape_type);
    collider.purpose_flags = limb.purpose_flags;
    collider.layer_mask = limb.layer_mask;
    collider.hit_zone = limb.hit_zone;
    collider.local_center = pose.local_position;
    collider.local_rotation = pose.local_rotation;
    collider.world_rotation = root_rotation * collider.local_rotation;
    collider.world_center =
        root_position + root_rotation * collider.local_center;
    collider.half_extents = half_extents;
    // A sphere limb is validated uniform at catalog load, so any axis is the
    // radius.
    collider.radius = half_extents.x;
    collider.world_bounds = collider_world_bounds(collider);
    return collider;
}

// A body box is keyed in the collider registry as a bone is, past any index a
// rig's bones reach, so everything that finds an actor's bones -- the rewound
// frame, the despawn -- finds these.
constexpr std::uint32_t kBodyBoxBoneIndexBase = 0x40000000u;

// One of an actor's body boxes where the actor stands: what make_limb_collider
// is to a bone, and shared by the authority and the client the same way.
ColliderInstance make_body_box_collider(
    NetId entity_net_id,
    EntityType entity_type,
    ActorType actor_type,
    std::uint32_t layer_mask,
    const KernelBodyBoxDefinition& box,
    const glm::vec3& root_position,
    const glm::quat& root_rotation) {
    ColliderInstance collider{};
    collider.owner_net_id = entity_net_id;
    collider.entity_net_id = entity_net_id;
    collider.entity_type = entity_type;
    collider.actor_type = actor_type;
    collider.shape_type = ColliderShapeType::kOrientedBox;
    collider.purpose_flags =
        KernelColliderPurpose_Limb | KernelColliderPurpose_Hit;
    collider.layer_mask = layer_mask;
    collider.hit_zone = box.hit_zone;
    collider.local_center = from_kernel_vec3(box.center);
    collider.world_rotation = root_rotation;
    collider.world_center = root_position + root_rotation * collider.local_center;
    collider.half_extents = from_kernel_vec3(box.half_extents);
    collider.world_bounds = collider_world_bounds(collider);
    return collider;
}

// Whether a template's body boxes can be what it is hit on: an actor with no
// bone colliders, whose collider template is bounds holding every box. A
// rewound shot only tests the boxes once it is inside the bounds. Checked here
// once; the boxes never move relative to the bounds.
bool body_boxes_are_authorable(
    const KernelEntityTemplateDefinition& entity_template,
    const KernelColliderTemplateDefinition* bounds) {
    if (entity_template.body_box_count == 0u) {
        return true;
    }
    if (entity_template.body_box_count > KERNEL_MAX_BODY_BOXES ||
        entity_template.entity_type != KernelEntityType_Actor ||
        entity_template.skeleton.collider_count != 0u || bounds == nullptr ||
        bounds->purpose_flags != KernelColliderPurpose_Bounds) {
        return false;
    }
    constexpr float kSlack = 0.001f;
    for (std::uint32_t index = 0; index < entity_template.body_box_count; ++index) {
        const glm::vec3 center =
            from_kernel_vec3(entity_template.body_boxes[index].center);
        const glm::vec3 half =
            from_kernel_vec3(entity_template.body_boxes[index].half_extents);
        const glm::vec3 offset = center - from_kernel_vec3(bounds->center);
        const glm::vec3 room{
            bounds->shape_params.x, bounds->shape_params.y, bounds->shape_params.z};
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(center[axis]) || !std::isfinite(half[axis]) ||
                !(half[axis] > 0.0f) ||
                std::abs(offset[axis]) + half[axis] > room[axis] + kSlack) {
                return false;
            }
        }
    }
    return true;
}

ColliderWorldBounds collider_world_bounds(const ColliderInstance& collider) {
    if (collider.shape_type == ColliderShapeType::kSegment) {
        const glm::vec3 min_corner =
            glm::min(collider.segment_start, collider.segment_end);
        const glm::vec3 max_corner =
            glm::max(collider.segment_start, collider.segment_end);
        return ColliderWorldBounds{
            (min_corner + max_corner) * 0.5f,
            (max_corner - min_corner) * 0.5f + glm::vec3{collider.radius},
        };
    }
    if (collider.shape_type == ColliderShapeType::kSphere) {
        return ColliderWorldBounds{
            collider.world_center,
            glm::vec3{std::max(0.0f, collider.radius)},
        };
    }
    if (collider.shape_type == ColliderShapeType::kCapsule) {
        return ColliderWorldBounds{
            collider.world_center,
            glm::vec3{
                collider.radius,
                collider.capsule_half_height + collider.radius,
                collider.radius},
        };
    }
    if (collider.shape_type == ColliderShapeType::kCylinder) {
        return ColliderWorldBounds{
            collider.world_center,
            glm::vec3{
                collider.radius,
                collider.capsule_half_height,
                collider.radius},
        };
    }
    return ColliderWorldBounds{
        collider.world_center,
        glm::abs(collider.half_extents),
    };
}

// What a beam actually occupies. simulate_beams sweeps a sphere from the beam
// origin along the aim, so the shape that describes it is a segment carrying a
// radius -- a capsule -- not the oriented box the template authors it as. The
// box stays the authority on how long and how wide (apply_projectile_mechanics
// converts its half_extents into beam length/radius); it is simply not where
// the beam is. Placed as authored it would sit centred on the muzzle, half of
// it behind the shooter, and world-axis aligned, because a projectile's
// transform rotation is only written for beams and only by simulate_beams.
void apply_beam_collider_geometry(
    const ProjectileBeamRuntime& beam,
    ColliderInstance* collider) {
    collider->shape_type = ColliderShapeType::kSegment;
    collider->segment_start = beam.origin;
    collider->segment_end = beam.origin + beam.direction * beam.length;
    collider->radius = beam.radius;
    collider->half_extents = glm::vec3{0.0f, 0.0f, 0.0f};
    collider->local_center = glm::vec3{0.0f, 0.0f, 0.0f};
    collider->local_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    // Endpoints are world space, so the segment needs no orientation of its
    // own. Leaving a stale rotation here would not move it, but it would be a
    // lie for anything that reads world_rotation back.
    collider->world_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    collider->world_center =
        (collider->segment_start + collider->segment_end) * 0.5f;
}

const EntitySnapshot* find_snapshot_entity(
    const WorldSnapshot& snapshot,
    NetId net_id) {
    const auto found = std::find_if(
        snapshot.entities.begin(),
        snapshot.entities.end(),
        [net_id](const EntitySnapshot& entity) {
            return entity.net_id == net_id;
        });
    if (found == snapshot.entities.end()) {
        return nullptr;
    }
    return &(*found);
}

// Folds one packet of a tick into what has arrived of it so far. The same net
// id in both is the same record twice -- a repeated packet -- and the newer
// copy stands; the header is the tick's and is shared by every packet of it.
void merge_snapshot_part(const WorldSnapshot& part, WorldSnapshot* into) {
    for (const EntitySnapshot& entity : part.entities) {
        const auto existing = std::find_if(
            into->entities.begin(),
            into->entities.end(),
            [&entity](const EntitySnapshot& candidate) {
                return candidate.net_id == entity.net_id;
            });
        if (existing != into->entities.end()) {
            *existing = entity;
        } else {
            into->entities.push_back(entity);
        }
    }
}

constexpr std::uint32_t kKernelServerEntityStateBaseSize =
    offsetof(KernelServerEntityState, active_weapon_slot);

KernelServerEntityState to_server_entity_state(
    const World& world,
    entt::entity entity,
    std::uint32_t current_tick) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(KernelServerEntityState);

    const NetworkIdentity& identity = world.registry().get<NetworkIdentity>(entity);
    const EntityKind& kind = world.registry().get<EntityKind>(entity);
    const Transform& transform = world.registry().get<Transform>(entity);
    state.net_id = identity.net_id;
    state.entity_type = static_cast<std::uint16_t>(kind.type);
    state.actor_type = static_cast<std::uint16_t>(kind.actor_type);
    if (world.registry().all_of<ActorTemplateRef>(entity)) {
        state.actor_template_id =
            world.registry().get<ActorTemplateRef>(entity).actor_template_id;
    }
    if (world.registry().all_of<EntityTemplateRef>(entity)) {
        state.entity_template_id =
            world.registry().get<EntityTemplateRef>(entity).entity_template_id;
    }
    if (world.registry().all_of<ItemTemplateRef>(entity)) {
        state.item_template_id =
            world.registry().get<ItemTemplateRef>(entity).item_template_id;
    }
    if (world.registry().all_of<ItemInstanceRef>(entity)) {
        state.item_instance_id =
            world.registry().get<ItemInstanceRef>(entity).item_instance_id;
    }
    if (world.registry().all_of<PropWorldMode>(entity)) {
        state.world_item_mode = static_cast<std::uint8_t>(
            world.registry().get<PropWorldMode>(entity).mode);
    }
    if (world.registry().all_of<CarriedBy>(entity)) {
        state.carrier_entity_id =
            world.registry().get<CarriedBy>(entity).carrier_entity_id;
    }
    state.owner_peer = identity.owner_peer;
    state.position = to_kernel_vec3(transform.position);
    state.rotation = to_kernel_quat(transform.rotation);
    state.valid = 1u;

    if (world.registry().all_of<Velocity>(entity)) {
        state.velocity =
            to_kernel_vec3(world.registry().get<Velocity>(entity).linear);
    }
    if (world.registry().all_of<Health>(entity)) {
        const Health& health = world.registry().get<Health>(entity);
        state.hp = health.hp;
        state.max_hp = health.max_hp;
    }
    state.visual_flags = derived_visual_flags(world, entity);
    if (world.registry().all_of<ReplicationState>(entity)) {
        const ReplicationState& replication =
            world.registry().get<ReplicationState>(entity);
        state.animation_state = replication.animation_state;
        state.visual_flags |= replication.visual_flags;
    }
    state.visual_flags &= ~kVisualFlagFiring;
    if (world.registry().all_of<WeaponState>(entity)) {
        const WeaponState& weapon = world.registry().get<WeaponState>(entity);
        state.active_weapon_slot = weapon.active_weapon_slot;
        state.weapon_slot_count = weapon.weapon_slot_count;
        for (std::size_t slot = 0; slot < kWeaponSlotCount; ++slot) {
            state.weapon_ids[slot] = weapon.weapon_ids[slot];
            state.ammo[slot] = weapon.ammo[slot];
            state.reserve_magazines[slot] = weapon.reserve_magazines[slot];
        }
        state.is_reloading = weapon.is_reloading ? 1u : 0u;
        state.reload_remaining_ticks = 0u;
    }
    state.action.struct_size = sizeof(KernelActionRuntimeView);
    if (world.registry().all_of<ActionRuntimeState>(entity)) {
        const ActionRuntimeState& action =
            world.registry().get<ActionRuntimeState>(entity);
        state.action.action_template_id = action.action_template_id;
        state.action.action_instance_id = action.action_instance_id;
        state.action.phase = action.phase;
        state.action.start_tick = action.start_tick;
        state.action.commit_count = action.commit_count;
        if (action.binding_id == KernelActionBinding_PrimaryFire &&
            action.phase == KernelActionPhase_Active) {
            state.visual_flags |= kVisualFlagFiring;
        }
        if (action.binding_id == KernelActionBinding_Reload &&
            action.phase != KernelActionPhase_None &&
            action.next_commit_tick > current_tick) {
            state.reload_remaining_ticks = action.next_commit_tick - current_tick;
        }
    }
    state.aim_direction = KernelVec3{1.0f, 0.0f, 0.0f};
    if (world.registry().all_of<ActionInputState>(entity)) {
        state.aim_direction = to_kernel_vec3(
            world.registry().get<ActionInputState>(entity).aim_direction);
    }
    return state;
}

bool write_server_entity_state(
    const World& world,
    entt::entity entity,
    std::uint32_t current_tick,
    KernelServerEntityState* out_state) {
    if (out_state == nullptr ||
        out_state->struct_size < kKernelServerEntityStateBaseSize) {
        return false;
    }
    const std::uint32_t requested_size = out_state->struct_size;
    const KernelServerEntityState state =
        to_server_entity_state(world, entity, current_tick);
    std::memcpy(
        out_state,
        &state,
        std::min<std::uint32_t>(requested_size, sizeof(KernelServerEntityState)));
    return true;
}

std::uint32_t history_frame_count(const TickConfig& config) {
    const TickConfig tick = with_tick_defaults(config);
    const std::uint64_t history_tick_numerator =
        static_cast<std::uint64_t>(tick.server_tick_rate) * tick.history_ms;
    const std::uint64_t history_ticks =
        (history_tick_numerator + 999u) / 1000u;
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(1u, history_ticks));
}

std::uint32_t action_graph_dedup_retention_ticks(const TickConfig& config) {
    const std::uint64_t horizon = history_frame_count(config);
    const std::uint64_t retention = horizon + 1u;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
        retention, std::numeric_limits<std::uint32_t>::max() / 2u));
}

ProjectileMotionModel to_projectile_motion_model(std::uint8_t motion_model) {
    if (motion_model == KernelProjectileMotionModel_Homing) {
        return ProjectileMotionModel::kHoming;
    }
    if (motion_model == KernelProjectileMotionModel_Parabolic) {
        return ProjectileMotionModel::kParabolic;
    }
    return ProjectileMotionModel::kLinear;
}

std::uint8_t to_kernel_projectile_motion_model(ProjectileMotionModel motion_model) {
    if (motion_model == ProjectileMotionModel::kHoming) {
        return KernelProjectileMotionModel_Homing;
    }
    if (motion_model == ProjectileMotionModel::kParabolic) {
        return KernelProjectileMotionModel_Parabolic;
    }
    return KernelProjectileMotionModel_Linear;
}

HomingMode to_homing_mode(std::uint8_t homing_mode) {
    return homing_mode == KernelHomingMode_FireAndForget
               ? HomingMode::kFireAndForget
               : HomingMode::kFireAndForget;
}

std::uint8_t to_kernel_homing_mode(HomingMode homing_mode) {
    switch (homing_mode) {
        case HomingMode::kFireAndForget:
        default:
            return KernelHomingMode_FireAndForget;
    }
}

ProjectileSyncMode to_projectile_sync_mode(std::uint8_t sync_mode) {
    if (sync_mode == KernelProjectileSyncMode_LocalPredictedDeterministic) {
        return ProjectileSyncMode::kLocalPredictedDeterministic;
    }
    if (sync_mode == KernelProjectileSyncMode_ServerSnapshotOnly) {
        return ProjectileSyncMode::kServerSnapshotOnly;
    }
    return ProjectileSyncMode::kHybridDeterministicThenSnapshot;
}

bool is_ground_following(const RuntimeProjectileTemplate& projectile_template) {
    return projectile_template.projectile_type == ProjectileType::kAreaEffect &&
           projectile_template.area_ground_follow.enabled;
}

std::uint8_t to_kernel_projectile_sync_mode(ProjectileSyncMode sync_mode) {
    switch (sync_mode) {
        case ProjectileSyncMode::kLocalPredictedDeterministic:
            return KernelProjectileSyncMode_LocalPredictedDeterministic;
        case ProjectileSyncMode::kServerSnapshotOnly:
            return KernelProjectileSyncMode_ServerSnapshotOnly;
        case ProjectileSyncMode::kHybridDeterministicThenSnapshot:
        default:
            return KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
    }
}

std::uint8_t to_kernel_guidance_phase(MissileGuidancePhase phase) {
    switch (phase) {
        case MissileGuidancePhase::kGuided:
            return KernelMissileGuidancePhase_Guided;
        case MissileGuidancePhase::kLostTarget:
            return KernelMissileGuidancePhase_LostTarget;
        case MissileGuidancePhase::kExpired:
            return KernelMissileGuidancePhase_Expired;
        case MissileGuidancePhase::kBoost:
        default:
            return KernelMissileGuidancePhase_Boost;
    }
}

ProjectileHitResponse to_projectile_hit_response(std::uint8_t hit_response) {
    if (hit_response == KernelProjectileHitResponse_Continue) {
        return ProjectileHitResponse::kContinue;
    }
    if (hit_response == KernelProjectileHitResponse_Bounce) {
        return ProjectileHitResponse::kBounce;
    }
    if (hit_response == KernelProjectileHitResponse_Attach) {
        return ProjectileHitResponse::kAttach;
    }
    return ProjectileHitResponse::kDestroy;
}

std::uint8_t to_kernel_projectile_hit_response(
    ProjectileHitResponse hit_response) {
    switch (hit_response) {
        case ProjectileHitResponse::kContinue:
            return KernelProjectileHitResponse_Continue;
        case ProjectileHitResponse::kBounce:
            return KernelProjectileHitResponse_Bounce;
        case ProjectileHitResponse::kAttach:
            return KernelProjectileHitResponse_Attach;
        case ProjectileHitResponse::kDestroy:
        default:
            return KernelProjectileHitResponse_Destroy;
    }
}

ProjectileDamageShape to_projectile_damage_shape(std::uint8_t damage_shape) {
    if (damage_shape == KernelProjectileDamageShape_None) {
        return ProjectileDamageShape::kNone;
    }
    if (damage_shape == KernelProjectileDamageShape_PiercingSegment) {
        return ProjectileDamageShape::kPiercingSegment;
    }
    return ProjectileDamageShape::kDirectHit;
}

ProjectileType to_projectile_type(std::uint8_t projectile_type) {
    if (projectile_type == KernelProjectileType_AreaEffect) {
        return ProjectileType::kAreaEffect;
    }
    if (projectile_type == KernelProjectileType_Beam) {
        return ProjectileType::kBeam;
    }
    return ProjectileType::kStandard;
}

std::uint8_t to_kernel_projectile_type(ProjectileType projectile_type) {
    switch (projectile_type) {
        case ProjectileType::kAreaEffect:
            return KernelProjectileType_AreaEffect;
        case ProjectileType::kBeam:
            return KernelProjectileType_Beam;
        case ProjectileType::kStandard:
        default:
            return KernelProjectileType_Standard;
    }
}

ProjectileDamageFalloff to_projectile_damage_falloff(std::uint8_t damage_falloff) {
    if (damage_falloff == KernelProjectileDamageFalloff_Linear) {
        return ProjectileDamageFalloff::kLinear;
    }
    return ProjectileDamageFalloff::kNone;
}

ProjectileCollisionQueryMode to_projectile_collision_query_mode(
    std::uint8_t collision_query_mode) {
    if (collision_query_mode == KernelProjectileCollisionQueryMode_Overlap) {
        return ProjectileCollisionQueryMode::kOverlap;
    }
    if (collision_query_mode == KernelProjectileCollisionQueryMode_Sweep) {
        return ProjectileCollisionQueryMode::kSweep;
    }
    if (collision_query_mode == KernelProjectileCollisionQueryMode_Ray) {
        return ProjectileCollisionQueryMode::kRay;
    }
    return ProjectileCollisionQueryMode::kAuto;
}

std::uint8_t to_kernel_projectile_damage_shape(
    ProjectileDamageShape damage_shape) {
    switch (damage_shape) {
        case ProjectileDamageShape::kNone:
            return KernelProjectileDamageShape_None;
        case ProjectileDamageShape::kPiercingSegment:
            return KernelProjectileDamageShape_PiercingSegment;
        case ProjectileDamageShape::kDirectHit:
        default:
            return KernelProjectileDamageShape_DirectHit;
    }
}

ProjectileCollisionGeometry projectile_collision_geometry_from_template(
    const KernelColliderTemplateDefinition& collider_template) {
    ProjectileCollisionGeometry geometry{};
    geometry.shape_type = to_collider_shape_type(collider_template.shape_type);
    geometry.center = from_kernel_vec3(collider_template.center);
    geometry.half_extents = collider_template_half_extents(collider_template);
    geometry.radius = collider_template_radius(collider_template);
    if (collider_template.shape_type == KernelColliderShapeType_Segment) {
        // A segment's thickness is the one shape value the query can use; its
        // reach comes from how far the projectile travelled, not from here.
        geometry.radius = collider_template.shape_params.y;
    }
    return geometry;
}

RuntimeProjectileTemplate to_runtime_projectile_template(
    const KernelProjectileTemplateDefinition& definition,
    const KernelColliderTemplateDefinition* collider_template) {
    RuntimeProjectileTemplate projectile_template{};
    const KernelProjectileMechanicsDefinition& mechanics = definition.mechanics;
    projectile_template.projectile_template_id = definition.projectile_template_id;
    projectile_template.projectile_type =
        to_projectile_type(mechanics.projectile_type);
    projectile_template.motion_model =
        to_projectile_motion_model(mechanics.motion_model);
    projectile_template.sync_mode =
        to_projectile_sync_mode(mechanics.sync_mode);
    projectile_template.hit_response =
        to_projectile_hit_response(mechanics.hit_response);
    projectile_template.damage_shape =
        to_projectile_damage_shape(mechanics.damage_shape);
    projectile_template.damage_falloff =
        to_projectile_damage_falloff(mechanics.damage_falloff);
    projectile_template.collision_query_mode =
        to_projectile_collision_query_mode(mechanics.collision_query_mode);
    projectile_template.damage = mechanics.damage;
    projectile_template.stagger = mechanics.stagger_authored != 0u
        ? mechanics.stagger
        : kStaggerDerivedFromDamage;
    projectile_template.speed = mechanics.speed;
    projectile_template.lifetime_ticks = mechanics.lifetime_ticks;
    projectile_template.gravity = from_kernel_vec3(mechanics.gravity);
    projectile_template.collider_template_id = mechanics.collider_template_id;
    if (collider_template != nullptr) {
        projectile_template.has_collision_geometry = true;
        projectile_template.collision_geometry =
            projectile_collision_geometry_from_template(*collider_template);
        // One rule, the collider's: a sphere's radius, a cylinder's radius.
        // A box has none, and game_server refuses one under an area effect.
        // An authored area_effect.radius below still wins, for a host that
        // builds its mechanics without a catalog compiler.
        projectile_template.area_radius =
            collider_template_radius(*collider_template);
    }
    projectile_template.collision_mask = mechanics.collision_mask;
    projectile_template.max_hit_count = mechanics.max_hit_count;
    if (const auto binding = compile_action_trigger_definition(
            TriggerEventType::kProjectileImpact,
            mechanics.projectile_impact_trigger)) {
        projectile_template.projectile_impact_binding = std::move(*binding);
    }
    if (const auto binding = compile_action_trigger_definition(
            TriggerEventType::kExpired,
            mechanics.expired_trigger)) {
        projectile_template.expired_binding = std::move(*binding);
    }
    if (mechanics.area_effect.lifetime_ticks > 0u) {
        projectile_template.lifetime_ticks = mechanics.area_effect.lifetime_ticks;
    }
    projectile_template.damage_interval_ticks =
        mechanics.area_effect.damage_interval_ticks;
    if (mechanics.area_effect.radius > 0.0f) {
        projectile_template.area_radius = mechanics.area_effect.radius;
    }
    if (mechanics.area_effect.damage_per_interval > 0u) {
        projectile_template.damage = mechanics.area_effect.damage_per_interval;
    }
    if (mechanics.area_effect.collision_mask != 0u) {
        projectile_template.collision_mask = mechanics.area_effect.collision_mask;
    }
    projectile_template.area_hit_instigator =
        mechanics.area_effect.hit_instigator != 0u;
    projectile_template.area_motion_collision_mask =
        mechanics.area_effect.motion_collision_mask;
    projectile_template.area_shape =
        mechanics.area_effect.shape == KernelAreaEffectShape_Cylinder
            ? AreaEffectShape::kCylinder
            : AreaEffectShape::kSphere;
    projectile_template.area_half_height = mechanics.area_effect.half_height;
    if (mechanics.area_effect.motion == KernelAreaEffectMotion_GroundFollow) {
        projectile_template.area_ground_follow = AreaEffectGroundFollow{
            true,
            mechanics.area_effect.hover_height,
            mechanics.area_effect.max_slope_degrees,
            mechanics.area_effect.step_up,
            mechanics.area_effect.probe_depth,
        };
    }
    projectile_template.beam_length = mechanics.beam.length;
    projectile_template.beam_radius = mechanics.beam.radius;
    if (projectile_template.has_collision_geometry &&
        (projectile_template.collision_geometry.shape_type == ColliderShapeType::kAabb ||
         projectile_template.collision_geometry.shape_type ==
             ColliderShapeType::kOrientedBox)) {
        projectile_template.beam_length =
            projectile_template.collision_geometry.half_extents.z * 2.0f;
        projectile_template.beam_radius = std::max(
            projectile_template.collision_geometry.half_extents.x,
            projectile_template.collision_geometry.half_extents.y);
    }
    if (mechanics.beam.damage_per_tick > 0u) {
        projectile_template.damage = mechanics.beam.damage_per_tick;
    }
    if (mechanics.beam.lifetime_ticks > 0u) {
        projectile_template.lifetime_ticks = mechanics.beam.lifetime_ticks;
    }
    if (mechanics.beam.collision_mask != 0u) {
        projectile_template.collision_mask = mechanics.beam.collision_mask;
    }
    projectile_template.homing_mode = to_homing_mode(mechanics.homing.homing_mode);
    projectile_template.homing_boost_ticks = mechanics.homing.boost_ticks;
    projectile_template.homing_lock_on_range = mechanics.homing.lock_on_range;
    projectile_template.homing_lose_target_range =
        mechanics.homing.lose_target_range;
    projectile_template.homing_lock_cone_degrees =
        mechanics.homing.lock_cone_degrees;
    projectile_template.homing_max_turn_degrees_per_tick =
        mechanics.homing.max_turn_degrees_per_tick;
    projectile_template.homing_acceleration = mechanics.homing.acceleration;
    projectile_template.homing_max_speed = mechanics.homing.max_speed;
    projectile_template.bounce_up_speed = mechanics.bounce.up_speed;
    projectile_template.bounce_horizontal_speed =
        mechanics.bounce.horizontal_speed;
    projectile_template.derived =
        mechanics.replication == KernelProjectileReplication_Derived;
    if (mechanics.launch.struct_size != 0u &&
        mechanics.launch.launch_type == KernelProjectileLaunchType_Descent) {
        projectile_template.launch_type = ProjectileLaunchType::kDescent;
        projectile_template.launch_elevation_min_degrees =
            mechanics.launch.elevation_min_degrees;
        projectile_template.launch_elevation_max_degrees =
            mechanics.launch.elevation_max_degrees;
        projectile_template.launch_height = mechanics.launch.height;
        projectile_template.launch_fall_ticks = mechanics.launch.fall_ticks;
        projectile_template.launch_clear_path = mechanics.launch.clear_path != 0u;
    }
    return projectile_template;
}

WeaponFireMode to_weapon_fire_mode(std::uint8_t fire_mode) {
    if (fire_mode == KernelWeaponFireMode_Shotgun) {
        return WeaponFireMode::kShotgun;
    }
    if (fire_mode == KernelWeaponFireMode_Projectile) {
        return WeaponFireMode::kProjectile;
    }
    if (fire_mode == KernelWeaponFireMode_Melee) {
        return WeaponFireMode::kMelee;
    }
    if (fire_mode == KernelWeaponFireMode_TargetedStrike) {
        return WeaponFireMode::kTargetedStrike;
    }
    if (fire_mode == KernelWeaponFireMode_TargetedStrikeSurface) {
        return WeaponFireMode::kTargetedStrikeSurface;
    }
    if (fire_mode == KernelWeaponFireMode_TargetedStrikeActor) {
        return WeaponFireMode::kTargetedStrikeActor;
    }
    if (fire_mode == KernelWeaponFireMode_LockInstant) {
        return WeaponFireMode::kLockInstant;
    }
    if (fire_mode == KernelWeaponFireMode_LockMissile) {
        return WeaponFireMode::kLockMissile;
    }
    return WeaponFireMode::kHitscan;
}

WeaponMechanicsDefinition to_weapon_mechanics(
    const KernelWeaponMechanicsDefinition& definition) {
    WeaponMechanicsDefinition mechanics{};
    mechanics.id = definition.weapon_id;
    mechanics.mode = to_weapon_fire_mode(definition.fire_mode);
    mechanics.magazine_size = definition.magazine_size;
    mechanics.reserve_magazines = definition.reserve_magazines;
    mechanics.damage = definition.damage;
    mechanics.max_range = definition.max_range;
    mechanics.pellet_count = definition.pellet_count;
    mechanics.strike_lead_ticks = definition.strike_lead_ticks;
    mechanics.move_jump = definition.move_jump;
    mechanics.jump_air_acceleration = definition.jump_air_acceleration;
    mechanics.pellet_spread = definition.pellet_spread;
    mechanics.segment_collider_template_id =
        definition.segment_collider_template_id;
    mechanics.projectile_template_id = definition.projectile_template_id;
    mechanics.fire_action_template_id = definition.fire_action_template_id;
    mechanics.reload_action_template_id = definition.reload_action_template_id;
    mechanics.collision_mask = definition.collision_mask;
    mechanics.melee_collider_template_id =
        definition.melee_collider_template_id;
    mechanics.muzzle_height = definition.muzzle_height;
    return mechanics;
}

KernelWeaponMechanicsDefinition to_kernel_weapon_mechanics(
    const WeaponMechanicsDefinition& mechanics) {
    KernelWeaponMechanicsDefinition definition{};
    definition.struct_size = sizeof(KernelWeaponMechanicsDefinition);
    definition.weapon_id = mechanics.id;
    definition.fire_mode = static_cast<std::uint8_t>(mechanics.mode);
    definition.magazine_size = mechanics.magazine_size;
    definition.reserve_magazines = mechanics.reserve_magazines;
    definition.damage = mechanics.damage;
    definition.max_range = mechanics.max_range;
    definition.pellet_count = mechanics.pellet_count;
    definition.strike_lead_ticks = mechanics.strike_lead_ticks;
    definition.move_jump = mechanics.move_jump;
    definition.jump_air_acceleration = mechanics.jump_air_acceleration;
    definition.pellet_spread = mechanics.pellet_spread;
    definition.segment_collider_template_id =
        mechanics.segment_collider_template_id;
    definition.projectile_template_id = mechanics.projectile_template_id;
    definition.fire_action_template_id = mechanics.fire_action_template_id;
    definition.reload_action_template_id = mechanics.reload_action_template_id;
    definition.collision_mask = mechanics.collision_mask;
    definition.melee_collider_template_id =
        mechanics.melee_collider_template_id;
    definition.muzzle_height = mechanics.muzzle_height;
    return definition;
}

bool validate_action_template(
    const KernelActionTemplateDefinition& definition) {
    constexpr std::uint8_t kKnownFlags =
        KernelActionTemplateFlag_CancelOnRelease |
        KernelActionTemplateFlag_CancelOnDeath |
        KernelActionTemplateFlag_CancelOnWeaponChange |
        KernelActionTemplateFlag_CancelBeforeFirstCommit;
    if (definition.struct_size < sizeof(KernelActionTemplateDefinition) ||
        definition.action_template_id == 0u ||
        definition.trigger_mode > KernelActionTriggerMode_Charge ||
        (definition.flags & ~kKnownFlags) != 0u ||
        (definition.max_commit_count != 1u &&
         definition.commit_interval_ticks == 0u)) {
        return false;
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Press) {
        return definition.max_commit_count >= 1u &&
               definition.hold_input_timeout_ticks == 0u;
    }
    if (definition.trigger_mode == KernelActionTriggerMode_Charge) {
        // commit_offset_ticks is the charge time: a charge of nothing would
        // be a press that fires on release.
        return definition.max_commit_count == 1u &&
               definition.commit_offset_ticks > 0u &&
               definition.hold_input_timeout_ticks > 0u;
    }
    return definition.hold_input_timeout_ticks > 0u;
}

const KernelActionTemplateDefinition* find_action_template(
    const std::vector<KernelActionTemplateDefinition>& templates,
    std::uint32_t action_template_id) {
    const auto found = std::find_if(
        templates.begin(),
        templates.end(),
        [action_template_id](const KernelActionTemplateDefinition& definition) {
            return definition.action_template_id == action_template_id;
        });
    return found == templates.end() ? nullptr : &*found;
}

bool validate_homing_mechanics(const KernelHomingMechanicsDefinition& homing) {
    return homing.struct_size >= sizeof(KernelHomingMechanicsDefinition) &&
           homing.homing_mode == KernelHomingMode_FireAndForget &&
           homing.sync_mode == KernelProjectileSyncMode_HybridDeterministicThenSnapshot &&
           homing.lock_on_range > 0.0f &&
           homing.lose_target_range >= homing.lock_on_range &&
           homing.lock_cone_degrees > 0.0f &&
           homing.lock_cone_degrees <= 180.0f &&
           homing.max_turn_degrees_per_tick > 0.0f &&
           homing.acceleration > 0.0f &&
           homing.max_speed > 0.0f;
}

// The descent rule derives its speed, so it is only sound on a straight line
// with nothing pulling it off course, and only when the server alone decides
// where it starts. Its lifetime must outlast the fall by at least a tick: the
// target sits on the ground, and the tick after it arrives is the one whose
// sweep crosses the surface.
// A projectile that bounces is the server's alone to fly: every contact starts
// the next hop, and no client finds the same ones.
bool validate_bounce_mechanics(const KernelProjectileMechanicsDefinition& mechanics) {
    const KernelProjectileBounceDefinition& bounce = mechanics.bounce;
    if (mechanics.hit_response != KernelProjectileHitResponse_Bounce) {
        return bounce.struct_size == 0u;
    }
    return bounce.struct_size >= sizeof(bounce) &&
        std::isfinite(bounce.up_speed) && bounce.up_speed > 0.0f &&
        std::isfinite(bounce.horizontal_speed) && bounce.horizontal_speed > 0.0f &&
        mechanics.projectile_type == KernelProjectileType_Standard &&
        mechanics.motion_model == KernelProjectileMotionModel_Parabolic &&
        mechanics.sync_mode == KernelProjectileSyncMode_ServerSnapshotOnly &&
        mechanics.replication == KernelProjectileReplication_Replicated &&
        mechanics.gravity.y < 0.0f;
}

bool validate_launch_mechanics(
    const KernelProjectileMechanicsDefinition& mechanics) {
    const KernelProjectileLaunchDefinition& launch = mechanics.launch;
    if (launch.struct_size == 0u) {
        return true;
    }
    const auto finite = [](float value) { return std::isfinite(value); };
    return launch.struct_size >= sizeof(KernelProjectileLaunchDefinition) &&
        launch.launch_type == KernelProjectileLaunchType_Descent &&
        mechanics.projectile_type == KernelProjectileType_Standard &&
        mechanics.motion_model == KernelProjectileMotionModel_Linear &&
        mechanics.sync_mode == KernelProjectileSyncMode_ServerSnapshotOnly &&
        mechanics.speed == 0.0f &&
        mechanics.gravity.x == 0.0f && mechanics.gravity.y == 0.0f &&
        mechanics.gravity.z == 0.0f &&
        finite(launch.elevation_min_degrees) &&
        finite(launch.elevation_max_degrees) &&
        launch.elevation_min_degrees > 0.0f &&
        launch.elevation_min_degrees <= launch.elevation_max_degrees &&
        launch.elevation_max_degrees <= 90.0f &&
        finite(launch.height) && launch.height > 0.0f &&
        launch.fall_ticks > 0u &&
        launch.clear_path <= 1u &&
        mechanics.lifetime_ticks > launch.fall_ticks;
}

bool positive_finite(float value) {
    return std::isfinite(value) && value > 0.0f;
}

bool validate_area_effect_shape(
    const KernelAreaEffectMechanicsDefinition& area_effect) {
    if (area_effect.shape == KernelAreaEffectShape_Sphere) {
        return area_effect.half_height == 0.0f;
    }
    return area_effect.shape == KernelAreaEffectShape_Cylinder &&
           positive_finite(area_effect.half_height);
}

// A linear field carries no ride settings, so a stray one is a mistake rather
// than something to ignore. A ground-following one has to name the terrain
// it rides -- with nothing to probe it would hold its spawn height forever,
// which is a straight line by another name.
bool validate_area_effect_motion(
    const KernelAreaEffectMechanicsDefinition& area_effect) {
    if (area_effect.motion == KernelAreaEffectMotion_Linear) {
        return area_effect.hover_height == 0.0f &&
               area_effect.max_slope_degrees == 0.0f &&
               area_effect.step_up == 0.0f &&
               area_effect.probe_depth == 0.0f;
    }
    return area_effect.motion == KernelAreaEffectMotion_GroundFollow &&
           (area_effect.motion_collision_mask &
            KERNEL_COLLISION_LAYER_TERRAIN) != 0u &&
           positive_finite(area_effect.hover_height) &&
           positive_finite(area_effect.max_slope_degrees) &&
           area_effect.max_slope_degrees < 90.0f &&
           positive_finite(area_effect.step_up) &&
           positive_finite(area_effect.probe_depth);
}

bool validate_area_effect_mechanics(
    const KernelAreaEffectMechanicsDefinition& area_effect) {
    return area_effect.struct_size >= sizeof(KernelAreaEffectMechanicsDefinition) &&
           area_effect.radius > 0.0f &&
           // Zero is a field that only shoves or pulls (ABI 105).
           area_effect.damage_interval_ticks > 0 &&
           area_effect.lifetime_ticks > 0 &&
           (area_effect.collision_mask &
            ~(KERNEL_COLLISION_MASK_ACTOR | KERNEL_COLLISION_MASK_PROP)) == 0u &&
           area_effect.hit_instigator <= 1u &&
           // Only the static world can stop a travelling field. Actors and
           // props are what it affects, which collision_mask above already
           // says, and letting those bits in here would read as a second,
           // contradictory answer to that question.
           (area_effect.motion_collision_mask &
            ~KERNEL_COLLISION_MASK_STATIC_WORLD) == 0u &&
           validate_area_effect_shape(area_effect) &&
           validate_area_effect_motion(area_effect);
}

bool validate_beam_mechanics(const KernelBeamMechanicsDefinition& beam) {
    return beam.struct_size >= sizeof(KernelBeamMechanicsDefinition) &&
           beam.length > 0.0f &&
           beam.radius > 0.0f &&
           beam.damage_per_tick > 0 &&
           beam.lifetime_ticks > 0 &&
           (beam.collision_mask &
            ~(KERNEL_COLLISION_MASK_ACTOR |
              KERNEL_COLLISION_MASK_STATIC_WORLD |
              KERNEL_COLLISION_LAYER_LIMB)) == 0u;
}

bool lock_strike_action_is_authorable(const KernelActionDefinition& action);

bool validate_projectile_mechanics(
    const KernelProjectileMechanicsDefinition& mechanics) {
    // A surface normal exists only where a standard projectile struck the
    // world: an area effect's impacts are actors, and an expiry strikes
    // nothing.
    const bool impact_has_surface =
        mechanics.projectile_type == KernelProjectileType_Standard;
    const auto valid_trigger = [](const KernelActionTriggerDefinition& trigger,
                                  bool surface_normal_available,
                                  bool entity_spawn_available) {
        if (trigger.struct_size == 0u) return true;
        if (trigger.struct_size < sizeof(KernelActionTriggerDefinition)) return false;
        const std::uint32_t count = trigger.action_count == 0u ? 1u : trigger.action_count;
        if (count > KERNEL_MAX_ACTION_GRAPH_ACTIONS) return false;
        for (std::uint32_t index = 0; index < count; ++index) {
            KernelActionDefinition action{};
            if (trigger.action_count == 0u) {
                action.action_type = trigger.action_type;
                action.target_source = trigger.target_source;
                action.damage_amount = trigger.damage_amount;
                action.spawn_entity_template_id = trigger.spawn_entity_template_id;
                action.spawn_projectile_template_id = trigger.spawn_projectile_template_id;
                action.position_source = trigger.position_source;
                action.direction_source = trigger.direction_source;
                action.owner_source = trigger.owner_source;
                action.spawn_item_template_id = trigger.spawn_item_template_id;
                action.spawn_item_quantity = trigger.spawn_item_quantity;
                action.health_change_amount = trigger.health_change_amount;
                action.condition_type = trigger.condition_type;
                action.impulse_strength = trigger.impulse_strength;
                action.impulse_direction = trigger.impulse_direction;
                action.impulse_lockout_ticks = trigger.impulse_lockout_ticks;
                action.impulse_strength_mode = trigger.impulse_strength_mode;
                action.impulse_strength_vertical =
                    trigger.impulse_strength_vertical;
                action.impulse_flags = trigger.impulse_flags;
                action.damage_stagger_authored = trigger.damage_stagger_authored;
                action.damage_stagger = trigger.damage_stagger;
            } else {
                action = trigger.actions[index];
            }
            if (!spawn_repeat_is_authorable(action)) {
                return false;
            }
            if (action.action_type == KernelEntityTriggerActionType_SpawnProjectile) {
                if (action.spawn_projectile_template_id == 0u ||
                    action.position_source != KernelEventVec3Source_Position ||
                    (action.direction_source != KernelEventVec3Source_Direction &&
                     !(surface_normal_available &&
                       action.direction_source ==
                           KernelEventVec3Source_SurfaceNormal))) {
                    return false;
                }
            } else if (action.action_type == KernelEntityTriggerActionType_SpawnEntity) {
                // A marker's delay ending in something that stays. The shooter
                // owns it: the projectile is gone when the spawn commits.
                if (!entity_spawn_available ||
                    action.spawn_entity_template_id == 0u ||
                    action.spawn_item_template_id != 0u ||
                    action.spawn_placement != KERNEL_SPAWN_PLACEMENT_EXACT ||
                    action.position_source != KernelEventVec3Source_Position ||
                    action.owner_source != KernelEntityRefSource_EventInstigator) {
                    return false;
                }
            } else if (action.action_type == KernelEntityTriggerActionType_ApplyDamage) {
                if (action.target_source > KernelEntityRefSource_EventInstigator ||
                    action.damage_amount == 0u ||
                    !damage_stagger_is_authorable(action)) return false;
            } else if (action.action_type == KernelEntityTriggerActionType_ApplyImpulse) {
                if (action.target_source > KernelEntityRefSource_EventInstigator ||
                    !impulse_strength_is_authorable(
                        action.impulse_strength_mode,
                        action.impulse_strength,
                        action.impulse_strength_vertical) ||
                    !impulse_flags_are_authorable(action.impulse_flags) ||
                    (action.direction_source != KernelEventVec3Source_Direction &&
                     action.direction_source !=
                         KernelEventVec3Source_SubjectDirection &&
                     action.direction_source != KernelEventVec3Source_Literal) ||
                    (action.direction_source == KernelEventVec3Source_Literal &&
                     (!std::isfinite(action.impulse_direction.x) ||
                      !std::isfinite(action.impulse_direction.y) ||
                      !std::isfinite(action.impulse_direction.z) ||
                      (action.impulse_direction.x == 0.0f &&
                       action.impulse_direction.y == 0.0f &&
                       action.impulse_direction.z == 0.0f))) ||
                    action.impulse_lockout_ticks >
                        KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) {
                    return false;
                }
            } else if (action.action_type == KernelEntityTriggerActionType_ApplyPull) {
                if (!pull_action_is_authorable(action)) return false;
            } else if (action.action_type == KernelEntityTriggerActionType_Teleport) {
                // ABI 113: a projectile moving whoever it names, along a
                // heading the event carries.
                if (action.target_source > KernelEntityRefSource_EventInstigator ||
                    !teleport_is_authorable(action.pull_distance) ||
                    (action.direction_source != KernelEventVec3Source_Direction &&
                     action.direction_source !=
                         KernelEventVec3Source_SubjectDirection)) {
                    return false;
                }
            } else if (action.action_type == KernelEntityTriggerActionType_LockStrike) {
                // ABI 110 (I2): an actor strike's cast striking what it locked.
                if (!lock_strike_action_is_authorable(action)) return false;
            } else if (action.action_type == KernelEntityTriggerActionType_ApplyStatus) {
                // A bolt that puts a status on what it strikes (the water
                // bubble staff). Whether the id names a status is the
                // batch's to find out: it refuses the whole batch if not.
                if (action.target_source > KernelEntityRefSource_EventInstigator ||
                    action.status_effect_id == 0u ||
                    !status_strength_is_authorable(action.status_strength) ||
                    (action.status_direction_authored != 0u &&
                     action.direction_source > KernelEventVec3Source_SubjectPosition)) {
                    return false;
                }
            } else {
                return false;
            }
        }
        return true;
    };
    if (mechanics.struct_size < sizeof(KernelProjectileMechanicsDefinition) ||
        mechanics.projectile_type > KernelProjectileType_Beam ||
        mechanics.motion_model > KernelProjectileMotionModel_Homing ||
        mechanics.sync_mode > KernelProjectileSyncMode_ServerSnapshotOnly ||
        mechanics.hit_response > KernelProjectileHitResponse_Attach ||
        mechanics.damage_shape > KernelProjectileDamageShape_PiercingSegment ||
        mechanics.damage_falloff > KernelProjectileDamageFalloff_Linear ||
        mechanics.collision_query_mode > KernelProjectileCollisionQueryMode_Ray ||
        !damage_stagger_is_authorable(
            mechanics.stagger_authored, mechanics.stagger) ||
        !validate_bounce_mechanics(mechanics) ||
        mechanics.hit_response == KernelProjectileHitResponse_Attach ||
        (mechanics.damage_shape == KernelProjectileDamageShape_None
             ? mechanics.damage != 0
             : mechanics.damage == 0) ||
        mechanics.max_hit_count == 0 ||
        !valid_trigger(
            mechanics.projectile_impact_trigger, impact_has_surface, false) ||
        !valid_trigger(mechanics.expired_trigger, false, true)) {
        return false;
    }
    // Kept in step with the same sets in gameplay_config.cc, which is where
    // authoring is checked; this is where a catalog built anywhere else is.
    const std::uint32_t supported_collision_mask =
        KERNEL_COLLISION_LAYER_LIMB |
        (mechanics.projectile_type == KernelProjectileType_AreaEffect
            ? KERNEL_COLLISION_MASK_ACTOR | KERNEL_COLLISION_MASK_PROP
            : mechanics.projectile_type == KernelProjectileType_Beam
                ? KERNEL_COLLISION_MASK_ACTOR |
                    KERNEL_COLLISION_MASK_STATIC_WORLD
                : KERNEL_COLLISION_MASK_ACTOR |
                    KERNEL_COLLISION_MASK_STATIC_WORLD |
                    KERNEL_COLLISION_LAYER_PROJECTILE);
    if ((mechanics.collision_mask & ~supported_collision_mask) != 0u) {
        return false;
    }
    // A standard projectile that does not move is a marker: it exists to hold
    // a place and fire on_expired there. It is only accepted when it can do
    // nothing else -- nothing to hit, no gravity to fall by, no guidance --
    // so a template that merely forgot its speed still fails to load.
    if (!validate_launch_mechanics(mechanics)) {
        return false;
    }
    // A derived projectile is never sent, so nothing about it may depend on
    // what only the server sees move: no guidance, no beam anchored to a
    // shooter, and no prediction to reconcile.
    if (mechanics.replication > KernelProjectileReplication_Derived ||
        (mechanics.replication == KernelProjectileReplication_Derived &&
         (mechanics.sync_mode != KernelProjectileSyncMode_ServerSnapshotOnly ||
          mechanics.projectile_type == KernelProjectileType_Beam ||
          mechanics.motion_model == KernelProjectileMotionModel_Homing))) {
        return false;
    }
    const bool derived_speed = mechanics.launch.struct_size != 0u;
    const bool stationary_marker = mechanics.speed == 0.0f &&
        mechanics.collision_mask == KERNEL_COLLISION_MASK_NONE &&
        mechanics.motion_model == KernelProjectileMotionModel_Linear &&
        mechanics.gravity.x == 0.0f && mechanics.gravity.y == 0.0f &&
        mechanics.gravity.z == 0.0f;
    if (mechanics.projectile_type == KernelProjectileType_Standard &&
        ((mechanics.speed <= 0.0f && !stationary_marker && !derived_speed) ||
         mechanics.lifetime_ticks == 0u)) {
        return false;
    }
    if (mechanics.motion_model == KernelProjectileMotionModel_Homing) {
        if (mechanics.projectile_type != KernelProjectileType_Standard ||
            !validate_homing_mechanics(mechanics.homing)) {
            return false;
        }
    } else if (mechanics.homing.struct_size != 0) {
        return false;
    }
    if (mechanics.projectile_type == KernelProjectileType_AreaEffect) {
        if (!validate_area_effect_mechanics(mechanics.area_effect)) {
            return false;
        }
    } else if (mechanics.area_effect.struct_size != 0) {
        return false;
    }
    if (mechanics.projectile_type == KernelProjectileType_Beam) {
        if (!validate_beam_mechanics(mechanics.beam)) {
            return false;
        }
    } else if (mechanics.beam.struct_size != 0) {
        return false;
    }
    return true;
}

bool validate_weapon_mechanics(const KernelWeaponMechanicsDefinition& definition) {
    if (definition.struct_size < sizeof(KernelWeaponMechanicsDefinition) ||
        definition.magazine_size == 0 ||
        (definition.fire_mode != KernelWeaponFireMode_Projectile &&
         definition.fire_mode != KernelWeaponFireMode_TargetedStrike &&
         definition.fire_mode != KernelWeaponFireMode_TargetedStrikeSurface &&
         definition.fire_mode != KernelWeaponFireMode_TargetedStrikeActor &&
         definition.damage == 0) ||
        definition.fire_action_template_id == 0u ||
        definition.reload_action_template_id == 0u) {
        return false;
    }
    if (definition.fire_mode > KernelWeaponFireMode_TargetedStrikeActor) {
        return false;
    }
    if (definition.fire_mode == KernelWeaponFireMode_Projectile) {
        return definition.projectile_template_id != 0;
    }
    // What lands usually deals no damage itself -- a marker whose expiry, or
    // a meteor whose impact, does -- so damage is not required here either.
    // An actor strike locks with its cone, as a lock-on weapon does.
    if (definition.fire_mode == KernelWeaponFireMode_TargetedStrikeActor) {
        return definition.projectile_template_id != 0 &&
               definition.melee_collider_template_id != 0 &&
               definition.max_range > 0.0f;
    }
    if (definition.fire_mode == KernelWeaponFireMode_TargetedStrike ||
        definition.fire_mode == KernelWeaponFireMode_TargetedStrikeSurface) {
        return definition.projectile_template_id != 0 &&
               definition.max_range > 0.0f;
    }
    // A melee weapon's reach is the cone on its collider template, so it is
    // deliberately not held to max_range the way the other instant modes are:
    // authoring both invites two numbers that drift apart. Its damage is
    // already required non-zero above, and comes from the projectile template
    // it names -- the same one authoring surface a hitscan uses.
    if (definition.fire_mode == KernelWeaponFireMode_Melee ||
        definition.fire_mode == KernelWeaponFireMode_LockInstant ||
        definition.fire_mode == KernelWeaponFireMode_LockMissile) {
        return definition.melee_collider_template_id != 0 &&
               definition.projectile_template_id != 0;
    }
    if (definition.max_range <= 0.0f) {
        return false;
    }
    if ((definition.fire_mode == KernelWeaponFireMode_Hitscan ||
         definition.fire_mode == KernelWeaponFireMode_Shotgun) &&
        definition.segment_collider_template_id == 0) {
        return false;
    }
    if (definition.fire_mode == KernelWeaponFireMode_Shotgun &&
        definition.pellet_count == 0) {
        return false;
    }
    return true;
}

// A cone weapon's reach is the cone on its collider template. Only the
// template id crosses the ABI; the shape it stands for is read here, once,
// because nothing downstream can. Rejecting a cone weapon whose collider is
// missing, is not a cone, or carries no damage purpose at configuration time
// is what keeps the swing and the lock from having to decide what a malformed
// cone means. Every other mode has nothing to resolve.
// The volume a lock reaches, from a damage collider template: a cone's range
// and fov, or a sphere's radius as the range of an omnidirectional lock.
// Fills only range, fov_degrees and omnidirectional; where it starts, where it
// aims and how many it locks are the caller's.
bool resolve_lock_volume(
    const std::vector<KernelColliderTemplateDefinition>& collider_templates,
    std::uint32_t collider_template_id,
    bool sphere_allowed,
    lock_targets::Cone* out_volume) {
    const KernelColliderTemplateDefinition* volume =
        find_collider_template(collider_templates, collider_template_id);
    if (volume == nullptr ||
        (volume->purpose_flags & KernelColliderPurpose_Damage) == 0u) {
        return false;
    }
    if (volume->shape_type == KernelColliderShapeType_Cone) {
        out_volume->range = collider_template_cone_range(*volume);
        out_volume->fov_degrees = collider_template_cone_fov_degrees(*volume);
        out_volume->omnidirectional = false;
        return out_volume->range > 0.0f && out_volume->fov_degrees > 0.0f;
    }
    if (sphere_allowed &&
        volume->shape_type == KernelColliderShapeType_Sphere) {
        out_volume->range = volume->shape_params.x;
        out_volume->fov_degrees = 0.0f;
        out_volume->omnidirectional = true;
        return out_volume->range > 0.0f;
    }
    return false;
}

bool resolve_weapon_cone(
    const std::vector<KernelColliderTemplateDefinition>& collider_templates,
    WeaponMechanicsDefinition* mechanics) {
    if (mechanics->mode != WeaponFireMode::kMelee &&
        mechanics->mode != WeaponFireMode::kLockInstant &&
        mechanics->mode != WeaponFireMode::kLockMissile &&
        mechanics->mode != WeaponFireMode::kTargetedStrikeActor) {
        return true;
    }
    // A weapon's reach is a cone: a melee swing and a lock-on weapon both
    // aim. Only an action graph's lock_strike may lock a sphere.
    lock_targets::Cone cone;
    if (!resolve_lock_volume(
            collider_templates,
            mechanics->melee_collider_template_id,
            false,
            &cone)) {
        return false;
    }
    mechanics->melee_range = cone.range;
    mechanics->melee_fov_degrees = cone.fov_degrees;
    return true;
}

// What MoveJump does with a weapon that authors it, read off the weapon's own
// templates. False for one whose shot is no jump: its expiry has to apply a
// split impulse that lifts, with a lockout.
bool resolve_weapon_jump(
    const std::vector<KernelProjectileTemplateDefinition>& projectile_templates,
    const auto& action_templates,
    WeaponMechanicsDefinition* mechanics) {
    mechanics->jump = WeaponJump{};
    if (mechanics->move_jump == 0u) {
        return mechanics->jump_air_acceleration == 0u;
    }
    const KernelProjectileTemplateDefinition* shot = find_projectile_template(
        projectile_templates, mechanics->projectile_template_id);
    const auto find_action = [&action_templates](std::uint32_t id) {
        return std::find_if(
            action_templates.begin(), action_templates.end(),
            [id](const auto& action) { return action.action_template_id == id; });
    };
    const auto fire = find_action(mechanics->fire_action_template_id);
    const auto reload = find_action(mechanics->reload_action_template_id);
    if (shot == nullptr || fire == action_templates.end() ||
        reload == action_templates.end()) {
        return false;
    }
    const KernelActionTriggerDefinition& expired = shot->mechanics.expired_trigger;
    const std::uint32_t count = std::min<std::uint32_t>(
        expired.action_count, KERNEL_MAX_ACTION_GRAPH_ACTIONS);
    for (std::uint32_t index = 0; index < count; ++index) {
        const KernelActionDefinition& action = expired.actions[index];
        if (action.action_type != KernelEntityTriggerActionType_ApplyImpulse ||
            action.impulse_strength_mode != KERNEL_IMPULSE_STRENGTH_MODE_SPLIT ||
            action.impulse_lockout_ticks == 0u ||
            !(action.impulse_strength_vertical > 0.0f)) {
            continue;
        }
        WeaponJump& jump = mechanics->jump;
        jump.enabled = true;
        jump.cancel_fall =
            (action.impulse_flags & KERNEL_IMPULSE_FLAG_CANCEL_FALL) != 0u;
        jump.ammo_cost = fire->ammo_cost_per_commit;
        jump.interval_ticks = fire->commit_interval_ticks;
        jump.reload_ticks = reload->commit_offset_ticks;
        jump.horizontal_speed = action.impulse_strength;
        jump.vertical_speed = action.impulse_strength_vertical;
        jump.air_acceleration =
            static_cast<float>(mechanics->jump_air_acceleration);
        return true;
    }
    return false;
}

// Once (count 0 or 1, no interval), or up to KERNEL_MAX_LOCK_STRIKE_REPEAT
// times a positive interval apart, the whole run inside
// KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS.
bool lock_strike_repeat_is_authorable(
    std::uint32_t count,
    std::uint32_t interval_ticks) {
    if (count <= 1u) {
        return interval_ticks == 0u;
    }
    return count <= KERNEL_MAX_LOCK_STRIKE_REPEAT && interval_ticks >= 1u &&
           interval_ticks * (count - 1u) <= KERNEL_MAX_LOCK_STRIKE_SPAN_TICKS;
}

// How many lock_strike repeats the whole server keeps waiting at once (D10).
constexpr std::size_t kMaxPendingLockStrikes = 256u;

// A lock_strike's own fields, before anything they name is known to exist.
bool lock_strike_action_is_authorable(const KernelActionDefinition& action) {
    // ABI 110: a [min, max] count instead of the fixed one, checked as the
    // longest run it can pick.
    const bool ranged = action.repeat_count_max != 0u;
    const bool repeat_ok = ranged
        ? action.lock_repeat_count <= 1u && action.repeat_count_min >= 1u &&
              action.repeat_count_min <= action.repeat_count_max &&
              (action.repeat_count_max == 1u
                   ? true
                   : lock_strike_repeat_is_authorable(
                         action.repeat_count_max,
                         action.lock_repeat_interval_ticks))
        : action.repeat_count_min == 0u &&
              lock_strike_repeat_is_authorable(
                  action.lock_repeat_count, action.lock_repeat_interval_ticks);
    return action.lock_collider_template_id != 0u &&
           action.spawn_projectile_template_id != 0u &&
           action.lock_mode <= KernelLockStrikeMode_Missile &&
           action.position_source == KernelEventVec3Source_Position &&
           (action.direction_source == KernelEventVec3Source_Position ||
            action.direction_source == KernelEventVec3Source_Direction) &&
           // Self (the old default: search the volume) or the event's target.
           (action.target_source == KernelEntityRefSource_Self ||
            action.target_source == KernelEntityRefSource_EventTarget) &&
           std::isfinite(action.lock_origin_lift) &&
           action.lock_origin_lift >= 0.0f &&
           action.lock_origin_lift <= KERNEL_MAX_LOCK_ORIGIN_LIFT &&
           repeat_ok;
}

// Every lock_strike an entity template's triggers hold names a volume a lock
// can reach -- a cone, which then aims along the event's direction, or a
// sphere -- and a shot that locks at most KERNEL_MAX_LOCK_ARCS, with a flight
// a missile can report when it is one.
bool lock_strikes_reach_their_templates(
    const std::initializer_list<const KernelActionTriggerDefinition*> triggers,
    const std::vector<KernelColliderTemplateDefinition>& collider_templates,
    const std::vector<KernelProjectileTemplateDefinition>& projectile_templates) {
    for (const KernelActionTriggerDefinition* trigger : triggers) {
        if (trigger->struct_size == 0u) {
            continue;
        }
        for (std::uint32_t index = 0;
             index < trigger->action_count &&
             index < KERNEL_MAX_ACTION_GRAPH_ACTIONS;
             ++index) {
            const KernelActionDefinition& action = trigger->actions[index];
            if (action.action_type != KernelEntityTriggerActionType_LockStrike) {
                continue;
            }
            lock_targets::Cone volume;
            if (!resolve_lock_volume(
                    collider_templates,
                    action.lock_collider_template_id,
                    true,
                    &volume) ||
                (!volume.omnidirectional &&
                 action.direction_source != KernelEventVec3Source_Direction)) {
                return false;
            }
            const auto shot = std::find_if(
                projectile_templates.begin(),
                projectile_templates.end(),
                [&action](const KernelProjectileTemplateDefinition& candidate) {
                    return candidate.projectile_template_id ==
                           action.spawn_projectile_template_id;
                });
            if (shot == projectile_templates.end() ||
                shot->mechanics.max_hit_count > KERNEL_MAX_LOCK_ARCS ||
                (action.lock_mode == KernelLockStrikeMode_Missile &&
                 (shot->mechanics.lifetime_ticks < 1u ||
                  shot->mechanics.lifetime_ticks > UINT8_MAX))) {
                return false;
            }
        }
    }
    return true;
}

const WeaponMechanicsDefinition* entity_weapon_mechanics(
    const World& world,
    NetId net_id,
    std::uint8_t weapon_id) {
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (!entity.has_value() ||
        !world.registry().all_of<WeaponTuning>(*entity)) {
        return nullptr;
    }
    const WeaponTuning& tuning = world.registry().get<WeaponTuning>(*entity);
    const std::size_t index = static_cast<std::size_t>(weapon_id);
    return tuning.configured[index] ? &tuning.definitions[index] : nullptr;
}

// movement.collision_mask is symmetric, and this is the half that makes it so.
// The mask filters the owner's own sweeps (see movement_filter in
// player_movement.cc), but a query filter only ever says what stops *me*; it
// says nothing about what I stop. Registering every movement capsule on the
// actor layer regardless left the pair inconsistent: a legged actor authored
// terrain-only walked through a player while the player, sweeping the engine
// default, still walked into the 3 m x 16 m capsule carrying the belly -- the
// exact wall the mask existed to remove.
//
// So an actor that does not name the actor layer is not on it either: its
// movement capsule is left out of the physics world entirely. Nothing else
// queries CollisionObjectKind::kActorMovement, and the actor's damage hitbox and
// vision cone are separate colliders, so hits and perception are unaffected.
// Zero is still "engine default", which includes actors.
bool movement_capsule_blocks_other_actors(std::uint32_t movement_collision_mask) {
    return movement_collision_mask == 0u ||
        (movement_collision_mask & KERNEL_MOVEMENT_LAYER_ACTOR) != 0u;
}

}  // namespace

KernelEngine::KernelEngine(KernelConfig config)
    : config_(with_kernel_defaults(config)),
      tick_loop_(config_.tick),
      history_buffer_(history_frame_count(config_.tick)),
      transport_(std::make_unique<NetworkSimulatorTransport>()),
      rpc_dispatcher_(&rpc_method_registry_, &rpc_response_store_) {
    world_.set_action_graph_dedup_retention_ticks(
        action_graph_dedup_retention_ticks(config_.tick));
    render_states_.reserve(config_.max_render_states);
    events_.reserve(config_.max_events);
}

bool KernelEngine::set_physics_config(const KernelPhysicsConfig& config) {
    if (running_ || config.physics_simulation > 1) {
        return false;
    }
    physics_config_ = config;
    physics_config_.struct_size = sizeof(KernelPhysicsConfig);
    return true;
}

bool KernelEngine::set_session_rules(const KernelSessionRulesConfig& config) {
    if (running_ || !is_server_mode(config_.mode) ||
        config.actor_blocking_mode > KernelActorBlockingMode_Predicted) {
        return false;
    }
    session_rules_ = config;
    session_rules_.struct_size = sizeof(KernelSessionRulesConfig);
    return true;
}

bool KernelEngine::set_static_collision_scene(
    const KernelStaticCollisionSceneConfig& config) {
    std::vector<std::uint8_t> scene;
    if (!prepare_static_collision_scene(config, &scene)) {
        return false;
    }
    commit_static_collision_scene(std::move(scene), config);
    return true;
}

bool KernelEngine::prepare_static_collision_scene(
    const KernelStaticCollisionSceneConfig& config,
    std::vector<std::uint8_t>* out_scene) const {
    const bool client_catalog_registration =
        config_.mode == KernelMode_Client && running_ && !has_welcome_;
    if (!client_catalog_registration &&
        (running_ || !is_server_mode(config_.mode))) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: invalid lifecycle "
            "mode={} running={} has_welcome={}; server registration must "
            "occur before start and client registration before Welcome",
            static_cast<std::uint32_t>(config_.mode),
            running_,
            has_welcome_);
        return false;
    }
    if (config.artifact_bytes == nullptr) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: artifact_bytes is null");
        return false;
    }
    if (config.artifact_size == 0) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: artifact_size is zero");
        return false;
    }
    if (config.artifact_size > KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: artifact_size={} "
            "exceeds limit={}",
            config.artifact_size,
            KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES);
        return false;
    }
    if (config.scene_id == 0) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: scene_id must be non-zero");
        return false;
    }
    if (config.collider_id == 0) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: collider_id must be non-zero");
        return false;
    }
    if (config.collision_layer != KERNEL_STATIC_COLLISION_LAYER_TERRAIN) {
        spdlog::error(
            "Kernel_SetStaticCollisionScene rejected: collision_layer={} "
            "expected={}",
            config.collision_layer,
            KERNEL_STATIC_COLLISION_LAYER_TERRAIN);
        return false;
    }
    out_scene->assign(
        config.artifact_bytes,
        config.artifact_bytes + config.artifact_size);
    return true;
}

void KernelEngine::commit_static_collision_scene(
    std::vector<std::uint8_t> scene,
    const KernelStaticCollisionSceneConfig& config) {
    StaticSceneSlot& camp = static_scene_slots_[0];
    camp.artifact = std::move(scene);
    camp.scene_id = config.scene_id;
    camp.collider_id = config.collider_id;
    camp.collision_layer = config.collision_layer;
    camp.offset = glm::vec3(0.0f);
}

bool KernelEngine::has_static_collision_scene() const {
    for (const StaticSceneSlot& slot : static_scene_slots_) {
        if (!slot.artifact.empty()) {
            return true;
        }
    }
    return false;
}

bool KernelEngine::load_static_scene_slots(
    physics::PhysicsWorld* world,
    std::string* error) const {
    for (std::size_t index = 0; index < static_scene_slots_.size(); ++index) {
        const StaticSceneSlot& slot = static_scene_slots_[index];
        if (slot.artifact.empty()) {
            continue;
        }
        physics::CollisionObjectIdentity identity{};
        identity.collider_id = slot.collider_id;
        identity.kind = physics::CollisionObjectKind::kTerrain;
        identity.layer = physics::CollisionLayer::kTerrain;
        identity.scene_id = slot.scene_id;
        if (!world->load_static_scene(slot.artifact, identity, error, slot.offset)) {
            *error = "slot " + std::to_string(index) + ": " + *error;
            return false;
        }
    }
    for (std::uint32_t index = 0; index < KERNEL_STATIC_SCENE_SLOT_COUNT; ++index) {
        if (!load_player_barriers(world, index, error)) {
            *error = "slot " + std::to_string(index) + " player barriers: " + *error;
            return false;
        }
    }
    return true;
}

namespace {

// Barrier bodies sit in a range of their own, clear of entity colliders
// (counted up from 1), the scene table's ids and the prediction proxies
// (0xc0000000 up): slot in bits 16-19, box index below.
constexpr std::uint32_t kPlayerBarrierColliderIdBase = 0xb0000000u;

std::uint32_t player_barrier_collider_id(std::uint32_t slot, std::size_t index) {
    return kPlayerBarrierColliderIdBase | (slot << 16u) |
        static_cast<std::uint32_t>(index);
}

static_assert(KERNEL_STATIC_SCENE_SLOT_COUNT <= 16u, "slot must fit bits 16-19");
static_assert(KERNEL_MAX_PLAYER_BARRIERS_PER_SLOT <= 0x10000u, "index must fit bits 0-15");

bool player_barrier_box_valid(const KernelPlayerBarrierBox& box) {
    const auto extent_ok = [](float value) {
        return std::isfinite(value) && value > 0.0f &&
            value <= KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT;
    };
    return std::isfinite(box.center.x) && std::isfinite(box.center.y) &&
        std::isfinite(box.center.z) && std::isfinite(box.yaw_radians) &&
        extent_ok(box.half_extents.x) && extent_ok(box.half_extents.y) &&
        extent_ok(box.half_extents.z);
}

}  // namespace

bool KernelEngine::load_player_barriers(
    physics::PhysicsWorld* world,
    std::uint32_t slot,
    std::string* error) const {
    const StaticSceneSlot& scene = static_scene_slots_[slot];
    for (std::size_t index = 0; index < scene.player_barriers.size(); ++index) {
        const KernelPlayerBarrierBox& box = scene.player_barriers[index];
        physics::CollisionObjectDescriptor object{};
        object.identity.collider_id = player_barrier_collider_id(slot, index);
        object.identity.kind = physics::CollisionObjectKind::kPlayerBarrier;
        object.identity.layer = physics::CollisionLayer::kPlayerBarrier;
        object.identity.scene_id = scene.scene_id;
        object.shape.type = physics::CollisionShapeType::kBox;
        object.shape.half_extents =
            glm::vec3(box.half_extents.x, box.half_extents.y, box.half_extents.z);
        object.position =
            scene.offset + glm::vec3(box.center.x, box.center.y, box.center.z);
        object.rotation =
            glm::angleAxis(box.yaw_radians, glm::vec3(0.0f, 1.0f, 0.0f));
        if (!world->upsert_object(object, error)) {
            return false;
        }
    }
    return true;
}

void KernelEngine::remove_player_barriers(
    physics::PhysicsWorld* world,
    std::uint32_t slot,
    std::size_t count) {
    for (std::size_t index = 0; index < count; ++index) {
        world->remove_object(player_barrier_collider_id(slot, index));
    }
}

bool KernelEngine::set_static_scene_player_barriers(
    const KernelStaticScenePlayerBarriersConfig& config) {
    if (config.slot >= KERNEL_STATIC_SCENE_SLOT_COUNT) {
        spdlog::error(
            "Kernel_SetStaticScenePlayerBarriers rejected: slot={} must be 0..{}",
            config.slot,
            KERNEL_STATIC_SCENE_SLOT_COUNT - 1u);
        return false;
    }
    StaticSceneSlot& target = static_scene_slots_[config.slot];
    if (config.slot != 0u && target.artifact.empty()) {
        spdlog::error(
            "Kernel_SetStaticScenePlayerBarriers rejected: slot={} is empty",
            config.slot);
        return false;
    }
    if (config.box_count > KERNEL_MAX_PLAYER_BARRIERS_PER_SLOT ||
        (config.box_count != 0u && config.boxes == nullptr)) {
        spdlog::error(
            "Kernel_SetStaticScenePlayerBarriers rejected: slot={} box_count={} "
            "(at most {}, and boxes must be given)",
            config.slot,
            config.box_count,
            KERNEL_MAX_PLAYER_BARRIERS_PER_SLOT);
        return false;
    }
    std::vector<KernelPlayerBarrierBox> boxes(
        config.boxes, config.boxes + config.box_count);
    for (std::size_t index = 0; index < boxes.size(); ++index) {
        if (!player_barrier_box_valid(boxes[index])) {
            spdlog::error(
                "Kernel_SetStaticScenePlayerBarriers rejected: slot={} box={} is "
                "not finite or its half extents are not in (0, {}]",
                config.slot,
                index,
                KERNEL_MAX_PLAYER_BARRIER_HALF_EXTENT);
            return false;
        }
    }

    std::vector<physics::PhysicsWorld*> worlds;
    if (physics_world_ != nullptr) {
        worlds.push_back(physics_world_.get());
    }
    if (prediction_physics_world_ != nullptr) {
        worlds.push_back(prediction_physics_world_.get());
    }
    const std::size_t previous_count = target.player_barriers.size();
    std::vector<KernelPlayerBarrierBox> previous = std::move(target.player_barriers);
    target.player_barriers = std::move(boxes);
    for (physics::PhysicsWorld* world : worlds) {
        remove_player_barriers(world, config.slot, previous_count);
        std::string error;
        if (!load_player_barriers(world, config.slot, &error)) {
            // Validation above leaves only an allocation failure here; put
            // every world back the way it was rather than half-applied.
            spdlog::error(
                "Kernel_SetStaticScenePlayerBarriers rejected: slot={} does not "
                "load: {}",
                config.slot,
                error);
            for (physics::PhysicsWorld* other : worlds) {
                remove_player_barriers(
                    other, config.slot, target.player_barriers.size());
            }
            target.player_barriers = std::move(previous);
            for (physics::PhysicsWorld* other : worlds) {
                std::string ignored;
                load_player_barriers(other, config.slot, &ignored);
            }
            return false;
        }
    }
    return true;
}

bool KernelEngine::add_static_scene_slot(const KernelStaticSceneSlotConfig& config) {
    if (config.slot == 0u || config.slot >= KERNEL_STATIC_SCENE_SLOT_COUNT) {
        spdlog::error(
            "Kernel_AddStaticSceneSlot rejected: slot={} must be 1..{}",
            config.slot,
            KERNEL_STATIC_SCENE_SLOT_COUNT - 1u);
        return false;
    }
    StaticSceneSlot& target = static_scene_slots_[config.slot];
    if (!target.artifact.empty()) {
        spdlog::error(
            "Kernel_AddStaticSceneSlot rejected: slot={} is occupied", config.slot);
        return false;
    }
    if (config.artifact_bytes == nullptr || config.artifact_size == 0u ||
        config.artifact_size > KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES ||
        config.scene_id == 0u || config.collider_id == 0u ||
        config.collision_layer != KERNEL_STATIC_COLLISION_LAYER_TERRAIN ||
        !std::isfinite(config.offset.x) || !std::isfinite(config.offset.y) ||
        !std::isfinite(config.offset.z)) {
        spdlog::error(
            "Kernel_AddStaticSceneSlot rejected: slot={} invalid artifact, ids, "
            "layer or offset (size={} scene_id={} collider_id={} layer={})",
            config.slot,
            config.artifact_size,
            config.scene_id,
            config.collider_id,
            config.collision_layer);
        return false;
    }
    for (const StaticSceneSlot& other : static_scene_slots_) {
        if (!other.artifact.empty() && other.collider_id == config.collider_id) {
            spdlog::error(
                "Kernel_AddStaticSceneSlot rejected: collider_id={} belongs to "
                "another slot",
                config.collider_id);
            return false;
        }
    }
    // Every world the kernel has now; a world built later loads the table.
    std::vector<physics::PhysicsWorld*> worlds;
    if (physics_world_ != nullptr) {
        worlds.push_back(physics_world_.get());
    }
    if (prediction_physics_world_ != nullptr) {
        worlds.push_back(prediction_physics_world_.get());
    }
    for (physics::PhysicsWorld* world : worlds) {
        if (world->has_object(config.collider_id)) {
            spdlog::error(
                "Kernel_AddStaticSceneSlot rejected: collider_id={} is already "
                "in a physics world",
                config.collider_id);
            return false;
        }
    }

    StaticSceneSlot slot;
    slot.artifact.assign(
        config.artifact_bytes, config.artifact_bytes + config.artifact_size);
    slot.scene_id = config.scene_id;
    slot.collider_id = config.collider_id;
    slot.collision_layer = config.collision_layer;
    slot.offset = glm::vec3(config.offset.x, config.offset.y, config.offset.z);

    physics::CollisionObjectIdentity identity{};
    identity.collider_id = slot.collider_id;
    identity.kind = physics::CollisionObjectKind::kTerrain;
    identity.layer = physics::CollisionLayer::kTerrain;
    identity.scene_id = slot.scene_id;
    for (std::size_t index = 0; index < worlds.size(); ++index) {
        std::string error;
        if (!worlds[index]->load_static_scene(
                slot.artifact, identity, &error, slot.offset)) {
            spdlog::error(
                "Kernel_AddStaticSceneSlot rejected: slot={} does not load: {}",
                config.slot,
                error);
            for (std::size_t loaded = 0; loaded < index; ++loaded) {
                worlds[loaded]->remove_object(slot.collider_id);
            }
            return false;
        }
    }
    target = std::move(slot);
    return true;
}

bool KernelEngine::remove_static_scene_slot(std::uint32_t slot) {
    if (slot == 0u || slot >= KERNEL_STATIC_SCENE_SLOT_COUNT ||
        static_scene_slots_[slot].artifact.empty()) {
        spdlog::error(
            "Kernel_RemoveStaticSceneSlot rejected: slot={} is not an occupied "
            "slot from 1 to {}",
            slot,
            KERNEL_STATIC_SCENE_SLOT_COUNT - 1u);
        return false;
    }
    const std::uint32_t collider_id = static_scene_slots_[slot].collider_id;
    const std::size_t barrier_count = static_scene_slots_[slot].player_barriers.size();
    if (physics_world_ != nullptr) {
        physics_world_->remove_object(collider_id);
        remove_player_barriers(physics_world_.get(), slot, barrier_count);
    }
    if (prediction_physics_world_ != nullptr) {
        prediction_physics_world_->remove_object(collider_id);
        remove_player_barriers(prediction_physics_world_.get(), slot, barrier_count);
    }
    static_scene_slots_[slot] = StaticSceneSlot{};
    return true;
}

bool KernelEngine::prepare_prediction_physics() {
    if (!has_static_collision_scene()) {
        spdlog::error(
            "client prediction physics requires a verified static collision scene");
        return false;
    }
    auto world = std::make_unique<physics::PhysicsWorld>(
        physics::PhysicsWorldConfig{physics_config_.physics_workers});
    if (!world->valid()) {
        spdlog::error("failed to initialize client prediction physics world");
        return false;
    }
    std::string error;
    if (!load_static_scene_slots(world.get(), &error)) {
        spdlog::error(
            "failed to load client prediction static collision scene: {}", error);
        return false;
    }
    prediction_physics_world_ = std::move(world);
    prediction_proxy_collider_ids_.clear();
    prediction_obstacle_collider_ids_.clear();
    prediction_body_hit_ids_.clear();
    prediction_body_movement_ids_.clear();
    prediction_local_hitbox_collider_id_ = 0u;
    prediction_local_hitbox_template_id_ = 0u;
    prediction_limb_collider_ids_.clear();
    next_prediction_proxy_collider_id_ = 0xc0000000u;
    return true;
}

bool KernelEngine::prepare_server_physics(
    std::unique_ptr<physics::PhysicsWorld>* out_world) {
    if (out_world == nullptr || running_) {
        return false;
    }
    if (physics_config_.physics_simulation == 1) {
        spdlog::error(
            "physics_simulation=1 is reserved and not implemented; "
            "use query-only physics_simulation=0");
        return false;
    }
    auto world = std::make_unique<physics::PhysicsWorld>(
        physics::PhysicsWorldConfig{physics_config_.physics_workers});
    if (!world->valid()) {
        spdlog::error("failed to initialize query-only Jolt physics world");
        return false;
    }
    if (has_static_collision_scene()) {
        std::string error;
        if (!load_static_scene_slots(world.get(), &error)) {
            spdlog::error("failed to load static collision scene: {}", error);
            return false;
        }
    }
    *out_world = std::move(world);
    return true;
}

bool KernelEngine::invoke_rpc(
    std::string_view request_json,
    std::uint64_t* out_request_id) {
    return rpc_dispatcher_.invoke(
        *this,
        request_json,
        KernelRpcAuthority::kDeveloperWrite,
        out_request_id);
}

bool KernelEngine::poll_rpc_response(
    std::uint64_t request_id,
    char* out_response_json,
    std::uint32_t response_json_capacity,
    std::uint32_t* out_response_json_size) {
    return rpc_dispatcher_.poll(
        request_id,
        out_response_json,
        response_json_capacity,
        out_response_json_size);
}

bool KernelEngine::start_client(const char* address) {
    if (running_) {
        return false;
    }
    auto gns_transport = std::make_unique<GnsTransport>();
    if (!gns_transport->StartClient(address)) {
        push_event(KernelEventType_Error, 0, 0, 1);
        return false;
    }

    listen_server_transport_ = nullptr;
    transport_ = std::move(gns_transport);
    reset_runtime_state(KernelMode_Client);
    physics_world_.reset();
    prediction_physics_world_.reset();
    return true;
}

bool KernelEngine::start_client_catalog_sync(
    const char* address,
    const KernelGameplayCatalogSyncClientConfig& config) {
    if (config.max_bundle_size >
        KERNEL_GAMEPLAY_CATALOG_SYNC_MAX_BUNDLE_SIZE) {
        return false;
    }
    if (!start_client(address)) {
        return false;
    }
    gameplay_catalog_sync_max_bundle_size_ =
        config.max_bundle_size == 0
            ? KERNEL_GAMEPLAY_CATALOG_SYNC_DEFAULT_MAX_BUNDLE_SIZE
            : config.max_bundle_size;
    gameplay_catalog_sync_timeout_ms_ =
        config.timeout_ms == 0
            ? KERNEL_GAMEPLAY_CATALOG_SYNC_DEFAULT_TIMEOUT_MS
            : config.timeout_ms;
    gameplay_catalog_sync_elapsed_us_ = 0;
    gameplay_catalog_sync_error_ = KernelGameplayCatalogSyncError_None;
    gameplay_catalog_sync_state_ = KernelGameplayCatalogSyncState_Connecting;
    downloaded_gameplay_catalog_bundle_.clear();
    gameplay_catalog_manifest_ = KernelGameplayCatalogManifest{};
    gameplay_catalog_manifest_.struct_size =
        sizeof(KernelGameplayCatalogManifest);
    return true;
}

bool KernelEngine::start_listen_server(std::uint16_t port) {
    std::unique_ptr<physics::PhysicsWorld> query_world;
    if (!prepare_server_physics(&query_world)) {
        return false;
    }
    if (!gameplay_catalog_sync_bundle_.empty() &&
        (gameplay_catalog_manifest_.catalog_version != catalog_version_ ||
         gameplay_catalog_manifest_.catalog_hash != catalog_hash_)) {
        return false;
    }
    prediction_physics_world_.reset();
    if ((has_static_collision_scene() ||
         session_rules_.actor_blocking_mode ==
             KernelActorBlockingMode_Predicted) &&
        !prepare_prediction_physics()) {
        return false;
    }
    auto listen_transport = std::make_unique<ListenServerTransport>();
    if (!listen_transport->StartServer(port)) {
        push_event(KernelEventType_Error, 0, 0, 2);
        return false;
    }

    listen_server_transport_ = listen_transport.get();
    transport_ = std::move(listen_transport);
    reset_runtime_state(KernelMode_ListenServer);
    physics_world_ = std::move(query_world);
    world_.set_collision_world(physics_world_.get());

    const NetId player =
        world_.spawn_player(kLocalListenPeerId, glm::vec3{0.0f, 0.0f, 0.0f});
    register_actor_for_first_physics(player);
    local_client_peer_id_ = kLocalListenPeerId;
    local_player_net_id_ = player;
    local_listen_session_ = PeerSession{kLocalListenPeerId, player, 0, true, {}};
    local_listen_session_.player_number = lowest_free_player_number();
    local_listen_session_.has_clock_sync = true;
    local_listen_session_.clock_offset_us = 0;
    has_welcome_ = true;

    push_event(KernelEventType_Connected, 0, kLocalListenPeerId);
    push_event(KernelEventType_PlayerJoined, player, kLocalListenPeerId);
    push_event(
        KernelEventType_EntitySpawned,
        player,
        kLocalListenPeerId,
        static_cast<std::uint32_t>(EntityType::kActor));
    publish_snapshot();
    poll_client_transport();
    rebuild_render_states();
    return true;
}

bool KernelEngine::start_dedicated_server(std::uint16_t port) {
    std::unique_ptr<physics::PhysicsWorld> query_world;
    if (!prepare_server_physics(&query_world)) {
        return false;
    }
    if (!gameplay_catalog_sync_bundle_.empty() &&
        (gameplay_catalog_manifest_.catalog_version != catalog_version_ ||
         gameplay_catalog_manifest_.catalog_hash != catalog_hash_)) {
        return false;
    }
    auto gns_transport = std::make_unique<GnsTransport>();
    listen_server_transport_ = nullptr;
    gns_transport->set_max_connections(session_rules_.max_connected_peers);
    if (!gns_transport->StartServer(port)) {
        push_event(KernelEventType_Error, 0, 0, 3);
        return false;
    }

    transport_ = std::move(gns_transport);
    reset_runtime_state(KernelMode_DedicatedServer);
    prediction_physics_world_.reset();
    physics_world_ = std::move(query_world);
    world_.set_collision_world(physics_world_.get());
    publish_snapshot();
    rebuild_render_states();
    return true;
}

bool KernelEngine::set_gameplay_catalog_sync_bundle(
    const KernelGameplayCatalogSyncServerConfig& config,
    KernelGameplayCatalogManifest* out_manifest) {
    if (running_ || !is_server_mode(config_.mode) || catalog_hash_ == 0 ||
        config.bundle_bytes == nullptr ||
        config.bundle_size == 0 ||
        config.bundle_size > KERNEL_GAMEPLAY_CATALOG_SYNC_MAX_BUNDLE_SIZE ||
        config.entry_path == nullptr ||
        config.entry_path[0] == '\0' || out_manifest == nullptr ||
        std::strlen(config.entry_path) >= KERNEL_GAMEPLAY_CATALOG_ENTRY_PATH_SIZE ||
        !is_valid_bundle_entry_path(config.entry_path)) {
        return false;
    }
    const char* content_namespace =
        config.content_namespace == nullptr || config.content_namespace[0] == '\0'
            ? "default"
            : config.content_namespace;
    if (std::strlen(content_namespace) >=
            KERNEL_GAMEPLAY_CATALOG_CONTENT_NAMESPACE_SIZE ||
        !is_valid_content_namespace(content_namespace)) {
        return false;
    }

    gameplay_catalog_sync_bundle_.assign(
        config.bundle_bytes,
        config.bundle_bytes + config.bundle_size);
    gameplay_catalog_manifest_ = KernelGameplayCatalogManifest{};
    gameplay_catalog_manifest_.struct_size =
        sizeof(KernelGameplayCatalogManifest);
    gameplay_catalog_manifest_.catalog_version = catalog_version_;
    gameplay_catalog_manifest_.catalog_hash = catalog_hash_;
    gameplay_catalog_manifest_.bundle_size = config.bundle_size;
    const std::array<std::uint8_t, 32> digest =
        compute_sha256(config.bundle_bytes, config.bundle_size);
    std::memcpy(
        gameplay_catalog_manifest_.bundle_sha256,
        digest.data(),
        digest.size());
    std::snprintf(
        gameplay_catalog_manifest_.entry_path,
        sizeof(gameplay_catalog_manifest_.entry_path),
        "%s",
        config.entry_path);
    std::snprintf(
        gameplay_catalog_manifest_.content_namespace,
        sizeof(gameplay_catalog_manifest_.content_namespace),
        "%s",
        content_namespace);
    *out_manifest = gameplay_catalog_manifest_;
    return true;
}

bool KernelEngine::get_gameplay_catalog_sync_status(
    KernelGameplayCatalogSyncStatus* out_status) const {
    if (out_status == nullptr) {
        return false;
    }
    const std::uint32_t struct_size = out_status->struct_size;
    *out_status = KernelGameplayCatalogSyncStatus{};
    out_status->struct_size = struct_size;
    out_status->state = gameplay_catalog_sync_state_;
    out_status->error = gameplay_catalog_sync_error_;
    out_status->received_bundle_size =
        static_cast<std::uint32_t>(downloaded_gameplay_catalog_bundle_.size());
    out_status->manifest = gameplay_catalog_manifest_;
    out_status->manifest.struct_size = sizeof(KernelGameplayCatalogManifest);
    return true;
}

bool KernelEngine::request_gameplay_catalog_bundle() {
    if (config_.mode != KernelMode_Client ||
        gameplay_catalog_sync_state_ !=
            KernelGameplayCatalogSyncState_ManifestReady ||
        transport_ == nullptr) {
        return false;
    }
    GameplayCatalogBundleRequestPacket request;
    std::copy(
        std::begin(gameplay_catalog_manifest_.bundle_sha256),
        std::end(gameplay_catalog_manifest_.bundle_sha256),
        request.bundle_sha256.begin());
    const std::vector<std::uint8_t> packet =
        encode_gameplay_catalog_bundle_request_packet(
            request,
            next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        fail_gameplay_catalog_sync(KernelGameplayCatalogSyncError_Transport);
        return false;
    }
    downloaded_gameplay_catalog_bundle_.clear();
    downloaded_gameplay_catalog_bundle_.reserve(
        gameplay_catalog_manifest_.bundle_size);
    gameplay_catalog_sync_state_ = KernelGameplayCatalogSyncState_Downloading;
    gameplay_catalog_sync_elapsed_us_ = 0;
    return true;
}

bool KernelEngine::copy_gameplay_catalog_bundle(
    std::uint8_t* out_bundle,
    std::uint32_t out_capacity,
    std::uint32_t* out_bundle_size) const {
    if (gameplay_catalog_sync_state_ !=
            KernelGameplayCatalogSyncState_BundleReady ||
        out_bundle_size == nullptr) {
        return false;
    }
    *out_bundle_size =
        static_cast<std::uint32_t>(downloaded_gameplay_catalog_bundle_.size());
    if (out_bundle == nullptr ||
        out_capacity < downloaded_gameplay_catalog_bundle_.size()) {
        return false;
    }
    std::memcpy(
        out_bundle,
        downloaded_gameplay_catalog_bundle_.data(),
        downloaded_gameplay_catalog_bundle_.size());
    return true;
}

bool KernelEngine::continue_client_handshake() {
    if (config_.mode != KernelMode_Client ||
        (gameplay_catalog_sync_state_ !=
             KernelGameplayCatalogSyncState_ManifestReady &&
         gameplay_catalog_sync_state_ !=
             KernelGameplayCatalogSyncState_BundleReady) ||
        catalog_version_ != gameplay_catalog_manifest_.catalog_version ||
        catalog_hash_ != gameplay_catalog_manifest_.catalog_hash) {
        return false;
    }
    send_client_handshake();
    if (!client_handshake_sent_) {
        fail_gameplay_catalog_sync(KernelGameplayCatalogSyncError_Transport);
        return false;
    }
    gameplay_catalog_sync_state_ = KernelGameplayCatalogSyncState_Handshaking;
    gameplay_catalog_sync_elapsed_us_ = 0;
    return true;
}

void KernelEngine::update(float delta_seconds) {
    if (!running_) {
        return;
    }
    // Per call, not per tick: one update may run several ticks, and a host
    // that reads after each update must see every hit those ticks applied.
    applied_damage_.clear();

    if (delta_seconds > 0.0f &&
        (config_.mode == KernelMode_Client || config_.mode == KernelMode_ListenServer)) {
        client_local_time_us_ += static_cast<std::uint64_t>(
            static_cast<double>(delta_seconds) * 1000000.0);
        advance_predicted_projectile_corrections(delta_seconds);
    }
    for (auto outstanding = outstanding_predicted_actions_.begin();
         outstanding != outstanding_predicted_actions_.end();) {
        if (client_local_time_us_ <= outstanding->second.last_activity_us +
                                         kLocalActionResultTimeoutUs) {
            ++outstanding;
            continue;
        }
        const std::uint32_t expired_action_id = outstanding->first;
        // Nothing came back for it, so nothing it predicted is known to have
        // happened; the next owner snapshot says what did.
        drop_predicted_ammo_spends(expired_action_id, 0u);
        // A listen host's world is the authority, not a prediction of it:
        // what the server spent stays spent.
        if (const auto actor = world_.find_entity(local_player_net_id_);
            !is_server_mode(config_.mode) && actor.has_value() &&
            world_.registry().all_of<WeaponState>(*actor)) {
            WeaponState& weapon = world_.registry().get<WeaponState>(*actor);
            const std::size_t slot =
                find_weapon_slot(weapon, outstanding->second.weapon_id);
            if (slot < weapon.weapon_slot_count) {
                weapon.ammo[slot] =
                    outstanding->second.ammo_before;
            }
            weapon.active_effect_net_id = outstanding->second.active_effect_before;
        }
        predicted_projectiles_.erase(
            std::remove_if(
                predicted_projectiles_.begin(),
                predicted_projectiles_.end(),
                [expired_action_id](const PredictedProjectile& projectile) {
                    return projectile.net_id == 0 &&
                           projectile.action_instance_id == expired_action_id;
                }),
            predicted_projectiles_.end());
        if (predicted_local_entity_.action_instance_id == expired_action_id) {
            predicted_local_entity_.action_phase = KernelActionPhase_None;
            predicted_local_entity_.action_template_id = 0u;
            predicted_local_entity_.action_instance_id = 0u;
            predicted_action_next_commit_tick_ = 0u;
            predicted_action_recovery_end_tick_ = 0u;
        }
        if (network_stats_enabled()) {
            ++network_stats_.local_action_results_timed_out;
        }
        outstanding = outstanding_predicted_actions_.erase(outstanding);
    }
    if (delta_seconds > 0.0f &&
        gameplay_catalog_sync_state_ >=
            KernelGameplayCatalogSyncState_Connecting &&
        gameplay_catalog_sync_state_ <=
            KernelGameplayCatalogSyncState_Handshaking) {
        gameplay_catalog_sync_elapsed_us_ += static_cast<std::uint64_t>(
            static_cast<double>(delta_seconds) * 1000000.0);
        if (gameplay_catalog_sync_elapsed_us_ >
            static_cast<std::uint64_t>(gameplay_catalog_sync_timeout_ms_) *
                1000u) {
            fail_gameplay_catalog_sync(KernelGameplayCatalogSyncError_Timeout);
        }
    }

    poll_transport();
    pump_gameplay_catalog_transfers();
    const std::uint32_t ticks_to_run = tick_loop_.accumulate(delta_seconds);
    for (std::uint32_t tick = 0; tick < ticks_to_run; ++tick) {
        const bool emitted_client_input = emit_client_input_for_tick();
        if (emitted_client_input && config_.mode == KernelMode_ListenServer) {
            poll_transport();
        }
        simulate_tick();
    }
    poll_client_transport();
    advance_local_presentation(delta_seconds);
    rebuild_render_states();
}

void KernelEngine::submit_player_input(PeerId local_player_id, const KernelPlayerInput& input) {
    const bool local_client = config_.mode == KernelMode_Client ||
        (config_.mode == KernelMode_ListenServer &&
         listen_server_transport_ != nullptr);
    if (local_client) {
        if (!has_welcome_) {
            push_event(KernelEventType_Error, 0, 0, 8);
            return;
        }
        KernelPlayerInput prepared = prepare_client_input(input);
        const std::uint32_t action_instance_id =
            prepared.action_intent.action_instance_id;
        if (action_instance_id != 0u) {
            const bool duplicate =
                std::any_of(
                    pending_client_action_intents_.begin(),
                    pending_client_action_intents_.end(),
                    [action_instance_id](const KernelPlayerInput& pending) {
                        return pending.action_intent.action_instance_id ==
                            action_instance_id;
                    }) ||
                outstanding_predicted_actions_.contains(action_instance_id) ||
                applied_local_action_results_.contains(action_instance_id);
            if (!duplicate) {
                if (pending_client_action_intents_.size() >=
                    kMaxPendingClientActionIntents) {
                    push_event(
                        KernelEventType_Error,
                        local_player_net_id_,
                        local_client_peer_id_,
                        27);
                } else {
                    pending_client_action_intents_.push_back(prepared);
                }
            }
        }

        prepared.input_seq = 0u;
        prepared.action_intent = KernelActionIntent{};
        // A press let go again before the next tick sends an input would
        // otherwise never be sent: the newest sample replaces the one before.
        latched_client_buttons_ |= prepared.buttons & InputButton_MoveJump;
        latest_client_input_ = prepared;
        latest_client_input_time_us_ = client_local_time_us_;
        latest_client_input_peer_ = config_.mode == KernelMode_ListenServer
            ? local_player_id
            : local_client_peer_id_;
        has_latest_client_input_ = true;
        return;
    }

    const std::uint64_t received_server_time_us = current_server_time_us();
    const std::uint64_t action_server_time_us =
        input.client_action_time_us == 0 ? received_server_time_us
                                         : input.client_action_time_us;
    pending_inputs_.push_back(QueuedInput{
        local_player_id,
        input,
        tick_loop_.current_tick(),
        action_server_time_us,
        true,
    });
    local_last_processed_input_seq_ =
        std::max(local_last_processed_input_seq_, input.input_seq);
}

bool KernelEngine::emit_client_input_for_tick() {
    if (!has_welcome_ || !has_latest_client_input_) {
        return false;
    }

    KernelPlayerInput input = latest_client_input_;
    const bool fresh = client_local_time_us_ >= latest_client_input_time_us_ &&
        client_local_time_us_ - latest_client_input_time_us_ <=
            kInputIntentTimeoutUs;
    if (!fresh) {
        input.move = KernelVec2{};
        input.look_delta = KernelVec2{};
        input.buttons = 0u;
        input.action_input = KernelActionInput{};
    }
    input.buttons |= latched_client_buttons_;
    latched_client_buttons_ = 0u;
    input.action_intent = KernelActionIntent{};
    if (!pending_client_action_intents_.empty()) {
        const KernelPlayerInput edge = pending_client_action_intents_.front();
        pending_client_action_intents_.pop_front();
        input.action_intent = edge.action_intent;
        input.client_action_time_us = edge.client_action_time_us;
        input.aim_dir = edge.aim_dir;
        input.selected_weapon = edge.selected_weapon;
    } else if (input.client_action_time_us == 0u) {
        input.client_action_time_us = client_local_action_time_us();
    }
    input.input_seq = next_client_input_seq_++;
    latest_client_input_.look_delta = KernelVec2{};
    process_client_input_command(latest_client_input_peer_, input);
    return true;
}

void KernelEngine::process_client_input_command(
    PeerId peer,
    const KernelPlayerInput& input) {
    predict_local_input(input);
    std::size_t predicted_weapon_slot = kWeaponSlotCount;
    const WeaponState* predicted_weapon_state = nullptr;
    if (const auto actor = world_.find_entity(local_player_net_id_);
        actor.has_value() && world_.registry().all_of<WeaponState>(*actor)) {
        predicted_weapon_state = &world_.registry().get<WeaponState>(*actor);
        predicted_weapon_slot =
            find_weapon_slot(*predicted_weapon_state, input.selected_weapon);
    }
    const std::uint32_t primary_gate_before =
        predicted_weapon_slot < predicted_next_primary_commit_tick_.size()
            ? predicted_next_primary_commit_tick_[predicted_weapon_slot]
            : 0u;
    const WeaponMechanicsDefinition* predicted_weapon = entity_weapon_mechanics(
        world_, local_player_net_id_, input.selected_weapon);
    const std::uint32_t predicted_action_template_id =
        predicted_weapon == nullptr
            ? 0u
            : input.action_intent.binding_id == KernelActionBinding_PrimaryFire
                ? predicted_weapon->fire_action_template_id
                : predicted_weapon->reload_action_template_id;
    const bool predicted_commit = predict_local_action(input);
    if (input.action_intent.action_instance_id != 0u) {
        std::uint16_t ammo_before = 0u;
        NetId active_effect_before = 0u;
        if (predicted_weapon_state != nullptr) {
            if (predicted_weapon_slot <
                predicted_weapon_state->weapon_slot_count) {
                ammo_before =
                    predicted_weapon_state->ammo[predicted_weapon_slot];
            }
            active_effect_before =
                predicted_weapon_state->active_effect_net_id;
        }
        auto outstanding = outstanding_predicted_actions_.try_emplace(
            input.action_intent.action_instance_id,
            OutstandingPredictedAction{
                input.action_intent.action_instance_id,
                client_local_time_us_,
                0u,
                input.action_intent.binding_id,
                input.selected_weapon,
                predicted_action_template_id,
                primary_gate_before,
                0u,
                ammo_before,
                active_effect_before,
            }).first;
        outstanding->second.last_activity_us = client_local_time_us_;
    }
    if (predicted_commit) {
        predict_local_projectile(input);
        // Recorded here, once per submitted input, and not inside
        // predict_local_action: reconciliation replays pending inputs through
        // that function, and a spend recorded there would be charged again on
        // every snapshot.
        if (const RuntimeActionTemplate* action_template =
                catalog_runtime_.find_action_template(
                    predicted_local_entity_.action_template_id)) {
            record_predicted_ammo_spend(
                input.input_seq,
                predicted_local_entity_.action_instance_id,
                predicted_action_weapon_id_,
                action_template->ammo_cost_per_commit);
        }
    }

    const std::vector<std::uint8_t> packet =
        encode_player_input_packet(
            peer, input,
            next_packet_sequence(kServerPeerId));
    const bool sent = config_.mode == KernelMode_ListenServer
        ? listen_server_transport_ != nullptr &&
            listen_server_transport_->SendLocalClient(
                peer,
                packet.data(),
                static_cast<std::uint32_t>(packet.size()),
                SendMode::kUnreliable,
                ChannelId::kInput)
        : transport_ != nullptr && transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kUnreliable,
            ChannelId::kInput);
    if (!sent) {
        push_event(KernelEventType_Error, 0, peer, 4);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kUnreliable,
        ChannelId::kInput);
}

bool KernelEngine::cache_server_movement_input(
    PeerSession* session,
    const KernelPlayerInput& input,
    std::uint64_t received_server_time_us) {
    if (session == nullptr ||
        (session->has_received_input &&
         input.input_seq <= session->last_received_input_seq)) {
        return false;
    }
    session->latest_movement_input = input;
    session->latest_movement_input.action_intent = KernelActionIntent{};
    session->latest_movement_input.action_input = KernelActionInput{};
    session->last_received_input_seq = input.input_seq;
    session->last_movement_input_server_time_us = received_server_time_us;
    session->has_received_input = true;
    session->has_movement_input = true;
    return true;
}

std::vector<QueuedInput> KernelEngine::build_effective_movement_inputs(
    std::uint64_t server_time_us) {
    std::vector<QueuedInput> effective = pending_inputs_;
    const auto append_held_input = [this, server_time_us, &effective](
                                       PeerSession* session) {
        if (session == nullptr || !session->welcomed ||
            !session->has_movement_input) {
            return;
        }
        if (server_time_us < session->last_movement_input_server_time_us ||
            server_time_us - session->last_movement_input_server_time_us >
                kInputIntentTimeoutUs) {
            session->has_movement_input = false;
            session->latest_movement_input = KernelPlayerInput{};
            return;
        }
        effective.push_back(QueuedInput{
            session->peer,
            session->latest_movement_input,
            tick_loop_.current_tick(),
            0u,
            false,
        });
    };

    if (config_.mode == KernelMode_ListenServer) {
        append_held_input(&local_listen_session_);
    }
    for (PeerSession& session : peer_sessions_) {
        append_held_input(&session);
    }
    return effective;
}

void KernelEngine::acknowledge_simulated_movement_inputs(
    const std::vector<QueuedInput>& inputs) {
    for (const QueuedInput& queued_input : inputs) {
        if (queued_input.controlled_net_id != 0u) {
            continue;
        }
        PeerSession* session = result_session_for_peer(queued_input.owner_peer);
        if (session != nullptr) {
            session->last_processed_input_seq = std::max(
                session->last_processed_input_seq,
                queued_input.input.input_seq);
        }
        if (config_.mode == KernelMode_ListenServer &&
            queued_input.owner_peer == kLocalListenPeerId) {
            local_last_processed_input_seq_ = std::max(
                local_last_processed_input_seq_,
                queued_input.input.input_seq);
        }
    }
}

bool KernelEngine::load_gameplay_catalog(
    const KernelGameplayCatalogDefinition& catalog) {
    if (catalog.struct_size < sizeof(KernelGameplayCatalogDefinition)) {
        return false;
    }
    if ((catalog.actor_template_count != 0 &&
         catalog.actor_templates == nullptr) ||
        (catalog.projectile_template_count != 0 &&
         catalog.projectile_templates == nullptr) ||
        (catalog.collider_template_count != 0 &&
         catalog.collider_templates == nullptr) ||
        (catalog.action_template_count != 0 &&
         catalog.action_templates == nullptr) ||
        (catalog.item_template_count != 0 &&
         catalog.item_templates == nullptr) ||
        (catalog.prop_population_rule_count != 0 &&
         catalog.prop_population_rules == nullptr) ||
        (catalog.skeleton_asset_count != 0 &&
         catalog.skeleton_assets == nullptr) ||
        (catalog.status_effect_count != 0 &&
         catalog.status_effects == nullptr) ||
        (catalog.entity_template_count != 0 &&
         catalog.entity_templates == nullptr) ||
        (catalog.weapon_definition_count != 0 &&
         catalog.weapon_definitions == nullptr) ||
        catalog.collider_binding_count != 0) {
        return false;
    }

    std::vector<RuntimeSkeletonAsset> validated_skeleton_assets;
    validated_skeleton_assets.reserve(catalog.skeleton_asset_count);
    for (std::uint32_t index = 0; index < catalog.skeleton_asset_count; ++index) {
        RuntimeSkeletonAsset asset;
        if (!load_runtime_skeleton_asset(catalog.skeleton_assets[index], &asset) ||
            find_skeleton_asset(
                validated_skeleton_assets,
                asset.skeleton_asset_id) != nullptr) {
            return false;
        }
        validated_skeleton_assets.push_back(std::move(asset));
    }

    std::vector<KernelActionTemplateDefinition> validated_action_templates;
    validated_action_templates.reserve(catalog.action_template_count);
    for (std::uint32_t index = 0; index < catalog.action_template_count; ++index) {
        const KernelActionTemplateDefinition& action_template =
            catalog.action_templates[index];
        if (!validate_action_template(action_template) ||
            find_action_template(
                validated_action_templates,
                action_template.action_template_id) != nullptr) {
            return false;
        }
        validated_action_templates.push_back(action_template);
    }
    const auto incoming_has_action =
        [&validated_action_templates](std::uint32_t action_template_id) {
            return find_action_template(
                       validated_action_templates,
                       action_template_id) != nullptr;
        };
    const auto weapon_tuning_view = world_.registry().view<WeaponTuning>();
    for (const auto entity : weapon_tuning_view) {
        const WeaponTuning& tuning = weapon_tuning_view.get<WeaponTuning>(entity);
        for (std::size_t index = 0; index < tuning.configured.size(); ++index) {
            if (tuning.configured[index]) {
                const KernelActionTemplateDefinition* fire_action =
                    find_action_template(
                        validated_action_templates,
                        tuning.definitions[index].fire_action_template_id);
                if (fire_action == nullptr ||
                    fire_action->commit_interval_ticks == 0u ||
                    !incoming_has_action(
                        tuning.definitions[index].reload_action_template_id)) {
                    return false;
                }
            }
        }
    }

    std::vector<KernelEntityTemplateDefinition> validated_entity_templates;
    std::vector<KernelActorTemplateDefinition> validated_actor_templates;
    std::vector<KernelProjectileTemplateDefinition>
        validated_projectile_templates;
    std::vector<KernelColliderTemplateDefinition> validated_collider_templates;
    validated_entity_templates.reserve(catalog.entity_template_count);
    validated_actor_templates.reserve(catalog.actor_template_count);
    validated_projectile_templates.reserve(catalog.projectile_template_count);
    validated_collider_templates.reserve(catalog.collider_template_count);
    std::vector<KernelItemTemplateDefinition> validated_item_templates;
    validated_item_templates.reserve(catalog.item_template_count);
    std::vector<KernelStatusEffectDefinition> validated_status_effects;
    validated_status_effects.reserve(catalog.status_effect_count);
    const auto status_id_in_use =
        [&validated_status_effects](std::uint32_t status_effect_id) {
            return std::any_of(
                validated_status_effects.begin(), validated_status_effects.end(),
                [status_effect_id](const KernelStatusEffectDefinition& existing) {
                    return existing.status_effect_id == status_effect_id;
                });
        };
    for (std::uint32_t index = 0; index < catalog.status_effect_count; ++index) {
        const KernelStatusEffectDefinition& status = catalog.status_effects[index];
        const bool is_stack = status.replacement_policy ==
            KernelStatusEffectReplacementPolicy_Stack;
        if (status.struct_size < sizeof(KernelStatusEffectDefinition) ||
            status.status_effect_id == 0u || status.channel_id == 0u ||
            status.duration_ticks == 0u ||
            status.interval_ticks > status.duration_ticks ||
            status.replacement_policy >
                KernelStatusEffectReplacementPolicy_Stack ||
            (is_stack &&
             (status.max_stacks < 2u || status.max_stacks > 32u ||
              status.refresh_on_stack > 1u)) ||
            (!is_stack &&
             (status.max_stacks != 0u || status.refresh_on_stack != 0u)) ||
            status.reserved0 != 0u || status.reserved1 != 0u ||
            status.reserved2 != 0u ||
            status_id_in_use(status.status_effect_id)) {
            return false;
        }
        const std::uint32_t stack_scale = is_stack ? status.max_stacks : 1u;
        const auto validate_scaled_action =
            [&](std::uint8_t action_type,
                std::uint16_t damage_amount,
                std::int32_t health_change_amount,
                std::uint8_t modifier_operation,
                float modifier_value,
                bool scale_amount) {
                if (scale_amount &&
                    action_type ==
                        KernelEntityTriggerActionType_ApplyDamage &&
                    static_cast<std::uint64_t>(damage_amount) * stack_scale >
                        UINT16_MAX) {
                    return false;
                }
                if (scale_amount &&
                    action_type ==
                        KernelEntityTriggerActionType_ApplyHealthChange) {
                    const std::int64_t scaled =
                        static_cast<std::int64_t>(health_change_amount) *
                        stack_scale;
                    if (scaled < INT32_MIN || scaled > INT32_MAX) {
                        return false;
                    }
                }
                if (action_type ==
                    KernelEntityTriggerActionType_ApplySpeedModifier) {
                    const double scaled =
                        modifier_operation ==
                                KernelStatModifierOperation_Additive
                            ? static_cast<double>(modifier_value) * stack_scale
                            : std::pow(
                                  static_cast<double>(modifier_value),
                                  stack_scale);
                    if (!std::isfinite(scaled) ||
                        std::abs(scaled) >
                            std::numeric_limits<float>::max()) {
                        return false;
                    }
                }
                return true;
            };
        const auto validate_status_trigger = [&](const KernelActionTriggerDefinition& trigger,
                                                 TriggerEventType event_type,
                                                 bool allow_speed_modifier) {
            if (trigger.struct_size == 0u) {
                return true;
            }
            const std::optional<CompiledActionGraphBinding> binding =
                compile_action_trigger_definition(event_type, trigger);
            if (!binding.has_value()) {
                return false;
            }
            for (const ActionGraphAction& action : binding->graph.actions) {
                const bool damage_or_health =
                    std::holds_alternative<ActionApplyDamageDefinition>(action) ||
                    std::holds_alternative<ActionApplyHealthChangeDefinition>(action);
                // A block is part of a status instance's lifetime exactly as a
                // speed modifier is, so it is allowed exactly where one is.
                const bool status_bound =
                    std::holds_alternative<ActionApplySpeedModifierDefinition>(action) ||
                    std::holds_alternative<ActionApplyBlockActionsDefinition>(action) ||
                    std::holds_alternative<ActionApplySuspendMovementDefinition>(action) ||
                    std::holds_alternative<ActionApplyHoverMovementDefinition>(action) ||
                    std::holds_alternative<ActionApplySlipDefinition>(action) ||
                    std::holds_alternative<ActionApplyUntargetableDefinition>(action) ||
                    std::holds_alternative<ActionApplyDamageTakenDefinition>(action);
                if (!damage_or_health && !(allow_speed_modifier && status_bound)) {
                    return false;
                }
            }
            const std::uint32_t action_count = std::min<std::uint32_t>(
                trigger.action_count, KERNEL_MAX_ACTION_GRAPH_ACTIONS);
            const bool scale_amount =
                event_type == TriggerEventType::kStatusTick ||
                event_type == TriggerEventType::kStatusExpired;
            if (trigger.action_count == 0u &&
                !validate_scaled_action(
                    trigger.action_type,
                    trigger.damage_amount,
                    trigger.health_change_amount,
                    trigger.modifier_operation,
                    trigger.modifier_value,
                    scale_amount)) {
                return false;
            }
            if (trigger.action_count == 0u &&
                (trigger.action_type ==
                     KernelEntityTriggerActionType_ApplySpeedModifier ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplyBlockActions ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplySuspendMovement ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplyHoverMovement ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplyBlockMovement ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplySlip ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplyUntargetable ||
                 trigger.action_type ==
                     KernelEntityTriggerActionType_ApplyDamageTaken) &&
                trigger.target_source != KernelEntityRefSource_Self &&
                trigger.target_source != KernelEntityRefSource_EventSubject) {
                return false;
            }
            for (std::uint32_t action_index = 0u;
                 action_index < action_count;
                 ++action_index) {
                const KernelActionDefinition& action = trigger.actions[action_index];
                if (!validate_scaled_action(
                        action.action_type,
                        action.damage_amount,
                        action.health_change_amount,
                        action.modifier_operation,
                        action.modifier_value,
                        scale_amount)) {
                    return false;
                }
                if ((action.action_type ==
                         KernelEntityTriggerActionType_ApplySpeedModifier ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplyBlockActions ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplySuspendMovement ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplyHoverMovement ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplyBlockMovement ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplySlip ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplyUntargetable ||
                     action.action_type ==
                         KernelEntityTriggerActionType_ApplyDamageTaken) &&
                    action.target_source != KernelEntityRefSource_Self &&
                    action.target_source != KernelEntityRefSource_EventSubject) {
                    return false;
                }
            }
            return true;
        };
        if (!validate_status_trigger(
                status.on_apply_trigger, TriggerEventType::kStatusApplied, true) ||
            !validate_status_trigger(
                status.on_tick_trigger, TriggerEventType::kStatusTick, false) ||
            !validate_status_trigger(
                status.on_expire_trigger, TriggerEventType::kStatusExpired, false) ||
            (status.interval_ticks == 0u && status.on_tick_trigger.struct_size != 0u)) {
            return false;
        }
        validated_status_effects.push_back(status);
    }
    std::vector<KernelPropPopulationRuleDefinition>
        validated_prop_population_rules;
    validated_prop_population_rules.reserve(
        catalog.prop_population_rule_count);
    for (std::uint32_t index = 0;
         index < catalog.prop_population_rule_count;
         ++index) {
        const KernelPropPopulationRuleDefinition& rule =
            catalog.prop_population_rules[index];
        if (rule.struct_size <
                sizeof(KernelPropPopulationRuleDefinition) ||
            rule.population_group_id == 0u || rule.max_alive == 0u ||
            rule.max_alive > 256u || rule.cleanup_runs_on_destroy > 1u ||
            std::any_of(
                validated_prop_population_rules.begin(),
                validated_prop_population_rules.end(),
                [&](const KernelPropPopulationRuleDefinition& candidate) {
                    return candidate.population_group_id ==
                        rule.population_group_id;
                })) {
            return false;
        }
        validated_prop_population_rules.push_back(rule);
    }
    std::string item_validation_error;
    for (std::uint32_t index = 0; index < catalog.item_template_count; ++index) {
        const KernelItemTemplateDefinition& item_template =
            catalog.item_templates[index];
        if (!validate_item_template(item_template, &item_validation_error) ||
            std::any_of(
                validated_item_templates.begin(),
                validated_item_templates.end(),
                [&](const KernelItemTemplateDefinition& candidate) {
                    return candidate.item_template_id ==
                        item_template.item_template_id;
                })) {
            return false;
        }
        validated_item_templates.push_back(item_template);
    }
    for (std::uint32_t index = 0; index < catalog.actor_template_count; ++index) {
        const KernelActorTemplateDefinition& actor_template =
            catalog.actor_templates[index];
        if (actor_template.struct_size < sizeof(KernelActorTemplateDefinition) ||
            actor_template.actor_template_id == 0 ||
            actor_template.entity_type !=
                static_cast<std::uint16_t>(EntityType::kActor) ||
            (actor_template.actor_type != KernelActorType_Player &&
             actor_template.actor_type != KernelActorType_Agent) ||
            actor_template.collider_template_id == 0 ||
            actor_template.vision.struct_size < sizeof(KernelAgentVisionConfig) ||
            !is_valid_agent_camp(actor_template.vision.camp)) {
            return false;
        }
        validated_actor_templates.push_back(actor_template);
    }
    for (std::uint32_t index = 0; index < catalog.entity_template_count; ++index) {
        const KernelEntityTemplateDefinition& entity_template =
            catalog.entity_templates[index];
        if (entity_template.struct_size < sizeof(KernelEntityTemplateDefinition) ||
            entity_template.entity_template_id == 0 ||
            (entity_template.entity_type != KernelEntityType_Actor &&
             entity_template.entity_type != KernelEntityType_Prop &&
             entity_template.entity_type != KernelEntityType_Director) ||
            entity_template.ai.struct_size < sizeof(KernelEntityAiDefinition) ||
            entity_template.ai.controller_type > KernelAiControllerType_Chaser ||
            !stagger_profile_is_authorable(entity_template) ||
            entity_template.knockdown_recovery_ticks >
                KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS ||
            entity_template.shelter_capacity > KERNEL_MAX_SHELTER_CAPACITY ||
            entity_template.shelter_hides_occupants > 1u ||
            (entity_template.entity_type != KernelEntityType_Prop &&
             (entity_template.shelter_capacity != 0u ||
              entity_template.shelter_hides_occupants != 0u)) ||
            entity_template.death_policy > KernelDeathPolicy_Dormant ||
            !overlap_trigger_is_authorable(entity_template) ||
            !portal_is_authorable(entity_template) ||
            (entity_template.immune_effects & ~KERNEL_IMMUNE_EFFECT_ALL) != 0u ||
            (entity_template.entity_type != KernelEntityType_Actor &&
             entity_template.immune_effects != 0u) ||
            entity_template.has_seat > 1u ||
            (entity_template.has_seat != 0u &&
             (entity_template.entity_type != KernelEntityType_Actor ||
              !std::isfinite(entity_template.seat_offset.x) ||
              !std::isfinite(entity_template.seat_offset.y) ||
              !std::isfinite(entity_template.seat_offset.z)))) {
            return false;
        }
        const KernelSkeletonBindingDefinition& skeleton =
            entity_template.skeleton;
        const bool skeleton_enabled = skeleton.struct_size != 0u;
        if (skeleton_enabled !=
            ((entity_template.component_flags &
              KERNEL_ENTITY_COMPONENT_SKELETON) != 0u)) {
            return false;
        }
        if (skeleton_enabled) {
            const RuntimeSkeletonAsset* asset = find_skeleton_asset(
                validated_skeleton_assets,
                skeleton.skeleton_asset_id);
            if (skeleton.struct_size <
                    sizeof(KernelSkeletonBindingDefinition) ||
                asset == nullptr ||
                skeleton.skeleton_content_hash !=
                    asset->skeleton_content_hash ||
                skeleton.bone_count !=
                    static_cast<std::uint32_t>(asset->skeleton.num_joints()) ||
                skeleton.root_bone_index >= skeleton.bone_count ||
                skeleton.body_bone_index >= skeleton.bone_count ||
                skeleton.leg_count == 0u ||
                skeleton.leg_count > KERNEL_MAX_SKELETON_LEGS ||
                skeleton.processing_order_count != skeleton.leg_count ||
                !validate_locomotion_definition(skeleton) ||
                !std::isfinite(skeleton.input_deadzone) ||
                skeleton.input_deadzone < 0.0f ||
                skeleton.input_deadzone >= 1.0f ||
                !std::isfinite(skeleton.step_threshold_meters) ||
                skeleton.step_threshold_meters <= 0.0f ||
                skeleton.step_duration_ticks == 0u ||
                skeleton.max_swinging_legs == 0u ||
                skeleton.max_swinging_legs > skeleton.leg_count ||
                !std::isfinite(
                    entity_template.movement.max_yaw_degrees_per_second) ||
                entity_template.movement.max_yaw_degrees_per_second <= 0.0f) {
                return false;
            }
            std::array<bool, KERNEL_MAX_SKELETON_LEGS> ordered{};
            for (std::uint32_t leg_index = 0u;
                 leg_index < skeleton.leg_count;
                 ++leg_index) {
                const KernelSkeletonLegDefinition& leg =
                    skeleton.legs[leg_index];
                if (leg.leg_id != leg_index ||
                    leg.hip_bone_index >= skeleton.bone_count ||
                    leg.knee_bone_index >= skeleton.bone_count ||
                    leg.foot_bone_index >= skeleton.bone_count ||
                    leg.hip_bone_index == leg.knee_bone_index ||
                    leg.hip_bone_index == leg.foot_bone_index ||
                    leg.knee_bone_index == leg.foot_bone_index ||
                    leg.gait_group >= skeleton.leg_count ||
                    !std::isfinite(leg.pole_local.x) ||
                    !std::isfinite(leg.pole_local.y) ||
                    !std::isfinite(leg.pole_local.z) ||
                    !std::isfinite(leg.step_height_meters) ||
                    leg.step_height_meters < 0.0f ||
                    !std::isfinite(leg.max_reach_ratio) ||
                    leg.max_reach_ratio <= 0.0f ||
                    leg.max_reach_ratio > 1.0f ||
                    asset->skeleton.joint_parents()[leg.knee_bone_index] !=
                        static_cast<std::int16_t>(leg.hip_bone_index) ||
                    asset->skeleton.joint_parents()[leg.foot_bone_index] !=
                        static_cast<std::int16_t>(leg.knee_bone_index)) {
                    return false;
                }
                const std::uint32_t ordered_leg =
                    skeleton.processing_order[leg_index];
                if (ordered_leg >= skeleton.leg_count || ordered[ordered_leg]) {
                    return false;
                }
                ordered[ordered_leg] = true;
            }
            // Cross-check the authored legs against the rig's actual geometry,
            // so a knee hinge axis that does not match the bind pose is caught
            // here rather than quietly producing a limb that will not bend.
            std::uint32_t invalid_leg = 0u;
            if (!validate_locomotion_rig(
                    asset->skeleton, skeleton, &invalid_leg)) {
                spdlog::error(
                    "entity template {} skeleton leg {} does not match the rig: "
                    "mid_axis must be roughly parallel to the bind-pose knee "
                    "hinge cross(knee - hip, foot - knee)",
                    entity_template.entity_template_id,
                    invalid_leg);
                return false;
            }
            // Limb colliders take their size from the bone's rest scale, so the
            // rig is the only place that can say whether an authored bone
            // actually carries one.
            std::uint32_t invalid_limb = 0u;
            if (!validate_locomotion_colliders(
                    asset->bind_pose, skeleton, &invalid_limb)) {
                spdlog::error(
                    "entity template {} skeleton limb collider {} does not "
                    "match the rig: the bone must exist, be named once, and "
                    "carry its size as a non-unit rest scale",
                    entity_template.entity_template_id,
                    invalid_limb);
                return false;
            }
        }
        for (const KernelActionTriggerDefinition* trigger : {
                 &entity_template.activated_trigger,
                 &entity_template.collision_trigger,
                 &entity_template.health_depleted_trigger,
                 &entity_template.destroy_entity_trigger,
                 &entity_template.enter_trigger,
                 &entity_template.overlap_trigger,
                 &entity_template.exit_trigger,
             }) {
            if (trigger->struct_size == 0u) {
                continue;
            }
            if (trigger->struct_size < sizeof(KernelActionTriggerDefinition)) {
                return false;
            }
            const std::uint32_t count = trigger->action_count == 0u
                ? (trigger->action_type == KernelEntityTriggerActionType_None
                       ? 0u
                       : 1u)
                : trigger->action_count;
            if (count > KERNEL_MAX_ACTION_GRAPH_ACTIONS) {
                return false;
            }
            for (std::uint32_t action_index = 0;
                 action_index < count;
                 ++action_index) {
                KernelActionDefinition action{};
                if (trigger->action_count == 0u) {
                    action.action_type = trigger->action_type;
                    action.target_source = trigger->target_source;
                    action.damage_amount = trigger->damage_amount;
                    action.spawn_entity_template_id =
                        trigger->spawn_entity_template_id;
                    // The projectile-side mirror has always carried this; this
                    // one did not, because nothing here read it until the
                    // SpawnProjectile branch below existed. The catalog loader
                    // always sets action_count, so only hand-built ABI input
                    // reaches this path -- which is exactly what the parity
                    // test drives.
                    action.spawn_projectile_template_id =
                        trigger->spawn_projectile_template_id;
                    // Same omission, found by the same test: the ApplyStatus /
                    // RemoveStatus branch below reads this and the mirror never
                    // set it, so a legacy-form status trigger was rejected for
                    // having status id 0 rather than for anything it said.
                    action.status_effect_id = trigger->status_effect_id;
                    // modifier_operation / modifier_value are deliberately not
                    // mirrored: no branch below reads them, because an entity
                    // trigger cannot carry a speed modifier at all. See the
                    // ApplySpeedModifier note at the end of the chain.
                    action.position_source = trigger->position_source;
                    action.direction_source = trigger->direction_source;
                    action.owner_source = trigger->owner_source;
                    action.health_change_amount =
                        trigger->health_change_amount;
                    action.impulse_strength = trigger->impulse_strength;
                    action.impulse_direction = trigger->impulse_direction;
                    action.impulse_lockout_ticks =
                        trigger->impulse_lockout_ticks;
                    action.impulse_strength_mode =
                        trigger->impulse_strength_mode;
                    action.impulse_strength_vertical =
                        trigger->impulse_strength_vertical;
                    action.impulse_flags = trigger->impulse_flags;
                    action.damage_stagger_authored =
                        trigger->damage_stagger_authored;
                    action.damage_stagger = trigger->damage_stagger;
                    action.condition_type = trigger->condition_type;
                } else {
                    action = trigger->actions[action_index];
                }
                if (action.condition_type >
                    KernelActionConditionType_EventHasTarget) {
                    return false;
                }
                if (action.action_type ==
                    KernelEntityTriggerActionType_ApplyDamage) {
                    if (action.target_source >
                            KernelEntityRefSource_EventInstigator ||
                        action.damage_amount == 0u ||
                        !damage_stagger_is_authorable(action)) {
                        return false;
                    }
                    continue;
                }
                if (action.action_type ==
                    KernelEntityTriggerActionType_ApplyHealthChange) {
                    if (action.target_source >
                            KernelEntityRefSource_EventInstigator ||
                        action.health_change_amount == 0 ||
                        action.health_change_amount <
                            -static_cast<std::int32_t>(
                                std::numeric_limits<std::uint16_t>::max()) ||
                        action.health_change_amount >
                            static_cast<std::int32_t>(
                                std::numeric_limits<std::uint16_t>::max())) {
                        return false;
                    }
                    continue;
                }
                if (action.action_type ==
                    KernelEntityTriggerActionType_ApplyImpulse) {
                    if (action.target_source >
                            KernelEntityRefSource_EventInstigator ||
                        !impulse_strength_is_authorable(
                            action.impulse_strength_mode,
                            action.impulse_strength,
                            action.impulse_strength_vertical) ||
                        !impulse_flags_are_authorable(action.impulse_flags) ||
                        (action.direction_source !=
                             KernelEventVec3Source_Direction &&
                         action.direction_source !=
                             KernelEventVec3Source_SubjectDirection &&
                         action.direction_source !=
                             KernelEventVec3Source_Literal) ||
                        (action.direction_source ==
                             KernelEventVec3Source_Literal &&
                         (!std::isfinite(action.impulse_direction.x) ||
                          !std::isfinite(action.impulse_direction.y) ||
                          !std::isfinite(action.impulse_direction.z) ||
                          (action.impulse_direction.x == 0.0f &&
                           action.impulse_direction.y == 0.0f &&
                           action.impulse_direction.z == 0.0f))) ||
                        action.impulse_lockout_ticks >
                            KERNEL_MAX_IMPULSE_LOCKOUT_TICKS) {
                        return false;
                    }
                    continue;
                }
                if (action.action_type ==
                    KernelEntityTriggerActionType_ApplyPull) {
                    // No entity trigger has a subject position to offer: only
                    // the projectile, area-effect and melee producers fill it.
                    if (!pull_action_is_authorable(action) ||
                        (action.pull_mode == KERNEL_PULL_MODE_TO_POINT &&
                         action.position_source ==
                             KernelEventVec3Source_SubjectPosition)) {
                        return false;
                    }
                    continue;
                }
                if (action.action_type ==
                        KernelEntityTriggerActionType_ApplyStatus ||
                    action.action_type ==
                        KernelEntityTriggerActionType_RemoveStatus) {
                    if (action.target_source >
                            KernelEntityRefSource_EventInstigator ||
                        !status_id_in_use(action.status_effect_id) ||
                        (action.status_direction_authored != 0u &&
                         action.direction_source >
                             KernelEventVec3Source_SubjectPosition) ||
                        (action.action_type ==
                             KernelEntityTriggerActionType_ApplyStatus &&
                         !status_strength_is_authorable(action.status_strength))) {
                        return false;
                    }
                    continue;
                }
                // A building's interface, for whoever activated it: there is
                // nobody asking on any other trigger.
                // An actor walking into a portal: only a portal has somewhere
                // to send it, and only its volume knows who walked in.
                if (action.action_type ==
                    KernelEntityTriggerActionType_Portal) {
                    if ((trigger != &entity_template.enter_trigger &&
                         trigger != &entity_template.overlap_trigger) ||
                        entity_template.portal.struct_size == 0u ||
                        action.target_source >
                            KernelEntityRefSource_EventInstigator) {
                        return false;
                    }
                    continue;
                }
                if (action.action_type ==
                    KernelEntityTriggerActionType_OpenUi) {
                    if (trigger != &entity_template.activated_trigger ||
                        action.ui_id == 0u ||
                        action.target_source >
                            KernelEntityRefSource_EventInstigator) {
                        return false;
                    }
                    continue;
                }
                // No ApplySpeedModifier branch, so one falls through to the
                // reject below. A speed modifier is not a standalone effect --
                // it is a part of a status effect's lifetime, and it is keyed
                // to a status instance in three separate places: the command's
                // status_instance_id comes from provenance, which only
                // prepare_status_lifecycle ever fills; the batch preflight
                // rejects an id of 0; applying it requires a matching *active*
                // status on the target; and expiry removes it by that same id.
                // An entity trigger has no status instance in scope, so it can
                // satisfy none of that.
                //
                // Accepting it here would let a catalog load a trigger that can
                // only fail at runtime -- and fail the whole batch with it,
                // since the preflight is all-or-nothing, so the other actions
                // in the same graph would silently stop working too. Rejecting
                // it at load instead matches the catalog loader, which already
                // refuses apply_speed_modifier outside a status on_apply.
                // "Collision slows the target" is authored as on_collision ->
                // apply_status, and that status's on_apply -> speed modifier.
                if (action.action_type ==
                    KernelEntityTriggerActionType_SpawnEntity) {
                    if (action.spawn_entity_template_id == 0u ||
                        action.spawn_placement > KERNEL_SPAWN_PLACEMENT_CLEAR ||
                        action.position_source !=
                            KernelEventVec3Source_Position ||
                        action.owner_source >
                            KernelEntityRefSource_EventInstigator) {
                        return false;
                    }
                    continue;
                }
                // Same three checks the projectile-trigger validator makes;
                // entity-backed triggers accept this action too, and the
                // catalog loader has always compiled it for them
                // (gameplay_config.cc's entity trigger path). Missing here, the
                // loader accepted a prop that spawns a projectile and the
                // kernel then rejected the whole catalog -- which is a load
                // failure for every template, not just the offending one. That
                // is the third time these two tables have drifted apart; see
                // entity_trigger_action_parity_test.
                if (action.action_type ==
                    KernelEntityTriggerActionType_SpawnProjectile) {
                    if (action.spawn_projectile_template_id == 0u ||
                        action.position_source !=
                            KernelEventVec3Source_Position ||
                        action.direction_source !=
                            KernelEventVec3Source_Direction ||
                        !spawn_repeat_is_authorable(action)) {
                        return false;
                    }
                    continue;
                }
                // Its volume and shot are checked once the collider and
                // projectile templates are in (lock_strike_reaches_its_templates).
                if (action.action_type ==
                    KernelEntityTriggerActionType_LockStrike) {
                    if (!lock_strike_action_is_authorable(action)) {
                        return false;
                    }
                    continue;
                }
                return false;
            }
        }
        if ((entity_template.collision_trigger_mask &
             ~(KERNEL_COLLISION_MASK_ACTOR |
               KERNEL_COLLISION_MASK_STATIC_WORLD |
               KERNEL_COLLISION_LAYER_LIMB)) != 0u ||
            (entity_template.collision_trigger.struct_size == 0u &&
             entity_template.collision_trigger_mask != 0u)) {
            return false;
        }
        // The kernel has no directors. Both kinds are game_server's, neither
        // is an entity here, and no director template is sent -- so one
        // arriving is a catalog built against an older kernel, and accepting it
        // would mean storing a template nothing can ever instantiate.
        if (entity_template.entity_type == KernelEntityType_Director) {
            return false;
        }
        if (entity_template.entity_type != KernelEntityType_Prop &&
            (entity_template.prop.lifetime_ticks != 0u ||
             entity_template.prop.population_group_id != 0u)) {
            return false;
        }
        // Importance only orders a population group's evictions.
        if (entity_template.prop.importance != 0u &&
            entity_template.prop.population_group_id == 0u) {
            return false;
        }
        if (entity_template.entity_type == KernelEntityType_Prop &&
            entity_template.prop.struct_size != 0u) {
            const KernelPropInteractionDefinition& interaction =
                entity_template.prop.interaction;
            if (entity_template.prop.struct_size < sizeof(KernelPropDefinition) ||
                interaction.struct_size <
                    sizeof(KernelPropInteractionDefinition)) {
                return false;
            }
            constexpr std::uint32_t kPurePropCapabilities =
                KernelItemCapability_Carryable |
                KernelItemCapability_Throwable |
                KernelItemCapability_Interactable;
            if ((interaction.capability_flags & ~kPurePropCapabilities) != 0u) {
                return false;
            }
            constexpr std::uint32_t kRangedPropCapabilities =
                KernelItemCapability_Carryable |
                KernelItemCapability_Interactable;
            if (((interaction.capability_flags & kRangedPropCapabilities) != 0u &&
                 interaction.interaction_range <= 0.0f) ||
                ((interaction.capability_flags &
                  KernelItemCapability_Interactable) != 0u &&
                 entity_template.activated_trigger.struct_size <
                     sizeof(KernelActionTriggerDefinition))) {
                return false;
            }
            const bool throwable =
                (interaction.capability_flags &
                 KernelItemCapability_Throwable) != 0u;
            if (throwable !=
                (entity_template.prop
                     .throw_trajectory_projectile_template_id != 0u)) {
                return false;
            }
            const auto population_rule = std::find_if(
                validated_prop_population_rules.begin(),
                validated_prop_population_rules.end(),
                [&](const KernelPropPopulationRuleDefinition& rule) {
                    return rule.population_group_id ==
                        entity_template.prop.population_group_id;
                });
            if (entity_template.prop.population_group_id != 0u &&
                population_rule == validated_prop_population_rules.end()) {
                return false;
            }
            // Cleanup that runs on_destroy must not spawn into any population
            // group: an eviction whose graph spawns a member could evict the
            // next one, whose graph spawns another, without end.
            if (population_rule != validated_prop_population_rules.end() &&
                population_rule->cleanup_runs_on_destroy != 0u) {
                const KernelActionTriggerDefinition& on_destroy =
                    entity_template.destroy_entity_trigger;
                const std::uint32_t action_count = on_destroy.action_count == 0u
                    ? (on_destroy.action_type ==
                               KernelEntityTriggerActionType_None
                           ? 0u
                           : 1u)
                    : std::min<std::uint32_t>(
                          on_destroy.action_count,
                          KERNEL_MAX_ACTION_GRAPH_ACTIONS);
                for (std::uint32_t action_index = 0;
                     action_index < action_count;
                     ++action_index) {
                    const bool legacy = on_destroy.action_count == 0u;
                    const std::uint8_t action_type = legacy
                        ? on_destroy.action_type
                        : on_destroy.actions[action_index].action_type;
                    const std::uint32_t spawned = legacy
                        ? on_destroy.spawn_entity_template_id
                        : on_destroy.actions[action_index]
                              .spawn_entity_template_id;
                    if (action_type != KernelEntityTriggerActionType_SpawnEntity) {
                        continue;
                    }
                    for (std::uint32_t candidate = 0;
                         candidate < catalog.entity_template_count;
                         ++candidate) {
                        const KernelEntityTemplateDefinition& target =
                            catalog.entity_templates[candidate];
                        if (target.entity_template_id == spawned &&
                            target.prop.population_group_id != 0u) {
                            return false;
                        }
                    }
                }
            }
        }
        validated_entity_templates.push_back(entity_template);
    }
    for (std::uint32_t index = 0; index < catalog.projectile_template_count; ++index) {
        const KernelProjectileTemplateDefinition& projectile_template =
            catalog.projectile_templates[index];
        // reserved_weapon_id was weapon_id, stamped by the catalog: a catalog
        // that still writes one expects the old meaning, so it is refused
        // rather than silently ignored.
        if (projectile_template.struct_size <
                sizeof(KernelProjectileTemplateDefinition) ||
            projectile_template.projectile_template_id == 0 ||
            projectile_template.reserved_weapon_id != 0u ||
            !validate_projectile_mechanics(projectile_template.mechanics)) {
            return false;
        }
        validated_projectile_templates.push_back(projectile_template);
    }
    for (std::uint32_t index = 0; index < catalog.collider_template_count; ++index) {
        const KernelColliderTemplateDefinition& collider_template =
            catalog.collider_templates[index];
        if (collider_template.struct_size <
                sizeof(KernelColliderTemplateDefinition) ||
            collider_template.template_id == 0 ||
            collider_template.shape_type > KernelColliderShapeType_Cylinder ||
            (collider_template.shape_type == KernelColliderShapeType_Aabb &&
             (collider_template.shape_params.x <= 0.0f ||
              collider_template.shape_params.y <= 0.0f ||
              collider_template.shape_params.z <= 0.0f)) ||
            (collider_template.shape_type == KernelColliderShapeType_OrientedBox &&
             (collider_template.shape_params.x <= 0.0f ||
              collider_template.shape_params.y <= 0.0f ||
              collider_template.shape_params.z <= 0.0f)) ||
            (collider_template.shape_type == KernelColliderShapeType_Sphere &&
             collider_template.shape_params.x <= 0.0f) ||
            // A segment carries only an optional thickness. Its reach used to
            // be validated here as shape_params.x, back when the template
            // authored a `length` nothing read.
            (collider_template.shape_type == KernelColliderShapeType_Segment &&
             collider_template.shape_params.y < 0.0f) ||
            // Bounds are an actor's Hitbox, which is a centred box, and are
            // nothing else: never a body, so no second purpose would be
            // honoured.
            ((collider_template.purpose_flags & KernelColliderPurpose_Bounds) != 0u &&
             (collider_template.purpose_flags != KernelColliderPurpose_Bounds ||
              collider_template.shape_type != KernelColliderShapeType_Aabb ||
              collider_template.lifetime_ticks != 0u)) ||
            // A cone is a query shape, never a body: Jolt has no cone, so
            // every consumer resolves one as a bounding query plus an angle
            // test. Vision was the only consumer until melee, which sweeps the
            // same shape for damage -- hence the second purpose. Anything else
            // still has no code that would honour it.
            (collider_template.shape_type == KernelColliderShapeType_Cone &&
             ((collider_template.purpose_flags &
               (KernelColliderPurpose_Vision | KernelColliderPurpose_Damage)) == 0u ||
              collider_template.shape_params.x <= 0.0f ||
              collider_template.shape_params.y <= 0.0f ||
              collider_template.shape_params.y > 360.0f)) ||
            (collider_template.shape_type == KernelColliderShapeType_Capsule &&
             (collider_template.shape_params.x <= 0.0f ||
              collider_template.shape_params.y <= 0.0f ||
              collider_template.lifetime_ticks != 0u ||
              (collider_template.purpose_flags &
               KernelColliderPurpose_Movement) == 0u)) ||
            // A cylinder is an area effect's reach and nothing else: no body
            // is ever one, so a damage purpose is the only one it may carry.
            (collider_template.shape_type == KernelColliderShapeType_Cylinder &&
             (collider_template.shape_params.x <= 0.0f ||
              collider_template.shape_params.y <= 0.0f ||
              collider_template.lifetime_ticks != 0u ||
              collider_template.purpose_flags != KernelColliderPurpose_Damage))) {
            return false;
        }
        validated_collider_templates.push_back(collider_template);
    }
    for (const KernelProjectileTemplateDefinition& projectile_template :
         validated_projectile_templates) {
        const KernelProjectileMechanicsDefinition& mechanics =
            projectile_template.mechanics;
        const KernelColliderTemplateDefinition* projectile_collider =
            find_collider_template(
                validated_collider_templates,
                mechanics.collider_template_id);
        // Zero is a template with no collider: a marker that collides with
        // nothing, or the shot an instant or melee weapon describes and never
        // spawns. Every reader of it already treats a missing one as "no
        // geometry". A non-zero id must name a shape it can use.
        if ((mechanics.collider_template_id != 0u &&
             projectile_collider == nullptr) ||
            (projectile_collider != nullptr &&
             (projectile_collider->shape_type == KernelColliderShapeType_Cone ||
              (projectile_collider->shape_type == KernelColliderShapeType_Cylinder &&
               mechanics.projectile_type != KernelProjectileType_AreaEffect))) ||
            ((mechanics.projectile_impact_trigger.struct_size != 0u ||
              mechanics.expired_trigger.struct_size != 0u) &&
             projectile_template_has_trigger_cycle(
                 validated_projectile_templates,
                 projectile_template.projectile_template_id)) ||
            !projectile_trigger_is_valid(
                mechanics.projectile_impact_trigger,
                validated_projectile_templates) ||
            !projectile_trigger_is_valid(
                mechanics.expired_trigger,
                validated_projectile_templates) ||
            !spawned_entities_exist(
                mechanics.expired_trigger, validated_entity_templates) ||
            // A projectile's lock_strike (ABI 110), on an entity's terms.
            !lock_strikes_reach_their_templates(
                {&mechanics.projectile_impact_trigger, &mechanics.expired_trigger},
                validated_collider_templates,
                validated_projectile_templates)) {
            return false;
        }
    }
    for (const KernelEntityTemplateDefinition& entity_template :
         validated_entity_templates) {
        if (!lock_strikes_reach_their_templates(
                {
                    &entity_template.activated_trigger,
                    &entity_template.collision_trigger,
                    &entity_template.health_depleted_trigger,
                    &entity_template.destroy_entity_trigger,
                    &entity_template.enter_trigger,
                    &entity_template.overlap_trigger,
                    &entity_template.exit_trigger,
                },
                validated_collider_templates,
                validated_projectile_templates)) {
            return false;
        }
    }
    for (const KernelActorTemplateDefinition& actor_template :
         validated_actor_templates) {
        if (find_collider_template(
                validated_collider_templates,
                actor_template.collider_template_id) == nullptr) {
            return false;
        }
        if (actor_template.vision.vision_collider_template_id != 0u) {
            const KernelColliderTemplateDefinition* vision_collider =
                find_collider_template(
                    validated_collider_templates,
                    actor_template.vision.vision_collider_template_id);
            if (vision_collider == nullptr ||
                vision_collider->shape_type != KernelColliderShapeType_Cone ||
                (vision_collider->purpose_flags &
                 KernelColliderPurpose_Vision) == 0u) {
                return false;
            }
        }
    }
    for (const KernelEntityTemplateDefinition& entity_template :
         validated_entity_templates) {
        if (entity_template.movement.struct_size <
                sizeof(KernelMovementDefinition) ||
            entity_template.movement.controller_type >
                KernelMovementControllerType_Hover ||
            (entity_template.movement.controller_type ==
                 KernelMovementControllerType_Hover &&
             (!std::isfinite(entity_template.movement.hover_height_meters) ||
              entity_template.movement.hover_height_meters <= 0.0f ||
              !std::isfinite(entity_template.movement
                                 .hover_vertical_speed_meters_per_second) ||
              entity_template.movement.hover_vertical_speed_meters_per_second <=
                  0.0f)) ||
            (entity_template.entity_type == KernelEntityType_Actor &&
             entity_template.movement.controller_type ==
                 KernelMovementControllerType_None) ||
            // Zero is "engine default"; anything else must name movement layers
            // and nothing else. An unknown bit here would silently widen or
            // narrow what stops the actor.
            (entity_template.movement.movement_collision_mask &
             ~KERNEL_MOVEMENT_MASK_SUPPORTED) != 0u) {
            return false;
        }
        if (entity_template.movement.controller_type !=
            KernelMovementControllerType_None) {
            const KernelColliderTemplateDefinition* movement_collider =
                find_collider_template(
                    validated_collider_templates,
                    entity_template.movement.movement_collider_template_id);
            if (movement_collider == nullptr ||
                movement_collider->shape_type != KernelColliderShapeType_Capsule ||
                movement_collider->lifetime_ticks != 0u ||
                (movement_collider->purpose_flags &
                 KernelColliderPurpose_Movement) == 0u) {
                return false;
            }
        }
        if (entity_template.actor_template_id != 0u &&
            find_actor_template(
                validated_actor_templates,
                entity_template.actor_template_id) == nullptr) {
            return false;
        }
        for (const KernelActionTriggerDefinition* trigger : {
                 &entity_template.activated_trigger,
                 &entity_template.collision_trigger,
                 &entity_template.health_depleted_trigger,
                 &entity_template.destroy_entity_trigger,
                 &entity_template.enter_trigger,
                 &entity_template.overlap_trigger,
                 &entity_template.exit_trigger,
             }) {
            const std::uint32_t count = trigger->action_count == 0u
                ? (trigger->action_type == KernelEntityTriggerActionType_None
                       ? 0u
                       : 1u)
                : trigger->action_count;
            for (std::uint32_t action_index = 0;
                 action_index < count;
                 ++action_index) {
                const std::uint8_t action_type = trigger->action_count == 0u
                    ? trigger->action_type
                    : trigger->actions[action_index].action_type;
                const std::uint32_t entity_template_id =
                    trigger->action_count == 0u
                    ? trigger->spawn_entity_template_id
                    : trigger->actions[action_index]
                          .spawn_entity_template_id;
                if (action_type == KernelEntityTriggerActionType_SpawnEntity &&
                    find_entity_template(
                        validated_entity_templates,
                        entity_template_id) == nullptr) {
                    return false;
                }
            }
        }
        if (entity_template.collider_template_id != 0u &&
            find_collider_template(
                validated_collider_templates,
                entity_template.collider_template_id) == nullptr) {
            return false;
        }
        if (!body_boxes_are_authorable(
                entity_template,
                find_collider_template(
                    validated_collider_templates,
                    entity_template.collider_template_id))) {
            return false;
        }
        if (entity_template.portal.exit_entity_template_id != 0u) {
            const KernelEntityTemplateDefinition* exit = find_entity_template(
                validated_entity_templates,
                entity_template.portal.exit_entity_template_id);
            if (exit == nullptr || exit->entity_type != KernelEntityType_Prop ||
                exit->portal.struct_size != 0u) {
                return false;
            }
        }
        if (entity_template.trigger_collider_template_id != 0u) {
            const KernelColliderTemplateDefinition* trigger_collider =
                find_collider_template(
                    validated_collider_templates,
                    entity_template.trigger_collider_template_id);
            if (trigger_collider == nullptr ||
                trigger_collider->purpose_flags != KernelColliderPurpose_Trigger ||
                (trigger_collider->shape_type != KernelColliderShapeType_Aabb &&
                 trigger_collider->shape_type !=
                     KernelColliderShapeType_OrientedBox)) {
                return false;
            }
        }
        if (entity_template.entity_type == KernelEntityType_Prop &&
            (entity_template.prop.interaction.capability_flags &
             KernelItemCapability_Throwable) != 0u &&
            (!valid_throw_trajectory(
                 validated_projectile_templates,
                 entity_template.prop
                     .throw_trajectory_projectile_template_id) ||
             !valid_throw_collider(find_collider_template(
                 validated_collider_templates,
                 entity_template.collider_template_id)))) {
            return false;
        }
    }
    for (const KernelItemTemplateDefinition& item_template :
         validated_item_templates) {
        if (item_template.throw_policy.mode ==
                KernelItemThrowMode_IdentityPreserving &&
            !valid_throw_trajectory(
                validated_projectile_templates,
                item_template.throw_policy
                    .trajectory_projectile_template_id)) {
            return false;
        }
        const KernelActionTriggerDefinition& item_trigger =
            item_template.item_used_trigger;
        const std::uint32_t item_action_count = item_trigger.action_count == 0u
            ? (item_trigger.action_type == KernelEntityTriggerActionType_None
                   ? 0u
                   : 1u)
            : item_trigger.action_count;
        for (std::uint32_t index = 0; index < item_action_count; ++index) {
            KernelActionDefinition action{};
            if (item_trigger.action_count == 0u) {
                action.action_type = item_trigger.action_type;
                action.spawn_entity_template_id =
                    item_trigger.spawn_entity_template_id;
                action.spawn_projectile_template_id =
                    item_trigger.spawn_projectile_template_id;
            } else {
                action = item_trigger.actions[index];
            }
            if ((action.action_type ==
                     KernelEntityTriggerActionType_SpawnEntity &&
                 find_entity_template(
                     validated_entity_templates,
                     action.spawn_entity_template_id) == nullptr) ||
                (action.action_type ==
                     KernelEntityTriggerActionType_SpawnProjectile &&
                 find_projectile_template(
                     validated_projectile_templates,
                     action.spawn_projectile_template_id) == nullptr) ||
                (action.action_type ==
                     KernelEntityTriggerActionType_ApplyStatus &&
                 !status_id_in_use(action.status_effect_id))) {
                return false;
            }
        }
        const bool has_health_projection = std::any_of(
            item_template.portable_state_fields,
            item_template.portable_state_fields +
                item_template.portable_state_field_count,
            [](const KernelPortableStateFieldDefinition& field) {
                return field.world_projection ==
                    KernelPortableStateProjection_HealthCurrent;
            });
        if (item_template.entity_template_id == 0u) {
            if (has_health_projection) {
                return false;
            }
            continue;
        }
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(
                validated_entity_templates,
                item_template.entity_template_id);
        if (entity_template == nullptr ||
            entity_template->entity_type != KernelEntityType_Prop) {
            return false;
        }
        for (std::uint32_t index = 0;
             index < item_template.portable_state_field_count;
             ++index) {
            const KernelPortableStateFieldDefinition& field =
                item_template.portable_state_fields[index];
            if (field.world_projection !=
                KernelPortableStateProjection_HealthCurrent) {
                continue;
            }
            if (item_template.item_mode != KernelItemMode_Stateful ||
                (entity_template->component_flags &
                 KERNEL_ENTITY_COMPONENT_HEALTH) == 0u ||
                field.uint32_default > entity_template->combat.max_hp) {
                return false;
            }
        }
        const KernelPropInteractionDefinition& interaction =
            entity_template->prop.interaction;
        if (interaction.capability_flags != 0u ||
            entity_template->prop
                    .throw_trajectory_projectile_template_id != 0u ||
            entity_template->prop.lifetime_ticks != 0u ||
            entity_template->prop.population_group_id != 0u) {
            return false;
        }
        if (item_template.throw_policy.mode ==
                KernelItemThrowMode_IdentityPreserving &&
            !valid_throw_collider(find_collider_template(
                validated_collider_templates,
                entity_template->collider_template_id))) {
            return false;
        }
        if ((item_template.capability_flags &
             KernelItemCapability_Interactable) != 0u) {
            if (entity_template->activated_trigger.struct_size <
                sizeof(KernelActionTriggerDefinition)) {
                return false;
            }
        }
    }
    std::vector<RuntimeProjectileTemplate> runtime_projectile_templates;
    runtime_projectile_templates.reserve(validated_projectile_templates.size());
    for (const KernelProjectileTemplateDefinition& projectile_template :
         validated_projectile_templates) {
        runtime_projectile_templates.push_back(to_runtime_projectile_template(
            projectile_template,
            find_collider_template(
                validated_collider_templates,
                projectile_template.mechanics.collider_template_id)));
    }
    std::vector<RuntimeActionTemplate> runtime_action_templates;
    runtime_action_templates.reserve(validated_action_templates.size());
    for (const KernelActionTemplateDefinition& action_template :
         validated_action_templates) {
        runtime_action_templates.push_back(RuntimeActionTemplate{
            action_template.action_template_id,
            action_template.trigger_mode,
            action_template.flags,
            action_template.ammo_cost_per_commit,
            action_template.commit_offset_ticks,
            action_template.commit_interval_ticks,
            action_template.max_commit_count,
            action_template.recovery_ticks,
            action_template.hold_input_timeout_ticks,
        });
    }
    std::vector<RuntimeStatusEffectTemplate> runtime_status_effect_templates;
    runtime_status_effect_templates.reserve(validated_status_effects.size());
    for (const KernelStatusEffectDefinition& status : validated_status_effects) {
        RuntimeStatusEffectTemplate runtime_status;
        runtime_status.status_effect_id = status.status_effect_id;
        runtime_status.channel_id = status.channel_id;
        runtime_status.duration_ticks = status.duration_ticks;
        runtime_status.interval_ticks = status.interval_ticks;
        runtime_status.replacement_policy = status.replacement_policy;
        runtime_status.max_stacks =
            status.replacement_policy ==
                    KernelStatusEffectReplacementPolicy_Stack
                ? status.max_stacks
                : 1u;
        runtime_status.refresh_on_stack = status.refresh_on_stack != 0u;
        if (status.on_apply_trigger.struct_size != 0u) {
            runtime_status.on_apply_binding = compile_action_trigger_definition(
                TriggerEventType::kStatusApplied, status.on_apply_trigger);
        }
        if (status.on_tick_trigger.struct_size != 0u) {
            runtime_status.on_tick_binding = compile_action_trigger_definition(
                TriggerEventType::kStatusTick, status.on_tick_trigger);
        }
        if (status.on_expire_trigger.struct_size != 0u) {
            runtime_status.on_expire_binding = compile_action_trigger_definition(
                TriggerEventType::kStatusExpired, status.on_expire_trigger);
        }
        runtime_status_effect_templates.push_back(std::move(runtime_status));
    }
    // The catalog's weapons, for every mode. A server still fires from the
    // mechanics it sets on each entity; this table is what a pure client,
    // which never receives those, reads a weapon's shape from.
    WeaponTuning validated_catalog_weapons{};
    for (std::uint32_t index = 0; index < catalog.weapon_definition_count; ++index) {
        const KernelWeaponMechanicsDefinition& weapon =
            catalog.weapon_definitions[index];
        const auto names_action = [&catalog](std::uint32_t action_template_id) {
            for (std::uint32_t action = 0; action < catalog.action_template_count;
                 ++action) {
                if (catalog.action_templates[action].action_template_id ==
                    action_template_id) {
                    return true;
                }
            }
            return false;
        };
        if (!validate_weapon_mechanics(weapon) ||
            !names_action(weapon.fire_action_template_id) ||
            !names_action(weapon.reload_action_template_id) ||
            validated_catalog_weapons.configured[weapon.weapon_id]) {
            return false;
        }
        WeaponMechanicsDefinition mechanics = to_weapon_mechanics(weapon);
        if (!resolve_weapon_cone(validated_collider_templates, &mechanics) ||
            !resolve_weapon_jump(
                validated_projectile_templates, validated_action_templates,
                &mechanics)) {
            return false;
        }
        validated_catalog_weapons.configured[weapon.weapon_id] = true;
        validated_catalog_weapons.definitions[weapon.weapon_id] = mechanics;
    }
    entity_templates_ = std::move(validated_entity_templates);
    actor_templates_ = std::move(validated_actor_templates);
    projectile_templates_ = std::move(validated_projectile_templates);
    collider_templates_ = std::move(validated_collider_templates);
    item_templates_ = std::move(validated_item_templates);
    prop_population_rules_ =
        std::move(validated_prop_population_rules);
    skeleton_assets_ = std::move(validated_skeleton_assets);
    locomotion_states_.clear();
    skeleton_pose_history_.clear();
    follower_locomotion_states_.clear();
    pending_follower_steps_.clear();
    if (!item_store_.set_templates(item_templates_, &item_validation_error)) {
        return false;
    }
    compute_derived_chain_ticks(&runtime_projectile_templates);
    catalog_runtime_.projectile_templates = std::move(runtime_projectile_templates);
    catalog_runtime_.action_templates = std::move(runtime_action_templates);
    catalog_runtime_.status_effect_templates =
        std::move(runtime_status_effect_templates);
    catalog_weapons_ = validated_catalog_weapons;
    if (running_ &&
        (catalog_version_ != catalog.catalog_version ||
         catalog_hash_ != catalog.catalog_hash)) {
        clear_client_action_sync_state();
    }
    catalog_version_ = catalog.catalog_version;
    catalog_hash_ = catalog.catalog_hash;
    return true;
}

bool KernelEngine::load_gameplay_catalog_with_static_collision_scene(
    const KernelGameplayCatalogDefinition& catalog,
    const KernelStaticCollisionSceneConfig& scene_config,
    bool* out_static_scene_rejected) {
    *out_static_scene_rejected = false;
    std::vector<std::uint8_t> scene;
    if (!prepare_static_collision_scene(scene_config, &scene)) {
        *out_static_scene_rejected = true;
        return false;
    }
    if (!load_gameplay_catalog(catalog)) {
        return false;
    }
    commit_static_collision_scene(std::move(scene), scene_config);
    return true;
}

std::uint32_t KernelEngine::get_render_states(
    RenderEntityState* out_states,
    std::uint32_t max_states) {
    return copy_render_states_at_time(
        client_local_time_us_, false, out_states, max_states);
}

std::uint32_t KernelEngine::get_render_states_at_time(
    std::uint64_t client_render_time_us,
    RenderEntityState* out_states,
    std::uint32_t max_states) {
    return copy_render_states_at_time(
        client_render_time_us, true, out_states, max_states);
}

std::uint32_t KernelEngine::copy_render_states_at_time(
    std::uint64_t client_render_time_us,
    bool host_time,
    RenderEntityState* out_states,
    std::uint32_t max_states) {
    if (out_states == nullptr || max_states == 0) {
        return 0;
    }
    advance_render_clock(client_render_time_us, host_time);
    rebuild_render_states_at_time(client_render_time_us);
    const std::uint32_t count =
        std::min(max_states, static_cast<std::uint32_t>(render_states_.size()));
    std::memcpy(out_states, render_states_.data(), sizeof(RenderEntityState) * count);
    return count;
}

std::uint32_t KernelEngine::get_skeleton_render_states(
    KernelSkeletonRenderState* out_states,
    std::uint32_t max_states,
    KernelBoneLocalTransform* out_bone_transforms,
    std::uint32_t max_bone_transforms,
    KernelSkeletonRenderStateResult* out_result) {
    rebuild_skeleton_presentation_at_time(client_local_time_us_, false);
    return copy_skeleton_render_states(
        skeleton_presentation_poses_,
        0u,
        client_local_time_us_,
        out_states,
        max_states,
        out_bone_transforms,
        max_bone_transforms,
        out_result);
}

std::uint32_t KernelEngine::get_skeleton_render_states_at_time(
    std::uint64_t client_render_time_us,
    KernelSkeletonRenderState* out_states,
    std::uint32_t max_states,
    KernelBoneLocalTransform* out_bone_transforms,
    std::uint32_t max_bone_transforms,
    KernelSkeletonRenderStateResult* out_result) {
    rebuild_skeleton_presentation_at_time(client_render_time_us);
    return copy_skeleton_render_states(
        skeleton_presentation_poses_,
        KERNEL_SKELETON_RENDER_RESULT_FLAG_AT_TIME,
        client_render_time_us,
        out_states,
        max_states,
        out_bone_transforms,
        max_bone_transforms,
        out_result);
}

std::uint32_t KernelEngine::get_skeleton_bind_pose(
    std::uint32_t skeleton_asset_id,
    std::uint64_t skeleton_content_hash,
    KernelBoneLocalTransform* out_bone_transforms,
    std::uint32_t max_bone_transforms) {
    const RuntimeSkeletonAsset* asset =
        find_skeleton_asset(skeleton_assets_, skeleton_asset_id);
    if (asset == nullptr ||
        asset->skeleton_content_hash != skeleton_content_hash) {
        return 0u;
    }
    const std::uint32_t bone_count =
        static_cast<std::uint32_t>(asset->bind_pose.size());
    if (out_bone_transforms != nullptr && max_bone_transforms != 0u) {
        std::copy_n(
            asset->bind_pose.begin(),
            std::min(bone_count, max_bone_transforms),
            out_bone_transforms);
    }
    return bone_count;
}

std::uint32_t KernelEngine::poll_events(KernelEvent* out_events, std::uint32_t max_events) {
    if (out_events == nullptr || max_events == 0) {
        return 0;
    }
    release_presentable_events();
    const std::uint32_t count =
        std::min(max_events, static_cast<std::uint32_t>(events_.size()));
    std::memcpy(out_events, events_.data(), sizeof(KernelEvent) * count);
    events_.erase(events_.begin(), events_.begin() + count);
    return count;
}

std::uint32_t KernelEngine::poll_entity_lifecycle_events(
    KernelEntityLifecycleEvent* out_events,
    std::uint32_t max_events) {
    if (out_events == nullptr || max_events == 0) {
        return 0;
    }
    const std::uint32_t count =
        std::min(max_events, static_cast<std::uint32_t>(lifecycle_events_.size()));
    std::memcpy(
        out_events,
        lifecycle_events_.data(),
        sizeof(KernelEntityLifecycleEvent) * count);
    lifecycle_events_.erase(lifecycle_events_.begin(), lifecycle_events_.begin() + count);
    return count;
}

std::uint32_t KernelEngine::poll_local_action_results(
    KernelLocalActionResult* out_results,
    std::uint32_t max_results) {
    if (out_results == nullptr || max_results == 0) {
        return 0;
    }
    const std::uint32_t count = std::min(
        max_results,
        static_cast<std::uint32_t>(local_action_results_.size()));
    std::memcpy(
        out_results,
        local_action_results_.data(),
        sizeof(KernelLocalActionResult) * count);
    local_action_results_.erase(
        local_action_results_.begin(),
        local_action_results_.begin() + count);
    return count;
}

std::uint32_t KernelEngine::poll_remote_action_presentation_events(
    KernelRemoteActionPresentationEvent* out_events,
    std::uint32_t max_events) {
    if (out_events == nullptr || max_events == 0) {
        return 0;
    }
    release_remote_action_presentation_events();
    const std::uint32_t count = std::min(
        max_events,
        static_cast<std::uint32_t>(remote_action_presentation_events_.size()));
    std::memcpy(
        out_events,
        remote_action_presentation_events_.data(),
        sizeof(KernelRemoteActionPresentationEvent) * count);
    remote_action_presentation_events_.erase(
        remote_action_presentation_events_.begin(),
        remote_action_presentation_events_.begin() + count);
    return count;
}

std::uint32_t KernelEngine::query_status_effects(
    NetId entity_net_id,
    KernelStatusEffectView* out_effects,
    std::uint32_t max_effects) const {
    const StatusEffectState* state = nullptr;
    if (is_server_mode(config_.mode)) {
        const std::optional<entt::entity> entity = world_.find_entity(entity_net_id);
        if (entity.has_value()) {
            state = world_.registry().try_get<StatusEffectState>(*entity);
        }
    } else {
        const auto found = client_status_effect_states_.find(entity_net_id);
        if (found != client_status_effect_states_.end()) {
            state = &found->second;
        }
    }
    if (state == nullptr) {
        return 0u;
    }
    std::vector<const ActiveStatusEffect*> sorted;
    sorted.reserve(state->active.size());
    for (const ActiveStatusEffect& active : state->active) {
        sorted.push_back(&active);
    }
    std::sort(
        sorted.begin(),
        sorted.end(),
        [](const ActiveStatusEffect* lhs, const ActiveStatusEffect* rhs) {
            return lhs->instance_id < rhs->instance_id;
        });
    if (out_effects != nullptr) {
        const std::uint32_t write_count = std::min<std::uint32_t>(
            max_effects, static_cast<std::uint32_t>(sorted.size()));
        for (std::uint32_t index = 0u; index < write_count; ++index) {
            const ActiveStatusEffect& active = *sorted[index];
            out_effects[index] = KernelStatusEffectView{
                sizeof(KernelStatusEffectView),
                active.status_effect_id,
                active.instance_id,
                active.channel_id,
                active.source,
                active.applied_tick,
                active.expire_tick,
                active.stack_count,
                static_cast<std::uint16_t>(
                    world_.find_status_effect_template(active.status_effect_id) != nullptr
                        ? world_.find_status_effect_template(active.status_effect_id)->max_stacks
                        : 1u),
            };
        }
    }
    return static_cast<std::uint32_t>(sorted.size());
}

bool KernelEngine::get_benchmark_stats(KernelBenchmarkStats* out_stats) const {
    if (out_stats == nullptr || out_stats->struct_size < sizeof(KernelBenchmarkStats)) {
        return false;
    }
    KernelBenchmarkStats stats = benchmark_stats_;
    stats.struct_size = sizeof(KernelBenchmarkStats);
    stats.catalog_version = catalog_version_;
    stats.catalog_hash = catalog_hash_;

    auto entity_view = world_.registry().view<NetworkIdentity, EntityKind>();
    stats.total_entity_count = static_cast<std::uint32_t>(entity_view.size_hint());
    stats.total_entity_count += static_cast<std::uint32_t>(std::count_if(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [](const PredictedProjectile& projectile) {
            return !projectile.locally_terminated;
        }));

    auto add_projectile_sync_mode = [&stats](std::uint8_t sync_mode) {
        ++stats.projectile_count;
        if (sync_mode == KernelProjectileSyncMode_LocalPredictedDeterministic) {
            ++stats.event_spawn_projectile_count;
        } else if (sync_mode == KernelProjectileSyncMode_ServerSnapshotOnly) {
            ++stats.snapshot_only_projectile_count;
        } else {
            ++stats.hybrid_projectile_count;
        }
    };
    auto projectile_view =
        world_.registry().view<NetworkIdentity, ProjectileState, ProjectileTag>();
    for (const entt::entity entity : projectile_view) {
        const ProjectileState& projectile = projectile_view.get<ProjectileState>(entity);
        std::uint8_t sync_mode =
            KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
        if (world_.registry().all_of<HomingState>(entity)) {
            sync_mode = to_kernel_projectile_sync_mode(
                world_.registry().get<HomingState>(entity).sync_mode);
        } else {
            // By the template it was spawned from. The weapon id is the
            // weapon that fired the shot, which for a projectile spawned off
            // another's impact is not the template that describes it.
            const auto found = std::find_if(
                projectile_templates_.begin(),
                projectile_templates_.end(),
                [&projectile](const KernelProjectileTemplateDefinition& definition) {
                    return definition.projectile_template_id ==
                        projectile.projectile_template_id;
                });
            if (found != projectile_templates_.end()) {
                sync_mode = found->mechanics.sync_mode;
            }
        }
        add_projectile_sync_mode(sync_mode);
    }
    for (const PredictedProjectile& projectile : predicted_projectiles_) {
        if (projectile.locally_terminated) {
            continue;
        }
        add_projectile_sync_mode(projectile.sync_mode);
    }
    if (stats.projectile_count != 0) {
        const float total = static_cast<float>(stats.projectile_count);
        stats.event_spawn_ratio =
            static_cast<float>(stats.event_spawn_projectile_count) / total;
        stats.snapshot_only_ratio =
            static_cast<float>(stats.snapshot_only_projectile_count) / total;
        stats.hybrid_ratio =
            static_cast<float>(stats.hybrid_projectile_count) / total;
    }
    *out_stats = stats;
    return true;
}

bool KernelEngine::get_network_stats(KernelNetworkStats* out_stats) const {
    if (out_stats == nullptr || out_stats->struct_size < sizeof(KernelNetworkStats)) {
        return false;
    }
    KernelNetworkStats stats = network_stats_;
    stats.struct_size = sizeof(KernelNetworkStats);
    const std::uint64_t total_bytes =
        stats.reliable_bytes_sent + stats.unreliable_bytes_sent;
    if (stats.packet_count_sent != 0) {
        stats.average_packet_size = static_cast<std::uint32_t>(
            total_bytes / stats.packet_count_sent);
    }
    if (stats.local_action_result_batch_count != 0) {
        stats.average_local_action_result_batch_size =
            static_cast<std::uint32_t>(
                stats.local_action_result_batch_record_count /
                stats.local_action_result_batch_count);
    }
    if (stats.remote_presentation_batch_count != 0) {
        stats.average_remote_presentation_batch_size =
            static_cast<std::uint32_t>(
                stats.remote_presentation_batch_record_count /
                stats.remote_presentation_batch_count);
    }
    *out_stats = stats;
    return true;
}

bool KernelEngine::network_stats_enabled() const {
    return config_.network_stats.mode != KernelNetworkStatsMode_Off;
}

bool KernelEngine::detailed_network_stats_enabled() const {
    return config_.network_stats.mode == KernelNetworkStatsMode_Detailed;
}

void KernelEngine::refill_byte_token_bucket(
    ByteTokenBucket* bucket,
    std::uint64_t bytes_per_second,
    std::uint64_t now_us) const {
    if (bucket == nullptr || bytes_per_second == 0) {
        return;
    }
    if (!bucket->initialized) {
        bucket->tokens = bytes_per_second;
        bucket->last_refill_time_us = now_us;
        bucket->initialized = true;
        return;
    }
    if (now_us <= bucket->last_refill_time_us) {
        return;
    }
    const std::uint64_t elapsed_us = now_us - bucket->last_refill_time_us;
    const std::uint64_t refill_numerator =
        elapsed_us * bytes_per_second + bucket->refill_remainder;
    const std::uint64_t refill_bytes = refill_numerator / UINT64_C(1000000);
    bucket->refill_remainder = refill_numerator % UINT64_C(1000000);
    bucket->tokens = std::min(bytes_per_second, bucket->tokens + refill_bytes);
    bucket->last_refill_time_us = now_us;
}

// A hit's source is whatever dealt it: an actor for a melee swing or a
// hitscan shot, but the projectile or beam for anything fired. The record
// names the shooter instead, which means remembering it, since a projectile is
// gone by the time its damage is applied. Kept ten seconds, well past any
// confirm delay or scheduled hit, and well short of a net id coming back.
void KernelEngine::remember_damage_source_shooters() {
    const std::uint32_t tick = tick_loop_.current_tick();
    for (const auto [entity, identity, projectile] :
         world_.registry().view<NetworkIdentity, ProjectileState>().each()) {
        (void)entity;
        damage_source_shooters_[identity.net_id] =
            DamageSourceShooter{projectile.shooter_net_id, tick};
    }
    for (const auto [entity, identity, beam] :
         world_.registry().view<NetworkIdentity, ProjectileBeamRuntime>().each()) {
        (void)entity;
        damage_source_shooters_[identity.net_id] =
            DamageSourceShooter{beam.shooter_net_id, tick};
    }
    constexpr std::uint32_t kRememberTicks = 300u;
    for (auto entry = damage_source_shooters_.begin();
         entry != damage_source_shooters_.end();) {
        entry = tick - entry->second.seen_tick > kRememberTicks
            ? damage_source_shooters_.erase(entry)
            : std::next(entry);
    }
}

NetId KernelEngine::attacker_of(NetId source_net_id) const {
    const auto shooter = damage_source_shooters_.find(source_net_id);
    return shooter == damage_source_shooters_.end() ? source_net_id
                                                    : shooter->second.shooter;
}

std::uint32_t KernelEngine::server_query_damage_records(
    KernelDamageRecord* out_records,
    std::uint32_t max_records) const {
    if (!is_server_mode(config_.mode)) {
        return 0u;
    }
    const std::uint32_t count = static_cast<std::uint32_t>(applied_damage_.size());
    if (out_records == nullptr) {
        return count;
    }
    const std::uint32_t written = std::min(count, max_records);
    for (std::uint32_t index = 0; index < written; ++index) {
        KernelDamageRecord& out = out_records[index];
        if (out.struct_size < sizeof(KernelDamageRecord)) {
            return 0u;
        }
        const ConfirmedDamage& damage = applied_damage_[index];
        out = KernelDamageRecord{};
        out.struct_size = sizeof(KernelDamageRecord);
        out.tick = damage.server_tick;
        out.victim_net_id = damage.target_net_id;
        out.attacker_net_id = attacker_of(damage.source_net_id);
        out.hit_position = KernelVec3{
            damage.hit_position.x, damage.hit_position.y, damage.hit_position.z};
        out.damage = damage.damage;
        out.weapon_id = damage.source_code;
    }
    return count;
}

std::uint32_t KernelEngine::poll_debug_records(
    const KernelDebugRecordFilter* filter,
    KernelDebugInfo* out_records,
    std::uint32_t max_records) {
    if (out_records == nullptr || max_records == 0 ||
        (filter != nullptr &&
         filter->struct_size < sizeof(KernelDebugRecordFilter))) {
        return 0;
    }
    // One pass: matching records (up to max_records) move out, the rest
    // close ranks in their original order.
    std::uint32_t copied = 0;
    std::size_t kept = 0;
    const std::size_t total = debug_records_.size();
    for (std::size_t index = 0; index < total; ++index) {
        const KernelDebugInfo& record = debug_records_[index];
        if (copied < max_records && debug_filter_matches(filter, record)) {
            out_records[copied] = record;
            out_records[copied].struct_size = sizeof(KernelDebugInfo);
            ++copied;
            continue;
        }
        if (kept != index) {
            debug_records_[kept] = record;
        }
        ++kept;
    }
    debug_records_.resize(kept);
    return copied;
}

void KernelEngine::push_debug_record(const KernelDebugInfo& record) {
    if (debug_records_.size() >= kMaxDebugRecords) {
        debug_records_.pop_front();
    }
    debug_records_.push_back(record);
}

std::uint32_t KernelEngine::query_collider_shapes(
    const KernelColliderShapeQuery* query,
    KernelColliderShapeView* out_shapes,
    std::uint32_t max_shapes) const {
    if (out_shapes == nullptr || max_shapes == 0 ||
        (query != nullptr &&
         query->struct_size < sizeof(KernelColliderShapeQuery))) {
        return 0;
    }

    std::uint32_t copied = 0;
    for (const ColliderInstance& collider :
         world_.collider_registry().instances()) {
        if (copied >= max_shapes) {
            break;
        }
        if (query != nullptr) {
            if (query->entity_net_id != 0 &&
                query->entity_net_id != collider.entity_net_id) {
                continue;
            }
            if (query->entity_type_filter != 0 &&
                query->entity_type_filter !=
                    static_cast<std::uint16_t>(collider.entity_type)) {
                continue;
            }
            if (query->actor_type_filter != 0 &&
                query->actor_type_filter !=
                    static_cast<std::uint16_t>(collider.actor_type)) {
                continue;
            }
            if (query->purpose_mask != 0 &&
                (collider.purpose_flags & query->purpose_mask) == 0) {
                continue;
            }
        }

        KernelColliderShapeView shape{};
        shape.struct_size = sizeof(KernelColliderShapeView);
        shape.entity_net_id = collider.entity_net_id;
        shape.entity_type = static_cast<std::uint16_t>(collider.entity_type);
        shape.actor_type = static_cast<std::uint16_t>(collider.actor_type);
        shape.collider_template_id = collider.collider_template_id;
        shape.shape_type = to_kernel_collider_shape_type(collider.shape_type);
        shape.world_center = to_kernel_vec3(collider.world_center);
        shape.shape_params = collider_instance_shape_params(collider);
        shape.purpose_flags = collider.purpose_flags;
        shape.layer_mask = collider.layer_mask;
        shape.collider_id = collider.collider_id;
        shape.owner_net_id = collider.owner_net_id;
        shape.world_rotation = to_kernel_quat(collider.world_rotation);
        shape.segment_start = to_kernel_vec3(collider.segment_start);
        shape.segment_end = to_kernel_vec3(collider.segment_end);
        shape.lifetime_ticks = collider.lifetime_ticks;
        shape.remaining_ticks = collider.remaining_ticks;
        shape.has_resolved_damage = collider.has_resolved_damage ? 1u : 0u;
        out_shapes[copied++] = shape;
    }
    return copied;
}

std::uint32_t KernelEngine::query_vision_state(
    const KernelVisionStateQuery* query,
    KernelVisionStateView* out_states,
    std::uint32_t max_states) const {
    if (out_states == nullptr || max_states == 0 ||
        (query != nullptr &&
         query->struct_size < sizeof(KernelVisionStateQuery))) {
        return 0;
    }

    std::uint32_t copied = 0;
    for (const auto& [agent_net_id, runtime_state] : vision_states_) {
        if (copied >= max_states) {
            break;
        }
        const KernelVisionStateView& view = runtime_state.view;
        if (view.valid == 0u) {
            continue;
        }
        if (query != nullptr) {
            if (query->agent_net_id != 0 &&
                query->agent_net_id != agent_net_id) {
                continue;
            }
            if (query->entity_type_filter != 0 &&
                query->entity_type_filter != view.entity_type) {
                continue;
            }
            if (query->actor_type_filter != 0 &&
                query->actor_type_filter != view.actor_type) {
                continue;
            }
        }
        out_states[copied] = view;
        out_states[copied].struct_size = sizeof(KernelVisionStateView);
        ++copied;
    }
    return copied;
}

std::uint32_t KernelEngine::get_projectile_templates(
    KernelProjectileTemplateDefinition* out_templates,
    std::uint32_t max_templates) const {
    const std::uint32_t count =
        static_cast<std::uint32_t>(projectile_templates_.size());
    if (out_templates == nullptr || max_templates == 0) {
        return count;
    }
    const std::uint32_t copied = std::min(count, max_templates);
    std::memcpy(
        out_templates,
        projectile_templates_.data(),
        sizeof(KernelProjectileTemplateDefinition) * copied);
    return copied;
}

bool KernelEngine::get_action_template(
    std::uint32_t action_template_id,
    KernelActionTemplateDefinition* out_definition) const {
    if (action_template_id == 0u || out_definition == nullptr ||
        out_definition->struct_size < sizeof(KernelActionTemplateDefinition)) {
        return false;
    }
    const RuntimeActionTemplate* definition =
        catalog_runtime_.find_action_template(action_template_id);
    if (definition == nullptr) {
        return false;
    }
    out_definition->struct_size = sizeof(KernelActionTemplateDefinition);
    out_definition->action_template_id = definition->action_template_id;
    out_definition->trigger_mode = definition->trigger_mode;
    out_definition->flags = definition->flags;
    out_definition->ammo_cost_per_commit = definition->ammo_cost_per_commit;
    out_definition->commit_offset_ticks = definition->commit_offset_ticks;
    out_definition->commit_interval_ticks = definition->commit_interval_ticks;
    out_definition->max_commit_count = definition->max_commit_count;
    out_definition->recovery_ticks = definition->recovery_ticks;
    out_definition->hold_input_timeout_ticks =
        definition->hold_input_timeout_ticks;
    return true;
}

std::uint32_t KernelEngine::get_collider_templates(
    KernelColliderTemplateDefinition* out_templates,
    std::uint32_t max_templates) const {
    const std::uint32_t count =
        static_cast<std::uint32_t>(collider_templates_.size());
    if (out_templates == nullptr || max_templates == 0) {
        return count;
    }
    const std::uint32_t copied = std::min(count, max_templates);
    std::memcpy(
        out_templates,
        collider_templates_.data(),
        sizeof(KernelColliderTemplateDefinition) * copied);
    return copied;
}

std::uint32_t KernelEngine::get_actor_templates(
    KernelActorTemplateDefinition* out_templates,
    std::uint32_t max_templates) const {
    const std::uint32_t count =
        static_cast<std::uint32_t>(actor_templates_.size());
    if (out_templates == nullptr || max_templates == 0) {
        return count;
    }
    const std::uint32_t copied = std::min(count, max_templates);
    std::memcpy(
        out_templates,
        actor_templates_.data(),
        sizeof(KernelActorTemplateDefinition) * copied);
    return copied;
}

std::uint32_t KernelEngine::collider_template_id_for_actor_template(
    std::uint32_t actor_template_id) const {
    const KernelActorTemplateDefinition* actor_template =
        find_actor_template(actor_templates_, actor_template_id);
    return actor_template == nullptr ? 0u : actor_template->collider_template_id;
}

std::uint32_t KernelEngine::get_collider_bindings(
    KernelColliderBindingDefinition*,
    std::uint32_t) const {
    return 0;
}

void KernelEngine::materialize_entity_collider(NetId net_id) {
    // Ahead of the hit volume's early returns: a trigger volume does not
    // depend on the prop having one.
    materialize_entity_trigger_collider(net_id);
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<NetworkIdentity, EntityKind, Transform, Hitbox>(
            *entity)) {
        return;
    }

    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*entity);
    const EntityKind& kind = world_.registry().get<EntityKind>(*entity);
    if (kind.type == EntityType::kProjectile) {
        return;
    }
    const Transform& transform = world_.registry().get<Transform>(*entity);
    Hitbox& hitbox = world_.registry().get<Hitbox>(*entity);
    if (hitbox.collider_template_id == 0) {
        return;
    }
    const KernelColliderTemplateDefinition* collider_template =
        find_collider_template(collider_templates_, hitbox.collider_template_id);
    if (collider_template == nullptr) {
        return;
    }
    hitbox.bounds_only =
        collider_template->purpose_flags == KernelColliderPurpose_Bounds;
    // A lag-compensated shot tests Hitbox volumes, not colliders (see
    // raycast_history_frame). A prop template authors a collider and no hitbox
    // block, so its extents arrive as zero and every rewound weapon passed
    // straight through it. Sized here, from the collider being built below, so
    // the rewound shape and the physics shape come from one source.
    if (kind.type != EntityType::kActor &&
        hitbox.half_extents == glm::vec3{0.0f}) {
        hitbox.center = from_kernel_vec3(collider_template->center);
        hitbox.half_extents =
            collider_template_bounding_half_extents(*collider_template);
    }

    ColliderInstance collider{};
    collider.collider_template_id = collider_template->template_id;
    collider.owner_net_id = identity.net_id;
    collider.entity_net_id = identity.net_id;
    collider.entity_type = kind.type;
    collider.actor_type = kind.actor_type;
    collider.shape_type = to_collider_shape_type(collider_template->shape_type);
    collider.purpose_flags = collider_template->purpose_flags;
    collider.layer_mask = collider_template->layer_mask;
    collider.hit_zone = hitbox.hit_zone;
    collider.local_center = from_kernel_vec3(collider_template->center);
    collider.local_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    collider.world_rotation = transform.rotation * collider.local_rotation;
    collider.world_center =
        transform.position + transform.rotation * collider.local_center;
    collider.half_extents = collider_template_half_extents(*collider_template);
    collider.radius = collider_template_radius(*collider_template);
    collider.world_bounds = collider_world_bounds(collider);
    world_.collider_registry().upsert_entity_collider(
        identity.net_id,
        collider_template->template_id,
        collider);
    materialize_entity_body_boxes(net_id);
    materialize_entity_movement_collider(net_id);
}

// Once is enough: refresh_collider_world_transform carries them with the actor
// from here on, as it does its other colliders.
void KernelEngine::materialize_entity_body_boxes(NetId net_id) {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<EntityTemplateRef, EntityKind, Transform>(*entity)) {
        return;
    }
    const KernelEntityTemplateDefinition* entity_template = find_entity_template(
        entity_templates_,
        world_.registry().get<EntityTemplateRef>(*entity).entity_template_id);
    if (entity_template == nullptr || entity_template->body_box_count == 0u) {
        return;
    }
    const KernelColliderTemplateDefinition* bounds = find_collider_template(
        collider_templates_, entity_template->collider_template_id);
    if (bounds == nullptr) {
        return;
    }
    const EntityKind& kind = world_.registry().get<EntityKind>(*entity);
    const Transform& transform = world_.registry().get<Transform>(*entity);
    for (std::uint32_t index = 0; index < entity_template->body_box_count; ++index) {
        world_.collider_registry().upsert_bone_collider(
            net_id,
            /*collider_template_id=*/0u,
            kBodyBoxBoneIndexBase + index,
            make_body_box_collider(
                net_id,
                kind.type,
                kind.actor_type,
                bounds->layer_mask,
                entity_template->body_boxes[index],
                transform.position,
                transform.rotation));
    }
}

// The prediction world's copies of one actor's body boxes, made on the first
// call and moved in place after it.
void KernelEngine::sync_prediction_body_boxes(
    NetId net_id,
    const KernelEntityTemplateDefinition& entity_template,
    std::uint32_t layer_mask,
    physics::CollisionObjectKind kind,
    physics::CollisionLayer layer,
    const glm::vec3& root_position,
    const glm::quat& root_rotation,
    std::unordered_map<NetId, std::vector<std::uint32_t>>* proxies) {
    const auto [entry, first_sync] = proxies->try_emplace(net_id);
    for (std::uint32_t index = 0; index < entity_template.body_box_count; ++index) {
        const ColliderInstance box = make_body_box_collider(
            net_id,
            EntityType::kActor,
            ActorType::kAgent,
            layer_mask,
            entity_template.body_boxes[index],
            root_position,
            root_rotation);
        if (!first_sync) {
            prediction_physics_world_->set_object_transform(
                entry->second[index], box.world_center, box.world_rotation);
            continue;
        }
        entry->second.push_back(next_prediction_proxy_collider_id_++);
        physics::CollisionObjectDescriptor object{};
        object.identity.entity_net_id = net_id;
        object.identity.collider_id = entry->second.back();
        object.identity.hit_zone = box.hit_zone;
        object.identity.kind = kind;
        object.identity.layer = layer;
        object.identity.gameplay_category = box.layer_mask;
        object.shape.type = physics::CollisionShapeType::kBox;
        object.shape.half_extents = box.half_extents;
        object.position = box.world_center;
        object.rotation = box.world_rotation;
        std::string error;
        if (!prediction_physics_world_->upsert_object(object, &error)) {
            spdlog::error(
                "failed to register prediction body box net_id={}: {}",
                net_id,
                error);
        }
    }
}

void KernelEngine::retire_prediction_body_boxes(
    const std::unordered_set<NetId>& current,
    std::unordered_map<NetId, std::vector<std::uint32_t>>* proxies) {
    for (auto entry = proxies->begin(); entry != proxies->end();) {
        if (current.contains(entry->first)) {
            ++entry;
            continue;
        }
        if (prediction_physics_world_ != nullptr) {
            for (const std::uint32_t collider_id : entry->second) {
                prediction_physics_world_->remove_object(collider_id);
            }
        }
        entry = proxies->erase(entry);
    }
}

void KernelEngine::materialize_entity_movement_collider(NetId net_id) {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<
            NetworkIdentity,
            EntityKind,
            Transform,
            MovementState>(*entity)) {
        return;
    }
    MovementState& movement =
        world_.registry().get<MovementState>(*entity);
    if (movement.controller_type == MovementState::ControllerType::kNone ||
        movement.movement_collider_template_id == 0u) {
        return;
    }
    const KernelColliderTemplateDefinition* collider_template =
        find_collider_template(
            collider_templates_, movement.movement_collider_template_id);
    if (collider_template == nullptr ||
        collider_template->shape_type != KernelColliderShapeType_Capsule ||
        (collider_template->purpose_flags & KernelColliderPurpose_Movement) == 0u) {
        return;
    }

    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*entity);
    const EntityKind& kind = world_.registry().get<EntityKind>(*entity);
    const Transform& transform = world_.registry().get<Transform>(*entity);
    ColliderInstance collider{};
    collider.collider_template_id = collider_template->template_id;
    collider.owner_net_id = identity.net_id;
    collider.entity_net_id = identity.net_id;
    collider.entity_type = kind.type;
    collider.actor_type = kind.actor_type;
    collider.shape_type = ColliderShapeType::kCapsule;
    collider.purpose_flags = collider_template->purpose_flags;
    collider.layer_mask = collider_template->layer_mask;
    collider.local_center = from_kernel_vec3(collider_template->center);
    collider.world_rotation = transform.rotation;
    collider.world_center =
        transform.position + transform.rotation * collider.local_center;
    collider.capsule_half_height = collider_template->shape_params.x;
    collider.radius = collider_template->shape_params.y;
    collider.world_bounds = collider_world_bounds(collider);
    ColliderInstance& stored = world_.collider_registry().upsert_entity_collider(
        identity.net_id,
        collider_template->template_id,
        collider);
    movement.movement_collider_id = stored.collider_id;
}

void KernelEngine::materialize_entity_trigger_collider(NetId net_id) {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<
            NetworkIdentity,
            EntityKind,
            Transform,
            OverlapTriggerVolume>(*entity)) {
        return;
    }
    const OverlapTriggerVolume& volume =
        world_.registry().get<OverlapTriggerVolume>(*entity);
    const KernelColliderTemplateDefinition* collider_template =
        find_collider_template(collider_templates_, volume.collider_template_id);
    if (collider_template == nullptr) {
        return;
    }
    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*entity);
    const EntityKind& kind = world_.registry().get<EntityKind>(*entity);
    const Transform& transform = world_.registry().get<Transform>(*entity);
    ColliderInstance collider{};
    collider.collider_template_id = collider_template->template_id;
    collider.owner_net_id = identity.net_id;
    collider.entity_net_id = identity.net_id;
    collider.entity_type = kind.type;
    collider.actor_type = kind.actor_type;
    collider.shape_type = to_collider_shape_type(collider_template->shape_type);
    collider.purpose_flags = collider_template->purpose_flags;
    collider.layer_mask = collider_template->layer_mask;
    collider.local_center = from_kernel_vec3(collider_template->center);
    collider.local_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    collider.world_rotation = transform.rotation * collider.local_rotation;
    collider.world_center =
        transform.position + transform.rotation * collider.local_center;
    collider.half_extents = collider_template_half_extents(*collider_template);
    collider.radius = collider_template_radius(*collider_template);
    collider.world_bounds = collider_world_bounds(collider);
    world_.collider_registry().upsert_entity_collider(
        identity.net_id,
        collider_template->template_id,
        collider);
}

void KernelEngine::materialize_entity_limb_colliders(
    NetId net_id,
    const KernelSkeletonBindingDefinition& skeleton,
    const RuntimeSkeletonAsset& skeleton_asset,
    const LocomotionState& locomotion_state) {
    // A rig that declares no colliders, or a tick whose solve failed, leaves
    // whatever was registered before in place for exactly one tick and then
    // loses it below -- there is no half-posed limb to publish.
    if (skeleton.collider_count == 0u ||
        locomotion_state.solved_collider_poses.size() !=
            skeleton.collider_count) {
        world_.collider_registry().remove_bone_colliders(net_id);
        return;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<NetworkIdentity, EntityKind>(*entity)) {
        world_.collider_registry().remove_bone_colliders(net_id);
        return;
    }
    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*entity);
    const EntityKind& kind = world_.registry().get<EntityKind>(*entity);

    for (std::uint32_t index = 0u; index < skeleton.collider_count; ++index) {
        world_.collider_registry().upsert_bone_collider(
            identity.net_id,
            /*collider_template_id=*/0u,
            skeleton.colliders[index].bone_index,
            make_limb_collider(
                identity.net_id,
                kind.type,
                kind.actor_type,
                skeleton.colliders[index],
                locomotion_state.solved_collider_poses[index],
                skeleton_asset.bind_pose,
                locomotion_state.last_root_position,
                locomotion_state.applied_root_rotation));
    }
    check_limbs_inside_bounds(identity.net_id);
}

void KernelEngine::check_limbs_inside_bounds(NetId net_id) {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<Transform, Hitbox>(*entity)) {
        return;
    }
    const Hitbox& hitbox = world_.registry().get<Hitbox>(*entity);
    if (!hitbox.bounds_only) {
        return;
    }
    // The bounds exactly as the rewound frame records them (history_buffer.cc):
    // centre offset unrotated, box turned with the actor.
    const Transform& transform = world_.registry().get<Transform>(*entity);
    const glm::vec3 bounds_center = transform.position + hitbox.center;
    const glm::quat to_bounds = glm::conjugate(transform.rotation);
    float worst = std::numeric_limits<float>::lowest();
    for (const ColliderInstance& collider :
         world_.collider_registry().instances()) {
        if (collider.entity_net_id != net_id ||
            collider.bone_index == UINT32_MAX) {
            continue;
        }
        // The bone's reach along each of the bounds' axes: a sphere's radius,
        // or a box's half extents projected through the relative rotation.
        const glm::vec3 center = to_bounds * (collider.world_center - bounds_center);
        glm::vec3 reach{collider.radius};
        if (collider.shape_type != ColliderShapeType::kSphere) {
            const glm::mat3 relative =
                glm::mat3_cast(to_bounds * collider.world_rotation);
            for (int axis = 0; axis < 3; ++axis) {
                reach[axis] =
                    std::abs(relative[0][axis]) * collider.half_extents.x +
                    std::abs(relative[1][axis]) * collider.half_extents.y +
                    std::abs(relative[2][axis]) * collider.half_extents.z;
            }
        }
        for (int axis = 0; axis < 3; ++axis) {
            worst = std::max(
                worst,
                std::abs(center[axis]) + reach[axis] - hitbox.half_extents[axis]);
        }
    }
    if (worst == std::numeric_limits<float>::lowest()) {
        return;
    }
    max_limb_bounds_overshoot_meters_ =
        std::max(max_limb_bounds_overshoot_meters_, worst);
    // A centimetre of slack, so float noise at a flush face is not reported.
    if (worst > 0.01f && limb_bounds_overshoot_warned_.insert(net_id).second) {
        spdlog::warn(
            "actor {} (collider template {}): a bone reaches {:.2f} m outside "
            "its bounds, where a rewound shot cannot hit it; enlarge the "
            "bounds collider",
            net_id,
            hitbox.collider_template_id,
            worst);
    }
}

void KernelEngine::materialize_projectile_collider(NetId net_id) {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<
            NetworkIdentity,
            EntityKind,
            Transform,
            ProjectileState>(*entity) ||
        world_.collider_registry().has_persistent_entity_collider(net_id)) {
        return;
    }

    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*entity);
    const EntityKind& kind = world_.registry().get<EntityKind>(*entity);
    const Transform& transform = world_.registry().get<Transform>(*entity);
    const ProjectileState& projectile =
        world_.registry().get<ProjectileState>(*entity);
    const RuntimeProjectileTemplate* projectile_template =
        catalog_runtime_.find_projectile_template(
            projectile.projectile_template_id);
    if (projectile_template == nullptr) {
        return;
    }
    const KernelColliderTemplateDefinition* collider_template =
        find_collider_template(
            collider_templates_,
            projectile_template->collider_template_id);
    if (collider_template == nullptr) {
        return;
    }

    ColliderInstance collider{};
    collider.collider_template_id = collider_template->template_id;
    collider.owner_net_id = projectile.shooter_net_id;
    collider.entity_net_id = identity.net_id;
    collider.entity_type = kind.type;
    collider.actor_type = kind.actor_type;
    collider.shape_type = to_collider_shape_type(collider_template->shape_type);
    collider.purpose_flags = collider_template->purpose_flags;
    collider.layer_mask = collider_template->layer_mask;
    collider.local_center = from_kernel_vec3(collider_template->center);
    collider.local_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    collider.world_rotation = transform.rotation;
    collider.world_center = transform.position + collider.local_center;
    collider.half_extents = collider_template_half_extents(*collider_template);
    collider.radius = collider_template_radius(*collider_template);
    if (world_.registry().all_of<ProjectileBeamRuntime>(*entity)) {
        apply_beam_collider_geometry(
            world_.registry().get<ProjectileBeamRuntime>(*entity),
            &collider);
    }
    // An area effect reports the overlap it runs, not the template it came
    // from: the overlap is centred on the field and upright, and its size is
    // the runtime's. A catalog built from game_server makes the two the same;
    // a host that hands the kernel its own mechanics still gets the truth.
    if (const ProjectileAreaEffectRuntime* area_effect =
            world_.registry().try_get<ProjectileAreaEffectRuntime>(*entity)) {
        const bool cylinder = area_effect->shape == AreaEffectShape::kCylinder;
        collider.shape_type = cylinder
            ? ColliderShapeType::kCylinder
            : ColliderShapeType::kSphere;
        collider.radius = area_effect->radius;
        collider.capsule_half_height = cylinder ? area_effect->half_height : 0.0f;
        collider.half_extents = glm::vec3{
            area_effect->radius,
            cylinder ? area_effect->half_height : area_effect->radius,
            area_effect->radius};
        collider.local_center = glm::vec3{0.0f};
        collider.world_center = transform.position;
        collider.world_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
    }
    collider.world_bounds = collider_world_bounds(collider);
    world_.collider_registry().upsert_entity_collider(
        identity.net_id,
        collider_template->template_id,
        collider);
}

// Pushes one collider's current world transform into the physics world, adding
// it if it is not there yet. Returns false when the collider does not belong in
// the world at all, so the caller can leave it out of its bookkeeping.
bool KernelEngine::push_collider_into_physics(const ColliderInstance& collider) {
    // A trigger volume is only ever a query shape (OverlapTriggerSystem). As a
    // body it would be a static obstacle: walked into, swept against, placed
    // around -- everything it must not be.
    if (collider.purpose_flags == KernelColliderPurpose_Trigger) {
        return false;
    }
    // Bounds are not a body either. They enclose an actor whose bones are its
    // hit volumes, and Jolt's own broad phase already culls those bones; as a
    // kActorHitbox the box would be struck in the gaps between the legs.
    if (collider.purpose_flags == KernelColliderPurpose_Bounds) {
        return false;
    }
    if (collider.lifetime_ticks != 0 || collider.entity_net_id == 0 ||
        collider.entity_type == EntityType::kProjectile ||
        collider.shape_type == ColliderShapeType::kSegment ||
        collider.shape_type == ColliderShapeType::kCone) {
        return false;
    }
    const bool movement_collider =
        (collider.purpose_flags & KernelColliderPurpose_Movement) != 0u;
    // A rig's per-bone collider. Kept out of the actor-hitbox mapping below
    // deliberately: routing a leg segment through kActorHitbox would make it
    // a damage volume for every existing weapon query, on a world AABB that
    // does not contain the rotated box. Its own kind and layer keep it
    // invisible to those queries until something asks for limbs.
    const bool limb_collider =
        (collider.purpose_flags & KernelColliderPurpose_Limb) != 0u;
    const std::optional<entt::entity> entity =
        world_.find_entity(collider.entity_net_id);
    if (movement_collider && entity.has_value() &&
        world_.registry().all_of<MovementState>(*entity) &&
        !movement_capsule_blocks_other_actors(
            world_.registry()
                .get<MovementState>(*entity)
                .movement_collision_mask)) {
        // Left out of current_collider_ids, so a capsule that was registered
        // before the mask changed is removed by the sweep below.
        return false;
    }
    physics::CollisionObjectDescriptor object{};
    object.identity.entity_net_id = collider.entity_net_id;
    object.identity.collider_id = collider.collider_id;
    object.identity.hit_zone = collider.hit_zone;
    object.identity.kind = limb_collider
        ? physics::CollisionObjectKind::kActorLimb
        : movement_collider
            ? physics::CollisionObjectKind::kActorMovement
            : collider.entity_type == EntityType::kActor
                ? physics::CollisionObjectKind::kActorHitbox
                : physics::CollisionObjectKind::kStaticObstacle;
    object.identity.layer = limb_collider
        ? physics::CollisionLayer::kActorLimb
        : movement_collider
            ? physics::CollisionLayer::kActorMovement
            : collider.entity_type == EntityType::kActor
                ? physics::CollisionLayer::kDamageable
                : physics::CollisionLayer::kStaticObstacle;
    object.identity.gameplay_category = collider.layer_mask;
    // An item lying in the world (a dropped weapon, a potion) is walked
    // through: still hit, still in the way of a line of sight, but no wall.
    // The client's prediction already leaves item props out of its world
    // (sync_client_render_colliders), so this is also where the authority
    // stops disagreeing with it. The ItemInstanceRef arrives after the prop's
    // first collider sync, so the sweep below rewrites a held body's identity
    // when the flag changes.
    object.identity.movement_passes_through =
        collider.entity_type == EntityType::kProp && entity.has_value() &&
        world_.registry().all_of<ItemInstanceRef>(*entity) &&
        world_.registry().get<ItemInstanceRef>(*entity).item_instance_id != 0u;
    object.shape.type = collider.shape_type == ColliderShapeType::kSphere
        ? physics::CollisionShapeType::kSphere
        : collider.shape_type == ColliderShapeType::kCapsule
            ? physics::CollisionShapeType::kCapsule
            : physics::CollisionShapeType::kBox;
    object.shape.half_extents = collider.half_extents;
    object.shape.radius = collider.radius;
    object.shape.capsule_half_height = collider.capsule_half_height;
    object.position = collider.world_center;
    object.rotation = collider.world_rotation;
    object.enabled = collider.enabled;
    if (entity.has_value() && world_.registry().all_of<Health>(*entity) &&
        world_.registry().get<Health>(*entity).hp == 0) {
        object.enabled = false;
    }
    // An untargetable actor's hit volumes leave the world, as a dead one's do,
    // but not its movement capsule: it still collides, it only cannot be hit.
    if (entity.has_value() &&
        (object.identity.kind == physics::CollisionObjectKind::kActorHitbox ||
         object.identity.kind == physics::CollisionObjectKind::kActorLimb) &&
        status_untargetable(world_, *entity)) {
        object.enabled = false;
    }
    std::string error;
    if (const auto held = physics_entity_colliders_.find(collider.collider_id);
        held != physics_entity_colliders_.end()) {
        PhysicsColliderState& state = held->second;
        if (state.movement_passes_through !=
            object.identity.movement_passes_through) {
            // Identity is query data: upsert refreshes it in place.
            if (!physics_world_->upsert_object(object, &error)) {
                spdlog::error(
                    "failed to refresh collider_id={} in physics world: {}",
                    collider.collider_id,
                    error);
                return false;
            }
            state.movement_passes_through =
                object.identity.movement_passes_through;
            state.position = object.position;
            state.rotation = object.rotation;
            state.enabled = object.enabled;
        }
        // Compared exactly: a body written with the values it already holds
        // ends up as it was, so skipping the write changes nothing a query
        // can see.
        if (state.position != object.position ||
            state.rotation != object.rotation) {
            physics_world_->set_object_transform(
                collider.collider_id,
                object.position,
                object.rotation);
            state.position = object.position;
            state.rotation = object.rotation;
        }
        if (state.enabled != object.enabled) {
            physics_world_->set_object_enabled(
                collider.collider_id,
                object.enabled);
            state.enabled = object.enabled;
        }
        state.sweep = physics_collider_sweep_;
    } else if (physics_world_->upsert_object(object, &error)) {
        // Recorded here rather than only by the full sweep's bookkeeping, so a
        // single-entity sync that adds a collider does not add it again on the
        // next call.
        physics_entity_colliders_[collider.collider_id] = PhysicsColliderState{
            object.position,
            object.rotation,
            object.enabled,
            physics_collider_sweep_,
            object.identity.movement_passes_through};
    } else {
        spdlog::error(
            "failed to materialize collider_id={} in physics world: {}",
            collider.collider_id,
            error);
        return false;
    }
    return true;
}

void KernelEngine::set_physics_collider_enabled(
    std::uint32_t collider_id,
    bool enabled) {
    if (physics_world_ == nullptr) {
        return;
    }
    physics_world_->set_object_enabled(collider_id, enabled);
    if (const auto held = physics_entity_colliders_.find(collider_id);
        held != physics_entity_colliders_.end()) {
        held->second.enabled = enabled;
    }
}

void KernelEngine::refresh_collider_world_transform(ColliderInstance& collider) {
    if (collider.lifetime_ticks != 0 || collider.entity_net_id == 0) {
        return;
    }
    const std::optional<entt::entity> entity =
        world_.find_entity(collider.entity_net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<Transform>(*entity)) {
        return;
    }
    // A beam is re-aimed every tick it is refreshed, and its endpoints do
    // not follow from the transform the way a rigid offset does.
    if (world_.registry().all_of<ProjectileBeamRuntime>(*entity)) {
        apply_beam_collider_geometry(
            world_.registry().get<ProjectileBeamRuntime>(*entity),
            &collider);
        collider.world_bounds = collider_world_bounds(collider);
        return;
    }
    const Transform& transform = world_.registry().get<Transform>(*entity);
    // An area effect's overlap stays upright however the field is turned.
    collider.world_rotation =
        world_.registry().all_of<ProjectileAreaEffectRuntime>(*entity)
        ? glm::quat{1.0f, 0.0f, 0.0f, 0.0f}
        : transform.rotation * collider.local_rotation;
    collider.world_center =
        transform.position + transform.rotation * collider.local_center;
    collider.world_bounds = collider_world_bounds(collider);
}

void KernelEngine::sync_entity_colliders_from_world() {
    auto projectile_view =
        world_.registry().view<NetworkIdentity, ProjectileState>();
    for (const entt::entity entity : projectile_view) {
        const NetworkIdentity& identity =
            projectile_view.get<NetworkIdentity>(entity);
        materialize_projectile_collider(identity.net_id);
    }

    for (ColliderInstance& collider :
         world_.collider_registry().mutable_instances()) {
        refresh_collider_world_transform(collider);
    }

    if (physics_world_ == nullptr) {
        return;
    }
    // Every collider this sweep pushes is stamped with it; whatever is left
    // holding an older stamp was not pushed, and leaves the physics world.
    ++physics_collider_sweep_;
    for (const ColliderInstance& collider :
         world_.collider_registry().instances()) {
        push_collider_into_physics(collider);
    }
    for (auto held = physics_entity_colliders_.begin();
         held != physics_entity_colliders_.end();) {
        if (held->second.sweep != physics_collider_sweep_) {
            physics_world_->remove_object(held->first);
            held = physics_entity_colliders_.erase(held);
        } else {
            ++held;
        }
    }

    // Entity spawns and despawns are the only broad phase churn here (existing
    // colliders are moved in place above), but the authoritative world is just
    // as query-only as the prediction world, so its tree still needs a rebuild
    // to hand retired nodes back to Jolt's allocator. No-ops when nothing was
    // added or removed this tick.
    physics_world_->optimize_broad_phase();
}

// The same sync narrowed to the colliders of one entity.
//
// The full sweep above touches every collider in the world, and it was being
// run once per SetEntityTransform command -- so a tick in which every agent
// re-aimed cost agents times colliders, in Jolt body writes and broad phase
// AABB notifications. Moving one entity moves one entity's colliders.
//
// It finds them through the registry's per-entity index rather than by walking
// the instance list: walking it was still agents times colliders, only in
// comparisons instead of Jolt writes. There is also no removal sweep and no
// broad phase rebuild here: a transform adds and removes nothing, and the three
// tick-level syncs still do both.
void KernelEngine::sync_entity_colliders_from_world(NetId net_id) {
    if (net_id == 0) {
        return;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return;
    }
    if (world_.registry().all_of<ProjectileState>(*entity)) {
        materialize_projectile_collider(net_id);
    }
    // Looked up after materializing, which may have added this entity's
    // collider. Neither loop adds or removes one, so the indices hold.
    std::vector<ColliderInstance>& instances =
        world_.collider_registry().mutable_instances();
    const std::vector<std::uint32_t>& indices =
        world_.collider_registry().entity_collider_indices(net_id);
    for (const std::uint32_t index : indices) {
        refresh_collider_world_transform(instances[index]);
    }
    if (physics_world_ == nullptr) {
        return;
    }
    for (const std::uint32_t index : indices) {
        push_collider_into_physics(instances[index]);
    }
}

std::uint32_t KernelEngine::collider_template_id_for_projectile_template(
    std::uint32_t projectile_template_id) const {
    const RuntimeProjectileTemplate* projectile_template =
        catalog_runtime_.find_projectile_template(projectile_template_id);
    return projectile_template == nullptr
               ? 0u
               : projectile_template->collider_template_id;
}

void KernelEngine::sync_client_follower_limb_colliders() {
    for (const auto& [net_id, state] : follower_locomotion_states_) {
        if (!state.pose_valid || state.solved_collider_poses.empty()) {
            continue;
        }
        const auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [net_id = net_id](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == net_id;
            });
        if (replicated == client_replicated_entities_.end()) {
            continue;
        }
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(
                entity_templates_,
                replicated->type == EntityType::kActor
                    ? replicated->actor_template_id
                    : replicated->entity_template_id);
        if (entity_template == nullptr ||
            entity_template->skeleton.struct_size <
                sizeof(KernelSkeletonBindingDefinition) ||
            entity_template->skeleton.collider_count !=
                state.solved_collider_poses.size()) {
            continue;
        }
        const RuntimeSkeletonAsset* skeleton_asset = find_skeleton_asset(
            skeleton_assets_,
            entity_template->skeleton.skeleton_asset_id);
        if (skeleton_asset == nullptr) {
            continue;
        }
        for (std::uint32_t index = 0u;
             index < entity_template->skeleton.collider_count;
             ++index) {
            // The root is the follower's own, in the snapshot tick space the
            // follower solve ran in -- deliberately NOT the render-time
            // transform these render colliders otherwise use. Composing a pose
            // solved at one instant onto a root interpolated at another is the
            // time-base split that slides feet; the limbs must ride the root
            // their own solve was given.
            world_.collider_registry().upsert_bone_collider(
                net_id,
                /*collider_template_id=*/0u,
                entity_template->skeleton.colliders[index].bone_index,
                make_limb_collider(
                    net_id,
                    replicated->type,
                    replicated->actor_type,
                    entity_template->skeleton.colliders[index],
                    state.solved_collider_poses[index],
                    skeleton_asset->bind_pose,
                    state.last_root_position,
                    state.applied_root_rotation));
        }
    }
}

void KernelEngine::remove_prediction_limb_proxies(NetId net_id) {
    const auto proxies = prediction_limb_collider_ids_.find(net_id);
    if (proxies == prediction_limb_collider_ids_.end()) {
        return;
    }
    if (prediction_physics_world_ != nullptr) {
        for (const std::uint32_t collider_id : proxies->second) {
            prediction_physics_world_->remove_object(collider_id);
        }
    }
    prediction_limb_collider_ids_.erase(proxies);
}

// The prediction world's copy of a followed rig's legs.
//
// sync_client_follower_limb_colliders is the render-time twin of this: it says
// where the limbs are, this is what makes anything able to walk into them. They
// are separate because they run on different clocks -- that one per rendered
// frame, this one per prediction tick -- and because the collider registry is
// cleared and refilled by the render pass, which is exactly the churn a physics
// body set must not inherit.
void KernelEngine::sync_prediction_limb_proxies() {
    if (prediction_physics_world_ == nullptr) {
        return;
    }
    std::unordered_set<NetId> current;
    for (const auto& [net_id, state] : follower_locomotion_states_) {
        if (!state.pose_valid || state.solved_collider_poses.empty()) {
            continue;
        }
        const auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [net_id = net_id](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == net_id;
            });
        if (replicated == client_replicated_entities_.end()) {
            continue;
        }
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(
                entity_templates_,
                replicated->type == EntityType::kActor
                    ? replicated->actor_template_id
                    : replicated->entity_template_id);
        if (entity_template == nullptr ||
            entity_template->skeleton.struct_size <
                sizeof(KernelSkeletonBindingDefinition) ||
            entity_template->skeleton.collider_count !=
                state.solved_collider_poses.size()) {
            continue;
        }
        const RuntimeSkeletonAsset* skeleton_asset = find_skeleton_asset(
            skeleton_assets_,
            entity_template->skeleton.skeleton_asset_id);
        if (skeleton_asset == nullptr) {
            continue;
        }

        auto proxies = prediction_limb_collider_ids_.find(net_id);
        const bool first_sync = proxies == prediction_limb_collider_ids_.end();
        if (first_sync) {
            std::vector<std::uint32_t> ids;
            ids.reserve(entity_template->skeleton.collider_count);
            for (std::uint32_t index = 0u;
                 index < entity_template->skeleton.collider_count;
                 ++index) {
                ids.push_back(next_prediction_proxy_collider_id_++);
            }
            proxies =
                prediction_limb_collider_ids_.emplace(net_id, std::move(ids))
                    .first;
        }

        for (std::uint32_t index = 0u;
             index < entity_template->skeleton.collider_count;
             ++index) {
            // Same derivation as the registry path, from the same root the
            // solve published. Composing a pose solved at one instant onto a
            // root taken at another is the time-base split that slides feet.
            const ColliderInstance limb = make_limb_collider(
                net_id,
                replicated->type,
                replicated->actor_type,
                entity_template->skeleton.colliders[index],
                state.solved_collider_poses[index],
                skeleton_asset->bind_pose,
                state.last_root_position,
                state.applied_root_rotation);
            const std::uint32_t collider_id = proxies->second[index];
            if (!first_sync) {
                // Legs move every tick but never come and go, so they are moved
                // in place: upserting them instead would hand Jolt a fresh body
                // set to churn through on every prediction step.
                prediction_physics_world_->set_object_transform(
                    collider_id, limb.world_center, limb.world_rotation);
                continue;
            }
            physics::CollisionObjectDescriptor object{};
            object.identity.entity_net_id = net_id;
            object.identity.collider_id = collider_id;
            object.identity.hit_zone = limb.hit_zone;
            object.identity.kind = physics::CollisionObjectKind::kActorLimb;
            object.identity.layer = physics::CollisionLayer::kActorLimb;
            object.identity.gameplay_category = limb.layer_mask;
            object.shape.type =
                limb.shape_type == ColliderShapeType::kSphere
                    ? physics::CollisionShapeType::kSphere
                    : limb.shape_type == ColliderShapeType::kCapsule
                        ? physics::CollisionShapeType::kCapsule
                        : physics::CollisionShapeType::kBox;
            object.shape.half_extents = limb.half_extents;
            object.shape.radius = limb.radius;
            object.shape.capsule_half_height = limb.capsule_half_height;
            object.position = limb.world_center;
            object.rotation = limb.world_rotation;
            object.enabled = limb.enabled;
            std::string error;
            if (!prediction_physics_world_->upsert_object(object, &error)) {
                spdlog::error(
                    "failed to register prediction limb proxy net_id={}: {}",
                    net_id,
                    error);
            }
        }
        current.insert(net_id);
    }

    for (auto entry = prediction_limb_collider_ids_.begin();
         entry != prediction_limb_collider_ids_.end();) {
        if (current.contains(entry->first)) {
            ++entry;
            continue;
        }
        for (const std::uint32_t collider_id : entry->second) {
            prediction_physics_world_->remove_object(collider_id);
        }
        entry = prediction_limb_collider_ids_.erase(entry);
    }
}

void KernelEngine::sync_client_render_colliders() {
    // A listen server's registry is the authority's own, so only a client
    // rebuilds it from what it draws. The host still predicts its own player on
    // a world of its own, though, and that world needs the props the player can
    // stand on: without them the prediction falls through a building every
    // tick, each snapshot puts it back on top, and the drawn ground contact
    // flips between grounded and falling at the tick rate.
    const bool client = config_.mode == KernelMode_Client;
    const bool listen_prediction = config_.mode == KernelMode_ListenServer &&
        prediction_physics_world_ != nullptr;
    if (!client && !listen_prediction) {
        return;
    }

    if (client) {
        world_.collider_registry().clear();
    }
    std::unordered_set<NetId> current_prediction_obstacles;
    std::unordered_set<NetId> current_hit_boxes;
    for (const RenderEntityState& state : render_states_) {
        const EntityType entity_type =
            static_cast<EntityType>(state.entity_type);
        const std::uint32_t collider_template_id = state.collider_template_id;
        if (collider_template_id == 0u) {
            continue;
        }
        const KernelColliderTemplateDefinition* collider_template =
            find_collider_template(collider_templates_, collider_template_id);
        if (collider_template == nullptr) {
            continue;
        }

        glm::vec3 local_center = from_kernel_vec3(collider_template->center);
        glm::quat local_rotation{1.0f, 0.0f, 0.0f, 0.0f};
        const glm::quat render_rotation = from_kernel_quat(state.rotation);
        ColliderInstance collider{};
        collider.collider_template_id = collider_template->template_id;
        collider.owner_net_id =
            entity_type == EntityType::kProjectile ? 0u : state.net_id;
        collider.entity_net_id = state.net_id;
        collider.entity_type = entity_type;
        collider.actor_type = static_cast<ActorType>(state.actor_type);
        collider.shape_type = to_collider_shape_type(collider_template->shape_type);
        collider.purpose_flags = collider_template->purpose_flags;
        collider.layer_mask = collider_template->layer_mask;
        collider.local_center = local_center;
        collider.local_rotation = local_rotation;
        collider.world_rotation = render_rotation * local_rotation;
        collider.world_center =
            from_kernel_vec3(state.position) + render_rotation * local_center;
        collider.half_extents = collider_template_half_extents(*collider_template);
        collider.radius = collider_template_radius(*collider_template);
        collider.lifetime_ticks = collider_template->lifetime_ticks;
        collider.remaining_ticks = collider_template->lifetime_ticks;
        // A beam's replicated endpoint is the whole shape. Without this the
        // client rebuilds the authored oriented box instead, centred on the
        // muzzle and aligned to the world axes -- half of it behind the shooter
        // and pointing nowhere near the aim. Mirrors what
        // apply_beam_collider_geometry does on a server.
        if (entity_type == EntityType::kProjectile &&
            (state.beam_end.x != 0.0f || state.beam_end.y != 0.0f ||
             state.beam_end.z != 0.0f)) {
            collider.shape_type = ColliderShapeType::kSegment;
            collider.segment_start = from_kernel_vec3(state.position);
            collider.segment_end = from_kernel_vec3(state.beam_end);
            collider.radius = std::max(
                collider.half_extents.x,
                collider.half_extents.y);
            collider.half_extents = glm::vec3{0.0f, 0.0f, 0.0f};
            collider.local_center = glm::vec3{0.0f, 0.0f, 0.0f};
            collider.local_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
            collider.world_rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
            collider.world_center =
                (collider.segment_start + collider.segment_end) * 0.5f;
        }
        collider.world_bounds = collider_world_bounds(collider);
        if (client && state.net_id == 0) {
            world_.collider_registry().add_ephemeral_collider(collider);
        } else if (client) {
            world_.collider_registry().upsert_entity_collider(
                state.net_id,
                collider_template->template_id,
                collider);
        }
        // Another actor's hit volume goes in too, where this frame draws it:
        // the one place a predicted projectile can learn it struck someone
        // before the despawn comes back a round trip later. Drawn time, not
        // the latest snapshot, because that is what the player aimed at, and
        // what the authority rewinds to for the first stretch of the flight
        // (resolve_projectile_historical_hit). Never our own: the authority
        // ignores the shooter, and the local player is predicted anyway.
        const bool prediction_actor_hitbox = client &&
            entity_type == EntityType::kActor &&
            state.net_id != local_player_net_id_ &&
            (state.visual_flags & kVisualFlagDead) == 0u &&
            // Nothing strikes an actor in a bubble, so the shots this client
            // predicts must pass through it as the authority's do.
            (state.visual_flags & kVisualFlagSuspended) == 0u;
        // Hit on its body boxes instead, when it has any: the same volumes,
        // built the same way, at the same drawn time.
        if (client && entity_type == EntityType::kActor && state.net_id != 0u &&
            collider.purpose_flags == KernelColliderPurpose_Bounds) {
            const KernelEntityTemplateDefinition* entity_template =
                find_entity_template(entity_templates_, state.template_id);
            if (entity_template != nullptr && entity_template->body_box_count != 0u) {
                for (std::uint32_t index = 0;
                     index < entity_template->body_box_count;
                     ++index) {
                    world_.collider_registry().upsert_bone_collider(
                        state.net_id,
                        /*collider_template_id=*/0u,
                        kBodyBoxBoneIndexBase + index,
                        make_body_box_collider(
                            state.net_id,
                            entity_type,
                            collider.actor_type,
                            collider.layer_mask,
                            entity_template->body_boxes[index],
                            from_kernel_vec3(state.position),
                            render_rotation));
                }
                if (prediction_actor_hitbox && prediction_physics_world_ != nullptr) {
                    sync_prediction_body_boxes(
                        state.net_id,
                        *entity_template,
                        collider.layer_mask,
                        physics::CollisionObjectKind::kActorHitbox,
                        physics::CollisionLayer::kDamageable,
                        from_kernel_vec3(state.position),
                        render_rotation,
                        &prediction_body_hit_ids_);
                    current_hit_boxes.insert(state.net_id);
                }
            }
        }
        if (prediction_physics_world_ == nullptr ||
            (entity_type != EntityType::kProp && !prediction_actor_hitbox) ||
            state.item_instance_id != 0u ||
            state.net_id == 0u ||
            (collider.purpose_flags & KernelColliderPurpose_Hit) == 0u ||
            collider.shape_type == ColliderShapeType::kSegment ||
            collider.shape_type == ColliderShapeType::kCone) {
            continue;
        }

        auto proxy = prediction_obstacle_collider_ids_.find(state.net_id);
        if (proxy == prediction_obstacle_collider_ids_.end()) {
            proxy = prediction_obstacle_collider_ids_
                        .emplace(
                            state.net_id,
                            next_prediction_proxy_collider_id_++)
                        .first;
        }
        physics::CollisionObjectDescriptor object{};
        object.identity.entity_net_id = state.net_id;
        object.identity.collider_id = proxy->second;
        // The kind and layer push_collider_into_physics gives the same
        // collider on the authority, so the authority's filter reads it the
        // same way. A movement query never asks for kDamageable.
        object.identity.kind = prediction_actor_hitbox
            ? physics::CollisionObjectKind::kActorHitbox
            : physics::CollisionObjectKind::kStaticObstacle;
        object.identity.layer = prediction_actor_hitbox
            ? physics::CollisionLayer::kDamageable
            : physics::CollisionLayer::kStaticObstacle;
        object.identity.gameplay_category = collider.layer_mask;
        object.shape.type = collider.shape_type == ColliderShapeType::kSphere
            ? physics::CollisionShapeType::kSphere
            : collider.shape_type == ColliderShapeType::kCapsule
                ? physics::CollisionShapeType::kCapsule
                : physics::CollisionShapeType::kBox;
        object.shape.half_extents = collider.half_extents;
        object.shape.radius = collider.radius;
        object.shape.capsule_half_height = collider.capsule_half_height;
        object.position = collider.world_center;
        object.rotation = collider.world_rotation;
        object.enabled = collider.enabled;
        std::string error;
        if (!prediction_physics_world_->upsert_object(object, &error)) {
            spdlog::error(
                "failed to update prediction obstacle proxy net_id={}: {}",
                state.net_id,
                error);
            continue;
        }
        current_prediction_obstacles.insert(state.net_id);
    }

    for (auto proxy = prediction_obstacle_collider_ids_.begin();
         proxy != prediction_obstacle_collider_ids_.end();) {
        if (current_prediction_obstacles.contains(proxy->first)) {
            ++proxy;
            continue;
        }
        if (prediction_physics_world_ != nullptr) {
            prediction_physics_world_->remove_object(proxy->second);
        }
        proxy = prediction_obstacle_collider_ids_.erase(proxy);
    }
    retire_prediction_body_boxes(current_hit_boxes, &prediction_body_hit_ids_);

    // After the render pass, because that pass clears the registry: a rig's
    // per-bone colliders have no collider template and so are not reachable
    // from render_states_ at all. They are rebuilt from the follower solve
    // instead, which is the point -- nothing about them travels on the wire.
    if (client) {
        sync_client_follower_limb_colliders();
    }

    // This runs once per rendered frame, so it is where the prediction world
    // accumulates broad phase churn. Jolt only reclaims broad phase nodes during
    // a tree rebuild, and a query-only world never gets one on its own -- see
    // PhysicsWorld::optimize_broad_phase(). The call no-ops on frames where no
    // proxy was added or removed.
    if (prediction_physics_world_ != nullptr) {
        prediction_physics_world_->optimize_broad_phase();
    }
}

KernelLocalPlayerInfo KernelEngine::local_player_info() const {
    return KernelLocalPlayerInfo{
        local_client_peer_id_,
        local_player_net_id_,
        has_welcome_ ? 1u : 0u,
        running_ && has_welcome_ && local_client_peer_id_ != 0 &&
                local_player_net_id_ != 0
            ? 1u
            : 0u,
    };
}

bool KernelEngine::server_create_entity(
    const KernelServerEntityCreateInfo& create_info,
    NetId* out_net_id) {
    return EntityLifecycleSystem{}.create_entity(*this, create_info, out_net_id);
}

bool KernelEngine::server_create_portal(
    const KernelServerPortalCreateInfo& create_info,
    NetId* out_net_id,
    NetId* out_exit_net_id,
    const KernelQuat* exit_rotation) {
    if (!running_ || !is_server_mode(config_.mode) || out_net_id == nullptr ||
        create_info.struct_size < sizeof(KernelServerPortalCreateInfo)) {
        return false;
    }
    const KernelEntityTemplateDefinition* entity_template =
        find_entity_template(entity_templates_, create_info.entity_template_id);
    if (entity_template == nullptr ||
        entity_template->entity_type != KernelEntityType_Prop ||
        entity_template->portal.struct_size == 0u) {
        return false;
    }
    // The catalog's rule for a template's portal block: somewhere finite,
    // facing level or down -- an arrival facing up has nowhere to go.
    const glm::vec3 destination = from_kernel_vec3(create_info.destination);
    const glm::vec3 forward = from_kernel_vec3(create_info.forward);
    const float length = glm::length(forward);
    if (!std::isfinite(destination.x) || !std::isfinite(destination.y) ||
        !std::isfinite(destination.z) || !std::isfinite(length) ||
        length < 0.0001f || forward.y > 0.0f) {
        return false;
    }
    PortalPlacement placement{destination, forward / length};
    if (exit_rotation != nullptr) {
        const glm::vec4 q{exit_rotation->x, exit_rotation->y, exit_rotation->z, exit_rotation->w};
        const float q_length = glm::length(q);
        if (!std::isfinite(q_length) || q_length < 0.0001f) {
            return false;
        }
        placement.exit_rotation = KernelQuat{q.x / q_length, q.y / q_length, q.z / q_length, q.w / q_length};
    }

    KernelServerEntityCreateInfo entity{};
    entity.struct_size = sizeof(entity);
    entity.entity_type = KernelEntityType_Prop;
    entity.owner_peer = create_info.owner_peer;
    entity.position = create_info.position;
    entity.rotation = create_info.rotation;
    entity.entity_template_id = create_info.entity_template_id;
    NetId net_id = 0;
    if (!EntityLifecycleSystem{}.create_entity(
            *this, entity, &net_id, true, &placement)) {
        return false;
    }
    *out_net_id = net_id;
    if (out_exit_net_id != nullptr) {
        *out_exit_net_id = 0u;
        if (const std::optional<entt::entity> portal = world_.find_entity(net_id)) {
            if (const PortalLink* link = world_.registry().try_get<PortalLink>(*portal)) {
                *out_exit_net_id = link->exit_net_id;
            }
        }
    }
    return true;
}

bool KernelEngine::server_activate_entity(
    const KernelServerEntityActivateInfo& activate_info) {
    return ActivationSystem{}.activate_entity(*this, activate_info);
}

bool KernelEngine::server_clear_inventory_container(
    KernelInventoryContainerId container_id) {
    if (!is_server_mode(config_.mode) || !item_store_.clear_container(container_id)) {
        return false;
    }
    sync_weapon_loadouts();
    return true;
}

bool KernelEngine::server_set_item_drop_tag(
    KernelItemInstanceId id,
    std::uint8_t drop_tag) {
    return is_server_mode(config_.mode) && item_store_.set_drop_tag(id, drop_tag);
}

bool KernelEngine::server_clear_untagged_items(KernelInventoryContainerId container_id) {
    if (!is_server_mode(config_.mode) || !item_store_.clear_untagged(container_id)) {
        return false;
    }
    sync_weapon_loadouts();
    return true;
}

namespace {
// Where a dropped item rests above the ground, and how far below the drop
// point the ground is still looked for.
constexpr float kDroppedItemHeight = 0.1f;
constexpr float kDroppedItemMaxFall = 200.0f;
}  // namespace

glm::vec3 KernelEngine::grounded_drop_point(const glm::vec3& point) const {
    // On the ground under the point, not at it: something let go of in the
    // air (a death in a knockback flight) would otherwise hang there, out of
    // reach, since a world prop does not fall. No ground within reach keeps
    // the point as given.
    if (physics_world() == nullptr) {
        return point;
    }
    ground_follow::Config ground{};
    ground.hover_height = kDroppedItemHeight;
    ground.filter = collision_filter_from_mask(KERNEL_COLLISION_LAYER_TERRAIN);
    ground_follow::State landed{point, false};
    if (!ground_follow::settle(*physics_world(), ground, kDroppedItemMaxFall, &landed)) {
        return point;
    }
    return landed.position;
}

bool KernelEngine::server_drop_inventory_item(
    KernelItemInstanceId id,
    const KernelVec3& position,
    std::uint32_t* out_prop_entity_id) {
    if (!is_server_mode(config_.mode) || out_prop_entity_id == nullptr ||
        !std::isfinite(position.x) || !std::isfinite(position.y) ||
        !std::isfinite(position.z)) {
        return false;
    }
    const ItemInstanceRecord* item = item_store_.find_item(id);
    if (item != nullptr && !item->terminal &&
        item->residency.kind == KernelItemResidency_Inventory) {
        const InventoryContainerRecord* container =
            item_store_.find_container(item->residency.container_id);
        if (const auto owner = container == nullptr
                ? std::nullopt
                : world_.find_entity(container->owner_entity_id)) {
            destroy_spent_weapons(*owner, true);
        }
    }
    const KernelItemTemplateDefinition* definition =
        item == nullptr ? nullptr : item_store_.find_template(item->item_template_id);
    if (item == nullptr || item->terminal ||
        item->residency.kind != KernelItemResidency_Inventory ||
        definition == nullptr || definition->entity_template_id == 0) {
        return false;
    }
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_template_id = definition->entity_template_id;
    create.position = position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    create.position.y =
        grounded_drop_point(glm::vec3{position.x, position.y, position.z}).y;
    std::uint32_t prop_id = 0;
    if (!EntityLifecycleSystem{}.create_entity(*this, create, &prop_id, false)) {
        return false;
    }
    // The same instance goes down -- its id, portable state and drop tag --
    // not a new one made in its likeness.
    if (!item_store_.move_to_world(id, prop_id, KernelWorldItemMode_Placed)) {
        server_destroy_entity(prop_id, KernelDespawnReason_Destroyed);
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(prop_id);
    world_.registry().emplace_or_replace<ItemTemplateRef>(
        *entity, ItemTemplateRef{item->item_template_id});
    world_.registry().emplace_or_replace<ItemInstanceRef>(*entity, ItemInstanceRef{id});
    const ItemInstanceRecord* moved = item_store_.find_item(id);
    if (moved == nullptr ||
        !ItemGameplaySystem{}.decorate_item_prop(*this, prop_id, *moved)) {
        server_destroy_entity(prop_id, KernelDespawnReason_Destroyed);
        return false;
    }
    sync_weapon_loadouts();
    *out_prop_entity_id = prop_id;
    return true;
}

bool KernelEngine::server_drop_tagged_items(
    std::uint32_t owner_entity_id,
    const KernelVec3* position,
    std::uint32_t* out_dropped_count) {
    if (out_dropped_count != nullptr) *out_dropped_count = 0u;
    const std::optional<entt::entity> owner = world_.find_entity(owner_entity_id);
    if (!is_server_mode(config_.mode) || !owner.has_value()) {
        return false;
    }
    destroy_spent_weapons(*owner, true);
    glm::vec3 centre{0.0f};
    if (position != nullptr) {
        centre = glm::vec3{position->x, position->y, position->z};
    } else if (const Sheltered* sheltered =
                   world_.registry().try_get<Sheltered>(*owner);
               sheltered != nullptr && sheltered->shelter_net_id != 0u) {
        // Inside a building its position is the building's; where it went in
        // is outside, and is where it would come out.
        centre = sheltered->entry_position;
    } else if (const Transform* transform =
                   world_.registry().try_get<Transform>(*owner)) {
        centre = transform->position;
    }
    if (!std::isfinite(centre.x) || !std::isfinite(centre.y) ||
        !std::isfinite(centre.z)) {
        return false;
    }
    std::vector<KernelItemInstanceId> tagged;
    for (const KernelInventoryContainerId container_id :
         item_store_.containers_for_owner(owner_entity_id)) {
        const InventoryContainerRecord* container =
            item_store_.find_container(container_id);
        if (container == nullptr) continue;
        for (const KernelItemInstanceId item_id : container->slots) {
            const ItemInstanceRecord* item = item_store_.find_item(item_id);
            if (item != nullptr && !item->terminal &&
                item->drop_tag != KERNEL_DROP_TAG_NONE) {
                tagged.push_back(item_id);
            }
        }
    }
    // A ring, so no two land in one spot; each settles onto the ground under
    // its own point.
    constexpr float kRadius = 1.0f;
    constexpr float kTwoPi = 6.28318530718f;
    std::uint32_t dropped = 0;
    for (std::size_t index = 0; index < tagged.size(); ++index) {
        const float angle =
            kTwoPi * static_cast<float>(index) / static_cast<float>(tagged.size());
        const KernelVec3 at{
            centre.x + kRadius * std::cos(angle),
            centre.y,
            centre.z + kRadius * std::sin(angle)};
        std::uint32_t prop = 0;
        if (server_drop_inventory_item(tagged[index], at, &prop)) {
            ++dropped;
        } else {
            spdlog::warn(
                "tagged item not dropped owner={} item={}", owner_entity_id,
                tagged[index]);
        }
    }
    if (out_dropped_count != nullptr) *out_dropped_count = dropped;
    return true;
}

bool KernelEngine::server_create_stock_container(
    std::uint32_t owner_entity_id,
    std::uint32_t slot_capacity,
    KernelInventoryContainerId* out_container_id) {
    if (!is_server_mode(config_.mode) || out_container_id == nullptr ||
        !world_.find_entity(owner_entity_id).has_value()) {
        return false;
    }
    const auto created = item_store_.create_container(
        owner_entity_id, slot_capacity, KernelInventoryContainerKind_Stock);
    if (!created.has_value()) return false;
    *out_container_id = *created;
    return true;
}

bool KernelEngine::server_create_weapon_container(
    std::uint32_t owner_entity_id,
    KernelInventoryContainerId* out_container_id) {
    if (!is_server_mode(config_.mode) || out_container_id == nullptr) {
        return false;
    }
    const std::optional<entt::entity> owner = world_.find_entity(owner_entity_id);
    if (!owner.has_value() || !world_.registry().all_of<WeaponState>(*owner)) {
        return false;
    }
    const auto created = item_store_.create_container(
        owner_entity_id,
        KERNEL_MAX_WEAPON_SLOTS,
        KernelInventoryContainerKind_Weapons);
    if (!created.has_value()) return false;
    *out_container_id = *created;
    // From here the container is the loadout, even empty.
    sync_weapon_loadouts();
    return true;
}

void KernelEngine::sync_weapon_loadouts() {
    if (!is_server_mode(config_.mode)) {
        return;
    }
    for (const InventoryContainerRecord* container : item_store_.weapon_containers()) {
        const auto synced =
            synced_weapon_revisions_.find(container->inventory_container_id);
        if (synced != synced_weapon_revisions_.end() &&
            synced->second == container->revision) {
            continue;
        }
        rebuild_weapon_loadout(*container);
        // Re-read: rebuilding writes weapon state back to items, which may
        // touch this container's revision.
        const InventoryContainerRecord* after =
            item_store_.find_container(container->inventory_container_id);
        if (after != nullptr) {
            synced_weapon_revisions_[after->inventory_container_id] = after->revision;
        }
    }
}

void KernelEngine::rebuild_weapon_loadout(const InventoryContainerRecord& container) {
    const std::optional<entt::entity> owner =
        world_.find_entity(container.owner_entity_id);
    if (!owner.has_value() || !world_.registry().all_of<WeaponState>(*owner)) {
        return;
    }
    WeaponState& weapon = world_.registry().get<WeaponState>(*owner);
    // The weapons leaving hand keep what they had: write every equipped
    // slot back to its item first, wherever that item now is.
    for (std::size_t slot = 0; slot < weapon.weapon_slot_count && slot < kWeaponSlotCount;
         ++slot) {
        if (weapon.item_ids[slot] == 0u) continue;
        item_store_.set_portable_uint32(
            weapon.item_ids[slot], KERNEL_PORTABLE_FIELD_WEAPON_AMMO, weapon.ammo[slot]);
        item_store_.set_portable_uint32(
            weapon.item_ids[slot],
            KERNEL_PORTABLE_FIELD_WEAPON_RESERVE,
            weapon.reserve_magazines[slot]);
    }
    const bool had_active = weapon.active_weapon_slot < weapon.weapon_slot_count;
    const std::uint32_t active_id =
        had_active ? weapon.weapon_ids[weapon.active_weapon_slot] : 0u;
    const WeaponState before = weapon;
    WeaponState rebuilt{};
    rebuilt.active_effect_net_id = before.active_effect_net_id;
    // A listen host's own prediction gates are per slot too, and move with
    // their weapon.
    const std::array<std::uint32_t, kWeaponSlotCount> gates_before =
        predicted_next_primary_commit_tick_;
    const bool is_local_player = container.owner_entity_id == local_player_net_id_;
    if (is_local_player) {
        predicted_next_primary_commit_tick_.fill(0u);
    }
    // Packed in container order: the loadout is the occupied slots, and the
    // fire path finds a weapon by id among the first weapon_slot_count. The
    // container has exactly as many slots as the loadout (create_container).
    static_assert(KERNEL_MAX_WEAPON_SLOTS == kWeaponSlotCount);
    // With the weapon in hand gone, one that took its container slot (a swap)
    // takes its place in hand; with the slot empty, the first one left that is
    // not a support staff. A client falls back by the same rule.
    bool active_kept = false;
    std::optional<std::size_t> same_container_slot;
    std::optional<std::size_t> first_not_support;
    for (std::size_t container_slot = 0; container_slot < container.slots.size();
         ++container_slot) {
        const KernelItemInstanceId item_id = container.slots[container_slot];
        const ItemInstanceRecord* item =
            item_id == 0u ? nullptr : item_store_.find_item(item_id);
        const KernelItemTemplateDefinition* definition =
            item == nullptr ? nullptr : item_store_.find_template(item->item_template_id);
        if (definition == nullptr || definition->is_weapon == 0u) continue;
        const std::size_t slot = rebuilt.weapon_slot_count++;
        rebuilt.weapon_ids[slot] = definition->weapon_id;
        rebuilt.item_ids[slot] = item_id;
        rebuilt.container_slots[slot] = static_cast<std::uint8_t>(container_slot);
        if (had_active &&
            before.container_slots[before.active_weapon_slot] == container_slot) {
            same_container_slot = slot;
        }
        if (!first_not_support.has_value() &&
            definition->weapon_category != kSupportWeaponCategory) {
            first_not_support = slot;
        }
        rebuilt.destroy_when_empty[slot] =
            definition->use_policy.destroy_when_empty != 0u;
        for (const KernelPortableStateFieldDefinition& field : item->portable_state) {
            if (field.field_id == KERNEL_PORTABLE_FIELD_WEAPON_AMMO) {
                rebuilt.ammo[slot] = static_cast<std::uint16_t>(field.uint32_default);
            } else if (field.field_id == KERNEL_PORTABLE_FIELD_WEAPON_RESERVE) {
                rebuilt.reserve_magazines[slot] =
                    static_cast<std::uint16_t>(field.uint32_default);
            }
        }
        // A weapon that stays keeps its cadence, and its holstered reload.
        for (std::size_t old = 0; old < before.weapon_slot_count; ++old) {
            if (before.weapon_ids[old] == definition->weapon_id) {
                rebuilt.next_primary_commit_tick[slot] =
                    before.next_primary_commit_tick[old];
                rebuilt.holstered[slot] = before.holstered[old];
                rebuilt.holstered_tick[slot] = before.holstered_tick[old];
                rebuilt.holstered_elapsed[slot] = before.holstered_elapsed[old];
                rebuilt.jump_refill_tick[slot] = before.jump_refill_tick[old];
                if (is_local_player) {
                    predicted_next_primary_commit_tick_[slot] = gates_before[old];
                }
            }
        }
        if (had_active && definition->weapon_id == active_id) {
            rebuilt.active_weapon_slot = static_cast<std::uint8_t>(slot);
            rebuilt.is_reloading = before.is_reloading;
            active_kept = true;
        }
    }
    if (!active_kept) {
        rebuilt.active_weapon_slot = static_cast<std::uint8_t>(
            same_container_slot.value_or(first_not_support.value_or(0u)));
    }
    weapon = rebuilt;
}

void KernelEngine::destroy_spent_weapons(entt::entity owner, bool now) {
    const WeaponState* weapon = world_.registry().try_get<WeaponState>(owner);
    if (weapon == nullptr) {
        return;
    }
    const ActionRuntimeState* action =
        world_.registry().try_get<ActionRuntimeState>(owner);
    std::vector<KernelItemInstanceId> spent;
    bool in_hand = false;
    for (std::size_t slot = 0;
         slot < weapon->weapon_slot_count && slot < kWeaponSlotCount; ++slot) {
        if (!weapon->destroy_when_empty[slot] || weapon->item_ids[slot] == 0u ||
            weapon->ammo[slot] != 0u || weapon->reserve_magazines[slot] != 0u) {
            continue;
        }
        if (!now && action != nullptr && action->phase != KernelActionPhase_None &&
            action->source_weapon_id == weapon->weapon_ids[slot]) {
            continue;
        }
        spent.push_back(weapon->item_ids[slot]);
        in_hand = in_hand || slot == weapon->active_weapon_slot;
    }
    if (spent.empty()) {
        return;
    }
    for (const KernelItemInstanceId id : spent) {
        (void)item_store_.terminate(id);
    }
    sync_weapon_loadouts();
    // The rebuild put another weapon in hand. It was holstered: take it out as
    // a switch would, so its reload is not lost.
    if (in_hand && weapon->active_weapon_slot < weapon->weapon_slot_count) {
        take_out_weapon(
            world_, owner, weapon->active_weapon_slot, tick_loop_.current_tick());
    }
}

void KernelEngine::write_back_weapon_states() {
    if (!is_server_mode(config_.mode)) {
        return;
    }
    auto view = world_.registry().view<WeaponState>();
    for (const entt::entity entity : view) {
        const WeaponState& weapon = view.get<WeaponState>(entity);
        for (std::size_t slot = 0; slot < weapon.weapon_slot_count && slot < kWeaponSlotCount;
             ++slot) {
            if (weapon.item_ids[slot] == 0u) continue;
            item_store_.set_portable_uint32(
                weapon.item_ids[slot],
                KERNEL_PORTABLE_FIELD_WEAPON_RESERVE,
                weapon.reserve_magazines[slot]);
            if (slot != weapon.active_weapon_slot) {
                item_store_.set_portable_uint32(
                    weapon.item_ids[slot],
                    KERNEL_PORTABLE_FIELD_WEAPON_AMMO,
                    weapon.ammo[slot]);
            }
        }
    }
    // Writing back moves revisions; that is not a loadout change.
    for (const InventoryContainerRecord* container : item_store_.weapon_containers()) {
        auto synced = synced_weapon_revisions_.find(container->inventory_container_id);
        if (synced != synced_weapon_revisions_.end()) {
            synced->second = container->revision;
        }
    }
}

bool KernelEngine::server_create_inventory_container(
    std::uint32_t owner_entity_id,
    std::uint32_t slot_capacity,
    KernelInventoryContainerId* out_container_id) {
    if (!is_server_mode(config_.mode) || out_container_id == nullptr ||
        !world_.find_entity(owner_entity_id).has_value()) {
        return false;
    }
    const auto created = item_store_.create_container(
        owner_entity_id,
        slot_capacity);
    if (!created.has_value()) return false;
    *out_container_id = *created;
    return true;
}

bool KernelEngine::server_create_inventory_item(
    std::uint32_t item_template_id,
    std::uint32_t quantity,
    KernelInventoryContainerId container_id,
    KernelItemInstanceId* out_item_instance_id) {
    if (!is_server_mode(config_.mode) || out_item_instance_id == nullptr) {
        return false;
    }
    const auto created = item_store_.create_inventory_item(
        item_template_id,
        quantity,
        container_id);
    if (!created.has_value()) return false;
    *out_item_instance_id = *created;
    sync_weapon_loadouts();
    return true;
}

bool KernelEngine::server_create_world_item(
    std::uint32_t item_template_id,
    std::uint32_t quantity,
    const KernelVec3& position,
    KernelItemInstanceId* out_item_instance_id,
    std::uint32_t* out_prop_entity_id) {
    if (!is_server_mode(config_.mode) || out_item_instance_id == nullptr ||
        out_prop_entity_id == nullptr) {
        return false;
    }
    const KernelItemTemplateDefinition* definition =
        item_store_.find_template(item_template_id);
    if (definition == nullptr || definition->entity_template_id == 0) {
        return false;
    }
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_template_id = definition->entity_template_id;
    create.position = position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t prop_id = 0;
    if (!EntityLifecycleSystem{}.create_entity(
            *this, create, &prop_id, false)) {
        return false;
    }
    const auto item = item_store_.create_world_item(
        item_template_id,
        quantity,
        prop_id,
        KernelWorldItemMode_Placed);
    if (!item.has_value()) {
        server_destroy_entity(prop_id, KernelDespawnReason_Destroyed);
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(prop_id);
    world_.registry().emplace_or_replace<ItemTemplateRef>(
        *entity,
        ItemTemplateRef{item_template_id});
    world_.registry().emplace_or_replace<ItemInstanceRef>(
        *entity,
        ItemInstanceRef{*item});
    const ItemInstanceRecord* item_record = item_store_.find_item(*item);
    if (item_record == nullptr ||
        !ItemGameplaySystem{}.decorate_item_prop(*this, prop_id, *item_record)) {
        server_destroy_entity(prop_id, KernelDespawnReason_Destroyed);
        return false;
    }
    *out_item_instance_id = *item;
    *out_prop_entity_id = prop_id;
    queue_prop_state_change(prop_id);
    publish_snapshot();
    return true;
}

bool KernelEngine::server_submit_gameplay_request(
    const KernelGameplayRequest& request) {
    if (!is_server_mode(config_.mode)) return false;
    if (request.domain_action == KernelDomainAction_Pickup ||
        request.domain_action == KernelDomainAction_Place ||
        request.domain_action == KernelDomainAction_Transfer) {
        if (const auto instigator = world_.find_entity(request.instigator_net_id)) {
            destroy_spent_weapons(*instigator, true);
        }
    }
    const bool submitted = ItemGameplaySystem{}.submit_request(*this, request);
    // A pickup, swap or drop of a weapon item changes a loadout now, not on
    // the next tick: the very next input may fire it.
    sync_weapon_loadouts();
    return submitted;
}

bool KernelEngine::submit_gameplay_request(
    const KernelGameplayRequest& authored_request) {
    if (config_.mode != KernelMode_Client) {
        return server_submit_gameplay_request(authored_request);
    }
    if (!has_welcome_ || transport_ == nullptr ||
        authored_request.struct_size < sizeof(KernelGameplayRequest)) {
        return false;
    }
    KernelGameplayRequest request = authored_request;
    request.struct_size = sizeof(request);
    request.requester_peer = local_client_peer_id_;
    if (request.instigator_net_id == 0u) {
        request.instigator_net_id = local_player_net_id_;
    }
    const std::vector<std::uint8_t> packet =
        encode_gameplay_request_packet(
            request,
            next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    begin_predicted_throw(request);
    return true;
}

namespace {

// A game message queue past this is a peer sending faster than game_server
// drains, or nobody draining at all; either way, more would only grow memory.
constexpr std::size_t kMaxQueuedGameMessages = 256;

bool valid_game_message_body(const std::uint8_t* payload, std::uint32_t size) {
    return size <= KERNEL_MAX_GAME_MESSAGE_BYTES &&
        (size == 0u || payload != nullptr);
}

std::uint32_t drain_game_messages(
    std::deque<KernelGameMessage>* queue,
    KernelGameMessage* out_messages,
    std::uint32_t max_messages) {
    if (out_messages == nullptr || max_messages == 0u) return 0u;
    std::uint32_t copied = 0;
    while (copied < max_messages && !queue->empty()) {
        out_messages[copied++] = queue->front();
        queue->pop_front();
    }
    return copied;
}

}  // namespace

void KernelEngine::enqueue_game_message(
    std::deque<KernelGameMessage>* queue,
    PeerId peer,
    NetId player_net_id,
    std::uint32_t message_type,
    const std::uint8_t* payload,
    std::uint32_t payload_size) {
    if (queue->size() >= kMaxQueuedGameMessages) {
        push_event(KernelEventType_Error, player_net_id, peer, 34);
        return;
    }
    KernelGameMessage message{};
    message.struct_size = sizeof(message);
    message.peer = peer;
    message.player_net_id = player_net_id;
    message.message_type = message_type;
    message.payload_size = payload_size;
    if (payload_size != 0u) {
        std::memcpy(message.payload, payload, payload_size);
    }
    queue->push_back(message);
}

bool KernelEngine::send_game_message(
    std::uint32_t message_type,
    const std::uint8_t* payload,
    std::uint32_t payload_size) {
    if (!valid_game_message_body(payload, payload_size)) return false;
    if (config_.mode == KernelMode_ListenServer) {
        // The host's own player: no wire between it and its own server.
        if (!running_ || local_listen_session_.player == 0u) return false;
        enqueue_game_message(
            &server_game_messages_,
            kLocalListenPeerId,
            local_listen_session_.player,
            message_type,
            payload,
            payload_size);
        return true;
    }
    if (config_.mode != KernelMode_Client || !has_welcome_ ||
        transport_ == nullptr) {
        return false;
    }
    GameMessagePacket message;
    message.message_type = message_type;
    message.payload.assign(payload, payload + payload_size);
    const std::vector<std::uint8_t> packet =
        encode_game_message_packet(
            message,
            next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

std::uint32_t KernelEngine::poll_game_messages(
    KernelGameMessage* out_messages,
    std::uint32_t max_messages) {
    return drain_game_messages(&client_game_messages_, out_messages, max_messages);
}

bool KernelEngine::server_send_game_message(
    PeerId peer,
    std::uint32_t message_type,
    const std::uint8_t* payload,
    std::uint32_t payload_size) {
    if (!running_ || !is_server_mode(config_.mode) ||
        !valid_game_message_body(payload, payload_size)) {
        return false;
    }
    if (config_.mode == KernelMode_ListenServer && peer == kLocalListenPeerId) {
        enqueue_game_message(
            &client_game_messages_, 0u, 0u, message_type, payload, payload_size);
        return true;
    }
    const PeerSession* session = find_session(peer);
    if (session == nullptr || !session->welcomed || transport_ == nullptr) {
        return false;
    }
    GameMessagePacket message;
    message.message_type = message_type;
    message.payload.assign(payload, payload + payload_size);
    const std::vector<std::uint8_t> packet =
        encode_game_message_packet(message, next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

std::uint32_t KernelEngine::server_poll_game_messages(
    KernelGameMessage* out_messages,
    std::uint32_t max_messages) {
    return drain_game_messages(&server_game_messages_, out_messages, max_messages);
}

namespace {

// As a game message queue: past this, a peer is sending faster than
// game_server drains, or nobody is draining at all.
constexpr std::size_t kMaxQueuedAgentCommands = 256;

template <typename Record>
std::uint32_t drain_records(
    std::deque<Record>* queue,
    Record* out_records,
    std::uint32_t max_records) {
    if (out_records == nullptr || max_records == 0u) return 0u;
    std::uint32_t copied = 0;
    while (copied < max_records && !queue->empty()) {
        out_records[copied++] = queue->front();
        queue->pop_front();
    }
    return copied;
}

}  // namespace

void KernelEngine::enqueue_agent_command(
    PeerId peer,
    NetId player_net_id,
    const KernelAgentCommand& authored) {
    if (server_agent_commands_.size() >= kMaxQueuedAgentCommands) {
        push_event(KernelEventType_Error, player_net_id, peer, 36);
        return;
    }
    KernelAgentCommand command = authored;
    command.struct_size = sizeof(command);
    // Who sent it is the session's word, never the command's.
    command.requester_peer = peer;
    command.requester_net_id = player_net_id;
    command.reserved0 = 0u;
    server_agent_commands_.push_back(command);
}

void KernelEngine::enqueue_agent_command_outcome(
    const KernelAgentCommandOutcome& authored) {
    if (client_agent_command_outcomes_.size() >= kMaxQueuedAgentCommands) {
        push_event(KernelEventType_Error, 0u, 0u, 36);
        return;
    }
    KernelAgentCommandOutcome outcome = authored;
    outcome.struct_size = sizeof(outcome);
    outcome.requester_peer = 0u;
    outcome.reserved0 = 0u;
    client_agent_command_outcomes_.push_back(outcome);
}

bool KernelEngine::submit_agent_command(const KernelAgentCommand& command) {
    if (command.struct_size < sizeof(KernelAgentCommand)) return false;
    if (config_.mode == KernelMode_ListenServer) {
        // The host's own player: no wire between it and its own server.
        if (!running_ || local_listen_session_.player == 0u) return false;
        enqueue_agent_command(
            kLocalListenPeerId, local_listen_session_.player, command);
        return true;
    }
    if (config_.mode != KernelMode_Client || !has_welcome_ ||
        transport_ == nullptr) {
        return false;
    }
    const std::vector<std::uint8_t> packet =
        encode_agent_command_packet(
            command,
            next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

std::uint32_t KernelEngine::poll_agent_command_outcomes(
    KernelAgentCommandOutcome* out_outcomes,
    std::uint32_t max_outcomes) {
    return drain_records(&client_agent_command_outcomes_, out_outcomes, max_outcomes);
}

std::uint32_t KernelEngine::server_poll_agent_commands(
    KernelAgentCommand* out_commands,
    std::uint32_t max_commands) {
    return drain_records(&server_agent_commands_, out_commands, max_commands);
}

bool KernelEngine::server_send_agent_command_outcome(
    const KernelAgentCommandOutcome& outcome) {
    if (!running_ || !is_server_mode(config_.mode) ||
        outcome.struct_size < sizeof(KernelAgentCommandOutcome)) {
        return false;
    }
    if (config_.mode == KernelMode_ListenServer &&
        outcome.requester_peer == kLocalListenPeerId) {
        enqueue_agent_command_outcome(outcome);
        return true;
    }
    const PeerSession* session = find_session(outcome.requester_peer);
    if (session == nullptr || !session->welcomed || transport_ == nullptr) {
        return false;
    }
    const std::vector<std::uint8_t> packet =
        encode_agent_command_outcome_packet(
            outcome,
            next_packet_sequence(outcome.requester_peer));
    if (!transport_->Send(
            outcome.requester_peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

bool KernelEngine::get_item_instance(
    KernelItemInstanceId id,
    KernelItemInstanceView* out_view) const {
    if (out_view == nullptr ||
        out_view->struct_size < sizeof(KernelItemInstanceView) ||
        item_store_.find_item(id) == nullptr) {
        return false;
    }
    *out_view = item_store_.item_view(id);
    return true;
}

bool KernelEngine::get_inventory_container(
    KernelInventoryContainerId id,
    KernelInventoryContainerView* out_view) const {
    if (out_view == nullptr ||
        out_view->struct_size < sizeof(KernelInventoryContainerView) ||
        item_store_.find_container(id) == nullptr) {
        return false;
    }
    *out_view = item_store_.container_view(id);
    if (config_.mode == KernelMode_Client) {
        const auto sync = client_inventory_sync_states_.find(id);
        out_view->sync_state = sync == client_inventory_sync_states_.end()
            ? KernelInventorySyncState_NotAvailable
            : static_cast<std::uint8_t>(sync->second);
    }
    return true;
}

std::uint32_t KernelEngine::copy_owned_inventory_containers(
    std::uint32_t owner_entity_id,
    KernelInventoryContainerView* out_containers,
    std::uint32_t max_containers) const {
    if (owner_entity_id == 0u) {
        return 0u;
    }
    std::vector<KernelInventoryContainerId> ids =
        item_store_.containers_for_owner(owner_entity_id);
    if (config_.mode == KernelMode_Client) {
        for (const auto& [id, assembly] : client_inventory_snapshot_assemblies_) {
            if (assembly.container.owner_entity_id == owner_entity_id &&
                std::find(ids.begin(), ids.end(), id) == ids.end()) {
                ids.push_back(id);
            }
        }
        std::sort(ids.begin(), ids.end());
    }
    if (out_containers == nullptr || max_containers == 0u) {
        return static_cast<std::uint32_t>(ids.size());
    }
    const std::uint32_t count = std::min<std::uint32_t>(
        max_containers, static_cast<std::uint32_t>(ids.size()));
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto assembly = client_inventory_snapshot_assemblies_.find(ids[index]);
        out_containers[index] = item_store_.find_container(ids[index]) != nullptr
            ? item_store_.container_view(ids[index])
            : assembly->second.container;
        if (config_.mode == KernelMode_Client) {
            const auto sync = client_inventory_sync_states_.find(ids[index]);
            out_containers[index].sync_state =
                sync == client_inventory_sync_states_.end()
                ? KernelInventorySyncState_NotAvailable
                : static_cast<std::uint8_t>(sync->second);
        }
    }
    return count;
}

std::uint32_t KernelEngine::copy_inventory_slots(
    KernelInventoryContainerId id,
    KernelItemInstanceView* out_items,
    std::uint32_t max_items) const {
    const InventoryContainerRecord* container = item_store_.find_container(id);
    if (container == nullptr) {
        return 0;
    }
    if (out_items == nullptr || max_items == 0u) {
        return static_cast<std::uint32_t>(std::count_if(
            container->slots.begin(),
            container->slots.end(),
            [](KernelItemInstanceId item) { return item != 0u; }));
    }
    std::uint32_t copied = 0;
    for (const KernelItemInstanceId item : container->slots) {
        if (item == 0 || copied >= max_items) continue;
        out_items[copied++] = item_store_.item_view(item);
    }
    return copied;
}

std::uint32_t KernelEngine::poll_gameplay_request_outcomes(
    KernelGameplayRequestOutcome* out_outcomes,
    std::uint32_t max_outcomes) {
    if (out_outcomes == nullptr || max_outcomes == 0) return 0;
    std::uint32_t copied = 0;
    while (copied < max_outcomes &&
           !pending_gameplay_request_outcomes_.empty()) {
        out_outcomes[copied++] = pending_gameplay_request_outcomes_.front();
        pending_gameplay_request_outcomes_.pop_front();
    }
    return copied;
}

// Outcomes for Kernel_PollGameplayRequestOutcomes. On a dedicated server
// nothing may ever poll -- the shipped server does not -- and the queue was
// only emptied when a server started, so it grew with every request for as
// long as the server ran. There it keeps the newest few thousand, dropping the
// oldest: a host or test that polls as it goes loses nothing. A client's and a
// listen server's host poll their own, so theirs are left alone.
void KernelEngine::queue_gameplay_request_outcome(
    const KernelGameplayRequestOutcome& outcome) {
    pending_gameplay_request_outcomes_.push_back(outcome);
    if (config_.mode == KernelMode_DedicatedServer) {
        while (pending_gameplay_request_outcomes_.size() >
               kMaxQueuedGameplayRequestOutcomes) {
            pending_gameplay_request_outcomes_.pop_front();
        }
    }
}

// A peer that has gone can never resend a request: peer ids are handed out
// once per server run and never reused, so its processed requests can never
// match again. Kept, they are only weight on every later duplicate scan.
void KernelEngine::forget_gameplay_requests_of(PeerId peer) {
    processed_gameplay_requests_.erase(
        std::remove_if(
            processed_gameplay_requests_.begin(),
            processed_gameplay_requests_.end(),
            [peer](const KernelGameplayRequestOutcome& outcome) {
                return outcome.requester_peer == peer;
            }),
        processed_gameplay_requests_.end());
}

bool KernelEngine::get_gameplay_request_outcome(
    std::uint32_t requester_peer,
    std::uint64_t request_id,
    KernelGameplayRequestOutcome* out_outcome) const {
    if (request_id == 0u || out_outcome == nullptr) return false;
    const auto outcome = std::find_if(
        processed_gameplay_requests_.begin(),
        processed_gameplay_requests_.end(),
        [&](const KernelGameplayRequestOutcome& candidate) {
            return candidate.requester_peer == requester_peer &&
                candidate.request_id == request_id;
        });
    if (outcome == processed_gameplay_requests_.end()) return false;
    *out_outcome = *outcome;
    return true;
}

std::uint32_t KernelEngine::poll_inventory_deltas(
    KernelInventoryContainerId id,
    KernelInventoryDelta* out_deltas,
    std::uint32_t max_deltas) {
    if (out_deltas == nullptr || max_deltas == 0) return 0;
    std::vector<KernelInventoryDelta> deltas =
        item_store_.take_inventory_deltas(id, max_deltas);
    std::copy(deltas.begin(), deltas.end(), out_deltas);
    return static_cast<std::uint32_t>(deltas.size());
}

bool KernelEngine::server_set_entity_actor_template(
    NetId net_id,
    std::uint32_t actor_template_id) {
    return EntityStateSystem{}.set_actor_template(
        *this,
        net_id,
        actor_template_id);
}

bool KernelEngine::server_destroy_entity(NetId net_id, std::uint32_t reason) {
    return EntityLifecycleSystem{}.destroy_entity(*this, net_id, reason);
}

bool KernelEngine::server_enqueue_entity_lifecycle(
    std::uint32_t command_source,
    const KernelEntityLifecycleCommand& command) {
    if (!running_ || !is_server_mode(config_.mode) ||
        command.struct_size < sizeof(KernelEntityLifecycleCommand)) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    if (command.command_type != KernelEntityLifecycleCommandType_Destroy) {
        return false;
    }

    simulation::Command queued_command{};
    queued_command.id = simulation::CommandId::kDestroyEntity;
    queued_command.source = source;
    queued_command.destroy_entity.net_id = command.net_id;
    queued_command.destroy_entity.reason = command.reason;
    return enqueue_simulation_command(queued_command);
}

bool KernelEngine::server_set_entity_transform(
    NetId net_id,
    const KernelVec3& position,
    const KernelQuat& rotation) {
    return EntityStateSystem{}.set_transform(
        *this, net_id, position, rotation, /*tell_clients=*/true);
}

bool KernelEngine::server_set_entity_velocity(
    NetId net_id,
    const KernelVec3& velocity) {
    return EntityStateSystem{}.set_velocity(*this, net_id, velocity);
}

bool KernelEngine::server_set_entity_state(
    NetId net_id,
    std::uint16_t animation_state,
    std::uint32_t visual_flags) {
    return EntityStateSystem{}.set_state(
        *this,
        net_id,
        animation_state,
        visual_flags);
}

bool KernelEngine::server_revive_entity(
    NetId net_id,
    float lift_meters,
    std::uint32_t invulnerable_ticks) {
    return EntityStateSystem{}.revive(
        *this, net_id, lift_meters, invulnerable_ticks);
}

bool KernelEngine::server_set_entity_health(NetId net_id, std::uint16_t hp) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() || !world_.registry().all_of<Health>(*entity)) {
        return false;
    }
    Health& health = world_.registry().get<Health>(*entity);
    if (health.hp == hp) {
        return true;
    }
    health.hp = hp;
    // Zeroing health here skips the death flow, so it is also the one other
    // place a life ends: whatever was still on its way to it is dropped, as
    // enter_death_state drops it for a death by damage.
    if (hp == 0u) {
        damage_pipeline_.cancel_pending_for_target(net_id);
    }
    if (world_.registry().all_of<EntityKind>(*entity) &&
        world_.registry().get<EntityKind>(*entity).type == EntityType::kProp) {
        queue_prop_state_change(net_id);
    }
    return true;
}

bool KernelEngine::server_set_fall_death_height(float height_meters) {
    if (!std::isfinite(height_meters)) {
        return false;
    }
    fall_death_height_ = height_meters;
    return true;
}

bool KernelEngine::server_set_entity_portal_blocked(NetId net_id, bool blocked) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() || !world_.registry().all_of<EntityKind>(*entity) ||
        world_.registry().get<EntityKind>(*entity).type != EntityType::kActor) {
        return false;
    }
    // Read by the overlap pass, which treats a blocked actor as outside every
    // portal's gate, so clearing it while standing in one is entering.
    if (blocked) {
        world_.registry().emplace_or_replace<PortalBlocked>(*entity);
    } else {
        world_.registry().remove<PortalBlocked>(*entity);
    }
    return true;
}

bool KernelEngine::server_apply_status_effect(
    NetId net_id,
    std::uint32_t status_effect_id,
    std::uint32_t duration_ticks) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0 ||
        world_.find_status_effect_template(status_effect_id) == nullptr) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    // Refused rather than reported done: the batch below drops a command
    // aimed at an untargetable actor and still succeeds, so without this a
    // caller would be told a status landed that never did.
    if (!entity.has_value() || status_untargetable(world_, *entity) ||
        immune_to_status(world_, *entity, status_effect_id)) {
        return false;
    }
    ActionExecutionProvenance provenance;
    // A batch with no request id is refused, and one whose id was seen before
    // is taken as already done. Server calls have no request of their own to
    // name, so they count their own, kept apart from the hashed ids graphs
    // and statuses use by the top bit.
    provenance.request_id = (std::uint64_t{1} << 63) | ++server_status_request_count_;
    provenance.server_tick = tick_loop_.current_tick();
    provenance.instigator = net_id;
    // Its own source: apply_status needs one, and there is no other actor to
    // name. The status then belongs to the entity's own owner peer.
    ActionApplyStatusCommand apply{net_id, net_id, status_effect_id, provenance};
    apply.duration_ticks = duration_ticks;
    const TriggerEvent event{
        TriggerEventType::kStatusApplied, net_id, net_id, net_id,
        glm::vec3{0.0f}, glm::vec3{0.0f}};
    return execute_action_graph_command_batch(
        *this,
        ActionGraphCommandBatch{event, provenance, 0u, {apply}},
        current_server_time_us());
}

bool KernelEngine::server_remove_status_effect(
    NetId net_id,
    std::uint32_t status_effect_id) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0 ||
        world_.find_status_effect_template(status_effect_id) == nullptr ||
        !world_.find_entity(net_id).has_value()) {
        return false;
    }
    // A remove_status as a graph would run it -- every instance of the
    // status ends and runs its on_expire -- under a request id of the
    // server's own, as Kernel_ServerApplyStatusEffect's are.
    ActionExecutionProvenance provenance;
    provenance.request_id = (std::uint64_t{1} << 63) | ++server_status_request_count_;
    provenance.server_tick = tick_loop_.current_tick();
    provenance.instigator = net_id;
    const ActionRemoveStatusCommand remove{net_id, net_id, status_effect_id, provenance};
    const TriggerEvent event{
        TriggerEventType::kStatusExpired, net_id, net_id, net_id,
        glm::vec3{0.0f}, glm::vec3{0.0f}};
    return execute_action_graph_command_batch(
        *this,
        ActionGraphCommandBatch{event, provenance, 0u, {remove}},
        current_server_time_us());
}

bool KernelEngine::server_mount_entity(
    NetId rider_net_id,
    NetId mount_net_id,
    std::uint32_t thrown_recovery_ticks) {
    return EntityStateSystem{}.mount(
        *this, rider_net_id, mount_net_id, thrown_recovery_ticks);
}

bool KernelEngine::server_set_entity_movement_collision_mask(
    NetId net_id,
    std::uint32_t movement_collision_mask) {
    // Zero is "the engine default"; every other bit has to be one the catalog
    // would have accepted on a template, because this writes the same field a
    // template does and the movement filter reads it with no second check.
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0 ||
        (movement_collision_mask & ~KERNEL_MOVEMENT_MASK_SUPPORTED) != 0u) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<MovementState>(*entity)) {
        return false;
    }
    MovementState& movement = world_.registry().get<MovementState>(*entity);
    if (movement.movement_collision_mask == movement_collision_mask) {
        return true;
    }
    movement.movement_collision_mask = movement_collision_mask;
    // Nothing else to do here. The movement filter is rebuilt from this field
    // every tick, and whether the capsule is itself a body other actors collide
    // with follows the ACTOR bit through movement_capsule_blocks_other_actors,
    // which sync_entity_colliders_from_world re-evaluates on the next tick --
    // including removing a capsule that has stopped blocking.
    return true;
}

bool KernelEngine::server_submit_entity_input(NetId net_id, const KernelPlayerInput& input) {
    return MovementSystem{}.submit_player_input(*this, net_id, input);
}

bool KernelEngine::server_enqueue_entity_transform(
    std::uint32_t command_source,
    NetId net_id,
    const KernelVec3& position,
    const KernelQuat& rotation) {
    if (!running_ || !is_server_mode(config_.mode)) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kSetEntityTransform;
    command.source = source;
    command.set_entity_transform.net_id = net_id;
    command.set_entity_transform.position = position;
    command.set_entity_transform.rotation = rotation;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_enqueue_entity_velocity(
    std::uint32_t command_source,
    NetId net_id,
    const KernelVec3& velocity) {
    if (!running_ || !is_server_mode(config_.mode)) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kSetEntityVelocity;
    command.source = source;
    command.set_entity_velocity.net_id = net_id;
    command.set_entity_velocity.velocity = velocity;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_enqueue_entity_shelter(
    std::uint32_t command_source,
    NetId net_id,
    NetId shelter_net_id) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0u) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kSetEntityShelter;
    command.source = source;
    command.set_entity_shelter.net_id = net_id;
    command.set_entity_shelter.shelter_net_id = shelter_net_id;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_enqueue_entity_leap(
    std::uint32_t command_source,
    NetId net_id,
    const KernelVec3& destination,
    std::uint32_t airtime_ticks,
    std::uint32_t fall_ticks,
    float apex_meters) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0u) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kStartEntityLeap;
    command.source = source;
    command.start_entity_leap.net_id = net_id;
    command.start_entity_leap.destination = destination;
    command.start_entity_leap.airtime_ticks = airtime_ticks;
    command.start_entity_leap.fall_ticks = fall_ticks;
    command.start_entity_leap.apex_meters = apex_meters;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_enqueue_entity_charge(
    std::uint32_t command_source,
    NetId net_id,
    const KernelVec3& direction,
    float speed_meters_per_second,
    std::uint32_t duration_ticks,
    std::uint8_t weapon_id) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0u) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kStartEntityCharge;
    command.source = source;
    command.start_entity_charge.net_id = net_id;
    command.start_entity_charge.direction = direction;
    command.start_entity_charge.speed_meters_per_second = speed_meters_per_second;
    command.start_entity_charge.duration_ticks = duration_ticks;
    command.start_entity_charge.weapon_id = weapon_id;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_enqueue_entity_state(
    std::uint32_t command_source,
    NetId net_id,
    std::uint16_t animation_state,
    std::uint32_t visual_flags) {
    if (!running_ || !is_server_mode(config_.mode)) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kSetEntityState;
    command.source = source;
    command.set_entity_state.net_id = net_id;
    command.set_entity_state.animation_state = animation_state;
    command.set_entity_state.visual_flags = visual_flags;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_enqueue_entity_input(
    std::uint32_t command_source,
    NetId net_id,
    const KernelPlayerInput& input) {
    if (!running_ || !is_server_mode(config_.mode)) {
        return false;
    }
    simulation::CommandSource source{};
    if (!to_simulation_command_source(command_source, &source)) {
        return false;
    }
    simulation::Command command{};
    command.id = simulation::CommandId::kSubmitPlayerInput;
    command.source = source;
    command.submit_player_input.net_id = net_id;
    command.submit_player_input.input = input;
    return enqueue_simulation_command(command);
}

bool KernelEngine::server_set_entity_combat_state(
    NetId net_id,
    const KernelCombatStateDefinition& combat_state) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0 ||
        combat_state.struct_size < sizeof(KernelCombatStateDefinition) ||
        combat_state.weapon_slot_count > KERNEL_MAX_WEAPON_SLOTS ||
        // No weapon at all is a loadout (a player playing on items alone);
        // its active slot is 0 and names nothing, which every reader of
        // WeaponState already treats as "no active weapon".
        (combat_state.weapon_slot_count == 0u
             ? combat_state.active_weapon_slot != 0u
             : combat_state.active_weapon_slot >= combat_state.weapon_slot_count) ||
        combat_state.collider_template_id == 0 ||
        !movement_solver::combat_sprint_is_valid(combat_state) ||
        find_collider_template(
            collider_templates_,
            combat_state.collider_template_id) == nullptr) {
        return false;
    }
    for (std::size_t slot = 0; slot < combat_state.weapon_slot_count; ++slot) {
        if (combat_state.weapon_ids[slot] > UINT8_MAX) {
            return false;
        }
        for (std::size_t previous = 0; previous < slot; ++previous) {
            if (combat_state.weapon_ids[previous] ==
                combat_state.weapon_ids[slot]) {
                return false;
            }
        }
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }

    Health& health = world_.registry().get_or_emplace<Health>(*entity);
    health.hp = combat_state.hp;
    health.max_hp = combat_state.max_hp;

    Hitbox& hitbox = world_.registry().get_or_emplace<Hitbox>(*entity);
    hitbox.center = from_kernel_vec3(combat_state.hitbox_center);
    hitbox.half_extents = from_kernel_vec3(combat_state.hitbox_half_extents);
    hitbox.collider_template_id = combat_state.collider_template_id;

    MovementState& movement = world_.registry().get_or_emplace<MovementState>(*entity);
    movement.base_speed_meters_per_second = combat_state.move_speed_meters_per_second;
    movement.speed_meters_per_second = combat_state.move_speed_meters_per_second;
    (void)movement_solver::apply_combat_sprint(
        world_.registry(), *entity, combat_state);

    WeaponState& weapon = world_.registry().get_or_emplace<WeaponState>(*entity);
    weapon.active_weapon_slot = combat_state.active_weapon_slot;
    weapon.weapon_slot_count = combat_state.weapon_slot_count;
    for (std::size_t slot = 0; slot < kWeaponSlotCount; ++slot) {
        weapon.weapon_ids[slot] = combat_state.weapon_ids[slot];
        weapon.ammo[slot] = combat_state.ammo[slot];
        weapon.reserve_magazines[slot] = combat_state.reserve_magazines[slot];
        // These slots are not items; nothing here may be written back to one.
        weapon.item_ids[slot] = 0u;
        weapon.destroy_when_empty[slot] = false;
    }
    // An owner with a weapon container is armed with what it holds, whatever
    // this call said: rebuild from it now.
    if (const InventoryContainerRecord* weapons =
            item_store_.find_weapon_container_for_owner(net_id)) {
        synced_weapon_revisions_.erase(weapons->inventory_container_id);
        sync_weapon_loadouts();
    }
    if (net_id == local_player_net_id_) {
        local_player_move_speed_meters_per_second_ =
            combat_state.move_speed_meters_per_second;
    }
    materialize_entity_collider(net_id);
    publish_snapshot();
    rebuild_render_states();
    return true;
}

bool KernelEngine::server_set_entity_vision_config(
    NetId net_id,
    const KernelAgentVisionConfig& vision_config) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0 ||
        vision_config.struct_size < sizeof(KernelAgentVisionConfig) ||
        !is_valid_agent_camp(vision_config.camp)) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    if (vision_config.vision_collider_template_id != 0u) {
        const KernelColliderTemplateDefinition* vision_collider =
            find_collider_template(
                collider_templates_,
                vision_config.vision_collider_template_id);
        if (vision_collider == nullptr ||
            vision_collider->shape_type != KernelColliderShapeType_Cone ||
            (vision_collider->purpose_flags & KernelColliderPurpose_Vision) == 0u) {
            return false;
        }
    }

    KernelAgentVisionConfig stored = vision_config;
    stored.struct_size = sizeof(KernelAgentVisionConfig);
    if (stored.max_visible_hostiles > KERNEL_MAX_VISIBLE_HOSTILES) {
        stored.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
    }
    if (stored.max_visible_allies > KERNEL_MAX_VISIBLE_ALLIES) {
        stored.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
    }
    if (stored.max_visible_neutrals > KERNEL_MAX_VISIBLE_NEUTRALS) {
        stored.max_visible_neutrals = KERNEL_MAX_VISIBLE_NEUTRALS;
    }
    vision_configs_[net_id] = stored;
    vision_states_[net_id].view.struct_size = sizeof(KernelVisionStateView);
    return true;
}

bool KernelEngine::server_clear_entity_vision_config(NetId net_id) {
    if (!running_ || !is_server_mode(config_.mode) || net_id == 0) {
        return false;
    }
    const bool had_config = vision_configs_.erase(net_id) > 0;
    vision_states_.erase(net_id);
    return had_config;
}

bool KernelEngine::server_set_entity_weapon_mechanics(
    NetId net_id,
    const KernelWeaponMechanicsDefinition& weapon_mechanics) {
    if (!running_ || !is_server_mode(config_.mode) ||
        !validate_weapon_mechanics(weapon_mechanics) ||
        catalog_runtime_.find_action_template(
            weapon_mechanics.fire_action_template_id) == nullptr ||
        catalog_runtime_.find_action_template(
            weapon_mechanics.reload_action_template_id) == nullptr) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    WeaponMechanicsDefinition mechanics = to_weapon_mechanics(weapon_mechanics);
    if (!resolve_weapon_cone(collider_templates_, &mechanics) ||
        !resolve_weapon_jump(
            projectile_templates_, catalog_runtime_.action_templates, &mechanics)) {
        return false;
    }
    WeaponTuning& tuning = world_.registry().get_or_emplace<WeaponTuning>(*entity);
    const std::size_t index = static_cast<std::size_t>(weapon_mechanics.weapon_id);
    tuning.configured[index] = true;
    tuning.definitions[index] = mechanics;
    return true;
}

bool KernelEngine::server_clear_entity_weapon_mechanics(
    NetId net_id,
    std::uint8_t weapon_id) {
    if (!running_ || !is_server_mode(config_.mode)) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<WeaponTuning>(*entity)) {
        return false;
    }
    WeaponTuning& tuning = world_.registry().get<WeaponTuning>(*entity);
    const std::size_t index = static_cast<std::size_t>(weapon_id);
    tuning.configured[index] = false;
    tuning.definitions[index] = WeaponMechanicsDefinition{};
    return true;
}

bool KernelEngine::server_get_entity_weapon_mechanics(
    NetId net_id,
    std::uint8_t weapon_id,
    KernelWeaponMechanicsDefinition* out_weapon_mechanics) const {
    if (!running_ || !is_server_mode(config_.mode) ||
        out_weapon_mechanics == nullptr ||
        out_weapon_mechanics->struct_size < sizeof(KernelWeaponMechanicsDefinition)) {
        return false;
    }
    const WeaponMechanicsDefinition* mechanics =
        entity_weapon_mechanics(world_, net_id, weapon_id);
    if (mechanics == nullptr) {
        return false;
    }
    *out_weapon_mechanics = to_kernel_weapon_mechanics(*mechanics);
    return true;
}

bool KernelEngine::get_catalog_weapon_definition(
    std::uint8_t weapon_id,
    KernelWeaponMechanicsDefinition* out_definition) const {
    if (out_definition == nullptr ||
        out_definition->struct_size < sizeof(KernelWeaponMechanicsDefinition)) {
        return false;
    }
    const std::size_t index = static_cast<std::size_t>(weapon_id);
    if (!catalog_weapons_.configured[index]) {
        return false;
    }
    *out_definition = to_kernel_weapon_mechanics(catalog_weapons_.definitions[index]);
    return true;
}

const WeaponMechanicsDefinition*
KernelEngine::catalog_lock_instant_for_fire_action(
    std::uint32_t action_template_id) const {
    if (action_template_id == 0u) {
        return nullptr;
    }
    for (std::size_t index = 0; index < kWeaponIdCount; ++index) {
        const WeaponMechanicsDefinition& weapon =
            catalog_weapons_.definitions[index];
        if (catalog_weapons_.configured[index] &&
            weapon.mode == WeaponFireMode::kLockInstant &&
            weapon.fire_action_template_id == action_template_id) {
            return &weapon;
        }
    }
    return nullptr;
}

bool KernelEngine::resolve_client_lock(
    const WeaponMechanicsDefinition& weapon,
    NetId shooter_net_id,
    PeerId shooter_peer,
    const glm::vec3& origin,
    const glm::vec3& aim,
    std::uint32_t action_instance_id,
    std::uint16_t commit_index,
    KernelLockSelection* out_selection) const {
    if (out_selection == nullptr ||
        out_selection->struct_size < sizeof(KernelLockSelection) ||
        weapon.melee_range <= 0.0f) {
        return false;
    }
    const RuntimeProjectileTemplate* shot =
        catalog_runtime_.find_projectile_template(weapon.projectile_template_id);
    lock_targets::Cone cone;
    cone.origin = origin;
    cone.aim = aim;
    cone.range = weapon.melee_range;
    cone.fov_degrees = weapon.melee_fov_degrees;
    cone.max_targets = std::clamp<std::uint32_t>(
        shot == nullptr ? 1u : shot->max_hit_count, 1u, KERNEL_MAX_LOCK_ARCS);

    // The server's candidates, from what this client draws: living actors on
    // a side the weapon hits, not the shooter nor anything its peer controls,
    // nobody inside a building. Their side and centre come from their hit
    // collider template, the one the authority reads them from.
    const std::uint32_t mask = weapon.collision_mask != 0u
        ? weapon.collision_mask
        : KERNEL_COLLISION_MASK_DAMAGEABLE;
    std::vector<lock_targets::Candidate> candidates;
    for (const RenderEntityState& state : render_states_) {
        if (state.entity_type != KernelEntityType_Actor ||
            state.net_id == 0u || state.net_id == shooter_net_id ||
            (shooter_peer != 0u && state.owner_peer == shooter_peer) ||
            (state.max_hp > 0u && state.hp == 0u) ||
            state.shelter_net_id != 0u) {
            continue;
        }
        glm::vec3 center = from_kernel_vec3(state.position);
        if (const KernelColliderTemplateDefinition* hit =
                find_collider_template(
                    collider_templates_, state.collider_template_id);
            hit != nullptr) {
            if (hit->layer_mask != 0u && (hit->layer_mask & mask) == 0u) {
                continue;
            }
            center += from_kernel_vec3(hit->center);
        }
        candidates.push_back({state.net_id, center});
    }

    const physics::PhysicsWorld* statics = prediction_physics_world_ != nullptr
        ? prediction_physics_world_.get()
        : world_.collision_world();
    // The distance to the first terrain or static obstacle along a segment,
    // or none.
    const auto static_hit = [statics](
                                const glm::vec3& from,
                                const glm::vec3& to,
                                physics::CollisionHit* out_hit) {
        if (statics == nullptr) {
            return false;
        }
        const glm::vec3 offset = to - from;
        const float distance = glm::length(offset);
        if (distance <= 0.0001f) {
            return false;
        }
        physics::RayCastRequest ray{};
        ray.origin = from;
        ray.direction = offset / distance;
        ray.max_distance = distance;
        ray.filter = collision_filter_from_mask(
            KERNEL_COLLISION_LAYER_TERRAIN |
            KERNEL_COLLISION_LAYER_STATIC_OBSTACLE);
        return statics->ray_cast_closest(ray, out_hit) &&
               out_hit->distance < distance;
    };
    const lock_targets::LineBlocked behind_a_wall =
        [&static_hit](const glm::vec3& from, const glm::vec3& to) {
            physics::CollisionHit hit{};
            return static_hit(from, to, &hit);
        };
    const std::vector<lock_targets::Candidate> locked =
        lock_targets::select(std::move(candidates), cone, behind_a_wall);

    KernelLockSelection selection{};
    selection.struct_size = sizeof(KernelLockSelection);
    selection.weapon_id = weapon.id;
    selection.origin = to_kernel_vec3(origin);
    selection.arc_count = static_cast<std::uint8_t>(cone.max_targets);
    selection.target_count = static_cast<std::uint8_t>(locked.size());
    for (std::size_t index = 0; index < locked.size(); ++index) {
        selection.target_net_ids[index] = locked[index].net_id;
        selection.arc_ends[index] = to_kernel_vec3(locked[index].center);
    }
    for (std::uint32_t index = static_cast<std::uint32_t>(locked.size());
         index < cone.max_targets;
         ++index) {
        glm::vec3 end = lock_targets::unfilled_arc_end(
            cone, shooter_net_id, action_instance_id, commit_index, index);
        // An arc into a wall stops at it.
        physics::CollisionHit hit{};
        if (static_hit(origin, end, &hit)) {
            end = hit.position;
        }
        selection.arc_ends[index] = to_kernel_vec3(end);
    }
    *out_selection = selection;
    return true;
}

bool KernelEngine::client_query_lock_targets(
    std::uint8_t weapon_id,
    KernelVec3 origin,
    KernelVec3 aim,
    std::uint32_t action_instance_id,
    std::uint16_t commit_index,
    KernelLockSelection* out_selection) const {
    const std::size_t index = static_cast<std::size_t>(weapon_id);
    if (!catalog_weapons_.configured[index]) {
        return false;
    }
    const WeaponMechanicsDefinition& weapon = catalog_weapons_.definitions[index];
    if (weapon.mode != WeaponFireMode::kLockInstant &&
        weapon.mode != WeaponFireMode::kLockMissile) {
        return false;
    }
    return resolve_client_lock(
        weapon,
        local_player_net_id_,
        local_client_peer_id_,
        from_kernel_vec3(origin),
        from_kernel_vec3(aim),
        action_instance_id,
        commit_index,
        out_selection);
}

// A remote lock_instant commit, at the moment the render clock reaches it:
// the shooter is drawn where it was when it fired, and so is everyone it could
// have locked. Its own client draws its arcs from the query instead, at once.
void KernelEngine::derive_lock_strikes(
    const KernelRemoteActionPresentationEvent& event) {
    if (event.event_type != KernelRemoteActionPresentationEventType_FireCommit ||
        event.actor_net_id == local_player_net_id_) {
        return;
    }
    const WeaponMechanicsDefinition* weapon =
        catalog_lock_instant_for_fire_action(event.action_template_id);
    if (weapon == nullptr) {
        return;
    }
    const auto shooter = std::find_if(
        render_states_.begin(),
        render_states_.end(),
        [&event](const RenderEntityState& state) {
            return state.net_id == event.actor_net_id;
        });
    if (shooter == render_states_.end()) {
        return;
    }
    constexpr std::size_t kMaxPendingStrikes = 256;
    const glm::vec3 origin =
        from_kernel_vec3(shooter->position) + glm::vec3{0.0f, 1.0f, 0.0f};
    const glm::vec3 aim = from_kernel_vec3(shooter->aim_direction);
    const std::uint32_t render_tick = static_cast<std::uint32_t>(
        current_render_time_us_ /
        std::max<std::uint64_t>(
            1u, tick_time_us(1u, tick_loop_.fixed_delta_seconds())));
    for (std::uint32_t offset = 0; offset < event.commit_count; ++offset) {
        KernelLockStrikeEvent strike{};
        strike.struct_size = sizeof(KernelLockStrikeEvent);
        strike.shooter_net_id = event.actor_net_id;
        strike.action_instance_id = event.action_instance_id;
        // A FireCommit range counts commits from one -- it carries the
        // confirmed count -- where a commit index counts from zero.
        strike.commit_index = static_cast<std::uint16_t>(
            event.first_commit_index + offset - (event.first_commit_index > 0u ? 1u : 0u));
        strike.server_tick = render_tick;
        strike.selection.struct_size = sizeof(KernelLockSelection);
        if (!resolve_client_lock(
                *weapon,
                event.actor_net_id,
                shooter->owner_peer,
                origin,
                aim,
                event.action_instance_id,
                strike.commit_index,
                &strike.selection)) {
            continue;
        }
        if (client_lock_strike_events_.size() >= kMaxPendingStrikes) {
            client_lock_strike_events_.erase(client_lock_strike_events_.begin());
        }
        client_lock_strike_events_.push_back(strike);
    }
}

std::uint32_t KernelEngine::poll_lock_strike_events(
    KernelLockStrikeEvent* out_events,
    std::uint32_t max_events) {
    if (out_events == nullptr || max_events == 0u) {
        return 0u;
    }
    release_remote_action_presentation_events();
    release_graph_lock_strikes();
    const std::uint32_t count = std::min(
        max_events,
        static_cast<std::uint32_t>(client_lock_strike_events_.size()));
    std::copy_n(client_lock_strike_events_.begin(), count, out_events);
    client_lock_strike_events_.erase(
        client_lock_strike_events_.begin(),
        client_lock_strike_events_.begin() + count);
    return count;
}

std::uint32_t KernelEngine::get_lock_missiles(
    KernelLockMissileView* out_missiles,
    std::uint32_t max_missiles) const {
    if (out_missiles == nullptr) {
        return 0u;
    }
    constexpr std::uint32_t kKeepAfterArrivalTicks = 30u;
    const std::uint32_t latest = has_client_snapshot_
        ? latest_client_snapshot_.header.server_tick
        : 0u;
    std::uint32_t count = 0;
    for (const ClientLockMissile& missile : client_lock_missiles_) {
        if (count >= max_missiles) {
            break;
        }
        if (has_client_snapshot_ &&
            static_cast<std::int32_t>(
                latest - (missile.arrival_tick + kKeepAfterArrivalTicks)) > 0) {
            continue;
        }
        KernelLockMissileView view{};
        view.struct_size = sizeof(KernelLockMissileView);
        view.shooter_net_id = missile.shooter_net_id;
        view.target_net_id = missile.target_net_id;
        view.commit_index = missile.commit_index;
        view.launch_tick = missile.launch_tick;
        view.arrival_tick = missile.arrival_tick;
        if (missile.from_origin) {
            view.flags = KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN;
            view.origin = to_kernel_vec3(missile.origin);
            view.projectile_template_id = missile.projectile_template_id;
        }
        out_missiles[count++] = view;
    }
    return count;
}

bool KernelEngine::server_get_homing_state(
    NetId net_id,
    KernelHomingState* out_state) const {
    if (!running_ || !is_server_mode(config_.mode) || out_state == nullptr ||
        out_state->struct_size < sizeof(KernelHomingState)) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<NetworkIdentity, ProjectileState, HomingState, ProjectileTag>(
            *entity)) {
        return false;
    }
    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*entity);
    const ProjectileState& projectile =
        world_.registry().get<ProjectileState>(*entity);
    const HomingState& homing = world_.registry().get<HomingState>(*entity);
    std::memset(out_state, 0, sizeof(KernelHomingState));
    out_state->struct_size = sizeof(KernelHomingState);
    out_state->net_id = identity.net_id;
    out_state->owner_peer = identity.owner_peer;
    out_state->shooter_net_id = projectile.shooter_net_id;
    out_state->target_net_id = homing.target_net_id;
    out_state->homing_mode = to_kernel_homing_mode(homing.homing_mode);
    out_state->sync_mode = to_kernel_projectile_sync_mode(homing.sync_mode);
    out_state->guidance_phase = to_kernel_guidance_phase(homing.phase);
    out_state->boost_ticks = homing.boost_ticks;
    out_state->guidance_start_tick = homing.guidance_start_tick;
    out_state->lock_on_range = homing.lock_on_range;
    out_state->lose_target_range = homing.lose_target_range;
    out_state->lock_cone_degrees = homing.lock_cone_degrees;
    out_state->max_turn_degrees_per_tick =
        homing.max_turn_degrees_per_tick;
    out_state->acceleration = homing.acceleration;
    out_state->max_speed = homing.max_speed;
    out_state->valid = true;
    return true;
}

bool KernelEngine::server_get_entity_state(
    NetId net_id,
    KernelServerEntityState* out_state) const {
    if (!running_ || !is_server_mode(config_.mode) || out_state == nullptr ||
        out_state->struct_size < kKernelServerEntityStateBaseSize) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    return write_server_entity_state(
        world_,
        *entity,
        tick_loop_.current_tick(),
        out_state);
}

bool KernelEngine::server_get_projectile_launch_position(
    NetId net_id,
    KernelVec3* out_position) const {
    if (!running_ || !is_server_mode(config_.mode) || out_position == nullptr) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<Transform>(*entity)) {
        return false;
    }
    // From the weapon in hand, which is the one about to fire.
    float muzzle_height = 0.0f;
    if (const auto [weapon, tuning] =
            world_.registry().try_get<WeaponState, WeaponTuning>(*entity);
        weapon != nullptr && tuning != nullptr &&
        weapon->active_weapon_slot < weapon->weapon_slot_count) {
        const std::uint32_t held = weapon->weapon_ids[weapon->active_weapon_slot];
        if (held < tuning->definitions.size() && tuning->configured[held]) {
            muzzle_height = tuning->definitions[held].muzzle_height;
        }
    }
    const glm::vec3 position = projectile_launch_position(
        world_.registry().get<const Transform>(*entity), muzzle_height);
    *out_position = KernelVec3{position.x, position.y, position.z};
    return true;
}

bool KernelEngine::server_get_entity_aim_point(
    NetId net_id,
    KernelVec3* out_position) const {
    if (!running_ || !is_server_mode(config_.mode) || out_position == nullptr) {
        return false;
    }
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<Transform>(*entity)) {
        return false;
    }
    glm::vec3 position =
        world_.registry().get<const Transform>(*entity).position;
    if (world_.registry().all_of<Hitbox>(*entity)) {
        const Transform& transform =
            world_.registry().get<const Transform>(*entity);
        position +=
            transform.rotation * world_.registry().get<const Hitbox>(*entity).center;
    }
    *out_position = KernelVec3{position.x, position.y, position.z};
    return true;
}

std::uint32_t KernelEngine::server_query_entities(
    EntityType entity_type_filter,
    KernelServerEntityState* out_states,
    std::uint32_t max_states) const {
    if (!running_ || !is_server_mode(config_.mode) || out_states == nullptr ||
        max_states == 0) {
        return 0;
    }

    std::uint32_t count = 0;
    auto view =
        world_.registry().view<const NetworkIdentity, const EntityKind, const Transform>();
    for (const entt::entity entity : view) {
        const EntityKind& kind = view.get<const EntityKind>(entity);
        if (entity_type_filter != EntityType::kUnknown &&
            kind.type != entity_type_filter) {
            continue;
        }
        if (count >= max_states) {
            break;
        }
        if (!write_server_entity_state(
                world_,
                entity,
                tick_loop_.current_tick(),
                &out_states[count])) {
            break;
        }
        ++count;
    }
    return count;
}

void KernelEngine::push_event(
    KernelEventType type,
    NetId net_id,
    PeerId peer_id,
    std::uint32_t code,
    NetId related_net_id) {
    KernelEvent event{type, tick_loop_.current_tick(), net_id, peer_id, code};
    event.related_net_id = related_net_id;
    events_.push_back(event);
}

namespace {

bool finite_vec3(const glm::vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) &&
           std::isfinite(value.z);
}

// Where a lock_strike's lock is taken from: `lift` metres above `position`,
// or just under whatever terrain or static obstacle is overhead before that --
// other than `carrier`'s own, which stands on `position` itself.
glm::vec3 lifted_lock_origin(
    const physics::PhysicsWorld* collision_world,
    const glm::vec3& position,
    float lift,
    NetId carrier) {
    if (lift <= 0.0f) {
        return position;
    }
    float reach = lift;
    if (collision_world != nullptr) {
        physics::RayCastRequest ray{};
        ray.origin = position;
        ray.direction = glm::vec3{0.0f, 1.0f, 0.0f};
        ray.max_distance = lift;
        ray.filter = collision_filter_from_mask(
            KERNEL_COLLISION_LAYER_TERRAIN |
            KERNEL_COLLISION_LAYER_STATIC_OBSTACLE);
        ray.filter.ignored_entity_net_id = carrier;
        physics::CollisionHit hit{};
        if (collision_world->ray_cast_closest(ray, &hit) &&
            hit.distance < lift) {
            constexpr float kUnderCeiling = 0.1f;
            reach = std::max(0.0f, hit.distance - kUnderCeiling);
        }
    }
    return position + glm::vec3{0.0f, reach, 0.0f};
}

}  // namespace

bool KernelEngine::lock_strike_is_runnable(
    const ActionLockStrikeCommand& command) const {
    lock_targets::Cone volume;
    const RuntimeProjectileTemplate* shot =
        world_.find_projectile_template(command.projectile_template_id);
    if (shot == nullptr ||
        !resolve_lock_volume(
            collider_templates_, command.collider_template_id, true, &volume) ||
        command.mode > KernelLockStrikeMode_Missile ||
        !finite_vec3(command.position) ||
        !std::isfinite(command.origin_lift) || command.origin_lift < 0.0f ||
        command.origin_lift > KERNEL_MAX_LOCK_ORIGIN_LIFT ||
        !lock_strike_repeat_is_authorable(
            command.repeat_count, command.repeat_interval_ticks)) {
        return false;
    }
    // A full queue refuses the whole batch, a bottle's self-damage with it,
    // so the bottle stays and strikes when there is room again.
    if (command.repeat_count > 1u &&
        pending_lock_strikes_.size() >= kMaxPendingLockStrikes) {
        spdlog::warn(
            "lock_strike refused: {} repeated strikes already waiting",
            pending_lock_strikes_.size());
        return false;
    }
    if (!volume.omnidirectional &&
        (!finite_vec3(command.direction) ||
         glm::dot(command.direction, command.direction) <= 0.0f)) {
        return false;
    }
    return command.mode != KernelLockStrikeMode_Missile ||
           (shot->lifetime_ticks >= 1u && shot->lifetime_ticks <= UINT8_MAX);
}

void KernelEngine::execute_lock_strike(
    World& world,
    DamagePipeline* damage_pipeline,
    const ActionLockStrikeCommand& command,
    std::uint64_t server_time_us) {
    strike_lock_once(world, damage_pipeline, command, 0u, server_time_us);
    if (command.repeat_count > 1u) {
        pending_lock_strikes_.push_back(PendingLockStrike{
            command,
            tick_loop_.current_tick() + command.repeat_interval_ticks,
            static_cast<std::uint16_t>(command.repeat_count - 1u),
            1u,
        });
    }
}

void KernelEngine::run_due_lock_strikes(std::uint64_t server_time_us) {
    if (!is_server_mode(config_.mode) || pending_lock_strikes_.empty()) {
        return;
    }
    const std::uint32_t current_tick = tick_loop_.current_tick();
    // In the order they were scheduled: a strike that ran first keeps
    // running first, so two bottles' strikes on one tick resolve the same
    // way every run.
    std::size_t kept = 0;
    for (std::size_t index = 0; index < pending_lock_strikes_.size(); ++index) {
        PendingLockStrike pending = pending_lock_strikes_[index];
        if (static_cast<std::int32_t>(current_tick - pending.next_tick) >= 0) {
            strike_lock_once(
                world_,
                &damage_pipeline_,
                pending.command,
                pending.strike_index,
                server_time_us);
            --pending.remaining;
            ++pending.strike_index;
            pending.next_tick += pending.command.repeat_interval_ticks;
        }
        if (pending.remaining > 0u) {
            pending_lock_strikes_[kept++] = pending;
        }
    }
    pending_lock_strikes_.resize(kept);
}

void KernelEngine::strike_lock_once(
    World& world,
    DamagePipeline* damage_pipeline,
    const ActionLockStrikeCommand& command,
    std::uint16_t strike_index,
    std::uint64_t server_time_us) {
    const RuntimeProjectileTemplate* shot =
        world.find_projectile_template(command.projectile_template_id);
    LockStrikeSpec spec;
    if (shot == nullptr ||
        !resolve_lock_volume(
            collider_templates_,
            command.collider_template_id,
            true,
            &spec.volume)) {
        return;
    }
    spec.volume.origin = lifted_lock_origin(
        world.collision_world(),
        command.position,
        command.origin_lift,
        command.carrier);
    spec.volume.aim = command.direction;
    spec.volume.max_targets = std::clamp<std::uint32_t>(
        shot->max_hit_count, 1u, KERNEL_MAX_LOCK_ARCS);
    spec.projectile_template_id = command.projectile_template_id;
    spec.collision_mask = shot->collision_mask;
    spec.weapon_id = command.provenance.source_weapon_id;
    spec.damage = shot->damage;
    spec.carrier_net_id = command.carrier;

    // A bottle's graph runs as nobody (instigator 0) for its thrower's peer:
    // the thrower and what it controls are never locked, and nobody else is
    // left out by id.
    const NetId shooter = command.provenance.instigator;
    const PeerId shooter_peer = command.provenance.owner_peer;
    const LockSelection selection = command.fixed_target != 0u
        ? select_fixed_lock_target(
              world, spec, command.fixed_target, shooter, shooter_peer)
        : select_lock_targets(world, spec, nullptr, shooter, shooter_peer);
    const std::uint32_t current_tick = tick_loop_.current_tick();
    if (command.mode == KernelLockStrikeMode_Instant) {
        apply_lock_instant_damage(
            world,
            spec,
            selection,
            current_tick,
            shooter,
            shooter_peer,
            server_time_us,
            damage_pipeline);
        // What clients draw: the arcs to what it struck, and the rest of a
        // full lock's into the volume (SnapshotLockStrike).
        PendingLockStrikeRecord record;
        record.instigator_net_id = shooter;
        record.collider_template_id = command.collider_template_id;
        record.projectile_template_id = command.projectile_template_id;
        record.strike_index = strike_index;
        record.launch_tick = current_tick;
        record.origin = spec.volume.origin;
        if (!spec.volume.omnidirectional) {
            record.direction = glm::normalize(spec.volume.aim);
        }
        record.arc_count = static_cast<std::uint8_t>(spec.volume.max_targets);
        for (const lock_targets::Candidate& target : selection.locked) {
            record.target_net_ids.push_back(target.net_id);
        }
        pending_lock_strike_records_.push_back(std::move(record));
        return;
    }
    // A missile at every one it locked, all launched now (D7), each carrying
    // which strike of the run it belongs to.
    for (const lock_targets::Candidate& target : selection.locked) {
        (void)launch_lock_missile(
            world,
            spec,
            target,
            selection.hit_zone_of(target.net_id),
            strike_index,
            current_tick,
            tick_loop_.fixed_delta_seconds(),
            server_time_us,
            shooter,
            shooter_peer,
            command.provenance.action_instance_id,
            damage_pipeline,
            &pending_lock_missiles_,
            true);
    }
}

void KernelEngine::queue_ui_opened(
    NetId building_net_id,
    PeerId actor_peer,
    std::uint32_t ui_id,
    NetId actor_net_id) {
    push_event(
        KernelEventType_UiOpened,
        building_net_id,
        actor_peer,
        ui_id,
        actor_net_id);
}

void KernelEngine::queue_health_changed_event(
    NetId net_id,
    PeerId source_peer,
    std::int32_t health_delta,
    std::uint64_t event_time_us) {
    if (health_delta == 0) {
        return;
    }
    events_.push_back(KernelEvent{
        KernelEventType_HealthChanged,
        tick_loop_.current_tick(),
        net_id,
        source_peer,
        0u,
        event_time_us,
        event_time_us,
        health_delta,
    });
}

void KernelEngine::register_actor_for_first_physics(NetId net_id) {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<EntityKind>(*entity) ||
        world_.registry().get<EntityKind>(*entity).type != EntityType::kActor ||
        world_.registry().all_of<ServerOnly>(*entity)) {
        return;
    }
    pending_first_physics_actors_.try_emplace(
        net_id,
        PendingFirstPhysicsActor{tick_loop_.current_tick(), false});
}

bool KernelEngine::is_actor_pending_first_physics(NetId net_id) const {
    return pending_first_physics_actors_.find(net_id) !=
        pending_first_physics_actors_.end();
}

void KernelEngine::filter_pending_first_physics_actors(
    WorldSnapshot* snapshot) const {
    if (snapshot == nullptr || pending_first_physics_actors_.empty()) {
        return;
    }
    snapshot->entities.erase(
        std::remove_if(
            snapshot->entities.begin(),
            snapshot->entities.end(),
            [this](const EntitySnapshot& entity) {
                return is_actor_pending_first_physics(entity.net_id);
            }),
        snapshot->entities.end());
}

void KernelEngine::reset_runtime_state(KernelMode mode) {
    config_.mode = mode;
    tick_loop_ = TickLoop(config_.tick);
    // The catalog outlives this reset and the new world borrows it, so the
    // simulation keeps reading the templates that are already loaded.
    world_ = World{false, &catalog_runtime_};
    world_.set_action_graph_dedup_retention_ticks(
        action_graph_dedup_retention_ticks(config_.tick));
    // The item store holds instances as well as templates, so it is emptied
    // rather than borrowed -- which loses the catalog's item templates with it.
    // They were validated when the catalog was loaded, so re-applying them here
    // cannot fail and the error is taken only to satisfy the signature.
    item_store_ = ItemStore{};
    if (!item_templates_.empty()) {
        std::string item_validation_error;
        item_store_.set_templates(item_templates_, &item_validation_error);
    }
    client_inventory_snapshot_assemblies_.clear();
    client_inventory_sync_states_.clear();
    client_inventory_resync_pending_.clear();
    pending_prop_state_changes_.clear();
    pending_actor_impulses_.clear();
    pending_lock_missiles_.clear();
    pending_lock_strikes_.clear();
    pending_lock_strike_records_.clear();
    sending_lock_missiles_.clear();
    sending_lock_strike_records_.clear();
    client_lock_missiles_.clear();
    client_lock_strikes_.clear();
    client_lock_strike_events_.clear();
    claimed_item_instances_.clear();
    claimed_prop_entities_.clear();
    std::string item_validation_error;
    item_store_.set_templates(item_templates_, &item_validation_error);
    processed_gameplay_requests_.clear();
    pending_gameplay_request_outcomes_.clear();
    pending_network_gameplay_outcomes_.clear();
    server_game_messages_.clear();
    client_game_messages_.clear();
    server_agent_commands_.clear();
    client_agent_command_outcomes_.clear();
    synced_weapon_revisions_.clear();
    physics_entity_colliders_.clear();
    prediction_proxy_collider_ids_.clear();
    prediction_obstacle_collider_ids_.clear();
    prediction_body_hit_ids_.clear();
    prediction_body_movement_ids_.clear();
    prediction_local_hitbox_collider_id_ = 0u;
    prediction_local_hitbox_template_id_ = 0u;
    history_buffer_ = HistoryBuffer(history_frame_count(config_.tick));
    damage_pipeline_.clear();
    applied_damage_.clear();
    damage_source_shooters_.clear();
    next_action_graph_sequence_ = 1;
    active_prop_collision_pairs_.clear();
    command_queue_.clear();
    rpc_response_store_.clear();
    pending_inputs_.clear();
    events_.clear();
    lifecycle_events_.clear();
    pending_presentation_events_.clear();
    local_action_results_.clear();
    remote_action_presentation_events_.clear();
    pending_server_remote_presentations_.clear();
    pending_remote_action_presentation_events_.clear();
    remote_presentation_dedup_.clear();
    render_states_.clear();
    locomotion_states_.clear();
    skeleton_pose_history_.clear();
    follower_locomotion_states_.clear();
    pending_follower_steps_.clear();
    outgoing_locomotion_steps_.clear();
    recent_locomotion_steps_.clear();
    follower_locomotion_tick_ = 0u;
    has_follower_locomotion_tick_ = false;
    latest_snapshot_ = WorldSnapshot{};
    latest_client_snapshot_ = WorldSnapshot{};
    client_snapshot_buffer_.clear();
    peer_sessions_.clear();
    local_listen_session_ = PeerSession{};
    client_replicated_entities_.clear();
    derived_chains_.clear();
    client_metadata_timeout_reported_entities_.clear();
    client_despawned_entities_.clear();
    client_knockback_anchors_.clear();
    client_teleport_ticks_.clear();
    deferred_flight_despawns_.clear();
    pending_prediction_inputs_.clear();
    latest_client_input_ = KernelPlayerInput{};
    pending_client_action_intents_.clear();
    latest_client_input_time_us_ = 0;
    next_client_input_seq_ = 1;
    latest_client_input_peer_ = 0;
    has_latest_client_input_ = false;
    predicted_projectiles_.clear();
    predicted_throws_.clear();
    predicted_projectile_collision_warning_emitted_ = false;
    outstanding_predicted_actions_.clear();
    applied_local_action_results_.clear();
    predicted_ammo_spends_.clear();
    authoritative_local_weapon_ = AuthoritativeLocalWeapon{};
    debug_records_.clear();
    vision_configs_.clear();
    vision_states_.clear();
    pending_first_physics_actors_.clear();
    network_stats_ = KernelNetworkStats{};
    network_stats_.struct_size = sizeof(KernelNetworkStats);
    network_stats_.collection_mode = config_.network_stats.mode;
    server_remote_presentation_budget_ = ByteTokenBucket{};
    benchmark_stats_ = KernelBenchmarkStats{};
    rejected_simulation_command_count_ = 0;
    failed_simulation_command_count_ = 0;
    command_queue_capacity_warning_count_ = 0;
    last_command_queue_capacity_warning_tick_ = 0;
    last_simulation_command_queue_depth_ = 0;
    last_simulation_command_processed_count_ = 0;
    simulation_tick_cost_samples_us_.fill(0);
    simulation_tick_cost_sample_index_ = 0;
    simulation_tick_cost_sample_count_ = 0;
    simulation_tick_cost_sample_sum_us_ = 0;
    last_simulation_tick_cost_us_ = 0;
    average_simulation_tick_cost_us_ = 0;
    simulation_tick_cost_warning_threshold_us_ = 0;
    simulation_tick_cost_warning_count_ = 0;
    last_simulation_tick_cost_warning_tick_ = 0;
    entity_ids_by_net_id_.clear();
    predicted_local_entity_ = EntitySnapshot{};
    has_authoritative_local_entity_ = false;
    predicted_character_state_ = movement_solver::CharacterMovementState{};
    predicted_character_tick_ = 0;
    predicted_impulse_lockout_until_tick_ = 0u;
    predicted_impulse_lockout_armed_tick_ = 0u;
    predicted_impulse_lockout_recovering_ = false;
    predicted_impulse_is_knockback_ = false;
    clear_predicted_jump();
    predicted_suspension_velocity_ = glm::vec3{0.0f};
    predicted_suspension_until_tick_ = 0u;
    predicted_hover_height_meters_ = 0.0f;
    predicted_hover_vertical_speed_ = 0.0f;
    predicted_hover_until_tick_ = 0u;
    has_predicted_stamina_ = false;
    predicted_sprinting_ = false;
    has_predicted_slip_ = false;
    predicted_slip_ = SlipState{};
    predicted_local_dead_ = false;
    predicted_local_downed_ = false;
    predicted_hovering_ = false;
    predicted_shelter_net_id_ = 0u;
    predicted_shelter_tick_ = 0u;
    predicted_action_buttons_ = 0u;
    predicted_action_binding_id_ = 0u;
    predicted_action_weapon_id_ = 0u;
    predicted_action_next_commit_tick_ = 0u;
    predicted_action_recovery_end_tick_ = 0u;
    predicted_next_primary_commit_tick_.fill(0u);
    local_presentation_position_ = glm::vec3{0.0f, 0.0f, 0.0f};
    local_presentation_velocity_ = glm::vec3{0.0f, 0.0f, 0.0f};
    predicted_local_motion_velocity_ = glm::vec3{0.0f, 0.0f, 0.0f};
    has_local_presentation_position_ = false;
    predicted_local_state_time_us_ = 0;
    next_entity_id_ = 1;
    next_predicted_entity_id_ = UINT64_C(0x8000000000000000);
    local_player_net_id_ = 0;
    local_last_processed_input_seq_ = 0;
    next_packet_sequence_by_peer_.clear();
    next_server_presentation_instance_id_ = 1;
    last_remote_presentation_sequence_ = 0;
    next_clock_sync_nonce_ = 1;
    received_sequences_by_peer_.clear();
    received_packet_count_ = 0;
    lost_packet_count_ = 0;
    client_local_time_us_ = 0;
    client_clock_offset_us_ = 0;
    local_player_move_speed_meters_per_second_ = 0.0f;
    current_render_time_us_ = 0;
    local_client_peer_id_ = 0;
    client_handshake_sent_ = false;
    gameplay_catalog_transfers_.clear();
    downloaded_gameplay_catalog_bundle_.clear();
    gameplay_catalog_sync_state_ = KernelGameplayCatalogSyncState_Idle;
    gameplay_catalog_sync_error_ = KernelGameplayCatalogSyncError_None;
    gameplay_catalog_sync_elapsed_us_ = 0;
    has_welcome_ = false;
    has_client_snapshot_ = false;
    has_predicted_local_entity_ = false;
    prediction_failed_ = false;
    has_client_clock_sync_ = false;
    has_client_render_time_ = false;
    render_clock_ = RenderClock{};
    snapshot_lateness_us_.clear();
    interpolation_delay_extra_us_ = 0;
    has_remote_presentation_sequence_ = false;
    running_ = true;
}

void KernelEngine::poll_transport() {
    TransportEvent transport_event;
    while (transport_->PollEvent(transport_event)) {
        if (transport_event.type == TransportEventType::kConnected) {
            push_event(KernelEventType_Connected, 0, transport_event.peer);
            if (config_.mode == KernelMode_Client) {
                if (gameplay_catalog_sync_state_ ==
                    KernelGameplayCatalogSyncState_Connecting) {
                    send_gameplay_catalog_manifest_request();
                } else {
                    send_client_handshake();
                }
            }
        } else if (transport_event.type == TransportEventType::kDisconnected) {
            if (is_server_mode(config_.mode)) {
                handle_server_disconnect(transport_event);
                forget_gameplay_requests_of(transport_event.peer);
            } else if (config_.mode == KernelMode_Client) {
                if (gameplay_catalog_sync_state_ !=
                        KernelGameplayCatalogSyncState_Idle &&
                    gameplay_catalog_sync_state_ !=
                        KernelGameplayCatalogSyncState_Ready) {
                    fail_gameplay_catalog_sync(
                        KernelGameplayCatalogSyncError_Disconnected);
                }
                handle_client_disconnect(transport_event.peer);
            } else {
                const PeerSession* session = find_session(transport_event.peer);
                if (session != nullptr) {
                    push_event(KernelEventType_PlayerLeft, session->player, transport_event.peer);
                    remove_session(transport_event.peer);
                }
                push_event(KernelEventType_Disconnected, 0, transport_event.peer);
            }
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kSession &&
            is_server_mode(config_.mode)) {
            record_received_packet_sequence(transport_event);
            handle_server_session_message(transport_event);
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kSession &&
            config_.mode == KernelMode_Client) {
            record_received_packet_sequence(transport_event);
            handle_client_session_message(transport_event);
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kReliableEvent &&
            is_server_mode(config_.mode)) {
            record_received_packet_sequence(transport_event);
            const PeerSession* session = find_session(transport_event.peer);
            InventorySnapshotRequestPacket inventory_request;
            if (session != nullptr && session->welcomed &&
                decode_inventory_snapshot_request_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &inventory_request)) {
                const InventoryContainerRecord* container =
                    item_store_.find_container(
                        inventory_request.inventory_container_id);
                if (container == nullptr ||
                    !can_observe_container(*session, *container)) {
                    push_event(KernelEventType_Error, 0, transport_event.peer, 33);
                    continue;
                }
                ++network_stats_.inventory_resync_request_count;
                PeerSession* mutable_session = find_session(transport_event.peer);
                send_inventory_snapshot(
                    mutable_session,
                    inventory_request.inventory_container_id);
                continue;
            }
            KernelAgentCommand agent_command{};
            if (decode_agent_command_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &agent_command)) {
                // A peer with no welcomed session is not heard.
                if (session != nullptr && session->welcomed) {
                    enqueue_agent_command(
                        transport_event.peer, session->player, agent_command);
                }
                continue;
            }
            GameMessagePacket game_message;
            if (decode_game_message_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &game_message)) {
                // Who sent it is the session's word, never the packet's.
                if (session != nullptr && session->welcomed) {
                    enqueue_game_message(
                        &server_game_messages_,
                        transport_event.peer,
                        session->player,
                        game_message.message_type,
                        game_message.payload.data(),
                        static_cast<std::uint32_t>(game_message.payload.size()));
                }
                continue;
            }
            KernelGameplayRequest request{};
            if (session == nullptr || !session->welcomed ||
                !decode_gameplay_request_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &request)) {
                push_event(KernelEventType_Error, 0, transport_event.peer, 31);
                continue;
            }
            request.requester_peer = transport_event.peer;
            if (request.instigator_net_id != session->player ||
                !server_submit_gameplay_request(request)) {
                KernelGameplayRequestOutcome rejected{};
                rejected.struct_size = sizeof(rejected);
                rejected.requester_peer = transport_event.peer;
                rejected.request_id = request.request_id;
                rejected.status = KernelGameplayRequestStatus_Rejected;
                rejected.graph_outcome = KernelGameplayGraphOutcome_NotSubmitted;
                rejected.rejection_reason =
                    KernelGameplayRequestRejection_NotAuthorized;
                pending_network_gameplay_outcomes_.push_back(
                    {transport_event.peer, rejected});
                continue;
            }
            const auto outcome = std::find_if(
                processed_gameplay_requests_.rbegin(),
                processed_gameplay_requests_.rend(),
                [&](const KernelGameplayRequestOutcome& candidate) {
                    return candidate.requester_peer == transport_event.peer &&
                        candidate.request_id == request.request_id;
                });
            if (outcome != processed_gameplay_requests_.rend()) {
                pending_network_gameplay_outcomes_.push_back(
                    {transport_event.peer, *outcome});
            }
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kReliableEvent &&
            config_.mode == KernelMode_Client) {
            record_received_packet_sequence(transport_event);
            handle_client_reliable_event(transport_event);
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kPresentation &&
            config_.mode == KernelMode_Client) {
            record_received_packet_sequence(transport_event);
            handle_client_remote_action_presentation(transport_event);
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kSnapshot &&
            config_.mode == KernelMode_Client) {
            record_received_packet_sequence(transport_event);
            // The snapshot channel also carries replicated locomotion steps, so
            // a payload that is not a snapshot is tried as one of those before
            // it counts as a decode failure.
            LocomotionStepBatchPacket locomotion_steps;
            if (decode_locomotion_step_batch_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &locomotion_steps)) {
                handle_client_locomotion_step_batch(locomotion_steps);
                continue;
            }
            WorldSnapshot snapshot;
            const auto decode_start = std::chrono::steady_clock::now();
            if (!decode_snapshot_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &snapshot)) {
                record_packet_deserialization_cost(elapsed_cost_us(decode_start));
                log_snapshot_decode_failure(transport_event);
                push_event(KernelEventType_Error, 0, transport_event.peer, 6);
                continue;
            }
            record_packet_deserialization_cost(elapsed_cost_us(decode_start));
            handle_client_snapshot(std::move(snapshot));
        } else if (
            transport_event.type == TransportEventType::kMessage &&
            transport_event.channel == ChannelId::kInput &&
            (config_.mode == KernelMode_DedicatedServer ||
             config_.mode == KernelMode_ListenServer)) {
            record_received_packet_sequence(transport_event);
            const PeerSession* session = find_session(transport_event.peer);
            const bool is_local_listen_peer =
                config_.mode == KernelMode_ListenServer &&
                transport_event.peer == kLocalListenPeerId &&
                local_listen_session_.welcomed;
            if (!is_local_listen_peer &&
                (session == nullptr || !session->welcomed)) {
                push_event(KernelEventType_Error, 0, transport_event.peer, 10);
                continue;
            }

            PeerId player_id = 0;
            KernelPlayerInput input{};
            const auto decode_start = std::chrono::steady_clock::now();
            if (!decode_player_input_packet(
                    transport_event.payload.data(),
                    transport_event.payload.size(),
                    &player_id,
                    &input)) {
                record_packet_deserialization_cost(elapsed_cost_us(decode_start));
                push_event(KernelEventType_Error, 0, transport_event.peer, 5);
                continue;
            }
            record_packet_deserialization_cost(elapsed_cost_us(decode_start));
            if (player_id != transport_event.peer) {
                push_event(KernelEventType_Error, 0, transport_event.peer, 11);
                continue;
            }
            PeerSession* mutable_session = result_session_for_peer(
                transport_event.peer);
            const std::uint64_t received_server_time_us = current_server_time_us();
            if (!cache_server_movement_input(
                    mutable_session, input, received_server_time_us)) {
                continue;
            }
            prepare_server_action_intent(mutable_session, &input);
            const std::uint64_t action_server_time_us =
                convert_client_action_time_to_server_time(
                    player_id,
                    input.client_action_time_us,
                    received_server_time_us);
            pending_inputs_.push_back(QueuedInput{
                player_id,
                input,
                tick_loop_.current_tick(),
                action_server_time_us,
                true,
            });
        }
    }
}

void KernelEngine::handle_server_disconnect(const TransportEvent& transport_event) {
    gameplay_catalog_transfers_.erase(transport_event.peer);
    const PeerSession* session = find_session(transport_event.peer);
    if (session == nullptr) {
        push_event(KernelEventType_Disconnected, 0, transport_event.peer);
        return;
    }

    const KernelEvent player_left{
        KernelEventType_PlayerLeft,
        tick_loop_.current_tick(),
        session->player,
        transport_event.peer,
        0,
    };
    events_.push_back(player_left);

    // What it carries that outlives it -- quest items, map weapons -- goes
    // down where it stood, as a death would put it; the rest goes with it, and
    // so do its containers, so nothing is left owned by no one.
    const NetId leaving = session->player;
    (void)server_drop_tagged_items(leaving, nullptr, nullptr);
    // What it had in its hands is let go of where it was held; left carried,
    // it would hang there, claimed by no one who still exists.
    ItemGameplaySystem{}.drop_carried_props(*this, leaving);
    for (const KernelInventoryContainerId container_id :
         item_store_.containers_for_owner(leaving)) {
        (void)item_store_.destroy_container(container_id);
        synced_weapon_revisions_.erase(container_id);
    }

    // Current server mechanism removes the disconnected player immediately.
    // A later policy may preserve selected entities while clearing transient state.
    if (world_.destroy(session->player)) {
        push_event(KernelEventType_EntityDestroyed, session->player, transport_event.peer);
    }

    remove_session(transport_event.peer);
    broadcast_reliable_event(player_left);
    publish_snapshot();
    push_event(KernelEventType_Disconnected, 0, transport_event.peer);
}

void KernelEngine::handle_client_disconnect(PeerId peer) {
    clear_client_session();
    push_event(KernelEventType_Disconnected, 0, peer);
}

void KernelEngine::handle_client_inventory_snapshot_page(
    const InventorySnapshotPagePacket& packet) {
    ClientInventorySnapshotAssembly& assembly =
        client_inventory_snapshot_assemblies_[packet.inventory_container_id];
    if (assembly.page_count == 0u ||
        assembly.container.revision != packet.revision ||
        assembly.page_count != packet.page_count) {
        assembly = ClientInventorySnapshotAssembly{};
        assembly.container.struct_size = sizeof(KernelInventoryContainerView);
        assembly.container.inventory_container_id =
            packet.inventory_container_id;
        assembly.container.owner_entity_id = packet.owner_entity_id;
        assembly.container.slot_capacity = packet.slot_capacity;
        assembly.container.revision = packet.revision;
        assembly.container.sync_state = KernelInventorySyncState_Syncing;
        assembly.container.container_kind = packet.container_kind;
        assembly.page_count = packet.page_count;
        assembly.received_pages.assign(packet.page_count, false);
    }
    if (packet.page_index >= assembly.received_pages.size() ||
        assembly.received_pages[packet.page_index]) {
        return;
    }
    for (const InventorySnapshotEntry& entry : packet.entries) {
        KernelItemInstanceView item{};
        if (!inventory_view_from_wire(
                item_store_,
                entry.item,
                packet.inventory_container_id,
                entry.slot,
                &item)) {
            client_inventory_sync_states_[packet.inventory_container_id] =
                KernelInventorySyncState_Desynced;
            ++network_stats_.inventory_revision_gap_count;
            request_inventory_snapshot(packet.inventory_container_id, 0u);
            return;
        }
        assembly.items.push_back(item);
    }
    assembly.received_pages[packet.page_index] = true;
    client_inventory_sync_states_[packet.inventory_container_id] =
        KernelInventorySyncState_Syncing;
    if (!std::all_of(
            assembly.received_pages.begin(),
            assembly.received_pages.end(),
            [](bool received) { return received; })) {
        return;
    }
    assembly.container.occupied_slot_count =
        static_cast<std::uint32_t>(assembly.items.size());
    assembly.container.sync_state = KernelInventorySyncState_Ready;
    if (!item_store_.apply_replica_snapshot(
            assembly.container, assembly.items)) {
        client_inventory_sync_states_[packet.inventory_container_id] =
            KernelInventorySyncState_Desynced;
        request_inventory_snapshot(packet.inventory_container_id, 0u);
        return;
    }
    client_inventory_sync_states_[packet.inventory_container_id] =
        KernelInventorySyncState_Ready;
    client_inventory_resync_pending_.erase(packet.inventory_container_id);
    client_inventory_snapshot_assemblies_.erase(packet.inventory_container_id);
}

void KernelEngine::handle_client_inventory_delta_batch(
    const InventoryDeltaBatchPacket& packet) {
    const InventoryContainerRecord* container =
        item_store_.find_container(packet.inventory_container_id);
    if (container == nullptr) {
        client_inventory_sync_states_[packet.inventory_container_id] =
            KernelInventorySyncState_Desynced;
        ++network_stats_.inventory_revision_gap_count;
        request_inventory_snapshot(packet.inventory_container_id, 0u);
        return;
    }
    const std::uint64_t last_revision = packet.first_revision +
        static_cast<std::uint64_t>(packet.records.size()) - 1u;
    if (last_revision <= container->revision) return;
    if (packet.first_revision != container->revision + 1u) {
        client_inventory_sync_states_[packet.inventory_container_id] =
            KernelInventorySyncState_Desynced;
        ++network_stats_.inventory_revision_gap_count;
        request_inventory_snapshot(
            packet.inventory_container_id, container->revision);
        return;
    }
    std::vector<KernelInventoryDelta> deltas;
    deltas.reserve(packet.records.size());
    for (std::size_t index = 0; index < packet.records.size(); ++index) {
        const InventoryDeltaRecord& record = packet.records[index];
        KernelInventoryDelta delta{};
        delta.struct_size = sizeof(delta);
        delta.inventory_container_id = packet.inventory_container_id;
        delta.revision = packet.first_revision + index;
        delta.type = static_cast<std::uint8_t>(record.type);
        delta.slot = record.slot;
        delta.previous_slot = record.previous_slot;
        delta.changed_fields = record.changed_fields;
        if (record.type == KernelInventoryDeltaType_Add) {
            if (!inventory_view_from_wire(
                    item_store_,
                    record.item,
                    packet.inventory_container_id,
                    record.slot,
                    &delta.item)) {
                request_inventory_snapshot(
                    packet.inventory_container_id, container->revision);
                return;
            }
        } else {
            delta.item = item_store_.item_view(record.item.item_instance_id);
            if (delta.item.item_instance_id == 0u) {
                request_inventory_snapshot(
                    packet.inventory_container_id, container->revision);
                return;
            }
            if (record.type == KernelInventoryDeltaType_Update) {
                InventoryWireItem merged = inventory_wire_item(delta.item);
                if ((record.changed_fields & kInventoryChangeQuantity) != 0u) {
                    merged.quantity = record.item.quantity;
                }
                if ((record.changed_fields & kInventoryChangeCooldown) != 0u) {
                    merged.next_use_tick = record.item.next_use_tick;
                }
                if ((record.changed_fields &
                     kInventoryChangePortableState) != 0u) {
                    merged.portable_values = record.item.portable_values;
                }
                if ((record.changed_fields & kInventoryChangeDropTag) != 0u) {
                    merged.drop_tag = record.item.drop_tag;
                }
                if (!inventory_view_from_wire(
                        item_store_,
                        merged,
                        packet.inventory_container_id,
                        record.slot,
                        &delta.item)) {
                    request_inventory_snapshot(
                        packet.inventory_container_id, container->revision);
                    return;
                }
            }
        }
        deltas.push_back(delta);
    }
    if (!item_store_.apply_replica_deltas(
            packet.inventory_container_id, deltas)) {
        client_inventory_sync_states_[packet.inventory_container_id] =
            KernelInventorySyncState_Desynced;
        request_inventory_snapshot(
            packet.inventory_container_id, container->revision);
        return;
    }
    client_inventory_sync_states_[packet.inventory_container_id] =
        KernelInventorySyncState_Ready;
}

void KernelEngine::handle_client_status_effect_state(
    const StatusEffectStatePacket& packet) {
    if (packet.target_net_id == 0u || packet.target_net_id != local_player_net_id_) {
        return;
    }
    const auto existing = client_status_effect_states_.find(packet.target_net_id);
    if (existing != client_status_effect_states_.end() &&
        static_cast<std::int32_t>(packet.revision - existing->second.revision) <= 0) {
        return;
    }
    StatusEffectState next;
    next.revision = packet.revision;
    std::unordered_set<std::uint32_t> channels;
    next.active.reserve(packet.records.size());
    for (const StatusEffectStateRecord& record : packet.records) {
        const RuntimeStatusEffectTemplate* status_template =
            world_.find_status_effect_template(record.status_effect_id);
        if (status_template == nullptr || status_template->channel_id == 0u ||
            record.stack_count == 0u ||
            record.stack_count > status_template->max_stacks ||
            !channels.insert(status_template->channel_id).second) {
            return;
        }
        next.active.push_back(ActiveStatusEffect{
            record.status_instance_id,
            record.status_effect_id,
            status_template->channel_id,
            record.instigator_net_id,
            0u,
            record.applied_tick,
            record.expire_tick,
            0u,
            record.stack_count,
        });
    }
    const StatusEffectState empty;
    const StatusEffectState& old = existing == client_status_effect_states_.end()
        ? empty
        : existing->second;
    const auto emit_transition = [&](const ActiveStatusEffect& active,
                                     std::uint8_t event_type) {
        const RuntimeStatusEffectTemplate* status_template =
            world_.find_status_effect_template(active.status_effect_id);
        if (status_template == nullptr) {
            return;
        }
        remote_action_presentation_events_.push_back(
            KernelRemoteActionPresentationEvent{
                packet.target_net_id,
                0u,
                0u,
                1u,
                1u,
                event_type,
                0u,
                0u,
                active.status_effect_id,
                active.instance_id,
                active.channel_id,
                status_template->duration_ticks,
                active.stack_count,
                0u,
            });
    };
    for (const ActiveStatusEffect& active : old.active) {
        if (std::none_of(
                next.active.begin(),
                next.active.end(),
                [&](const ActiveStatusEffect& candidate) {
                    return candidate.instance_id == active.instance_id;
                })) {
            emit_transition(
                active, KernelRemoteActionPresentationEventType_StatusRemoved);
        }
    }
    for (const ActiveStatusEffect& active : next.active) {
        const auto previous = std::find_if(
            old.active.begin(),
            old.active.end(),
            [&](const ActiveStatusEffect& candidate) {
                return candidate.instance_id == active.instance_id;
            });
        if (previous == old.active.end()) {
            emit_transition(
                active, KernelRemoteActionPresentationEventType_StatusApplied);
        } else if (previous->stack_count != active.stack_count ||
                   previous->expire_tick != active.expire_tick ||
                   previous->source != active.source) {
            emit_transition(
                active, KernelRemoteActionPresentationEventType_StatusUpdated);
        }
    }
    rebuild_client_local_speed_modifiers(packet.target_net_id, next);
    client_status_effect_states_[packet.target_net_id] = std::move(next);
}

void KernelEngine::rebuild_client_local_speed_modifiers(
    NetId target,
    const StatusEffectState& state) {
    client_local_speed_modifiers_.clear();
    client_local_slip_rules_.clear();
    for (const ActiveStatusEffect& active : state.active) {
        const RuntimeStatusEffectTemplate* status_template =
            world_.find_status_effect_template(active.status_effect_id);
        if (status_template == nullptr ||
            !status_template->on_apply_binding.has_value()) {
            continue;
        }
        // The event prepare_status_lifecycle_trigger builds for on_apply.
        TriggerEvent event;
        event.type = TriggerEventType::kStatusApplied;
        event.subject = target;
        event.instigator = active.source != 0u ? active.source : target;
        event.target = target;
        ActionExecutionProvenance provenance;
        provenance.action_instance_id = active.instance_id;
        provenance.status_instance_id = active.instance_id;
        provenance.server_tick = active.applied_tick;
        provenance.instigator = event.instigator;
        std::vector<ActionGraphCommand> commands;
        std::string error;
        if (!evaluate_action_graph(
                *status_template->on_apply_binding,
                target,
                event,
                provenance,
                &commands,
                &error)) {
            continue;
        }
        // A slip's terms, the last write standing, as systems.cc records them
        // on the instance.
        const ActionApplySlipCommand* last_slip = nullptr;
        for (const ActionGraphCommand& command : commands) {
            const auto* slip = std::get_if<ActionApplySlipCommand>(&command);
            if (slip != nullptr && slip->target == target) {
                last_slip = slip;
            }
        }
        if (last_slip != nullptr) {
            PredictedSlipRules slip_rules;
            slip_rules.applied_tick = active.applied_tick;
            slip_rules.expire_tick = active.expire_tick;
            slip_rules.grace_ticks = last_slip->grace_ticks;
            slip_rules.rules.run_distance_meters = last_slip->run_distance_meters;
            slip_rules.rules.slide_distance_meters = last_slip->slide_distance_meters;
            slip_rules.rules.recover_ticks = last_slip->recover_ticks;
            slip_rules.rules.fall_ticks = last_slip->fall_ticks;
            slip_rules.rules.slide_ticks = last_slip->slide_ticks;
            slip_rules.rules.immune_ticks = last_slip->immune_ticks;
            client_local_slip_rules_.push_back(slip_rules);
        }
        // One modifier per instance, the last write standing, as the
        // authority keeps them (systems.cc's ApplySpeedModifier).
        const ActionApplySpeedModifierCommand* last = nullptr;
        for (const ActionGraphCommand& command : commands) {
            const auto* modifier =
                std::get_if<ActionApplySpeedModifierCommand>(&command);
            if (modifier != nullptr && modifier->target == target) {
                last = modifier;
            }
        }
        if (last == nullptr) {
            continue;
        }
        PredictedSpeedModifier predicted{
            active.applied_tick, active.expire_tick, 1.0f, 0.0f};
        if (last->operation == KernelStatModifierOperation_Additive) {
            predicted.additive = last->value;
        } else {
            predicted.multiplier = last->value;
        }
        client_local_speed_modifiers_.push_back(predicted);
    }
}

// The newest slip status standing at prediction_tick, as world.cc's
// active_slip picks the newest instance.
const KernelEngine::PredictedSlipRules* KernelEngine::local_slip_rules_at(
    std::uint32_t prediction_tick) const {
    const PredictedSlipRules* newest = nullptr;
    for (const PredictedSlipRules& slip : client_local_slip_rules_) {
        if (static_cast<std::int32_t>(prediction_tick - slip.applied_tick) < 0) {
            continue;
        }
        if (slip.expire_tick != 0u &&
            static_cast<std::int32_t>(prediction_tick - slip.expire_tick) >= 0) {
            continue;
        }
        if (newest == nullptr ||
            static_cast<std::int32_t>(slip.applied_tick - newest->applied_tick) >= 0) {
            newest = &slip;
        }
    }
    return newest;
}

float KernelEngine::local_prediction_move_speed(
    std::uint32_t prediction_tick, bool sprinting) const {
    float multiplier = 1.0f;
    float additive = 0.0f;
    for (const PredictedSpeedModifier& modifier : client_local_speed_modifiers_) {
        if (static_cast<std::int32_t>(prediction_tick - modifier.applied_tick) < 0) {
            continue;
        }
        if (modifier.expire_tick != 0u &&
            static_cast<std::int32_t>(prediction_tick - modifier.expire_tick) >= 0) {
            continue;
        }
        multiplier *= modifier.multiplier;
        additive += modifier.additive;
    }
    return (sprinting ? local_player_sprint_speed_meters_per_second_
                      : local_player_move_speed_meters_per_second_) *
               multiplier +
        additive;
}

void KernelEngine::handle_client_reliable_event(const TransportEvent& transport_event) {
    StatusEffectStatePacket status_effect_state;
    auto decode_start = std::chrono::steady_clock::now();
    if (decode_status_effect_state_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &status_effect_state)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_status_effect_state(status_effect_state);
        return;
    }
    ActorImpulseBatchPacket actor_impulse_batch;
    decode_start = std::chrono::steady_clock::now();
    if (decode_actor_impulse_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &actor_impulse_batch)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_actor_impulse_batch(actor_impulse_batch);
        return;
    }
    ActorTeleportBatchPacket actor_teleport_batch;
    decode_start = std::chrono::steady_clock::now();
    if (decode_actor_teleport_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &actor_teleport_batch)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_actor_teleport_batch(actor_teleport_batch);
        return;
    }
    PropStateChangeBatchPacket prop_state_batch;
    decode_start = std::chrono::steady_clock::now();
    if (decode_prop_state_change_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &prop_state_batch)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_prop_state_change_batch(prop_state_batch);
        return;
    }
    InventorySnapshotPagePacket inventory_snapshot;
    decode_start = std::chrono::steady_clock::now();
    if (decode_inventory_snapshot_page_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &inventory_snapshot)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_inventory_snapshot_page(inventory_snapshot);
        return;
    }
    InventoryContainerClosedPacket inventory_closed;
    decode_start = std::chrono::steady_clock::now();
    if (decode_inventory_container_closed_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &inventory_closed)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_inventory_container_closed(inventory_closed);
        return;
    }
    InventoryDeltaBatchPacket inventory_delta;
    decode_start = std::chrono::steady_clock::now();
    if (decode_inventory_delta_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &inventory_delta)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_inventory_delta_batch(inventory_delta);
        return;
    }
    GameMessagePacket game_message;
    decode_start = std::chrono::steady_clock::now();
    if (decode_game_message_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &game_message)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        enqueue_game_message(
            &client_game_messages_,
            0u,
            0u,
            game_message.message_type,
            game_message.payload.data(),
            static_cast<std::uint32_t>(game_message.payload.size()));
        return;
    }
    KernelAgentCommandOutcome agent_command_outcome{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_agent_command_outcome_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &agent_command_outcome)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        enqueue_agent_command_outcome(agent_command_outcome);
        return;
    }
    KernelGameplayRequestOutcome gameplay_outcome{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_gameplay_request_outcome_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &gameplay_outcome)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_predicted_throw_outcome(gameplay_outcome);
        queue_gameplay_request_outcome(gameplay_outcome);
        return;
    }

    LocalActionResultBatchPacket local_action_results{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_local_action_result_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &local_action_results)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_local_action_results(local_action_results);
        return;
    }

    KernelEvent event{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_reliable_event_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &event)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        if (event.presentation_time_us != 0) {
            pending_presentation_events_.push_back(event);
            return;
        }
        events_.push_back(event);
        return;
    }

    EntitySpawnPacket spawn{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_entity_spawn_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &spawn)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_spawn(spawn);
        return;
    }

    EntityDespawnPacket despawn{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_entity_despawn_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &despawn)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_despawn(despawn);
        return;
    }

    EntityTemplateUpdatePacket template_update{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_entity_template_update_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &template_update)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_template_update(template_update);
        return;
    }

    ProjectileSpawnBatchPacket projectile_batch{};
    decode_start = std::chrono::steady_clock::now();
    if (decode_projectile_spawn_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &projectile_batch)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_projectile_spawn_batch(projectile_batch);
        return;
    }

    record_packet_deserialization_cost(elapsed_cost_us(decode_start));
    push_event(KernelEventType_Error, 0, transport_event.peer, 14);
}

void KernelEngine::handle_client_local_action_results(
    const LocalActionResultBatchPacket& packet) {
    for (const KernelLocalActionResult& result : packet.records) {
        const auto applied = applied_local_action_results_.find(
            result.action_instance_id);
        if (applied != applied_local_action_results_.end() &&
            (result.confirmed_commit_count <
                 applied->second.confirmed_commit_count ||
             (result.confirmed_commit_count ==
                  applied->second.confirmed_commit_count &&
              result.authoritative_tick <=
                  applied->second.authoritative_tick))) {
            if (network_stats_enabled()) {
                ++network_stats_.local_action_result_client_duplicates_dropped;
            }
            continue;
        }
        auto outstanding = outstanding_predicted_actions_.find(result.action_instance_id);
        if (outstanding != outstanding_predicted_actions_.end()) {
            if (result.confirmed_commit_count <
                    outstanding->second.confirmed_commit_count ||
                (result.confirmed_commit_count ==
                     outstanding->second.confirmed_commit_count &&
                 result.authoritative_tick == 0u)) {
                if (network_stats_enabled()) {
                    ++network_stats_.local_action_result_client_duplicates_dropped;
                }
                continue;
            }
            if (detailed_network_stats_enabled() &&
                client_local_time_us_ >= outstanding->second.last_activity_us) {
                const std::uint64_t latency =
                    client_local_time_us_ - outstanding->second.last_activity_us;
                ++network_stats_.local_action_result_latency_sample_count;
                network_stats_.local_action_result_latency_us_total += latency;
                network_stats_.local_action_result_latency_us_max = std::max(
                    network_stats_.local_action_result_latency_us_max,
                    latency);
            }
            outstanding->second.confirmed_commit_count =
                result.confirmed_commit_count;
            outstanding->second.last_activity_us = client_local_time_us_;
            const RuntimeActionTemplate* action_template =
                catalog_runtime_.find_action_template(
                    outstanding->second.action_template_id);
            std::size_t result_weapon_slot = kWeaponSlotCount;
            if (const auto actor = world_.find_entity(local_player_net_id_);
                actor.has_value() &&
                world_.registry().all_of<WeaponState>(*actor)) {
                result_weapon_slot = find_weapon_slot(
                    world_.registry().get<WeaponState>(*actor),
                    outstanding->second.weapon_id);
            }
            if (outstanding->second.binding_id ==
                    KernelActionBinding_PrimaryFire &&
                result_weapon_slot <
                    predicted_next_primary_commit_tick_.size()) {
                if (result.result == KernelLocalActionResultType_Accepted &&
                    action_template != nullptr) {
                    outstanding->second.last_authoritative_commit_tick =
                        result.authoritative_tick;
                    predicted_next_primary_commit_tick_[
                        result_weapon_slot] =
                        result.authoritative_tick +
                        action_template->commit_interval_ticks;
                } else if (
                    result.result == KernelLocalActionResultType_Rejected ||
                    result.result == KernelLocalActionResultType_Corrected) {
                    if (result.confirmed_commit_count == 0u) {
                        predicted_next_primary_commit_tick_[
                            result_weapon_slot] =
                            outstanding->second.primary_gate_before;
                    } else if (
                        action_template != nullptr &&
                        outstanding->second.last_authoritative_commit_tick !=
                            0u) {
                        predicted_next_primary_commit_tick_[
                            result_weapon_slot] =
                            outstanding->second.last_authoritative_commit_tick +
                            action_template->commit_interval_ticks;
                    }
                }
            }
        }

        const auto duplicate = std::find_if(
            local_action_results_.begin(),
            local_action_results_.end(),
            [&result](const KernelLocalActionResult& existing) {
                return existing.action_instance_id == result.action_instance_id &&
                       existing.confirmed_commit_count ==
                           result.confirmed_commit_count &&
                       existing.result == result.result &&
                       existing.authoritative_tick == result.authoritative_tick;
            });
        if (duplicate != local_action_results_.end()) {
            if (network_stats_enabled()) {
                ++network_stats_.local_action_result_client_duplicates_dropped;
            }
            continue;
        }

        const bool terminal =
            result.result == KernelLocalActionResultType_Rejected ||
            result.result == KernelLocalActionResultType_Corrected;
        const bool baseline_covers_result =
            has_client_snapshot_ &&
            latest_client_snapshot_.header.server_tick >= result.authoritative_tick;
        if (terminal) {
            // The server stopped this action after confirmed_commit_count
            // commits. Those spent ammo and are still owed until a snapshot
            // acknowledges them; anything predicted past them never happened.
            drop_predicted_ammo_spends(
                result.action_instance_id,
                result.confirmed_commit_count);
            for (PendingPredictionInput& pending : pending_prediction_inputs_) {
                KernelPlayerInput& input = pending.input;
                if (input.action_intent.action_instance_id ==
                    result.action_instance_id) {
                    input.action_intent = KernelActionIntent{};
                }
                if (input.action_input.action_instance_id ==
                    result.action_instance_id) {
                    input.action_input = KernelActionInput{};
                }
            }
            // Never on a listen host: its world is the authority itself.
            if (!baseline_covers_result && !is_server_mode(config_.mode) &&
                outstanding != outstanding_predicted_actions_.end()) {
                if (const auto actor = world_.find_entity(local_player_net_id_);
                    actor.has_value() &&
                    world_.registry().all_of<WeaponState>(*actor)) {
                    WeaponState& weapon = world_.registry().get<WeaponState>(*actor);
                    const std::size_t slot =
                        find_weapon_slot(weapon, outstanding->second.weapon_id);
                    if (slot < weapon.weapon_slot_count) {
                        weapon.ammo[slot] =
                            outstanding->second.ammo_before;
                    }
                    weapon.active_effect_net_id =
                        outstanding->second.active_effect_before;
                }
            }
            // Only what the authority never fired goes: the predictions of
            // commits past the ones it confirmed. A held action's shots all
            // share its instance id, and ending the hold must not take the
            // ones still in flight with it -- those the authority spawned
            // carry its net id, and a confirmed one whose spawn has not
            // arrived yet waits for it.
            predicted_projectiles_.erase(
                std::remove_if(
                    predicted_projectiles_.begin(),
                    predicted_projectiles_.end(),
                    [&result](const PredictedProjectile& projectile) {
                        return projectile.net_id == 0 &&
                               projectile.action_instance_id ==
                                   result.action_instance_id &&
                               projectile.commit_index >=
                                   result.confirmed_commit_count;
                    }),
                predicted_projectiles_.end());
            if (predicted_local_entity_.action_instance_id ==
                result.action_instance_id) {
                // A commit whose effect was refused still ran its action to
                // the end, so the recovery predicted for it is the
                // authority's too: it plays out. Only the shot is taken back.
                const bool recovery_stands =
                    result.reason ==
                        KernelLocalActionResultReason_EffectFailed &&
                    result.confirmed_commit_count > 0u &&
                    predicted_local_entity_.action_phase ==
                        KernelActionPhase_Recovery;
                if (!baseline_covers_result && !recovery_stands) {
                    predicted_local_entity_.action_template_id = 0u;
                    predicted_local_entity_.action_instance_id = 0u;
                    predicted_local_entity_.action_start_tick = 0u;
                    predicted_local_entity_.action_commit_count =
                        result.confirmed_commit_count;
                    predicted_local_entity_.action_phase = KernelActionPhase_None;
                    predicted_action_next_commit_tick_ = 0u;
                    predicted_action_recovery_end_tick_ = 0u;
                }
            }
            if (outstanding != outstanding_predicted_actions_.end()) {
                outstanding->second.pending_authoritative_tick =
                    result.authoritative_tick;
                outstanding->second.terminal_correction = true;
            }
        }
        local_action_results_.push_back(result);
        applied_local_action_results_[result.action_instance_id] = result;

        outstanding = outstanding_predicted_actions_.find(result.action_instance_id);
        if (outstanding == outstanding_predicted_actions_.end()) {
            continue;
        }
        bool completed_finite_action = false;
        if (result.result == KernelLocalActionResultType_Accepted) {
            const RuntimeActionTemplate* action_template =
                catalog_runtime_.find_action_template(
                    outstanding->second.action_template_id);
            completed_finite_action =
                action_template != nullptr &&
                action_template->max_commit_count != 0u &&
                result.confirmed_commit_count >=
                    action_template->max_commit_count;
        }
        if (completed_finite_action ||
            (terminal && baseline_covers_result)) {
            outstanding_predicted_actions_.erase(outstanding);
        }
    }
}

void KernelEngine::handle_client_remote_action_presentation(
    const TransportEvent& transport_event) {
    PacketHeader header{};
    if (!decode_packet_header(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &header)) {
        return;
    }
    if (has_remote_presentation_sequence_ &&
        static_cast<std::int32_t>(
            header.sequence - last_remote_presentation_sequence_) <= 0) {
        if (network_stats_enabled()) {
            ++network_stats_.remote_presentation_duplicate_dropped;
        }
        return;
    }
    RemoteActionPresentationBatchPacket packet{};
    const auto decode_start = std::chrono::steady_clock::now();
    if (!decode_remote_action_presentation_batch_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &packet)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        push_event(KernelEventType_Error, 0, transport_event.peer, 28);
        return;
    }
    record_packet_deserialization_cost(elapsed_cost_us(decode_start));
    has_remote_presentation_sequence_ = true;
    last_remote_presentation_sequence_ = header.sequence;

    const std::uint32_t expiry_ticks = std::max(
        1u,
        (config_.tick.server_tick_rate *
             config_.network_stats.remote_presentation_expiry_ms +
         999u) /
            1000u);
    remote_presentation_dedup_.erase(
        std::remove_if(
            remote_presentation_dedup_.begin(),
            remote_presentation_dedup_.end(),
            [packet](const RemotePresentationDedup& entry) {
                return entry.expire_tick < packet.server_tick;
            }),
        remote_presentation_dedup_.end());

    for (KernelRemoteActionPresentationEvent event : packet.records) {
        const RuntimeStatusEffectTemplate* status_template = nullptr;
        const bool status_transition =
            event.event_type == KernelRemoteActionPresentationEventType_StatusApplied ||
            event.event_type == KernelRemoteActionPresentationEventType_StatusRemoved ||
            event.event_type == KernelRemoteActionPresentationEventType_StatusUpdated;
        if (status_transition) {
            status_template =
                world_.find_status_effect_template(event.status_effect_id);
            if (status_template == nullptr || status_template->channel_id == 0u ||
                status_template->duration_ticks == 0u ||
                event.stack_count == 0u ||
                event.stack_count > status_template->max_stacks) {
                continue;
            }
            event.status_channel_id = status_template->channel_id;
            event.duration_ticks = status_template->duration_ticks;
        }
        const std::uint32_t event_tick =
            packet.server_tick >= event.server_tick_delta
                ? packet.server_tick - event.server_tick_delta
                : 0u;
        if (has_client_snapshot_ &&
            latest_client_snapshot_.header.server_tick > event_tick + expiry_ticks) {
            if (network_stats_enabled()) {
                network_stats_.remote_presentation_stale_dropped +=
                    event.commit_count;
                RemotePresentationStaleDiagnostics& diagnostics =
                    remote_presentation_stale_diagnostics_;
                const std::uint32_t snapshot_tick =
                    latest_client_snapshot_.header.server_tick;
                diagnostics.arrival_dropped[std::min<std::size_t>(
                    event.event_type,
                    RemotePresentationStaleDiagnostics::kEventTypes - 1u)] +=
                    event.commit_count;
                diagnostics.arrival_max_late_ticks = std::max(
                    diagnostics.arrival_max_late_ticks,
                    snapshot_tick - (event_tick + expiry_ticks));
                if (snapshot_tick > packet.server_tick) {
                    diagnostics.arrival_max_batch_age_ticks = std::max(
                        diagnostics.arrival_max_batch_age_ticks,
                        snapshot_tick - packet.server_tick);
                }
            }
            continue;
        }
        if (status_transition && event.actor_net_id != local_player_net_id_) {
            StatusEffectState& state =
                client_status_effect_states_[event.actor_net_id];
            if (event.event_type ==
                KernelRemoteActionPresentationEventType_StatusRemoved) {
                state.active.erase(
                    std::remove_if(
                        state.active.begin(),
                        state.active.end(),
                        [&](const ActiveStatusEffect& active) {
                            return active.instance_id == event.status_instance_id;
                        }),
                    state.active.end());
            } else if (event.event_type ==
                       KernelRemoteActionPresentationEventType_StatusApplied) {
                state.active.erase(
                    std::remove_if(
                        state.active.begin(),
                        state.active.end(),
                        [&](const ActiveStatusEffect& active) {
                            return active.channel_id == event.status_channel_id ||
                                active.instance_id == event.status_instance_id;
                        }),
                    state.active.end());
                if (state.active.size() < kMaxActiveStatusEffects) {
                    state.active.push_back(ActiveStatusEffect{
                        event.status_instance_id,
                        event.status_effect_id,
                        event.status_channel_id,
                        0u,
                        0u,
                        event_tick,
                        event_tick + event.duration_ticks,
                        0u,
                        event.stack_count,
                    });
                }
            } else {
                auto active = std::find_if(
                    state.active.begin(),
                    state.active.end(),
                    [&](const ActiveStatusEffect& candidate) {
                        return candidate.instance_id == event.status_instance_id;
                    });
                if (active == state.active.end()) {
                    state.active.erase(
                        std::remove_if(
                            state.active.begin(),
                            state.active.end(),
                            [&](const ActiveStatusEffect& candidate) {
                                return candidate.channel_id ==
                                    event.status_channel_id;
                            }),
                        state.active.end());
                    if (state.active.size() < kMaxActiveStatusEffects) {
                        state.active.push_back(ActiveStatusEffect{
                            event.status_instance_id,
                            event.status_effect_id,
                            event.status_channel_id,
                            0u,
                            0u,
                            event_tick,
                            event_tick + event.duration_ticks,
                            0u,
                            event.stack_count,
                        });
                    }
                } else {
                    active->status_effect_id = event.status_effect_id;
                    active->channel_id = event.status_channel_id;
                    active->stack_count = event.stack_count;
                    if (status_template->replacement_policy ==
                            KernelStatusEffectReplacementPolicy_Refresh ||
                        (status_template->replacement_policy ==
                             KernelStatusEffectReplacementPolicy_Stack &&
                         status_template->refresh_on_stack)) {
                        active->expire_tick =
                            event_tick + event.duration_ticks;
                    }
                }
            }
        }
        KernelRemoteActionPresentationEvent unseen_range = event;
        unseen_range.commit_count = 0u;
        auto flush_unseen_range = [this, &packet, event_tick, expiry_ticks](
            const KernelRemoteActionPresentationEvent& range) {
            if (range.commit_count != 0u) {
                pending_remote_action_presentation_events_.push_back(
                    PendingRemotePresentation{
                        packet.server_tick,
                        event_tick + expiry_ticks,
                        range,
                        client_local_time_us_});
            }
        };
        for (std::uint32_t offset = 0; offset < event.commit_count; ++offset) {
            const std::uint16_t commit_index = static_cast<std::uint16_t>(
                event.first_commit_index + offset);
            const auto found = std::find_if(
                remote_presentation_dedup_.begin(),
                remote_presentation_dedup_.end(),
                [&event, commit_index, event_tick](
                    const RemotePresentationDedup& entry) {
                    return entry.actor_net_id == event.actor_net_id &&
                           entry.action_instance_id == event.action_instance_id &&
                           entry.status_instance_id == event.status_instance_id &&
                           entry.stack_count == event.stack_count &&
                           entry.commit_index == commit_index &&
                           entry.event_type == event.event_type &&
                           entry.event_tick == event_tick;
                });
            if (found != remote_presentation_dedup_.end()) {
                if (network_stats_enabled()) {
                    ++network_stats_.remote_presentation_duplicate_dropped;
                }
                flush_unseen_range(unseen_range);
                unseen_range.first_commit_index =
                    static_cast<std::uint16_t>(commit_index + 1u);
                unseen_range.commit_count = 0u;
                continue;
            }
            if (unseen_range.commit_count == 0u) {
                unseen_range.first_commit_index = commit_index;
            }
            ++unseen_range.commit_count;
            if (remote_presentation_dedup_.size() >=
                kRemotePresentationDedupCapacity) {
                remote_presentation_dedup_.erase(
                    remote_presentation_dedup_.begin());
            }
            remote_presentation_dedup_.push_back(RemotePresentationDedup{
                event.actor_net_id,
                event.action_instance_id,
                event.status_instance_id,
                event.stack_count,
                commit_index,
                event.event_type,
                event_tick,
                event_tick + expiry_ticks,
            });
        }
        flush_unseen_range(unseen_range);
    }
    release_remote_action_presentation_events();
}

void KernelEngine::handle_client_projectile_spawn_batch(
    const ProjectileSpawnBatchPacket& packet) {
    if (packet.catalog_hash != catalog_hash_) {
        push_event(KernelEventType_Error, 0, kServerPeerId, 22);
        return;
    }
    for (const ProjectileSpawnGroup& group : packet.groups) {
        const RuntimeProjectileTemplate* projectile_template =
            catalog_runtime_.find_projectile_template(
                group.projectile_template_id);
        if (projectile_template == nullptr) {
            push_event(KernelEventType_Error, 0, kServerPeerId, 23);
            continue;
        }
        for (const ProjectileSpawnRecord& record : group.records) {
            if (record.projectile_net_id == 0) {
                continue;
            }
            auto replicated = std::find_if(
                client_replicated_entities_.begin(),
                client_replicated_entities_.end(),
                [&record](const ClientReplicatedEntity& entity) {
                    return entity.net_id == record.projectile_net_id;
                });
            if (replicated == client_replicated_entities_.end()) {
                ClientReplicatedEntity entity{};
                entity.net_id = record.projectile_net_id;
                entity.type = EntityType::kProjectile;
                entity.owner_peer = record.owner_peer;
                entity.owner_net_id = record.owner_net_id;
                entity.action_instance_id = record.action_instance_id;
                entity.projectile_template_id =
                    projectile_template->projectile_template_id;
                entity.collider_template_id =
                    projectile_template->collider_template_id;
                entity.position = record.spawn_position;
                entity.velocity = record.initial_velocity;
                entity.snapshot_tick = packet.server_tick;
                entity.spawn_tick = packet.server_tick;
                entity.has_spawn_tick = true;
                client_replicated_entities_.push_back(entity);
            } else {
                replicated->type = EntityType::kProjectile;
                replicated->actor_type = ActorType::kUnknown;
                replicated->owner_peer = record.owner_peer;
                replicated->owner_net_id = record.owner_net_id;
                replicated->action_instance_id = record.action_instance_id;
                replicated->projectile_template_id =
                    projectile_template->projectile_template_id;
                replicated->collider_template_id =
                    projectile_template->collider_template_id;
                replicated->position = record.spawn_position;
                replicated->rotation = glm::quat{1.0f, 0.0f, 0.0f, 0.0f};
                replicated->spawn_tick = packet.server_tick;
                replicated->has_spawn_tick = true;
            }
            client_metadata_timeout_reported_entities_.erase(record.projectile_net_id);
            // A root of a derived chain: everything under it is derived here
            // rather than sent.
            if (projectile_template->derived_chain_ticks > 0u) {
                derived_chains_.add_root(
                    DerivedChainRoot{
                        record.projectile_net_id,
                        projectile_template->projectile_template_id,
                        record.owner_peer,
                        record.owner_net_id,
                        record.action_instance_id,
                        record.spawn_position,
                        packet.server_tick,
                    },
                    &catalog_runtime_);
            }
            if (projectile_template->sync_mode ==
                ProjectileSyncMode::kServerSnapshotOnly) {
                continue;
            }
            // The shot this client predicted as this commit's this pellet,
            // and only that one: a held or burst fire has many under the
            // one action instance id.
            PredictedProjectile* predicted = find_unspawned_prediction(
                record.owner_peer,
                record.action_instance_id,
                record.commit_index,
                record.burst_index);
            if (predicted != nullptr) {
                predicted->entity_id = entity_id_for_net_id(record.projectile_net_id);
                predicted->net_id = record.projectile_net_id;
                predicted->spawn_tick = packet.server_tick;
                predicted->projectile_template_id =
                    projectile_template->projectile_template_id;
                predicted->collider_template_id =
                    projectile_template->collider_template_id;
                predicted->sync_mode = to_kernel_projectile_sync_mode(
                    projectile_template->sync_mode);
                predicted->bound = true;
            } else if (has_predicted_projectile_net_id(record.projectile_net_id)) {
                continue;
            } else {
                if (local_client_peer_id_ != 0u &&
                    record.owner_peer == local_client_peer_id_) {
                    report_own_throw_blast(
                        record.projectile_net_id,
                        projectile_template->projectile_template_id,
                        record.spawn_position);
                }
                const glm::vec3 spawn_position = record.spawn_position;
                const glm::vec3 initial_velocity = record.initial_velocity;
                predicted_projectiles_.push_back(PredictedProjectile{
                    entity_id_for_net_id(record.projectile_net_id),
                    record.projectile_net_id,
                    record.owner_peer,
                    0,
                    record.action_instance_id,
                    packet.server_tick,
                    0,
                    spawn_position,
                    glm::quat{1.0f, 0.0f, 0.0f, 0.0f},
                    initial_velocity,
                    spawn_position,
                    initial_velocity,
                    projectile_template->gravity,
                    projectile_template->motion_model,
                    projectile_template->lifetime_ticks,
                    projectile_template->projectile_template_id,
                    projectile_template->collider_template_id,
                    to_kernel_projectile_sync_mode(
                        projectile_template->sync_mode),
                    glm::vec3{0.0f, 0.0f, 0.0f},
                    false,
                    false,
                    0,
                    projectile_template->projectile_type ==
                            ProjectileType::kStandard ||
                        is_ground_following(*projectile_template),
                });
                predicted_projectiles_.back().commit_index = record.commit_index;
                predicted_projectiles_.back().burst_index = record.burst_index;
                // Nothing is sent about a ground follower after its spawn, and
                // the spawn record is the one it had at birth -- a session that
                // only now finds it relevant gets a record many ticks old. A
                // straight line could be evaluated from it at any age; this
                // field has to be stepped there, over the same terrain the
                // authority stepped it on. A parked one was re-recorded where
                // it parked, so its catch-up is a no-op.
                //
                // "There" is the render timeline, not the server's present: the
                // actors this field pulls are drawn an interpolation delay in
                // the past, and a field drawn at the present would run that far
                // ahead of them. So a record that arrives before the render
                // timeline reaches its spawn tick -- the usual case, an on-time
                // spawn -- waits out the difference instead of catching up.
                if (is_ground_following(*projectile_template)) {
                    PredictedProjectile& follower = predicted_projectiles_.back();
                    const std::uint32_t render_tick = ground_follower_render_tick(
                        local_prediction_server_tick(packet.server_tick));
                    const std::uint32_t catch_up_ticks =
                        render_tick > packet.server_tick
                            ? std::min(
                                  render_tick - packet.server_tick,
                                  projectile_template->lifetime_ticks)
                            : 0u;
                    follower.hold_ticks = packet.server_tick > render_tick
                        ? packet.server_tick - render_tick
                        : 0u;
                    const ground_follow::State state = ground_following_spawn_state(
                        prediction_physics_world_.get(),
                        area_ground_follow_config(
                            projectile_template->area_ground_follow,
                            initial_velocity,
                            projectile_template->area_motion_collision_mask),
                        spawn_position,
                        catch_up_ticks,
                        tick_loop_.fixed_delta_seconds());
                    follower.position = state.position;
                    follower.lifetime_elapsed_ticks = catch_up_ticks;
                    if (state.parked) {
                        follower.spawn_position = state.position;
                        follower.initial_velocity = glm::vec3{0.0f};
                        follower.velocity = glm::vec3{0.0f};
                    }
                }
            }

            const glm::vec3 spawn_position = record.spawn_position;
            const glm::vec3 initial_velocity = record.initial_velocity;

            KernelDebugInfo debug_info{};
            debug_info.struct_size = sizeof(KernelDebugInfo);
            debug_info.tick = packet.server_tick;
            debug_info.record_type = KernelDebugRecordType_Projectile;
            debug_info.data.projectile.projectile_net_id = record.projectile_net_id;
            debug_info.data.projectile.owner_net_id = record.owner_net_id;
            debug_info.data.projectile.owner_peer = record.owner_peer;
            // Unknown here: the spawn record does not carry the weapon, and
            // the template no longer names one (ABI 106). 0 would read as the
            // rifle.
            debug_info.data.projectile.weapon_id = KERNEL_HELD_WEAPON_NONE;
            debug_info.data.projectile.motion_model =
                to_kernel_projectile_motion_model(
                    projectile_template->motion_model);
            debug_info.data.projectile.sync_mode =
                to_kernel_projectile_sync_mode(projectile_template->sync_mode);
            debug_info.data.projectile.position = to_kernel_vec3(spawn_position);
            debug_info.data.projectile.velocity = to_kernel_vec3(initial_velocity);
            push_debug_record(debug_info);
        }
    }
    rebuild_render_states();
}

void KernelEngine::handle_client_ping_pong(const TransportEvent& transport_event) {
    PingPongPacket ping;
    if (!decode_ping_pong_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &ping)) {
        push_event(KernelEventType_Error, 0, transport_event.peer, 18);
        return;
    }

    ping.client_receive_time_us = client_local_action_time_us();
    apply_client_clock_offset_sample(
        time_delta_us(ping.server_send_time_us, ping.client_receive_time_us));
    if (ping.server_rtt_us != 0) {
        if (network_stats_enabled()) {
            network_stats_.rtt_us = ping.server_rtt_us;
            network_stats_.jitter_us = ping.server_jitter_us;
        }
    }
    ping.client_send_time_us = client_local_action_time_us();
    const std::vector<std::uint8_t> packet =
        encode_ping_pong_packet(ping, next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        push_event(KernelEventType_Error, 0, kServerPeerId, 19);
    } else {
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession);
    }
}

bool KernelEngine::apply_welcome(const WelcomePacket& welcome) {
    if (welcome.actor_blocking_mode == KernelActorBlockingMode_Predicted) {
        if (!prepare_prediction_physics()) {
            spdlog::error(
                "rejecting predicted actor-blocking session before input: "
                "collision catalog artifact is not ready");
            return false;
        }
    } else if (has_static_collision_scene() &&
               !prepare_prediction_physics()) {
        spdlog::error(
            "rejecting session: configured prediction collision artifact "
            "could not be loaded");
        return false;
    }
    if (has_welcome_ && local_player_net_id_ != 0u &&
        local_player_net_id_ != welcome.assigned_player_net_id) {
        clear_client_action_sync_state();
    }
    local_client_peer_id_ = welcome.assigned_peer_id;
    local_player_net_id_ = welcome.assigned_player_net_id;
    catalog_version_ = welcome.catalog_version;
    catalog_hash_ = welcome.catalog_hash;
    session_rules_.actor_blocking_mode = welcome.actor_blocking_mode;
    if (gameplay_catalog_sync_state_ ==
        KernelGameplayCatalogSyncState_Handshaking) {
        gameplay_catalog_sync_state_ = KernelGameplayCatalogSyncState_Ready;
        gameplay_catalog_sync_error_ = KernelGameplayCatalogSyncError_None;
        downloaded_gameplay_catalog_bundle_.clear();
    }

    TickConfig server_tick = config_.tick;
    if (welcome.server_tick_rate != 0) {
        server_tick.server_tick_rate = welcome.server_tick_rate;
    }
    if (welcome.snapshot_rate != 0) {
        server_tick.snapshot_rate = welcome.snapshot_rate;
    }
    config_.tick = with_tick_defaults(server_tick);
    tick_loop_.reset(config_.tick, welcome.server_tick);
    history_buffer_ = HistoryBuffer(history_frame_count(config_.tick));
    has_welcome_ = true;
    return true;
}

void KernelEngine::apply_client_clock_offset_sample(std::int64_t sample_offset_us) {
    if (!has_client_clock_sync_) {
        client_clock_offset_us_ = sample_offset_us;
        has_client_clock_sync_ = true;
        return;
    }

    const std::int64_t delta = sample_offset_us - client_clock_offset_us_;
    client_clock_offset_us_ += static_cast<std::int64_t>(
        static_cast<double>(delta) * kClientClockOffsetSmoothingFactor);
}

void KernelEngine::handle_server_ping_pong(const TransportEvent& transport_event) {
    PingPongPacket pong;
    if (!decode_ping_pong_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &pong)) {
        push_event(KernelEventType_Error, 0, transport_event.peer, 18);
        return;
    }

    PeerSession* session = find_session(transport_event.peer);
    if (session == nullptr || session->pending_clock_sync_nonce == 0 ||
        session->pending_clock_sync_nonce != pong.nonce) {
        push_event(KernelEventType_Error, 0, transport_event.peer, 20);
        return;
    }

    const std::uint64_t server_receive_time_us = current_server_time_us();
    const auto server_send_to_client_receive =
        static_cast<std::int64_t>(session->pending_clock_sync_server_time_us) -
        static_cast<std::int64_t>(pong.client_receive_time_us);
    const auto server_receive_to_client_send =
        static_cast<std::int64_t>(server_receive_time_us) -
        static_cast<std::int64_t>(pong.client_send_time_us);
    session->clock_offset_us =
        (server_send_to_client_receive + server_receive_to_client_send) / 2;
    // The server clock moves a tick at a time, so the round trip is timed on
    // the steady clock; tick time is the fallback when the send was not
    // stamped.
    const std::uint64_t wall_receive_time_us = steady_now_us();
    const std::uint64_t server_elapsed =
        session->pending_clock_sync_wall_time_us != 0
        ? (wall_receive_time_us >= session->pending_clock_sync_wall_time_us
              ? wall_receive_time_us - session->pending_clock_sync_wall_time_us
              : 0)
        : (server_receive_time_us >= session->pending_clock_sync_server_time_us
              ? server_receive_time_us -
                  session->pending_clock_sync_server_time_us
              : 0);
    const std::uint64_t client_elapsed =
        pong.client_send_time_us >= pong.client_receive_time_us
            ? pong.client_send_time_us - pong.client_receive_time_us
            : 0;
    const std::uint64_t rtt_us =
        server_elapsed >= client_elapsed ? server_elapsed - client_elapsed : 0;
    if (session->last_clock_sync_rtt_us != 0) {
        session->last_clock_sync_jitter_us =
            session->last_clock_sync_rtt_us > rtt_us
                ? session->last_clock_sync_rtt_us - rtt_us
                : rtt_us - session->last_clock_sync_rtt_us;
    }
    session->last_clock_sync_rtt_us = rtt_us;
    if (network_stats_enabled()) {
        network_stats_.rtt_us = session->last_clock_sync_rtt_us;
        network_stats_.jitter_us = session->last_clock_sync_jitter_us;
    }
    session->pending_clock_sync_nonce = 0;
    session->pending_clock_sync_server_time_us = 0;
    session->pending_clock_sync_wall_time_us = 0;
    session->has_clock_sync = true;
}

void KernelEngine::handle_client_spawn(const EntitySpawnPacket& packet) {
    const auto tombstone = client_despawned_entities_.find(packet.net_id);
    if (tombstone != client_despawned_entities_.end() &&
        (tombstone->second.reason == KernelDespawnReason_OutOfRange ||
         packet.server_tick > tombstone->second.tick)) {
        client_despawned_entities_.erase(tombstone);
    } else if (tombstone != client_despawned_entities_.end()) {
        return;
    }
    auto found = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [&packet](const ClientReplicatedEntity& entity) {
            return entity.net_id == packet.net_id;
        });
    if (found == client_replicated_entities_.end()) {
        ClientReplicatedEntity entity{};
        entity.net_id = packet.net_id;
        entity.type = packet.entity_type;
        entity.actor_type = packet.actor_type;
        entity.owner_peer = packet.owner_peer;
        entity.actor_template_id = packet.actor_template_id;
        entity.entity_template_id = packet.entity_template_id;
        entity.collider_template_id = packet.collider_template_id;
        entity.item_template_id = packet.item_template_id;
        entity.item_instance_id = packet.item_instance_id;
        entity.world_item_mode = packet.world_item_mode;
        entity.carrier_entity_id = packet.carrier_entity_id;
        entity.position = packet.position;
        entity.rotation = packet.rotation;
        entity.snapshot_tick = packet.server_tick;
        // A prop's lifecycle spawn. has_spawn_tick stays false: it means a
        // projectile's world-timeline spawn, and everything reading it
        // checks for a projectile.
        if (packet.entity_type == EntityType::kProp) {
            entity.spawn_tick = packet.spawn_tick;
        }
        client_replicated_entities_.push_back(entity);
    } else {
        found->type = packet.entity_type;
        found->actor_type = packet.actor_type;
        found->owner_peer = packet.owner_peer;
        found->actor_template_id = packet.actor_template_id;
        found->entity_template_id = packet.entity_template_id;
        found->collider_template_id = packet.collider_template_id;
        found->item_template_id = packet.item_template_id;
        found->item_instance_id = packet.item_instance_id;
        found->world_item_mode = packet.world_item_mode;
        found->carrier_entity_id = packet.carrier_entity_id;
        found->position = packet.position;
        found->rotation = packet.rotation;
        if (packet.entity_type == EntityType::kProp) {
            found->spawn_tick = packet.spawn_tick;
        }
        found->active = false;
    }
    client_metadata_timeout_reported_entities_.erase(packet.net_id);
    if (has_client_snapshot_) {
        sync_client_vision_states_from_snapshot(latest_client_snapshot_);
        rebuild_render_states();
    }
    events_.push_back(KernelEvent{
        KernelEventType_EntitySpawned,
        packet.server_tick,
        packet.net_id,
        packet.owner_peer,
        static_cast<std::uint32_t>(packet.entity_type),
    });
}

void KernelEngine::handle_client_template_update(
    const EntityTemplateUpdatePacket& packet) {
    if (packet.net_id == 0 ||
        packet.actor_template_id == 0u ||
        find_actor_template(actor_templates_, packet.actor_template_id) == nullptr) {
        push_event(KernelEventType_Error, packet.net_id, kServerPeerId, 26);
        return;
    }
    auto found = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [&packet](const ClientReplicatedEntity& entity) {
            return entity.net_id == packet.net_id;
        });
    if (found == client_replicated_entities_.end()) {
        ClientReplicatedEntity entity{};
        entity.net_id = packet.net_id;
        entity.type = EntityType::kActor;
        entity.actor_template_id = packet.actor_template_id;
        entity.snapshot_tick = packet.server_tick;
        client_replicated_entities_.push_back(entity);
    } else {
        found->actor_template_id = packet.actor_template_id;
    }
    client_metadata_timeout_reported_entities_.erase(packet.net_id);
    if (has_client_snapshot_) {
        sync_client_vision_states_from_snapshot(latest_client_snapshot_);
        rebuild_render_states();
    }
}

bool KernelEngine::is_prop_in_flight_on_client(
    const ClientReplicatedEntity& entity) const {
    return entity.type == EntityType::kProp && entity.has_thrown_anchor &&
        (entity.world_item_mode == KernelWorldItemMode_InFlight ||
         entity.has_thrown_flight_end);
}

void KernelEngine::release_deferred_flight_despawns() {
    if (deferred_flight_despawns_.empty()) return;
    std::vector<DeferredDespawn> due;
    std::erase_if(deferred_flight_despawns_, [&](const DeferredDespawn& held) {
        if (render_server_time_us_ <
            tick_time_us(held.server_tick, tick_loop_.fixed_delta_seconds())) {
            return false;
        }
        due.push_back(held);
        return true;
    });
    for (const DeferredDespawn& held : due) {
        EntityDespawnPacket packet{};
        packet.net_id = held.net_id;
        packet.server_tick = held.server_tick;
        packet.reason = held.reason;
        packet.instigator_net_id = held.instigator_net_id;
        handle_client_despawn(packet);
    }
}

void KernelEngine::handle_client_despawn(const EntityDespawnPacket& packet) {
    // Something that ends on the world timeline -- a prop in flight, a
    // server-only projectile -- is still being drawn short of the tick it was
    // destroyed on when the despawn arrives, an interpolation delay early.
    // Applying it then removed a thrown bottle in mid-air, well before the
    // blast it set off. Everything a despawn does, the lifecycle event Unity
    // removes the view on included, waits for the render instant instead.
    // Leaving relevance is not an ending and is applied at once.
    if (packet.reason != KernelDespawnReason_OutOfRange && has_client_render_time_ &&
        render_server_time_us_ <
            tick_time_us(packet.server_tick, tick_loop_.fixed_delta_seconds())) {
        const auto drawn = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&packet](const ClientReplicatedEntity& entity) {
                return entity.net_id == packet.net_id;
            });
        // A prop someone else picked up from afar flies to their hand as they
        // are drawn reaching for it, not an interpolation delay ahead of them.
        // This client's own aimed pickup is already flying from its commit.
        const bool others_aimed_pickup =
            packet.reason == KernelDespawnReason_AimedPickup &&
            packet.instigator_net_id != local_player_net_id_;
        // A prop this client threw ends on its timeline, where it is drawn.
        const bool on_world_timeline = others_aimed_pickup ||
            (drawn != client_replicated_entities_.end() &&
            !has_predicted_projectile_net_id(packet.net_id) &&
            !is_predicted_throw_net_id(packet.net_id) &&
            (is_prop_in_flight_on_client(*drawn) ||
             (drawn->type == EntityType::kProjectile && drawn->has_spawn_tick &&
              (local_client_peer_id_ == 0u ||
               drawn->owner_peer != local_client_peer_id_))));
        if (on_world_timeline) {
            deferred_flight_despawns_.push_back(DeferredDespawn{
                packet.net_id,
                packet.server_tick,
                packet.reason,
                packet.instigator_net_id});
            return;
        }
    }
    client_status_effect_states_.erase(packet.net_id);
    if (packet.net_id == local_player_net_id_) {
        client_local_speed_modifiers_.clear();
        client_local_slip_rules_.clear();
    }
    // A held root that goes before its chain could have ended was called off,
    // or left range; either way nothing under it should be drawn. At the
    // natural end the chain has already run out on its own.
    const std::uint32_t chain_end = derived_chains_.natural_end_tick(packet.net_id);
    if (chain_end != 0u && packet.server_tick < chain_end) {
        derived_chains_.remove_root(packet.net_id);
    }
    client_despawned_entities_[packet.net_id] = ClientEntityTombstone{
        packet.server_tick,
        packet.reason,
    };
    const KernelEntityLifecycleEventType lifecycle_type =
        lifecycle_type_for_despawn_reason(packet.reason);
    std::uint16_t entity_type = 0;
    std::uint16_t actor_type = 0;
    const auto replicated = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [&packet](const ClientReplicatedEntity& entity) {
            return entity.net_id == packet.net_id;
        });
    if (replicated != client_replicated_entities_.end()) {
        entity_type = static_cast<std::uint16_t>(replicated->type);
        actor_type = static_cast<std::uint16_t>(replicated->actor_type);
    }
    client_replicated_entities_.erase(
        std::remove_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&packet](const ClientReplicatedEntity& entity) {
                return entity.net_id == packet.net_id;
            }),
        client_replicated_entities_.end());
    const auto proxy = prediction_proxy_collider_ids_.find(packet.net_id);
    if (proxy != prediction_proxy_collider_ids_.end()) {
        if (prediction_physics_world_ != nullptr) {
            prediction_physics_world_->remove_object(proxy->second);
        }
        prediction_proxy_collider_ids_.erase(proxy);
    }
    const auto obstacle =
        prediction_obstacle_collider_ids_.find(packet.net_id);
    if (obstacle != prediction_obstacle_collider_ids_.end()) {
        if (prediction_physics_world_ != nullptr) {
            prediction_physics_world_->remove_object(obstacle->second);
        }
        prediction_obstacle_collider_ids_.erase(obstacle);
    }
    remove_prediction_limb_proxies(packet.net_id);
    for (auto* boxes : {&prediction_body_hit_ids_, &prediction_body_movement_ids_}) {
        const auto held = boxes->find(packet.net_id);
        if (held == boxes->end()) {
            continue;
        }
        if (prediction_physics_world_ != nullptr) {
            for (const std::uint32_t collider_id : held->second) {
                prediction_physics_world_->remove_object(collider_id);
            }
        }
        boxes->erase(held);
    }
    // Its view goes with this despawn (Unity finds it by net id), wherever the
    // prediction had drawn it.
    report_own_throw_end(packet.net_id);
    std::erase_if(predicted_throws_, [&packet](const PredictedThrow& predicted_throw) {
        return predicted_throw.net_id == packet.net_id;
    });
    client_metadata_timeout_reported_entities_.erase(packet.net_id);
    predicted_projectiles_.erase(
        std::remove_if(
            predicted_projectiles_.begin(),
            predicted_projectiles_.end(),
            [&packet](const PredictedProjectile& projectile) {
                if (projectile.net_id == packet.net_id &&
                    packet.reason == KernelDespawnReason_OutOfRange &&
                    projectile.sync_mode ==
                        KernelProjectileSyncMode_LocalPredictedDeterministic) {
                    return false;
                }
                return projectile.net_id == packet.net_id;
            }),
        predicted_projectiles_.end());
    events_.push_back(KernelEvent{
        KernelEventType_EntityDestroyed,
        packet.server_tick,
        packet.net_id,
        0,
        packet.reason,
    });
    lifecycle_events_.push_back(KernelEntityLifecycleEvent{
        lifecycle_type,
        packet.server_tick,
        packet.net_id,
        packet.reason,
        entity_type,
        actor_type,
        0,
        packet.instigator_net_id,
    });
}

void KernelEngine::clear_client_action_sync_state() {
    pending_prediction_inputs_.clear();
    predicted_projectiles_.clear();
    predicted_throws_.clear();
    outstanding_predicted_actions_.clear();
    applied_local_action_results_.clear();
    predicted_ammo_spends_.clear();
    authoritative_local_weapon_ = AuthoritativeLocalWeapon{};
    pending_presentation_events_.clear();
    local_action_results_.clear();
    remote_action_presentation_events_.clear();
    pending_remote_action_presentation_events_.clear();
    remote_presentation_dedup_.clear();
    client_status_effect_states_.clear();
    client_local_speed_modifiers_.clear();
    client_local_slip_rules_.clear();
    predicted_local_entity_.action_template_id = 0u;
    predicted_local_entity_.action_instance_id = 0u;
    predicted_local_entity_.action_start_tick = 0u;
    predicted_local_entity_.action_commit_count = 0u;
    predicted_local_entity_.action_phase = KernelActionPhase_None;
    predicted_action_buttons_ = 0u;
    predicted_action_binding_id_ = 0u;
    predicted_action_weapon_id_ = 0u;
    predicted_action_next_commit_tick_ = 0u;
    predicted_action_recovery_end_tick_ = 0u;
    predicted_next_primary_commit_tick_.fill(0u);
    last_remote_presentation_sequence_ = 0;
    has_remote_presentation_sequence_ = false;
}

void KernelEngine::clear_client_session() {
    if (prediction_physics_world_ != nullptr && local_player_net_id_ != 0u) {
        prediction_physics_world_->remove_character(local_player_net_id_);
    }
    for (const auto& [net_id, collider_id] : prediction_proxy_collider_ids_) {
        (void)net_id;
        if (prediction_physics_world_ != nullptr) {
            prediction_physics_world_->remove_object(collider_id);
        }
    }
    prediction_proxy_collider_ids_.clear();
    for (const auto& [net_id, collider_id] :
         prediction_obstacle_collider_ids_) {
        (void)net_id;
        if (prediction_physics_world_ != nullptr) {
            prediction_physics_world_->remove_object(collider_id);
        }
    }
    prediction_obstacle_collider_ids_.clear();
    prediction_local_hitbox_collider_id_ = 0u;
    prediction_local_hitbox_template_id_ = 0u;
    while (!prediction_limb_collider_ids_.empty()) {
        remove_prediction_limb_proxies(
            prediction_limb_collider_ids_.begin()->first);
    }
    retire_prediction_body_boxes({}, &prediction_body_hit_ids_);
    retire_prediction_body_boxes({}, &prediction_body_movement_ids_);
    local_client_peer_id_ = 0;
    local_player_net_id_ = 0;
    local_last_processed_input_seq_ = 0;
    clear_client_action_sync_state();
    predicted_projectile_collision_warning_emitted_ = false;
    lifecycle_events_.clear();
    client_snapshot_buffer_.clear();
    client_replicated_entities_.clear();
    derived_chains_.clear();
    client_metadata_timeout_reported_entities_.clear();
    client_despawned_entities_.clear();
    client_knockback_anchors_.clear();
    client_teleport_ticks_.clear();
    deferred_flight_despawns_.clear();
    latest_client_snapshot_ = WorldSnapshot{};
    predicted_local_entity_ = EntitySnapshot{};
    has_authoritative_local_entity_ = false;
    latest_client_input_ = KernelPlayerInput{};
    pending_client_action_intents_.clear();
    latest_client_input_time_us_ = 0;
    next_client_input_seq_ = 1;
    latest_client_input_peer_ = 0;
    has_latest_client_input_ = false;
    predicted_character_state_ = movement_solver::CharacterMovementState{};
    predicted_character_tick_ = 0;
    predicted_impulse_lockout_until_tick_ = 0u;
    predicted_impulse_lockout_armed_tick_ = 0u;
    predicted_impulse_lockout_recovering_ = false;
    predicted_impulse_is_knockback_ = false;
    clear_predicted_jump();
    predicted_suspension_velocity_ = glm::vec3{0.0f};
    predicted_suspension_until_tick_ = 0u;
    predicted_hover_height_meters_ = 0.0f;
    predicted_hover_vertical_speed_ = 0.0f;
    predicted_hover_until_tick_ = 0u;
    has_predicted_stamina_ = false;
    predicted_sprinting_ = false;
    has_predicted_slip_ = false;
    predicted_slip_ = SlipState{};
    predicted_local_dead_ = false;
    predicted_local_downed_ = false;
    predicted_hovering_ = false;
    predicted_shelter_net_id_ = 0u;
    predicted_shelter_tick_ = 0u;
    local_presentation_position_ = glm::vec3{0.0f, 0.0f, 0.0f};
    local_presentation_velocity_ = glm::vec3{0.0f, 0.0f, 0.0f};
    predicted_local_motion_velocity_ = glm::vec3{0.0f, 0.0f, 0.0f};
    has_local_presentation_position_ = false;
    predicted_local_state_time_us_ = 0;
    client_clock_offset_us_ = 0;
    has_welcome_ = false;
    has_client_snapshot_ = false;
    has_predicted_local_entity_ = false;
    has_client_clock_sync_ = false;
    has_client_render_time_ = false;
    render_clock_ = RenderClock{};
    snapshot_lateness_us_.clear();
    interpolation_delay_extra_us_ = 0;
    current_render_time_us_ = 0;
    render_states_.clear();
}

void KernelEngine::release_presentable_events() {
    if (!has_client_render_time_ || pending_presentation_events_.empty()) {
        return;
    }

    std::vector<KernelEvent> still_pending;
    still_pending.reserve(pending_presentation_events_.size());
    for (const KernelEvent& event : pending_presentation_events_) {
        if (event.presentation_time_us <= current_render_time_us_) {
            events_.push_back(event);
        } else {
            still_pending.push_back(event);
        }
    }
    pending_presentation_events_ = std::move(still_pending);
}

void KernelEngine::release_remote_action_presentation_events() {
    if (has_client_snapshot_) {
        const std::uint32_t current_tick =
            latest_client_snapshot_.header.server_tick;
        for (auto& [net_id, state] : client_status_effect_states_) {
            if (net_id == local_player_net_id_) {
                continue;
            }
            for (std::size_t index = 0u; index < state.active.size();) {
                const ActiveStatusEffect active = state.active[index];
                if (current_tick < active.expire_tick) {
                    ++index;
                    continue;
                }
                const RuntimeStatusEffectTemplate* status_template =
                    world_.find_status_effect_template(active.status_effect_id);
                remote_action_presentation_events_.push_back(
                    KernelRemoteActionPresentationEvent{
                        net_id,
                        0u,
                        0u,
                        1u,
                        1u,
                        KernelRemoteActionPresentationEventType_StatusRemoved,
                        0u,
                        0u,
                        active.status_effect_id,
                        active.instance_id,
                        active.channel_id,
                        status_template == nullptr
                            ? 0u
                            : status_template->duration_ticks,
                        active.stack_count,
                        0u,
                    });
                state.active.erase(state.active.begin() + index);
            }
        }
    }
    // Already the server's clock: rebuild_render_states_at_time sets it from
    // the drawn snapshot's tick (or the render clock's server time). Adding
    // the client clock offset on top put it ahead by however long the server
    // had run before this client started -- 46 s in one play test, so every
    // record was 1393 ticks past its expiry and none was ever released.
    const std::uint64_t render_server_time_us = current_render_time_us_;
    const bool diagnose = network_stats_enabled();
    RemotePresentationStaleDiagnostics& diagnostics =
        remote_presentation_stale_diagnostics_;
    if (diagnose && has_client_render_time_) {
        if (diagnostics.has_last_release) {
            if (client_local_time_us_ > diagnostics.last_release_client_us) {
                diagnostics.release_max_gap_us = std::max(
                    diagnostics.release_max_gap_us,
                    client_local_time_us_ - diagnostics.last_release_client_us);
            }
            if (render_server_time_us > diagnostics.last_release_render_server_us) {
                diagnostics.release_max_render_step_us = std::max(
                    diagnostics.release_max_render_step_us,
                    render_server_time_us -
                        diagnostics.last_release_render_server_us);
            }
        }
        diagnostics.has_last_release = true;
        diagnostics.last_release_client_us = client_local_time_us_;
        diagnostics.last_release_render_server_us = render_server_time_us;
    }
    if (diagnose) {
        report_remote_presentation_stale_diagnostics();
    }
    if (pending_remote_action_presentation_events_.empty()) {
        return;
    }
    std::vector<PendingRemotePresentation> still_pending;
    still_pending.reserve(pending_remote_action_presentation_events_.size());
    for (const PendingRemotePresentation& pending :
         pending_remote_action_presentation_events_) {
        const std::uint64_t tick_duration_us = std::max<std::uint64_t>(
            1u,
            tick_time_us(1u, tick_loop_.fixed_delta_seconds()));
        const std::uint32_t render_tick = static_cast<std::uint32_t>(
            render_server_time_us / tick_duration_us);
        if (has_client_render_time_ && render_tick > pending.expire_tick) {
            if (diagnose) {
                network_stats_.remote_presentation_stale_dropped +=
                    pending.event.commit_count;
                diagnostics.pending_dropped[std::min<std::size_t>(
                    pending.event.event_type,
                    RemotePresentationStaleDiagnostics::kEventTypes - 1u)] +=
                    pending.event.commit_count;
                diagnostics.pending_max_late_ticks = std::max(
                    diagnostics.pending_max_late_ticks,
                    render_tick - pending.expire_tick);
                if (client_local_time_us_ > pending.received_client_us) {
                    diagnostics.pending_max_wait_us = std::max(
                        diagnostics.pending_max_wait_us,
                        client_local_time_us_ - pending.received_client_us);
                }
            }
            continue;
        }
        const std::uint32_t event_tick =
            pending.batch_server_tick >= pending.event.server_tick_delta
                ? pending.batch_server_tick - pending.event.server_tick_delta
                : 0u;
        const std::uint64_t event_time_us =
            tick_time_us(event_tick, tick_loop_.fixed_delta_seconds());
        if (!has_client_render_time_ || event_time_us <= render_server_time_us) {
            remote_action_presentation_events_.push_back(pending.event);
            derive_lock_strikes(pending.event);
            if (diagnose && has_client_render_time_) {
                diagnostics.released += pending.event.commit_count;
                diagnostics.released_min_margin_ticks = std::min(
                    diagnostics.released_min_margin_ticks,
                    pending.expire_tick - render_tick);
            }
        } else {
            still_pending.push_back(pending);
        }
    }
    pending_remote_action_presentation_events_ = std::move(still_pending);
}

void KernelEngine::report_remote_presentation_stale_diagnostics() {
    // Long enough that one line covers a fight, short enough to place it.
    constexpr std::uint64_t kWindowUs = 5000000u;
    RemotePresentationStaleDiagnostics& diagnostics =
        remote_presentation_stale_diagnostics_;
    const std::uint64_t now_us = client_local_time_us_;
    if (!diagnostics.window_started) {
        diagnostics.window_started = true;
        diagnostics.window_start_us = now_us;
        return;
    }
    if (now_us < diagnostics.window_start_us + kWindowUs) {
        return;
    }
    static constexpr std::array<const char*, RemotePresentationStaleDiagnostics::kEventTypes>
        kTypeNames{
            "fire", "cast", "reload", "hit",
            "death", "status_applied", "status_removed", "status_updated"};
    auto by_type = [](const std::array<std::uint32_t, RemotePresentationStaleDiagnostics::kEventTypes>&
                          counts,
                      std::uint32_t* total) {
        std::string text;
        *total = 0u;
        for (std::size_t type = 0; type < counts.size(); ++type) {
            if (counts[type] == 0u) {
                continue;
            }
            *total += counts[type];
            if (!text.empty()) {
                text += ' ';
            }
            text += fmt::format("{}={}", kTypeNames[type], counts[type]);
        }
        return text;
    };
    std::uint32_t arrival_total = 0u;
    std::uint32_t pending_total = 0u;
    const std::string arrival_types =
        by_type(diagnostics.arrival_dropped, &arrival_total);
    const std::string pending_types =
        by_type(diagnostics.pending_dropped, &pending_total);
    if (arrival_total + pending_total > 0u) {
        const std::uint32_t expiry_ticks = std::max(
            1u,
            (config_.tick.server_tick_rate *
                 config_.network_stats.remote_presentation_expiry_ms +
             999u) /
                1000u);
        spdlog::info(
            "remote presentation stale over {:.1f}s (expiry {} ticks): "
            "arrival {} [{}] late<={}t batch_age<={}t | "
            "pending {} [{}] late<={}t waited<={}ms | "
            "released {} min_margin={}t | "
            "release gap<={}ms render_step<={}ms",
            static_cast<double>(now_us - diagnostics.window_start_us) / 1000000.0,
            expiry_ticks,
            arrival_total,
            arrival_types,
            diagnostics.arrival_max_late_ticks,
            diagnostics.arrival_max_batch_age_ticks,
            pending_total,
            pending_types,
            diagnostics.pending_max_late_ticks,
            diagnostics.pending_max_wait_us / 1000u,
            diagnostics.released,
            diagnostics.released == 0u ? 0u : diagnostics.released_min_margin_ticks,
            diagnostics.release_max_gap_us / 1000u,
            diagnostics.release_max_render_step_us / 1000u);
    }
    RemotePresentationStaleDiagnostics next;
    next.window_started = true;
    next.window_start_us = now_us;
    next.has_last_release = diagnostics.has_last_release;
    next.last_release_client_us = diagnostics.last_release_client_us;
    next.last_release_render_server_us = diagnostics.last_release_render_server_us;
    diagnostics = next;
}

void KernelEngine::poll_client_transport() {
    if (listen_server_transport_ == nullptr) {
        return;
    }

    TransportEvent transport_event;
    while (listen_server_transport_->PollLocalClientEvent(transport_event)) {
        if (transport_event.type != TransportEventType::kMessage) {
            continue;
        }
        record_received_packet_sequence(transport_event);
        if (transport_event.channel == ChannelId::kReliableEvent) {
            handle_client_reliable_event(transport_event);
            continue;
        }
        if (transport_event.channel == ChannelId::kPresentation) {
            handle_client_remote_action_presentation(transport_event);
            continue;
        }
        if (transport_event.channel != ChannelId::kSnapshot) {
            continue;
        }

        LocomotionStepBatchPacket locomotion_steps;
        if (decode_locomotion_step_batch_packet(
                transport_event.payload.data(),
                transport_event.payload.size(),
                &locomotion_steps)) {
            handle_client_locomotion_step_batch(locomotion_steps);
            continue;
        }

        WorldSnapshot snapshot;
        const auto decode_start = std::chrono::steady_clock::now();
        if (!decode_snapshot_packet(
                transport_event.payload.data(),
                transport_event.payload.size(),
                &snapshot)) {
            record_packet_deserialization_cost(elapsed_cost_us(decode_start));
            log_snapshot_decode_failure(transport_event);
            push_event(KernelEventType_Error, 0, transport_event.peer, 6);
            continue;
        }
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_snapshot(std::move(snapshot));
    }
}

void KernelEngine::handle_client_snapshot(WorldSnapshot snapshot) {
    // Missiles ride the snapshot but are not part of the world it draws, and
    // are taken out before it is buffered for interpolation.
    if (!snapshot.lock_missiles.empty()) {
        handle_client_lock_missiles(snapshot);
        snapshot.lock_missiles.clear();
    }
    if (!snapshot.lock_strikes.empty()) {
        handle_client_lock_strikes(snapshot);
        snapshot.lock_strikes.clear();
    }
    // Before anything reads or stores it: beams arrive as a bare reach and are
    // not renderable until they have been hung off their shooter. Both the
    // interpolation buffer and latest_client_snapshot_ are fed from here, and
    // interpolation needs every frame it blends to be resolved already.
    resolve_client_beam_geometry(&snapshot);
    note_client_snapshot_arrival(snapshot.header.server_tick, client_local_action_time_us());
    if (has_client_snapshot_ &&
        snapshot.header.server_tick < latest_client_snapshot_.header.server_tick) {
        store_client_snapshot(std::move(snapshot));
        return;
    }
    // A tick can arrive in several packets (kSnapshotMaxPacketsPerInterval),
    // each a snapshot of part of it. Another part of the newest tick joins it
    // rather than replacing it, and everything below that reads a single
    // packet's worth -- the replicated entities, the own player's record, the
    // projectiles -- reads just this part, so no part is applied twice.
    if (has_client_snapshot_ &&
        snapshot.header.server_tick == latest_client_snapshot_.header.server_tick) {
        merge_snapshot_part(snapshot, &latest_client_snapshot_);
    } else {
        latest_client_snapshot_ = snapshot;
    }
    has_client_snapshot_ = true;
    for (const EntitySnapshot& entity : snapshot.entities) {
        const auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&entity](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == entity.net_id;
            });
        if (replicated == client_replicated_entities_.end()) {
            continue;
        }
        const bool newer_than_prop_state = !replicated->has_prop_state ||
            static_cast<std::int32_t>(
                latest_client_snapshot_.header.server_tick -
                replicated->prop_state_tick) > 0;
        if (newer_than_prop_state) {
            replicated->position = entity.position;
            replicated->rotation = entity.rotation;
            replicated->velocity = entity.velocity;
        }
        if (entity.type == EntityType::kActor) {
            replicated->aim_direction = entity.aim_direction;
        }
        replicated->snapshot_tick = latest_client_snapshot_.header.server_tick;
        replicated->active = true;
    }
    const WorldSnapshot part = snapshot;
    store_client_snapshot(std::move(snapshot));
    // Nothing is ever rendered before the oldest buffered snapshot, so a
    // flight that ended before it can no longer be drawn.
    std::erase_if(
        client_knockback_anchors_,
        [this](const auto& entry) {
            return static_cast<std::int32_t>(
                       entry.second.end_tick -
                       client_snapshot_buffer_.front().header.server_tick) < 0;
        });
    diagnose_client_snapshot_metadata_waits();
    // Ahead of the prediction_failed_ return: the magazine the server reports is
    // true whether or not this client can still predict movement.
    apply_authoritative_local_weapon(part);
    if (prediction_failed_) {
        return;
    }
    // Rebuilt from scratch, so from the whole tick so far.
    sync_client_vision_states_from_snapshot(latest_client_snapshot_);
    reconcile_local_prediction(part);
    reconcile_predicted_projectiles(part);
}

void KernelEngine::sync_client_vision_states_from_snapshot(
    const WorldSnapshot& snapshot) {
    if (config_.mode != KernelMode_Client) {
        return;
    }
    vision_states_.clear();
    for (const EntitySnapshot& entity : snapshot.entities) {
        const auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&entity](const ClientReplicatedEntity& replicated_entity) {
                return replicated_entity.net_id == entity.net_id;
            });
        if (replicated == client_replicated_entities_.end()) {
            continue;
        }
        const KernelActorTemplateDefinition* actor_template =
            find_actor_template(actor_templates_, replicated->actor_template_id);
        if (actor_template == nullptr ||
            actor_template->vision.vision_collider_template_id == 0u) {
            continue;
        }
        const glm::quat rotation = entity.rotation;
        const glm::vec3 origin =
            entity.position +
            rotation * from_kernel_vec3(actor_template->vision.local_origin);
        const glm::vec3 configured_forward =
            from_kernel_vec3(actor_template->vision.local_forward);
        const glm::vec3 forward =
            glm::length(configured_forward) > 0.0001f
                ? glm::normalize(rotation * configured_forward)
                : glm::vec3{1.0f, 0.0f, 0.0f};
        KernelVisionStateView view{};
        view.struct_size = sizeof(KernelVisionStateView);
        view.agent_net_id = entity.net_id;
        view.entity_type = static_cast<std::uint16_t>(entity.type);
        view.actor_type = static_cast<std::uint8_t>(entity.actor_type);
        view.camp = actor_template->vision.camp;
        view.vision_origin = to_kernel_vec3(origin);
        view.vision_forward = to_kernel_vec3(forward);
        view.vision_collider_template_id =
            actor_template->vision.vision_collider_template_id;
        view.resolved_collider_template_id = actor_template->collider_template_id;
        view.valid = 1u;
        vision_states_[entity.net_id].view = view;
    }
}

void KernelEngine::resolve_client_beam_geometry(WorldSnapshot* snapshot) const {
    if (snapshot == nullptr) {
        return;
    }
    for (EntitySnapshot& entity : snapshot->entities) {
        if ((entity.state_flags & kSnapshotStateFlagProjectileBeam) == 0u) {
            continue;
        }
        const auto beam = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&entity](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == entity.net_id;
            });
        // The shooter comes from the projectile spawn batch, which is reliable
        // and sent right behind the beam's EntitySpawn on the same channel, so
        // it cannot be missing once the beam is known at all. A beam a snapshot
        // mentions before either has landed is left at zero reach rather than
        // drawn full length through the world origin.
        glm::vec3 shooter_position{0.0f, 0.0f, 0.0f};
        glm::vec3 shooter_aim{0.0f, 0.0f, 0.0f};
        bool resolved = false;
        if (beam != client_replicated_entities_.end() &&
            beam->owner_net_id != 0u) {
            const auto shooter_frame = std::find_if(
                snapshot->entities.begin(),
                snapshot->entities.end(),
                [&beam](const EntitySnapshot& candidate) {
                    return candidate.net_id == beam->owner_net_id;
                });
            if (shooter_frame != snapshot->entities.end()) {
                shooter_position = shooter_frame->position;
                shooter_aim = shooter_frame->aim_direction;
                resolved = true;
            } else {
                // Relevance can cull the shooter while its beam is still in
                // range -- the beam is a separate entity with its own distance
                // test. Its last replicated aim beats no beam at all.
                const auto shooter = std::find_if(
                    client_replicated_entities_.begin(),
                    client_replicated_entities_.end(),
                    [&beam](const ClientReplicatedEntity& candidate) {
                        return candidate.net_id == beam->owner_net_id;
                    });
                if (shooter != client_replicated_entities_.end()) {
                    shooter_position = shooter->position;
                    shooter_aim = shooter->aim_direction;
                    resolved = true;
                }
            }
        }
        if (!resolved) {
            entity.beam_effective_length = 0.0f;
            continue;
        }
        // The same muzzle the server fired from, and the same axis mapping
        // simulate_beams writes onto the beam's transform, so the reconstructed
        // pose matches what used to be replicated outright. The one difference
        // is lag compensation: the server rewinds this origin to the shooter's
        // historical hitbox, which the client cannot see.
        entity.position = projectile_launch_position(Transform{shooter_position});
        entity.rotation = beam_rotation(shooter_aim);
    }
}

void KernelEngine::store_client_snapshot(WorldSnapshot snapshot) {
    auto existing = std::find_if(
        client_snapshot_buffer_.begin(),
        client_snapshot_buffer_.end(),
        [&snapshot](const WorldSnapshot& buffered) {
            return buffered.header.server_tick == snapshot.header.server_tick;
        });
    if (existing != client_snapshot_buffer_.end()) {
        // Another packet of the same tick; a repeat of one merges to itself.
        merge_snapshot_part(snapshot, &*existing);
    } else {
        client_snapshot_buffer_.push_back(std::move(snapshot));
    }

    std::sort(
        client_snapshot_buffer_.begin(),
        client_snapshot_buffer_.end(),
        [](const WorldSnapshot& lhs, const WorldSnapshot& rhs) {
            return lhs.header.server_tick < rhs.header.server_tick;
        });
    constexpr std::size_t kMaxClientSnapshots = 32;
    if (client_snapshot_buffer_.size() > kMaxClientSnapshots) {
        client_snapshot_buffer_.erase(
            client_snapshot_buffer_.begin(),
            client_snapshot_buffer_.begin() +
                static_cast<std::ptrdiff_t>(
                    client_snapshot_buffer_.size() - kMaxClientSnapshots));
    }
}

bool KernelEngine::client_snapshot_entity_is_tombstoned(
    NetId net_id,
    std::uint32_t snapshot_tick) const {
    const auto tombstone = client_despawned_entities_.find(net_id);
    if (tombstone == client_despawned_entities_.end()) {
        return false;
    }
    return tombstone->second.reason != KernelDespawnReason_OutOfRange ||
        snapshot_tick <= tombstone->second.tick;
}

bool KernelEngine::snapshot_entity_has_required_metadata(
    const EntitySnapshot& entity) const {
    if (entity.net_id == 0) {
        return true;
    }
    if (has_predicted_local_entity_ && entity.net_id == local_player_net_id_ &&
        session_rules_.actor_blocking_mode !=
            KernelActorBlockingMode_Predicted) {
        return true;
    }
    if (has_predicted_projectile_net_id(entity.net_id)) {
        return true;
    }
    const auto replicated = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [&entity](const ClientReplicatedEntity& replicated_entity) {
            return replicated_entity.net_id == entity.net_id;
        });
    if (entity.type == EntityType::kActor) {
        if (replicated == client_replicated_entities_.end() ||
            replicated->actor_template_id == 0u) {
            return false;
        }
        if (session_rules_.actor_blocking_mode !=
            KernelActorBlockingMode_Predicted) {
            return true;
        }
        const auto entity_template = std::find_if(
            entity_templates_.begin(),
            entity_templates_.end(),
            [replicated](const KernelEntityTemplateDefinition& definition) {
                return definition.actor_template_id ==
                    replicated->actor_template_id;
            });
        if (entity_template == entity_templates_.end()) {
            return false;
        }
        if (entity_template->movement.controller_type !=
            KernelMovementControllerType_Character) {
            return true;
        }
        const KernelColliderTemplateDefinition* collider =
            find_collider_template(
                collider_templates_,
                entity_template->movement.movement_collider_template_id);
        return collider != nullptr &&
               collider->shape_type == KernelColliderShapeType_Capsule &&
               (collider->purpose_flags & KernelColliderPurpose_Movement) != 0u;
    }
    if (entity.type == EntityType::kProjectile) {
        return replicated != client_replicated_entities_.end() &&
               replicated->projectile_template_id != 0u;
    }
    return true;
}

void KernelEngine::diagnose_client_snapshot_metadata_waits() {
    if (config_.mode != KernelMode_Client || !has_client_snapshot_) {
        return;
    }
    const std::uint32_t latest_tick = latest_client_snapshot_.header.server_tick;
    client_snapshot_buffer_.erase(
        std::remove_if(
            client_snapshot_buffer_.begin(),
            client_snapshot_buffer_.end(),
            [this, latest_tick](const WorldSnapshot& snapshot) {
                if (latest_tick <= snapshot.header.server_tick ||
                    latest_tick - snapshot.header.server_tick <=
                        kClientSnapshotMetadataGraceTicks) {
                    return false;
                }

                bool missing_metadata = false;
                for (const EntitySnapshot& entity : snapshot.entities) {
                    if (client_snapshot_entity_is_tombstoned(
                            entity.net_id,
                            snapshot.header.server_tick) ||
                        snapshot_entity_has_required_metadata(entity)) {
                        continue;
                    }
                    missing_metadata = true;
                    if (client_metadata_timeout_reported_entities_
                            .try_emplace(entity.net_id, snapshot.header.server_tick)
                            .second) {
                        if (network_stats_enabled()) {
                            ++network_stats_.replication_metadata_timeout_count;
                        }
                        spdlog::warn(
                            "[NetworkExample] client snapshot metadata timeout "
                            "net_id={} snapshot_tick={} latest_tick={} grace_ticks={}",
                            entity.net_id,
                            snapshot.header.server_tick,
                            latest_tick,
                            kClientSnapshotMetadataGraceTicks);
                    }
                }
                if (missing_metadata &&
                    kDropStaleClientSnapshotsMissingMetadata) {
                    if (network_stats_enabled()) {
                        ++network_stats_.replication_stale_snapshot_drop_count;
                    }
                    return true;
                }
                return false;
            }),
        client_snapshot_buffer_.end());
    // Waiting is not a failure: the stale snapshots are dropped above, and an
    // actor with no metadata yet simply has no movement proxy
    // (sync_prediction_actor_proxies). Only an actor whose spawn has not come
    // in kClientActorMetadataFailTicks means something is broken.
    if (session_rules_.actor_blocking_mode != KernelActorBlockingMode_Predicted) {
        return;
    }
    for (const auto& [net_id, first_tick] : client_metadata_timeout_reported_entities_) {
        if (latest_tick <= first_tick ||
            latest_tick - first_tick <= kClientActorMetadataFailTicks) {
            continue;
        }
        const EntitySnapshot* entity =
            find_snapshot_entity(latest_client_snapshot_, net_id);
        if (entity != nullptr && entity->type == EntityType::kActor) {
            fail_client_prediction(
                "remote actor movement metadata never arrived");
            return;
        }
    }
}

bool KernelEngine::build_local_character_movement_config(
    movement_solver::CharacterMovementConfig* out_config) {
    if (out_config == nullptr || local_player_net_id_ == 0u) {
        return false;
    }
    const auto replicated = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [this](const ClientReplicatedEntity& entity) {
            return entity.net_id == local_player_net_id_;
        });
    if (replicated == client_replicated_entities_.end() ||
        replicated->actor_template_id == 0u) {
        return false;
    }
    const auto entity_template = std::find_if(
        entity_templates_.begin(),
        entity_templates_.end(),
        [replicated](const KernelEntityTemplateDefinition& definition) {
            return definition.actor_template_id == replicated->actor_template_id;
        });
    if (entity_template == entity_templates_.end() ||
        entity_template->movement.controller_type !=
            KernelMovementControllerType_Character) {
        return false;
    }
    const KernelColliderTemplateDefinition* collider = find_collider_template(
        collider_templates_,
        entity_template->movement.movement_collider_template_id);
    if (collider == nullptr ||
        collider->shape_type != KernelColliderShapeType_Capsule ||
        (collider->purpose_flags & KernelColliderPurpose_Movement) == 0u) {
        return false;
    }

    movement_solver::CharacterMovementConfig config{};
    config.character_id = local_player_net_id_;
    config.shape.type = physics::CollisionShapeType::kCapsule;
    config.shape.local_center = from_kernel_vec3(collider->center);
    config.shape.capsule_half_height = collider->shape_params.x;
    config.shape.radius = collider->shape_params.y;
    config.gravity = from_kernel_vec3(entity_template->movement.gravity);
    config.max_slope_degrees = entity_template->movement.max_slope_degrees;
    config.step_height = entity_template->movement.step_height;
    config.ground_snap_distance =
        entity_template->movement.ground_snap_distance;
    // Built the same way the server builds it in player_movement.cc: the
    // authored mask, with zero meaning the engine default, then the actor layer
    // struck out when the session does not block actors. This used to hardcode
    // terrain|static_obstacle and ignore movement.collision_mask outright, which
    // silently gave the predicted local player a different set of blockers from
    // the authoritative one the moment a player template authored a mask.
    const std::uint32_t authored_mask =
        entity_template->movement.movement_collision_mask;
    config.filter.collision_mask = authored_mask == 0u
        ? physics::kMovementCollisionMask
        : authored_mask;
    // Inside a building the authority sweeps against terrain alone
    // (EntityStateSystem::set_shelter), and so must the prediction: under the
    // authored mask the building's own walls push the player out every step,
    // and every snapshot pulls it back in.
    if (predicted_shelter_net_id_ != 0u) {
        config.filter.collision_mask =
            physics::collision_layer_bit(physics::CollisionLayer::kTerrain);
    }
    if (session_rules_.actor_blocking_mode !=
        KernelActorBlockingMode_Predicted) {
        // Limbs go with the capsule rather than surviving on their own: they
        // are the same claim -- that another actor's body blocks this one --
        // made about a different shape, and leaving them on in a session that
        // does not block actors would stop the player on a leg while walking
        // through the body it hangs from.
        config.filter.collision_mask &= ~(
            physics::collision_layer_bit(
                physics::CollisionLayer::kActorMovement) |
            physics::collision_layer_bit(physics::CollisionLayer::kActorLimb));
    }
    config.filter.ignored_entity_net_id = local_player_net_id_;
    local_player_move_speed_meters_per_second_ =
        entity_template->combat.move_speed_meters_per_second;
    // The stamina's scale is the template's; its value carries over, and is
    // reset to full only when the scale itself changes.
    Stamina scale;
    if (entity_template->combat.sprint_speed_meters_per_second > 0.0f &&
        movement_solver::make_stamina(
            entity_template->combat.stamina_sprint_ticks,
            entity_template->combat.stamina_recover_ticks,
            &scale)) {
        local_player_sprint_speed_meters_per_second_ =
            entity_template->combat.sprint_speed_meters_per_second;
        if (!has_predicted_stamina_ || predicted_stamina_.max != scale.max ||
            predicted_stamina_.drain != scale.drain ||
            predicted_stamina_.regen != scale.regen) {
            predicted_stamina_ = scale;
            has_predicted_stamina_ = true;
        }
    } else {
        local_player_sprint_speed_meters_per_second_ = 0.0f;
        has_predicted_stamina_ = false;
    }
    *out_config = config;
    return true;
}

bool KernelEngine::sync_prediction_actor_proxies(
    const WorldSnapshot& snapshot,
    std::uint32_t prediction_tick) {
    if (prediction_physics_world_ == nullptr ||
        session_rules_.actor_blocking_mode !=
            KernelActorBlockingMode_Predicted) {
        return true;
    }

    std::unordered_set<NetId> current_proxies;
    std::unordered_set<NetId> current_boxes;
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (entity.net_id == local_player_net_id_ ||
            entity.type != EntityType::kActor ||
            client_snapshot_entity_is_tombstoned(
                entity.net_id,
                snapshot.header.server_tick)) {
            continue;
        }
        const auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&entity](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == entity.net_id;
            });
        // Its spawn has not arrived yet -- a lost reliable packet on its way
        // back. No proxy until it does; failing the step here ended the whole
        // prediction session on one dropped packet.
        if (replicated == client_replicated_entities_.end() ||
            replicated->actor_template_id == 0u) {
            continue;
        }
        const auto entity_template = std::find_if(
            entity_templates_.begin(),
            entity_templates_.end(),
            [replicated](const KernelEntityTemplateDefinition& definition) {
                return definition.actor_template_id ==
                    replicated->actor_template_id;
            });
        if (entity_template == entity_templates_.end()) {
            return false;
        }
        if (entity_template->movement.controller_type !=
            KernelMovementControllerType_Character ||
            // Same symmetry the server applies in sync_physics_colliders. Left
            // out of current_proxies, so an existing proxy is retired below.
            !movement_capsule_blocks_other_actors(
                entity_template->movement.movement_collision_mask)) {
            continue;
        }
        const KernelColliderTemplateDefinition* collider = find_collider_template(
            collider_templates_,
            entity_template->movement.movement_collider_template_id);
        if (collider == nullptr ||
            collider->shape_type != KernelColliderShapeType_Capsule ||
            (collider->purpose_flags & KernelColliderPurpose_Movement) == 0u) {
            return false;
        }

        auto proxy = prediction_proxy_collider_ids_.find(entity.net_id);
        if (proxy == prediction_proxy_collider_ids_.end()) {
            proxy = prediction_proxy_collider_ids_
                        .emplace(
                            entity.net_id,
                            next_prediction_proxy_collider_id_++)
                        .first;
        }
        const std::uint32_t extrapolated_ticks =
            prediction_tick > snapshot.header.server_tick
                ? std::min<std::uint32_t>(
                      3u, prediction_tick - snapshot.header.server_tick)
                : 0u;
        glm::vec3 position =
            entity.position +
            entity.velocity *
                (static_cast<float>(extrapolated_ticks) *
                 tick_loop_.fixed_delta_seconds());
        glm::quat rotation = entity.rotation;
        // A rider is where its mount puts it, on the client as on the
        // authority.
        if (replicated->carrier_entity_id != 0u) {
            const auto mount = std::find_if(
                snapshot.entities.begin(),
                snapshot.entities.end(),
                [replicated](const EntitySnapshot& candidate) {
                    return candidate.net_id == replicated->carrier_entity_id;
                });
            const auto mount_entity = std::find_if(
                client_replicated_entities_.begin(),
                client_replicated_entities_.end(),
                [replicated](const ClientReplicatedEntity& candidate) {
                    return candidate.net_id == replicated->carrier_entity_id;
                });
            const KernelEntityTemplateDefinition* mount_template =
                mount == snapshot.entities.end() ||
                        mount_entity == client_replicated_entities_.end()
                    ? nullptr
                    : find_entity_template(
                          entity_templates_, mount_entity->entity_template_id);
            if (mount_template != nullptr && mount_template->has_seat != 0u) {
                rotation = mount->rotation;
                position = mount->position +
                    mount->velocity *
                        (static_cast<float>(extrapolated_ticks) *
                         tick_loop_.fixed_delta_seconds()) +
                    rotation * from_kernel_vec3(mount_template->seat_offset);
            }
        }
        physics::CollisionObjectDescriptor object{};
        object.identity.entity_net_id = entity.net_id;
        object.identity.collider_id = proxy->second;
        object.identity.kind = physics::CollisionObjectKind::kActorMovement;
        object.identity.layer = physics::CollisionLayer::kActorMovement;
        object.identity.gameplay_category = collider->layer_mask;
        object.shape.type = physics::CollisionShapeType::kCapsule;
        object.shape.capsule_half_height = collider->shape_params.x;
        object.shape.radius = collider->shape_params.y;
        object.position =
            position + rotation * from_kernel_vec3(collider->center);
        object.rotation = rotation;
        std::string error;
        if (!prediction_physics_world_->upsert_object(object, &error)) {
            spdlog::error(
                "failed to update prediction actor proxy net_id={}: {}",
                entity.net_id,
                error);
            return false;
        }
        current_proxies.insert(entity.net_id);
        // What the authority stops the player on beside the capsule. Moved as
        // the capsule is, and of its kind rather than a limb's: only a step
        // asks for that, and a predicted shot has the boxes where this actor is
        // drawn (sync_client_render_colliders).
        if (entity_template->body_box_count != 0u) {
            sync_prediction_body_boxes(
                entity.net_id,
                *entity_template,
                collider->layer_mask,
                physics::CollisionObjectKind::kActorMovement,
                physics::CollisionLayer::kActorMovement,
                position,
                rotation,
                &prediction_body_movement_ids_);
            current_boxes.insert(entity.net_id);
        }
    }
    retire_prediction_body_boxes(current_boxes, &prediction_body_movement_ids_);

    for (auto proxy = prediction_proxy_collider_ids_.begin();
         proxy != prediction_proxy_collider_ids_.end();) {
        if (current_proxies.contains(proxy->first)) {
            ++proxy;
            continue;
        }
        prediction_physics_world_->remove_object(proxy->second);
        proxy = prediction_proxy_collider_ids_.erase(proxy);
    }

    // Same reasoning as in sync_client_render_colliders(): actor proxies come
    // and go as snapshots arrive, and nothing else rebuilds this world's tree.
    prediction_physics_world_->optimize_broad_phase();
    return true;
}

bool KernelEngine::step_local_character_prediction(
    const KernelPlayerInput& input,
    std::uint32_t prediction_tick,
    bool jump_pressed) {
    if (prediction_physics_world_ == nullptr) {
        return session_rules_.actor_blocking_mode ==
            KernelActorBlockingMode_Disabled;
    }
    if (!has_local_presentation_position_ && has_predicted_local_entity_) {
        local_presentation_position_ =
            predicted_local_simulation_position(client_local_time_us_);
        local_presentation_velocity_ = predicted_local_motion_velocity_;
        has_local_presentation_position_ = true;
    }
    // Before the capsules, and on this clock rather than the render frame's:
    // the character step below is the only thing that reads them, so they have
    // to be current as of this prediction tick. A replay of several pending
    // inputs reuses one pose for all of them -- there is only ever one solved
    // pose to hand, and unlike an actor capsule a limb has no velocity to
    // extrapolate along.
    sync_prediction_limb_proxies();
    movement_solver::CharacterMovementConfig movement_config{};
    if (!build_local_character_movement_config(&movement_config) ||
        !sync_prediction_actor_proxies(
            latest_client_snapshot_, prediction_tick)) {
        return false;
    }
    // The twin of player_movement.cc's desired_horizontal: while the impulse
    // lockout stands the authority keeps the actor's current horizontal
    // velocity instead of rebuilding it from input, so the prediction has to
    // do exactly the same or it walks away from the authority for N ticks and
    // is snapped back at reconciliation.
    // The tick the suspension ends is the tick the authority's
    // settle_status_suspensions arms the drop: velocity zeroed, out of the
    // player's control until it lands. Armed here the same way, with the
    // longest ceiling there is -- landing is what ends it, and the owner
    // snapshot hands over the authority's own numbers soon after.
    if (predicted_suspension_until_tick_ != 0u &&
        prediction_tick == predicted_suspension_until_tick_ &&
        predicted_impulse_lockout_armed_tick_ < prediction_tick) {
        predicted_character_state_.velocity = glm::vec3{0.0f};
        predicted_impulse_lockout_armed_tick_ = prediction_tick;
        predicted_impulse_lockout_until_tick_ =
            prediction_tick + KERNEL_MAX_IMPULSE_LOCKOUT_TICKS;
        predicted_impulse_lockout_recovering_ = false;
        predicted_impulse_is_knockback_ = false;
        predicted_jump_flight_ = WeaponJump{};
    }
    predict_move_jump(input, prediction_tick, jump_pressed);
    const bool impulse_locked =
        prediction_tick < predicted_impulse_lockout_until_tick_;
    const bool jumping = impulse_locked && predicted_jump_flight_.enabled;
    // The suspension's twin of player_movement.cc: held, the step is the
    // authority's own -- step_character_at_velocity at the suspension's
    // velocity, off the ground, whatever the stick says.
    const bool suspended = prediction_tick < predicted_suspension_until_tick_;
    // Run or sprint, the authority's rule (player_movement.cc): only when the
    // player moves itself -- not dead, sheltered, in a lockout, downed or held
    // in a suspension -- and the stamina steps every tick either way.
    glm::vec3 input_move = movement_solver::input_move_to_world(input);
    input_move.y = 0.0f;
    // The slip's twin of player_movement.cc: the state is there while a slip
    // status stands or a slip it started is still playing out.
    const PredictedSlipRules* slip_rules = local_slip_rules_at(prediction_tick);
    if (slip_rules != nullptr && !has_predicted_slip_) {
        predicted_slip_ = SlipState{};
        has_predicted_slip_ = true;
    }
    const bool slip_locked = has_predicted_slip_ && predicted_slip_.locked;
    // What player_movement.cc calls moved_by_input, less the suspension.
    const bool moves_itself = !predicted_local_dead_ &&
        predicted_shelter_net_id_ == 0u && !impulse_locked &&
        !predicted_local_downed_ && !slip_locked && !suspended;
    const bool wants_sprint = moves_itself &&
        local_player_sprint_speed_meters_per_second_ > 0.0f &&
        (input.buttons & InputButton_Sprint) != 0u &&
        glm::dot(input_move, input_move) > 1e-6f;
    predicted_sprinting_ = has_predicted_stamina_ &&
        movement_solver::step_stamina(predicted_stamina_, wants_sprint);
    // Inside a building the authority holds the player still whatever the
    // stick says (player_movement.cc), so the prediction does too.
    glm::vec3 desired_horizontal = predicted_shelter_net_id_ != 0u
        ? glm::vec3{0.0f}
        : impulse_locked
        ? (predicted_impulse_lockout_recovering_
               ? glm::vec3{0.0f}
               : jumping && !predicted_local_downed_ && !predicted_local_staggered_
               ? steer_jump(
                     predicted_character_state_.velocity,
                     input_move,
                     predicted_jump_flight_.horizontal_speed,
                     predicted_jump_flight_.air_acceleration,
                     tick_loop_.fixed_delta_seconds())
               : glm::vec3{
                     predicted_character_state_.velocity.x,
                     0.0f,
                     predicted_character_state_.velocity.z})
        // Downed, after the lockout as player_movement.cc has it.
        : predicted_local_downed_
        ? glm::vec3{0.0f}
        // Falling, sliding, or down after it: the slide moves it, not the
        // stick.
        : slip_locked
        ? movement_solver::slip_desired_horizontal(
              predicted_slip_, tick_loop_.fixed_delta_seconds(), prediction_tick)
        : input_move *
              local_prediction_move_speed(prediction_tick, predicted_sprinting_);
    if (has_predicted_slip_) {
        const bool counting = slip_rules != nullptr &&
            static_cast<std::int32_t>(
                prediction_tick -
                (slip_rules->applied_tick + slip_rules->grace_ticks)) >= 0;
        if (movement_solver::slip_check(
                predicted_slip_,
                slip_rules != nullptr ? &slip_rules->rules : nullptr,
                counting,
                moves_itself,
                predicted_sprinting_,
                false,
                desired_horizontal,
                tick_loop_.fixed_delta_seconds(),
                prediction_tick)) {
            desired_horizontal = movement_solver::slip_desired_horizontal(
                predicted_slip_, tick_loop_.fixed_delta_seconds(), prediction_tick);
            predicted_sprinting_ = false;
        }
        if (slip_rules == nullptr && !predicted_slip_.locked) {
            predicted_slip_ = SlipState{};
            has_predicted_slip_ = false;
        }
    }
    // The hover's twin of player_movement.cc, in the same order: not dead, not
    // sheltered, not suspended, and not in a lockout that is not a knockback
    // -- the drop after a bubble or the recovery from its landing, which the
    // snapshot tells apart from a knockback by KNOCKED_BACK.
    const bool hovering =
        prediction_tick < predicted_hover_until_tick_ && !predicted_local_dead_ &&
        predicted_shelter_net_id_ == 0u && !suspended &&
        !(impulse_locked &&
          ((!predicted_impulse_is_knockback_ && !jumping) ||
           predicted_impulse_lockout_recovering_));
    std::string error;
    const glm::vec3 position_before_step = predicted_character_state_.position;
    if (suspended || hovering) {
        predicted_character_state_.ground_state = physics::CharacterGroundState::kAirborne;
    }
    const bool stepped = suspended
        ? movement_solver::step_character_at_velocity(
              *prediction_physics_world_,
              movement_config,
              predicted_suspension_velocity_,
              tick_loop_.fixed_delta_seconds(),
              &predicted_character_state_,
              &error)
        : hovering
        ? movement_solver::step_character_at_velocity(
              *prediction_physics_world_,
              movement_config,
              glm::vec3{
                  desired_horizontal.x,
                  movement_solver::hover_vertical_velocity(
                      *prediction_physics_world_, movement_config.shape,
                      movement_config.filter, predicted_character_state_.position,
                      predicted_character_state_.rotation,
                      movement_config.max_slope_degrees,
                      predicted_hover_height_meters_,
                      predicted_hover_vertical_speed_,
                      tick_loop_.fixed_delta_seconds()),
                  desired_horizontal.z},
              tick_loop_.fixed_delta_seconds(),
              &predicted_character_state_,
              &error)
        : movement_solver::step_character(
              *prediction_physics_world_,
              movement_config,
              desired_horizontal,
              tick_loop_.fixed_delta_seconds(),
              &predicted_character_state_,
              &error);
    if (suspended || hovering) {
        predicted_character_state_.ground_state = physics::CharacterGroundState::kAirborne;
    }
    predicted_hovering_ = stepped && hovering;
    if (!stepped) {
        spdlog::error("client CharacterVirtual prediction step failed: {}", error);
        return false;
    }
    if (tick_loop_.fixed_delta_seconds() > 0.0f) {
        predicted_local_motion_velocity_ =
            (predicted_character_state_.position - position_before_step) /
            tick_loop_.fixed_delta_seconds();
    }
    // The slide counts down by what the step made good; off the ground it
    // falls on as a knockback, as player_movement.cc arms it. After the
    // landing release below has read this tick's impulse_locked, which the
    // authority's release also runs ahead of this.
    bool slip_left_ground = false;
    if (has_predicted_slip_ && predicted_slip_.locked) {
        const glm::vec3 moved =
            predicted_character_state_.position - position_before_step;
        slip_left_ground =
            movement_solver::slip_after_step(
                predicted_slip_,
                glm::length(glm::vec3{moved.x, 0.0f, moved.z}),
                predicted_character_state_.ground_state ==
                    physics::CharacterGroundState::kGrounded,
                tick_loop_.fixed_delta_seconds(),
                prediction_tick) == movement_solver::SlipStepEnd::kLeftGround;
    }
    // Same rule as the authority: the landing release cannot fire on the tick
    // the impulse armed, or a flat knockback on a grounded actor releases
    // before it has held anything off.
    // And the same knockdown: a landing the player is authored to stay down
    // after turns the lockout into its recovery rather than ending it.
    if (impulse_locked && !predicted_impulse_lockout_recovering_ &&
        prediction_tick > predicted_impulse_lockout_armed_tick_ &&
        predicted_character_state_.ground_state ==
            physics::CharacterGroundState::kGrounded) {
        // Its own jump lands on its feet.
        const std::uint32_t recovery_ticks =
            jumping ? 0u : local_knockdown_recovery_ticks();
        if (recovery_ticks > 0u) {
            predicted_impulse_lockout_recovering_ = true;
            predicted_impulse_lockout_until_tick_ = prediction_tick + recovery_ticks;
        } else {
            predicted_impulse_lockout_until_tick_ = 0u;
        }
    }
    if (slip_left_ground) {
        predicted_jump_flight_ = WeaponJump{};
        predicted_impulse_lockout_armed_tick_ = prediction_tick;
        predicted_impulse_lockout_until_tick_ =
            prediction_tick + KERNEL_MAX_IMPULSE_LOCKOUT_TICKS;
        predicted_impulse_lockout_recovering_ = false;
        predicted_impulse_is_knockback_ = false;
    }
    predicted_character_tick_ = prediction_tick;
    predicted_local_entity_.position = predicted_character_state_.position;
    predicted_local_entity_.rotation = predicted_character_state_.rotation;
    predicted_local_entity_.velocity = predicted_character_state_.velocity;
    predicted_local_state_time_us_ = client_local_time_us_;
    return true;
}

void KernelEngine::fail_client_prediction(std::string_view diagnostic) {
    if (prediction_failed_) {
        return;
    }
    spdlog::error("client prediction session failure: {}", diagnostic);
    push_event(KernelEventType_Error, local_player_net_id_, kServerPeerId, 31);
    clear_client_session();
    prediction_failed_ = true;
}

std::uint32_t KernelEngine::building_ui_id(std::uint32_t entity_template_id) const {
    const KernelEntityTemplateDefinition* building =
        find_entity_template(entity_templates_, entity_template_id);
    if (building == nullptr) {
        return 0u;
    }
    const KernelActionTriggerDefinition& activated = building->activated_trigger;
    const std::uint32_t count = std::min<std::uint32_t>(
        activated.action_count, KERNEL_MAX_ACTION_GRAPH_ACTIONS);
    for (std::uint32_t index = 0; index < count; ++index) {
        if (activated.actions[index].action_type ==
            KernelEntityTriggerActionType_OpenUi) {
            return activated.actions[index].ui_id;
        }
    }
    return 0u;
}

bool KernelEngine::local_shelter_state(KernelLocalShelterState* out_state) const {
    if (out_state == nullptr ||
        out_state->struct_size < sizeof(KernelLocalShelterState) ||
        local_player_net_id_ == 0u) {
        return false;
    }
    KernelLocalShelterState state{};
    state.struct_size = sizeof(state);
    std::uint32_t building_template_id = 0u;
    if (is_server_mode(config_.mode)) {
        const std::optional<entt::entity> actor =
            world_.find_entity(local_player_net_id_);
        const Sheltered* sheltered = actor.has_value()
            ? world_.registry().try_get<Sheltered>(*actor)
            : nullptr;
        state.shelter_net_id = sheltered == nullptr ? 0u : sheltered->shelter_net_id;
        state.authoritative_tick = tick_loop_.current_tick();
        if (const std::optional<entt::entity> building =
                world_.find_entity(state.shelter_net_id);
            building.has_value() &&
            world_.registry().all_of<EntityTemplateRef>(*building)) {
            building_template_id = world_.registry()
                .get<EntityTemplateRef>(*building)
                .entity_template_id;
        }
    } else {
        if (!has_authoritative_local_entity_) {
            return false;
        }
        state.shelter_net_id = predicted_shelter_net_id_;
        state.authoritative_tick = predicted_shelter_tick_;
        const auto building = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&state](const ClientReplicatedEntity& entity) {
                return entity.net_id == state.shelter_net_id;
            });
        if (state.shelter_net_id != 0u &&
            building != client_replicated_entities_.end()) {
            building_template_id = building->entity_template_id;
        }
    }
    state.ui_id = state.shelter_net_id == 0u ? 0u : building_ui_id(building_template_id);
    *out_state = state;
    return true;
}

bool KernelEngine::local_weapon_state(KernelLocalWeaponState* out_state) const {
    if (out_state == nullptr ||
        out_state->struct_size < sizeof(KernelLocalWeaponState) ||
        local_player_net_id_ == 0u) {
        return false;
    }
    const std::optional<entt::entity> actor = world_.find_entity(local_player_net_id_);
    const WeaponState* weapon =
        actor.has_value() && world_.registry().all_of<WeaponState>(*actor)
            ? &world_.registry().get<WeaponState>(*actor)
            : nullptr;

    KernelLocalWeaponState state{};
    state.struct_size = sizeof(state);
    if (is_server_mode(config_.mode)) {
        // A server's world is the authority, so there is nothing predicted to
        // take off it.
        if (weapon == nullptr ||
            weapon->active_weapon_slot >= weapon->weapon_slot_count ||
            weapon->active_weapon_slot >= kWeaponSlotCount) {
            return false;
        }
        const std::uint8_t slot = weapon->active_weapon_slot;
        state.authoritative_tick = tick_loop_.current_tick();
        state.weapon_id = weapon->weapon_ids[slot];
        state.active_weapon_slot = slot;
        state.flags = KERNEL_LOCAL_WEAPON_STATE_FLAG_WEAPON_ID_VALID |
            (weapon->is_reloading ? KERNEL_LOCAL_WEAPON_STATE_FLAG_RELOADING : 0u);
        state.authoritative_ammo = weapon->ammo[slot];
        state.ammo = state.authoritative_ammo;
        *out_state = state;
        return true;
    }

    if (!authoritative_local_weapon_.valid) {
        return false;
    }
    const std::uint8_t slot = authoritative_local_weapon_.active_weapon_slot;
    // The snapshot names a slot, not a weapon. The client's own combat state,
    // spawned from the same template the server used, is what turns one into
    // the other; without it every spend counts, since there is nothing to tell
    // them apart by.
    const bool loadout_known = weapon != nullptr &&
        slot < weapon->weapon_slot_count && slot < kWeaponSlotCount;
    // A pure client has no loadout of its own; the snapshot names the weapon
    // in hand (schema 28), which is also right after a pickup or a swap.
    const bool held_known =
        authoritative_local_weapon_.held_weapon_id != KERNEL_HELD_WEAPON_NONE;
    const bool weapon_known = held_known || loadout_known;
    const std::uint32_t weapon_id = held_known
        ? authoritative_local_weapon_.held_weapon_id
        : loadout_known ? weapon->weapon_ids[slot] : 0u;
    std::uint32_t spent = 0u;
    for (const PredictedAmmoSpend& spend : predicted_ammo_spends_) {
        if (!weapon_known || spend.weapon_id == weapon_id) {
            spent += spend.cost;
        }
    }
    state.authoritative_tick = authoritative_local_weapon_.server_tick;
    state.weapon_id = weapon_id;
    state.active_weapon_slot = slot;
    state.flags =
        (weapon_known ? KERNEL_LOCAL_WEAPON_STATE_FLAG_WEAPON_ID_VALID : 0u) |
        ((authoritative_local_weapon_.flags &
          kSnapshotWeaponStateFlagReloading) != 0u
             ? KERNEL_LOCAL_WEAPON_STATE_FLAG_RELOADING
             : 0u);
    state.authoritative_ammo = authoritative_local_weapon_.ammo;
    state.ammo = spent >= authoritative_local_weapon_.ammo
        ? 0u
        : static_cast<std::uint16_t>(authoritative_local_weapon_.ammo - spent);
    *out_state = state;
    return true;
}

void KernelEngine::apply_authoritative_local_weapon(const WorldSnapshot& snapshot) {
    if (local_player_net_id_ == 0u) {
        return;
    }
    const EntitySnapshot* own = find_snapshot_entity(snapshot, local_player_net_id_);
    if (own == nullptr) {
        return;
    }
    if (!own->has_owner_weapon_state) {
        // The server leaves the block off when the active slot names no
        // weapon -- the player is unarmed. Keeping the last one would report
        // a weapon, and its rounds, the player no longer has.
        authoritative_local_weapon_ = AuthoritativeLocalWeapon{};
        predicted_ammo_spends_.clear();
        return;
    }
    authoritative_local_weapon_ = AuthoritativeLocalWeapon{
        true,
        snapshot.header.server_tick,
        own->active_weapon_slot,
        own->weapon_state_flags,
        own->active_weapon_ammo,
        own->has_held_weapon ? own->held_weapon_id
                             : static_cast<std::uint8_t>(KERNEL_HELD_WEAPON_NONE),
    };
    // Everything up to last_processed_input_seq is already inside the magazine
    // the server just reported, so charging it again would count it twice.
    const std::uint32_t acknowledged = snapshot.header.last_processed_input_seq;
    predicted_ammo_spends_.erase(
        std::remove_if(
            predicted_ammo_spends_.begin(),
            predicted_ammo_spends_.end(),
            [acknowledged](const PredictedAmmoSpend& spend) {
                return spend.input_seq <= acknowledged;
            }),
        predicted_ammo_spends_.end());
}

void KernelEngine::record_predicted_ammo_spend(
    std::uint32_t input_seq,
    std::uint32_t action_instance_id,
    std::uint8_t weapon_id,
    std::uint16_t cost) {
    if (cost == 0u) {
        return;
    }
    if (predicted_ammo_spends_.size() >= kMaxPredictedAmmoSpends) {
        predicted_ammo_spends_.erase(predicted_ammo_spends_.begin());
    }
    predicted_ammo_spends_.push_back(PredictedAmmoSpend{
        input_seq,
        action_instance_id,
        weapon_id,
        cost,
    });
}

void KernelEngine::drop_predicted_ammo_spends(
    std::uint32_t action_instance_id,
    std::uint32_t keep_count) {
    // Spends are appended in input order, so the first keep_count of an action
    // are its earliest commits -- the ones a confirmed count refers to.
    std::uint32_t kept = 0u;
    auto write = predicted_ammo_spends_.begin();
    for (auto read = predicted_ammo_spends_.begin();
         read != predicted_ammo_spends_.end();
         ++read) {
        if (read->action_instance_id == action_instance_id) {
            if (kept >= keep_count) {
                continue;
            }
            ++kept;
        }
        *write++ = *read;
    }
    predicted_ammo_spends_.erase(write, predicted_ammo_spends_.end());
}

// The replay below restarts from the authority's velocity, so it has to
// restart from the authority's lockout too: a knockback the client did not
// predict -- an enemy's swing -- would otherwise be replayed as input-driven
// movement, stopped dead by the replay and dragged forward again by the next
// snapshot for as long as the actor is in the air.
//
// A lockout the client armed itself after the snapshot's tick is its own
// impulse the authority has not simulated yet, and is left standing. One armed
// at or before that tick the authority has seen, so the snapshot's word on it
// is final: absent means it already ended.
// The local player's authored knockdown recovery, read from the template the
// server said it is -- the same template the authority applied.
std::uint32_t KernelEngine::local_knockdown_recovery_ticks() const {
    const auto replicated = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [this](const ClientReplicatedEntity& entity) {
            return entity.net_id == local_player_net_id_;
        });
    if (replicated == client_replicated_entities_.end() ||
        replicated->actor_template_id == 0u) {
        return 0u;
    }
    const auto authored = std::find_if(
        entity_templates_.begin(),
        entity_templates_.end(),
        [&replicated](const KernelEntityTemplateDefinition& candidate) {
            return candidate.actor_template_id == replicated->actor_template_id;
        });
    return authored == entity_templates_.end()
        ? 0u
        : authored->knockdown_recovery_ticks;
}

// The prediction's twin of apply_move_jumps (move_jump.cc), on the magazine and
// refill the last owner snapshot gave it. Its own copies throughout: a listen
// host's world holds the authority's.
void KernelEngine::predict_move_jump(
    const KernelPlayerInput& input,
    std::uint32_t prediction_tick,
    bool jump_pressed) {
    const bool held_up = prediction_tick < predicted_suspension_until_tick_ ||
        prediction_tick < predicted_hover_until_tick_;
    if (held_up && predicted_jump_flight_.enabled) {
        predicted_jump_flight_ = WeaponJump{};
        predicted_impulse_lockout_until_tick_ = 0u;
    }
    const WeaponMechanicsDefinition* weapon =
        predicted_has_jump_weapon_ &&
            catalog_weapons_.configured[predicted_jump_weapon_id_]
        ? &catalog_weapons_.definitions[predicted_jump_weapon_id_]
        : nullptr;
    if (weapon == nullptr || !weapon->jump.enabled) {
        return;
    }
    const WeaponJump& jump = weapon->jump;
    if (predicted_jump_refill_tick_ != 0u &&
        static_cast<std::int32_t>(prediction_tick - predicted_jump_refill_tick_) >= 0 &&
        predicted_jump_reserve_ > 0u) {
        if (predicted_jump_ammo_ < weapon->magazine_size) {
            predicted_jump_ammo_ = weapon->magazine_size;
            --predicted_jump_reserve_;
        }
        predicted_jump_refill_tick_ = 0u;
    }
    if (!jump_pressed || predicted_jump_ammo_ < jump.ammo_cost ||
        (predicted_jump_next_tick_ != 0u &&
         static_cast<std::int32_t>(prediction_tick - predicted_jump_next_tick_) < 0) ||
        (!predicted_jump_flight_.enabled &&
         prediction_tick < predicted_impulse_lockout_until_tick_) ||
        held_up || predicted_local_dead_ || predicted_local_downed_ ||
        predicted_local_staggered_ || predicted_shelter_net_id_ != 0u ||
        (has_predicted_slip_ && predicted_slip_.locked)) {
        return;
    }
    predicted_jump_ammo_ =
        static_cast<std::uint16_t>(predicted_jump_ammo_ - jump.ammo_cost);
    predicted_jump_next_tick_ = prediction_tick + jump.interval_ticks;
    predicted_jump_refill_tick_ = prediction_tick + jump.reload_ticks;
    predicted_character_state_.velocity = jump_take_off_velocity(
        jump, predicted_character_state_.velocity, input);
    predicted_character_state_.ground_state =
        physics::CharacterGroundState::kAirborne;
    predicted_character_state_.ground_normal = glm::vec3{0.0f, 1.0f, 0.0f};
    predicted_character_state_.supporting_identity = {};
    predicted_impulse_lockout_armed_tick_ = prediction_tick;
    predicted_impulse_lockout_until_tick_ = jump_until_tick(prediction_tick);
    predicted_impulse_lockout_recovering_ = false;
    predicted_impulse_is_knockback_ = false;
    predicted_jump_flight_ = jump;
}

// The jump weapon as the authority had it at the snapshot's tick; the pending
// inputs spend and refill it forward from there.
void KernelEngine::adopt_authoritative_jump(const EntitySnapshot& authoritative) {
    predicted_has_jump_weapon_ = authoritative.has_jump_weapon;
    predicted_jump_weapon_id_ = authoritative.jump_weapon_id;
    predicted_jump_ammo_ = authoritative.jump_ammo;
    predicted_jump_reserve_ = authoritative.jump_reserve_magazines;
    predicted_jump_refill_tick_ = authoritative.jump_refill_tick;
    predicted_jump_next_tick_ = authoritative.jump_next_tick;
    predicted_local_staggered_ =
        (authoritative.flags & kVisualFlagStaggered) != 0u;
}

void KernelEngine::clear_predicted_jump() {
    predicted_has_jump_weapon_ = false;
    predicted_jump_flight_ = WeaponJump{};
    predicted_jump_held_ = false;
    predicted_local_staggered_ = false;
    latched_client_buttons_ = 0u;
}

void KernelEngine::adopt_authoritative_impulse_lockout(
    const EntitySnapshot& authoritative,
    std::uint32_t snapshot_tick) {
    // A jump of the prediction's own is never kept over the snapshot: if the
    // authority has not taken it yet its input is still pending, and the
    // replay takes it again on its own tick. Kept, it would hold the steps
    // before that tick too.
    if (predicted_jump_flight_.enabled) {
        predicted_jump_flight_ = WeaponJump{};
        predicted_impulse_lockout_until_tick_ = 0u;
        predicted_impulse_lockout_armed_tick_ = 0u;
        predicted_impulse_lockout_recovering_ = false;
    }
    if (authoritative.has_impulse_lockout) {
        if (authoritative.impulse_lockout_armed_tick >=
                predicted_impulse_lockout_armed_tick_ ||
            predicted_impulse_lockout_until_tick_ <= snapshot_tick) {
            predicted_impulse_lockout_until_tick_ =
                authoritative.impulse_lockout_until_tick;
            predicted_impulse_lockout_armed_tick_ =
                authoritative.impulse_lockout_armed_tick;
            predicted_impulse_lockout_recovering_ =
                authoritative.impulse_lockout_recovering;
            predicted_impulse_is_knockback_ =
                (authoritative.flags & kVisualFlagKnockedBack) != 0u;
            predicted_jump_flight_ =
                authoritative.in_jump &&
                    catalog_weapons_.configured[authoritative.jump_flight_weapon_id]
                ? catalog_weapons_
                      .definitions[authoritative.jump_flight_weapon_id].jump
                : WeaponJump{};
        }
        return;
    }
    if (predicted_impulse_lockout_armed_tick_ <= snapshot_tick) {
        predicted_impulse_lockout_until_tick_ = 0u;
        predicted_impulse_lockout_armed_tick_ = 0u;
        predicted_impulse_lockout_recovering_ = false;
        predicted_impulse_is_knockback_ = false;
    }
}

// Whatever the owner snapshot says, outright: a suspension starts and ends on
// the authority alone, so the snapshot is never stale against a prediction of
// one -- only against the drop the prediction arms when it ends, and that is
// the impulse lockout's to reconcile.
void KernelEngine::adopt_authoritative_suspension(const EntitySnapshot& authoritative) {
    predicted_suspension_velocity_ =
        authoritative.has_suspension ? authoritative.suspension_velocity : glm::vec3{0.0f};
    predicted_suspension_until_tick_ =
        authoritative.has_suspension ? authoritative.suspension_until_tick : 0u;
}

// Outright, as the suspension is: a hover starts and ends on the authority
// alone.
void KernelEngine::adopt_authoritative_hover(const EntitySnapshot& authoritative) {
    predicted_hover_height_meters_ =
        authoritative.has_hover ? authoritative.hover_height_meters : 0.0f;
    predicted_hover_vertical_speed_ =
        authoritative.has_hover ? authoritative.hover_vertical_speed : 0.0f;
    predicted_hover_until_tick_ =
        authoritative.has_hover ? authoritative.hover_until_tick : 0u;
    predicted_local_dead_ = (authoritative.flags & kVisualFlagDead) != 0u;
    predicted_local_downed_ = (authoritative.flags & kVisualFlagDowned) != 0u;
}

// The stamina as the authority had it at the snapshot's tick; the pending
// inputs replay it forward from there.
void KernelEngine::adopt_authoritative_stamina(const EntitySnapshot& authoritative) {
    if (!has_predicted_stamina_ || !authoritative.has_stamina) {
        return;
    }
    predicted_stamina_.value =
        std::min(authoritative.stamina, predicted_stamina_.max);
    predicted_stamina_.exhausted = authoritative.stamina_exhausted;
}

// The slip as the authority had it at the snapshot's tick.
void KernelEngine::adopt_authoritative_slip(const EntitySnapshot& authoritative) {
    has_predicted_slip_ = authoritative.has_slip;
    predicted_slip_ = SlipState{};
    if (!authoritative.has_slip) {
        return;
    }
    predicted_slip_.meter_meters = authoritative.slip_meter_meters;
    predicted_slip_.locked = authoritative.slip_locked;
    predicted_slip_.velocity = authoritative.slip_velocity;
    predicted_slip_.remaining_meters = authoritative.slip_remaining_meters;
    predicted_slip_.until_tick = authoritative.slip_until_tick;
    predicted_slip_.recover_until_tick = authoritative.slip_recover_until_tick;
    predicted_slip_.recover_ticks = authoritative.slip_recover_ticks;
    predicted_slip_.slide_start_tick = authoritative.slip_slide_start_tick;
    predicted_slip_.slide_ticks = authoritative.slip_slide_ticks;
    predicted_slip_.immune_ticks = authoritative.slip_immune_ticks;
    predicted_slip_.immune_until_tick = authoritative.slip_immune_until_tick;
    predicted_slip_.phase = static_cast<SlipPhase>(authoritative.slip_phase);
}

void KernelEngine::reconcile_local_prediction(const WorldSnapshot& snapshot) {
    if (local_player_net_id_ == 0) {
        return;
    }

    const EntitySnapshot* authoritative =
        find_snapshot_entity(snapshot, local_player_net_id_);
    if (authoritative == nullptr) {
        return;
    }
    if (session_rules_.actor_blocking_mode ==
        KernelActorBlockingMode_Predicted) {
        for (const EntitySnapshot& entity : snapshot.entities) {
            if (entity.type == EntityType::kActor &&
                !client_snapshot_entity_is_tombstoned(
                    entity.net_id,
                    snapshot.header.server_tick) &&
                !snapshot_entity_has_required_metadata(entity)) {
                return;
            }
        }
    }

    pending_prediction_inputs_.erase(
        std::remove_if(
            pending_prediction_inputs_.begin(),
            pending_prediction_inputs_.end(),
            [&snapshot](const PendingPredictionInput& pending) {
                return pending.input.input_seq <=
                    snapshot.header.last_processed_input_seq;
            }),
        pending_prediction_inputs_.end());
    std::sort(
        pending_prediction_inputs_.begin(),
        pending_prediction_inputs_.end(),
        [](const PendingPredictionInput& lhs,
           const PendingPredictionInput& rhs) {
            return lhs.prediction_tick != rhs.prediction_tick
                ? lhs.prediction_tick < rhs.prediction_tick
                : lhs.input.input_seq < rhs.input.input_seq;
        });

    if (!has_local_presentation_position_ && has_predicted_local_entity_) {
        local_presentation_position_ =
            predicted_local_simulation_position(client_local_time_us_);
        local_presentation_velocity_ = predicted_local_motion_velocity_;
        has_local_presentation_position_ = true;
    }
    predicted_local_entity_ = *authoritative;
    predicted_local_motion_velocity_ = authoritative->velocity;
    predicted_local_state_time_us_ = client_local_time_us_;
    has_predicted_local_entity_ = true;
    has_authoritative_local_entity_ = true;
    // Before the replay below: it steps the pending inputs under whichever mask
    // the authority now says, inside the building or out.
    predicted_shelter_net_id_ = authoritative->shelter_net_id;
    predicted_shelter_tick_ = snapshot.header.server_tick;
    if (prediction_physics_world_ != nullptr) {
        if (!authoritative->has_authoritative_movement_state) {
            fail_client_prediction(
                "owner snapshot is missing authoritative movement state");
            return;
        }
        predicted_character_state_.position = authoritative->position;
        predicted_character_state_.rotation = authoritative->rotation;
        predicted_character_state_.velocity = authoritative->velocity;
        predicted_character_state_.ground_state =
            static_cast<physics::CharacterGroundState>(
                authoritative->ground_state);
        predicted_character_state_.ground_normal =
            authoritative->ground_normal;
        predicted_character_state_.supporting_identity.entity_net_id =
            authoritative->supporting_entity_net_id;
        predicted_character_state_.supporting_identity.collider_id =
            authoritative->supporting_collider_id;
        predicted_character_tick_ = snapshot.header.server_tick;
        adopt_authoritative_impulse_lockout(
            *authoritative, snapshot.header.server_tick);
        adopt_authoritative_suspension(*authoritative);
        adopt_authoritative_hover(*authoritative);
        adopt_authoritative_stamina(*authoritative);
        adopt_authoritative_slip(*authoritative);
        adopt_authoritative_jump(*authoritative);
        movement_solver::CharacterMovementConfig movement_config{};
        std::string error;
        if (!build_local_character_movement_config(&movement_config)) {
            return;
        }
        if (!movement_solver::reset_character(
                *prediction_physics_world_, movement_config, &error)) {
            fail_client_prediction(
                error.empty() ? "CharacterVirtual reset failed" : error);
            return;
        }
    } else if (session_rules_.actor_blocking_mode ==
               KernelActorBlockingMode_Predicted) {
        fail_client_prediction("prediction PhysicsWorld is unavailable");
        return;
    }
    predicted_action_buttons_ = 0u;
    predicted_action_next_commit_tick_ = 0u;
    if (const RuntimeActionTemplate* action_template =
            catalog_runtime_.find_action_template(
                authoritative->action_template_id)) {
        predicted_action_next_commit_tick_ =
            authoritative->action_start_tick +
            action_template->commit_offset_ticks +
            authoritative->action_commit_count *
                action_template->commit_interval_ticks;
        // A recovery the authority is in but this client never predicted, or
        // dropped with a correction, has no end here. Without one the next
        // predicted tick ends it at once and the next snapshot brings it
        // back, so the drawn phase flips every tick until it is over. The
        // result that ended the action says when it began; failing that, this
        // snapshot is the first word of it.
        if (authoritative->action_phase == KernelActionPhase_Recovery &&
            (predicted_action_recovery_end_tick_ == 0u ||
             predicted_action_recovery_instance_id_ !=
                 authoritative->action_instance_id)) {
            const auto applied = applied_local_action_results_.find(
                authoritative->action_instance_id);
            const std::uint32_t began =
                applied != applied_local_action_results_.end() &&
                        applied->second.authoritative_tick != 0u
                    ? applied->second.authoritative_tick
                    : snapshot.header.server_tick;
            predicted_action_recovery_end_tick_ = std::max(
                began + action_template->recovery_ticks,
                snapshot.header.server_tick + 1u);
            predicted_action_recovery_instance_id_ =
                authoritative->action_instance_id;
        }
    }
    for (const PendingPredictionInput& pending : pending_prediction_inputs_) {
        if (!step_local_character_prediction(
                pending.input, pending.prediction_tick, pending.jump_pressed)) {
            fail_client_prediction(
                "CharacterVirtual reset/replay step failed");
            return;
        }
        predict_local_action(pending.input);
    }

    for (auto outstanding = outstanding_predicted_actions_.begin();
         outstanding != outstanding_predicted_actions_.end();) {
        const auto applied = applied_local_action_results_.find(outstanding->first);
        if (applied == applied_local_action_results_.end() ||
            snapshot.header.server_tick < applied->second.authoritative_tick ||
            authoritative->action_instance_id == outstanding->first) {
            ++outstanding;
            continue;
        }
        if (outstanding->second.terminal_correction ||
            outstanding->second.confirmed_commit_count >=
                applied->second.confirmed_commit_count) {
            outstanding = outstanding_predicted_actions_.erase(outstanding);
        } else {
            ++outstanding;
        }
    }

    predicted_local_state_time_us_ = client_local_time_us_;
}

void KernelEngine::reconcile_predicted_projectiles(const WorldSnapshot& snapshot) {
    const auto cost_start = std::chrono::steady_clock::now();
    bool corrected_projectile = false;
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const std::uint32_t local_tick =
        local_prediction_server_tick(snapshot.header.server_tick);
    const std::uint32_t fast_forward_ticks =
        local_tick > snapshot.header.server_tick
            ? local_tick - snapshot.header.server_tick
            : 0;
    const std::uint32_t max_homing_visual_ticks =
        fixed_delta_seconds > 0.0f
            ? static_cast<std::uint32_t>(
                  kMaxHomingVisualExtrapolationSeconds / fixed_delta_seconds)
            : 0u;
    const std::uint32_t snapshot_age_ticks = fast_forward_ticks;
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (entity.type != EntityType::kProjectile) {
            continue;
        }
        if (entity.action_instance_id == 0) {
            continue;
        }
        // The projectile already named this net id, or else the action's one
        // unnamed prediction. A snapshot names no commit or pellet, so when
        // an action has several unnamed it waits for their spawns instead of
        // pulling one of them onto another shot's path.
        PredictedProjectile* predicted =
            find_predicted_projectile_by_net_id(entity.net_id);
        if (predicted == nullptr) {
            predicted = find_sole_unspawned_prediction(
                entity.owner_peer, entity.action_instance_id);
        }
        if (predicted == nullptr) {
            continue;
        }
        const std::uint32_t authoritative_age_ticks =
            predicted->motion_model == ProjectileMotionModel::kHoming
                ? std::min(snapshot_age_ticks, max_homing_visual_ticks)
                : snapshot_age_ticks;
        const float authoritative_age_duration =
            static_cast<float>(authoritative_age_ticks) * fixed_delta_seconds;
        const glm::vec3 previous_render_position =
            predicted->position + predicted->correction_offset;
        const glm::vec3 authoritative_now = projectile_position_at(
            entity.position,
            entity.velocity,
            predicted->motion_model,
            predicted->gravity,
            authoritative_age_duration);
        const glm::vec3 authoritative_velocity_now = projectile_velocity_at(
            entity.velocity,
            predicted->motion_model,
            predicted->gravity,
            authoritative_age_duration);
        predicted->net_id = entity.net_id;
        predicted->position = authoritative_now;
        predicted->rotation = entity.rotation;
        predicted->velocity = authoritative_velocity_now;
        predicted->spawn_position = entity.position;
        predicted->initial_velocity = entity.velocity;
        predicted->age_ticks = authoritative_age_ticks;
        predicted->spawn_tick = entity.spawn_tick;
        // The authority fires and simulates a projectile in the same tick, so
        // it is one tick old on its spawn tick. Real ticks even for homing,
        // whose drawn flight is capped: the lifetime ends when it ends.
        if (entity.spawn_tick != 0u && local_tick >= entity.spawn_tick) {
            predicted->lifetime_elapsed_ticks =
                local_tick - entity.spawn_tick + 1u;
        }
        if (predicted->projectile_template_id == 0u ||
            predicted->collider_template_id == 0u) {
            const auto replicated = std::find_if(
                client_replicated_entities_.begin(),
                client_replicated_entities_.end(),
                [&entity](const ClientReplicatedEntity& replicated_entity) {
                    return replicated_entity.net_id == entity.net_id;
                });
            if (replicated != client_replicated_entities_.end()) {
                predicted->projectile_template_id =
                    replicated->projectile_template_id;
                predicted->collider_template_id = replicated->collider_template_id;
            }
        }
        predicted->bound = true;
        const glm::vec3 correction = previous_render_position - authoritative_now;
        predicted->correction_offset =
            glm::length(correction) > kPredictionCorrectionSnapDistanceMeters
                ? glm::vec3{0.0f, 0.0f, 0.0f}
                : correction;
        entity_ids_by_net_id_[entity.net_id] = predicted->entity_id;
        corrected_projectile = true;
    }

    if (corrected_projectile) {
        benchmark_stats_.hybrid_correction_cost_us +=
            std::max<std::uint64_t>(1, elapsed_cost_us(cost_start));
    }
}

void KernelEngine::predict_local_input(const KernelPlayerInput& input) {
    // Once per input, here and not in the step: a replay steps the same input
    // again, and it is the same press.
    const bool jump_held = (input.buttons & InputButton_MoveJump) != 0u;
    const bool jump_pressed = jump_held && !predicted_jump_held_;
    predicted_jump_held_ = jump_held;
    if (local_player_net_id_ == 0 || prediction_failed_) {
        return;
    }
    if (session_rules_.actor_blocking_mode ==
            KernelActorBlockingMode_Predicted &&
        has_client_snapshot_) {
        for (const EntitySnapshot& entity : latest_client_snapshot_.entities) {
            if (entity.type == EntityType::kActor &&
                !client_snapshot_entity_is_tombstoned(
                    entity.net_id,
                    latest_client_snapshot_.header.server_tick) &&
                !snapshot_entity_has_required_metadata(entity)) {
                return;
            }
        }
    }

    if (!has_predicted_local_entity_) {
        const EntitySnapshot* latest =
            find_snapshot_entity(latest_client_snapshot_, local_player_net_id_);
        if (latest == nullptr) {
            predicted_local_entity_.net_id = local_player_net_id_;
            predicted_local_entity_.type = EntityType::kActor;
            predicted_local_entity_.actor_type = ActorType::kPlayer;
        } else {
            predicted_local_entity_ = *latest;
        }
        has_predicted_local_entity_ = true;
        predicted_local_state_time_us_ = client_local_time_us_;
        predicted_character_state_.position = predicted_local_entity_.position;
        predicted_character_state_.rotation = predicted_local_entity_.rotation;
        predicted_character_state_.velocity = predicted_local_entity_.velocity;
        predicted_local_motion_velocity_ = predicted_local_entity_.velocity;
        if (predicted_local_entity_.has_authoritative_movement_state) {
            predicted_character_state_.ground_state =
                static_cast<physics::CharacterGroundState>(
                    predicted_local_entity_.ground_state);
            predicted_character_state_.ground_normal =
                predicted_local_entity_.ground_normal;
        }
    }

    std::uint32_t prediction_tick = local_prediction_server_tick(
        has_client_snapshot_ ? latest_client_snapshot_.header.server_tick : 0u);
    if (prediction_tick <= predicted_character_tick_) {
        prediction_tick = predicted_character_tick_ + 1u;
    }
    if (prediction_physics_world_ != nullptr) {
        movement_solver::CharacterMovementConfig movement_config{};
        if (!build_local_character_movement_config(&movement_config)) {
            return;
        }
    }
    if (!step_local_character_prediction(input, prediction_tick, jump_pressed)) {
        if (session_rules_.actor_blocking_mode ==
                KernelActorBlockingMode_Predicted ||
            prediction_physics_world_ != nullptr) {
            fail_client_prediction("immediate CharacterVirtual step failed");
        }
        return;
    }
    pending_prediction_inputs_.push_back(
        PendingPredictionInput{input, prediction_tick, jump_pressed});
}

bool KernelEngine::predict_local_action(const KernelPlayerInput& input) {
    if (!has_predicted_local_entity_) {
        return false;
    }
    const auto actor = world_.find_entity(local_player_net_id_);
    if (!actor.has_value() ||
        !world_.registry().all_of<WeaponState>(*actor)) {
        return false;
    }
    const WeaponState& weapon_state =
        world_.registry().get<WeaponState>(*actor);
    predicted_local_entity_.aim_direction = input_aim_to_world(input);
    predicted_local_entity_.flags &=
        ~(kVisualFlagAiming | kVisualFlagFiring | kVisualFlagReloading);
    if ((input.buttons & InputButton_Aim) != 0u) {
        predicted_local_entity_.flags |= kVisualFlagAiming;
    }

    const std::uint32_t current_tick = tick_loop_.current_tick();
    if (predicted_local_entity_.action_phase == KernelActionPhase_Recovery &&
        current_tick >= predicted_action_recovery_end_tick_) {
        predicted_local_entity_.action_template_id = 0u;
        predicted_local_entity_.action_instance_id = 0u;
        predicted_local_entity_.action_phase = KernelActionPhase_None;
        predicted_local_entity_.action_start_tick = 0u;
        predicted_local_entity_.action_commit_count = 0u;
        predicted_action_next_commit_tick_ = 0u;
        predicted_action_binding_id_ = 0u;
    }

    if (predicted_local_entity_.action_phase == KernelActionPhase_None) {
        if (input.action_intent.action_instance_id == 0u) {
            return false;
        }
        const WeaponMechanicsDefinition* weapon =
            entity_weapon_mechanics(world_, local_player_net_id_, input.selected_weapon);
        if (weapon == nullptr) {
            return false;
        }
        const std::uint32_t action_template_id =
            input.action_intent.binding_id == KernelActionBinding_PrimaryFire
                ? weapon->fire_action_template_id
                : input.action_intent.binding_id == KernelActionBinding_Reload
                    ? weapon->reload_action_template_id
                    : 0u;
        const RuntimeActionTemplate* action_template =
            catalog_runtime_.find_action_template(action_template_id);
        if (action_template == nullptr) {
            return false;
        }
        const std::size_t selected_slot =
            find_weapon_slot(weapon_state, input.selected_weapon);
        if (input.action_intent.binding_id ==
                KernelActionBinding_PrimaryFire &&
            (selected_slot >=
                 predicted_next_primary_commit_tick_.size() ||
             projected_primary_commit_is_blocked(
                 current_tick,
                 action_template->commit_offset_ticks,
                 predicted_next_primary_commit_tick_[
                     selected_slot]))) {
            return false;
        }
        predicted_local_entity_.action_template_id =
            action_template->action_template_id;
        predicted_local_entity_.action_instance_id =
            input.action_intent.action_instance_id;
        predicted_action_binding_id_ = input.action_intent.binding_id;
        predicted_action_weapon_id_ = input.selected_weapon;
        predicted_local_entity_.action_phase =
            action_template->commit_offset_ticks == 0u
                ? KernelActionPhase_Active
                : KernelActionPhase_Windup;
        predicted_local_entity_.action_start_tick = current_tick;
        predicted_action_next_commit_tick_ =
            current_tick + action_template->commit_offset_ticks;
        predicted_local_entity_.action_commit_count = 0u;
    }

    const RuntimeActionTemplate* action_template =
        catalog_runtime_.find_action_template(
            predicted_local_entity_.action_template_id);
    if (action_template == nullptr) {
        return false;
    }

    // A charge casts on release, and only once charged (action_system.cc,
    // D21): held past full it waits, let go early it ends at no cost. Without
    // this the prediction cast the shot the moment the charge filled, still
    // held, and drew a projectile the authority never fired.
    if (action_template->trigger_mode == KernelActionTriggerMode_Charge &&
        predicted_local_entity_.action_commit_count == 0u &&
        predicted_local_entity_.action_phase != KernelActionPhase_Recovery) {
        const bool released =
            input.action_input.action_instance_id ==
                predicted_local_entity_.action_instance_id &&
            input.action_input.held == 0u;
        if (released && current_tick < predicted_action_next_commit_tick_) {
            predicted_local_entity_.action_template_id = 0u;
            predicted_local_entity_.action_instance_id = 0u;
            predicted_local_entity_.action_phase = KernelActionPhase_None;
            predicted_local_entity_.action_start_tick = 0u;
            predicted_action_next_commit_tick_ = 0u;
            predicted_action_binding_id_ = 0u;
            return false;
        }
        if (!released) {
            predicted_local_entity_.action_phase = KernelActionPhase_Windup;
            return false;
        }
        // Released, charged: cast now, below.
    }

    bool committed = false;
    const bool cancel_on_release =
        input.action_input.action_instance_id ==
            predicted_local_entity_.action_instance_id &&
        input.action_input.held == 0u &&
        (action_template->flags &
         KernelActionTemplateFlag_CancelOnRelease) != 0u;
    if (cancel_on_release &&
        predicted_local_entity_.action_commit_count == 0u &&
        (action_template->flags &
         KernelActionTemplateFlag_CancelBeforeFirstCommit) != 0u) {
        predicted_local_entity_.action_phase = KernelActionPhase_Recovery;
        predicted_action_recovery_end_tick_ =
            current_tick + action_template->recovery_ticks;
        predicted_action_recovery_instance_id_ =
            predicted_local_entity_.action_instance_id;
    } else if (
        predicted_local_entity_.action_phase != KernelActionPhase_None &&
        predicted_local_entity_.action_phase != KernelActionPhase_Recovery &&
        current_tick >= predicted_action_next_commit_tick_) {
        predicted_local_entity_.action_phase = KernelActionPhase_Active;
        ++predicted_local_entity_.action_commit_count;
        predicted_action_next_commit_tick_ =
            current_tick + action_template->commit_interval_ticks;
        committed =
            predicted_action_binding_id_ == KernelActionBinding_PrimaryFire;
        const std::size_t committed_slot =
            find_weapon_slot(weapon_state, predicted_action_weapon_id_);
        if (committed &&
            committed_slot < predicted_next_primary_commit_tick_.size()) {
            predicted_next_primary_commit_tick_[committed_slot] =
                current_tick + action_template->commit_interval_ticks;
        }
        if ((action_template->max_commit_count != 0u &&
             predicted_local_entity_.action_commit_count >=
                 action_template->max_commit_count) ||
            cancel_on_release) {
            predicted_local_entity_.action_phase = KernelActionPhase_Recovery;
            predicted_action_recovery_end_tick_ =
                current_tick + action_template->recovery_ticks;
            predicted_action_recovery_instance_id_ =
                predicted_local_entity_.action_instance_id;
        }
    }
    if (predicted_action_binding_id_ == KernelActionBinding_PrimaryFire &&
        predicted_local_entity_.action_phase == KernelActionPhase_Active) {
        predicted_local_entity_.flags |= kVisualFlagFiring;
    }
    if (predicted_action_binding_id_ == KernelActionBinding_Reload &&
        predicted_local_entity_.action_phase != KernelActionPhase_None) {
        predicted_local_entity_.flags |= kVisualFlagReloading;
    }
    return committed;
}

void KernelEngine::predict_local_projectile(const KernelPlayerInput& input) {
    const std::uint32_t action_instance_id =
        predicted_local_entity_.action_instance_id;
    // The commit predict_local_action has just counted, from zero as the
    // authority names it. Each commit of a held fire is predicted on its own;
    // only a commit already here -- predicted, or built from its spawns --
    // is not predicted again.
    const std::uint32_t commit_count = predicted_local_entity_.action_commit_count;
    const std::uint16_t commit_index = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(
            commit_count > 0u ? commit_count - 1u : 0u, UINT16_MAX));
    if (local_client_peer_id_ == 0 || action_instance_id == 0 ||
        has_projectiles_of_commit(
            local_client_peer_id_, action_instance_id, commit_index)) {
        return;
    }
    const WeaponMechanicsDefinition* weapon =
        entity_weapon_mechanics(world_, local_player_net_id_, input.selected_weapon);
    if (weapon == nullptr || weapon->mode != WeaponFireMode::kProjectile) {
        return;
    }
    const RuntimeProjectileTemplate* projectile_template =
        catalog_runtime_.find_projectile_template(
            weapon->projectile_template_id);
    if (projectile_template == nullptr) {
        return;
    }
    const std::uint8_t sync_mode =
        to_kernel_projectile_sync_mode(projectile_template->sync_mode);
    const std::uint32_t collider_template_id =
        projectile_template->collider_template_id;
    if (sync_mode == KernelProjectileSyncMode_ServerSnapshotOnly) {
        return;
    }

    glm::vec3 player_position{0.0f, 0.0f, 0.0f};
    if (has_predicted_local_entity_) {
        player_position = predicted_local_entity_.position;
    } else if (
        const EntitySnapshot* latest =
            find_snapshot_entity(latest_client_snapshot_, local_player_net_id_)) {
        player_position = latest->position;
    }

    const glm::vec3 muzzle = projectile_launch_position(
        Transform{player_position}, weapon->muzzle_height);
    const glm::vec3 direction = input_aim_to_world(input);
    const bool ground_following = is_ground_following(*projectile_template);
    const ProjectileMotionModel motion_model = projectile_template->motion_model;
    const glm::vec3 gravity = projectile_template->gravity;
    // Every pellet of the commit, on the directions the authority fires them
    // and in its order, so each one's burst_index is the authority's.
    const std::vector<glm::vec3> burst_directions =
        projectile_burst_directions(direction, *weapon);
    for (std::size_t burst_index = 0; burst_index < burst_directions.size();
         ++burst_index) {
        const glm::vec3& pellet_direction = burst_directions[burst_index];
        glm::vec3 origin = muzzle;
        glm::vec3 velocity = pellet_direction * projectile_template->speed;
        // Launched the way the authority launches it: level, and settled onto
        // the ground under the muzzle before its first step.
        if (ground_following) {
            velocity = ground_following_launch_velocity(
                pellet_direction, projectile_template->speed);
            origin = ground_following_spawn_state(
                         prediction_physics_world_.get(),
                         area_ground_follow_config(
                             projectile_template->area_ground_follow,
                             velocity,
                             projectile_template->area_motion_collision_mask),
                         origin,
                         0u,
                         tick_loop_.fixed_delta_seconds())
                         .position;
        }
        predicted_projectiles_.push_back(PredictedProjectile{
            allocate_predicted_entity_id(),
            0,
            local_client_peer_id_,
            input.input_seq,
            action_instance_id,
            tick_loop_.current_tick(),
            0,
            origin,
            glm::quat{1.0f, 0.0f, 0.0f, 0.0f},
            velocity,
            origin,
            velocity,
            gravity,
            motion_model,
            projectile_template->lifetime_ticks,
            weapon->projectile_template_id,
            collider_template_id,
            sync_mode,
            glm::vec3{0.0f, 0.0f, 0.0f},
            false,
            false,
            0,
            projectile_template->projectile_type == ProjectileType::kStandard ||
                ground_following,
        });
        predicted_projectiles_.back().commit_index = commit_index;
        predicted_projectiles_.back().burst_index =
            static_cast<std::uint8_t>(burst_index);
    }
}

KernelPlayerInput KernelEngine::prepare_client_input(const KernelPlayerInput& input) {
    KernelPlayerInput input_to_send = input;
    if (input_to_send.client_action_time_us == 0) {
        input_to_send.client_action_time_us = client_local_action_time_us();
    }
    if ((input_to_send.action_intent.action_instance_id != 0u &&
         (input_to_send.action_intent.flags != 0u ||
          input_to_send.action_intent.reserved != 0u ||
          (input_to_send.action_intent.binding_id !=
               KernelActionBinding_PrimaryFire &&
           input_to_send.action_intent.binding_id !=
               KernelActionBinding_Reload))) ||
        (input_to_send.action_input.action_instance_id != 0u &&
         (input_to_send.action_input.flags != 0u ||
          input_to_send.action_input.reserved != 0u ||
          input_to_send.action_input.held > 1u))) {
        input_to_send.action_intent = KernelActionIntent{};
        input_to_send.action_input = KernelActionInput{};
        push_event(KernelEventType_Error, local_player_net_id_, local_client_peer_id_, 27);
    }
    return input_to_send;
}

std::uint64_t KernelEngine::client_local_action_time_us() const {
    return std::max<std::uint64_t>(1, client_local_time_us_);
}

std::uint64_t KernelEngine::current_server_time_us() const {
    return tick_time_us(tick_loop_.current_tick(), tick_loop_.fixed_delta_seconds());
}

std::uint64_t KernelEngine::convert_client_action_time_to_server_time(
    PeerId peer,
    std::uint64_t client_action_time_us,
    std::uint64_t received_server_time_us) const {
    if (client_action_time_us == 0) {
        return received_server_time_us;
    }

    const PeerSession* session = find_session(peer);
    if (session == nullptr && config_.mode == KernelMode_ListenServer &&
        local_listen_session_.peer == peer && local_listen_session_.welcomed) {
        session = &local_listen_session_;
    }
    if (session == nullptr || !session->has_clock_sync) {
        return received_server_time_us;
    }

    const auto converted =
        static_cast<std::int64_t>(client_action_time_us) + session->clock_offset_us;
    return converted <= 0 ? 0 : static_cast<std::uint64_t>(converted);
}

std::uint64_t KernelEngine::uncompensated_action_time_us(
    const QueuedInput& queued_input) const {
    if (queued_input.has_action_server_time) {
        return queued_input.action_server_time_us;
    }
    return queued_input.input.client_action_time_us == 0
               ? tick_time_us(
                     queued_input.received_server_tick,
                     tick_loop_.fixed_delta_seconds())
               : queued_input.input.client_action_time_us;
}

std::uint64_t KernelEngine::clamp_compensated_action_time_us(
    std::uint64_t action_server_time_us,
    std::uint64_t received_server_time_us) const {
    // Policy: intentionally clamp, rather than reject, action timestamps outside
    // the accepted compensation window.
    if (action_server_time_us >= received_server_time_us) {
        return received_server_time_us;
    }
    const std::uint64_t earliest_compensated_time =
        received_server_time_us > kMaxCompensationWindowUs
            ? received_server_time_us - kMaxCompensationWindowUs
            : 0;
    return std::max(action_server_time_us, earliest_compensated_time);
}

std::uint64_t KernelEngine::compensated_action_time_us(
    const QueuedInput& queued_input) const {
    const std::uint64_t received_server_time_us = tick_time_us(
        queued_input.received_server_tick,
        tick_loop_.fixed_delta_seconds());
    return clamp_compensated_action_time_us(
        uncompensated_action_time_us(queued_input),
        received_server_time_us);
}

bool KernelEngine::client_render_server_time_us(
    std::uint64_t client_render_time_us,
    std::uint64_t* out_server_time_us) const {
    if (out_server_time_us == nullptr || client_snapshot_buffer_.empty()) {
        return false;
    }
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    if (client_snapshot_buffer_.size() == 1) {
        *out_server_time_us = tick_time_us(
            client_snapshot_buffer_.back().header.server_tick,
            fixed_delta_seconds);
        return true;
    }
    const std::uint64_t oldest_time_us = tick_time_us(
        client_snapshot_buffer_.front().header.server_tick,
        fixed_delta_seconds);
    // The render clock is advanced once per render pass, before anything reads
    // it, and everything that draws the world timeline reads the same value:
    // the interpolation, the flight curves, the held-back endings and the
    // skeleton pose. It is not clamped to the newest snapshot -- running past
    // it is the point -- only kept off the far side of the oldest one.
    if (render_clock_.has) {
        *out_server_time_us = std::max(render_clock_.render_us, oldest_time_us);
        return true;
    }

    // Report the instant the snapshot interpolation will actually land on, ends
    // included: build_interpolated_snapshot_for_server_time clamps to the
    // buffer rather than extrapolating, and the skeleton pose has to be sampled
    // at the same instant the root ends up at, not the one we asked for.
    *out_server_time_us = std::clamp(
        render_target_server_time_us(client_render_time_us),
        oldest_time_us,
        tick_time_us(
            client_snapshot_buffer_.back().header.server_tick,
            fixed_delta_seconds));
    return true;
}

// Where the world timeline should be drawn: an interpolation delay behind the
// server's present as the clock-sync estimate has it, or, with no estimate yet,
// behind the newest snapshot. Needs at least one snapshot in the buffer.
std::uint64_t KernelEngine::render_target_server_time_us(
    std::uint64_t client_render_time_us) const {
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const std::uint64_t interpolation_delay_us = this->interpolation_delay_us();
    // A listen server's client half shares the server's clock outright -- both
    // advance off the same update() -- so the server's present is read off the
    // tick loop itself rather than estimated. Not off the host's render time:
    // the tick loop drops whatever a long frame owes past max_ticks_per_update
    // while the host's presentation clock counts the whole frame, so after one
    // hitch the host's time runs ahead of the server's for good, the target
    // lands past the newest snapshot, and the world steps once per snapshot
    // interval (issue_20261121_215915, a Mac host after loading a level).
    // Nor can it estimate an offset the normal way: clock-sync pings only go
    // to peer_sessions_, which excludes local_listen_session_, and the
    // loopback poll drops everything that is not a snapshot, reliable event, or
    // presentation packet -- ChannelId::kSession, which carries ping/pong,
    // included. Without this the branch below quantises the render target to
    // whole snapshot ticks, so the root (and now the pose that follows it) step
    // instead of moving continuously.
    const bool shares_server_clock =
        config_.mode == KernelMode_ListenServer;
    std::uint64_t target_server_time_us = 0;
    if (has_client_clock_sync_ || shares_server_clock) {
        const std::uint64_t server_now_us = shares_server_clock
            ? tick_time_us(tick_loop_.current_tick(), fixed_delta_seconds) +
                static_cast<std::uint64_t>(tick_loop_.accumulated_seconds() * 1000000.0)
            : offset_time_us(client_render_time_us, client_clock_offset_us_);
        target_server_time_us =
            server_now_us > interpolation_delay_us
                ? server_now_us - interpolation_delay_us
                : 0;
    } else {
        const std::uint32_t newest_tick =
            client_snapshot_buffer_.back().header.server_tick;
        const std::uint32_t interpolation_delay_ticks =
            tick_loop_.snapshot_interval_ticks() * 2u;
        const std::uint32_t target_tick =
            newest_tick > interpolation_delay_ticks
                ? newest_tick - interpolation_delay_ticks
                : client_snapshot_buffer_.front().header.server_tick;
        target_server_time_us =
            tick_time_us(target_tick, fixed_delta_seconds);
    }
    return target_server_time_us;
}

// Advanced only from the render calls the host makes, never from the rebuilds a
// packet handler triggers: those run off client_local_time_us_, which the host's
// presentation clock is not guaranteed to match, and two time bases feeding one
// clock would stall it or lurch it. Those rebuilds read the clock as it stands.
std::uint64_t KernelEngine::interpolation_delay_us() const {
    return tick_time_us(
               tick_loop_.snapshot_interval_ticks() * 2u,
               tick_loop_.fixed_delta_seconds()) +
        interpolation_delay_extra_us_;
}

void KernelEngine::note_client_snapshot_arrival(
    std::uint32_t server_tick,
    std::uint64_t client_time_us) {
    // A listen server draws off the server's own clock and its loopback is
    // never late; without an estimate there is nothing to be late against.
    if (!dynamic_interpolation_delay_enabled_ || !has_client_clock_sync_ ||
        config_.mode == KernelMode_ListenServer) {
        return;
    }
    const std::int64_t lateness_us =
        static_cast<std::int64_t>(offset_time_us(client_time_us, client_clock_offset_us_)) -
        static_cast<std::int64_t>(tick_time_us(server_tick, tick_loop_.fixed_delta_seconds()));
    // Later than the delay may grow is a stream that stopped, not one that
    // jitters -- a backlog arriving at once after an outage -- and the overrun
    // cap is what carries the world through that. Counted, it would hold the
    // delay up for the whole window after the stream has recovered.
    if (lateness_us > static_cast<std::int64_t>(kMaxInterpolationDelayExtraUs)) {
        return;
    }
    snapshot_lateness_us_.emplace_back(
        client_time_us,
        static_cast<std::int32_t>(std::max<std::int64_t>(
            lateness_us, -static_cast<std::int64_t>(kRenderClockHardResetUs))));
    while (snapshot_lateness_us_.size() > kMaxSnapshotLatenessSamples ||
           (snapshot_lateness_us_.size() > 1u &&
            client_time_us > snapshot_lateness_us_.front().first + kSnapshotLatenessWindowUs)) {
        snapshot_lateness_us_.pop_front();
    }
    std::vector<std::int32_t> sorted;
    sorted.reserve(snapshot_lateness_us_.size());
    for (const auto& sample : snapshot_lateness_us_) {
        sorted.push_back(sample.second);
    }
    const std::size_t rank = static_cast<std::size_t>(
        kSnapshotLatenessPercentile * static_cast<double>(sorted.size() - 1));
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(rank), sorted.end());
    const std::int64_t late_us = sorted[rank];
    const std::uint64_t wanted_us = late_us <= kSnapshotLatenessDeadbandUs
        ? 0u
        : std::min<std::uint64_t>(static_cast<std::uint64_t>(late_us), kMaxInterpolationDelayExtraUs);
    const std::uint64_t change_us = wanted_us > interpolation_delay_extra_us_
        ? wanted_us - interpolation_delay_extra_us_
        : interpolation_delay_extra_us_ - wanted_us;
    // The change reaches the drawn instant through the render clock, which
    // bends toward its target no faster than 0.9x-1.1x real time.
    if (change_us > kInterpolationDelayHysteresisUs ||
        (wanted_us == 0u && interpolation_delay_extra_us_ != 0u)) {
        interpolation_delay_extra_us_ = wanted_us;
    }
}

void KernelEngine::advance_render_clock(
    std::uint64_t client_render_time_us,
    bool host_time) {
    if (host_time && !render_clock_.host_timed) {
        // Whatever the kernel's own clock ran it to is on another time base:
        // start over on the host's, or its earlier times would all be ignored.
        render_clock_ = RenderClock{};
        render_clock_.host_timed = true;
    } else if (!host_time && render_clock_.host_timed) {
        return;
    }
    // Only a client with a clock-sync estimate has a present to run toward. A
    // listen server's loopback stream is never late, and without an estimate
    // the target is the newest snapshot, which a clock cannot run past.
    if (!render_clock_enabled_ || !has_client_clock_sync_ ||
        config_.mode == KernelMode_ListenServer ||
        client_snapshot_buffer_.size() < 2u) {
        return;
    }
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const std::uint64_t oldest_time_us = tick_time_us(
        client_snapshot_buffer_.front().header.server_tick,
        fixed_delta_seconds);
    const std::uint64_t newest_time_us = tick_time_us(
        client_snapshot_buffer_.back().header.server_tick,
        fixed_delta_seconds);
    const std::uint64_t ceiling_us = newest_time_us +
        static_cast<std::uint64_t>(kRenderClockOverrunCapSeconds * 1000000.0f);
    const std::uint64_t target_us =
        render_target_server_time_us(client_render_time_us);
    RenderClock& clock = render_clock_;
    if (!clock.has) {
        clock.render_us = std::clamp(target_us, oldest_time_us, newest_time_us);
        clock.last_client_time_us = client_render_time_us;
        clock.has = true;
        return;
    }
    // Several passes can render the same frame -- render states, then the
    // skeleton pose -- and a caller may hand in an earlier time; neither moves
    // the clock.
    if (client_render_time_us <= clock.last_client_time_us) {
        return;
    }
    const std::uint64_t elapsed_us =
        client_render_time_us - clock.last_client_time_us;
    clock.last_client_time_us = client_render_time_us;

    // Held at the overrun cap: logged once, with how long, when it lets go.
    const auto note_held = [&clock, client_render_time_us](bool held) {
        if (held && !clock.held) {
            clock.held_since_client_time_us = client_render_time_us;
        } else if (!held && clock.held) {
            spdlog::info(
                "render clock held {} ms past the newest snapshot",
                (client_render_time_us - clock.held_since_client_time_us) / 1000u);
        }
        clock.held = held;
    };
    const std::int64_t behind_us = static_cast<std::int64_t>(target_us) -
        static_cast<std::int64_t>(clock.render_us);
    const std::uint64_t distance_us = static_cast<std::uint64_t>(
        behind_us < 0 ? -behind_us : behind_us);
    if (distance_us > kRenderClockHardResetUs) {
        // Too far to bend back without a visible drift lasting seconds: a
        // reconnect, a long stall, a debugger. Jump, forward or back -- though
        // a stall still pins it at the cap, where there is nothing to jump to.
        const std::uint64_t reset_us =
            std::clamp(target_us, oldest_time_us, ceiling_us);
        if (reset_us != clock.render_us) {
            spdlog::info(
                "render clock reset: {} ms {} its target",
                distance_us / 1000u,
                behind_us > 0 ? "behind" : "ahead of");
            clock.render_us = reset_us;
        }
        note_held(target_us > ceiling_us);
        return;
    }
    // Aimed at the target itself: the step is whatever lands on it, bent no
    // further than the rates allow from real time. Comparing the clock before
    // this step with the target after it held it one frame ahead forever, and a
    // dead band around the target let it settle anywhere inside it.
    const double elapsed = static_cast<double>(elapsed_us);
    const double step_us = std::clamp(
        static_cast<double>(behind_us),
        elapsed * kRenderClockSlowDownRate,
        elapsed * kRenderClockCatchUpRate);
    const std::uint64_t advanced_us =
        clock.render_us + static_cast<std::uint64_t>(step_us);
    // Held at the ceiling, never pushed back by it: the ceiling only moves
    // forward while the buffer lives.
    clock.render_us = std::max(clock.render_us, std::min(advanced_us, ceiling_us));
    note_held(advanced_us > ceiling_us);
}

bool KernelEngine::build_interpolated_snapshot(
    std::uint64_t client_render_time_us,
    WorldSnapshot* out_snapshot) const {
    if (out_snapshot == nullptr || client_snapshot_buffer_.empty()) {
        return false;
    }
    if (client_snapshot_buffer_.size() == 1) {
        *out_snapshot = client_snapshot_buffer_.back();
        return true;
    }

    std::uint64_t target_server_time_us = 0;
    if (!client_render_server_time_us(
            client_render_time_us,
            &target_server_time_us)) {
        return false;
    }

    return build_interpolated_snapshot_for_server_time(
        target_server_time_us,
        out_snapshot);
}

namespace {

// Rewrites every actor in `snapshot` from that actor's own samples rather than
// from whichever two buffered snapshots happen to bracket the render instant.
//
// A snapshot is a send set, not the world: past the budget an actor is left out
// of most of them, and pairing the two snapshots around the target then has
// nothing to say about it. It used to be held at `from` for the interval, drop
// out of the interpolated snapshot entirely for the next one -- and be drawn
// from client_replicated_entities_, which handle_client_snapshot has already
// moved to the newest sample, a full interpolation delay ahead -- and then be
// drawn at `to`. Hold, leap forward, fall back: every starved interval.
//
// Its own previous and next samples are both authoritative, so interpolating
// between them across the gap is exact for anything moving in a straight line,
// and the interpolation delay usually means the next one has already arrived.
// When it has not, the actor is carried along its last velocity, horizontally
// only: a grounded character's vertical velocity is whatever the controller
// pressed it into the floor with, and stepping along it would sink the body.
// Anything that is not an actor keeps the pairwise result -- a prop's moves
// are pickups and placements, which a long interpolation would draw as a slide.
struct ActorSample {
    const EntitySnapshot* entity = nullptr;
    std::uint64_t time_us = 0;
};

struct ActorSampleBracket {
    ActorSample previous;
    ActorSample next;
};

// Redraws an actor inside a knockback from the flight its anchor announced.
//
// Between samples the step-1 bridge draws a knocked-back actor on the chord
// between them, or -- with no newer sample yet -- carries it level along its
// last velocity, which misses the launch entirely: the anchor is usually the
// only record of the tick it was struck. Inside the flight the authority
// ignores the actor's controller, so the newest authoritative state inside it,
// replayed through knockback_flight_position_at, is where it is. That state is
// the anchor itself or any snapshot sample taken after it. A later in-flight
// sample is bent toward, so a wall the flight ran into -- the one thing the
// replay cannot know -- is absorbed by the time that sample is reached rather
// than snapped at it.
//
// Once the flight is over the actor is held where it came down until a sample
// from after the release arrives, then eased to it; carrying it on at the
// knockback velocity would slide it past where the controller took over.
void apply_knockback_anchor(
    const RemoteKnockbackAnchor& anchor,
    const ActorSampleBracket& bracket,
    float fixed_delta_seconds,
    std::uint64_t target_server_time_us,
    EntitySnapshot* bridged) {
    const std::uint64_t anchor_us = tick_time_us(anchor.tick, fixed_delta_seconds);
    const std::uint64_t end_us =
        tick_time_us(anchor.end_tick, fixed_delta_seconds);
    if (target_server_time_us < anchor_us ||
        (bridged->flags & kVisualFlagDead) != 0u) {
        return;
    }
    glm::vec3 base_position = anchor.position;
    glm::vec3 base_velocity = anchor.velocity;
    std::uint64_t base_us = anchor_us;
    if (bracket.previous.entity != nullptr &&
        bracket.previous.time_us > anchor_us) {
        if (bracket.previous.time_us > end_us) {
            // Released, and the snapshot already has it back.
            return;
        }
        // A leap can end before the tick it was solved to land on: an arc
        // cut short comes down early, and the authority hands the actor back
        // the tick it lands. Nothing announces that, but every sample after
        // it lacks the Leaping flag. Replaying such a sample would drop it
        // under gravity and the ledge floor would lift it to the destination
        // height at the start of every interval (issue_20261211_210213).
        const std::uint32_t sample_flags = bracket.previous.entity->flags;
        if (anchor.leap && (sample_flags & kVisualFlagLeaping) == 0u) {
            return;
        }
        // A knockback (a pull, a suspension's drop) ends the same way: the
        // authority releases it wherever it lands, while end_tick is where
        // the flight would have come back down to the floor it was struck on.
        // Landed on a ledge above that floor, the replay sank it through the
        // ledge. A sample that stands on ground and is no longer knocked back
        // -- landed, or getting up in its recovery -- is past the flight. A
        // flat knockback slides grounded but keeps KnockedBack, and a hover
        // is never Grounded, so both keep their replay.
        if (!anchor.leap && (sample_flags & kVisualFlagGrounded) != 0u &&
            (sample_flags & kVisualFlagKnockedBack) == 0u) {
            return;
        }
        base_position = bracket.previous.entity->position;
        base_velocity = bracket.previous.entity->velocity;
        base_us = bracket.previous.time_us;
    }
    // A flight that a ceiling turned back early can come down past an edge,
    // below the ground it was struck on, while still inside its flight. That
    // floor is behind it then: flooring it there lifted it back up, and
    // flooring it at the sample would hold it still while it falls. The next
    // sample bends the replay onto whatever ground it does reach. A leap's
    // floor is left alone -- its samples start below the ledge it lands on.
    const float floor_y =
        !anchor.leap && base_position.y < anchor.floor_y
        ? -std::numeric_limits<float>::infinity()
        : anchor.floor_y;
    // Seconds from the base to where the fall's own gravity takes over.
    const std::uint64_t turn_us = tick_time_us(anchor.turn_tick, fixed_delta_seconds);
    const float turn_seconds = turn_us > base_us
        ? static_cast<float>(static_cast<double>(turn_us - base_us) / 1'000'000.0)
        : 0.0f;
    const auto flight_at = [&](std::uint64_t time_us) {
        const float elapsed_seconds = static_cast<float>(
            static_cast<double>(std::min(time_us, end_us) - base_us) /
            1'000'000.0);
        glm::vec3 position = turned_flight_position_at(
            base_position,
            base_velocity,
            anchor.gravity_y,
            anchor.fall_gravity_y,
            turn_seconds,
            fixed_delta_seconds,
            elapsed_seconds);
        // A leap up onto a ledge starts below the ground it lands on, so its
        // floor holds only once it is coming down to it.
        if (!anchor.leap ||
            turned_flight_velocity_at(
                base_velocity, anchor.gravity_y, anchor.fall_gravity_y,
                turn_seconds, elapsed_seconds).y < 0.0f) {
            position.y = std::max(position.y, floor_y);
        }
        return position;
    };

    glm::vec3 position = flight_at(target_server_time_us);
    glm::vec3 velocity{0.0f};
    if (target_server_time_us < end_us) {
        velocity = turned_flight_velocity_at(
            base_velocity,
            anchor.gravity_y,
            anchor.fall_gravity_y,
            turn_seconds,
            static_cast<float>(
                static_cast<double>(target_server_time_us - base_us) /
                1'000'000.0));
    }
    if (bracket.next.entity != nullptr) {
        const std::uint64_t next_us = bracket.next.time_us;
        const glm::vec3& next_position = bracket.next.entity->position;
        if (next_us <= end_us) {
            const float alpha = static_cast<float>(
                static_cast<double>(target_server_time_us - base_us) /
                static_cast<double>(next_us - base_us));
            position += (next_position - flight_at(next_us)) * alpha;
        } else if (target_server_time_us > end_us) {
            const glm::vec3 landed = flight_at(end_us);
            const float alpha = static_cast<float>(
                static_cast<double>(target_server_time_us - end_us) /
                static_cast<double>(next_us - end_us));
            position = landed + (next_position - landed) * alpha;
            velocity = bracket.next.entity->velocity;
        }
    }
    bridged->position = position;
    bridged->velocity = velocity;
}

void bridge_remote_actor_samples(
    const std::vector<WorldSnapshot>& buffer,
    const std::unordered_map<NetId, RemoteKnockbackAnchor>& knockback_anchors,
    const std::unordered_map<NetId, std::uint32_t>& teleport_ticks,
    float fixed_delta_seconds,
    std::uint64_t snapshot_interval_us,
    std::uint64_t target_server_time_us,
    WorldSnapshot* snapshot) {
    using Sample = ActorSample;
    using Bracket = ActorSampleBracket;
    std::unordered_map<NetId, Bracket> brackets;
    for (const WorldSnapshot& buffered : buffer) {
        const std::uint64_t time_us =
            tick_time_us(buffered.header.server_tick, fixed_delta_seconds);
        for (const EntitySnapshot& entity : buffered.entities) {
            if (entity.type != EntityType::kActor) {
                continue;
            }
            Bracket& bracket = brackets[entity.net_id];
            if (time_us <= target_server_time_us) {
                // The buffer is sorted, so the last one seen is the newest.
                bracket.previous = Sample{&entity, time_us};
            } else if (bracket.next.entity == nullptr) {
                bracket.next = Sample{&entity, time_us};
            }
        }
    }
    if (brackets.empty()) {
        return;
    }

    std::unordered_map<NetId, std::size_t> slots;
    slots.reserve(snapshot->entities.size());
    for (std::size_t index = 0; index < snapshot->entities.size(); ++index) {
        slots.emplace(snapshot->entities[index].net_id, index);
    }
    for (const auto& [net_id, bracket] : brackets) {
        EntitySnapshot bridged;
        if (bracket.previous.entity != nullptr && bracket.next.entity != nullptr) {
            const float alpha = static_cast<float>(
                static_cast<double>(
                    target_server_time_us - bracket.previous.time_us) /
                static_cast<double>(
                    bracket.next.time_us - bracket.previous.time_us));
            const EntitySnapshot moved = interpolate_snapshot_entity(
                *bracket.previous.entity, *bracket.next.entity, alpha);
            if (bracket.next.time_us - target_server_time_us <=
                snapshot_interval_us) {
                bridged = moved;
            } else if ((bracket.previous.entity->flags & kVisualFlagDead) != 0u) {
                // Dead until the sample that says otherwise: a revive is a
                // placement, not a walk out of the corpse.
                bridged = *bracket.previous.entity;
            } else {
                // Flags, hp and the action timeline changed at some tick inside
                // the gap, and the pairwise path takes them from the newer
                // snapshot -- one interval early at worst. Across a gap that
                // would be a death or a swing shown most of a second early, so
                // the older sample's state stands until the last interval.
                bridged = *bracket.previous.entity;
                bridged.position = moved.position;
                bridged.rotation = moved.rotation;
                bridged.velocity = moved.velocity;
            }
        } else if (bracket.previous.entity != nullptr) {
            bridged = *bracket.previous.entity;
            if ((bridged.flags & kVisualFlagDead) == 0u) {
                const float elapsed_seconds = std::min(
                    static_cast<float>(
                        static_cast<double>(
                            target_server_time_us - bracket.previous.time_us) /
                        1'000'000.0),
                    kMaxRemoteActorExtrapolationSeconds);
                bridged.position.x += bridged.velocity.x * elapsed_seconds;
                bridged.position.z += bridged.velocity.z * elapsed_seconds;
            }
        } else {
            // Only newer samples: the actor has just become relevant, and its
            // first sample is the only place it has ever been.
            bridged = *bracket.next.entity;
        }
        // A portal between the two samples: the actor was at the older one
        // until the tick it moved and at the newer one from then on, never
        // anywhere in between.
        if (const auto teleport = teleport_ticks.find(net_id);
            teleport != teleport_ticks.end() &&
            bracket.previous.entity != nullptr && bracket.next.entity != nullptr) {
            const std::uint64_t teleport_us =
                tick_time_us(teleport->second, fixed_delta_seconds);
            if (bracket.previous.time_us < teleport_us &&
                teleport_us <= bracket.next.time_us) {
                const EntitySnapshot& side = target_server_time_us < teleport_us
                    ? *bracket.previous.entity
                    : *bracket.next.entity;
                bridged.position = side.position;
                bridged.rotation = side.rotation;
                bridged.velocity = glm::vec3{0.0f};
            }
        }
        if (const auto anchor = knockback_anchors.find(net_id);
            anchor != knockback_anchors.end()) {
            apply_knockback_anchor(
                anchor->second,
                bracket,
                fixed_delta_seconds,
                target_server_time_us,
                &bridged);
        }
        const auto slot = slots.find(net_id);
        if (slot != slots.end()) {
            snapshot->entities[slot->second] = bridged;
        } else {
            snapshot->entities.push_back(bridged);
        }
    }
}

}  // namespace

bool KernelEngine::build_interpolated_snapshot_for_server_time(
    std::uint64_t target_server_time_us,
    WorldSnapshot* out_snapshot) const {
    if (out_snapshot == nullptr || client_snapshot_buffer_.empty()) {
        return false;
    }
    if (client_snapshot_buffer_.size() == 1) {
        *out_snapshot = client_snapshot_buffer_.back();
        return true;
    }

    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const std::uint64_t snapshot_interval_us = tick_time_us(
        tick_loop_.snapshot_interval_ticks(), fixed_delta_seconds);
    const std::uint64_t oldest_time_us =
        tick_time_us(
            client_snapshot_buffer_.front().header.server_tick,
            fixed_delta_seconds);
    if (target_server_time_us <= oldest_time_us) {
        *out_snapshot = client_snapshot_buffer_.front();
        bridge_remote_actor_samples(
            client_snapshot_buffer_,
            client_knockback_anchors_,
            client_teleport_ticks_,
            fixed_delta_seconds,
            snapshot_interval_us,
            target_server_time_us,
            out_snapshot);
        return true;
    }
    const std::uint64_t newest_time_us =
        tick_time_us(
            client_snapshot_buffer_.back().header.server_tick,
            fixed_delta_seconds);
    if (target_server_time_us >= newest_time_us) {
        *out_snapshot = client_snapshot_buffer_.back();
        bridge_remote_actor_samples(
            client_snapshot_buffer_,
            client_knockback_anchors_,
            client_teleport_ticks_,
            fixed_delta_seconds,
            snapshot_interval_us,
            target_server_time_us,
            out_snapshot);
        return true;
    }

    const WorldSnapshot* from = &client_snapshot_buffer_.front();
    const WorldSnapshot* to = &client_snapshot_buffer_.back();
    for (std::size_t index = 0; index < client_snapshot_buffer_.size(); ++index) {
        const WorldSnapshot& snapshot = client_snapshot_buffer_[index];
        const std::uint64_t snapshot_time_us =
            tick_time_us(snapshot.header.server_tick, fixed_delta_seconds);
        if (snapshot_time_us <= target_server_time_us) {
            from = &snapshot;
        }
        if (snapshot_time_us >= target_server_time_us) {
            to = &snapshot;
            break;
        }
    }

    if (from->header.server_tick == to->header.server_tick) {
        *out_snapshot = *from;
        bridge_remote_actor_samples(
            client_snapshot_buffer_,
            client_knockback_anchors_,
            client_teleport_ticks_,
            fixed_delta_seconds,
            snapshot_interval_us,
            target_server_time_us,
            out_snapshot);
        return true;
    }

    const std::uint64_t from_time_us =
        tick_time_us(from->header.server_tick, fixed_delta_seconds);
    const std::uint64_t to_time_us =
        tick_time_us(to->header.server_tick, fixed_delta_seconds);
    const float alpha =
        static_cast<float>(target_server_time_us - from_time_us) /
        static_cast<float>(to_time_us - from_time_us);
    WorldSnapshot interpolated;
    interpolated.header = to->header;
    interpolated.header.server_tick =
        tick_for_time_us(target_server_time_us, fixed_delta_seconds);
    interpolated.header.server_time_ms =
        static_cast<std::uint32_t>(target_server_time_us / 1000u);
    interpolated.entities.reserve(to->entities.size());
    for (const EntitySnapshot& from_entity : from->entities) {
        if (const EntitySnapshot* to_entity = find_snapshot_entity(*to, from_entity.net_id)) {
            interpolated.entities.push_back(
                interpolate_snapshot_entity(from_entity, *to_entity, alpha));
        } else {
            interpolated.entities.push_back(from_entity);
        }
    }
    for (const EntitySnapshot& to_entity : to->entities) {
        if (find_snapshot_entity(*from, to_entity.net_id) == nullptr) {
            interpolated.entities.push_back(to_entity);
        }
    }
    bridge_remote_actor_samples(
        client_snapshot_buffer_,
        client_knockback_anchors_,
        client_teleport_ticks_,
        fixed_delta_seconds,
        snapshot_interval_us,
        target_server_time_us,
        &interpolated);

    *out_snapshot = std::move(interpolated);
    return true;
}

void KernelEngine::advance_predicted_projectile_corrections(
    float delta_seconds) {
    if (delta_seconds <= 0.0f) {
        return;
    }

    const float decay = std::pow(
        0.5f,
        delta_seconds / kPredictionCorrectionHalfLifeSeconds);
    const auto decay_offset = [decay](glm::vec3* offset) {
        *offset *= decay;
        if (glm::length(*offset) < kPredictionCorrectionEpsilonMeters) {
            *offset = glm::vec3{0.0f, 0.0f, 0.0f};
        }
    };
    for (PredictedProjectile& projectile : predicted_projectiles_) {
        decay_offset(&projectile.correction_offset);
    }
    for (PredictedThrow& predicted_throw : predicted_throws_) {
        decay_offset(&predicted_throw.correction_offset);
    }
}

// The instant the local player is drawn at, in server-tick microseconds: the
// newest prediction tick, carried on by the frame time since it was stepped
// and no further than one tick -- predicted_local_simulation_position's rule,
// so that a throw leaves the hand it is drawn in.
std::uint64_t KernelEngine::prediction_timeline_now_us() const {
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const std::uint64_t since_step_us =
        client_local_time_us_ > predicted_local_state_time_us_
            ? client_local_time_us_ - predicted_local_state_time_us_
            : 0u;
    return tick_time_us(predicted_character_tick_, fixed_delta_seconds) +
        std::min<std::uint64_t>(
            since_step_us, tick_time_us(1u, fixed_delta_seconds));
}

void KernelEngine::begin_predicted_throw(const KernelGameplayRequest& request) {
    // Only a throw out of this player's own inventory: a carried prop is
    // already on screen, and a consume-and-spawn throw's prop is made by a
    // graph the outcome does not name.
    if (config_.mode != KernelMode_Client ||
        request.domain_action != KernelDomainAction_Throw ||
        request.request_id == 0u || request.target_net_id != 0u ||
        !has_predicted_local_entity_ ||
        request.instigator_net_id != local_player_net_id_) {
        return;
    }
    const ItemInstanceRecord* item =
        item_store_.find_item(request.selected_item_instance_id);
    if (item == nullptr ||
        item->residency.kind != KernelItemResidency_Inventory) {
        return;
    }
    // Zero unless the item's throw policy is identity preserving.
    const std::uint32_t trajectory_id =
        prop_throw_trajectory_template_id(0u, item->item_template_id);
    const RuntimeProjectileTemplate* trajectory = trajectory_id == 0u
        ? nullptr
        : catalog_runtime_.find_projectile_template(trajectory_id);
    // The authority's begin_thrown_prop_motion accepts the same and no more.
    if (trajectory == nullptr ||
        trajectory->projectile_type != ProjectileType::kStandard ||
        (trajectory->motion_model != ProjectileMotionModel::kLinear &&
         trajectory->motion_model != ProjectileMotionModel::kParabolic) ||
        !std::isfinite(trajectory->speed) || trajectory->speed <= 0.0f) {
        return;
    }
    glm::vec3 direction{
        request.throw_direction.x,
        request.throw_direction.y,
        request.throw_direction.z};
    if (!std::isfinite(direction.x) || !std::isfinite(direction.y) ||
        !std::isfinite(direction.z) || glm::dot(direction, direction) == 0.0f) {
        return;
    }
    direction = glm::normalize(direction);
    PredictedThrow predicted_throw;
    predicted_throw.request_id = request.request_id;
    predicted_throw.entity_id = allocate_predicted_entity_id();
    predicted_throw.item_template_id = item->item_template_id;
    predicted_throw.motion_model = trajectory->motion_model;
    predicted_throw.gravity = trajectory->gravity;
    predicted_throw.origin =
        predicted_local_simulation_position(client_local_time_us_) +
        kPredictedThrowMuzzleOffset;
    predicted_throw.velocity = direction * trajectory->speed;
    predicted_throw.start_us = prediction_timeline_now_us();
    predicted_throw.swept_until_us = predicted_throw.start_us;
    predicted_throw.submitted_client_us = client_local_time_us_;
    predicted_throws_.push_back(predicted_throw);
}

void KernelEngine::handle_predicted_throw_outcome(
    const KernelGameplayRequestOutcome& outcome) {
    const auto predicted_throw = std::find_if(
        predicted_throws_.begin(),
        predicted_throws_.end(),
        [&outcome](const PredictedThrow& candidate) {
            return candidate.request_id == outcome.request_id;
        });
    if (predicted_throw == predicted_throws_.end()) {
        return;
    }
    if (outcome.status != KernelGameplayRequestStatus_Committed ||
        outcome.prop_entity_id == 0u) {
        predicted_throws_.erase(predicted_throw);
        return;
    }
    predicted_throw->net_id = outcome.prop_entity_id;
    // From here on it is drawn in the view the prop itself will have.
    predicted_throw->entity_id = entity_id_for_net_id(outcome.prop_entity_id);
}

bool KernelEngine::is_predicted_throw_net_id(NetId net_id) const {
    return net_id != 0u &&
        std::any_of(
            predicted_throws_.begin(),
            predicted_throws_.end(),
            [net_id](const PredictedThrow& predicted_throw) {
                return predicted_throw.net_id == net_id;
            });
}

// Where the throw is at time_us on the prediction timeline: on the curve this
// client started, or -- once re-based -- on the authority's anchor, which the
// world timeline draws the same curve from, only later. Held where it ended:
// the authority's flight end when that is known, else where this client saw
// it strike.
bool KernelEngine::predicted_throw_position(
    const PredictedThrow& predicted_throw,
    std::uint64_t time_us,
    glm::vec3* out_position,
    glm::vec3* out_velocity) const {
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const ClientReplicatedEntity* prop = nullptr;
    if (predicted_throw.anchored) {
        const auto found = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&predicted_throw](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == predicted_throw.net_id;
            });
        if (found != client_replicated_entities_.end() && found->has_thrown_anchor) {
            prop = &*found;
        }
    }
    const glm::vec3 base_position =
        prop != nullptr ? prop->thrown_anchor_position : predicted_throw.origin;
    const glm::vec3 base_velocity =
        prop != nullptr ? prop->thrown_anchor_velocity : predicted_throw.velocity;
    const std::uint64_t base_us = prop != nullptr
        ? tick_time_us(prop->thrown_anchor_tick, fixed_delta_seconds)
        : predicted_throw.start_us;
    std::uint64_t at_us = std::max(time_us, base_us);
    bool ended = false;
    if (prop != nullptr && prop->has_thrown_flight_end) {
        const std::uint64_t end_us =
            tick_time_us(prop->thrown_flight_end_tick, fixed_delta_seconds);
        if (at_us >= end_us) {
            at_us = std::max(end_us, base_us);
            ended = true;
        }
    } else if (predicted_throw.landed && at_us >= predicted_throw.landed_us) {
        *out_position = predicted_throw.landed_position;
        *out_velocity = glm::vec3{0.0f, 0.0f, 0.0f};
        return true;
    }
    const float elapsed_seconds = static_cast<float>(
        static_cast<double>(at_us - base_us) / 1000000.0);
    *out_position = projectile_position_at(
        base_position,
        base_velocity,
        predicted_throw.motion_model,
        predicted_throw.gravity,
        elapsed_seconds);
    *out_velocity = ended
        ? glm::vec3{0.0f, 0.0f, 0.0f}
        : projectile_velocity_at(
              base_velocity,
              predicted_throw.motion_model,
              predicted_throw.gravity,
              elapsed_seconds);
    return true;
}

// W6 follow-up: how long an own bottle sits where this client saw it land
// before the authority's end reaches it -- the despawn, and the blast its
// impact spawns -- and how far the authority's blast is from that landing.
// The number that decides whether the blast is worth predicting. One line per
// throw; throws are rare. Only with network stats on.
void KernelEngine::report_own_throw_end(NetId net_id) {
    if (net_id == 0u || !network_stats_enabled()) {
        return;
    }
    const auto predicted_throw = std::find_if(
        predicted_throws_.begin(),
        predicted_throws_.end(),
        [net_id](const PredictedThrow& candidate) {
            return candidate.net_id == net_id;
        });
    if (predicted_throw == predicted_throws_.end()) {
        return;
    }
    if (predicted_throw->landed) {
        spdlog::info(
            "own throw {}: despawn arrived {} ms after its predicted landing",
            net_id,
            client_local_time_us_ > predicted_throw->landed_client_us
                ? (client_local_time_us_ - predicted_throw->landed_client_us) / 1000u
                : 0u);
    } else {
        spdlog::info(
            "own throw {}: despawn arrived with no predicted landing, {} ms after release",
            net_id,
            (client_local_time_us_ - predicted_throw->submitted_client_us) / 1000u);
    }
    recent_own_throw_end_ = RecentOwnThrowEnd{
        true,
        net_id,
        predicted_throw->landed,
        predicted_throw->blast_reported,
        predicted_throw->landed_position,
        predicted_throw->landed_client_us,
        client_local_time_us_,
    };
}

void KernelEngine::report_own_throw_blast(
    NetId blast_net_id,
    std::uint32_t projectile_template_id,
    const glm::vec3& spawn_position) {
    if (!network_stats_enabled()) {
        return;
    }
    // The blast may come before the despawn or after it. Before: the throw
    // is still predicted, and the one it belongs to is the latest landing not
    // yet matched. After: the throw just ended, within a second.
    constexpr std::uint64_t kRecentEndUs = 1000000u;
    NetId throw_net_id = 0u;
    bool landed = false;
    glm::vec3 landed_position{0.0f};
    std::uint64_t landed_client_us = 0u;
    PredictedThrow* latest = nullptr;
    for (PredictedThrow& candidate : predicted_throws_) {
        if (candidate.landed && !candidate.blast_reported &&
            (latest == nullptr ||
             candidate.landed_client_us > latest->landed_client_us)) {
            latest = &candidate;
        }
    }
    if (latest != nullptr) {
        latest->blast_reported = true;
        throw_net_id = latest->net_id;
        landed = true;
        landed_position = latest->landed_position;
        landed_client_us = latest->landed_client_us;
    } else if (recent_own_throw_end_.valid &&
               !recent_own_throw_end_.blast_reported &&
               client_local_time_us_ <
                   recent_own_throw_end_.ended_client_us + kRecentEndUs) {
        recent_own_throw_end_.blast_reported = true;
        throw_net_id = recent_own_throw_end_.net_id;
        landed = recent_own_throw_end_.landed;
        landed_position = recent_own_throw_end_.landed_position;
        landed_client_us = recent_own_throw_end_.landed_client_us;
    } else {
        return;
    }
    if (!landed) {
        spdlog::info(
            "own throw {}: blast {} (projectile template {}) arrived with no predicted landing",
            throw_net_id,
            blast_net_id,
            projectile_template_id);
        return;
    }
    spdlog::info(
        "own throw {}: blast {} (projectile template {}) arrived {} ms after its "
        "predicted landing, {:.2f} m from it",
        throw_net_id,
        blast_net_id,
        projectile_template_id,
        client_local_time_us_ > landed_client_us
            ? (client_local_time_us_ - landed_client_us) / 1000u
            : 0u,
        glm::length(spawn_position - landed_position));
}

void KernelEngine::advance_predicted_throws(float fixed_delta_seconds) {
    if (config_.mode != KernelMode_Client || predicted_throws_.empty() ||
        fixed_delta_seconds <= 0.0f) {
        return;
    }
    const std::uint64_t now_us = prediction_timeline_now_us();
    const std::uint64_t step_us = tick_time_us(1u, fixed_delta_seconds);
    for (auto predicted_throw = predicted_throws_.begin();
         predicted_throw != predicted_throws_.end();) {
        const auto prop = predicted_throw->net_id == 0u
            ? client_replicated_entities_.end()
            : std::find_if(
                  client_replicated_entities_.begin(),
                  client_replicated_entities_.end(),
                  [&predicted_throw](const ClientReplicatedEntity& candidate) {
                      return candidate.net_id == predicted_throw->net_id;
                  });
        const bool known = prop != client_replicated_entities_.end();
        const std::uint64_t alive_us =
            client_local_time_us_ - predicted_throw->submitted_client_us;
        // No outcome, a prop that is gone, or one that has flown too long.
        if ((predicted_throw->net_id == 0u &&
             alive_us > kPredictedThrowOutcomeTimeoutUs) ||
            alive_us > kPredictedThrowMaxLifetimeUs) {
            predicted_throw = predicted_throws_.erase(predicted_throw);
            continue;
        }
        // The flight is over, and the world timeline -- which draws the prop
        // from here on -- has reached its end too: hand the prop back.
        if (known && prop->has_thrown_flight_end && has_client_render_time_ &&
            render_server_time_us_ >= tick_time_us(
                prop->thrown_flight_end_tick, fixed_delta_seconds)) {
            predicted_throw = predicted_throws_.erase(predicted_throw);
            continue;
        }
        // The authority's anchor has arrived: from now on the curve is its
        // curve, and whatever this client drew differently is walked off.
        if (known && prop->has_thrown_anchor && !predicted_throw->anchored) {
            glm::vec3 before{0.0f};
            glm::vec3 unused{0.0f};
            predicted_throw_position(*predicted_throw, now_us, &before, &unused);
            before += predicted_throw->correction_offset;
            predicted_throw->anchored = true;
            predicted_throw->landed = false;
            predicted_throw->swept_until_us = std::max(
                tick_time_us(prop->thrown_anchor_tick, fixed_delta_seconds),
                now_us > step_us ? now_us - step_us : 0u);
            glm::vec3 after{0.0f};
            predicted_throw_position(*predicted_throw, now_us, &after, &unused);
            predicted_throw->correction_offset = before - after;
        }
        // Until the authority says where the flight ended, sweep it against
        // the world this client can see -- terrain, obstacles and the actors
        // drawn there -- and hold it where it strikes, rather than letting it
        // fall through the floor for a round trip.
        const bool authority_ended = known && prop->has_thrown_flight_end;
        if (!authority_ended && !predicted_throw->landed &&
            prediction_physics_world_ != nullptr) {
            // Limbs too: an actor with bounds has no hit body but its bones.
            physics::CollisionQueryFilter filter{};
            filter.collision_mask =
                physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
                physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle) |
                physics::collision_layer_bit(physics::CollisionLayer::kDamageable) |
                physics::collision_layer_bit(physics::CollisionLayer::kActorLimb);
            filter.object_kind_mask =
                (1u << static_cast<std::uint32_t>(physics::CollisionObjectKind::kTerrain)) |
                (1u << static_cast<std::uint32_t>(physics::CollisionObjectKind::kStaticObstacle)) |
                (1u << static_cast<std::uint32_t>(physics::CollisionObjectKind::kActorHitbox)) |
                (1u << static_cast<std::uint32_t>(physics::CollisionObjectKind::kActorLimb));
            filter.gameplay_category_mask = 0xFFFFFFFFu;
            filter.ignored_entity_net_id = local_player_net_id_;
            while (predicted_throw->swept_until_us + step_us <= now_us) {
                glm::vec3 from{0.0f};
                glm::vec3 to{0.0f};
                glm::vec3 unused{0.0f};
                predicted_throw_position(
                    *predicted_throw, predicted_throw->swept_until_us, &from, &unused);
                predicted_throw_position(
                    *predicted_throw,
                    predicted_throw->swept_until_us + step_us,
                    &to,
                    &unused);
                const glm::vec3 segment = to - from;
                const float length = glm::length(segment);
                physics::CollisionHit hit{};
                if (length > 1e-5f) {
                    physics::RayCastRequest ray{};
                    ray.origin = from;
                    ray.direction = segment / length;
                    ray.max_distance = length;
                    ray.filter = filter;
                    if (prediction_physics_world_->ray_cast_closest(ray, &hit)) {
                        predicted_throw->landed = true;
                        predicted_throw->landed_position = hit.position;
                        predicted_throw->landed_us = predicted_throw->swept_until_us +
                            static_cast<std::uint64_t>(
                                static_cast<double>(step_us) *
                                std::clamp(hit.distance / length, 0.0f, 1.0f));
                        // Swept up to now, so the landing is at most this far
                        // in the past on the prediction timeline.
                        const std::uint64_t landed_ago_us =
                            now_us > predicted_throw->landed_us
                                ? now_us - predicted_throw->landed_us
                                : 0u;
                        predicted_throw->landed_client_us =
                            client_local_time_us_ > landed_ago_us
                                ? client_local_time_us_ - landed_ago_us
                                : 0u;
                        break;
                    }
                }
                predicted_throw->swept_until_us += step_us;
            }
        }
        ++predicted_throw;
    }
}

void KernelEngine::append_predicted_throw_render_states() {
    if (predicted_throws_.empty()) {
        return;
    }
    const std::uint64_t now_us = prediction_timeline_now_us();
    for (const PredictedThrow& predicted_throw : predicted_throws_) {
        glm::vec3 position{0.0f};
        glm::vec3 velocity{0.0f};
        if (!predicted_throw_position(predicted_throw, now_us, &position, &velocity)) {
            continue;
        }
        const auto prop = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&predicted_throw](const ClientReplicatedEntity& candidate) {
                return predicted_throw.net_id != 0u &&
                    candidate.net_id == predicted_throw.net_id;
            });
        RenderEntityState state{};
        state.entity_id = predicted_throw.entity_id;
        state.net_id = predicted_throw.net_id;
        state.entity_type = static_cast<std::uint16_t>(EntityType::kProp);
        state.actor_type = static_cast<std::uint16_t>(ActorType::kUnknown);
        state.owner_peer = local_client_peer_id_;
        state.position = to_kernel_vec3(position + predicted_throw.correction_offset);
        state.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        state.velocity = to_kernel_vec3(velocity);
        state.visual_flags = glm::length(velocity) > 0.001f ? kVisualFlagMoving : 0u;
        state.status = RenderEntityStatus_Predicted;
        // An item's prop is drawn by its item template, as
        // rebuild_render_states_from_snapshot draws the prop itself.
        state.template_id = predicted_throw.item_template_id;
        // No collider: a prediction must not become an obstacle in the world
        // it is swept against, nor in the one the player walks in.
        state.collider_template_id = 0u;
        state.action.struct_size = sizeof(KernelActionRuntimeView);
        state.aim_direction = KernelVec3{1.0f, 0.0f, 0.0f};
        state.item_instance_id =
            prop != client_replicated_entities_.end() ? prop->item_instance_id : 0u;
        state.world_item_mode = KernelWorldItemMode_InFlight;
        render_states_.push_back(state);
    }
}

glm::vec3 KernelEngine::predicted_local_simulation_position(
    std::uint64_t client_time_us) const {
    float extrapolation_seconds = 0.0f;
    if (client_time_us > predicted_local_state_time_us_) {
        extrapolation_seconds = std::min(
            static_cast<float>(
                client_time_us - predicted_local_state_time_us_) /
                1000000.0f,
            tick_loop_.fixed_delta_seconds());
    }
    return predicted_local_entity_.position +
        predicted_local_motion_velocity_ * extrapolation_seconds;
}

void KernelEngine::advance_local_presentation(float delta_seconds) {
    if (!has_predicted_local_entity_ ||
        (has_welcome_ && !has_authoritative_local_entity_)) {
        local_presentation_position_ = glm::vec3{0.0f, 0.0f, 0.0f};
        local_presentation_velocity_ = glm::vec3{0.0f, 0.0f, 0.0f};
        has_local_presentation_position_ = false;
        return;
    }

    const glm::vec3 target =
        predicted_local_simulation_position(client_local_time_us_);
    if (!has_local_presentation_position_) {
        local_presentation_position_ = target;
        local_presentation_velocity_ = predicted_local_motion_velocity_;
        has_local_presentation_position_ = true;
        return;
    }
    if (delta_seconds <= 0.0f) {
        return;
    }
    if (glm::length(target - local_presentation_position_) >
        kPredictionCorrectionSnapDistanceMeters) {
        local_presentation_position_ = target;
        local_presentation_velocity_ = predicted_local_motion_velocity_;
        return;
    }

    const glm::vec3 velocity_displacement =
        local_presentation_velocity_ * delta_seconds;
    const glm::vec3 extrapolated_position =
        local_presentation_position_ + velocity_displacement;
    const float correction_fraction = 1.0f - std::pow(
        0.5f,
        delta_seconds / kPredictionCorrectionHalfLifeSeconds);
    glm::vec3 correction =
        (target - extrapolated_position) * correction_fraction;

    const float presentation_speed = glm::length(local_presentation_velocity_);
    if (presentation_speed >
        kPredictionPresentationMinSpeedMetersPerSecond) {
        const glm::vec3 movement_direction =
            local_presentation_velocity_ / presentation_speed;
        const float forward_displacement =
            glm::dot(velocity_displacement + correction, movement_direction);
        if (forward_displacement < 0.0f) {
            correction -= movement_direction * forward_displacement;
        }
    }

    local_presentation_position_ += velocity_displacement + correction;
    local_presentation_velocity_ = predicted_local_motion_velocity_;
}

glm::vec3 KernelEngine::predicted_local_render_position() const {
    return has_local_presentation_position_
        ? local_presentation_position_
        : predicted_local_simulation_position(client_local_time_us_);
}

void KernelEngine::append_predicted_local_render_state() {
    if (!has_predicted_local_entity_ ||
        (has_welcome_ && !has_authoritative_local_entity_)) {
        return;
    }

    EntitySnapshot local = predicted_local_entity_;
    local.position = predicted_local_render_position();
    RenderEntityState state = render_state_from_snapshot_entity(
        local,
        entity_id_for_net_id(local.net_id));
    // The owner snapshot says where the server had the body a round trip ago;
    // the prediction says where it is drawn now. Ground contact has to agree
    // with the drawn body, or a jump reads as grounded until the server
    // answers and a landing reads as airborne after the feet are down. Only a
    // physics prediction steps ground contact; without one the snapshot's
    // answer is the only one there is.
    if (prediction_physics_world_ != nullptr) {
        state.visual_flags &= ~(kVisualFlagGrounded | kVisualFlagFalling |
                                kVisualFlagKnockedBack | kVisualFlagHovering |
                                kVisualFlagJumping |
                                kVisualFlagSprinting | kVisualFlagSlipping |
                                kVisualFlagSlipFalling | kVisualFlagSlipDown);
        if (predicted_sprinting_) {
            state.visual_flags |= kVisualFlagSprinting;
        }
        if (has_predicted_slip_) {
            state.visual_flags |= slip_visual_flags(predicted_slip_);
        }
        state.visual_flags |= predicted_hovering_
            ? kVisualFlagHovering
            : predicted_character_state_.ground_state ==
                    physics::CharacterGroundState::kGrounded
            ? kVisualFlagGrounded
            : kVisualFlagFalling;
        if (predicted_impulse_is_knockback_ &&
            predicted_character_tick_ < predicted_impulse_lockout_until_tick_ &&
            !predicted_impulse_lockout_recovering_ &&
            (state.visual_flags & kVisualFlagDead) == 0u) {
            state.visual_flags |= kVisualFlagKnockedBack;
        }
        if (predicted_jump_flight_.enabled &&
            predicted_character_tick_ < predicted_impulse_lockout_until_tick_ &&
            (state.visual_flags & kVisualFlagDead) == 0u) {
            state.visual_flags |= kVisualFlagJumping;
        }
    }
    const auto replicated = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [this](const ClientReplicatedEntity& replicated_entity) {
            return replicated_entity.net_id == local_player_net_id_;
        });
    if (state.entity_type == static_cast<std::uint16_t>(EntityType::kActor) &&
        replicated != client_replicated_entities_.end() &&
        replicated->actor_template_id != 0u) {
        state.template_id = replicated->actor_template_id;
        state.collider_template_id =
            collider_template_id_for_actor_template(state.template_id);
    }
    state.status = RenderEntityStatus_Predicted;
    render_states_.push_back(state);
}

void KernelEngine::append_predicted_projectile_render_states() {
    const auto cost_start = std::chrono::steady_clock::now();
    const bool had_projectiles = std::any_of(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [](const PredictedProjectile& projectile) {
            return !projectile.locally_terminated;
        });
    for (const PredictedProjectile& projectile : predicted_projectiles_) {
        if (projectile.locally_terminated || projectile.hidden_by_actor_hit ||
            projectile.hold_ticks > 0u) {
            continue;
        }
        const glm::vec3 render_position =
            projectile.position + projectile.correction_offset;
        render_states_.push_back(RenderEntityState{
            projectile.entity_id,
            projectile.net_id,
            static_cast<std::uint16_t>(EntityType::kProjectile),
            static_cast<std::uint16_t>(ActorType::kUnknown),
            projectile.owner_peer,
            to_kernel_vec3(render_position),
            to_kernel_quat(projectile.rotation),
            to_kernel_vec3(projectile.velocity),
            0,
            0,
            0,
            kVisualFlagMoving,
            projectile.spawn_tick,
            projectile.action_instance_id,
            RenderEntityStatus_Predicted,
            projectile.projectile_template_id,
            projectile.collider_template_id,
            KernelActionRuntimeView{sizeof(KernelActionRuntimeView)},
            KernelVec3{1.0f, 0.0f, 0.0f},
        });
    }
    if (had_projectiles) {
        benchmark_stats_.render_solver_cost_us +=
            std::max<std::uint64_t>(1, elapsed_cost_us(cost_start));
    }
}

bool KernelEngine::sync_prediction_local_hitbox() {
    // The local player's own hit volume, where this tick predicts it. Other
    // actors are put in by sync_client_render_colliders at drawn time, but
    // this one is drawn ahead of the authority, on the same timeline as every
    // projectile the client flies, so a projectile flown at it meets it at the
    // tick the authority will.
    const auto remove = [this]() {
        if (prediction_local_hitbox_collider_id_ != 0u &&
            prediction_physics_world_ != nullptr) {
            prediction_physics_world_->remove_object(
                prediction_local_hitbox_collider_id_);
        }
        prediction_local_hitbox_collider_id_ = 0u;
        prediction_local_hitbox_template_id_ = 0u;
        return false;
    };
    if (prediction_physics_world_ == nullptr || !has_predicted_local_entity_ ||
        local_player_net_id_ == 0u ||
        // The authority's projectiles pass the dead.
        (predicted_local_entity_.flags & kVisualFlagDead) != 0u) {
        return remove();
    }
    const auto replicated = std::find_if(
        client_replicated_entities_.begin(),
        client_replicated_entities_.end(),
        [this](const ClientReplicatedEntity& candidate) {
            return candidate.net_id == local_player_net_id_;
        });
    const KernelColliderTemplateDefinition* collider_template =
        replicated == client_replicated_entities_.end()
            ? nullptr
            : find_collider_template(
                  collider_templates_, replicated->collider_template_id);
    if (collider_template == nullptr ||
        (collider_template->purpose_flags & KernelColliderPurpose_Hit) == 0u) {
        return remove();
    }
    const ColliderShapeType shape_type =
        to_collider_shape_type(collider_template->shape_type);
    if (shape_type == ColliderShapeType::kSegment ||
        shape_type == ColliderShapeType::kCone) {
        return remove();
    }
    const glm::quat rotation = predicted_local_entity_.rotation;
    const glm::vec3 center = predicted_local_entity_.position +
        rotation * from_kernel_vec3(collider_template->center);
    if (prediction_local_hitbox_collider_id_ != 0u &&
        prediction_local_hitbox_template_id_ == collider_template->template_id &&
        prediction_physics_world_->set_object_transform(
            prediction_local_hitbox_collider_id_, center, rotation)) {
        return true;
    }
    if (prediction_local_hitbox_collider_id_ == 0u) {
        prediction_local_hitbox_collider_id_ = next_prediction_proxy_collider_id_++;
    }
    physics::CollisionObjectDescriptor object{};
    object.identity.entity_net_id = local_player_net_id_;
    object.identity.collider_id = prediction_local_hitbox_collider_id_;
    // As sync_client_render_colliders files other actors: every query that
    // must not see the local player -- its movement, its own shots, its
    // throws -- already leaves out kDamageable or ignores its net id.
    object.identity.kind = physics::CollisionObjectKind::kActorHitbox;
    object.identity.layer = physics::CollisionLayer::kDamageable;
    object.identity.gameplay_category = collider_template->layer_mask;
    object.shape.type = shape_type == ColliderShapeType::kSphere
        ? physics::CollisionShapeType::kSphere
        : shape_type == ColliderShapeType::kCapsule
            ? physics::CollisionShapeType::kCapsule
            : physics::CollisionShapeType::kBox;
    object.shape.half_extents = collider_template_half_extents(*collider_template);
    object.shape.radius = collider_template_radius(*collider_template);
    object.position = center;
    object.rotation = rotation;
    std::string error;
    if (!prediction_physics_world_->upsert_object(object, &error)) {
        spdlog::error("failed to update the local prediction hitbox: {}", error);
        return remove();
    }
    prediction_local_hitbox_template_id_ = collider_template->template_id;
    return true;
}

void KernelEngine::advance_predicted_projectiles(float fixed_delta_seconds) {
    const auto cost_start = std::chrono::steady_clock::now();
    const bool had_projectiles = std::any_of(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [](const PredictedProjectile& projectile) {
            return !projectile.locally_terminated;
        });
    // How long a projectile hidden in another actor waits for the authority to
    // agree. The despawn trails the local hit by up to a round trip -- this
    // client flies its own shots ahead of the authority -- plus a snapshot
    // interval and some jitter. Past that the authority missed.
    const std::uint64_t actor_hit_confirm_us =
        std::min<std::uint64_t>(
            (network_stats_.rtt_us != 0u ? network_stats_.rtt_us : 100000u) +
                kPredictedActorHitConfirmMarginUs,
            kPredictedActorHitConfirmMaxUs);
    const std::uint32_t actor_hit_confirm_ticks =
        fixed_delta_seconds > 0.0f
            ? static_cast<std::uint32_t>(std::ceil(
                  static_cast<double>(actor_hit_confirm_us) /
                  (static_cast<double>(fixed_delta_seconds) * 1000000.0)))
            : 0u;
    const bool local_hitbox_present =
        had_projectiles && sync_prediction_local_hitbox();
    for (PredictedProjectile& projectile : predicted_projectiles_) {
        // Counted on after it ends too: that is what times its retention.
        projectile.lifetime_elapsed_ticks += 1;
        if (projectile.locally_terminated) {
            continue;
        }
        // No despawn came: the authority's copy flew on. Shown again where it
        // has got to, and not hidden a second time -- that would blink it on
        // every actor it grazes after the one it was wrong about.
        if (projectile.hidden_by_actor_hit &&
            projectile.lifetime_elapsed_ticks >= projectile.actor_hit_reveal_tick) {
            projectile.hidden_by_actor_hit = false;
            projectile.actor_hit_prediction_spent = true;
        }
        projectile.age_ticks += 1;
        // A ground follower is stepped by the solver the authority steps it
        // with, over this client's copy of the same static world. That solver
        // owns what stops it too, so none of the straight-line flight or its
        // collision below applies. Nothing ever corrects it: it is only drawn.
        if (const RuntimeProjectileTemplate* follower_template =
                catalog_runtime_.find_projectile_template(
                    projectile.projectile_template_id);
            follower_template != nullptr &&
            is_ground_following(*follower_template)) {
            if (projectile.hold_ticks > 0u) {
                // Not started on the render timeline yet, so not aged either.
                --projectile.hold_ticks;
                projectile.lifetime_elapsed_ticks -= 1;
                continue;
            }
            if (prediction_physics_world_ != nullptr &&
                glm::dot(projectile.initial_velocity, projectile.initial_velocity) >
                    0.0f) {
                ground_follow::State state{projectile.position, false};
                const ground_follow::StepResult step = ground_follow::step(
                    *prediction_physics_world_,
                    area_ground_follow_config(
                        follower_template->area_ground_follow,
                        projectile.initial_velocity,
                        follower_template->area_motion_collision_mask),
                    fixed_delta_seconds,
                    &state);
                projectile.position = state.position;
                projectile.velocity = step.velocity;
                if (state.parked) {
                    projectile.spawn_position = state.position;
                    projectile.initial_velocity = glm::vec3{0.0f};
                    projectile.velocity = glm::vec3{0.0f};
                }
            }
            if (projectile.ends_on_lifetime && projectile.max_lifetime_ticks > 0u &&
                projectile.lifetime_elapsed_ticks >= projectile.max_lifetime_ticks) {
                projectile.locally_terminated = true;
            }
            continue;
        }
        const float projectile_age_duration =
            static_cast<float>(projectile.age_ticks) * fixed_delta_seconds;
        const glm::vec3 next_position = projectile_position_at(
            projectile.spawn_position,
            projectile.initial_velocity,
            projectile.motion_model,
            projectile.gravity,
            projectile_age_duration);
        const glm::vec3 next_velocity = projectile_velocity_at(
            projectile.initial_velocity,
            projectile.motion_model,
            projectile.gravity,
            projectile_age_duration);

        // Hybrid belongs here too, not just local-predicted. Both modes are
        // told to predict the flight, and a mode that predicts where a
        // projectile goes but not what stops it is worse than one that predicts
        // nothing: it draws the projectile straight through the wall it was
        // about to hit and then lets the authoritative despawn take it away,
        // which reads as the impact happening in the wrong place. Server-
        // snapshot-only is the one mode with no local path to predict from.
        if (projectile.sync_mode !=
            KernelProjectileSyncMode_ServerSnapshotOnly) {
            if (prediction_physics_world_ == nullptr) {
                if (!predicted_projectile_collision_warning_emitted_) {
                    spdlog::warn(
                        "local deterministic projectile collision prediction "
                        "is unavailable without a prediction physics world");
                    predicted_projectile_collision_warning_emitted_ = true;
                }
            } else {
                // The one projectile reader that cannot take the catalog's
                // runtime form: further down it reads the raw
                // projectile_impact_trigger, and the runtime form compiles that
                // into a binding instead of keeping the trigger definition. It
                // reads the templates the catalog was loaded from, which are
                // filled in the same load and are not reset either.
                const KernelProjectileTemplateDefinition* projectile_template =
                    find_projectile_template(
                        projectile_templates_, projectile.projectile_template_id);
                const KernelColliderTemplateDefinition* collider_template =
                    projectile_template == nullptr
                        ? nullptr
                        : find_collider_template(
                              collider_templates_,
                              projectile_template->mechanics.collider_template_id);
                if (projectile_template != nullptr &&
                    collider_template != nullptr) {
                    ProjectileState collision_spec{};
                    collision_spec.collision_query_mode =
                        to_projectile_collision_query_mode(
                            projectile_template->mechanics.collision_query_mode);
                    collision_spec.collision_geometry =
                        projectile_collision_geometry_from_template(
                            *collider_template);
                    collision_spec.has_collision_geometry = true;

                    physics::CollisionQueryFilter filter{};
                    filter.collision_mask =
                        physics::collision_layer_bit(
                            physics::CollisionLayer::kTerrain) |
                        physics::collision_layer_bit(
                            physics::CollisionLayer::kStaticObstacle);
                    filter.object_kind_mask =
                        (1u << static_cast<std::uint32_t>(
                             physics::CollisionObjectKind::kTerrain)) |
                        (1u << static_cast<std::uint32_t>(
                             physics::CollisionObjectKind::kStaticObstacle));
                    const std::vector<physics::CollisionHit> hits =
                        query_projectile_collision_hits(
                            *prediction_physics_world_,
                            collision_spec,
                            projectile.position,
                            next_position,
                            filter);
                    // Into another actor before anything in the world: hidden
                    // there, where the player sees it strike, instead of
                    // flying on through the body until the despawn comes back.
                    // Only our own shot, which is fired at what this client
                    // draws, and only one the authority destroys on its first
                    // hit. It keeps flying underneath (see the reveal above);
                    // the damage stays the authority's.
                    //
                    // Everyone else's -- an agent's, another player's -- is
                    // tried against the local player alone. Those are flown on
                    // the prediction timeline too, the one the local player is
                    // drawn on, so the two meet at the tick the authority's
                    // meet; the other actors are drawn in the past and would
                    // put the hit in the wrong place.
                    const std::uint32_t actor_hit_mask =
                        projectile_template->mechanics.collision_mask &
                        (KERNEL_COLLISION_MASK_ACTOR | KERNEL_COLLISION_LAYER_LIMB);
                    const bool own_projectile =
                        local_client_peer_id_ != 0u &&
                        projectile.owner_peer == local_client_peer_id_;
                    if (!projectile.hidden_by_actor_hit &&
                        !projectile.actor_hit_prediction_spent &&
                        actor_hit_mask != 0u &&
                        local_client_peer_id_ != 0u &&
                        (own_projectile || local_hitbox_present) &&
                        projectile_template->mechanics.projectile_type ==
                            KernelProjectileType_Standard &&
                        projectile_template->mechanics.hit_response ==
                            KernelProjectileHitResponse_Destroy) {
                        physics::CollisionQueryFilter actor_filter =
                            collision_filter_from_mask(actor_hit_mask);
                        if (own_projectile) {
                            actor_filter.ignored_entity_net_id = local_player_net_id_;
                        }
                        std::vector<physics::CollisionHit> actor_hits =
                            query_projectile_collision_hits(
                                *prediction_physics_world_,
                                collision_spec,
                                projectile.position,
                                next_position,
                                actor_filter);
                        if (!own_projectile) {
                            actor_hits.erase(
                                std::remove_if(
                                    actor_hits.begin(),
                                    actor_hits.end(),
                                    [this](const physics::CollisionHit& hit) {
                                        return hit.identity.entity_net_id !=
                                            local_player_net_id_;
                                    }),
                                actor_hits.end());
                        }
                        if (!actor_hits.empty() &&
                            (hits.empty() ||
                             actor_hits.front().distance < hits.front().distance)) {
                            projectile.hidden_by_actor_hit = true;
                            projectile.actor_hit_reveal_tick =
                                projectile.lifetime_elapsed_ticks +
                                actor_hit_confirm_ticks;
                        }
                    }
                    if (!hits.empty()) {
                        // Unless the template opts in, the authority does not
                        // let an area effect touch whoever fired it:
                        // simulate_area_effects hands its overlap query
                        // ignored_entity_net_id = shooter_net_id, and a spawn
                        // chain carries that shooter forward, so a rocket and
                        // the explosion it spawns are filtered against the same
                        // actor. Predicting a self-impulse the authority will
                        // not apply predicts a push no snapshot can confirm,
                        // and the next owner snapshot -- which overwrites the
                        // predicted velocity outright rather than replaying
                        // this -- would yank it back. owner_peer is the
                        // shooter's peer on both spawn paths, which is all it
                        // takes to recognise one of ours.
                        const bool self_impulse_filtered_by_authority =
                            local_client_peer_id_ != 0u &&
                            projectile.owner_peer == local_client_peer_id_ &&
                            projectile_template->mechanics.area_effect
                                    .hit_instigator == 0u;
                        if (!self_impulse_filtered_by_authority &&
                            projectile_template->mechanics.projectile_type ==
                                KernelProjectileType_AreaEffect &&
                            projectile_template->mechanics.projectile_impact_trigger
                                    .struct_size >=
                                sizeof(KernelActionTriggerDefinition)) {
                            const glm::vec3 local_actor_position =
                                predicted_local_entity_.position;
                            const glm::vec3 radial = local_actor_position -
                                hits.front().position;
                            const float radial_length = glm::length(radial);
                            const float area_radius =
                                projectile_template->mechanics.area_effect.radius;
                            const std::uint32_t action_count =
                                projectile_template->mechanics.projectile_impact_trigger
                                    .action_count;
                            if (radial_length > 0.0001f &&
                                radial_length <= area_radius) {
                                const auto replicated = std::find_if(
                                    client_replicated_entities_.begin(),
                                    client_replicated_entities_.end(),
                                    [this](const ClientReplicatedEntity& candidate) {
                                        return candidate.net_id == local_player_net_id_;
                                    });
                                const KernelEntityTemplateDefinition* local_template =
                                    nullptr;
                                if (replicated != client_replicated_entities_.end()) {
                                    const auto found_local_template = std::find_if(
                                        entity_templates_.begin(),
                                        entity_templates_.end(),
                                        [replicated](const KernelEntityTemplateDefinition& candidate) {
                                            return candidate.actor_template_id ==
                                                replicated->actor_template_id;
                                        });
                                    if (found_local_template != entity_templates_.end()) {
                                        local_template = &*found_local_template;
                                    }
                                }
                                const float resistance = local_template == nullptr
                                    ? 0.0f
                                    : local_template->force_resistance;
                                for (std::uint32_t action_index = 0u;
                                     action_index < (action_count == 0u ? 1u : action_count);
                                     ++action_index) {
                                    KernelActionDefinition action{};
                                    const KernelActionTriggerDefinition& trigger =
                                        projectile_template->mechanics.projectile_impact_trigger;
                                    if (action_count == 0u) {
                                        action.action_type = trigger.action_type;
                                        action.target_source = trigger.target_source;
                                        action.direction_source = trigger.direction_source;
                                        action.impulse_strength = trigger.impulse_strength;
                                        action.impulse_direction = trigger.impulse_direction;
                                        action.impulse_lockout_ticks = trigger.impulse_lockout_ticks;
                                        action.impulse_strength_mode = trigger.impulse_strength_mode;
                                        action.impulse_strength_vertical = trigger.impulse_strength_vertical;
                                        action.impulse_flags = trigger.impulse_flags;
                                    } else {
                                        action = trigger.actions[action_index];
                                    }
                                    if (action.action_type !=
                                            KernelEntityTriggerActionType_ApplyImpulse ||
                                        action.target_source !=
                                            KernelEntityRefSource_EventTarget ||
                                        !impulse_strength_is_authorable(
                                            action.impulse_strength_mode,
                                            action.impulse_strength,
                                            action.impulse_strength_vertical) ||
                                        impulse_effective_strength(
                                            action.impulse_strength_mode,
                                            action.impulse_strength,
                                            action.impulse_strength_vertical) <=
                                            resistance) {
                                        continue;
                                    }
                                    // Whatever the authority will resolve the
                                    // source to, resolved the same way here.
                                    // A subject direction that came out zero
                                    // means the field is not travelling, which
                                    // the catalog loader refuses to author, so
                                    // treating it as "nothing to predict" is
                                    // belt and braces rather than a fallback
                                    // with its own behaviour.
                                    glm::vec3 direction = glm::normalize(radial);
                                    if (action.direction_source ==
                                        KernelEventVec3Source_Literal) {
                                        direction = glm::vec3{
                                            action.impulse_direction.x,
                                            action.impulse_direction.y,
                                            action.impulse_direction.z};
                                    } else if (
                                        action.direction_source ==
                                        KernelEventVec3Source_SubjectDirection) {
                                        if (glm::length(projectile.initial_velocity) <=
                                            0.0001f) {
                                            continue;
                                        }
                                        direction = glm::normalize(
                                            projectile.initial_velocity);
                                    }
                                    const glm::vec3 impulse =
                                        impulse_velocity_delta(
                                            action.impulse_strength_mode,
                                            glm::normalize(direction),
                                            action.impulse_strength,
                                            action.impulse_strength_vertical);
                                    predicted_local_entity_.velocity = velocity_after_impulse(
                                        action.impulse_flags, predicted_local_entity_.velocity, impulse);
                                    predicted_local_motion_velocity_ = velocity_after_impulse(
                                        action.impulse_flags, predicted_local_motion_velocity_, impulse);
                                    predicted_character_state_.velocity = velocity_after_impulse(
                                        action.impulse_flags, predicted_character_state_.velocity, impulse);
                                    predicted_character_state_.ground_state =
                                        physics::CharacterGroundState::kAirborne;
                                    predicted_character_state_.supporting_identity = {};
                                    if (action.impulse_lockout_ticks > 0u) {
                                        predicted_impulse_lockout_until_tick_ =
                                            predicted_character_tick_ +
                                            action.impulse_lockout_ticks;
                                        predicted_impulse_lockout_armed_tick_ =
                                            predicted_character_tick_;
                                        predicted_impulse_lockout_recovering_ =
                                            false;
                                        predicted_impulse_is_knockback_ = true;
                                        predicted_jump_flight_ = WeaponJump{};
                                    }
                                    break;
                                }
                            }
                        }
                        projectile.position = hits.front().position;
                        projectile.velocity = glm::vec3{0.0f, 0.0f, 0.0f};
                        // An area effect that meets the world is parked by the
                        // authority, not destroyed by it -- simulate_area_effects
                        // still owns when it ends -- so terminating it here
                        // would blink out a field the next snapshot still has.
                        // Zeroing initial_velocity parks it the same way the
                        // authority does.
                        if (projectile_template->mechanics.projectile_type ==
                            KernelProjectileType_AreaEffect) {
                            // And only if the template said the world stops
                            // it. One that did not is advanced straight
                            // through terrain by the authority, so parking it
                            // here would invent a stop no snapshot agrees
                            // with.
                            if (projectile_template->mechanics.area_effect
                                    .motion_collision_mask == 0u) {
                                projectile.position = next_position;
                                projectile.velocity = next_velocity;
                                continue;
                            }
                            projectile.spawn_position = projectile.position;
                            projectile.initial_velocity =
                                glm::vec3{0.0f, 0.0f, 0.0f};
                            projectile.age_ticks = 0;
                            continue;
                        }
                        projectile.locally_terminated = true;
                        continue;
                    }
                }
            }
        }

        projectile.position = next_position;
        projectile.velocity = next_velocity;
        // Ended here, on this client's own timeline, the tick the authority
        // ends it -- not a round trip later when its despawn arrives. Hidden
        // rather than erased, the way a wall hit is: the despawn still has to
        // find it, or it would be held for the world timeline and the snapshot
        // copy drawn in its place.
        if (projectile.ends_on_lifetime && projectile.max_lifetime_ticks > 0u &&
            projectile.lifetime_elapsed_ticks >= projectile.max_lifetime_ticks) {
            projectile.locally_terminated = true;
        }
    }
    const std::uint32_t ended_retention_ticks =
        fixed_delta_seconds > 0.0f
            ? static_cast<std::uint32_t>(std::ceil(
                  kPredictedProjectileEndedRetentionSeconds / fixed_delta_seconds))
            : 0u;
    predicted_projectiles_.erase(
        std::remove_if(
            predicted_projectiles_.begin(),
            predicted_projectiles_.end(),
            [ended_retention_ticks](const PredictedProjectile& projectile) {
                if (projectile.max_lifetime_ticks == 0u) {
                    return false;
                }
                if (projectile.ends_on_lifetime) {
                    return projectile.lifetime_elapsed_ticks >=
                           projectile.max_lifetime_ticks + ended_retention_ticks;
                }
                return !projectile.locally_terminated &&
                       projectile.age_ticks >= projectile.max_lifetime_ticks;
            }),
        predicted_projectiles_.end());
    if (had_projectiles) {
        benchmark_stats_.projectile_solver_cost_us +=
            std::max<std::uint64_t>(1, elapsed_cost_us(cost_start));
    }
}

// The tick the world timeline is drawn at, given the server's present: the
// same interpolation delay render_target_server_time_us puts the actors behind.
std::uint32_t KernelEngine::ground_follower_render_tick(
    std::uint32_t server_now_tick) const {
    const std::uint32_t interpolation_delay_ticks = tick_for_time_us(
        interpolation_delay_us(), tick_loop_.fixed_delta_seconds());
    return server_now_tick > interpolation_delay_ticks
        ? server_now_tick - interpolation_delay_ticks
        : 0u;
}

std::uint32_t KernelEngine::local_prediction_server_tick(
    std::uint32_t snapshot_tick) const {
    std::uint32_t estimate = tick_loop_.current_tick();
    if (has_client_clock_sync_) {
        const std::uint64_t server_time_us =
            offset_time_us(client_local_time_us_, client_clock_offset_us_);
        estimate = tick_for_time_us(server_time_us, tick_loop_.fixed_delta_seconds());
    }
    return std::max(estimate, snapshot_tick);
}

std::uint32_t KernelEngine::rewind_tick_for_input(
    const QueuedInput& queued_input) const {
    return tick_for_time_us(
        compensated_action_time_us(queued_input),
        tick_loop_.fixed_delta_seconds());
}

std::uint64_t KernelEngine::entity_id_for_net_id(NetId net_id) {
    if (net_id == 0) {
        return 0;
    }
    auto found = entity_ids_by_net_id_.find(net_id);
    if (found != entity_ids_by_net_id_.end()) {
        return found->second;
    }
    const std::uint64_t entity_id = next_entity_id_++;
    entity_ids_by_net_id_.emplace(net_id, entity_id);
    return entity_id;
}

std::uint64_t KernelEngine::allocate_predicted_entity_id() {
    return next_predicted_entity_id_++;
}

bool KernelEngine::has_predicted_projectile_net_id(NetId net_id) const {
    if (net_id == 0) {
        return false;
    }
    return std::any_of(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [net_id](const PredictedProjectile& projectile) {
            return projectile.bound && projectile.net_id == net_id;
        });
}

KernelEngine::PredictedProjectile* KernelEngine::find_unspawned_prediction(
    PeerId owner_peer,
    std::uint32_t action_instance_id,
    std::uint16_t commit_index,
    std::uint8_t burst_index) {
    if (action_instance_id == 0) {
        return nullptr;
    }
    auto found = std::find_if(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [&](const PredictedProjectile& projectile) {
            return projectile.net_id == 0 &&
                   projectile.owner_peer == owner_peer &&
                   projectile.action_instance_id == action_instance_id &&
                   projectile.commit_index == commit_index &&
                   projectile.burst_index == burst_index;
        });
    return found == predicted_projectiles_.end() ? nullptr : &(*found);
}

KernelEngine::PredictedProjectile* KernelEngine::find_sole_unspawned_prediction(
    PeerId owner_peer,
    std::uint32_t action_instance_id) {
    if (action_instance_id == 0) {
        return nullptr;
    }
    PredictedProjectile* sole = nullptr;
    for (PredictedProjectile& projectile : predicted_projectiles_) {
        if (projectile.net_id != 0 || projectile.owner_peer != owner_peer ||
            projectile.action_instance_id != action_instance_id) {
            continue;
        }
        if (sole != nullptr) {
            return nullptr;
        }
        sole = &projectile;
    }
    return sole;
}

KernelEngine::PredictedProjectile* KernelEngine::find_predicted_projectile_by_net_id(
    NetId net_id) {
    if (net_id == 0) {
        return nullptr;
    }
    auto found = std::find_if(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [net_id](const PredictedProjectile& projectile) {
            return projectile.net_id == net_id;
        });
    return found == predicted_projectiles_.end() ? nullptr : &(*found);
}

bool KernelEngine::has_projectiles_of_commit(
    PeerId owner_peer,
    std::uint32_t action_instance_id,
    std::uint16_t commit_index) const {
    return std::any_of(
        predicted_projectiles_.begin(),
        predicted_projectiles_.end(),
        [&](const PredictedProjectile& projectile) {
            return projectile.owner_peer == owner_peer &&
                   projectile.action_instance_id == action_instance_id &&
                   projectile.commit_index == commit_index;
        });
}

// Grows with the world. A fixed 2048 dropped about 600 commands a tick from a
// 1300-agent world (an input and a state per agent, plus turns), always from
// the agents that sent last, so the same few hundred lost their input every
// tick and coasted.
std::size_t KernelEngine::simulation_command_capacity() const {
    return simulation::CommandQueue::kDefaultCapacity +
        simulation::CommandQueue::kPerEntityCapacity *
            world_.registry().view<NetworkIdentity>().size();
}

bool KernelEngine::enqueue_simulation_command(const simulation::Command& command) {
    const std::size_t capacity = simulation_command_capacity();
    if (!command_queue_.enqueue(command, capacity)) {
        ++rejected_simulation_command_count_;
        return false;
    }

    // The same three quarters of capacity the fixed threshold was of 2048.
    const std::size_t warning_threshold = capacity *
        simulation::CommandQueue::kWarningThreshold /
        simulation::CommandQueue::kDefaultCapacity;
    const std::size_t queue_depth = command_queue_.size();
    if (queue_depth >= warning_threshold &&
        (command_queue_capacity_warning_count_ == 0 ||
         tick_loop_.current_tick() - last_command_queue_capacity_warning_tick_ >=
             120)) {
        ++command_queue_capacity_warning_count_;
        last_command_queue_capacity_warning_tick_ = tick_loop_.current_tick();
        spdlog::warn(
            "[NetworkExample] simulation command queue depth={} warning_threshold={} "
            "capacity={} rejected_count={}",
            queue_depth,
            warning_threshold,
            capacity,
            rejected_simulation_command_count_);
    }
    return true;
}

std::size_t KernelEngine::drain_simulation_commands() {
    const auto commands = command_queue_.commands();
    last_simulation_command_queue_depth_ = commands.size();

    std::size_t processed_count = 0;
    simulation::Dispatcher dispatcher;
    for (const simulation::Command& command : commands) {
        const simulation::CommandResult result = dispatcher.dispatch(*this, command);
        rpc_dispatcher_.complete_simulation_command(
            command.completion_token,
            command.id,
            result);
        if (!result.ok) {
            ++failed_simulation_command_count_;
        }
        ++processed_count;
    }
    command_queue_.clear();
    last_simulation_command_processed_count_ = processed_count;
    return processed_count;
}

void KernelEngine::record_simulation_tick_cost(
    std::uint64_t cost_us,
    std::size_t queue_depth,
    std::size_t processed_command_count) {
    last_simulation_tick_cost_us_ = std::max<std::uint64_t>(cost_us, 1);
    if (simulation_tick_cost_sample_count_ <
        simulation_tick_cost_samples_us_.size()) {
        ++simulation_tick_cost_sample_count_;
    } else {
        simulation_tick_cost_sample_sum_us_ -=
            simulation_tick_cost_samples_us_[simulation_tick_cost_sample_index_];
    }
    simulation_tick_cost_samples_us_[simulation_tick_cost_sample_index_] =
        last_simulation_tick_cost_us_;
    simulation_tick_cost_sample_sum_us_ += last_simulation_tick_cost_us_;
    simulation_tick_cost_sample_index_ =
        (simulation_tick_cost_sample_index_ + 1) %
        simulation_tick_cost_samples_us_.size();
    average_simulation_tick_cost_us_ =
        simulation_tick_cost_sample_sum_us_ / simulation_tick_cost_sample_count_;

    const auto fixed_delta_us = static_cast<std::uint64_t>(
        std::max(1.0, static_cast<double>(tick_loop_.fixed_delta_seconds()) *
                          1'000'000.0));
    const std::uint64_t default_threshold_us =
        std::min<std::uint64_t>(8000, std::max<std::uint64_t>(1, fixed_delta_us / 4));
    const std::uint64_t threshold_us =
        simulation_tick_cost_warning_threshold_us_ == 0
            ? default_threshold_us
            : simulation_tick_cost_warning_threshold_us_;
    if (average_simulation_tick_cost_us_ >= threshold_us &&
        (simulation_tick_cost_warning_count_ == 0 ||
         tick_loop_.current_tick() - last_simulation_tick_cost_warning_tick_ >=
             120)) {
        ++simulation_tick_cost_warning_count_;
        last_simulation_tick_cost_warning_tick_ = tick_loop_.current_tick();
        spdlog::warn(
            "[NetworkExample] simulation tick avg_cost_us={} last_cost_us={} "
            "threshold_us={} queue_depth={} processed_commands={}",
            average_simulation_tick_cost_us_,
            last_simulation_tick_cost_us_,
            threshold_us,
            queue_depth,
            processed_command_count);
    }
}

void KernelEngine::finalize_simulated_projectile_destructions(
    std::size_t first_event,
    std::size_t last_event,
    const std::vector<NetId>& actors_before_tick) {
    const std::size_t capped_last = std::min(last_event, events_.size());
    std::unordered_set<NetId> finalized_projectiles;
    for (std::size_t index = first_event; index < capped_last; ++index) {
        const KernelEvent& event = events_[index];
        if (event.type != KernelEventType_EntityDestroyed ||
            event.code != KernelDespawnReason_Destroyed ||
            std::binary_search(
                actors_before_tick.begin(), actors_before_tick.end(), event.net_id) ||
            !finalized_projectiles.insert(event.net_id).second) {
            continue;
        }

        if (config_.mode == KernelMode_ListenServer) {
            const bool was_relevant =
                local_listen_session_.relevant_entities.erase(event.net_id) > 0;
            const bool was_out_of_range =
                local_listen_session_.out_of_range_projectiles.erase(event.net_id) > 0;
            if ((was_relevant || was_out_of_range) &&
                listen_server_transport_ != nullptr) {
                send_entity_despawn(
                    kLocalListenPeerId,
                    event.net_id,
                    KernelDespawnReason_Destroyed);
            }
        }
        for (PeerSession& session : peer_sessions_) {
            const bool was_relevant =
                session.relevant_entities.erase(event.net_id) > 0;
            const bool was_out_of_range =
                session.out_of_range_projectiles.erase(event.net_id) > 0;
            if (was_relevant || was_out_of_range) {
                send_entity_despawn(
                    session.peer,
                    event.net_id,
                    KernelDespawnReason_Destroyed);
            }
        }
        lifecycle_events_.push_back(KernelEntityLifecycleEvent{
            KernelEntityLifecycleEventType_Destroyed,
            tick_loop_.current_tick(),
            event.net_id,
            KernelDespawnReason_Destroyed,
            static_cast<std::uint16_t>(EntityType::kProjectile),
            static_cast<std::uint16_t>(ActorType::kUnknown),
            0,
        });
    }
}

void KernelEngine::update_legged_locomotion(
    const std::vector<QueuedInput>& movement_inputs,
    float fixed_delta_seconds) {
    std::unordered_set<NetId> active_locomotion_entities;
    const auto view = world_.registry().view<NetworkIdentity, Transform>();
    for (const entt::entity entity : view) {
        std::uint32_t template_id = 0u;
        if (world_.registry().all_of<EntityTemplateRef>(entity)) {
            template_id = world_.registry()
                .get<EntityTemplateRef>(entity)
                .entity_template_id;
        } else if (world_.registry().all_of<ActorTemplateRef>(entity)) {
            template_id = world_.registry()
                .get<ActorTemplateRef>(entity)
                .actor_template_id;
        }
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(entity_templates_, template_id);
        if (entity_template == nullptr ||
            entity_template->skeleton.struct_size <
                sizeof(KernelSkeletonBindingDefinition)) {
            continue;
        }

        const NetId net_id = view.get<NetworkIdentity>(entity).net_id;
        Transform& transform = view.get<Transform>(entity);
        active_locomotion_entities.insert(net_id);
        auto [state, inserted] = locomotion_states_.try_emplace(net_id);
        if (inserted) {
            const glm::vec3 forward =
                transform.rotation * glm::vec3{0.0f, 0.0f, 1.0f};
            const float initial_yaw = std::atan2(forward.x, forward.z);
            if (!initialize_locomotion_state(
                    entity_template->skeleton,
                    initial_yaw,
                    &state->second)) {
                locomotion_states_.erase(state);
                continue;
            }
        }

        const QueuedInput* entity_input = nullptr;
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        for (const QueuedInput& candidate : movement_inputs) {
            if (candidate.controlled_net_id != net_id ||
                (entity_input != nullptr &&
                 candidate.input.input_seq <= entity_input->input.input_seq)) {
                continue;
            }
            entity_input = &candidate;
        }
        if (entity_input == nullptr) {
            for (const QueuedInput& candidate : movement_inputs) {
                if (candidate.controlled_net_id != 0u ||
                    candidate.owner_peer != identity.owner_peer ||
                    (entity_input != nullptr &&
                     candidate.input.input_seq <= entity_input->input.input_seq)) {
                    continue;
                }
                entity_input = &candidate;
            }
        }
        const KernelVec2 move_input = entity_input == nullptr
            ? KernelVec2{}
            : entity_input->input.move;
        // The rotation below is rewritten from root_yaw_radians every tick, so
        // one that differs from it was set from outside since -- the AI facing
        // a target it stands next to. Standing still, that is the heading to
        // turn to; without this the overwrite discarded it and a legged agent
        // never turned in place.
        {
            const glm::vec3 forward =
                transform.rotation * glm::vec3{0.0f, 0.0f, 1.0f};
            (void)turn_locomotion_toward_heading(
                entity_template->skeleton,
                move_input,
                std::atan2(forward.x, forward.z),
                entity_template->movement.max_yaw_degrees_per_second,
                fixed_delta_seconds,
                &state->second);
        }
        if (!advance_locomotion_state(
                entity_template->skeleton,
                move_input,
                entity_template->movement.max_yaw_degrees_per_second,
                fixed_delta_seconds,
                &state->second)) {
            // No pose this tick, so nothing to hang limbs on. See
            // materialize_entity_limb_colliders: a stale limb is worse than no
            // limb, because it keeps blocking where the actor no longer is.
            world_.collider_registry().remove_bone_colliders(net_id);
            continue;
        }
        transform.rotation = glm::angleAxis(
            state->second.root_yaw_radians,
            glm::vec3{0.0f, 1.0f, 0.0f});

        const RuntimeSkeletonAsset* skeleton_asset = find_skeleton_asset(
            skeleton_assets_,
            entity_template->skeleton.skeleton_asset_id);
        if (skeleton_asset == nullptr) {
            state->second.pose_valid = false;
            world_.collider_registry().remove_bone_colliders(net_id);
            continue;
        }
        const LocomotionGroundingQuery grounding_query =
            [this, net_id](
                const glm::vec3& origin,
                float max_distance,
                LocomotionGroundingHit* out_hit) {
                if (physics_world_ == nullptr || out_hit == nullptr) {
                    return false;
                }
                physics::RayCastRequest request{};
                request.origin = origin;
                request.direction = glm::vec3{0.0f, -1.0f, 0.0f};
                request.max_distance = max_distance;
                request.filter.collision_mask =
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kTerrain) |
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kStaticObstacle);
                request.filter.ignored_entity_net_id = net_id;
                request.filter.object_kind_mask =
                    (1u << static_cast<std::uint32_t>(
                         physics::CollisionObjectKind::kTerrain)) |
                    (1u << static_cast<std::uint32_t>(
                         physics::CollisionObjectKind::kStaticObstacle));
                physics::CollisionHit hit{};
                if (!physics_world_->ray_cast_closest(request, &hit)) {
                    return false;
                }
                out_hit->position = hit.position;
                out_hit->normal = hit.normal;
                out_hit->supporting_entity_net_id =
                    hit.identity.entity_net_id;
                out_hit->supporting_collider_id = hit.identity.collider_id;
                return true;
            };
        // Body grounding follow, part 1 of 2: settle the body onto the height
        // fit the previous tick computed, BEFORE solving. Applying it after the
        // solve would move the body out from under a pose that was built for the
        // old height, shifting every foot off its foothold by the blend step.
        // (The matching tilt is carried inside the locomotion state and applied
        // by the solve itself, so both corrections lag exactly one tick.)
        //
        // While this is on, locomotion owns y outright. simulate_actor_movement
        // ran earlier this tick and already wrote the controller's own answer
        // into transform.position.y, so the smoothing deliberately starts from
        // the height locomotion last applied instead: blending from the
        // transform would let the controller's answer back in every single tick,
        // and that answer -- terrain sampled under a capsule a few metres wide,
        // for a body standing on a footprint tens of metres across -- is the
        // mismatch this exists to remove. x and z stay the controller's.
        //
        // The controller gets y back the moment no foot is planted, which is
        // what carries a spawn drop-in. Note what that does NOT cover: the
        // foothold rays are long enough to find ground far below, so an actor
        // walking off a ledge rides its feet down the drop rather than falling
        // ballistically. That is the prototype's behaviour and is fine for a
        // walker; anything that needs real airtime needs a grounded test here
        // rather than a foot-planted one.
        const bool locomotion_owns_height =
            entity_template->skeleton.body_follow_speed > 0.0f &&
            state->second.body_follow_valid;
        if (locomotion_owns_height) {
            const float blend = 1.0f - std::exp(
                -entity_template->skeleton.body_follow_speed *
                fixed_delta_seconds);
            const float previous = state->second.has_body_follow_applied_height
                ? state->second.body_follow_applied_height
                : transform.position.y;
            const float settled = std::lerp(
                previous,
                state->second.body_follow_target_height,
                blend);
            if (std::isfinite(settled)) {
                // Velocity is deliberately left alone. It is the controller's
                // own vertical state, and the controller now runs on its own
                // anchor, lands on terrain and integrates gravity there without
                // help. Writing the body's rate into it instead couples two
                // heights that are metres apart by design: the difference
                // between them divided by a tick reads as a ~120 m/s dive, which
                // Jolt duly applies and which slides the actor backwards down
                // the nearest slope.
                transform.position.y = settled;
                state->second.body_follow_applied_height = settled;
                state->second.has_body_follow_applied_height = true;
            }
        } else {
            state->second.has_body_follow_applied_height = false;
        }

        // The leg solve is intentionally decoupled from the character/movement
        // controller: it reads transform.position only as a world anchor for
        // foot placement and never inspects the controller's grounded/landed
        // state (the controller owns whether the body advances).
        if (!solve_legged_locomotion_pose(
                skeleton_asset->skeleton,
                skeleton_asset->bind_pose,
                entity_template->skeleton,
                transform.position,
                entity_template->movement.max_slope_degrees,
                fixed_delta_seconds,
                grounding_query,
                &state->second)) {
            state->second.pose_valid = false;
        }

        // Body grounding follow, part 2 of 2: the solve tilted the root and
        // placed the feet with that exact rotation, so the transform must carry
        // it. Re-deriving a pure-yaw rotation here would both slide the feet and
        // restart the tilt smoothing every tick. Disabled by default, in which
        // case the tilt is identity and physics keeps the transform to itself.
        if (entity_template->skeleton.body_follow_speed > 0.0f &&
            state->second.pose_valid) {
            transform.rotation = state->second.applied_root_rotation;
        }

        // The rig's own colliders, refreshed from the pose that was just solved
        // and composed onto the transform that solve was given -- including the
        // body-follow height applied above and the rotation written back. The
        // next sync_entity_colliders_from_world() is what pushes them into the
        // physics world; this only says where they are.
        materialize_entity_limb_colliders(
            net_id,
            entity_template->skeleton,
            *skeleton_asset,
            state->second);

        // Deliberately records no pose history. The history is sampled at the
        // instant presentation renders, which is a server tick behind the live
        // one this loop solves at; since the follower now reconstructs the same
        // entities a listen server simulates, recording here too would put two
        // time bases in one per-entity buffer and presentation would blend
        // across them. step_follower_locomotion_tick owns it instead. A
        // dedicated server records nothing and needs nothing: with no snapshot
        // buffer there is no instant to interpolate to, and presentation there
        // reads the live pose directly.

        // Publish the steps this tick committed. Both swing endpoints are frozen
        // at lift-off, so one of these fully describes a step and a follower can
        // reproduce it without the terrain, the gait, or the 41 bones.
        std::array<LocomotionStepEvent, KERNEL_MAX_SKELETON_LEGS> committed{};
        const std::uint32_t committed_count = collect_locomotion_step_events(
            state->second,
            tick_loop_.current_tick(),
            committed);
        for (std::uint32_t index = 0u;
             index < std::min<std::uint32_t>(
                 committed_count,
                 static_cast<std::uint32_t>(committed.size()));
             ++index) {
            outgoing_locomotion_steps_.push_back(
                PendingLocomotionStep{net_id, committed[index]});
        }
    }
    // Followed entities keep their history too. This function only knows the
    // entities this kernel simulates, and on a client that set never contains a
    // replicated actor -- so pruning on it alone wiped the follower's history
    // every tick. update_follower_locomotion refills it only on ticks it
    // actually steps, and it steps only when a snapshot advances the target
    // tick, which at a client tick rate above the snapshot rate is roughly half
    // of them. The other half found an empty history, fell back to the newest
    // solved pose, and composed it onto a root interpolated at a different
    // instant -- the exact root/pose time-base split f728035 exists to prevent,
    // reappearing every other frame as feet that jump between two placements.
    // Entries for entities that stop being replicated are dropped here on the
    // tick after update_follower_locomotion releases their follower state.
    std::erase_if(
        skeleton_pose_history_,
        [this, &active_locomotion_entities](const auto& entry) {
            return !active_locomotion_entities.contains(entry.first) &&
                !follower_locomotion_states_.contains(entry.first);
        });
    std::erase_if(
        locomotion_states_,
        [&active_locomotion_entities](const auto& entry) {
            return !active_locomotion_entities.contains(entry.first);
        });
}

void KernelEngine::enqueue_replicated_locomotion_step(
    NetId net_id,
    const LocomotionStepEvent& event) {
    if (net_id == 0u) {
        return;
    }
    pending_follower_steps_.push_back(PendingLocomotionStep{net_id, event});
}

void KernelEngine::update_follower_locomotion() {
    if (!has_client_snapshot_ || client_snapshot_buffer_.empty()) {
        follower_locomotion_states_.clear();
        has_follower_locomotion_tick_ = false;
        // Held steps are deliberately NOT dropped here. A baseline is sent
        // beside the spawn that makes an entity relevant, so it can arrive
        // before that entity's first snapshot does -- discarding it would put
        // back exactly the "legs appear one at a time" symptom the baseline
        // exists to remove. Capped so a client that never receives a snapshot
        // cannot grow the queue without bound.
        constexpr std::size_t kMaxHeldSteps = 256u;
        if (pending_follower_steps_.size() > kMaxHeldSteps) {
            pending_follower_steps_.erase(
                pending_follower_steps_.begin(),
                pending_follower_steps_.begin() +
                    static_cast<std::ptrdiff_t>(
                        pending_follower_steps_.size() - kMaxHeldSteps));
        }
        return;
    }
    // Followed legs live in the snapshot buffer's tick space, not this kernel's:
    // a client's own tick counter is free-running, and the poses have to be
    // stamped with the same ticks the roots are, or presentation would sample
    // the two at different instants and slide every foot.
    const std::uint32_t target_tick =
        client_snapshot_buffer_.back().header.server_tick;
    // A gap in delivery (or a first snapshot) must not turn into a long replay:
    // there is nothing to reconstruct in the missing span anyway, since the
    // steps that happened there were never received.
    constexpr std::uint32_t kMaxCatchUpTicks = 8u;
    if (!has_follower_locomotion_tick_ ||
        static_cast<std::int32_t>(target_tick - follower_locomotion_tick_) >
            static_cast<std::int32_t>(kMaxCatchUpTicks) ||
        static_cast<std::int32_t>(target_tick - follower_locomotion_tick_) < 0) {
        follower_locomotion_tick_ = target_tick > kMaxCatchUpTicks
            ? target_tick - kMaxCatchUpTicks
            : 0u;
        has_follower_locomotion_tick_ = true;
    }
    while (static_cast<std::int32_t>(
               target_tick - follower_locomotion_tick_) > 0) {
        ++follower_locomotion_tick_;
        step_follower_locomotion_tick(follower_locomotion_tick_);
    }

    // Steps that never became applicable are eventually dropped so the queue
    // cannot grow without bound. The measure is how long a step has been held,
    // NOT how old its tick is: a baseline is an already-finished step, so it
    // arrives deliberately ancient, and a tick-age window discards it before
    // the follower reaches a tick on which to apply it. Updates run at the
    // client's tick rate while ticks are stepped only when snapshots arrive, so
    // roughly half of all updates step nothing at all -- which is precisely
    // when a tick-age sweep used to eat the baseline.
    constexpr std::uint32_t kMaxHeldUpdates = 64u;
    for (PendingLocomotionStep& pending : pending_follower_steps_) {
        ++pending.held_updates;
    }
    std::erase_if(
        pending_follower_steps_,
        [](const PendingLocomotionStep& pending) {
            return pending.held_updates > kMaxHeldUpdates;
        });
    std::erase_if(
        follower_locomotion_states_,
        [this](const auto& entry) {
            return std::none_of(
                client_replicated_entities_.begin(),
                client_replicated_entities_.end(),
                [&entry](const ClientReplicatedEntity& replicated) {
                    return replicated.net_id == entry.first;
                });
        });
}

void KernelEngine::step_follower_locomotion_tick(std::uint32_t server_tick) {
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    const std::uint64_t server_time_us =
        tick_time_us(server_tick, fixed_delta_seconds);
    WorldSnapshot stepped_snapshot;
    if (!build_interpolated_snapshot_for_server_time(
            server_time_us,
            &stepped_snapshot)) {
        return;
    }
    for (const EntitySnapshot& entity : stepped_snapshot.entities) {
        // Every entity the client half was told about is reconstructed here,
        // including the ones this kernel also simulates. A listen server used
        // to skip those and present its own authoritative legs instead, which
        // made it the one topology whose rigs were not what a client sees --
        // useless as a stand-in for the dedicated server it is meant to model.
        // The authoritative solve still runs: it owns the transform, the limb
        // colliders and the steps published from here. It just no longer
        // doubles as presentation.
        const auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&entity](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == entity.net_id;
            });
        if (replicated == client_replicated_entities_.end()) {
            continue;
        }
        const std::uint32_t template_id =
            replicated->type == EntityType::kActor
                ? replicated->actor_template_id
                : replicated->entity_template_id;
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(entity_templates_, template_id);
        if (entity_template == nullptr ||
            entity_template->skeleton.struct_size <
                sizeof(KernelSkeletonBindingDefinition)) {
            continue;
        }
        const RuntimeSkeletonAsset* skeleton_asset = find_skeleton_asset(
            skeleton_assets_,
            entity_template->skeleton.skeleton_asset_id);
        if (skeleton_asset == nullptr) {
            continue;
        }

        auto [state, inserted] =
            follower_locomotion_states_.try_emplace(entity.net_id);
        if (inserted) {
            const glm::vec3 forward =
                entity.rotation * glm::vec3{0.0f, 0.0f, 1.0f};
            if (!initialize_locomotion_state(
                    entity_template->skeleton,
                    std::atan2(forward.x, forward.z),
                    &state->second)) {
                follower_locomotion_states_.erase(state);
                continue;
            }
        }

        // A follower reads its heading off the replicated transform: it has no
        // movement input to derive one from, and advance_locomotion_state never
        // runs on this path.
        const glm::vec3 forward = entity.rotation * glm::vec3{0.0f, 0.0f, 1.0f};
        state->second.root_yaw_radians = std::atan2(forward.x, forward.z);

        for (std::size_t index = 0u; index < pending_follower_steps_.size();) {
            const PendingLocomotionStep& pending = pending_follower_steps_[index];
            if (pending.net_id != entity.net_id ||
                static_cast<std::int32_t>(
                    server_tick - pending.event.start_tick) < 0) {
                ++index;
                continue;
            }
            apply_locomotion_step_event(
                entity_template->skeleton,
                pending.event,
                server_tick,
                &state->second);
            pending_follower_steps_.erase(
                pending_follower_steps_.begin() +
                static_cast<std::ptrdiff_t>(index));
        }

        if (!solve_legged_locomotion_follower_pose(
                skeleton_asset->skeleton,
                skeleton_asset->bind_pose,
                entity_template->skeleton,
                entity.position,
                fixed_delta_seconds,
                &state->second)) {
            state->second.pose_valid = false;
            continue;
        }
        record_skeleton_pose_sample(
            server_tick,
            server_time_us,
            state->second.local_pose,
            skeleton_pose_history_capacity(),
            &skeleton_pose_history_[entity.net_id]);
    }
}

void KernelEngine::simulate_tick() {
    const auto tick_cost_start = std::chrono::steady_clock::now();
    const float fixed_delta = tick_loop_.fixed_delta_seconds();
    const std::uint64_t server_time_us =
        tick_time_us(tick_loop_.current_tick(), fixed_delta);
    const std::size_t first_tick_event = events_.size();
    world_.prune_action_graph_batches(tick_loop_.current_tick());
    std::vector<NetId>& actors_before_tick = actors_before_tick_;
    actors_before_tick.clear();
    std::vector<ActionOutcome> action_outcomes;
    const auto actor_view = world_.registry().view<NetworkIdentity, EntityKind>();
    for (const entt::entity entity : actor_view) {
        const EntityKind& kind = actor_view.get<EntityKind>(entity);
        if (kind.type != EntityType::kActor) {
            continue;
        }
        const NetId net_id = actor_view.get<NetworkIdentity>(entity).net_id;
        actors_before_tick.push_back(net_id);
    }
    std::sort(actors_before_tick.begin(), actors_before_tick.end());
    world_.collider_registry().expire_tick_lifetimes();
    EntityLifecycleSystem{}.update_entity_lifetimes(*this);
    const std::size_t queue_depth = command_queue_.size();
    const std::size_t processed_command_count = drain_simulation_commands();
    sync_weapon_loadouts();
    advance_predicted_projectiles(fixed_delta);
    advance_predicted_throws(fixed_delta);
    for (const QueuedInput& pending_input : pending_inputs_) {
        if (pending_input.controlled_net_id != 0) {
            continue;
        }
        damage_pipeline_.ingest_defensive_input(
            pending_input.owner_peer,
            pending_input.input,
            server_time_us,
            compensated_action_time_us(pending_input),
            true);
    }
    sync_entity_colliders_from_world();
    simulate_status_effects(*this, server_time_us);
    settle_status_suspensions(*this);
    MovementSimulationStats movement_stats{};
    std::vector<QueuedInput> movement_inputs =
        build_effective_movement_inputs(server_time_us);
    std::vector<NetId> physics_finalized_actor_net_ids;
    simulate_actor_movement(
        world_,
        movement_inputs,
        fixed_delta,
        tick_loop_.current_tick(),
        &events_,
        &movement_stats,
        session_rules_.actor_blocking_mode,
        &physics_finalized_actor_net_ids);
    update_legged_locomotion(movement_inputs, fixed_delta);
    // Entities that only arrive as snapshots get their legs from replayed steps
    // rather than from the solve above, which never sees them: they are not in
    // this kernel's registry.
    update_follower_locomotion();
    acknowledge_simulated_movement_inputs(movement_inputs);
    benchmark_stats_.grounded_query_count +=
        movement_stats.grounded_query_count;
    benchmark_stats_.grounded_query_cost_us +=
        movement_stats.grounded_query_cost_us;
    benchmark_stats_.kinematic_move_count +=
        movement_stats.kinematic_move_count;
    benchmark_stats_.kinematic_move_cost_us +=
        movement_stats.kinematic_move_cost_us;
    benchmark_stats_.character_move_count +=
        movement_stats.character_move_count;
    benchmark_stats_.character_move_cost_us +=
        movement_stats.character_move_cost_us;
    EntityStateSystem{}.settle_riders(*this);
    ItemGameplaySystem{}.update_carried_props(*this);
    simulate_velocity_movement(world_, fixed_delta);
    sync_entity_colliders_from_world();
    CollisionTriggerSystem{}.update(*this, server_time_us);
    OverlapTriggerSystem{}.update(*this, server_time_us);
    bool released_first_physics_actor = false;
    for (const NetId net_id : physics_finalized_actor_net_ids) {
        released_first_physics_actor =
            pending_first_physics_actors_.erase(net_id) > 0 ||
            released_first_physics_actor;
    }
    for (auto pending = pending_first_physics_actors_.begin();
         pending != pending_first_physics_actors_.end();) {
        const std::optional<entt::entity> pending_entity =
            world_.find_entity(pending->first);
        if (!pending_entity.has_value()) {
            pending = pending_first_physics_actors_.erase(pending);
            continue;
        }
        // The movement pass skips kNone actors, so they never report a
        // finalization; their spawn transform is already the final one.
        if (const MovementState* movement =
                world_.registry().try_get<MovementState>(*pending_entity);
            movement == nullptr ||
            movement->controller_type == MovementState::ControllerType::kNone ||
            // Nor a rider, which is in its mount's seat by now.
            world_.registry().all_of<Riding>(*pending_entity)) {
            pending = pending_first_physics_actors_.erase(pending);
            released_first_physics_actor = true;
            continue;
        }
        if (!pending->second.warning_reported &&
            tick_loop_.current_tick() > pending->second.spawn_tick) {
            spdlog::warn(
                "actor remains hidden before first physics finalization "
                "net_id={} spawn_tick={} current_tick={}",
                pending->first,
                pending->second.spawn_tick,
                tick_loop_.current_tick());
            pending->second.warning_reported = true;
        }
        ++pending;
    }
    // Filled by the weapon pass (a melee swing's impact graph) and the area
    // effect pass alike; drained once, after both, further down.
    std::vector<ActionGraphCommandBatch> action_graph_batches;
    for (const QueuedInput& pending_input : pending_inputs_) {
        const HistoryFrame* rewind_frame = nullptr;
        std::uint32_t rewind_tick = tick_loop_.current_tick();
        if (pending_input.controlled_net_id == 0 &&
            ((pending_input.input.action_intent.action_instance_id != 0u &&
              pending_input.input.action_intent.binding_id ==
                  KernelActionBinding_PrimaryFire) ||
             (pending_input.input.action_input.action_instance_id != 0u &&
              pending_input.input.action_input.held != 0u))) {
            rewind_tick = rewind_tick_for_input(pending_input);
            rewind_frame = history_buffer_.find_frame_clamped(rewind_tick);
            if (rewind_frame != nullptr) {
                rewind_tick = rewind_frame->server_tick;
            }
        }
        const std::vector<QueuedInput> single_input{pending_input};
        simulate_weapons(
            world_,
            single_input,
            WeaponSimulationContext{
                &history_buffer_,
                rewind_frame,
                &damage_pipeline_,
                rewind_tick,
                tick_loop_.current_tick(),
                fixed_delta,
                compensated_action_time_us(pending_input),
                &action_outcomes,
                &action_graph_batches,
                &pending_lock_missiles_},
            &events_);
    }
    simulate_weapons(
        world_,
        {},
        WeaponSimulationContext{
            nullptr,
            nullptr,
            &damage_pipeline_,
            tick_loop_.current_tick(),
            tick_loop_.current_tick(),
            fixed_delta,
            server_time_us,
            &action_outcomes,
            &action_graph_batches,
            &pending_lock_missiles_},
        &events_);
    simulate_charge_contacts(
        world_,
        tick_loop_.current_tick(),
        server_time_us,
        &damage_pipeline_,
        &action_graph_batches);
    remember_damage_source_shooters();
    const std::size_t first_projectile_simulation_event = events_.size();
    simulate_projectiles(
        world_,
        fixed_delta,
        tick_loop_.current_tick(),
        &events_,
        &damage_pipeline_,
        &action_graph_batches);
    simulate_area_effects(
        world_,
        tick_loop_.current_tick(),
        server_time_us,
        &events_,
        &damage_pipeline_,
        &action_graph_batches);
    // One execution point for both producers. A melee swing's impact graph is
    // queued well before this, during the weapon pass, but running it there
    // would execute it against a world the projectile and area passes have not
    // touched yet -- and an impulse applied out of that order is an impulse the
    // movement solver has already moved past.
    for (const ActionGraphCommandBatch& batch : action_graph_batches) {
        (void)execute_action_graph_command_batch(*this, batch, server_time_us);
    }
    // After every graph of this tick, so a strike that comes due now sees the
    // same world as one a graph took now -- and before the drain, so an
    // instant one lands this tick.
    run_due_lock_strikes(server_time_us);
    simulate_beams(
        world_,
        tick_loop_.current_tick(),
        fixed_delta,
        server_time_us,
        &events_,
        &damage_pipeline_);
    // Again before they are destroyed: what simulate_projectiles spawned and
    // what it hit with are about to be gone by the time their damage lands.
    remember_damage_source_shooters();
    finalize_simulated_projectile_destructions(
        first_projectile_simulation_event,
        events_.size(),
        actors_before_tick);
    sync_entity_colliders_from_world();
    const std::vector<ConfirmedDamage> ready_damage =
        damage_pipeline_.drain_ready_damage(
            world_, server_time_us, tick_loop_.current_tick());
    queue_hit_debug_records(ready_damage);
    std::vector<ConfirmedDamage> health_depleted = apply_damage_applications(
        world_,
        ready_damage,
        tick_loop_.current_tick(),
        &events_,
        &applied_damage_);
    EntityLifecycleSystem lifecycle_system;
    lifecycle_system.reclaim_fallen_entities(
        *this, server_time_us, &health_depleted);
    lifecycle_system.process_health_depleted(
        *this, health_depleted, server_time_us);
    lifecycle_system.enter_death_state(*this, health_depleted);
    lifecycle_system.destroy_dead_entities(*this, health_depleted);
    EntityStateSystem{}.settle_riders(*this);
    update_vision_states(fixed_delta);
    // Directors used to be ticked here and their intents executed. Both kinds
    // are game_server's now, driven from its own tick, so the kernel has no
    // director pass at all.
    const std::size_t last_tick_event = events_.size();
    for (std::size_t index = first_tick_event; index < last_tick_event; ++index) {
        if (events_[index].type != KernelEventType_HealthChanged) {
            continue;
        }
        const std::optional<entt::entity> entity =
            world_.find_entity(events_[index].net_id);
        if (entity.has_value() &&
            world_.registry().all_of<EntityKind>(*entity) &&
            world_.registry().get<EntityKind>(*entity).type == EntityType::kProp) {
            queue_prop_state_change(events_[index].net_id);
        }
    }
    finalize_server_action_outcomes(action_outcomes);
    queue_remote_presentation_from_events(
        first_tick_event,
        last_tick_event,
        actors_before_tick);
    if (config_.mode == KernelMode_ListenServer &&
        local_listen_session_.welcomed) {
        flush_local_action_results(&local_listen_session_);
        flush_remote_action_presentation(
            &local_listen_session_,
            pending_server_remote_presentations_);
    }
    for (PeerSession& session : peer_sessions_) {
        if (!session.welcomed) {
            continue;
        }
        flush_local_action_results(&session);
        flush_remote_action_presentation(
            &session,
            pending_server_remote_presentations_);
    }
    pending_server_remote_presentations_.clear();
    broadcast_combat_events(first_tick_event, last_tick_event);
    // Before the snapshot, so the weapon in hand and the inventory it left
    // change on the same tick for a client.
    for (const InventoryContainerRecord* container : item_store_.weapon_containers()) {
        if (const auto owner = world_.find_entity(container->owner_entity_id)) {
            destroy_spent_weapons(*owner, false);
        }
    }
    history_buffer_.write_frame(world_, tick_loop_.current_tick());
    const bool wrote_snapshot =
        released_first_physics_actor ||
        tick_loop_.should_write_snapshot() ||
        !pending_network_gameplay_outcomes_.empty();
    if (wrote_snapshot) {
        publish_snapshot();
    }
    // Before the inventory flush, so a reserve spent or refilled this tick
    // reaches the owner with it.
    write_back_weapon_states();
    flush_inventory_replication();
    flush_prop_state_changes();
    retry_status_effect_states();
    flush_actor_impulses();
    flush_actor_teleports();
    // With the snapshot rather than every tick, which is what
    // LocomotionStepRecord has always said it does: start_tick_delta exists so
    // that a batch can span a snapshot interval. Flushing per tick sent a packet
    // header -- 34 B of it -- for each tick that produced a single step, and
    // left this channel on a cadence the netcode preset does not govern; a
    // server switched to a snapshot every tick now moves both channels, and one
    // at half rate moves neither.
    //
    // The cost is up to one tick of latency on a footfall, against the 133 ms
    // the client already holds every snapshot for. The follower was built for
    // this: update_follower_locomotion is written to be called on ticks that
    // carry no new step.
    if (wrote_snapshot) {
        flush_locomotion_steps();
    }
    flush_network_gameplay_request_outcomes();
    send_due_clock_sync_pings(server_time_us);
    pending_inputs_.clear();
    record_simulation_tick_cost(
        elapsed_cost_us(tick_cost_start),
        queue_depth,
        processed_command_count);
    tick_loop_.advance_tick();
}

bool KernelEngine::is_stationary_marker_projectile(NetId net_id) const {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    const ProjectileState* projectile =
        world_.registry().try_get<ProjectileState>(*entity);
    if (projectile == nullptr) {
        return false;
    }
    const RuntimeProjectileTemplate* projectile_template =
        catalog_runtime_.find_projectile_template(projectile->projectile_template_id);
    return projectile_template != nullptr &&
        projectile_template->projectile_type == ProjectileType::kStandard &&
        projectile_template->speed == 0.0f &&
        projectile_template->collision_mask == KERNEL_COLLISION_MASK_NONE;
}

bool KernelEngine::is_derived_projectile(NetId net_id) const {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value()) {
        return false;
    }
    const ProjectileState* projectile =
        world_.registry().try_get<ProjectileState>(*entity);
    return projectile != nullptr && projectile->derived;
}

WorldSnapshot KernelEngine::build_shared_world_snapshot(
    std::uint32_t server_time_ms) const {
    // last_processed_input_seq is per session; build_relevant_snapshot fills
    // it in for each one.
    WorldSnapshot snapshot = build_world_snapshot(
        world_,
        tick_loop_.current_tick(),
        server_time_ms,
        0u);
    for (EntitySnapshot& entity : snapshot.entities) {
        if (entity.actor_type == ActorType::kPlayer) {
            entity.player_number = player_number_for_peer(entity.owner_peer);
        }
    }
    return snapshot;
}

WorldSnapshot KernelEngine::build_relevant_snapshot(
    const PeerSession& session,
    std::uint32_t server_time_ms) const {
    return build_relevant_snapshot(
        session,
        build_shared_world_snapshot(server_time_ms));
}

WorldSnapshot KernelEngine::build_relevant_snapshot(
    const PeerSession& session,
    const WorldSnapshot& world_snapshot) const {
    const EntitySnapshot* player_entity =
        find_snapshot_entity(world_snapshot, session.player);

    WorldSnapshot filtered;
    filtered.header = world_snapshot.header;
    filtered.header.last_processed_input_seq = session.last_processed_input_seq;
    filtered.entities.reserve(world_snapshot.entities.size());
    for (const EntitySnapshot& entity : world_snapshot.entities) {
        if (is_actor_pending_first_physics(entity.net_id)) {
            continue;
        }
        // Derived projectiles are never introduced to anyone: every client
        // derives them from the root it was sent.
        if (entity.type == EntityType::kProjectile && is_derived_projectile(entity.net_id)) {
            continue;
        }
        if (is_entity_relevant_to_session(session, entity, player_entity)) {
            EntitySnapshot filtered_entity = entity;
            filtered_entity.has_authoritative_movement_state =
                entity.net_id == session.player;
            filtered_entity.has_owner_weapon_state =
                entity.has_owner_weapon_state && entity.net_id == session.player;
            filtered_entity.has_impulse_lockout =
                entity.has_impulse_lockout && entity.net_id == session.player;
            filtered_entity.impulse_lockout_recovering =
                filtered_entity.has_impulse_lockout &&
                entity.impulse_lockout_recovering;
            filtered_entity.has_suspension =
                entity.has_suspension && entity.net_id == session.player;
            filtered_entity.has_hover =
                entity.has_hover && entity.net_id == session.player;
            filtered_entity.has_stamina =
                entity.has_stamina && entity.net_id == session.player;
            filtered_entity.has_slip =
                entity.has_slip && entity.net_id == session.player;
            filtered_entity.in_jump =
                filtered_entity.has_impulse_lockout && entity.in_jump;
            filtered_entity.has_jump_weapon =
                entity.has_jump_weapon && entity.net_id == session.player;
            filtered.entities.push_back(filtered_entity);
        }
    }
    return filtered;
}

WorldSnapshot KernelEngine::build_snapshot_send_set(
    PeerSession& session,
    const WorldSnapshot& relevant_snapshot,
    std::size_t byte_budget) const {
    WorldSnapshot send_snapshot;
    send_snapshot.header = relevant_snapshot.header;
    std::size_t estimated_size = estimate_snapshot_base_packet_size();
    if (byte_budget < estimated_size) {
        return send_snapshot;
    }
    // Counts send sets, not ticks: the sections rotate once per snapshot, and
    // keying the stamps on the server tick would tie their order to a caller
    // that is free to build several send sets for the same tick.
    ++session.snapshot_send_sequence;

    const auto prepare_send_entity =
        [&](const EntitySnapshot& entity) -> std::optional<EntitySnapshot> {
            EntitySnapshot send_entity = entity;
            if (entity.type == EntityType::kProp &&
                (is_dormant_placed_prop(entity.net_id) ||
                 is_anchored_in_flight_prop(entity.net_id))) {
                return std::nullopt;
            }
            // A marker never moves: its spawn record says all there is to
            // say, and the client draws it from that.
            if (entity.type == EntityType::kProjectile &&
                is_stationary_marker_projectile(entity.net_id)) {
                return std::nullopt;
            }
            if (entity.type != EntityType::kProjectile) {
                return send_entity;
            }

            std::uint8_t sync_mode =
                KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
            const std::optional<entt::entity> world_entity =
                world_.find_entity(entity.net_id);
            if (!world_entity.has_value()) {
                return send_entity;
            }
            if (world_.registry().all_of<HomingState>(*world_entity)) {
                sync_mode = to_kernel_projectile_sync_mode(
                    world_.registry().get<HomingState>(*world_entity).sync_mode);
            } else if (world_.registry().all_of<ProjectileState>(*world_entity)) {
                const ProjectileState& projectile =
                    world_.registry().get<ProjectileState>(*world_entity);
                if (const RuntimeProjectileTemplate* projectile_template =
                        catalog_runtime_.find_projectile_template(
                            projectile.projectile_template_id)) {
                    sync_mode = to_kernel_projectile_sync_mode(
                        projectile_template->sync_mode);
                }
            }

            if (sync_mode == KernelProjectileSyncMode_LocalPredictedDeterministic) {
                return std::nullopt;
            }
            if (sync_mode == KernelProjectileSyncMode_HybridDeterministicThenSnapshot) {
                send_entity.state_flags |=
                    kSnapshotStateFlagProjectileHybridCorrection;
            } else {
                send_entity.state_flags &=
                    ~kSnapshotStateFlagProjectileHybridCorrection;
            }
            return send_entity;
        };

    const auto try_add_entity = [&](const EntitySnapshot& entity) -> bool {
        const std::optional<EntitySnapshot> send_entity = prepare_send_entity(entity);
        if (!send_entity.has_value()) {
            return false;
        }
        const std::size_t entity_size = estimate_snapshot_entity_size(*send_entity);
        if (estimated_size + entity_size > byte_budget) {
            return false;
        }
        send_snapshot.entities.push_back(*send_entity);
        estimated_size += entity_size;
        return true;
    };

    // What the receiving player's own position is, for the distance weighting
    // below. Absent only if the player's own record did not survive relevance,
    // in which case every entity falls into the far band and the weighting
    // reduces to whether the entity is mid-action.
    const EntitySnapshot* priority_origin =
        find_snapshot_entity(relevant_snapshot, session.player);

    const auto entity_send_weight = [&](const EntitySnapshot& entity) {
        std::uint64_t weight = 1;
        if (entity.type == EntityType::kActor) {
            weight *= kSnapshotPriorityActorWeight;
        }
        if (entity.type == EntityType::kActor &&
            entity.actor_type == ActorType::kPlayer) {
            weight *= kSnapshotPriorityPlayerWeight;
        }
        if (entity.type == EntityType::kProjectile) {
            weight *= kSnapshotPriorityProjectileWeight;
        }
        if (entity.action_template_id != 0u ||
            entity.action_phase != KernelActionPhase_None) {
            weight *= kSnapshotPriorityActingWeight;
        }
        if (priority_origin != nullptr) {
            const float distance = std::max(
                0.0f,
                glm::length(entity.position - priority_origin->position) -
                    entity_bounding_radius(entity.net_id));
            if (distance <= kSnapshotPriorityNearMeters) {
                weight *= kSnapshotPriorityNearWeight;
            } else if (distance <= kSnapshotPriorityMidMeters) {
                weight *= kSnapshotPriorityMidWeight;
            }
        }
        return weight;
    };

    // One queue over everything the session can see, serving whoever is most
    // overdue for its own share -- how long it has waited multiplied by how much
    // that wait matters. Equal weights reduce this to plain
    // longest-waiting-first.
    //
    // It used to be three passes in a fixed order: actors, then projectiles,
    // then everything else written straight out with no rotation at all. The
    // first pass to fill the budget took all of it, so a crowd of relevant
    // agents meant projectiles and props reached the client at a rate of zero,
    // and the tail had no memory of who it had dropped.
    //
    // Selection order does not have to match the wire: encode_snapshot_packet
    // regroups by section at encode time, so merging the queue leaves the packet
    // format untouched.
    struct SendCandidate {
        bool overdue = false;
        std::uint64_t priority = 0;
        std::uint64_t stamp = 0;
        NetId net_id = 0;
        std::size_t size = 0;
        EntitySnapshot entity;
    };

    // The receiving session's own player is the one record that is never
    // scheduled: local prediction is reconciled against the authoritative state
    // in here, so a snapshot that omits it is a snapshot the client cannot
    // correct itself with.
    for (const EntitySnapshot& entity : relevant_snapshot.entities) {
        if (entity.net_id == session.player) {
            try_add_entity(entity);
        }
    }

    std::vector<SendCandidate> candidates;
    candidates.reserve(relevant_snapshot.entities.size());
    for (const EntitySnapshot& entity : relevant_snapshot.entities) {
        if (entity.net_id == session.player) {
            continue;
        }
        // Resolved once, here, rather than again inside the packing loop. An
        // entity this rejects -- a dormant placed prop, a projectile the client
        // predicts for itself -- is not deliverable at all this snapshot, so it
        // is dropped before the sort instead of sitting permanently overdue at
        // the head of a queue it can never be served from.
        std::optional<EntitySnapshot> prepared = prepare_send_entity(entity);
        if (!prepared.has_value()) {
            continue;
        }
        const auto found = session.last_sent_sequence.find(entity.net_id);
        const std::uint64_t stamp =
            found == session.last_sent_sequence.end() ? 0u : found->second;
        // A never-sent entity carries stamp 0 and therefore the largest wait
        // available, which is what puts newcomers at the front without a
        // special case for them.
        const std::uint64_t wait = session.snapshot_send_sequence - stamp;
        const std::size_t size = estimate_snapshot_entity_size(*prepared);
        candidates.push_back(SendCandidate{
            wait >= kMaxSnapshotsWithoutSend,
            wait * entity_send_weight(entity),
            stamp,
            entity.net_id,
            size,
            std::move(*prepared)});
    }

    // Net id breaks the tie so that a run of equal priorities -- every entity on
    // the first snapshot, all of them unsent and equally weighted -- is ordered
    // by something stable rather than by however the world iterated.
    std::sort(
        candidates.begin(),
        candidates.end(),
        [](const SendCandidate& lhs, const SendCandidate& rhs) {
            if (lhs.overdue != rhs.overdue) {
                return lhs.overdue;
            }
            if (lhs.priority != rhs.priority) {
                return lhs.priority > rhs.priority;
            }
            return lhs.net_id < rhs.net_id;
        });

    // Rebuilt rather than updated in place, so that an entity which has left the
    // relevant set drops its stamp with it. Kept without a stamp of its own, a
    // returning or recycled net id would look freshly served and lose a turn.
    std::unordered_map<NetId, std::uint64_t> next_last_sent;
    next_last_sent.reserve(candidates.size());
    for (SendCandidate& candidate : candidates) {
        // Deliberately not stopping at the first entity that does not fit: a
        // later one may be smaller, and an entity too large for the whole budget
        // must not shut the queue down. The cost is that a large record can be
        // passed over for smaller ones while the budget is nearly full, which is
        // what kMaxSnapshotsWithoutSend is underneath to catch.
        const bool fits = estimated_size + candidate.size <= byte_budget;
        if (fits) {
            send_snapshot.entities.push_back(std::move(candidate.entity));
            estimated_size += candidate.size;
        }
        next_last_sent[candidate.net_id] =
            fits ? session.snapshot_send_sequence : candidate.stamp;
    }
    session.last_sent_sequence = std::move(next_last_sent);
    return send_snapshot;
}

void KernelEngine::update_vision_states(float delta_seconds) {
    std::vector<NetId> stale_configs;
    std::vector<NetId> active_agents;

    for (const auto& [agent_net_id, config] : vision_configs_) {
        const std::optional<entt::entity> entity = world_.find_entity(agent_net_id);
        if (!entity.has_value() ||
            !world_.registry().all_of<NetworkIdentity, EntityKind, Transform>(
                *entity)) {
            stale_configs.push_back(agent_net_id);
            continue;
        }
        const KernelColliderTemplateDefinition* vision_collider =
            config.vision_collider_template_id == 0u
                ? nullptr
                : find_collider_template(
                      collider_templates_,
                      config.vision_collider_template_id);
        if (vision_collider != nullptr &&
            vision_collider->shape_type == KernelColliderShapeType_Cone &&
            (vision_collider->purpose_flags & KernelColliderPurpose_Vision) != 0u) {
            active_agents.push_back(agent_net_id);
        } else {
            vision_states_.erase(agent_net_id);
        }
    }
    for (const NetId stale_net_id : stale_configs) {
        vision_configs_.erase(stale_net_id);
        vision_states_.erase(stale_net_id);
    }

    // Occupants of a building that hides them (shelter_hides_occupants) are
    // nobody's candidate while inside, the way a dormant corpse is not.
    std::unordered_set<NetId> hidden_occupants;
    for (const auto [occupant, identity, sheltered] :
         world_.registry().view<NetworkIdentity, Sheltered>().each()) {
        (void)occupant;
        const std::optional<entt::entity> building =
            world_.find_entity(sheltered.shelter_net_id);
        if (!building.has_value() ||
            !world_.registry().all_of<EntityTemplateRef>(*building)) {
            continue;
        }
        const KernelEntityTemplateDefinition* building_template =
            find_entity_template(
                entity_templates_,
                world_.registry().get<EntityTemplateRef>(*building)
                    .entity_template_id);
        if (building_template != nullptr &&
            building_template->shelter_hides_occupants != 0u) {
            hidden_occupants.insert(identity.net_id);
        }
    }

    // Everything a cone could see, gathered once per tick rather than once per
    // agent: walking the whole registry from every cone made vision
    // agents x entities, 80% of the tick at 1300 agents. Only entities with a
    // vision config are ever candidates, and whether one is hidden or dead does
    // not depend on who is looking, so those checks happen here too.
    //
    // Candidates keep the registry's iteration order, and each cone reads its
    // matches back in that order: the visible lists are capped and the nearest
    // hostile keeps the first of a tie, so a different order would change who
    // an agent sees.
    //
    // The grid is a sorted vector of (cell, candidate) rather than a map of
    // cells, so a tick allocates nothing once the vectors have grown.
    std::vector<VisionCandidate>& vision_candidates = vision_candidates_;
    std::vector<std::pair<std::uint64_t, std::uint32_t>>& candidate_cells =
        vision_candidate_cells_;
    // A position the grid cannot file -- not a number, or too far out to name a
    // cell. Read by every cone, so that it is judged exactly as it was before
    // there was a grid.
    std::vector<std::uint32_t>& unfiled_candidates = vision_unfiled_candidates_;
    vision_candidates.clear();
    candidate_cells.clear();
    unfiled_candidates.clear();
    const auto fileable = [](float meters) {
        return std::isfinite(meters) && std::abs(meters) < 1.0e9f;
    };
    const auto cell_coordinate = [](float meters) {
        return static_cast<std::int64_t>(
            std::floor(meters / kVisionCandidateCellMeters));
    };
    // Offset so that the key orders cells by x, then z, negative coordinates
    // included: one column's cells are a single contiguous run. A fileable
    // coordinate names a cell well inside 32 bits either way.
    const auto cell_key = [](std::int64_t x, std::int64_t z) {
        constexpr std::int64_t kOffset = std::int64_t{1} << 31u;
        return (static_cast<std::uint64_t>(x + kOffset) << 32u) |
            static_cast<std::uint64_t>(z + kOffset);
    };
    if (!active_agents.empty()) {
        auto candidates =
            world_.registry().view<const NetworkIdentity, const EntityKind, const Transform>();
        for (const entt::entity candidate_entity : candidates) {
            const NetworkIdentity& candidate_identity =
                candidates.get<const NetworkIdentity>(candidate_entity);
            const auto candidate_config_iter =
                vision_configs_.find(candidate_identity.net_id);
            if (candidate_config_iter == vision_configs_.end()) {
                continue;
            }
            if (hidden_occupants.contains(candidate_identity.net_id)) {
                continue;
            }
            // A dormant corpse keeps its vision config but is nothing to chase,
            // aim at or count as an ally.
            if (const Health* candidate_health =
                    world_.registry().try_get<Health>(candidate_entity);
                candidate_health != nullptr && candidate_health->max_hp > 0u &&
                candidate_health->hp == 0u) {
                continue;
            }
            // Nor is one nothing can strike: an agent would only fire into it.
            if (status_untargetable(world_, candidate_entity)) {
                continue;
            }
            const glm::vec3 position =
                candidates.get<const Transform>(candidate_entity).position;
            const std::uint32_t index =
                static_cast<std::uint32_t>(vision_candidates.size());
            vision_candidates.push_back(VisionCandidate{
                candidate_identity.net_id,
                &candidate_config_iter->second,
                position});
            if (fileable(position.x) && fileable(position.z)) {
                candidate_cells.emplace_back(
                    cell_key(
                        cell_coordinate(position.x),
                        cell_coordinate(position.z)),
                    index);
            } else {
                unfiled_candidates.push_back(index);
            }
        }
    }
    std::sort(candidate_cells.begin(), candidate_cells.end());
    std::vector<std::uint64_t>& cell_keys = vision_cell_keys_;
    std::vector<std::uint32_t>& cell_starts = vision_cell_starts_;
    std::vector<std::uint32_t>& cell_members = vision_cell_members_;
    cell_keys.clear();
    cell_starts.clear();
    cell_members.clear();
    for (const auto& [key, candidate_index] : candidate_cells) {
        if (cell_keys.empty() || cell_keys.back() != key) {
            cell_keys.push_back(key);
            cell_starts.push_back(static_cast<std::uint32_t>(cell_members.size()));
        }
        cell_members.push_back(candidate_index);
    }
    cell_starts.push_back(static_cast<std::uint32_t>(cell_members.size()));
    const std::size_t occupied_cells = cell_keys.size();
    std::vector<std::uint32_t>& cone_candidates = vision_cone_candidates_;

    for (const NetId agent_net_id : active_agents) {
        const auto config_iter = vision_configs_.find(agent_net_id);
        const std::optional<entt::entity> agent_entity =
            world_.find_entity(agent_net_id);
        if (config_iter == vision_configs_.end() || !agent_entity.has_value()) {
            continue;
        }
        const KernelAgentVisionConfig& config = config_iter->second;
        const KernelColliderTemplateDefinition* vision_collider =
            find_collider_template(
                collider_templates_,
                config.vision_collider_template_id);
        if (vision_collider == nullptr) {
            continue;
        }
        const float cone_range = collider_template_cone_range(*vision_collider);
        const float fov_degrees =
            collider_template_cone_fov_degrees(*vision_collider);
        const EntityKind& agent_kind =
            world_.registry().get<EntityKind>(*agent_entity);
        const Transform& agent_transform =
            world_.registry().get<Transform>(*agent_entity);

        const glm::vec3 configured_forward = from_kernel_vec3(config.local_forward);
        glm::vec3 forward = is_zero_vec3(configured_forward)
            ? agent_transform.rotation * glm::vec3{1.0f, 0.0f, 0.0f}
            : agent_transform.rotation * configured_forward;
        forward.y = 0.0f;
        forward = normalized_or_forward(forward);
        const glm::vec3 origin =
            agent_transform.position +
            agent_transform.rotation * from_kernel_vec3(config.local_origin);

        VisionRuntimeState& runtime_state = vision_states_[agent_net_id];
        const KernelVisionStateView previous = runtime_state.view;
        KernelVisionStateView view{};
        view.struct_size = sizeof(KernelVisionStateView);
        view.agent_net_id = agent_net_id;
        view.entity_type = static_cast<std::uint16_t>(agent_kind.type);
        view.actor_type = static_cast<std::uint8_t>(agent_kind.actor_type);
        view.camp = config.camp;
        view.vision_origin = to_kernel_vec3(origin);
        view.vision_forward = to_kernel_vec3(forward);
        view.vision_collider_template_id = config.vision_collider_template_id;
        if (world_.registry().all_of<Hitbox>(*agent_entity)) {
            view.resolved_collider_template_id =
                world_.registry().get<Hitbox>(*agent_entity).collider_template_id;
        }
        view.last_seen_target = previous.last_seen_target;
        view.last_known_target_position = previous.last_known_target_position;
        view.time_since_last_seen_target =
            previous.last_seen_target == 0
                ? 0.0f
                : previous.time_since_last_seen_target + delta_seconds;
        view.valid = 1u;

        // The cells the cone's range overlaps, padded by a metre so that
        // rounding at the edge of the range can never leave out a candidate
        // the exact distance test below would have kept. When that is more
        // cells than the grid holds, or the range or origin is not a number the
        // grid can bound, every candidate is read instead.
        cone_candidates.clear();
        const float reach = cone_range + 1.0f;
        bool read_every_candidate =
            !fileable(origin.x - reach) || !fileable(origin.x + reach) ||
            !fileable(origin.z - reach) || !fileable(origin.z + reach);
        std::int64_t low_x = 0;
        std::int64_t high_x = -1;
        std::int64_t low_z = 0;
        std::int64_t high_z = -1;
        if (!read_every_candidate) {
            low_x = cell_coordinate(origin.x - reach);
            high_x = cell_coordinate(origin.x + reach);
            low_z = cell_coordinate(origin.z - reach);
            high_z = cell_coordinate(origin.z + reach);
            read_every_candidate =
                (high_x - low_x + 1) * (high_z - low_z + 1) >
                static_cast<std::int64_t>(occupied_cells);
        }
        if (read_every_candidate) {
            for (std::uint32_t index = 0; index < vision_candidates.size(); ++index) {
                cone_candidates.push_back(index);
            }
        } else {
            for (std::int64_t cell_x = low_x; cell_x <= high_x; ++cell_x) {
                const auto first_cell = std::lower_bound(
                    cell_keys.begin(), cell_keys.end(), cell_key(cell_x, low_z));
                const auto end_cell = std::upper_bound(
                    first_cell, cell_keys.end(), cell_key(cell_x, high_z));
                if (first_cell == end_cell) {
                    continue;
                }
                cone_candidates.insert(
                    cone_candidates.end(),
                    cell_members.begin() +
                        cell_starts[first_cell - cell_keys.begin()],
                    cell_members.begin() +
                        cell_starts[end_cell - cell_keys.begin()]);
            }
            cone_candidates.insert(
                cone_candidates.end(),
                unfiled_candidates.begin(),
                unfiled_candidates.end());
            std::sort(cone_candidates.begin(), cone_candidates.end());
        }

        float nearest_hostile_distance_squared =
            std::numeric_limits<float>::max();
        for (const std::uint32_t candidate_index : cone_candidates) {
            const VisionCandidate& candidate = vision_candidates[candidate_index];
            const std::uint8_t relation = classify_agent_relation(
                agent_net_id,
                config.camp,
                candidate.net_id,
                candidate.config->camp);
            if (relation != KernelAgentRelation_Ally &&
                relation != KernelAgentRelation_Hostile &&
                relation != KernelAgentRelation_Neutral) {
                continue;
            }

            glm::vec3 delta = candidate.position - origin;
            delta.y = 0.0f;
            const float distance_squared = glm::dot(delta, delta);
            // The range counts height; the angle below does not. Flattened,
            // a player revived 50 m overhead was seen from 2 m away and chased
            // round underneath. Height goes feet to feet, so the cone's eye
            // does not shave the reach on level ground, and a flyer's level
            // cone keeps the ground under it in view.
            const float rise =
                candidate.position.y - agent_transform.position.y;
            if (distance_squared + rise * rise > cone_range * cone_range) {
                continue;
            }

            bool inside_angle = true;
            if (distance_squared > 0.0001f) {
                const glm::vec3 direction = glm::normalize(delta);
                const float half_fov_radians =
                    fov_degrees * 0.5f *
                    (std::acos(-1.0f) / 180.0f);
                inside_angle = glm::dot(forward, direction) >=
                    std::cos(half_fov_radians);
            }
            if (!inside_angle) {
                continue;
            }

            if (relation == KernelAgentRelation_Hostile) {
                if (view.visible_hostile_count < config.max_visible_hostiles &&
                    view.visible_hostile_count < KERNEL_MAX_VISIBLE_HOSTILES) {
                    view.visible_hostiles[view.visible_hostile_count++] =
                        candidate.net_id;
                }
                if (distance_squared < nearest_hostile_distance_squared) {
                    nearest_hostile_distance_squared = distance_squared;
                    view.current_target_candidate = candidate.net_id;
                    view.relation_to_current_target = KernelAgentRelation_Hostile;
                    view.last_seen_target = candidate.net_id;
                    view.last_known_target_position =
                        to_kernel_vec3(candidate.position);
                    view.time_since_last_seen_target = 0.0f;
                    runtime_state.has_last_seen_target = true;
                }
            } else if (
                relation == KernelAgentRelation_Ally &&
                view.visible_ally_count < config.max_visible_allies &&
                view.visible_ally_count < KERNEL_MAX_VISIBLE_ALLIES) {
                view.visible_allies[view.visible_ally_count++] =
                    candidate.net_id;
            } else if (
                relation == KernelAgentRelation_Neutral &&
                view.visible_neutral_count < config.max_visible_neutrals &&
                view.visible_neutral_count < KERNEL_MAX_VISIBLE_NEUTRALS) {
                view.visible_neutrals[view.visible_neutral_count++] =
                    candidate.net_id;
            }
        }

        runtime_state.view = view;
    }
}

bool KernelEngine::is_entity_relevant_to_session(
    const PeerSession& session,
    const EntitySnapshot& entity,
    const EntitySnapshot* player_entity) const {
    if (entity.net_id == session.player) {
        return true;
    }
    if (entity.type == EntityType::kProjectile) {
        const std::optional<entt::entity> world_entity = world_.find_entity(entity.net_id);
        if (world_entity.has_value() &&
            world_.registry().all_of<NetworkIdentity>(*world_entity) &&
            world_.registry().get<NetworkIdentity>(*world_entity).owner_peer == session.peer) {
            return true;
        }
    }
    if (player_entity == nullptr) {
        return false;
    }

    const float distance = glm::length(entity.position - player_entity->position);
    // To the entity's near edge, not to its origin: see entity_bounding_radius.
    const float effective_distance =
        std::max(0.0f, distance - entity_bounding_radius(entity.net_id));
    // relevant_entities is still last snapshot's set here: sync_session_relevance
    // runs after this, on the snapshot this call helps build.
    const float relevance_distance =
        session.relevant_entities.contains(entity.net_id)
            ? kDefaultEntityRelevanceExitDistanceMeters
            : kDefaultEntityRelevanceDistanceMeters;
    if (effective_distance <= relevance_distance) {
        return true;
    }
    if (entity.type == EntityType::kProjectile &&
        distance <= kDefaultProjectileRelevanceDistanceMeters) {
        const glm::vec3 to_player = player_entity->position - entity.position;
        if (glm::length(entity.velocity) > 0.001f &&
            glm::length(to_player) > 0.001f &&
            glm::dot(glm::normalize(entity.velocity), glm::normalize(to_player)) > 0.5f) {
            return true;
        }
    }
    return false;
}

void KernelEngine::sync_session_relevance(
    PeerSession* session,
    const WorldSnapshot& snapshot) {
    if (session == nullptr || !session->welcomed) {
        return;
    }

    std::unordered_set<NetId> next_relevant;
    std::vector<const EntitySnapshot*> newly_relevant;
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (entity.type == EntityType::kProjectile) {
            session->out_of_range_projectiles.erase(entity.net_id);
        }
        if (session->relevant_entities.find(entity.net_id) !=
            session->relevant_entities.end()) {
            next_relevant.insert(entity.net_id);
            continue;
        }
        newly_relevant.push_back(&entity);
    }

    // Nearest first. The quota below defers the rest to later snapshots, and
    // what the player is walking towards must not queue behind whatever the
    // world happened to iterate first -- an arbitrary order would trade the
    // burst for entities popping in back to front.
    const EntitySnapshot* player_entity =
        find_snapshot_entity(snapshot, session->player);
    if (player_entity != nullptr &&
        newly_relevant.size() > kMaxEntitySpawnsPerSnapshot) {
        const glm::vec3 player_position = player_entity->position;
        std::sort(
            newly_relevant.begin(),
            newly_relevant.end(),
            [&player_position](
                const EntitySnapshot* lhs, const EntitySnapshot* rhs) {
                const glm::vec3 lhs_delta = lhs->position - player_position;
                const glm::vec3 rhs_delta = rhs->position - player_position;
                const float lhs_distance = glm::dot(lhs_delta, lhs_delta);
                const float rhs_distance = glm::dot(rhs_delta, rhs_delta);
                if (lhs_distance != rhs_distance) {
                    return lhs_distance < rhs_distance;
                }
                return lhs->net_id < rhs->net_id;
            });
    }

    std::size_t spawns_sent = 0;
    for (const EntitySnapshot* entity : newly_relevant) {
        // The session's own player is never deferred: nothing it predicts can
        // begin before it exists.
        const bool is_own_player = entity->net_id == session->player;
        if (!is_own_player && spawns_sent >= kMaxEntitySpawnsPerSnapshot) {
            // Left out of next_relevant on purpose, so the next snapshot sees
            // it as new again and offers it another turn. Nothing has to
            // remember it: the relevant set is rebuilt from scratch each time.
            continue;
        }
        ++spawns_sent;
        if (!send_entity_spawn(session->peer, *entity)) {
            // Refused, not lost in flight: GNS turns a send away once the
            // connection's queue is full, which is what a client that has
            // stopped reading (a stalled or sleeping process) looks like for
            // as long as it lasts. Left out of next_relevant like a deferred
            // entity, so it is offered again; announcing it anyway would put
            // it in every later snapshot for a client that never heard of it.
            // What normally follows the spawn waits for it.
            continue;
        }
        // Steps alone cannot tell a session where feet already are, so a
        // session that has just started seeing an entity is handed them.
        // Without this its legs would appear one at a time, each only once
        // it happened to take its first step.
        send_locomotion_baseline(session, entity->net_id);
        if (is_own_player) {
            send_status_effect_state(session, entity->net_id);
        }
        // Neither kind of prop is in the snapshot, so the state the session
        // would otherwise never see comes with the spawn. For one in flight
        // that is its throw record, as of now: the client anchors its curve on
        // it, exactly as the thrower's client did on the one that started it.
        if (entity->type == EntityType::kProp &&
            (is_dormant_placed_prop(entity->net_id) ||
             is_anchored_in_flight_prop(entity->net_id))) {
            PropStateChangeBatchPacket prop_state{};
            prop_state.server_tick = tick_loop_.current_tick();
            PropStateChangeRecord record{};
            if (make_prop_state_change_record(entity->net_id, &record)) {
                prop_state.records.push_back(record);
                send_prop_state_changes(session, prop_state);
            }
        }
        next_relevant.insert(entity->net_id);
    }

    for (NetId net_id : session->relevant_entities) {
        if (next_relevant.find(net_id) == next_relevant.end()) {
            const std::optional<entt::entity> world_entity =
                world_.find_entity(net_id);
            if (world_entity.has_value() &&
                world_.registry().all_of<ProjectileState>(*world_entity)) {
                session->out_of_range_projectiles.insert(net_id);
            }
            if (!send_entity_despawn(
                    session->peer,
                    net_id,
                    KernelDespawnReason_OutOfRange)) {
                // Still the client's, so it stays in the set and leaves again
                // next snapshot. Dropping it would leave the client holding an
                // entity nothing will ever take away: Unity keeps a view until
                // its despawn. Should it come back first, the client never lost
                // it and needs no spawn. Net ids are never reused, so this is
                // still the same entity.
                next_relevant.insert(net_id);
            }
        }
    }
    session->relevant_entities = std::move(next_relevant);
}

// A client silently ignores a snapshot record for a net id it has never been
// given a spawn for -- handle_client_snapshot looks the entity up and skips it.
// Those bytes are therefore not merely early, they are discarded on arrival,
// and while they sat in the send set they displaced entities the client could
// actually have used. Run this after sync_session_relevance, whose quota is
// what leaves entities deferred in the first place.
void KernelEngine::drop_unannounced_entities(
    const PeerSession& session,
    WorldSnapshot* snapshot) const {
    if (snapshot == nullptr) {
        return;
    }
    snapshot->entities.erase(
        std::remove_if(
            snapshot->entities.begin(),
            snapshot->entities.end(),
            [&session](const EntitySnapshot& entity) {
                return !session.relevant_entities.contains(entity.net_id);
            }),
        snapshot->entities.end());
}

// How far an entity reaches from its own origin, horizontally.
//
// Relevance and the priority bands both measure to an origin, which treats every
// entity as a point. That is fine for a 0.8 m grunt and wrong for the legged
// rigs: a quadruped is 24 m across and 28 m tall, a biped is 42 m tall -- taller
// than the radius at which it used to be culled. Subtracting this from the
// centre distance is what lets those two rules ask how far away the *object* is
// rather than how far away its origin is, and it changes nothing for anything
// small, because a grunt's radius is 0.57 m.
//
// Horizontal only. Relevance and the bands are about how much of the view an
// entity occupies from a player standing on roughly the same ground, and a rig's
// height is already most of its half extents.
float KernelEngine::entity_bounding_radius(NetId net_id) const {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() || !world_.registry().all_of<Hitbox>(*entity)) {
        return 0.0f;
    }
    // The authored hitbox, which the spawn path copies straight off the entity
    // template -- so this is the size the catalog says the thing is, with no
    // second source to drift from.
    const glm::vec3& extents =
        world_.registry().get<Hitbox>(*entity).half_extents;
    return std::sqrt(extents.x * extents.x + extents.z * extents.z);
}

bool KernelEngine::is_dormant_placed_prop(NetId net_id) const {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<EntityKind, PropWorldMode>(*entity) ||
        world_.registry().get<EntityKind>(*entity).type != EntityType::kProp ||
        world_.registry().get<PropWorldMode>(*entity).mode != PropMode::kPlaced) {
        return false;
    }
    return !world_.registry().all_of<Velocity>(*entity) ||
        glm::length(world_.registry().get<Velocity>(*entity).linear) <= 0.001f;
}

// The trajectory a thrown prop flies on, resolved the same way on both ends
// from what both ends hold: the prop's item, if it is one, and its entity
// template. An item thrown whole flies on its item template's trajectory --
// that is where the catalog puts it (`throw.trajectory_projectile`), and no
// shipped entity template has a `throw:` block. Only a prop that is not an item
// falls back to its entity template's. An item thrown by consuming it spawns a
// new prop and launches it with an impulse, which is not a trajectory at all;
// zero says there is nothing to draw it from.
std::uint32_t KernelEngine::prop_throw_trajectory_template_id(
    std::uint32_t entity_template_id,
    std::uint32_t item_template_id) const {
    if (item_template_id != 0u) {
        const auto item_template = std::find_if(
            item_templates_.begin(),
            item_templates_.end(),
            [item_template_id](const KernelItemTemplateDefinition& candidate) {
                return candidate.item_template_id == item_template_id;
            });
        if (item_template != item_templates_.end()) {
            return item_template->throw_policy.mode ==
                    KernelItemThrowMode_IdentityPreserving
                ? item_template->throw_policy.trajectory_projectile_template_id
                : 0u;
        }
    }
    const KernelEntityTemplateDefinition* entity_template =
        find_entity_template(entity_templates_, entity_template_id);
    return entity_template == nullptr
        ? 0u
        : entity_template->prop.throw_trajectory_projectile_template_id;
}

// A prop in flight whose client draws it from its throw anchor: the prop-state
// record that started the flight already told the client everything, and every
// later change re-anchors it the same way. A snapshot record of it would be a
// sample the render pass throws away, bought with a slot an actor could use.
// Only when the flight really is that trajectory: the motion the prop carries
// has to be the one the client will evaluate, or leaving the samples out would
// leave it drawing a curve the prop is not on.
bool KernelEngine::is_anchored_in_flight_prop(NetId net_id) const {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    if (!entity.has_value() ||
        !world_.registry().all_of<EntityKind, PropWorldMode, EntityTemplateRef,
                                  ThrownPropMotion>(*entity) ||
        world_.registry().get<EntityKind>(*entity).type != EntityType::kProp ||
        world_.registry().get<PropWorldMode>(*entity).mode != PropMode::kInFlight) {
        return false;
    }
    const ItemTemplateRef* item =
        world_.registry().try_get<ItemTemplateRef>(*entity);
    const std::uint32_t trajectory_id = prop_throw_trajectory_template_id(
        world_.registry().get<EntityTemplateRef>(*entity).entity_template_id,
        item == nullptr ? 0u : item->item_template_id);
    const RuntimeProjectileTemplate* trajectory =
        trajectory_id == 0u ? nullptr : world_.find_projectile_template(trajectory_id);
    const ThrownPropMotion& motion =
        world_.registry().get<ThrownPropMotion>(*entity);
    return trajectory != nullptr &&
        trajectory->motion_model == motion.motion_model &&
        trajectory->gravity == motion.gravity;
}

bool KernelEngine::send_entity_spawn(PeerId peer, const EntitySnapshot& entity) {
    PeerId owner_peer = 0;
    std::uint32_t actor_template_id = 0;
    std::uint32_t entity_template_id = 0;
    std::uint32_t collider_template_id = 0;
    std::uint32_t item_template_id = 0;
    KernelItemInstanceId item_instance_id = 0;
    std::uint8_t world_item_mode = KernelWorldItemMode_Placed;
    NetId carrier_entity_id = 0;
    std::uint32_t prop_spawn_tick = 0;
    glm::vec3 spawn_position = entity.position;
    const std::optional<entt::entity> world_entity = world_.find_entity(entity.net_id);
    if (world_entity.has_value() &&
        world_.registry().all_of<NetworkIdentity>(*world_entity)) {
        owner_peer = world_.registry().get<NetworkIdentity>(*world_entity).owner_peer;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<ActorTemplateRef>(*world_entity)) {
        actor_template_id =
            world_.registry().get<ActorTemplateRef>(*world_entity).actor_template_id;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<EntityTemplateRef>(*world_entity)) {
        entity_template_id =
            world_.registry().get<EntityTemplateRef>(*world_entity).entity_template_id;
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(entity_templates_, entity_template_id);
        collider_template_id =
            entity_template == nullptr ? 0u : entity_template->collider_template_id;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<ItemTemplateRef>(*world_entity)) {
        item_template_id =
            world_.registry().get<ItemTemplateRef>(*world_entity).item_template_id;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<ItemInstanceRef>(*world_entity)) {
        item_instance_id =
            world_.registry().get<ItemInstanceRef>(*world_entity).item_instance_id;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<PropWorldMode>(*world_entity)) {
        world_item_mode = static_cast<std::uint8_t>(
            world_.registry().get<PropWorldMode>(*world_entity).mode);
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<CarriedBy>(*world_entity)) {
        carrier_entity_id =
            world_.registry().get<CarriedBy>(*world_entity).carrier_entity_id;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<ProjectileState>(*world_entity)) {
        spawn_position =
            world_.registry().get<ProjectileState>(*world_entity).spawn_position;
    }
    if (world_entity.has_value() &&
        world_.registry().all_of<PropLifecycle>(*world_entity)) {
        prop_spawn_tick =
            world_.registry().get<PropLifecycle>(*world_entity).spawn_tick;
    }
    const std::vector<std::uint8_t> packet = encode_entity_spawn_packet(
        EntitySpawnPacket{
            entity.net_id,
            entity.type,
            entity.actor_type,
            owner_peer,
            tick_loop_.current_tick(),
            actor_template_id,
            spawn_position,
            entity.rotation,
            entity_template_id,
            collider_template_id,
            item_template_id,
            item_instance_id,
            world_item_mode,
            carrier_entity_id,
            prop_spawn_tick,
        },
        next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, entity.net_id, peer, 16);
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    // A projectile's spawn is only half of its metadata: its template comes
    // in the batch. Offered again whole if the batch is refused; a second
    // spawn for a net id the client already holds just updates it.
    return entity.type != EntityType::kProjectile ||
        send_projectile_spawn_batch(peer, entity);
}

void KernelEngine::queue_prop_state_change(NetId net_id) {
    if (net_id != 0u) pending_prop_state_changes_.push_back(net_id);
}

void KernelEngine::queue_actor_teleport(
    NetId net_id,
    std::uint32_t portal_entity_template_id,
    NetId portal_net_id) {
    // A portal template of zero is the Teleport staff (ABI 113): no portal
    // moved it.
    if (net_id == 0u) return;
    // A second portal in the same tick: the last one is where it is.
    std::erase_if(pending_actor_teleports_, [net_id](const auto& pending) {
        return std::get<0>(pending) == net_id;
    });
    pending_actor_teleports_.emplace_back(
        net_id, portal_entity_template_id, portal_net_id);
}

void KernelEngine::queue_actor_impulse(NetId net_id, float floor_y) {
    if (net_id == 0u) return;
    // A second impulse in the same tick re-arms the lockout and changes the
    // velocity, both of which the flush reads afterwards. The floor is the one
    // thing it cannot read afterwards: by then the first hit has lifted the
    // actor off it.
    for (const auto& pending : pending_actor_impulses_) {
        if (pending.first == net_id) return;
    }
    pending_actor_impulses_.emplace_back(net_id, floor_y);
}

bool KernelEngine::make_prop_state_change_record(
    NetId net_id,
    PropStateChangeRecord* out_record) const {
    const std::optional<entt::entity> entity = world_.find_entity(net_id);
    // An actor's is its mount and nothing else: the snapshot has the rest.
    if (out_record != nullptr && entity.has_value() &&
        world_.registry().all_of<EntityKind>(*entity) &&
        world_.registry().get<EntityKind>(*entity).type == EntityType::kActor) {
        const CarriedBy* carried = world_.registry().try_get<CarriedBy>(*entity);
        *out_record = PropStateChangeRecord{};
        out_record->net_id = net_id;
        out_record->changed_fields = kPropStateChangeMode;
        out_record->carrier_entity_id =
            carried != nullptr ? carried->carrier_entity_id : 0u;
        return true;
    }
    if (out_record == nullptr || !entity.has_value() ||
        !world_.registry().all_of<EntityKind, Transform, PropWorldMode>(*entity) ||
        world_.registry().get<EntityKind>(*entity).type != EntityType::kProp) {
        return false;
    }
    const Transform& transform = world_.registry().get<Transform>(*entity);
    PropStateChangeRecord record{};
    record.net_id = net_id;
    record.changed_fields = kPropStateChangeMode | kPropStateChangeTransform |
        kPropStateChangeVelocity;
    record.world_mode = static_cast<KernelWorldItemMode>(
        world_.registry().get<PropWorldMode>(*entity).mode);
    record.carrier_entity_id = world_.registry().all_of<CarriedBy>(*entity)
        ? world_.registry().get<CarriedBy>(*entity).carrier_entity_id
        : 0u;
    record.position = transform.position;
    record.rotation = transform.rotation;
    record.velocity = world_.registry().all_of<Velocity>(*entity)
        ? world_.registry().get<Velocity>(*entity).linear
        : glm::vec3{0.0f};
    if (world_.registry().all_of<Health>(*entity)) {
        const Health& health = world_.registry().get<Health>(*entity);
        record.changed_fields |= kPropStateChangeHealth;
        record.hp = health.hp;
        record.max_hp = health.max_hp;
    }
    *out_record = record;
    return true;
}

void KernelEngine::send_locomotion_steps(
    PeerSession* session,
    const LocomotionStepBatchPacket& packet) {
    if (session == nullptr || packet.records.empty()) {
        return;
    }
    const std::vector<std::uint8_t> encoded =
        encode_locomotion_step_batch_packet(
            packet,
            next_packet_sequence(session->peer));
    // Sent unreliably, on the snapshot channel, on purpose: a lost step leaves
    // one leg wrong until its next step because the landing position is
    // absolute, whereas a reliable ordered channel could stall every leg behind
    // one retransmit.
    if (encoded.empty() || !transport_->Send(
            session->peer,
            encoded.data(),
            static_cast<std::uint32_t>(encoded.size()),
            SendMode::kUnreliable,
            ChannelId::kSnapshot)) {
        // Reported rather than swallowed. A step that never leaves the server
        // leaves that leg at its bind pose on every client -- not moving and
        // not on the ground -- and the skeleton render state still reports the
        // pose as PROCEDURAL, so nothing downstream reveals it.
        push_event(KernelEventType_Error, 0u, session->peer, 30u);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(encoded.size()),
        SendMode::kUnreliable,
        ChannelId::kSnapshot);
}

void KernelEngine::send_locomotion_baseline(PeerSession* session, NetId net_id) {
    if (session == nullptr) {
        return;
    }
    const auto state = locomotion_states_.find(net_id);
    if (state == locomotion_states_.end()) {
        return;
    }
    // A baseline is expressed as steps that already finished: apply sees a
    // swing whose whole duration is in the past and plants the foot outright.
    // That reuses the receiving path exactly rather than adding a second one.
    const std::uint32_t current_tick = tick_loop_.current_tick();
    LocomotionStepBatchPacket batch{};
    batch.server_tick = current_tick;
    for (std::uint32_t leg_index = 0u;
         leg_index < state->second.legs.size();
         ++leg_index) {
        const LegLocomotionState& leg = state->second.legs[leg_index];
        if (!leg.foot_initialized) {
            continue;
        }
        LocomotionStepRecord record{};
        record.net_id = net_id;
        record.leg_index = static_cast<std::uint8_t>(leg_index);
        record.start_tick_delta = UINT8_MAX;
        record.landing_target_world = leg.foot_target_world;
        batch.records.push_back(record);
    }
    send_locomotion_steps(session, batch);
}

void KernelEngine::flush_locomotion_steps() {
    const std::uint32_t current_tick = tick_loop_.current_tick();
    if (outgoing_locomotion_steps_.empty() &&
        recent_locomotion_steps_.empty()) {
        return;
    }
    // Dropped rather than deferred, unlike a snapshot record. A step's landing
    // target is stale the moment it is not sent, start_tick_delta expires it
    // after 255 ticks anyway, and the channel is already unreliable by design --
    // a lost step leaves one leg wrong until its next step, because the landing
    // position is absolute. So a budget here is not introducing loss, it is
    // choosing which loss instead of leaving it to the network.
    //
    // The leg a step never arrives for is still initialised:
    // send_locomotion_baseline writes every planted leg when an entity becomes
    // relevant, so nothing here can leave a leg at its bind pose.
    struct StepCandidate {
        bool resend = false;
        std::uint32_t band = 0;
        std::uint32_t rotation = 0;
        LocomotionStepRecord record;
    };

    const auto send = [&](PeerSession* session) {
        glm::vec3 origin{0.0f, 0.0f, 0.0f};
        bool has_origin = false;
        const std::optional<entt::entity> player =
            world_.find_entity(session->player);
        if (player.has_value() && world_.registry().all_of<Transform>(*player)) {
            origin = world_.registry().get<Transform>(*player).position;
            has_origin = true;
        }

        std::vector<StepCandidate> candidates;
        candidates.reserve(
            outgoing_locomotion_steps_.size() +
            recent_locomotion_steps_.size());
        const auto consider = [&](const PendingLocomotionStep& step, bool resend) {
            if (!session->relevant_entities.contains(step.net_id)) {
                return;
            }
            const std::int32_t age = static_cast<std::int32_t>(
                current_tick - step.event.start_tick);
            if (age < 0 || age >= static_cast<std::int32_t>(UINT8_MAX)) {
                return;
            }
            LocomotionStepRecord record{};
            record.net_id = step.net_id;
            record.leg_index = static_cast<std::uint8_t>(step.event.leg_index);
            record.start_tick_delta = static_cast<std::uint8_t>(age);
            record.landing_target_world = step.event.landing_target_world;

            // Banded on the rig, not on where its foot happens to land. A rig
            // with 23 m legs can put a foot a whole band away from its body, and
            // banding the two differently would deprioritise a body whose
            // footfalls are being prioritised. One object, one distance -- the
            // same one relevance uses.
            std::uint32_t band = 0;
            if (has_origin) {
                const std::optional<entt::entity> rig =
                    world_.find_entity(step.net_id);
                const glm::vec3 rig_position =
                    rig.has_value() &&
                        world_.registry().all_of<Transform>(*rig)
                    ? world_.registry().get<Transform>(*rig).position
                    : record.landing_target_world;
                const float distance = std::max(
                    0.0f,
                    glm::length(rig_position - origin) -
                        entity_bounding_radius(step.net_id));
                band = distance <= kSnapshotPriorityNearMeters
                    ? 0u
                    : (distance <= kSnapshotPriorityMidMeters ? 1u : 2u);
            }
            candidates.push_back(StepCandidate{
                resend,
                band,
                locomotion_step_rotation(record.net_id, current_tick),
                record});
        };
        for (const PendingLocomotionStep& step : outgoing_locomotion_steps_) {
            consider(step, /*resend=*/false);
        }
        for (const RecentLocomotionStep& recent : recent_locomotion_steps_) {
            consider(recent.step, /*resend=*/true);
        }
        if (candidates.empty()) {
            return;
        }
        std::sort(
            candidates.begin(),
            candidates.end(),
            [](const StepCandidate& lhs, const StepCandidate& rhs) {
                // Every new step outranks every re-send, whatever its band: a
                // re-send insures a step the client probably already has.
                if (lhs.resend != rhs.resend) {
                    return !lhs.resend;
                }
                if (lhs.band != rhs.band) {
                    return lhs.band < rhs.band;
                }
                if (lhs.rotation != rhs.rotation) {
                    return lhs.rotation < rhs.rotation;
                }
                if (lhs.record.net_id != rhs.record.net_id) {
                    return lhs.record.net_id < rhs.record.net_id;
                }
                return lhs.record.leg_index < rhs.record.leg_index;
            });

        LocomotionStepBatchPacket batch{};
        batch.server_tick = current_tick;
        for (const StepCandidate& candidate : candidates) {
            // Every record is the same size, so the first one that does not fit
            // means none of the rest do either.
            if (estimate_locomotion_step_batch_size(batch.records.size() + 1u) >
                kLocomotionStepBudgetBytes) {
                break;
            }
            batch.records.push_back(candidate.record);
        }
        send_locomotion_steps(session, batch);
    };

    if (config_.mode == KernelMode_ListenServer &&
        local_listen_session_.welcomed) {
        send(&local_listen_session_);
    }
    for (PeerSession& session : peer_sessions_) {
        if (session.welcomed) {
            send(&session);
        }
    }

    // This flush spent one re-send of every step already in the window; then
    // the steps it sent new join it, displacing their own leg's older step.
    for (RecentLocomotionStep& recent : recent_locomotion_steps_) {
        --recent.resends_left;
    }
    std::erase_if(
        recent_locomotion_steps_,
        [](const RecentLocomotionStep& recent) {
            return recent.resends_left == 0u;
        });
    for (const PendingLocomotionStep& step : outgoing_locomotion_steps_) {
        const auto same_leg = std::find_if(
            recent_locomotion_steps_.begin(),
            recent_locomotion_steps_.end(),
            [&step](const RecentLocomotionStep& recent) {
                return recent.step.net_id == step.net_id &&
                    recent.step.event.leg_index == step.event.leg_index;
            });
        if (same_leg != recent_locomotion_steps_.end()) {
            *same_leg = RecentLocomotionStep{step, kLocomotionStepResends};
        } else {
            recent_locomotion_steps_.push_back(
                RecentLocomotionStep{step, kLocomotionStepResends});
        }
    }
    outgoing_locomotion_steps_.clear();
}

void KernelEngine::choose_lock_records_to_send() {
    sending_lock_missiles_.clear();
    sending_lock_strike_records_.clear();
    const std::uint32_t current_tick = tick_loop_.current_tick();
    const auto age_of = [current_tick](std::uint32_t launch_tick) {
        return static_cast<std::int32_t>(current_tick - launch_tick);
    };
    // Two section headers' worth is the budget's, whether or not both sections
    // turn out to be written.
    constexpr std::size_t kSectionHeaders = 2u * 4u;
    std::size_t used = kSectionHeaders;
    std::vector<LockMissileLaunch> waiting_missiles;
    std::vector<PendingLockStrikeRecord> waiting_strikes;
    // Oldest first across both lists, a missile first on a tie.
    std::size_t missile = 0;
    std::size_t strike = 0;
    while (missile < pending_lock_missiles_.size() ||
           strike < pending_lock_strike_records_.size()) {
        const bool take_missile =
            strike >= pending_lock_strike_records_.size() ||
            (missile < pending_lock_missiles_.size() &&
             age_of(pending_lock_missiles_[missile].launch_tick) >=
                 age_of(pending_lock_strike_records_[strike].launch_tick));
        if (take_missile) {
            const LockMissileLaunch& launch = pending_lock_missiles_[missile++];
            const std::int32_t age = age_of(launch.launch_tick);
            if (age < 0 || age > static_cast<std::int32_t>(UINT8_MAX)) {
                continue;
            }
            SnapshotLockMissile record;
            record.flags = launch.from_origin ? kSnapshotLockRecordHasOrigin : 0u;
            const std::size_t size = snapshot_lock_missile_bytes(record);
            if (used + size <= kSnapshotLockRecordBudgetBytes) {
                used += size;
                sending_lock_missiles_.push_back(launch);
            } else {
                waiting_missiles.push_back(launch);
            }
            continue;
        }
        PendingLockStrikeRecord& record = pending_lock_strike_records_[strike++];
        const std::int32_t age = age_of(record.launch_tick);
        if (age < 0 || age > static_cast<std::int32_t>(UINT8_MAX)) {
            continue;
        }
        SnapshotLockStrike sized;
        sized.target_net_ids = record.target_net_ids;
        const std::size_t size = snapshot_lock_strike_bytes(sized);
        if (used + size <= kSnapshotLockRecordBudgetBytes) {
            used += size;
            sending_lock_strike_records_.push_back(std::move(record));
        } else {
            waiting_strikes.push_back(std::move(record));
        }
    }
    pending_lock_missiles_ = std::move(waiting_missiles);
    pending_lock_strike_records_ = std::move(waiting_strikes);
}

void KernelEngine::lock_records_for(
    const PeerSession& session,
    WorldSnapshot* out) const {
    const std::uint32_t current_tick = tick_loop_.current_tick();
    const auto sees = [&session](NetId net_id) {
        return net_id != 0u &&
               (net_id == session.player ||
                session.relevant_entities.contains(net_id));
    };
    std::optional<glm::vec3> player_position;
    if (const std::optional<entt::entity> player = world_.find_entity(session.player);
        player.has_value() && world_.registry().all_of<Transform>(*player)) {
        player_position = world_.registry().get<Transform>(*player).position;
    }
    // Near where a graph's lock was taken. Also what keeps a record whose
    // targets died before its turn on the wire (D14) from going to nobody.
    const auto near_origin = [&player_position](const glm::vec3& origin) {
        return player_position.has_value() &&
               glm::length(*player_position - origin) <=
                   kDefaultEntityRelevanceDistanceMeters;
    };
    for (const LockMissileLaunch& launch : sending_lock_missiles_) {
        // Everyone who sees the shooter draws a weapon's missiles, the
        // shooter included: it does not predict them, the target being the
        // server's to choose. A graph's has no shooter to see; whoever sees
        // where it lands, or where it left from, draws it.
        if (launch.from_origin
                ? !sees(launch.target_net_id) && !near_origin(launch.origin)
                : !sees(launch.shooter_net_id)) {
            continue;
        }
        SnapshotLockMissile missile{
            launch.shooter_net_id,
            launch.target_net_id,
            launch.commit_index,
            static_cast<std::uint8_t>(current_tick - launch.launch_tick),
            launch.flight_ticks,
        };
        if (launch.from_origin) {
            missile.flags = kSnapshotLockRecordHasOrigin;
            missile.origin = launch.origin;
            missile.projectile_template_id = launch.projectile_template_id;
        }
        out->lock_missiles.push_back(missile);
    }
    for (const PendingLockStrikeRecord& record : sending_lock_strike_records_) {
        if (!near_origin(record.origin) &&
            std::none_of(
                record.target_net_ids.begin(),
                record.target_net_ids.end(),
                sees)) {
            continue;
        }
        SnapshotLockStrike strike;
        strike.origin = record.origin;
        strike.direction = record.direction;
        strike.collider_template_id = record.collider_template_id;
        strike.projectile_template_id = record.projectile_template_id;
        strike.instigator_net_id = record.instigator_net_id;
        strike.strike_index = record.strike_index;
        strike.launch_tick_delta =
            static_cast<std::uint8_t>(current_tick - record.launch_tick);
        strike.arc_count = record.arc_count;
        strike.target_net_ids = record.target_net_ids;
        out->lock_strikes.push_back(std::move(strike));
    }
}

void KernelEngine::handle_client_lock_missiles(const WorldSnapshot& snapshot) {
    // A missile long landed has nothing left to draw. A record is kept for a
    // second past its arrival so a late reader still sees the impact.
    constexpr std::uint32_t kKeepAfterArrivalTicks = 30u;
    const std::uint32_t server_tick = snapshot.header.server_tick;
    std::erase_if(client_lock_missiles_, [&](const ClientLockMissile& missile) {
        return static_cast<std::int32_t>(
                   server_tick -
                   (missile.arrival_tick + kKeepAfterArrivalTicks)) > 0;
    });
    for (const SnapshotLockMissile& record : snapshot.lock_missiles) {
        ClientLockMissile missile{};
        missile.shooter_net_id = record.shooter_net_id;
        missile.commit_index = record.commit_index;
        missile.target_net_id = record.target_net_id;
        missile.launch_tick =
            server_tick - static_cast<std::uint32_t>(record.launch_tick_delta);
        missile.arrival_tick = missile.launch_tick + record.flight_ticks;
        missile.from_origin =
            (record.flags & kSnapshotLockRecordHasOrigin) != 0u;
        missile.origin = record.origin;
        missile.projectile_template_id = record.projectile_template_id;
        // Each is sent once, so the same one twice is a duplicated packet.
        // Shooter, launch tick, commit and target tell them apart: a new hold
        // starts its commits from zero again, but never on the same tick, and
        // a graph's strike sends one per target at once. Its origin tells
        // apart two bottles of nobody's striking one target on one tick.
        const bool seen = std::any_of(
            client_lock_missiles_.begin(),
            client_lock_missiles_.end(),
            [&](const ClientLockMissile& existing) {
                return existing.shooter_net_id == missile.shooter_net_id &&
                       existing.launch_tick == missile.launch_tick &&
                       existing.commit_index == missile.commit_index &&
                       existing.target_net_id == missile.target_net_id &&
                       existing.from_origin == missile.from_origin &&
                       existing.origin == missile.origin;
            });
        if (!seen) {
            client_lock_missiles_.push_back(missile);
        }
    }
}

void KernelEngine::handle_client_lock_strikes(const WorldSnapshot& snapshot) {
    // Kept a while after release, so a duplicated packet is not drawn twice;
    // 300 ticks outlasts any record's 255-tick launch delta.
    constexpr std::uint32_t kKeepTicks = 300u;
    const std::uint32_t server_tick = snapshot.header.server_tick;
    std::erase_if(client_lock_strikes_, [&](const ClientLockStrike& strike) {
        return strike.released &&
               static_cast<std::int32_t>(
                   server_tick - (strike.launch_tick + kKeepTicks)) > 0;
    });
    for (const SnapshotLockStrike& record : snapshot.lock_strikes) {
        const std::uint32_t launch_tick =
            server_tick - static_cast<std::uint32_t>(record.launch_tick_delta);
        const bool seen = std::any_of(
            client_lock_strikes_.begin(),
            client_lock_strikes_.end(),
            [&](const ClientLockStrike& existing) {
                return existing.launch_tick == launch_tick &&
                       existing.record.strike_index == record.strike_index &&
                       existing.record.instigator_net_id ==
                           record.instigator_net_id &&
                       existing.record.collider_template_id ==
                           record.collider_template_id &&
                       existing.record.origin == record.origin;
            });
        if (!seen) {
            client_lock_strikes_.push_back(
                ClientLockStrike{record, launch_tick, false});
        }
    }
}

void KernelEngine::release_graph_lock_strikes() {
    if (client_lock_strikes_.empty()) {
        return;
    }
    const std::uint64_t tick_us = std::max<std::uint64_t>(
        1u, tick_time_us(1u, tick_loop_.fixed_delta_seconds()));
    const std::uint32_t render_tick =
        static_cast<std::uint32_t>(current_render_time_us_ / tick_us);
    const physics::PhysicsWorld* statics = prediction_physics_world_ != nullptr
        ? prediction_physics_world_.get()
        : world_.collision_world();
    constexpr std::size_t kMaxPendingStrikes = 256;
    for (ClientLockStrike& pending : client_lock_strikes_) {
        if (pending.released ||
            static_cast<std::int32_t>(render_tick - pending.launch_tick) < 0) {
            continue;
        }
        pending.released = true;
        const SnapshotLockStrike& record = pending.record;
        KernelLockStrikeEvent strike{};
        strike.struct_size = sizeof(KernelLockStrikeEvent);
        strike.shooter_net_id = record.instigator_net_id;
        // No action instance to name: the shot the strike was, which is what
        // a client draws it as (KERNEL_LOCK_STRIKE_FLAG_GRAPH).
        strike.action_instance_id = record.projectile_template_id;
        strike.commit_index = record.strike_index;
        strike.flags = KERNEL_LOCK_STRIKE_FLAG_GRAPH;
        strike.server_tick = pending.launch_tick;
        KernelLockSelection& selection = strike.selection;
        selection.struct_size = sizeof(KernelLockSelection);
        selection.origin = to_kernel_vec3(record.origin);
        selection.arc_count = record.arc_count;
        selection.target_count =
            static_cast<std::uint8_t>(record.target_net_ids.size());
        lock_targets::Cone volume;
        const bool known_volume = resolve_lock_volume(
            collider_templates_, record.collider_template_id, true, &volume);
        volume.origin = record.origin;
        volume.aim = record.direction;
        volume.max_targets = record.arc_count;
        // Where an arc that locked nothing ends: in the volume, the same on
        // every client for the same strike, stopped by a wall.
        const auto unfilled = [&](std::uint32_t arc_index) {
            glm::vec3 end = known_volume
                ? lock_targets::unfilled_arc_end(
                      volume,
                      record.instigator_net_id,
                      pending.launch_tick,
                      record.strike_index,
                      arc_index)
                : record.origin;
            if (statics != nullptr) {
                const glm::vec3 offset = end - record.origin;
                const float distance = glm::length(offset);
                if (distance > 0.0001f) {
                    physics::RayCastRequest ray{};
                    ray.origin = record.origin;
                    ray.direction = offset / distance;
                    ray.max_distance = distance;
                    ray.filter = collision_filter_from_mask(
                        KERNEL_COLLISION_LAYER_TERRAIN |
                        KERNEL_COLLISION_LAYER_STATIC_OBSTACLE);
                    physics::CollisionHit hit{};
                    if (statics->ray_cast_closest(ray, &hit) &&
                        hit.distance < distance) {
                        end = hit.position;
                    }
                }
            }
            return to_kernel_vec3(end);
        };
        for (std::size_t index = 0; index < record.target_net_ids.size(); ++index) {
            const NetId target = record.target_net_ids[index];
            selection.target_net_ids[index] = target;
            const auto drawn = std::find_if(
                render_states_.begin(),
                render_states_.end(),
                [target](const RenderEntityState& state) {
                    return state.net_id == target;
                });
            if (drawn == render_states_.end()) {
                // Struck, but not drawn here: the arc goes where one that
                // locked nothing would.
                selection.arc_ends[index] =
                    unfilled(static_cast<std::uint32_t>(index));
                continue;
            }
            glm::vec3 center = from_kernel_vec3(drawn->position);
            if (const KernelColliderTemplateDefinition* hit =
                    find_collider_template(
                        collider_templates_, drawn->collider_template_id);
                hit != nullptr) {
                center += from_kernel_vec3(hit->center);
            }
            selection.arc_ends[index] = to_kernel_vec3(center);
        }
        for (std::uint32_t index =
                 static_cast<std::uint32_t>(record.target_net_ids.size());
             index < record.arc_count;
             ++index) {
            selection.arc_ends[index] = unfilled(index);
        }
        if (client_lock_strike_events_.size() >= kMaxPendingStrikes) {
            client_lock_strike_events_.erase(client_lock_strike_events_.begin());
        }
        client_lock_strike_events_.push_back(strike);
    }
}

void KernelEngine::handle_client_locomotion_step_batch(
    const LocomotionStepBatchPacket& packet) {
    for (const LocomotionStepRecord& record : packet.records) {
        LocomotionStepEvent event{};
        event.leg_index = record.leg_index;
        // A baseline arrives as a step older than any swing, which the follower
        // resolves by planting the foot instead of animating a step that is
        // already over.
        event.start_tick =
            packet.server_tick - static_cast<std::uint32_t>(
                record.start_tick_delta);
        event.landing_target_world = record.landing_target_world;
        enqueue_replicated_locomotion_step(record.net_id, event);
    }
}

void KernelEngine::send_prop_state_changes(
    PeerSession* session,
    const PropStateChangeBatchPacket& packet) {
    if (session == nullptr || packet.records.empty()) return;
    const std::vector<std::uint8_t> encoded =
        encode_prop_state_change_batch_packet(
            packet,
            next_packet_sequence(session->peer));
    if (encoded.empty()) {
        push_event(KernelEventType_Error, 0u, session->peer, 29u);
        return;
    }
    if (!transport_->Send(
            session->peer,
            encoded.data(),
            static_cast<std::uint32_t>(encoded.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, 0u, session->peer, 29u);
        // Only a refusal is worth another try; a record the encoder rejects
        // would be rejected again.
        for (const PropStateChangeRecord& record : packet.records) {
            session->prop_state_retries.insert(record.net_id);
        }
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(encoded.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    network_stats_.prop_state_bytes_sent += encoded.size();
}

bool KernelEngine::claim_scope_transfer(
    KernelItemInstanceId item_instance_id,
    NetId prop_entity_id) {
    if ((item_instance_id != 0u &&
         claimed_item_instances_.contains(item_instance_id)) ||
        (prop_entity_id != 0u && claimed_prop_entities_.contains(prop_entity_id))) {
        return false;
    }
    if (item_instance_id != 0u) claimed_item_instances_.insert(item_instance_id);
    if (prop_entity_id != 0u) claimed_prop_entities_.insert(prop_entity_id);
    return true;
}

std::pair<std::size_t, std::size_t>
KernelEngine::scope_transfer_publication_checkpoint() const {
    return {events_.size(), pending_prop_state_changes_.size()};
}

void KernelEngine::finish_scope_transfer(
    KernelItemInstanceId item_instance_id,
    NetId prop_entity_id,
    bool committed,
    std::pair<std::size_t, std::size_t> publication_checkpoint) {
    claimed_item_instances_.erase(item_instance_id);
    claimed_prop_entities_.erase(prop_entity_id);
    if (committed) return;
    if (publication_checkpoint.first <= events_.size()) {
        events_.resize(publication_checkpoint.first);
    }
    if (publication_checkpoint.second <= pending_prop_state_changes_.size()) {
        pending_prop_state_changes_.resize(publication_checkpoint.second);
    }
}

void KernelEngine::flush_prop_state_changes() {
    std::sort(
        pending_prop_state_changes_.begin(), pending_prop_state_changes_.end());
    pending_prop_state_changes_.erase(
        std::unique(
            pending_prop_state_changes_.begin(),
            pending_prop_state_changes_.end()),
        pending_prop_state_changes_.end());

    PropStateChangeBatchPacket batch{};
    batch.server_tick = tick_loop_.current_tick();
    for (const NetId net_id : pending_prop_state_changes_) {
        PropStateChangeRecord record{};
        if (make_prop_state_change_record(net_id, &record)) {
            batch.records.push_back(record);
        }
    }
    pending_prop_state_changes_.clear();

    const auto send = [&](PeerSession* session) {
        PropStateChangeBatchPacket relevant{};
        relevant.server_tick = batch.server_tick;
        for (const PropStateChangeRecord& record : batch.records) {
            if (session->relevant_entities.contains(record.net_id)) {
                relevant.records.push_back(record);
            }
        }
        // Refused earlier, rebuilt as of now. One that has left relevance
        // needs nothing: its next spawn carries its state. One that is gone
        // has no record to build.
        for (const NetId net_id : session->prop_state_retries) {
            const bool in_batch = std::any_of(
                relevant.records.begin(),
                relevant.records.end(),
                [net_id](const PropStateChangeRecord& record) {
                    return record.net_id == net_id;
                });
            PropStateChangeRecord record{};
            if (!in_batch && session->relevant_entities.contains(net_id) &&
                make_prop_state_change_record(net_id, &record)) {
                relevant.records.push_back(record);
            }
        }
        session->prop_state_retries.clear();
        if (relevant.records.empty()) return;
        send_prop_state_changes(session, relevant);
    };
    if (config_.mode == KernelMode_ListenServer && local_listen_session_.welcomed) {
        send(&local_listen_session_);
    }
    for (PeerSession& session : peer_sessions_) {
        if (session.welcomed) send(&session);
    }
}

void KernelEngine::flush_actor_impulses() {
    if (pending_actor_impulses_.empty()) return;
    const std::uint32_t tick = tick_loop_.current_tick();
    ActorImpulseBatchPacket batch{};
    batch.server_tick = tick;
    for (const auto& [net_id, floor_y] : pending_actor_impulses_) {
        const std::optional<entt::entity> entity = world_.find_entity(net_id);
        if (!entity.has_value()) continue;
        const auto& registry = world_.registry();
        const ImpulseLockout* lockout = registry.try_get<ImpulseLockout>(*entity);
        const Transform* transform = registry.try_get<Transform>(*entity);
        const Velocity* velocity = registry.try_get<Velocity>(*entity);
        const MovementState* movement = registry.try_get<MovementState>(*entity);
        const Health* health = registry.try_get<Health>(*entity);
        if (transform == nullptr || velocity == nullptr || movement == nullptr ||
            (health != nullptr && health->max_hp > 0u && health->hp == 0u)) {
            continue;
        }
        // A status suspension's rise: a straight line at its own velocity,
        // with nothing pulling on it, until the status's end tick -- which a
        // zero-gravity flight replays exactly. Its drop gets an anchor of its
        // own when the suspension ends.
        if (const ActiveStatusEffect* suspension =
                registry.all_of<HeldInSuspension>(*entity)
                    ? active_suspension(world_, *entity)
                    : nullptr;
            suspension != nullptr) {
            if (suspension->expire_tick <= tick) continue;
            ActorImpulseRecord record{};
            record.net_id = net_id;
            record.position = transform->position;
            record.velocity = movement_solver::suspended_velocity(
                suspension->suspend_rise_speed, suspension->suspend_drift_velocity);
            record.gravity_y = 0.0f;
            record.floor_y = floor_y;
            record.lockout_ticks = static_cast<std::uint16_t>(std::min<std::uint32_t>(
                suspension->expire_tick - tick, UINT16_MAX));
            batch.records.push_back(record);
            continue;
        }
        // A leap: armed by a command ahead of this tick's movement, so the
        // state read here is already one step in, and what is left of it runs
        // to the landing tick it was solved for.
        if (const LeapLockout* leap = registry.try_get<LeapLockout>(*entity);
            leap != nullptr) {
            if (leap->landing_tick <= tick) continue;
            ActorImpulseRecord record{};
            record.net_id = net_id;
            record.position = transform->position;
            record.velocity = velocity->linear;
            record.gravity_y = leap->gravity_y;
            record.floor_y = leap->landing_y;
            record.lockout_ticks = static_cast<std::uint16_t>(std::min<std::uint32_t>(
                leap->landing_tick - tick, UINT16_MAX));
            record.flags = kActorImpulseFlagLeap;
            if (leap->apex_tick < leap->landing_tick && leap->apex_tick > tick) {
                record.flags |= kActorImpulseFlagTimedFall;
                record.fall_gravity_y = leap->fall_gravity_y;
                record.fall_ticks = static_cast<std::uint16_t>(std::min<std::uint32_t>(
                    leap->landing_tick - leap->apex_tick, UINT16_MAX));
            }
            batch.records.push_back(record);
            continue;
        }
        // No lockout left means the flight already ended inside this tick (it
        // landed, or a death cleared it); the snapshot says the rest.
        if (lockout == nullptr || lockout->until_tick <= tick) {
            continue;
        }
        ActorImpulseRecord record{};
        record.net_id = net_id;
        record.position = transform->position;
        record.velocity = velocity->linear;
        // A hover does not fall, whatever gravity it authors, except in the
        // drop after a suspension. Nor does a character a status hover moved
        // last tick: a knockback carries it along at its height.
        record.gravity_y =
            (movement->controller_type == MovementState::ControllerType::kHover ||
             movement->hovering) &&
                !lockout->free_fall
            ? 0.0f
            : movement->gravity.y;
        record.floor_y = floor_y;
        record.lockout_ticks = static_cast<std::uint16_t>(std::min<std::uint32_t>(
            lockout->until_tick - tick, UINT16_MAX));
        batch.records.push_back(record);
    }
    pending_actor_impulses_.clear();
    if (batch.records.empty()) return;

    const auto send = [&](PeerSession* session) {
        ActorImpulseBatchPacket relevant{};
        relevant.server_tick = batch.server_tick;
        for (const ActorImpulseRecord& record : batch.records) {
            // The owner predicts its own knockback from the lockout block in
            // its own snapshot record.
            if (record.net_id != session->player &&
                session->relevant_entities.contains(record.net_id)) {
                relevant.records.push_back(record);
            }
        }
        if (relevant.records.empty()) return;
        const std::vector<std::uint8_t> encoded =
            encode_actor_impulse_batch_packet(
                relevant,
                next_packet_sequence(session->peer));
        if (encoded.empty() || !transport_->Send(
                session->peer,
                encoded.data(),
                static_cast<std::uint32_t>(encoded.size()),
                SendMode::kReliable,
                ChannelId::kReliableEvent)) {
            push_event(KernelEventType_Error, 0u, session->peer, 34u);
            return;
        }
        record_sent_packet(
            static_cast<std::uint32_t>(encoded.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
    };
    if (config_.mode == KernelMode_ListenServer && local_listen_session_.welcomed) {
        send(&local_listen_session_);
    }
    for (PeerSession& session : peer_sessions_) {
        if (session.welcomed) send(&session);
    }
}

// Sent on the tick it happened, so it is stamped with the tick whose snapshot
// first has the actor at its destination. To the actor's own client always --
// its camera has to turn -- and to every session that sees the actor now,
// which is every client drawing it on the way out; a session that only sees it
// at the destination is introduced to it there and has nothing to cut.
void KernelEngine::flush_actor_teleports() {
    if (pending_actor_teleports_.empty()) return;
    ActorTeleportBatchPacket batch{};
    batch.server_tick = tick_loop_.current_tick();
    for (const auto& [net_id, portal_template, portal_net_id] : pending_actor_teleports_) {
        if (world_.find_entity(net_id).has_value()) {
            batch.records.push_back(
                ActorTeleportRecord{net_id, portal_template, portal_net_id});
        }
    }
    pending_actor_teleports_.clear();
    if (batch.records.empty()) return;

    const auto send = [&](PeerSession* session) {
        ActorTeleportBatchPacket relevant{};
        relevant.server_tick = batch.server_tick;
        for (const ActorTeleportRecord& record : batch.records) {
            if (record.net_id == session->player ||
                session->relevant_entities.contains(record.net_id)) {
                relevant.records.push_back(record);
            }
        }
        if (relevant.records.empty()) return;
        const std::vector<std::uint8_t> encoded =
            encode_actor_teleport_batch_packet(
                relevant,
                next_packet_sequence(session->peer));
        if (encoded.empty() || !transport_->Send(
                session->peer,
                encoded.data(),
                static_cast<std::uint32_t>(encoded.size()),
                SendMode::kReliable,
                ChannelId::kReliableEvent)) {
            push_event(KernelEventType_Error, 0u, session->peer, 34u);
            return;
        }
        record_sent_packet(
            static_cast<std::uint32_t>(encoded.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
    };
    if (config_.mode == KernelMode_ListenServer && local_listen_session_.welcomed) {
        send(&local_listen_session_);
    }
    for (PeerSession& session : peer_sessions_) {
        if (session.welcomed) send(&session);
    }
}

void KernelEngine::handle_client_actor_teleport_batch(
    const ActorTeleportBatchPacket& packet) {
    for (const ActorTeleportRecord& record : packet.records) {
        auto& tick = client_teleport_ticks_[record.net_id];
        if (tick != 0u && static_cast<std::int32_t>(packet.server_tick - tick) < 0) {
            continue;
        }
        tick = packet.server_tick;
        // A flight that began before the jump ends with it.
        client_knockback_anchors_.erase(record.net_id);
        push_event(
            KernelEventType_ActorTeleported,
            record.net_id,
            0u,
            record.portal_entity_template_id,
            record.portal_net_id);
        if (!events_.empty() &&
            events_.back().type == KernelEventType_ActorTeleported &&
            events_.back().net_id == record.net_id) {
            events_.back().tick = packet.server_tick;
        }
    }
}

void KernelEngine::handle_client_actor_impulse_batch(
    const ActorImpulseBatchPacket& packet) {
    const float fixed_delta_seconds = tick_loop_.fixed_delta_seconds();
    for (const ActorImpulseRecord& record : packet.records) {
        if (record.net_id == local_player_net_id_) continue;
        const auto existing = client_knockback_anchors_.find(record.net_id);
        if (existing != client_knockback_anchors_.end() &&
            static_cast<std::int32_t>(packet.server_tick - existing->second.tick) < 0) {
            continue;
        }
        RemoteKnockbackAnchor anchor{};
        anchor.tick = packet.server_tick;
        anchor.position = record.position;
        anchor.velocity = record.velocity;
        anchor.gravity_y = record.gravity_y;
        anchor.floor_y = record.floor_y;
        anchor.leap = (record.flags & kActorImpulseFlagLeap) != 0u;
        anchor.fall_gravity_y = record.gravity_y;
        if ((record.flags & kActorImpulseFlagTimedFall) != 0u) {
            anchor.fall_gravity_y = record.fall_gravity_y;
            anchor.turn_tick =
                packet.server_tick + record.lockout_ticks - record.fall_ticks;
        }
        // A leap was solved to land on its tick, so the record says when;
        // a knockback's landing is worked out from where its floor is.
        anchor.end_tick = packet.server_tick + (anchor.leap
            ? record.lockout_ticks
            : knockback_flight_ticks(
                  record.position,
                  record.velocity,
                  record.gravity_y,
                  record.floor_y,
                  fixed_delta_seconds,
                  record.lockout_ticks));
        client_knockback_anchors_[record.net_id] = anchor;
    }
}

void KernelEngine::handle_client_prop_state_change_batch(
    const PropStateChangeBatchPacket& packet) {
    for (const PropStateChangeRecord& record : packet.records) {
        auto entity = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&record](const ClientReplicatedEntity& candidate) {
                return candidate.net_id == record.net_id;
            });
        if (entity == client_replicated_entities_.end()) continue;
        if (entity->has_prop_state &&
            static_cast<std::int32_t>(
                packet.server_tick - entity->prop_state_tick) < 0) {
            continue;
        }
        if (!entity->has_prop_state || packet.server_tick != entity->prop_state_tick) {
            entity->prop_state_fields = 0u;
        }
        if ((record.changed_fields & kPropStateChangeMode) != 0u) {
            entity->world_item_mode = static_cast<std::uint8_t>(record.world_mode);
            entity->carrier_entity_id = record.carrier_entity_id;
        }
        if ((record.changed_fields & kPropStateChangeTransform) != 0u) {
            entity->position = record.position;
            entity->rotation = record.rotation;
        }
        if ((record.changed_fields & kPropStateChangeVelocity) != 0u) {
            entity->velocity = record.velocity;
        }
        if ((record.changed_fields & kPropStateChangeHealth) != 0u) {
            entity->hp = record.hp;
            entity->max_hp = record.max_hp;
            entity->hp_known = true;
        }
        entity->prop_state_tick = packet.server_tick;
        entity->prop_state_fields |= record.changed_fields;
        entity->has_prop_state = true;
        // A throw arrives here as one record carrying mode, transform and
        // velocity together (make_prop_state_change_record always sends the
        // three), which is the whole initial condition of the flight. Anchoring
        // on it lets the render pass evaluate the trajectory instead of waiting
        // for the snapshot rotation to sample it again. Re-anchoring on any
        // later in-flight record is deliberate: the server is authoritative, so
        // a correction mid-flight moves the curve rather than being argued with.
        const bool in_flight =
            entity->world_item_mode == KernelWorldItemMode_InFlight;
        const bool carries_initial_condition =
            (record.changed_fields & kPropStateChangeTransform) != 0u &&
            (record.changed_fields & kPropStateChangeVelocity) != 0u;
        if (in_flight && carries_initial_condition) {
            entity->thrown_anchor_position = entity->position;
            entity->thrown_anchor_velocity = entity->velocity;
            entity->thrown_anchor_tick = packet.server_tick;
            entity->has_thrown_anchor = true;
            entity->has_thrown_flight_end = false;
        } else if (!in_flight && entity->has_thrown_anchor &&
                   !entity->has_thrown_flight_end &&
                   static_cast<std::int32_t>(
                       packet.server_tick - entity->thrown_anchor_tick) > 0) {
            // The end of a flight the render pass is still drawing. The new
            // mode, transform and velocity are applied above as usual; keeping
            // the anchor with the tick it ended on lets the flight run on until
            // the render instant gets there.
            entity->thrown_flight_end_tick = packet.server_tick;
            entity->has_thrown_flight_end = true;
        } else if (!in_flight && !entity->has_thrown_flight_end) {
            entity->has_thrown_anchor = false;
        }
    }
    if (has_client_snapshot_) rebuild_render_states();
}

bool KernelEngine::thrown_prop_render_transform(
    const ClientReplicatedEntity& replicated,
    std::uint64_t render_server_time_us,
    glm::vec3* out_position,
    glm::vec3* out_velocity) const {
    if (out_position == nullptr || out_velocity == nullptr ||
        replicated.type != EntityType::kProp ||
        !replicated.has_thrown_anchor) {
        return false;
    }
    if (replicated.has_thrown_flight_end
            ? render_server_time_us >= tick_time_us(
                  replicated.thrown_flight_end_tick,
                  tick_loop_.fixed_delta_seconds())
            : replicated.world_item_mode != KernelWorldItemMode_InFlight) {
        return false;
    }
    const std::uint32_t trajectory_id = prop_throw_trajectory_template_id(
        replicated.entity_template_id, replicated.item_template_id);
    if (trajectory_id == 0u) {
        return false;
    }
    const RuntimeProjectileTemplate* trajectory =
        catalog_runtime_.find_projectile_template(trajectory_id);
    if (trajectory == nullptr) {
        return false;
    }
    // The render instant sits an interpolation delay behind the server, so the
    // first frames after a throw are still earlier than the anchor. The curve
    // is only run forwards -- backwards would draw the prop somewhere it was
    // never thrown from. It is measured in microseconds, not whole ticks: a
    // tick-quantised elapsed time holds the prop for every frame inside a tick
    // and then jumps a full tick of flight, which at throw speed is the jitter.
    const std::uint64_t anchor_time_us = tick_time_us(
        replicated.thrown_anchor_tick,
        tick_loop_.fixed_delta_seconds());
    const float elapsed_seconds = render_server_time_us <= anchor_time_us
        ? 0.0f
        : static_cast<float>(
              static_cast<double>(render_server_time_us - anchor_time_us) /
              1000000.0);
    // The same evaluator the server steps the prop with, over the same motion
    // model and gravity -- both read from the trajectory projectile the item's
    // throw policy names, which the client already holds in the synced catalog.
    // Nothing about this needs a wire field that is not already sent.
    const ProjectileMotionModel motion_model = trajectory->motion_model;
    const glm::vec3 gravity = trajectory->gravity;
    *out_position = projectile_position_at(
        replicated.thrown_anchor_position,
        replicated.thrown_anchor_velocity,
        motion_model,
        gravity,
        elapsed_seconds);
    *out_velocity = projectile_velocity_at(
        replicated.thrown_anchor_velocity,
        motion_model,
        gravity,
        elapsed_seconds);
    return true;
}

bool KernelEngine::send_projectile_spawn_batch(
    PeerId peer,
    const EntitySnapshot& entity) {
    const std::optional<entt::entity> world_entity = world_.find_entity(entity.net_id);
    if (!world_entity.has_value() ||
        !world_.registry().all_of<NetworkIdentity, ProjectileState, Velocity>(
            *world_entity)) {
        return true;
    }
    const NetworkIdentity& identity =
        world_.registry().get<NetworkIdentity>(*world_entity);
    const ProjectileState& projectile =
        world_.registry().get<ProjectileState>(*world_entity);
    const Velocity& velocity = world_.registry().get<Velocity>(*world_entity);
    ProjectileSpawnRecord record{};
    record.projectile_net_id = entity.net_id;
    record.owner_net_id = projectile.shooter_net_id;
    record.owner_peer = identity.owner_peer;
    record.action_instance_id = projectile.action_instance_id;
    record.commit_index = projectile.commit_index;
    record.burst_index = projectile.burst_index;
    record.spawn_position = projectile.spawn_position;
    record.initial_velocity =
        glm::length(projectile.initial_velocity) > 0.0001f
            ? projectile.initial_velocity
            : velocity.linear;

    ProjectileSpawnGroup group{};
    group.projectile_template_id = projectile.projectile_template_id;
    group.records.push_back(record);

    ProjectileSpawnBatchPacket batch{};
    batch.server_tick = projectile.spawn_tick;
    batch.server_time_us =
        tick_time_us(projectile.spawn_tick, tick_loop_.fixed_delta_seconds());
    batch.catalog_hash = catalog_hash_;
    batch.groups.push_back(std::move(group));

    const std::vector<std::uint8_t> packet =
        encode_projectile_spawn_batch_packet(batch, next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, entity.net_id, peer, 24);
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

bool KernelEngine::send_entity_despawn(
    PeerId peer,
    NetId net_id,
    std::uint32_t reason,
    NetId instigator_net_id) {
    const std::vector<std::uint8_t> packet = encode_entity_despawn_packet(
        EntityDespawnPacket{
            net_id, tick_loop_.current_tick(), reason, instigator_net_id},
        next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, net_id, peer, 17);
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

void KernelEngine::send_entity_template_update(
    PeerId peer,
    NetId net_id,
    std::uint32_t actor_template_id) {
    const std::vector<std::uint8_t> packet = encode_entity_template_update_packet(
        EntityTemplateUpdatePacket{
            net_id,
            tick_loop_.current_tick(),
            actor_template_id,
        },
        next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, net_id, peer, 27);
    } else {
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
    }
}

void KernelEngine::rebuild_render_states() {
    rebuild_render_states_at_time(client_local_time_us_);
}

// Whether this kernel has a client half at all. Both modes that do render
// through it: the snapshot buffer, its interpolation delay and its relevance
// set are what presentation is defined against, and a listen server is not
// exempt -- its client half simply receives over loopback instead of a socket.
// A server with no client half (dedicated) renders its own world directly.
bool KernelEngine::render_states_from_snapshot() const {
    return config_.mode == KernelMode_Client ||
        config_.mode == KernelMode_ListenServer;
}

void KernelEngine::rebuild_render_states_at_time(
    std::uint64_t client_render_time_us) {
    const auto cost_start = std::chrono::steady_clock::now();
    if (render_states_from_snapshot()) {
        rebuild_render_states_from_snapshot(client_render_time_us);
        sync_client_render_colliders();
        report_render_state_overflow_if_needed();
        benchmark_stats_.render_solver_cost_us +=
            std::max<std::uint64_t>(1, elapsed_cost_us(cost_start));
        return;
    }
    rebuild_render_states_from_world();
    report_render_state_overflow_if_needed();
    benchmark_stats_.render_solver_cost_us +=
        std::max<std::uint64_t>(1, elapsed_cost_us(cost_start));
}

std::size_t KernelEngine::skeleton_pose_history_capacity() const {
    // Deep enough to cover the interpolation delay the root is rendered at
    // (snapshot_interval_ticks * 2), with room for the snapshot buffer to run a
    // little behind, and a floor so a degenerate tick config still keeps a
    // usable window.
    const std::size_t delay_ticks =
        static_cast<std::size_t>(tick_loop_.snapshot_interval_ticks()) * 2u;
    return std::max<std::size_t>(8u, delay_ticks * 3u);
}

void KernelEngine::rebuild_skeleton_presentation_at_time(
    std::uint64_t client_render_time_us,
    bool host_time) {
    advance_render_clock(client_render_time_us, host_time);
    rebuild_render_states_at_time(client_render_time_us);
    skeleton_presentation_poses_.clear();
    // The pose has to be evaluated at the instant the roots just rebuilt were,
    // or the two are sampled apart and every foot slides. That instant only
    // exists once there are snapshots to interpolate between, which is what
    // client_render_server_time_us reports: it fails on an empty buffer, so a
    // kernel with no client half (dedicated, rendering its own world) falls
    // through to the live pose below without a mode test here.
    std::uint64_t pose_evaluation_time_us = 0;
    const bool interpolate_pose = client_render_server_time_us(
        client_render_time_us,
        &pose_evaluation_time_us);
    // Mirrors client_render_server_time_us: a listen server's client half runs
    // off the same clock as the server, so no conversion applies there.
    const bool shares_server_clock = config_.mode == KernelMode_ListenServer;
    for (const RenderEntityState& render_state : render_states_) {
        const KernelEntityTemplateDefinition* entity_template =
            find_entity_template(entity_templates_, render_state.template_id);
        if (entity_template == nullptr ||
            entity_template->skeleton.struct_size <
                sizeof(KernelSkeletonBindingDefinition)) {
            continue;
        }
        const RuntimeSkeletonAsset* asset = find_skeleton_asset(
            skeleton_assets_,
            entity_template->skeleton.skeleton_asset_id);
        if (asset == nullptr) {
            continue;
        }
        SkeletonPresentationPose pose;
        pose.entity_net_id = render_state.net_id;
        pose.skeleton_asset_id = asset->skeleton_asset_id;
        pose.skeleton_content_hash = asset->skeleton_content_hash;
        pose.pose_tick = tick_loop_.current_tick();
        pose.pose_time_us = client_render_time_us;
        // What the client half reconstructed from replicated steps is what
        // gets rendered, in every topology that has one. The authoritative
        // solve is the fallback, for a rig this kernel simulates that the
        // reconstruction has not reached yet -- and on a dedicated server,
        // which has no client half at all, it is the only answer there is.
        const LocomotionState* solved = nullptr;
        if (const auto follower =
                follower_locomotion_states_.find(render_state.net_id);
            follower != follower_locomotion_states_.end()) {
            solved = &follower->second;
        } else if (const auto locomotion =
                       locomotion_states_.find(render_state.net_id);
                   locomotion != locomotion_states_.end()) {
            solved = &locomotion->second;
        }
        if (solved != nullptr && solved->pose_valid &&
            solved->local_pose.size() == asset->bind_pose.size()) {
            pose.pose_flags = KERNEL_SKELETON_POSE_FLAG_PROCEDURAL;
            pose.local_transforms = solved->local_pose;
            const auto history =
                skeleton_pose_history_.find(render_state.net_id);
            std::uint32_t sampled_tick = 0u;
            if (interpolate_pose && history != skeleton_pose_history_.end() &&
                sample_skeleton_pose_history(
                    history->second,
                    pose_evaluation_time_us,
                    &pose.local_transforms,
                    &sampled_tick) &&
                pose.local_transforms.size() == asset->bind_pose.size()) {
                pose.pose_tick = sampled_tick;
                // The evaluated instant, expressed in the CALLER's clock.
                // pose_evaluation_time_us is a server time, while every
                // consumer of pose_time_us works in client render time --
                // get_skeleton_render_states_at_time filters on
                // pose_time_us <= requested_render_time_us. Handing back the
                // server instant compares two different clocks: a server that
                // has been up longer than the client, which is the ordinary
                // case, makes every pose look like it is from the future and
                // the query returns nothing at all. A listen server never sees
                // it because there the two clocks are the same value.
                //
                // Converting rather than just reporting the request keeps the
                // information the field exists for: snapshot interpolation
                // clamps to the buffer, so the pose really can be older than
                // what was asked for, and the caller is entitled to know.
                pose.pose_time_us = shares_server_clock
                    ? pose_evaluation_time_us
                    : offset_time_us(
                          pose_evaluation_time_us,
                          -client_clock_offset_us_);
            } else {
                pose.local_transforms = solved->local_pose;
            }
        } else {
            pose.pose_flags = KERNEL_SKELETON_POSE_FLAG_BIND_POSE;
            pose.local_transforms = asset->bind_pose;
        }
        skeleton_presentation_poses_.push_back(std::move(pose));
    }
}

void KernelEngine::report_render_state_overflow_if_needed() {
    if (render_states_.size() > config_.max_render_states) {
        spdlog::error(
            "[NetworkExample] render state count exceeds configured cap "
            "render_states={} max_render_states={}",
            render_states_.size(),
            config_.max_render_states);
        push_event(KernelEventType_Error, 0, 0, 25);
    }
}

void KernelEngine::rebuild_render_states_from_world() {
    render_states_.clear();
    if (config_.mode == KernelMode_Client) {
        append_predicted_local_render_state();
        append_predicted_projectile_render_states();
    }
    auto view = world_.registry().view<const NetworkIdentity, const EntityKind, const Transform>();
    for (const entt::entity entity : view) {
        if (world_.registry().all_of<ServerOnly>(entity)) {
            continue;
        }
        const NetworkIdentity& identity = view.get<const NetworkIdentity>(entity);
        if (is_actor_pending_first_physics(identity.net_id)) {
            continue;
        }
        RenderEntityState state = render_state_from_world_entity(
            world_,
            entity,
            entity_id_for_net_id(identity.net_id));
        const EntityKind& kind = view.get<const EntityKind>(entity);
        if (kind.actor_type == ActorType::kPlayer) {
            state.player_number = player_number_for_peer(identity.owner_peer);
        }
        if (kind.type == EntityType::kProjectile &&
            world_.registry().all_of<ProjectileState>(entity)) {
            const ProjectileState& projectile =
                world_.registry().get<ProjectileState>(entity);
            state.collider_template_id =
                collider_template_id_for_projectile_template(
                    projectile.projectile_template_id);
        } else if (world_.registry().all_of<Hitbox>(entity)) {
            const Hitbox& hitbox = world_.registry().get<Hitbox>(entity);
            state.collider_template_id = hitbox.collider_template_id;
        } else if (kind.type == EntityType::kActor && state.template_id != 0u) {
            state.collider_template_id =
                collider_template_id_for_actor_template(state.template_id);
        } else {
            state.collider_template_id = 0;
        }
        render_states_.push_back(state);
    }
}

void KernelEngine::rebuild_render_states_from_snapshot(
    std::uint64_t client_render_time_us) {
    const auto render_template_id =
        [](const ClientReplicatedEntity& entity) -> std::uint32_t {
        if (entity.type == EntityType::kActor) {
            return entity.actor_template_id;
        }
        if (entity.type == EntityType::kProjectile) {
            return entity.projectile_template_id;
        }
        if (entity.type == EntityType::kProp &&
            entity.item_instance_id != 0u &&
            entity.item_template_id != 0u) {
            return entity.item_template_id;
        }
        return entity.entity_template_id;
    };
    render_states_.clear();
    append_predicted_local_render_state();
    append_predicted_projectile_render_states();
    append_predicted_throw_render_states();

    WorldSnapshot render_snapshot;
    const WorldSnapshot& snapshot =
        build_interpolated_snapshot(client_render_time_us, &render_snapshot)
            ? render_snapshot
            : latest_client_snapshot_;
    current_render_time_us_ =
        tick_time_us(snapshot.header.server_tick, tick_loop_.fixed_delta_seconds());
    has_client_render_time_ = true;
    // The snapshot header's tick is floored to a whole tick; a prop in flight
    // is evaluated at the unrounded instant the interpolation landed on, so it
    // moves every frame the way an interpolated entity does.
    std::uint64_t thrown_render_time_us = current_render_time_us_;
    client_render_server_time_us(client_render_time_us, &thrown_render_time_us);
    render_server_time_us_ = thrown_render_time_us;
    // Past the newest snapshot the header stays on the newest tick, but the
    // events released on the render instant have to keep pace with everything
    // else drawn there. The same floor to a whole tick as before.
    if (render_clock_.has) {
        current_render_time_us_ = tick_time_us(
            tick_for_time_us(
                render_server_time_us_, tick_loop_.fixed_delta_seconds()),
            tick_loop_.fixed_delta_seconds());
    }
    release_deferred_flight_despawns();
    // A server-only projectile lives on the world timeline like everything
    // else drawn from snapshots, but its reliable spawn made it drawable the
    // moment it arrived -- an interpolation delay early. A bottle's blast
    // showed up while the bottle was still visibly on its way to it.
    const auto before_its_spawn = [&](const ClientReplicatedEntity& candidate) {
        return candidate.type == EntityType::kProjectile &&
            candidate.has_spawn_tick &&
            (local_client_peer_id_ == 0u ||
             candidate.owner_peer != local_client_peer_id_) &&
            thrown_render_time_us < tick_time_us(
                candidate.spawn_tick, tick_loop_.fixed_delta_seconds());
    };
    std::unordered_set<NetId> rendered_entities;
    for (const PredictedProjectile& projectile : predicted_projectiles_) {
        if (projectile.net_id != 0) {
            rendered_entities.insert(projectile.net_id);
        }
    }
    // A prop this client threw is drawn by its prediction until the world
    // timeline has caught up with the end of its flight.
    for (const PredictedThrow& predicted_throw : predicted_throws_) {
        if (predicted_throw.net_id != 0u) {
            rendered_entities.insert(predicted_throw.net_id);
        }
    }
    for (const EntitySnapshot& entity : snapshot.entities) {
        if (has_predicted_local_entity_ && entity.net_id == local_player_net_id_) {
            continue;
        }
        if (client_snapshot_entity_is_tombstoned(
                entity.net_id,
                snapshot.header.server_tick)) {
            continue;
        }
        if (has_predicted_projectile_net_id(entity.net_id) ||
            is_predicted_throw_net_id(entity.net_id)) {
            rendered_entities.insert(entity.net_id);
            continue;
        }
        auto replicated = std::find_if(
            client_replicated_entities_.begin(),
            client_replicated_entities_.end(),
            [&entity](const ClientReplicatedEntity& replicated_entity) {
                return replicated_entity.net_id == entity.net_id;
            });
        if (replicated == client_replicated_entities_.end()) {
            continue;
        }
        if (before_its_spawn(*replicated)) {
            // Claimed, so the omitted-entity pass below does not draw it either.
            rendered_entities.insert(entity.net_id);
            continue;
        }
        if (entity.type == EntityType::kActor &&
            replicated->actor_template_id == 0u) {
            continue;
        }
        // Not its collider: a marker collides with nothing and names none, and
        // is there to be seen.
        if (entity.type == EntityType::kProjectile &&
            replicated->projectile_template_id == 0u) {
            continue;
        }

        EntitySnapshot render_entity = entity;
        render_entity.item_template_id = replicated->item_template_id;
        render_entity.item_instance_id = replicated->item_instance_id;
        render_entity.world_item_mode = replicated->world_item_mode;
        render_entity.carrier_entity_id = replicated->carrier_entity_id;
        const bool use_reliable_prop_state =
            entity.type == EntityType::kProp && replicated->has_prop_state &&
            static_cast<std::int32_t>(
                snapshot.header.server_tick - replicated->prop_state_tick) <= 0;
        if (use_reliable_prop_state) {
            if ((replicated->prop_state_fields & kPropStateChangeTransform) != 0u) {
                render_entity.position = replicated->position;
                render_entity.rotation = replicated->rotation;
            }
            if ((replicated->prop_state_fields & kPropStateChangeVelocity) != 0u) {
                render_entity.velocity = replicated->velocity;
            }
            if ((replicated->prop_state_fields & kPropStateChangeHealth) != 0u) {
                render_entity.hp = replicated->hp;
                render_entity.max_hp = replicated->max_hp;
                render_entity.state_flags &= ~kSnapshotStateFlagHpUnknown;
            }
        }
        // A prop in flight is drawn from its own trajectory instead of from the
        // snapshot sample. This is not smoothing: the server steps the throw
        // with projectile_position_at over the same anchor, model and gravity,
        // so the two agree exactly, and anything that changes the flight --
        // an impulse, a correction -- arrives as a prop-state record and
        // re-anchors it. What it buys is independence from the send set, where
        // a weight-1 prop record among a crowd of weight-8 actors can go the
        // full kMaxSnapshotsWithoutSend between samples; the interpolator can
        // only render that as hold-then-jump.
        glm::vec3 thrown_position{0.0f, 0.0f, 0.0f};
        glm::vec3 thrown_velocity{0.0f, 0.0f, 0.0f};
        if (thrown_prop_render_transform(
                *replicated,
                thrown_render_time_us,
                &thrown_position,
                &thrown_velocity)) {
            render_entity.position = thrown_position;
            render_entity.velocity = thrown_velocity;
            // Still in the air on the world timeline, whatever the record that
            // ended the flight has already written.
            render_entity.world_item_mode = KernelWorldItemMode_InFlight;
            render_entity.carrier_entity_id = 0u;
        }
        if ((render_entity.state_flags & kSnapshotStateFlagHpUnknown) != 0u) {
            if (replicated->hp_known) {
                render_entity.hp = replicated->hp;
                render_entity.max_hp = replicated->max_hp;
                render_entity.state_flags &= ~kSnapshotStateFlagHpUnknown;
            }
        }
        render_states_.push_back(render_state_from_snapshot_entity(
            render_entity,
            entity_id_for_net_id(entity.net_id)));
        RenderEntityState& state = render_states_.back();
        state.template_id = render_template_id(*replicated);
        // Snapshots carry no spawn tick for a prop; its spawn packet did.
        if (replicated->type == EntityType::kProp) {
            state.spawn_tick = replicated->spawn_tick;
        }
        if (state.entity_type == static_cast<std::uint16_t>(EntityType::kActor) &&
            replicated->actor_template_id != 0u) {
            state.collider_template_id =
                collider_template_id_for_actor_template(replicated->actor_template_id);
        } else if (
            state.entity_type == static_cast<std::uint16_t>(EntityType::kProjectile)) {
            state.collider_template_id = replicated->collider_template_id;
            // Whose it is and which cast it came from: a compact or beam
            // record carries neither, the spawn record both.
            state.owner_peer = replicated->owner_peer;
            state.action_instance_id = replicated->action_instance_id;
        } else {
            state.collider_template_id = replicated->collider_template_id;
        }
        rendered_entities.insert(entity.net_id);
        replicated->active = true;
        replicated->shelter_net_id = entity.shelter_net_id;
        replicated->shelter_seat = entity.shelter_seat;
        if (entity.has_held_weapon) {
            replicated->has_held_weapon = true;
            replicated->held_weapon_id = entity.held_weapon_id;
        }
        if (entity.player_number != 0u) {
            replicated->player_number = entity.player_number;
        }
        if (!use_reliable_prop_state) {
            replicated->position = entity.position;
            replicated->rotation = entity.rotation;
            replicated->velocity = entity.velocity;
        }
        if (!use_reliable_prop_state &&
            (entity.state_flags & kSnapshotStateFlagHpUnknown) == 0u) {
            replicated->hp = render_entity.hp;
            replicated->max_hp = render_entity.max_hp;
            replicated->hp_known = true;
        }
    }

    for (const ClientReplicatedEntity& entity : client_replicated_entities_) {
        const auto tombstone = client_despawned_entities_.find(entity.net_id);
        if (entity.net_id == local_player_net_id_ ||
            rendered_entities.find(entity.net_id) != rendered_entities.end() ||
            tombstone != client_despawned_entities_.end()) {
            continue;
        }
        if (entity.type == EntityType::kActor && entity.actor_template_id == 0u) {
            continue;
        }
        if (entity.type == EntityType::kProjectile &&
            entity.projectile_template_id == 0u) {
            continue;
        }
        if (before_its_spawn(entity)) {
            continue;
        }
        // A stationary marker is sent once and never again, so it is always
        // here rather than in the snapshot -- and its spawn record is exact.
        // It shows for its own lifetime only: a root held past that for its
        // derived chain is still needed, but no longer drawn.
        bool exact_marker = false;
        if (entity.type == EntityType::kProjectile) {
            const RuntimeProjectileTemplate* marker_template =
                catalog_runtime_.find_projectile_template(
                    entity.projectile_template_id);
            if (marker_template != nullptr &&
                marker_template->projectile_type == ProjectileType::kStandard &&
                marker_template->speed == 0.0f &&
                marker_template->collision_mask == KERNEL_COLLISION_MASK_NONE) {
                exact_marker = true;
                if (entity.has_spawn_tick &&
                    render_server_time_us_ >=
                        tick_time_us(
                            entity.spawn_tick + marker_template->lifetime_ticks,
                            tick_loop_.fixed_delta_seconds())) {
                    continue;
                }
            }
        }
        const std::uint32_t collider_template_id =
            entity.type == EntityType::kActor
                ? collider_template_id_for_actor_template(entity.actor_template_id)
                : entity.collider_template_id;
        // This loop is the omitted case -- entities the render snapshot has no
        // record for -- which is exactly where a starved prop lands, so a prop
        // in flight is evaluated here rather than drawn at the last position it
        // was sampled at. It is derived from an authoritative anchor, not
        // guessed, so it is reported Predicted rather than Stale.
        glm::vec3 position = entity.position;
        glm::vec3 velocity{0.0f, 0.0f, 0.0f};
        const bool thrown = thrown_prop_render_transform(
            entity,
            thrown_render_time_us,
            &position,
            &velocity);
        render_states_.push_back(RenderEntityState{
            entity_id_for_net_id(entity.net_id),
            entity.net_id,
            static_cast<std::uint16_t>(entity.type),
            static_cast<std::uint16_t>(entity.actor_type),
            entity.owner_peer,
            to_kernel_vec3(position),
            to_kernel_quat(entity.rotation),
            to_kernel_vec3(velocity),
            entity.hp_known ? entity.hp : static_cast<std::uint16_t>(0),
            entity.hp_known ? entity.max_hp : static_cast<std::uint16_t>(0),
            0,
            entity.hp_known ? 0u : kVisualFlagHpUnknown,
            0,
            entity.action_instance_id,
            exact_marker ? RenderEntityStatus_Active
            : thrown     ? RenderEntityStatus_Predicted
                         : RenderEntityStatus_Stale,
            render_template_id(entity),
            collider_template_id,
            KernelActionRuntimeView{sizeof(KernelActionRuntimeView)},
            KernelVec3{1.0f, 0.0f, 0.0f},
            entity.item_instance_id,
            entity.world_item_mode,
            0,
            0,
            entity.carrier_entity_id,
        });
        if (thrown) {
            render_states_.back().world_item_mode = KernelWorldItemMode_InFlight;
            render_states_.back().carrier_entity_id = 0u;
        }
        if (entity.type == EntityType::kProp) {
            render_states_.back().spawn_tick = entity.spawn_tick;
        }
        render_states_.back().shelter_net_id = entity.shelter_net_id;
        render_states_.back().shelter_seat = entity.shelter_seat;
        if (entity.has_held_weapon) {
            render_states_.back().has_held_weapon = 1u;
            render_states_.back().held_weapon_id = entity.held_weapon_id;
        }
        if (entity.actor_type == ActorType::kPlayer) {
            render_states_.back().player_number = entity.player_number;
        }
    }

    // A rider is drawn in its mount's seat, not where its own samples put it:
    // the two records can be of different ticks. One whose mount this client
    // does not have -- it has not arrived yet, or is already gone -- is on its
    // own.
    for (RenderEntityState& rider : render_states_) {
        if (rider.carrier_entity_id == 0u ||
            rider.entity_type != static_cast<std::uint16_t>(EntityType::kActor)) {
            continue;
        }
        const auto mount = std::find_if(
            render_states_.begin(),
            render_states_.end(),
            [&rider](const RenderEntityState& candidate) {
                return candidate.net_id == rider.carrier_entity_id;
            });
        const KernelEntityTemplateDefinition* mount_template =
            mount == render_states_.end()
                ? nullptr
                : find_entity_template(entity_templates_, mount->template_id);
        if (mount_template == nullptr || mount_template->has_seat == 0u) {
            rider.carrier_entity_id = 0u;
            continue;
        }
        rider.position = to_kernel_vec3(
            from_kernel_vec3(mount->position) +
            from_kernel_quat(mount->rotation) *
                from_kernel_vec3(mount_template->seat_offset));
        rider.rotation = mount->rotation;
        rider.velocity = mount->velocity;
    }

    // The derived chains, stepped to the render instant and drawn there.
    const float fixed_delta = tick_loop_.fixed_delta_seconds();
    if (fixed_delta > 0.0f) {
        derived_chains_.advance_to_tick(
            static_cast<std::uint32_t>(
                static_cast<double>(render_server_time_us_) /
                (static_cast<double>(fixed_delta) * 1000000.0)),
            fixed_delta,
            prediction_physics_world_ != nullptr ? prediction_physics_world_.get()
                                                 : world_.collision_world());
        derived_chains_.append_render_states(
            render_server_time_us_,
            fixed_delta,
            [this]() { return allocate_predicted_entity_id(); },
            &render_states_);
    }
}

void KernelEngine::publish_snapshot() {
    const std::uint32_t server_time_ms = static_cast<std::uint32_t>(
        tick_loop_.current_tick() * tick_loop_.fixed_delta_seconds() * 1000.0f);
    // Built once and shared: by latest_snapshot_ here, and by every session
    // below, each of which only filters it.
    const WorldSnapshot world_snapshot =
        build_shared_world_snapshot(server_time_ms);
    latest_snapshot_ = world_snapshot;
    latest_snapshot_.header.last_processed_input_seq =
        local_last_processed_input_seq_;
    filter_pending_first_physics_actors(&latest_snapshot_);
    spdlog::debug(
        "{}",
        fmt::format(
            "snapshot tick={} entities={}",
            latest_snapshot_.header.server_tick,
            latest_snapshot_.entities.size()));

    choose_lock_records_to_send();
    if (config_.mode == KernelMode_ListenServer &&
        listen_server_transport_ != nullptr) {
        local_listen_session_.peer = kLocalListenPeerId;
        local_listen_session_.player = local_player_net_id_;
        local_listen_session_.last_processed_input_seq = local_last_processed_input_seq_;
        local_listen_session_.welcomed = local_player_net_id_ != 0;
        WorldSnapshot peer_snapshot =
            build_relevant_snapshot(local_listen_session_, world_snapshot);
        sync_session_relevance(&local_listen_session_, peer_snapshot);
        drop_unannounced_entities(local_listen_session_, &peer_snapshot);
        // The lock records ride the first packet, so it leaves room for them.
        WorldSnapshot records;
        lock_records_for(local_listen_session_, &records);
        const std::size_t record_bytes = snapshot_lock_record_bytes(records);
        const WorldSnapshot send_snapshot = build_snapshot_send_set(
            local_listen_session_,
            peer_snapshot,
            snapshot_send_set_budget(kSnapshotMaxPacketsPerInterval) -
                record_bytes);
        std::vector<WorldSnapshot> parts = split_snapshot_for_packets(
            send_snapshot, kSnapshotSendBudgetBytes - record_bytes);
        if (!parts.empty()) {
            parts.front().lock_missiles = std::move(records.lock_missiles);
            parts.front().lock_strikes = std::move(records.lock_strikes);
        }
        for (const WorldSnapshot& part : parts) {
            const std::vector<std::uint8_t> packet =
                encode_snapshot_packet(
                    part,
                    next_packet_sequence(kLocalListenPeerId));
            if (!listen_server_transport_->Send(
                    kLocalListenPeerId,
                    packet.data(),
                    static_cast<std::uint32_t>(packet.size()),
                    SendMode::kUnreliable,
                    ChannelId::kSnapshot)) {
                push_event(KernelEventType_Error, 0, kLocalListenPeerId, 7);
            } else {
                record_sent_packet(
                    static_cast<std::uint32_t>(packet.size()),
                    SendMode::kUnreliable,
                    ChannelId::kSnapshot);
            }
        }
    }

    if (is_server_mode(config_.mode)) {
        for (PeerSession& session : peer_sessions_) {
            if (!session.welcomed) {
                continue;
            }
            WorldSnapshot peer_snapshot =
                build_relevant_snapshot(session, world_snapshot);
            sync_session_relevance(&session, peer_snapshot);
            drop_unannounced_entities(session, &peer_snapshot);
            // One send set for the interval, over as many independent
            // packets as it fills (kSnapshotMaxPacketsPerInterval).
            // The lock records ride the first packet of the interval, once,
            // and it leaves room for them (D14).
            WorldSnapshot records;
            lock_records_for(session, &records);
            const std::size_t record_bytes = snapshot_lock_record_bytes(records);
            const WorldSnapshot send_snapshot = build_snapshot_send_set(
                session,
                peer_snapshot,
                snapshot_send_set_budget(kSnapshotMaxPacketsPerInterval) -
                    record_bytes);
            std::vector<WorldSnapshot> parts = split_snapshot_for_packets(
                send_snapshot, kSnapshotSendBudgetBytes - record_bytes);
            if (!parts.empty()) {
                parts.front().lock_missiles = std::move(records.lock_missiles);
                parts.front().lock_strikes = std::move(records.lock_strikes);
            }
            for (const WorldSnapshot& part : parts) {
                const std::vector<std::uint8_t> packet =
                    encode_snapshot_packet(
                        part,
                        next_packet_sequence(session.peer));
                if (!transport_->Send(
                        session.peer,
                        packet.data(),
                        static_cast<std::uint32_t>(packet.size()),
                        SendMode::kUnreliable,
                        ChannelId::kSnapshot)) {
                    push_event(KernelEventType_Error, 0, session.peer, 7);
                } else {
                    record_sent_packet(
                        static_cast<std::uint32_t>(packet.size()),
                        SendMode::kUnreliable,
                        ChannelId::kSnapshot);
                }
            }
        }
    }
    // What was chosen has gone to everyone who sees it; what was not waits in
    // the pending lists for the next snapshot.
    sending_lock_missiles_.clear();
    sending_lock_strike_records_.clear();
}

void KernelEngine::send_gameplay_catalog_manifest_request() {
    GameplayCatalogManifestRequestPacket request;
    const std::vector<std::uint8_t> packet =
        encode_gameplay_catalog_manifest_request_packet(
            request,
            next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        fail_gameplay_catalog_sync(KernelGameplayCatalogSyncError_Transport);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kSession);
    gameplay_catalog_sync_state_ =
        KernelGameplayCatalogSyncState_FetchingManifest;
    gameplay_catalog_sync_elapsed_us_ = 0;
}

void KernelEngine::send_client_handshake() {
    if (client_handshake_sent_) {
        return;
    }

    const std::vector<std::uint8_t> packet =
        encode_handshake_packet(
            make_client_handshake(catalog_version_, catalog_hash_),
            next_packet_sequence(kServerPeerId));
    if (!transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        push_event(KernelEventType_Error, 0, kServerPeerId, 9);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kSession);
    client_handshake_sent_ = true;
}

void KernelEngine::pump_gameplay_catalog_transfers() {
    if (!is_server_mode(config_.mode) || transport_ == nullptr ||
        gameplay_catalog_sync_bundle_.empty()) {
        return;
    }
    for (auto iter = gameplay_catalog_transfers_.begin();
         iter != gameplay_catalog_transfers_.end();) {
        std::size_t chunks_sent = 0;
        while (iter->second.offset < gameplay_catalog_sync_bundle_.size() &&
               chunks_sent < 4) {
            const std::size_t chunk_size = std::min(
                kGameplayCatalogBundleChunkBytes,
                gameplay_catalog_sync_bundle_.size() - iter->second.offset);
            GameplayCatalogBundleChunkPacket chunk;
            std::copy(
                std::begin(gameplay_catalog_manifest_.bundle_sha256),
                std::end(gameplay_catalog_manifest_.bundle_sha256),
                chunk.bundle_sha256.begin());
            chunk.offset = static_cast<std::uint32_t>(iter->second.offset);
            chunk.total_size =
                static_cast<std::uint32_t>(gameplay_catalog_sync_bundle_.size());
            chunk.bytes.assign(
                gameplay_catalog_sync_bundle_.begin() + iter->second.offset,
                gameplay_catalog_sync_bundle_.begin() +
                    iter->second.offset + chunk_size);
            const std::vector<std::uint8_t> packet =
                encode_gameplay_catalog_bundle_chunk_packet(
                    chunk,
                    next_packet_sequence(iter->first));
            if (!transport_->Send(
                    iter->first,
                    packet.data(),
                    static_cast<std::uint32_t>(packet.size()),
                    SendMode::kReliable,
                    ChannelId::kSession)) {
                push_event(KernelEventType_Error, 0, iter->first, 29);
                break;
            }
            record_sent_packet(
                static_cast<std::uint32_t>(packet.size()),
                SendMode::kReliable,
                ChannelId::kSession);
            iter->second.offset += chunk_size;
            ++chunks_sent;
        }
        if (iter->second.offset >= gameplay_catalog_sync_bundle_.size()) {
            iter = gameplay_catalog_transfers_.erase(iter);
        } else {
            ++iter;
        }
    }
}

void KernelEngine::fail_gameplay_catalog_sync(
    KernelGameplayCatalogSyncError error) {
    gameplay_catalog_sync_error_ = error;
    gameplay_catalog_sync_state_ = KernelGameplayCatalogSyncState_Failed;
    downloaded_gameplay_catalog_bundle_.clear();
}

void KernelEngine::send_clock_sync_ping(
    PeerSession* session,
    std::uint64_t server_time_us) {
    if (session == nullptr || !session->welcomed || transport_ == nullptr) {
        return;
    }

    const std::uint32_t nonce = next_clock_sync_nonce_++;
    PingPongPacket ping{nonce, server_time_us, 0, 0};
    ping.server_rtt_us = session->last_clock_sync_rtt_us;
    ping.server_jitter_us = session->last_clock_sync_jitter_us;
    const std::vector<std::uint8_t> packet =
        encode_ping_pong_packet(ping, next_packet_sequence(session->peer));
    if (!transport_->Send(
            session->peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        push_event(KernelEventType_Error, 0, session->peer, 21);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kSession);

    session->pending_clock_sync_nonce = nonce;
    session->pending_clock_sync_server_time_us = server_time_us;
    session->pending_clock_sync_wall_time_us = steady_now_us();
    session->last_clock_sync_sent_server_time_us = server_time_us;
}

void KernelEngine::send_due_clock_sync_pings(std::uint64_t server_time_us) {
    if (!is_server_mode(config_.mode)) {
        return;
    }
    for (PeerSession& session : peer_sessions_) {
        if (!session.welcomed || session.pending_clock_sync_nonce != 0) {
            continue;
        }
        if (!session.has_clock_sync ||
            server_time_us >= session.last_clock_sync_sent_server_time_us +
                                  kClockSyncIntervalUs) {
            send_clock_sync_ping(&session, server_time_us);
        }
    }
}

void KernelEngine::send_reliable_event(PeerId peer, const KernelEvent& event) {
    const std::vector<std::uint8_t> packet =
        encode_reliable_event_packet(event, next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, event.net_id, peer, 15);
    } else {
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
    }
}

void KernelEngine::send_gameplay_request_outcome(
    PeerId peer,
    const KernelGameplayRequestOutcome& outcome) {
    const std::vector<std::uint8_t> packet =
        encode_gameplay_request_outcome_packet(
            outcome, next_packet_sequence(peer));
    if (!transport_->Send(
            peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, outcome.prop_entity_id, peer, 32);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
}

void KernelEngine::flush_network_gameplay_request_outcomes() {
    for (const auto& [peer, outcome] : pending_network_gameplay_outcomes_) {
        send_gameplay_request_outcome(peer, outcome);
    }
    pending_network_gameplay_outcomes_.clear();
}

bool KernelEngine::send_inventory_snapshot(
    PeerSession* session,
    KernelInventoryContainerId container_id) {
    if (session == nullptr || !session->welcomed) return false;
    const InventoryContainerRecord* container =
        item_store_.find_container(container_id);
    if (container == nullptr || !can_observe_container(*session, *container)) {
        return false;
    }
    std::vector<InventorySnapshotEntry> entries;
    entries.reserve(container->slots.size());
    for (std::uint16_t slot = 0; slot < container->slots.size(); ++slot) {
        const KernelItemInstanceId id = container->slots[slot];
        if (id == 0u) continue;
        entries.push_back(InventorySnapshotEntry{
            slot,
            inventory_wire_item(item_store_.item_view(id)),
        });
    }
    const std::size_t page_count_size = std::max<std::size_t>(
        1u,
        (entries.size() + kInventorySnapshotEntriesPerPage - 1u) /
            kInventorySnapshotEntriesPerPage);
    if (page_count_size > UINT16_MAX) return false;
    ITransport* target_transport =
        session->peer == kLocalListenPeerId && listen_server_transport_ != nullptr
        ? static_cast<ITransport*>(listen_server_transport_)
        : transport_.get();
    if (target_transport == nullptr) return false;
    for (std::size_t page_index = 0; page_index < page_count_size; ++page_index) {
        const std::size_t begin = page_index * kInventorySnapshotEntriesPerPage;
        const std::size_t end = std::min(
            entries.size(), begin + kInventorySnapshotEntriesPerPage);
        InventorySnapshotPagePacket page;
        page.inventory_container_id = container_id;
        page.owner_entity_id = container->owner_entity_id;
        page.revision = container->revision;
        page.slot_capacity = container->slot_capacity;
        page.page_index = static_cast<std::uint16_t>(page_index);
        page.page_count = static_cast<std::uint16_t>(page_count_size);
        page.container_kind = container->kind;
        if (begin < end) {
            page.entries.assign(entries.begin() + begin, entries.begin() + end);
        }
        const std::vector<std::uint8_t> packet =
            encode_inventory_snapshot_page_packet(
                page, next_packet_sequence(session->peer));
        if (packet.empty() || !target_transport->Send(
                session->peer,
                packet.data(),
                static_cast<std::uint32_t>(packet.size()),
                SendMode::kReliable,
                ChannelId::kReliableEvent)) {
            return false;
        }
        network_stats_.inventory_snapshot_bytes_sent += packet.size();
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
    }
    session->inventory_revisions[container_id] = container->revision;
    return true;
}

bool KernelEngine::send_inventory_delta_batch(
    PeerSession* session,
    KernelInventoryContainerId container_id,
    std::span<const KernelInventoryDelta> deltas) {
    if (session == nullptr || !session->welcomed || deltas.empty()) return false;
    const InventoryContainerRecord* container =
        item_store_.find_container(container_id);
    if (container == nullptr || !can_observe_container(*session, *container)) {
        return false;
    }
    InventoryDeltaBatchPacket batch;
    batch.inventory_container_id = container_id;
    batch.first_revision = deltas.front().revision;
    batch.records.reserve(deltas.size());
    for (const KernelInventoryDelta& delta : deltas) {
        InventoryDeltaRecord record;
        record.type = static_cast<KernelInventoryDeltaType>(delta.type);
        record.slot = delta.slot;
        record.previous_slot = delta.previous_slot;
        record.changed_fields = delta.changed_fields;
        record.item = inventory_wire_item(delta.item);
        batch.records.push_back(std::move(record));
    }
    const std::vector<std::uint8_t> packet =
        encode_inventory_delta_batch_packet(
            batch,
            next_packet_sequence(session->peer));
    ITransport* target_transport =
        session->peer == kLocalListenPeerId && listen_server_transport_ != nullptr
        ? static_cast<ITransport*>(listen_server_transport_)
        : transport_.get();
    if (packet.empty() || target_transport == nullptr ||
        !target_transport->Send(
            session->peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    session->inventory_revisions[container_id] = deltas.back().revision;
    network_stats_.inventory_delta_bytes_sent += packet.size();
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

bool KernelEngine::can_observe_container(
    const PeerSession& session,
    const InventoryContainerRecord& container) const {
    if (session.player == 0u) {
        return false;
    }
    if (container.owner_entity_id == session.player) {
        return true;
    }
    const std::optional<entt::entity> player = world_.find_entity(session.player);
    const Sheltered* sheltered = player.has_value()
        ? world_.registry().try_get<Sheltered>(*player)
        : nullptr;
    return sheltered != nullptr && sheltered->shelter_net_id != 0u &&
        sheltered->shelter_net_id == container.owner_entity_id;
}

std::vector<KernelInventoryContainerId> KernelEngine::observed_containers(
    const PeerSession& session) const {
    std::vector<KernelInventoryContainerId> observed =
        item_store_.containers_for_owner(session.player);
    const std::optional<entt::entity> player = world_.find_entity(session.player);
    const Sheltered* sheltered = player.has_value()
        ? world_.registry().try_get<Sheltered>(*player)
        : nullptr;
    if (sheltered != nullptr && sheltered->shelter_net_id != 0u) {
        for (const KernelInventoryContainerId id :
             item_store_.containers_for_owner(sheltered->shelter_net_id)) {
            observed.push_back(id);
        }
    }
    return observed;
}

bool KernelEngine::send_inventory_container_closed(
    PeerSession* session,
    KernelInventoryContainerId container_id) {
    if (session == nullptr || !session->welcomed) return false;
    const std::vector<std::uint8_t> packet = encode_inventory_container_closed_packet(
        InventoryContainerClosedPacket{container_id},
        next_packet_sequence(session->peer));
    ITransport* target_transport =
        session->peer == kLocalListenPeerId && listen_server_transport_ != nullptr
        ? static_cast<ITransport*>(listen_server_transport_)
        : transport_.get();
    if (packet.empty() || target_transport == nullptr ||
        !target_transport->Send(
            session->peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        return false;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
    return true;
}

void KernelEngine::handle_client_inventory_container_closed(
    const InventoryContainerClosedPacket& packet) {
    // A listen host's store is the authority's own; only a pure client holds
    // copies to drop.
    if (config_.mode != KernelMode_Client) {
        return;
    }
    (void)item_store_.destroy_container(packet.inventory_container_id);
    client_inventory_sync_states_.erase(packet.inventory_container_id);
    client_inventory_snapshot_assemblies_.erase(packet.inventory_container_id);
    client_inventory_resync_pending_.erase(packet.inventory_container_id);
}

void KernelEngine::flush_inventory_replication() {
    const auto flush_session = [&](PeerSession* session) {
        if (session == nullptr || !session->welcomed || session->player == 0u) {
            return;
        }
        const std::vector<KernelInventoryContainerId> observed =
            observed_containers(*session);
        // What it saw and no longer does -- a camp it left, a container that
        // is gone -- is closed, so its client drops the copy and a return
        // starts over from a full snapshot.
        for (auto cursor = session->inventory_revisions.begin();
             cursor != session->inventory_revisions.end();) {
            if (std::find(observed.begin(), observed.end(), cursor->first) ==
                    observed.end() ||
                item_store_.find_container(cursor->first) == nullptr) {
                // Kept until the close goes out, or the client would hold its
                // copy of a container it can no longer see.
                if (send_inventory_container_closed(session, cursor->first)) {
                    cursor = session->inventory_revisions.erase(cursor);
                } else {
                    ++cursor;
                }
            } else {
                ++cursor;
            }
        }
        for (const KernelInventoryContainerId container_id : observed) {
            const InventoryContainerRecord* container =
                item_store_.find_container(container_id);
            if (container == nullptr) continue;
            const auto cursor = session->inventory_revisions.find(container_id);
            if (cursor == session->inventory_revisions.end()) {
                send_inventory_snapshot(session, container_id);
                continue;
            }
            if (cursor->second >= container->revision) continue;
            const std::vector<KernelInventoryDelta> deltas =
                item_store_.inventory_deltas_since(
                    container_id,
                    cursor->second,
                    kInventoryDeltaRecordsPerPacket);
            if (deltas.empty() || deltas.front().revision != cursor->second + 1u) {
                send_inventory_snapshot(session, container_id);
                continue;
            }
            send_inventory_delta_batch(session, container_id, deltas);
        }
    };
    if (config_.mode == KernelMode_ListenServer) {
        flush_session(&local_listen_session_);
    }
    for (PeerSession& session : peer_sessions_) flush_session(&session);
}

void KernelEngine::request_inventory_snapshot(
    KernelInventoryContainerId container_id,
    std::uint64_t client_revision) {
    if (config_.mode != KernelMode_Client || transport_ == nullptr ||
        container_id == 0u ||
        !client_inventory_resync_pending_.insert(container_id).second) {
        return;
    }
    const std::vector<std::uint8_t> packet =
        encode_inventory_snapshot_request_packet(
            InventorySnapshotRequestPacket{container_id, client_revision},
            next_packet_sequence(kServerPeerId));
    if (!packet.empty() && transport_->Send(
            kServerPeerId,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
    } else {
        client_inventory_resync_pending_.erase(container_id);
    }
}

void KernelEngine::broadcast_reliable_event(const KernelEvent& event) {
    for (const PeerSession& session : peer_sessions_) {
        if (!session.welcomed) {
            continue;
        }
        send_reliable_event(session.peer, event);
    }
}

std::uint32_t KernelEngine::next_packet_sequence(PeerId destination) {
    std::uint32_t& next = next_packet_sequence_by_peer_[destination];
    if (next == 0) {
        next = 1;
    }
    return next++;
}

void KernelEngine::record_received_packet_sequence(
    const TransportEvent& transport_event) {
    if (!network_stats_enabled()) {
        return;
    }
    PacketHeader header;
    if (!decode_packet_header(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &header)) {
        return;
    }

    ReceiveSequenceState& sequence_state =
        received_sequences_by_peer_[transport_event.peer];
    if (sequence_state.received_count == 0) {
        sequence_state.last_sequence = header.sequence;
        sequence_state.received_count = 1;
        ++received_packet_count_;
        network_stats_.loss_ratio = 0.0f;
        return;
    }

    const std::uint32_t sequence_delta =
        header.sequence - sequence_state.last_sequence;
    constexpr std::uint32_t kForwardSequenceWindow = UINT32_C(0x80000000);
    if (sequence_delta > 0 && sequence_delta < kForwardSequenceWindow) {
        lost_packet_count_ += static_cast<std::uint64_t>(sequence_delta - 1);
        sequence_state.last_sequence = header.sequence;
        ++sequence_state.received_count;
        ++received_packet_count_;
    }

    const std::uint64_t expected_packet_count =
        received_packet_count_ + lost_packet_count_;
    network_stats_.loss_ratio =
        expected_packet_count == 0
            ? 0.0f
            : static_cast<float>(
                  static_cast<double>(lost_packet_count_) /
                  static_cast<double>(expected_packet_count));
}

void KernelEngine::record_sent_packet(
    std::uint32_t packet_size,
    SendMode mode,
    ChannelId channel) {
    if (!network_stats_enabled()) {
        return;
    }
    const auto cost_start = std::chrono::steady_clock::now();
    ++network_stats_.packet_count_sent;
    network_stats_.max_packet_size =
        std::max(network_stats_.max_packet_size, packet_size);
    if (mode == SendMode::kReliable) {
        network_stats_.reliable_bytes_sent += packet_size;
    } else {
        network_stats_.unreliable_bytes_sent += packet_size;
    }
    if (channel == ChannelId::kSnapshot) {
        network_stats_.snapshot_bytes_sent += packet_size;
    } else if (channel == ChannelId::kReliableEvent) {
        network_stats_.event_bytes_sent += packet_size;
    } else if (channel == ChannelId::kInput) {
        network_stats_.input_bytes_sent += packet_size;
    } else if (channel == ChannelId::kPresentation) {
        network_stats_.presentation_bytes_sent += packet_size;
    } else if (channel == ChannelId::kSession) {
        network_stats_.session_bytes_sent += packet_size;
    }
    if ((channel == ChannelId::kSnapshot ||
         channel == ChannelId::kReliableEvent) &&
        packet_size > kSnapshotSendBudgetBytes) {
        spdlog::warn(
            "[NetworkExample] large sync packet size={} warning_threshold={} "
            "send_mode={} channel={}",
            packet_size,
            kSnapshotSendBudgetBytes,
            send_mode_name(mode),
            channel_name(channel));
    }
    if (detailed_network_stats_enabled()) {
        network_stats_.packet_serialization_cost_us +=
            std::max<std::uint64_t>(1, elapsed_cost_us(cost_start));
    }
}

void KernelEngine::record_packet_deserialization_cost(std::uint64_t cost_us) {
    if (!detailed_network_stats_enabled()) {
        return;
    }
    network_stats_.packet_deserialization_cost_us +=
        std::max<std::uint64_t>(1, cost_us);
}

void KernelEngine::queue_hit_debug_records(
    const std::vector<ConfirmedDamage>& ready_damage) {
    for (const ConfirmedDamage& damage : ready_damage) {
        KernelDebugInfo debug_info{};
        debug_info.struct_size = sizeof(KernelDebugInfo);
        debug_info.tick = damage.server_tick;
        debug_info.record_type = KernelDebugRecordType_Hit;
        debug_info.data.hit.source_net_id = damage.source_net_id;
        debug_info.data.hit.target_net_id = damage.target_net_id;
        debug_info.data.hit.weapon_id = damage.source_code;
        debug_info.data.hit.position = to_kernel_vec3(damage.hit_position);
        push_debug_record(debug_info);
    }
}

KernelEngine::PeerSession* KernelEngine::result_session_for_peer(PeerId peer) {
    if (config_.mode == KernelMode_ListenServer &&
        local_listen_session_.welcomed && local_listen_session_.peer == peer) {
        return &local_listen_session_;
    }
    return find_session(peer);
}

void KernelEngine::queue_local_action_result(
    PeerSession* session,
    const KernelLocalActionResult& result) {
    if (session == nullptr || result.action_instance_id == 0u) {
        return;
    }
    const bool is_new = session->recent_action_results.find(
        result.action_instance_id) == session->recent_action_results.end();
    session->recent_action_results[result.action_instance_id] = result;
    if (is_new) {
        session->recent_action_result_order.push_back(result.action_instance_id);
        if (session->recent_action_result_order.size() >
            kRecentActionResultCapacity) {
            const std::uint32_t expired =
                session->recent_action_result_order.front();
            session->recent_action_result_order.erase(
                session->recent_action_result_order.begin());
            session->recent_action_results.erase(expired);
        }
    }
    const auto duplicate = std::find_if(
        session->pending_action_results.begin(),
        session->pending_action_results.end(),
        [&result](const KernelLocalActionResult& pending) {
            return pending.action_instance_id == result.action_instance_id &&
                   pending.confirmed_commit_count ==
                       result.confirmed_commit_count &&
                   pending.result == result.result &&
                   pending.authoritative_tick == result.authoritative_tick;
        });
    if (duplicate == session->pending_action_results.end()) {
        session->pending_action_results.push_back(result);
        if (network_stats_enabled()) {
            ++network_stats_.local_action_results_generated;
            if (result.result == KernelLocalActionResultType_Accepted) {
                ++network_stats_.local_action_results_accepted;
            } else if (result.result == KernelLocalActionResultType_Corrected) {
                ++network_stats_.local_action_results_corrected;
            } else {
                ++network_stats_.local_action_results_rejected;
            }
        }
    } else if (network_stats_enabled()) {
        ++network_stats_.local_action_result_server_duplicates_suppressed;
    }
}

void KernelEngine::prepare_server_action_intent(
    PeerSession* session,
    KernelPlayerInput* input) {
    if (session == nullptr || input == nullptr ||
        input->action_intent.action_instance_id == 0u) {
        if (session != nullptr && input != nullptr &&
            input->action_intent.action_instance_id == 0u &&
            (input->action_intent.binding_id != 0u ||
             input->action_intent.flags != 0u ||
             input->action_intent.reserved != 0u) &&
            network_stats_enabled()) {
            ++network_stats_.zero_action_instance_attempts;
        }
        return;
    }
    const KernelActionIntent intent = input->action_intent;
    auto reject = [this, session, input, intent](
                      KernelLocalActionResultReason reason) {
        queue_local_action_result(
            session,
            KernelLocalActionResult{
                intent.action_instance_id,
                0u,
                KernelLocalActionResultType_Rejected,
                static_cast<std::uint8_t>(reason),
                tick_loop_.current_tick(),
            });
        input->action_intent = KernelActionIntent{};
    };
    if (intent.flags != 0u || intent.reserved != 0u ||
        (intent.binding_id != KernelActionBinding_PrimaryFire &&
         intent.binding_id != KernelActionBinding_Reload)) {
        reject(KernelLocalActionResultReason_InvalidActionId);
        return;
    }
    const auto cached = session->recent_action_results.find(
        intent.action_instance_id);
    if (cached != session->recent_action_results.end()) {
        if (network_stats_enabled()) {
            ++network_stats_.local_action_result_server_duplicates_suppressed;
        }
        queue_local_action_result(session, cached->second);
        input->action_intent = KernelActionIntent{};
        return;
    }
    if (session->active_action_instance_id == intent.action_instance_id) {
        if (network_stats_enabled()) {
            ++network_stats_.local_action_result_server_duplicates_suppressed;
        }
        input->action_intent = KernelActionIntent{};
        return;
    }
    if (session->action_instance_high_water != 0u &&
        static_cast<std::int32_t>(
            intent.action_instance_id - session->action_instance_high_water) <= 0) {
        if (network_stats_enabled()) {
            ++network_stats_.action_instance_collisions;
        }
        reject(KernelLocalActionResultReason_InvalidActionId);
        return;
    }
    session->action_instance_high_water = intent.action_instance_id;
    if (session->active_action_instance_id != 0u) {
        reject(KernelLocalActionResultReason_Busy);
        return;
    }

    const auto actor = world_.find_entity(session->player);
    if (!actor.has_value() ||
        !world_.registry().all_of<WeaponState, WeaponTuning>(*actor)) {
        reject(KernelLocalActionResultReason_MissingActor);
        return;
    }
    if (world_.registry().all_of<Health>(*actor) &&
        world_.registry().get<Health>(*actor).hp == 0u) {
        reject(KernelLocalActionResultReason_Dead);
        return;
    }
    WeaponState& weapon = world_.registry().get<WeaponState>(*actor);
    const WeaponTuning& tuning = world_.registry().get<WeaponTuning>(*actor);
    const std::size_t weapon_id = input->selected_weapon;
    const std::size_t weapon_slot =
        find_weapon_slot(weapon, input->selected_weapon);
    if (weapon_slot >= weapon.weapon_slot_count ||
        !tuning.configured[weapon_id]) {
        reject(KernelLocalActionResultReason_MissingTemplate);
        return;
    }
    const WeaponMechanicsDefinition& definition = tuning.definitions[weapon_id];
    const std::uint32_t action_template_id =
        intent.binding_id == KernelActionBinding_PrimaryFire
            ? definition.fire_action_template_id
            : definition.reload_action_template_id;
    const RuntimeActionTemplate* action_template =
        world_.find_action_template(action_template_id);
    if (action_template == nullptr) {
        reject(KernelLocalActionResultReason_MissingTemplate);
        return;
    }
    if (intent.binding_id == KernelActionBinding_PrimaryFire) {
        if (weapon.is_reloading) {
            reject(KernelLocalActionResultReason_Reloading);
            return;
        }
        if (weapon.ammo[weapon_slot] < action_template->ammo_cost_per_commit) {
            reject(KernelLocalActionResultReason_NoAmmo);
            return;
        }
        if (projected_primary_commit_is_blocked(
                tick_loop_.current_tick(),
                action_template->commit_offset_ticks,
                weapon.next_primary_commit_tick[weapon_slot])) {
            reject(KernelLocalActionResultReason_Cooldown);
            return;
        }
    } else if (
        weapon.ammo[weapon_slot] >= definition.magazine_size ||
        weapon.reserve_magazines[weapon_slot] == 0u) {
        reject(KernelLocalActionResultReason_EffectFailed);
        return;
    }
    session->active_action_instance_id = intent.action_instance_id;
    session->active_action_template_id = action_template_id;
    session->active_action_binding_id = intent.binding_id;
    session->active_action_commit_count = 0u;
}

void KernelEngine::flush_local_action_results(PeerSession* session) {
    if (session == nullptr || session->pending_action_results.empty()) {
        return;
    }
    const std::size_t max_results_per_packet = std::max<std::size_t>(
        1u,
        (config_.network_stats.action_packet_budget_bytes -
         std::min(
             static_cast<std::size_t>(
                 config_.network_stats.action_packet_budget_bytes),
             kActionBatchFixedBytes)) /
            kLocalActionResultRecordBytes);
    std::size_t offset = 0;
    while (offset < session->pending_action_results.size()) {
        const std::size_t end = std::min(
            session->pending_action_results.size(),
            offset + max_results_per_packet);
        LocalActionResultBatchPacket batch{};
        batch.server_tick = tick_loop_.current_tick();
        batch.records.assign(
            session->pending_action_results.begin() + offset,
            session->pending_action_results.begin() + end);
        const std::vector<std::uint8_t> packet =
            encode_local_action_result_batch_packet(
                batch,
                next_packet_sequence(session->peer));
        const bool local_listen =
            config_.mode == KernelMode_ListenServer &&
            session == &local_listen_session_ &&
            listen_server_transport_ != nullptr;
        const bool sent = local_listen
            ? listen_server_transport_->Send(
                  session->peer,
                  packet.data(),
                  static_cast<std::uint32_t>(packet.size()),
                  SendMode::kReliable,
                  ChannelId::kReliableEvent)
            : transport_->Send(
                  session->peer,
                  packet.data(),
                  static_cast<std::uint32_t>(packet.size()),
                  SendMode::kReliable,
                  ChannelId::kReliableEvent);
        if (!sent) {
            push_event(KernelEventType_Error, session->player, session->peer, 29);
            return;
        }
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent);
        if (network_stats_enabled()) {
            const std::uint32_t record_count =
                static_cast<std::uint32_t>(end - offset);
            network_stats_.local_action_results_sent += record_count;
            network_stats_.local_action_result_bytes_sent += packet.size();
            ++network_stats_.local_action_result_batch_count;
            network_stats_.local_action_result_batch_record_count += record_count;
            network_stats_.max_local_action_result_batch_size = std::max(
                network_stats_.max_local_action_result_batch_size,
                record_count);
        }
        offset = end;
    }
    session->pending_action_results.clear();
}

void KernelEngine::finalize_server_action_outcomes(
    const std::vector<ActionOutcome>& outcomes) {
    if (!is_server_mode(config_.mode)) {
        return;
    }
    for (const ActionOutcome& outcome : outcomes) {
        PeerSession* session = result_session_for_peer(outcome.owner_peer);
        // A peer owns more actors than its player -- a summoned ally is
        // spawned with the summoner's owner_peer -- but only the player's
        // actions are the session's. Another actor numbers its actions on its
        // own counter from 1, so its results would land on the player's ids:
        // the client takes an id it already holds a result for as a resend and
        // drops the player's next intent under it, and the other actor's
        // Staggered or KnockedBack would shut the player's own action gate.
        // Its commits still go out as remote presentation below.
        if (session != nullptr && outcome.actor_net_id != session->player) {
            session = nullptr;
        }
        if (outcome.type == ActionOutcomeType::Admitted) {
            continue;
        }
        if (outcome.type == ActionOutcomeType::Completed) {
            if (session != nullptr &&
                session->active_action_instance_id == outcome.action_instance_id) {
                session->active_action_instance_id = 0u;
                session->active_action_template_id = 0u;
                session->active_action_binding_id = 0u;
                session->active_action_commit_count = 0u;
            }
            continue;
        }
        std::uint8_t result_type = KernelLocalActionResultType_Rejected;
        if (outcome.type == ActionOutcomeType::Committed) {
            result_type = KernelLocalActionResultType_Accepted;
        } else if (outcome.type == ActionOutcomeType::Corrected) {
            result_type = KernelLocalActionResultType_Corrected;
        }
        queue_local_action_result(
            session,
            KernelLocalActionResult{
                outcome.action_instance_id,
                outcome.confirmed_commit_count,
                result_type,
                static_cast<std::uint8_t>(outcome.reason),
                outcome.authoritative_tick,
            });
        if (session != nullptr && outcome.type == ActionOutcomeType::Committed) {
            session->active_action_commit_count =
                outcome.confirmed_commit_count;
        }
        // Rejected belongs here beside Corrected. The session claims the
        // instance optimistically when it forwards the intent, before the
        // simulation has had a say; if the simulation then refuses it -- most
        // often Busy, because the previous action is still in its recovery
        // window -- that claim has to be released again. Leaving it set wedges
        // the session for good: every later intent, fire and reload alike, is
        // refused as Busy by the check above while the simulation's own action
        // state sits idle at phase None. Only a reconnect cleared it, because
        // the claim outlives the actor it was made for.
        if ((outcome.type == ActionOutcomeType::Corrected ||
             outcome.type == ActionOutcomeType::Rejected) &&
            session != nullptr &&
            session->active_action_instance_id == outcome.action_instance_id) {
            session->active_action_instance_id = 0u;
            session->active_action_template_id = 0u;
            session->active_action_binding_id = 0u;
            session->active_action_commit_count = 0u;
        }
        if (outcome.type != ActionOutcomeType::Committed) {
            continue;
        }
        const std::uint8_t event_type =
            outcome.binding_id == KernelActionBinding_PrimaryFire
                ? KernelRemoteActionPresentationEventType_FireCommit
                : KernelRemoteActionPresentationEventType_ReloadCommit;
        KernelRemoteActionPresentationEvent presentation{
            outcome.actor_net_id,
            outcome.action_template_id,
            outcome.action_instance_id,
            outcome.confirmed_commit_count,
            1u,
            event_type,
            0u,
            0u,
        };
        if (!pending_server_remote_presentations_.empty()) {
            KernelRemoteActionPresentationEvent& previous =
                pending_server_remote_presentations_.back();
            if (previous.actor_net_id == presentation.actor_net_id &&
                previous.action_template_id == presentation.action_template_id &&
                previous.action_instance_id == presentation.action_instance_id &&
                previous.event_type == presentation.event_type &&
                previous.first_commit_index + previous.commit_count ==
                    presentation.first_commit_index &&
                previous.commit_count < UINT16_MAX) {
                ++previous.commit_count;
                continue;
            }
        }
        queue_server_remote_presentation(presentation);
    }
}

void KernelEngine::queue_server_remote_presentation(
    const KernelRemoteActionPresentationEvent& event) {
    auto priority = [](std::uint8_t event_type) {
        switch (event_type) {
            case KernelRemoteActionPresentationEventType_DeathTrigger:
                return 3;
            case KernelRemoteActionPresentationEventType_HitReaction:
                return 2;
            case KernelRemoteActionPresentationEventType_ReloadCommit:
            case KernelRemoteActionPresentationEventType_CastingCommit:
                return 1;
            default:
                return 0;
        }
    };
    if (network_stats_enabled()) {
        network_stats_.remote_presentation_records_generated +=
            event.commit_count;
    }
    if (pending_server_remote_presentations_.size() <
        kRemotePresentationDedupCapacity) {
        pending_server_remote_presentations_.push_back(event);
        return;
    }
    const auto lowest = std::min_element(
        pending_server_remote_presentations_.begin(),
        pending_server_remote_presentations_.end(),
        [&priority](
            const KernelRemoteActionPresentationEvent& lhs,
            const KernelRemoteActionPresentationEvent& rhs) {
            return priority(lhs.event_type) < priority(rhs.event_type);
        });
    if (lowest != pending_server_remote_presentations_.end() &&
        priority(event.event_type) > priority(lowest->event_type)) {
        if (network_stats_enabled()) {
            network_stats_.remote_presentation_budget_dropped +=
                lowest->commit_count;
        }
        *lowest = event;
    } else if (network_stats_enabled()) {
        network_stats_.remote_presentation_budget_dropped += event.commit_count;
    }
}

void KernelEngine::queue_status_effect_presentation(
    NetId target,
    std::uint32_t status_effect_id,
    std::uint32_t status_instance_id,
    std::uint8_t event_type,
    std::uint16_t stack_count) {
    if (!is_server_mode(config_.mode) || target == 0u ||
        status_effect_id == 0u || status_instance_id == 0u ||
        stack_count == 0u || stack_count > 32u ||
        (event_type != KernelRemoteActionPresentationEventType_StatusApplied &&
         event_type != KernelRemoteActionPresentationEventType_StatusRemoved &&
         event_type != KernelRemoteActionPresentationEventType_StatusUpdated)) {
        return;
    }
    queue_server_remote_presentation(KernelRemoteActionPresentationEvent{
        target,
        0u,
        0u,
        1u,
        1u,
        event_type,
        0u,
        0u,
        status_effect_id,
        status_instance_id,
        0u,
        0u,
        stack_count,
        0u,
    });
}

void KernelEngine::send_status_effect_state(PeerSession* session, NetId target) {
    if (session == nullptr || !session->welcomed || session->player != target) {
        return;
    }
    const std::optional<entt::entity> entity = world_.find_entity(target);
    if (!entity.has_value()) {
        return;
    }
    const StatusEffectState* state =
        world_.registry().try_get<StatusEffectState>(*entity);
    if (state == nullptr || state->revision == 0u ||
        state->active.size() > kMaxActiveStatusEffects) {
        return;
    }
    StatusEffectStatePacket packet;
    packet.server_tick = tick_loop_.current_tick();
    packet.target_net_id = target;
    packet.revision = state->revision;
    std::vector<const ActiveStatusEffect*> sorted;
    sorted.reserve(state->active.size());
    for (const ActiveStatusEffect& active : state->active) {
        sorted.push_back(&active);
    }
    std::sort(
        sorted.begin(),
        sorted.end(),
        [](const ActiveStatusEffect* lhs, const ActiveStatusEffect* rhs) {
            return lhs->instance_id < rhs->instance_id;
        });
    for (const ActiveStatusEffect* active : sorted) {
        packet.records.push_back(StatusEffectStateRecord{
            active->status_effect_id,
            active->instance_id,
            active->source,
            active->applied_tick,
            active->expire_tick,
            active->stack_count,
        });
    }
    if (config_.mode == KernelMode_ListenServer &&
        session == &local_listen_session_) {
        handle_client_status_effect_state(packet);
        return;
    }
    const std::vector<std::uint8_t> bytes =
        encode_status_effect_state_packet(
            packet,
            next_packet_sequence(session->peer));
    if (bytes.empty() ||
        !transport_->Send(
            session->peer,
            bytes.data(),
            static_cast<std::uint32_t>(bytes.size()),
            SendMode::kReliable,
            ChannelId::kReliableEvent)) {
        push_event(KernelEventType_Error, target, session->peer, 35);
        // Only a refusal is worth another try; a state the encoder rejects
        // would be rejected again.
        session->status_effect_state_retry = !bytes.empty();
        return;
    }
    session->status_effect_state_retry = false;
    record_sent_packet(
        static_cast<std::uint32_t>(bytes.size()),
        SendMode::kReliable,
        ChannelId::kReliableEvent);
}

// The whole state goes each time, so a retry is just the current one.
void KernelEngine::retry_status_effect_states() {
    for (PeerSession& session : peer_sessions_) {
        if (session.status_effect_state_retry) {
            session.status_effect_state_retry = false;
            send_status_effect_state(&session, session.player);
        }
    }
}

void KernelEngine::publish_status_effect_state(NetId target) {
    if (!is_server_mode(config_.mode) || target == 0u) {
        return;
    }
    if (config_.mode == KernelMode_ListenServer &&
        local_listen_session_.welcomed &&
        local_listen_session_.player == target) {
        send_status_effect_state(&local_listen_session_, target);
    }
    for (PeerSession& session : peer_sessions_) {
        if (session.welcomed && session.player == target) {
            send_status_effect_state(&session, target);
        }
    }
}

void KernelEngine::queue_remote_presentation_from_events(
    std::size_t first_event,
    std::size_t last_event,
    const std::vector<NetId>& actors_before_tick) {
    if (!is_server_mode(config_.mode)) {
        return;
    }
    auto allocate_id = [this]() {
        const std::uint32_t id = next_server_presentation_instance_id_++;
        if (next_server_presentation_instance_id_ == 0u) {
            next_server_presentation_instance_id_ = 1u;
        }
        return id == 0u ? 1u : id;
    };
    const std::size_t capped_last = std::min(last_event, events_.size());
    for (std::size_t index = first_event; index < capped_last; ++index) {
        const KernelEvent& event = events_[index];
        std::uint8_t event_type = UINT8_MAX;
        if (event.type == KernelEventType_DamageApplied &&
            std::binary_search(
                actors_before_tick.begin(), actors_before_tick.end(), event.net_id)) {
            event_type = KernelRemoteActionPresentationEventType_HitReaction;
        } else if (
            event.type == KernelEventType_EntityDestroyed &&
            std::binary_search(
                actors_before_tick.begin(), actors_before_tick.end(), event.net_id)) {
            event_type = KernelRemoteActionPresentationEventType_DeathTrigger;
        }
        if (event_type == UINT8_MAX) {
            continue;
        }
        queue_server_remote_presentation(KernelRemoteActionPresentationEvent{
            event.net_id,
            0u,
            allocate_id(),
            1u,
            1u,
            event_type,
            0u,
            0u,
        });
    }
}

void KernelEngine::flush_remote_action_presentation(
    PeerSession* session,
    const std::vector<KernelRemoteActionPresentationEvent>& events) {
    if (session == nullptr || events.empty()) {
        return;
    }
    std::vector<KernelRemoteActionPresentationEvent> relevant;
    relevant.reserve(events.size());
    for (const KernelRemoteActionPresentationEvent& event : events) {
        const bool is_local_target = event.actor_net_id == session->player;
        const bool target_relevant =
            session->relevant_entities.find(event.actor_net_id) !=
            session->relevant_entities.end();
        if (is_local_target || !target_relevant) {
            if (network_stats_enabled()) {
                network_stats_.remote_presentation_relevance_filtered +=
                    event.commit_count;
            }
            continue;
        }
        relevant.push_back(event);
    }
    auto priority = [](std::uint8_t event_type) {
        switch (event_type) {
            case KernelRemoteActionPresentationEventType_DeathTrigger:
                return 3;
            case KernelRemoteActionPresentationEventType_HitReaction:
                return 2;
            case KernelRemoteActionPresentationEventType_ReloadCommit:
            case KernelRemoteActionPresentationEventType_CastingCommit:
                return 1;
            default:
                return 0;
        }
    };
    std::stable_sort(
        relevant.begin(),
        relevant.end(),
        [&priority](
            const KernelRemoteActionPresentationEvent& lhs,
            const KernelRemoteActionPresentationEvent& rhs) {
            return priority(lhs.event_type) > priority(rhs.event_type);
        });
    if (relevant.empty()) {
        return;
    }
    const std::size_t max_records_per_packet = std::max<std::size_t>(
        1u,
        (config_.network_stats.action_packet_budget_bytes -
         std::min(
             static_cast<std::size_t>(
                 config_.network_stats.action_packet_budget_bytes),
             kActionBatchFixedBytes)) /
            kRemotePresentationRecordBytes);
    const std::uint64_t now_us = current_server_time_us();
    refill_byte_token_bucket(
        &session->remote_presentation_budget,
        config_.network_stats
            .remote_presentation_client_budget_bytes_per_second,
        now_us);
    refill_byte_token_bucket(
        &server_remote_presentation_budget_,
        config_.network_stats
            .remote_presentation_server_budget_bytes_per_second,
        now_us);
    const std::uint64_t available_bytes = std::min(
        session->remote_presentation_budget.tokens,
        server_remote_presentation_budget_.tokens);
    const std::size_t max_budget_records =
        available_bytes <= kActionBatchFixedBytes
            ? 0u
            : static_cast<std::size_t>(
                  (available_bytes - kActionBatchFixedBytes) /
                  kRemotePresentationRecordBytes);
    const std::size_t delivered_records = std::min(
        relevant.size(),
        std::min(max_records_per_packet, max_budget_records));
    if (network_stats_enabled() && delivered_records < relevant.size()) {
        for (std::size_t index = delivered_records; index < relevant.size(); ++index) {
            network_stats_.remote_presentation_budget_dropped +=
                relevant[index].commit_count;
        }
    }
    relevant.resize(delivered_records);
    if (relevant.empty()) {
        return;
    }
    RemoteActionPresentationBatchPacket batch{};
    batch.server_tick = tick_loop_.current_tick();
    batch.records = std::move(relevant);
    const std::vector<std::uint8_t> packet =
        encode_remote_action_presentation_batch_packet(
            batch,
            next_packet_sequence(session->peer));
    const bool local_listen =
        config_.mode == KernelMode_ListenServer &&
        session == &local_listen_session_ &&
        listen_server_transport_ != nullptr;
    const bool sent = local_listen
        ? listen_server_transport_->Send(
              session->peer,
              packet.data(),
              static_cast<std::uint32_t>(packet.size()),
              SendMode::kUnreliable,
              ChannelId::kPresentation)
        : transport_->Send(
              session->peer,
              packet.data(),
              static_cast<std::uint32_t>(packet.size()),
              SendMode::kUnreliable,
              ChannelId::kPresentation);
    if (!sent) {
        push_event(KernelEventType_Error, session->player, session->peer, 30);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kUnreliable,
        ChannelId::kPresentation);
    session->remote_presentation_budget.tokens -= packet.size();
    server_remote_presentation_budget_.tokens -= packet.size();
    if (network_stats_enabled()) {
        std::uint32_t commits = 0u;
        for (const KernelRemoteActionPresentationEvent& event : batch.records) {
            commits += event.commit_count;
        }
        network_stats_.remote_presentation_records_sent += commits;
        network_stats_.remote_action_presentation_bytes_sent += packet.size();
        ++network_stats_.remote_presentation_batch_count;
        network_stats_.remote_presentation_batch_record_count +=
            batch.records.size();
        network_stats_.max_remote_presentation_batch_size = std::max(
            network_stats_.max_remote_presentation_batch_size,
            static_cast<std::uint32_t>(batch.records.size()));
    }
}

// A combat event is a presentation cue, sent to whoever can see it and timed
// to the timeline they see it on. Its subject is net_id -- the one who fired,
// or the one who was hit -- and peer_id is the peer whose action it was.
//
// Who: a session hears of it if it can see the subject, if the subject is its
// own player, or if it is the one who acted. One far from both hears nothing:
// it has nothing to draw it on, and the channel is reliable, so every event
// sent to it costs the same as one that matters.
//
// When: the one who acted is looking at their own action, predicted now, so
// theirs is presented the moment it arrives. Everyone else sees the action on
// the world timeline, an interpolation delay behind the server, so theirs waits
// for the world to be drawn at its tick -- or a hit lands before the swing that
// dealt it. An event already timed keeps its time: a rewound hitscan hit is
// stamped with the instant its shooter saw.
void KernelEngine::broadcast_combat_events(
    std::size_t first_event,
    std::size_t last_event) {
    if (!is_server_mode(config_.mode) || transport_ == nullptr) {
        return;
    }
    const std::size_t capped_last = std::min(last_event, events_.size());
    for (std::size_t index = first_event; index < capped_last; ++index) {
        const KernelEvent& event = events_[index];
        if (!is_authoritative_combat_event(event.type)) {
            continue;
        }
        for (const PeerSession& session : peer_sessions_) {
            if (!session.welcomed) {
                continue;
            }
            const bool acted = event.peer_id != 0u && event.peer_id == session.peer;
            if (!acted && event.net_id != session.player &&
                !session.relevant_entities.contains(event.net_id)) {
                continue;
            }
            KernelEvent sent = event;
            if (acted) {
                sent.presentation_time_us = 0u;
            } else if (sent.presentation_time_us == 0u) {
                sent.presentation_time_us =
                    tick_time_us(event.tick, tick_loop_.fixed_delta_seconds());
            }
            send_reliable_event(session.peer, sent);
        }
    }
}

void KernelEngine::handle_server_handshake(const TransportEvent& transport_event) {
    HandshakePacket handshake;
    const auto decode_start = std::chrono::steady_clock::now();
    if (!decode_handshake_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &handshake)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        push_event(KernelEventType_Error, 0, transport_event.peer, 9);
        return;
    }
    record_packet_deserialization_cost(elapsed_cost_us(decode_start));

    const std::uint32_t reject_reason =
        handshake_reject_reason(handshake, catalog_version_, catalog_hash_);
    if (reject_reason != 0) {
        const KernelBuildInfo build_info = current_build_info();
        spdlog::warn(
            "[NetworkExample] Connection rejected reason={} peer={} "
            "local_protocol_version={} remote_protocol_version={} "
            "local_snapshot_schema_version={} remote_snapshot_schema_version={} "
            "local_packet_schema_version={} remote_packet_schema_version={} "
            "local_catalog_version={} remote_catalog_version={} "
            "local_catalog_hash={} remote_catalog_hash={} "
            "local_module_version={} remote_module_version={} "
            "local_git_commit={} remote_git_commit={}",
            disconnect_reason_name(reject_reason),
            transport_event.peer,
            build_info.protocol_version,
            handshake.protocol_version,
            build_info.snapshot_schema_version,
            handshake.snapshot_schema_version,
            build_info.packet_schema_version,
            handshake.packet_schema_version,
            catalog_version_,
            handshake.catalog_version,
            catalog_hash_,
            handshake.catalog_hash,
            build_info.module_version,
            handshake.module_version,
            build_info.git_commit,
            handshake.git_commit);
        const DisconnectPacket disconnect{reject_reason};
        const std::vector<std::uint8_t> packet =
            encode_disconnect_packet(
                disconnect,
                next_packet_sequence(transport_event.peer));
        if (!transport_->Send(
                transport_event.peer,
                packet.data(),
                static_cast<std::uint32_t>(packet.size()),
                SendMode::kReliable,
                ChannelId::kSession)) {
            push_event(KernelEventType_Error, 0, transport_event.peer, 12);
        } else {
            record_sent_packet(
                static_cast<std::uint32_t>(packet.size()),
                SendMode::kReliable,
                ChannelId::kSession);
        }
        return;
    }

    PeerSession* session = find_session(transport_event.peer);
    if (session == nullptr) {
        const NetId player = world_.spawn_player(
            transport_event.peer,
            glm::vec3{0.0f, 0.0f, 0.0f});
        register_actor_for_first_physics(player);
        PeerSession joined{transport_event.peer, player, 0, false};
        joined.player_number = lowest_free_player_number();
        peer_sessions_.push_back(std::move(joined));
        session = &peer_sessions_.back();
        push_event(KernelEventType_PlayerJoined, player, transport_event.peer);
        push_event(
            KernelEventType_EntitySpawned,
            player,
            transport_event.peer,
            static_cast<std::uint32_t>(EntityType::kActor));
    }

    const WelcomePacket welcome{
        transport_event.peer,
        session->player,
        tick_loop_.current_tick(),
        config_.tick.server_tick_rate,
        config_.tick.snapshot_rate,
        catalog_version_,
        catalog_hash_,
        session_rules_.actor_blocking_mode,
    };
    const std::vector<std::uint8_t> packet =
        encode_welcome_packet(
            welcome,
            next_packet_sequence(transport_event.peer));
    if (!transport_->Send(
            transport_event.peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        push_event(KernelEventType_Error, 0, transport_event.peer, 12);
        return;
    }
    record_sent_packet(
        static_cast<std::uint32_t>(packet.size()),
        SendMode::kReliable,
        ChannelId::kSession);

    session->welcomed = true;
    send_clock_sync_ping(session, current_server_time_us());
    publish_snapshot();
}

void KernelEngine::handle_server_gameplay_catalog_manifest_request(
    const TransportEvent& transport_event) {
    GameplayCatalogManifestRequestPacket request;
    if (!decode_gameplay_catalog_manifest_request_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &request)) {
        return;
    }

    GameplayCatalogSyncErrorPacket error;
    bool has_error = false;
    if (request.protocol_version != kProtocolVersion ||
        request.snapshot_schema_version != kSnapshotSchemaVersion ||
        request.packet_schema_version != kPacketSchemaVersion) {
        error.error_code = GameplayCatalogSyncErrorCode::kVersionMismatch;
        has_error = true;
    } else if (gameplay_catalog_sync_bundle_.empty()) {
        error.error_code = GameplayCatalogSyncErrorCode::kBundleUnavailable;
        has_error = true;
    }

    std::vector<std::uint8_t> packet;
    if (has_error) {
        packet = encode_gameplay_catalog_sync_error_packet(
            error,
            next_packet_sequence(transport_event.peer));
    } else {
        GameplayCatalogManifestPacket manifest;
        manifest.catalog_version = gameplay_catalog_manifest_.catalog_version;
        manifest.catalog_hash = gameplay_catalog_manifest_.catalog_hash;
        manifest.bundle_size = gameplay_catalog_manifest_.bundle_size;
        std::copy(
            std::begin(gameplay_catalog_manifest_.bundle_sha256),
            std::end(gameplay_catalog_manifest_.bundle_sha256),
            manifest.bundle_sha256.begin());
        std::memcpy(
            manifest.entry_path,
            gameplay_catalog_manifest_.entry_path,
            sizeof(manifest.entry_path));
        std::memcpy(
            manifest.content_namespace,
            gameplay_catalog_manifest_.content_namespace,
            sizeof(manifest.content_namespace));
        packet = encode_gameplay_catalog_manifest_packet(
            manifest,
            next_packet_sequence(transport_event.peer));
    }
    if (!transport_->Send(
            transport_event.peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession)) {
        push_event(KernelEventType_Error, 0, transport_event.peer, 28);
    } else {
        record_sent_packet(
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession);
    }
}

void KernelEngine::handle_server_gameplay_catalog_bundle_request(
    const TransportEvent& transport_event) {
    GameplayCatalogBundleRequestPacket request;
    if (!decode_gameplay_catalog_bundle_request_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &request)) {
        return;
    }
    if (gameplay_catalog_sync_bundle_.empty() ||
        !std::equal(
            request.bundle_sha256.begin(),
            request.bundle_sha256.end(),
            std::begin(gameplay_catalog_manifest_.bundle_sha256))) {
        const GameplayCatalogSyncErrorPacket error{
            gameplay_catalog_sync_bundle_.empty()
                ? GameplayCatalogSyncErrorCode::kBundleUnavailable
                : GameplayCatalogSyncErrorCode::kInvalidRequest};
        const std::vector<std::uint8_t> packet =
            encode_gameplay_catalog_sync_error_packet(
                error,
                next_packet_sequence(transport_event.peer));
        transport_->Send(
            transport_event.peer,
            packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            SendMode::kReliable,
            ChannelId::kSession);
        return;
    }
    gameplay_catalog_transfers_[transport_event.peer] = GameplayCatalogTransfer{};
}

void KernelEngine::handle_client_gameplay_catalog_manifest(
    const TransportEvent& transport_event) {
    GameplayCatalogManifestPacket manifest;
    if (!decode_gameplay_catalog_manifest_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &manifest)) {
        return;
    }
    if (gameplay_catalog_sync_state_ !=
            KernelGameplayCatalogSyncState_FetchingManifest ||
        manifest.bundle_size == 0 ||
        manifest.bundle_size > gameplay_catalog_sync_max_bundle_size_ ||
        manifest.entry_path[0] == '\0' ||
        !is_valid_content_namespace(manifest.content_namespace)) {
        fail_gameplay_catalog_sync(
            manifest.bundle_size > gameplay_catalog_sync_max_bundle_size_
                ? KernelGameplayCatalogSyncError_BundleTooLarge
                : KernelGameplayCatalogSyncError_InvalidManifest);
        return;
    }
    gameplay_catalog_manifest_ = KernelGameplayCatalogManifest{};
    gameplay_catalog_manifest_.struct_size =
        sizeof(KernelGameplayCatalogManifest);
    gameplay_catalog_manifest_.catalog_version = manifest.catalog_version;
    gameplay_catalog_manifest_.catalog_hash = manifest.catalog_hash;
    gameplay_catalog_manifest_.bundle_size = manifest.bundle_size;
    std::copy(
        manifest.bundle_sha256.begin(),
        manifest.bundle_sha256.end(),
        std::begin(gameplay_catalog_manifest_.bundle_sha256));
    std::memcpy(
        gameplay_catalog_manifest_.entry_path,
        manifest.entry_path,
        sizeof(gameplay_catalog_manifest_.entry_path));
    std::memcpy(
        gameplay_catalog_manifest_.content_namespace,
        manifest.content_namespace,
        sizeof(gameplay_catalog_manifest_.content_namespace));
    gameplay_catalog_sync_state_ =
        KernelGameplayCatalogSyncState_ManifestReady;
    gameplay_catalog_sync_elapsed_us_ = 0;
}

void KernelEngine::handle_client_gameplay_catalog_bundle_chunk(
    const TransportEvent& transport_event) {
    GameplayCatalogBundleChunkPacket chunk;
    if (!decode_gameplay_catalog_bundle_chunk_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &chunk)) {
        return;
    }
    if (gameplay_catalog_sync_state_ !=
            KernelGameplayCatalogSyncState_Downloading ||
        chunk.total_size != gameplay_catalog_manifest_.bundle_size ||
        chunk.offset != downloaded_gameplay_catalog_bundle_.size() ||
        chunk.bytes.empty() ||
        chunk.offset + chunk.bytes.size() > chunk.total_size ||
        !std::equal(
            chunk.bundle_sha256.begin(),
            chunk.bundle_sha256.end(),
            std::begin(gameplay_catalog_manifest_.bundle_sha256))) {
        fail_gameplay_catalog_sync(KernelGameplayCatalogSyncError_InvalidBundle);
        return;
    }
    downloaded_gameplay_catalog_bundle_.insert(
        downloaded_gameplay_catalog_bundle_.end(),
        chunk.bytes.begin(),
        chunk.bytes.end());
    gameplay_catalog_sync_elapsed_us_ = 0;
    if (downloaded_gameplay_catalog_bundle_.size() ==
        gameplay_catalog_manifest_.bundle_size) {
        const std::array<std::uint8_t, 32> digest = compute_sha256(
            downloaded_gameplay_catalog_bundle_.data(),
            downloaded_gameplay_catalog_bundle_.size());
        if (!std::equal(
                digest.begin(),
                digest.end(),
                std::begin(gameplay_catalog_manifest_.bundle_sha256))) {
            fail_gameplay_catalog_sync(
                KernelGameplayCatalogSyncError_InvalidBundle);
            return;
        }
        gameplay_catalog_sync_state_ =
            KernelGameplayCatalogSyncState_BundleReady;
    }
}

void KernelEngine::handle_client_gameplay_catalog_sync_error(
    const TransportEvent& transport_event) {
    GameplayCatalogSyncErrorPacket error;
    if (!decode_gameplay_catalog_sync_error_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &error)) {
        return;
    }
    switch (error.error_code) {
        case GameplayCatalogSyncErrorCode::kUnsupported:
            fail_gameplay_catalog_sync(
                KernelGameplayCatalogSyncError_Unsupported);
            break;
        case GameplayCatalogSyncErrorCode::kBundleUnavailable:
            fail_gameplay_catalog_sync(
                KernelGameplayCatalogSyncError_BundleUnavailable);
            break;
        case GameplayCatalogSyncErrorCode::kVersionMismatch:
            fail_gameplay_catalog_sync(
                KernelGameplayCatalogSyncError_VersionMismatch);
            break;
        case GameplayCatalogSyncErrorCode::kInvalidRequest:
            fail_gameplay_catalog_sync(
                KernelGameplayCatalogSyncError_InvalidState);
            break;
    }
}

void KernelEngine::handle_server_session_message(const TransportEvent& transport_event) {
    GameplayCatalogManifestRequestPacket manifest_request;
    if (decode_gameplay_catalog_manifest_request_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &manifest_request)) {
        handle_server_gameplay_catalog_manifest_request(transport_event);
        return;
    }
    GameplayCatalogBundleRequestPacket bundle_request;
    if (decode_gameplay_catalog_bundle_request_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &bundle_request)) {
        handle_server_gameplay_catalog_bundle_request(transport_event);
        return;
    }
    PingPongPacket ping;
    auto decode_start = std::chrono::steady_clock::now();
    if (decode_ping_pong_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &ping)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_server_ping_pong(transport_event);
        return;
    }
    record_packet_deserialization_cost(elapsed_cost_us(decode_start));

    handle_server_handshake(transport_event);
}

void KernelEngine::handle_client_session_message(const TransportEvent& transport_event) {
    GameplayCatalogManifestPacket manifest;
    if (decode_gameplay_catalog_manifest_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &manifest)) {
        handle_client_gameplay_catalog_manifest(transport_event);
        return;
    }
    GameplayCatalogBundleChunkPacket chunk;
    if (decode_gameplay_catalog_bundle_chunk_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &chunk)) {
        handle_client_gameplay_catalog_bundle_chunk(transport_event);
        return;
    }
    GameplayCatalogSyncErrorPacket sync_error;
    if (decode_gameplay_catalog_sync_error_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &sync_error)) {
        handle_client_gameplay_catalog_sync_error(transport_event);
        return;
    }
    WelcomePacket welcome;
    auto decode_start = std::chrono::steady_clock::now();
    if (decode_welcome_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &welcome)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        if (!apply_welcome(welcome)) {
            push_event(KernelEventType_Error, 0, kServerPeerId, 30);
            clear_client_session();
            prediction_failed_ = true;
            return;
        }
        push_event(KernelEventType_PlayerJoined, 0, local_client_peer_id_);
        return;
    }

    PingPongPacket ping;
    decode_start = std::chrono::steady_clock::now();
    if (decode_ping_pong_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &ping)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        handle_client_ping_pong(transport_event);
        return;
    }

    DisconnectPacket disconnect;
    decode_start = std::chrono::steady_clock::now();
    if (decode_disconnect_packet(
            transport_event.payload.data(),
            transport_event.payload.size(),
            &disconnect)) {
        record_packet_deserialization_cost(elapsed_cost_us(decode_start));
        clear_client_session();
        push_event(KernelEventType_Disconnected, 0, kServerPeerId, disconnect.reason_code);
        return;
    }

    record_packet_deserialization_cost(elapsed_cost_us(decode_start));
    push_event(KernelEventType_Error, 0, transport_event.peer, 13);
}

KernelEngine::PeerSession* KernelEngine::find_session(PeerId peer) {
    auto found = std::find_if(
        peer_sessions_.begin(),
        peer_sessions_.end(),
        [peer](const PeerSession& session) {
            return session.peer == peer;
        });
    if (found == peer_sessions_.end()) {
        return nullptr;
    }
    return &(*found);
}

const KernelEngine::PeerSession* KernelEngine::find_session(PeerId peer) const {
    auto found = std::find_if(
        peer_sessions_.begin(),
        peer_sessions_.end(),
        [peer](const PeerSession& session) {
            return session.peer == peer;
        });
    if (found == peer_sessions_.end()) {
        return nullptr;
    }
    return &(*found);
}

std::uint8_t KernelEngine::lowest_free_player_number() const {
    for (std::uint32_t number = 1u; number <= 0xFFu; ++number) {
        bool taken = local_listen_session_.player == 0u
            ? false
            : local_listen_session_.player_number == number;
        for (const PeerSession& session : peer_sessions_) {
            taken = taken || session.player_number == number;
        }
        if (!taken) {
            return static_cast<std::uint8_t>(number);
        }
    }
    return 0u;
}

std::uint8_t KernelEngine::player_number_for_peer(PeerId peer) const {
    if (peer == 0u) {
        return 0u;
    }
    if (local_listen_session_.player != 0u && local_listen_session_.peer == peer) {
        return local_listen_session_.player_number;
    }
    const PeerSession* session = find_session(peer);
    return session != nullptr ? session->player_number : 0u;
}

void KernelEngine::remove_session(PeerId peer) {
    world_.clear_action_graph_batches_for_peer(peer);
    peer_sessions_.erase(
        std::remove_if(
            peer_sessions_.begin(),
            peer_sessions_.end(),
            [peer](const PeerSession& session) {
                return session.peer == peer;
            }),
        peer_sessions_.end());
}

}  // namespace network_example
