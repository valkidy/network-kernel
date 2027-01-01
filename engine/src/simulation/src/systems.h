#ifndef SIMULATION_SRC_SYSTEMS_H_
#define SIMULATION_SRC_SYSTEMS_H_

#include <cstdint>
#include <optional>
#include <vector>

#include <entt/entt.hpp>

#include "ai_intent.h"
#include "kernel/public/kernel_types.h"
#include "world/public/components.h"

namespace network_example {

class KernelEngine;
struct ActionGraphCommandBatch;

bool execute_action_graph_command_batch(
    KernelEngine& engine,
    const ActionGraphCommandBatch& batch,
    std::uint64_t server_time_us);
void simulate_status_effects(KernelEngine& engine, std::uint64_t server_time_us);
// Arms the drop for every actor whose last status suspension has ended since
// the last call: straight down, out of its own control, until it lands (a
// free-fall ImpulseLockout), with the anchor that lets a client draw it. Runs
// ahead of movement each tick.
void settle_status_suspensions(KernelEngine& engine);
struct ConfirmedDamage;

// Where a portal created at run time sends its arrivals, in place of its
// template's destination and forward (Kernel_ServerCreatePortal). forward is
// unit length, level or downward.
struct PortalPlacement {
    glm::vec3 destination{0.0f};
    glm::vec3 forward{0.0f, 0.0f, 1.0f};
    // The exit prop's rotation (Kernel_ServerCreatePortalWithExitRotation);
    // empty: turned to forward's yaw.
    std::optional<KernelQuat> exit_rotation;
};

class EntityLifecycleSystem {
public:
    // A portal template's entity brings its exit; `portal` replaces the
    // template's destination and forward, and is ignored for anything else.
    bool create_entity(
        KernelEngine& engine,
        const KernelServerEntityCreateInfo& create_info,
        NetId* out_net_id,
        bool publish_snapshot = true,
        const PortalPlacement* portal = nullptr) const;

    bool destroy_entity(
        KernelEngine& engine,
        NetId net_id,
        std::uint32_t reason) const;

    // An item prop picked up from afar (KERNEL_GAMEPLAY_REQUEST_FLAG_AIMED_PICKUP):
    // removed as KernelDespawnReason_AimedPickup, naming the picker to clients.
    bool destroy_aimed_pickup(
        KernelEngine& engine,
        NetId net_id,
        NetId picker_net_id) const;

    // Counts down every EntityLifetime and despawns what reaches zero.
    void update_entity_lifetimes(KernelEngine& engine) const;

    // Everything that has fallen below the kill floor. A
    // living actor's health is zeroed and its death appended to
    // health_depleted, so the ordinary death flow runs on it this tick; a
    // prop, or an actor with no health to lose, is destroyed here. Runs after
    // movement, ahead of process_health_depleted.
    void reclaim_fallen_entities(
        KernelEngine& engine,
        std::uint64_t server_time_us,
        std::vector<ConfirmedDamage>* health_depleted) const;

    void process_health_depleted(
        KernelEngine& engine,
        const std::vector<ConfirmedDamage>& health_depleted,
        std::uint64_t server_time_us) const;

    // Every entity damage emptied this tick: EntityDied, and the corpse is
    // stopped. Runs before destroy_dead_entities, for both death policies.
    void enter_death_state(
        KernelEngine& engine,
        const std::vector<ConfirmedDamage>& health_depleted) const;

    void destroy_dead_entities(
        KernelEngine& engine,
        const std::vector<ConfirmedDamage>& health_depleted) const;

    static bool stays_dormant_on_death(
        const entt::registry& registry,
        entt::entity entity);

private:
    bool destroy_entity_with_context(
        KernelEngine& engine,
        NetId net_id,
        std::uint32_t reason,
        NetId instigator,
        std::uint8_t source_code,
        const glm::vec3* event_position,
        bool execute_destroy_graph = true) const;

    void enforce_prop_population_limit(
        KernelEngine& engine,
        std::uint32_t population_group_id,
        NetId spawned_net_id) const;
};

class ActivationSystem {
public:
    bool activate_entity(
        KernelEngine& engine,
        const KernelServerEntityActivateInfo& activate_info) const;
};

class CollisionTriggerSystem {
public:
    void update(KernelEngine& engine, std::uint64_t server_time_us) const;
};

// Trigger volumes (ABI 103): which actors are in each, and the enter, overlap
// and exit graphs that follow from what changed since the last tick.
class OverlapTriggerSystem {
public:
    void update(KernelEngine& engine, std::uint64_t server_time_us) const;
};

class EntityStateSystem {
public:
    // A portal's action (ABI 103); see
    // KernelEntityTriggerActionType_Portal. Does nothing to a dead,
    // sheltered or non-actor target.
    void send_through_portal(
        KernelEngine& engine,
        NetId portal_net_id,
        NetId target_net_id) const;
    // A teleport (ABI 113); see KernelEntityTriggerActionType_Teleport. Does
    // nothing to a dead, sheltered or non-actor target.
    void teleport(
        KernelEngine& engine,
        NetId target_net_id,
        const glm::vec3& direction,
        float distance) const;
    bool set_actor_template(
        KernelEngine& engine,
        NetId net_id,
        std::uint32_t actor_template_id) const;
    // tell_clients: an actor it moves is announced as a teleport
    // (KERNEL_ACTOR_TELEPORT_CODE_PLACED), so clients cut their blend and drop
    // any knockback anchor. For the server's own placements -- the public
    // setter and any command but the AI's re-aim. Movers that announce
    // themselves (a blink, a portal) and spawn placement pass false.
    bool set_transform(
        KernelEngine& engine,
        NetId net_id,
        const KernelVec3& position,
        const KernelQuat& rotation,
        bool tell_clients = false) const;
    bool set_velocity(
        KernelEngine& engine,
        NetId net_id,
        const KernelVec3& velocity) const;
    bool set_state(
        KernelEngine& engine,
        NetId net_id,
        std::uint16_t animation_state,
        std::uint32_t visual_flags) const;
    // Brings a dead entity back where its body lies: full health, lifted by as
    // much of `lift_meters` as its capsule has headroom for, with nothing of
    // the old life left on it, and immune to damage for `invulnerable_ticks`.
    // False, and nothing touched, unless the entity is actually dead.
    bool revive(
        KernelEngine& engine,
        NetId net_id,
        float lift_meters,
        std::uint32_t invulnerable_ticks) const;
    // Puts an actor inside a building, or (shelter_net_id 0) takes it out.
    // See Kernel_ServerEnqueueEntityShelter for every rule. False, and nothing
    // touched, when the change is refused.
    bool set_shelter(
        KernelEngine& engine,
        NetId net_id,
        NetId shelter_net_id) const;
    // Launches an agent on a leap. See Kernel_ServerEnqueueEntityLeap for
    // every rule. False, and nothing touched, when the leap is refused.
    bool start_leap(
        KernelEngine& engine,
        NetId net_id,
        const KernelVec3& destination,
        std::uint32_t airtime_ticks,
        std::uint32_t fall_ticks = 0u,
        float apex_meters = 0.0f) const;
    // Starts an agent on a charge. See Kernel_ServerEnqueueEntityCharge for
    // every rule. False, and nothing touched, when the charge is refused.
    bool start_charge(
        KernelEngine& engine,
        NetId net_id,
        const KernelVec3& direction,
        float speed_meters_per_second,
        std::uint32_t duration_ticks,
        std::uint8_t weapon_id) const;
    // Puts one agent on another's back. See Kernel_ServerMountEntity for every
    // rule. False, and nothing touched, when it is refused.
    bool mount(
        KernelEngine& engine,
        NetId rider_net_id,
        NetId mount_net_id,
        std::uint32_t thrown_recovery_ticks) const;
    // Every rider to its mount's seat, or off it when the mount can no longer
    // hold one. After the mounts have moved, and again once the tick's damage
    // has landed, so a rider is off a mount the tick it dies or staggers.
    void settle_riders(KernelEngine& engine) const;

private:
    // Where on `mount` a rider sits, or none when its template has no seat.
    std::optional<glm::vec3> seat_of(
        const KernelEngine& engine, entt::entity mount) const;
};

class MovementSystem {
public:
    bool submit_player_input(
        KernelEngine& engine,
        NetId net_id,
        const KernelPlayerInput& input) const;
};

struct DirectorIntentExecutionResult {
    ai::IntentStatus status = ai::IntentStatus::kFailed;
    bool unsupported = false;
    std::uint32_t created_count = 0;
};

}  // namespace network_example

#endif  // SIMULATION_SRC_SYSTEMS_H_
