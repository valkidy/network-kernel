#ifndef GAME_SERVER_AI_PERCEPTION_ADAPTER_H_
#define GAME_SERVER_AI_PERCEPTION_ADAPTER_H_

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "ai_context.h"
#include "game_server/src/agent_runtime.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

inline std::size_t find_weapon_slot(
    const KernelServerEntityState& state,
    std::uint8_t weapon_id) {
    for (std::size_t slot = 0; slot < state.weapon_slot_count; ++slot) {
        if (state.weapon_ids[slot] == weapon_id) {
            return slot;
        }
    }
    return KERNEL_MAX_WEAPON_SLOTS;
}

struct SentryPerceptionSnapshot {
    bool has_self_state = false;
    KernelServerEntityState self_state{};
    bool has_visible_target = false;
    std::uint32_t target_id = 0;
    bool has_target_position = false;
    KernelVec3 target_position{0.0f, 0.0f, 0.0f};
    KernelVec3 vision_forward{1.0f, 0.0f, 0.0f};
    // Hit during the last update (AI plan D6, K1). The attacker is 0 when
    // nobody fired it, or when whoever did is no longer an actor; the source
    // is then where the hit landed rather than where it came from.
    bool damaged = false;
    std::uint32_t attacker_id = 0;
    KernelVec3 damage_source{0.0f, 0.0f, 0.0f};
};

// A player who is firing or charging a weapon that can hurt (playtest
// 2026-12-18 item 21): its fire action in Windup or Active, not a reload and
// not a harmless weapon's (`harmless: true`, Jump and Teleport). Kept for
// FiringPlayerTracker::kKeepTicks after it stops, counting, so each reader
// can apply its own grace.
struct PlayerThreat {
    std::uint32_t net_id = 0;
    // Feet, as KernelServerEntityState has it.
    KernelVec3 position{0.0f, 0.0f, 0.0f};
    KernelVec3 aim_direction{1.0f, 0.0f, 0.0f};
    // Zero while it fires.
    std::uint32_t ticks_since_firing = 0;
};

// Who is firing, once a tick for the whole population, off the actor
// snapshot. Remembers each player's last firing tick across ticks.
class FiringPlayerTracker {
public:
    static constexpr std::uint32_t kKeepTicks = 90;
    // Action templates that are never firing.
    void set_ignored_actions(std::vector<std::uint32_t> action_template_ids);
    void update(const ActorStateView& actors);
    const std::vector<PlayerThreat>& threats() const { return threats_; }

private:
    std::vector<std::uint32_t> ignored_actions_;
    std::vector<PlayerThreat> threats_;
    std::vector<PlayerThreat> scratch_;
};

// One tick's perception inputs for the whole population, taken once instead of
// once per agent.
//
// Both halves used to be a kernel call inside the controller loop.
// `Kernel_QueryVisionState` answers an agent-id query by walking its entire
// vision-state map and discarding the misses, so every agent asking for its own
// state made the loop quadratic; and the agent's own KernelServerEntityState had
// already been fetched, for every actor, by the resync a few lines earlier in
// the same tick.
//
// Reading a frame is equivalent to querying per agent, not merely close to it:
// between the snapshot and the controllers nothing mutates what it holds. The
// controllers only enqueue commands -- the one call named `Submit` writes an
// input buffer, not entity state -- and vision is recomputed inside
// Kernel_Update.
class PerceptionFrame {
public:
    // `actors` is the tick's actor snapshot. The frame indexes it rather than
    // copying it, so it has to outlive every read of this frame.
    void refresh(KernelHandle* kernel, const ActorStateView& actors);
    // For callers that have no snapshot of their own and take one here. The
    // manager passes the one it already has; this exists for the tests and
    // benches that drive a controller outside a manager tick.
    void refresh(KernelHandle* kernel);

    const KernelServerEntityState* actor_state(std::uint32_t net_id) const;
    const KernelVisionStateView* vision_state(std::uint32_t net_id) const;
    // The last hit on `net_id` in the last update, or null.
    const KernelDamageRecord* damage_to(std::uint32_t net_id) const;
    // Every actor of the tick's snapshot.
    const ActorStateView& actors() const { return actors_; }
    // Set by whoever owns the frame after refresh; a refresh leaves it alone.
    void set_player_threats(const std::vector<PlayerThreat>& threats) {
        player_threats_ = threats;
    }
    const std::vector<PlayerThreat>& player_threats() const { return player_threats_; }

private:
    void index_actors(const ActorStateView& actors);
    void refresh_vision_states(KernelHandle* kernel);
    void refresh_damage(KernelHandle* kernel);

    ActorStateView actors_{};
    // Owned only by the snapshot-less overload above; empty otherwise, and
    // never what `actors_` points at when the caller supplied its own.
    std::vector<KernelServerEntityState> owned_actors_;
    // Kept across ticks, like the manager's actor buffer, so a population that
    // has already been sized for does not reallocate every tick.
    std::vector<KernelVisionStateView> vision_buffer_;
    std::uint32_t vision_count_ = 0;
    std::unordered_map<std::uint32_t, std::uint32_t> actor_by_net_id_;
    std::unordered_map<std::uint32_t, std::uint32_t> vision_by_net_id_;
    std::vector<KernelDamageRecord> damage_buffer_;
    std::unordered_map<std::uint32_t, std::uint32_t> damage_by_victim_;
    std::vector<PlayerThreat> player_threats_;
};

class AiPerceptionAdapter {
public:
    static SentryPerceptionSnapshot build_sentry_snapshot(
        KernelHandle* kernel,
        const PerceptionFrame& frame,
        std::uint32_t agent_net_id);
    // Narrows `snapshot` to one target (a lock_target's): seen only while it
    // is in one of the agent's visible lists, whatever vision would have
    // picked. Everything else in the snapshot is left as it was.
    static void focus_on_target(
        KernelHandle* kernel,
        const PerceptionFrame& frame,
        std::uint32_t agent_net_id,
        std::uint32_t target_net_id,
        SentryPerceptionSnapshot* snapshot);

    // Gives `snapshot` whatever `eyes_net_id`, its mount, has picked out; what
    // it sees itself stands when the mount sees nobody.
    static void see_through(
        KernelHandle* kernel,
        const PerceptionFrame& frame,
        std::uint32_t eyes_net_id,
        SentryPerceptionSnapshot* snapshot);

    static ai::AIContext build_sentry_context(
        const SentryPerceptionSnapshot& snapshot,
        std::uint8_t weapon_id);
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_AI_PERCEPTION_ADAPTER_H_
