#ifndef WORLD_PUBLIC_COMPONENTS_H_
#define WORLD_PUBLIC_COMPONENTS_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>


namespace network_example {

using NetId = std::uint32_t;
using PeerId = std::uint32_t;

enum class EntityType : std::uint16_t {
    kUnknown = 0,
    kActor = 1,
    kProp = 2,
    kProjectile = 3,
    kDirector = 5,
};

enum class ActorType : std::uint16_t {
    kUnknown = 0,
    kPlayer = 1,
    kAgent = 2,
};

enum class ColliderShapeType : std::uint8_t {
    kAabb = 0,
    kSphere = 1,
    kOrientedBox = 2,
    kSegment = 3,
    kCone = 4,
    kCapsule = 5,
    // Upright along world Y; radius in `radius`, half height in
    // `capsule_half_height`. Only an area effect's collider is one.
    kCylinder = 6,
};

struct ColliderWorldBounds {
    glm::vec3 center{0.0f, 0.0f, 0.0f};
    glm::vec3 half_extents{0.0f, 0.0f, 0.0f};
};

// See physics::kHitZoneUnscaled -- the same encoding, restated because world
// does not depend on physics. Unspecified must read as this and never as zero,
// or a volume nobody authored would be immune.
inline constexpr std::uint16_t kHitZoneUnscaled = 100u;

struct ColliderInstance {
    std::uint32_t collider_id = 0;
    std::uint32_t collider_template_id = 0;
    NetId owner_net_id = 0;
    NetId entity_net_id = 0;
    EntityType entity_type = EntityType::kUnknown;
    ActorType actor_type = ActorType::kUnknown;
    ColliderShapeType shape_type = ColliderShapeType::kAabb;
    std::uint32_t purpose_flags = 0;
    std::uint32_t layer_mask = 0;
    std::uint32_t hit_zone = kHitZoneUnscaled;
    // Which skeleton bone carries this collider, or UINT32_MAX for the whole
    // entity's own collider. A rig contributes one instance per bone and they
    // all share a template id (none, in fact), so this is the third of the three
    // things that identify a collider inside an entity.
    std::uint32_t bone_index = UINT32_MAX;
    glm::vec3 local_center{0.0f, 0.0f, 0.0f};
    glm::quat local_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 world_center{0.0f, 0.0f, 0.0f};
    glm::quat world_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 half_extents{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
    float capsule_half_height = 0.0f;
    glm::vec3 segment_start{0.0f, 0.0f, 0.0f};
    glm::vec3 segment_end{0.0f, 0.0f, 0.0f};
    std::uint32_t lifetime_ticks = 0;
    std::uint32_t remaining_ticks = 0;
    bool has_resolved_damage = false;
    bool enabled = true;
    ColliderWorldBounds world_bounds{};
};

struct NetworkIdentity {
    NetId net_id = 0;
    PeerId owner_peer = 0;
};

struct EntityKind {
    EntityType type = EntityType::kUnknown;
    ActorType actor_type = ActorType::kUnknown;
};

struct ActorTemplateRef {
    std::uint32_t actor_template_id = 0;
};

struct EntityTemplateRef {
    std::uint32_t entity_template_id = 0;
};

struct ItemTemplateRef {
    std::uint32_t item_template_id = 0;
};

struct ItemInstanceRef {
    std::uint64_t item_instance_id = 0;
};

enum class PropMode : std::uint8_t {
    kPlaced = 0,
    kCarrying = 1,
    kInFlight = 2,
};

struct PropWorldMode {
    PropMode mode = PropMode::kPlaced;
};

// Who holds a carried prop, or, on an actor (which then has Riding as well),
// the mount it sits on.
struct CarriedBy {
    NetId carrier_entity_id = 0;
};

// Server-only. An actor on a mount's back (Kernel_ServerMountEntity); its
// CarriedBy names the mount. While it stands the mount alone moves it.
struct Riding {
    // How long it is down once thrown.
    std::uint32_t thrown_recovery_ticks = 0;
    // Where the mount last was and how wide it is, for when it is already gone.
    glm::vec3 mount_position{0.0f};
    glm::quat mount_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    float mount_radius = 0.0f;
};

// Which side an entity fights for, as a KERNEL_COLLISION_LAYER_* category bit.
// Deliberately runtime rather than authored: a deployable belongs to whoever
// deployed it, and both sides deploy from the same template -- the ice block a
// player throws is cover for the player, the identical one an agent drops is
// cover for the agent. Absent means "no side", which reads as not damageable by
// anything that checks this.
struct GameplaySide {
    std::uint32_t category = 0;
};

struct Transform {
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
};

struct Velocity {
    glm::vec3 linear{0.0f, 0.0f, 0.0f};
};

struct ForceResistance {
    float value = 0.0f;
};

// KERNEL_IMMUNE_EFFECT_* bits, from the entity's template: these kinds of
// effect never land, whatever their strength.
struct EffectImmunity {
    std::uint32_t effects = 0;
};

// Server-only, and deliberately not a MovementState field: MovementState is
// replicated, and a snapshot byte per actor is the wrong price for a counter
// only the authority reads. While current_tick < until_tick the actor's own
// movement input is not allowed to redefine its horizontal velocity, which is
// what makes a horizontal knockback survive the tick after it lands.
struct ImpulseLockout {
    std::uint32_t until_tick = 0;
    // The tick the impulse armed this. Landing only ends the lockout on a
    // later tick: applying an impulse forces the actor airborne, so a purely
    // horizontal knockback on someone already standing on the ground re-lands
    // during the very same movement step and would otherwise release the
    // lockout before it held anything off -- which is exactly the long, flat
    // knockback the split strength form exists to author.
    std::uint32_t armed_tick = 0;
    // The knockback has landed and this is the actor getting up: its
    // KnockdownProfile's recovery, run on the same lockout so the same refusals
    // hold. Rooted rather than carrying velocity, and only the tick count ends
    // it -- it is already on the ground.
    bool recovering = false;
    // The drop after a suspension ended. Only a hover controller reads it: a
    // hover holds its height rather than falling, so for this one flight it
    // falls under its gravity and lands like anything else instead.
    bool free_fall = false;
    // The actor's own jump (InputButton_MoveJump, move_jump.h), not a
    // knockback. The same hold -- no sprint, no slip, no lead, no entering a
    // building -- with three differences: it refuses no action, its owner's
    // input steers it, and landing hands the actor back with no
    // KnockdownProfile recovery. Anything that throws the actor replaces the
    // lockout and so ends the jump.
    bool jump = false;
    // The jump weapon that started it, for the owner's prediction, and that
    // weapon's numbers, which outlive it leaving the loadout.
    std::uint8_t jump_weapon_id = 0;
    float jump_speed = 0.0f;
    float jump_air_acceleration = 0.0f;
    // Thrown by its mount: what it was doing in the saddle ends there.
    bool from_mount = false;
};

// Server-only. InputButton_MoveJump as the last input had it, so that one
// press is one jump however long it is held.
struct MoveJumpInput {
    std::uint32_t last_input_seq = 0;
    bool held = false;
};

// Server-only, for the same reason as ImpulseLockout. A leap the actor's own
// controller started (Kernel_ServerEnqueueEntityLeap): a flight solved to land
// on one spot on one tick, which the authority steers instead of the
// controller until it lands. Unlike a knockback it is the actor's own move, so
// landing hands it straight back -- no KnockdownProfile recovery -- and it
// refuses nothing: an action may start, or carry on, in the air. Anything that
// moves the actor itself (an impulse, a pull, a suspension, a teleport, death)
// ends it.
struct LeapLockout {
    // The tick whose movement step puts it down on the destination.
    std::uint32_t landing_tick = 0;
    // The ceiling, for a flight a collision keeps from landing where solved.
    std::uint32_t until_tick = 0;
    // The tick the leap was armed. Landing only ends it on a later tick.
    std::uint32_t armed_tick = 0;
    // The destination's ground height, for the client's anchor.
    float landing_y = 0.0f;
    // What pulls on it while it lasts, in place of the actor's own gravity:
    // gravity_y through apex_tick's step, fall_gravity_y after it. The same
    // twice, and the actor's own, for a leap with no fall of its own.
    float gravity_y = 0.0f;
    float fall_gravity_y = 0.0f;
    std::uint32_t apex_tick = 0;
};

// Server-only, for the same reason as ImpulseLockout. A charge the actor's own
// controller started (Kernel_ServerEnqueueEntityCharge): a run along one
// horizontal line at a fixed speed, steered by the authority instead of the
// controller, that carries a melee weapon's contact with it. Ends on the first
// actor it hits (the charge stops there), on running into the static world
// (the charger staggers itself), on a stagger, or on its tick count -- and on
// anything that moves the actor itself, the way a leap does.
struct ChargeLockout {
    // Horizontal velocity the movement step holds every tick (y is zero).
    glm::vec3 velocity{0.0f};
    // The last tick the charge runs; it ends after that tick's step.
    std::uint32_t until_tick = 0;
    std::uint32_t armed_tick = 0;
    // The loadout weapon whose melee contact the charge carries.
    std::uint8_t weapon_id = 0;
    // A per-charge id for the contact's provenance, so two charges are two
    // instances.
    std::uint32_t instance_id = 0;
    // Everyone the charge has already struck. One charge, one wound each.
    std::vector<NetId> struck;
};

// Server-only. On an actor a status suspension has held, from the commit that
// started it until the tick after the last suspension on it ended, when the
// drop is armed (settle_status_suspensions).
struct HeldInSuspension {};

// Authored per actor. Absent, a knockback releases the actor the tick it lands.
struct KnockdownProfile {
    std::uint32_t recovery_ticks = 0;
};

// A damage hit's stagger contribution when the hit did not author one: the
// target's StaggerProfile::stagger_per_damage decides it instead.
inline constexpr float kStaggerDerivedFromDamage = -1.0f;

// Authored per actor. Absent means the actor cannot be staggered at all --
// hits still land, they just never interrupt anything.
struct StaggerProfile {
    // The meter value at which a stagger triggers. Must be > 0.
    float threshold = 0.0f;
    // Meter per point of damage for a hit that does not author its own stagger.
    float stagger_per_damage = 1.0f;
    // Meter drained per tick, once decay_delay_ticks have passed since the
    // last hit that added to it.
    float decay_per_tick = 0.0f;
    std::uint32_t decay_delay_ticks = 0;
    // How long a triggered stagger holds the actor.
    std::uint32_t stagger_ticks = 0;
    // After a stagger ends, hits still deal damage but do not fill the meter
    // for this long -- otherwise sustained fire chains staggers back to back
    // and the target never acts again.
    std::uint32_t immunity_ticks = 0;
};

// Server-only, for the same reason as ImpulseLockout. While
// current_tick < until_tick the actor is staggered: its in-flight action was
// interrupted, new actions are refused, and its own input may not move it.
struct StaggerState {
    float meter = 0.0f;
    std::uint32_t last_hit_tick = 0;
    std::uint32_t until_tick = 0;
    std::uint32_t immune_until_tick = 0;
    // The action pass interrupts exactly once per trigger. A counter rather
    // than the trigger tick, because a one-tick stagger has already expired by
    // the time the action pass next runs and must still interrupt.
    std::uint32_t trigger_count = 0;
    std::uint32_t interrupted_trigger_count = 0;
};

struct Health {
    std::uint16_t hp = 0;
    std::uint16_t max_hp = 0;
};

// Server-only. What the entity's template says happens when damage empties its
// health. Absent reads as kDefault.
enum class DeathPolicy : std::uint8_t {
    // Players stay dormant; everything else is destroyed.
    kDefault = 0,
    kDestroy = 1,
    kDormant = 2,
};

struct DeathBehavior {
    DeathPolicy policy = DeathPolicy::kDefault;
};

// Server-only. While current_tick < until_tick, confirmed damage against this
// entity is discarded whole: no health loss, no stagger, no hit events. A revive
// arms it so the body is not killed again where it died.
struct DamageImmunity {
    std::uint32_t until_tick = 0;
};

// Server-only. Inside a building; see Kernel_ServerEnqueueEntityShelter. Held
// on the occupant alone -- a building's occupants are whoever names it here --
// so an occupant removed without ceremony (a disconnect destroys the player
// outright) leaves nothing stale behind on the building. While it stands the
// actor does not move itself and takes no damage, stagger, impulse or pull.
struct Sheltered {
    NetId shelter_net_id = 0;
    // Where it stood when it went in: the way out when nothing around the
    // building is clear.
    glm::vec3 entry_position{0.0f};
    // Its movement mask before the terrain-only one entering set, restored on
    // the way out.
    std::uint32_t previous_movement_collision_mask = 0;
    // Where it sits inside: the lowest seat no other occupant of the same
    // building held when it went in, 0 to capacity - 1. Assigned by the
    // authority so every client draws the same occupant in the same seat.
    std::uint8_t seat = 0;
};

struct PlayerTag {};
struct AgentTag {};
struct ProjectileTag {};
struct ServerOnly {};

// Which controller drives an agent is game_server's business -- it routes on
// its own AgentControllerBinding -- and the kernel's only use for this was
// deciding whether an entity was a director it should tick. Directors are not
// entities here any more. Kept as a value the kernel stores and hands back
// rather than an enum it interprets.
enum class AiControllerType : std::uint32_t {
    kNone = 0,
    kSentry = 1,
    kChaser = 3,
};

struct AgentRuntime {
    std::uint32_t ai_profile_id = 0;
    AiControllerType controller_type = AiControllerType::kNone;
    std::uint32_t tick_interval = 1;
    std::uint32_t next_tick = 0;
    std::uint32_t blackboard_id = 0;
};

struct AgentSentryRuntime {};

inline constexpr std::size_t kWeaponSlotCount = 8;
// The held-weapon id of an unarmed player: KERNEL_HELD_WEAPON_NONE, which
// this layer does not include.
inline constexpr std::uint8_t kHeldWeaponNone = 255;
inline constexpr std::size_t kWeaponIdCount = 256;
inline constexpr std::uint8_t kWeaponSlot0 = 0;
inline constexpr std::uint8_t kWeaponSlot1 = 1;
inline constexpr std::uint8_t kWeaponSlot2 = 2;
inline constexpr std::uint8_t kWeaponSlot3 = 3;
inline constexpr std::uint8_t kWeaponId4 = 4;
inline constexpr std::uint8_t kWeaponId5 = 5;
inline constexpr std::uint8_t kWeaponId6 = 6;

enum class WeaponFireMode : std::uint8_t {
    kHitscan = 0,
    kShotgun = 1,
    kProjectile = 2,
    // Instant like kHitscan, but an overlap against a shaped volume rather
    // than a ray, and it spawns nothing.
    kMelee = 3,
    // Lands its projectile on a point resolved from the aim, not the muzzle.
    kTargetedStrike = 4,
    // Damages up to max_hit_count actors locked inside a cone, at once.
    kLockInstant = 5,
    // Locks the same way, then schedules one certain hit per commit on the
    // (commit_index % locked)-th nearest, landing after a flight.
    kLockMissile = 6,
    // A targeted strike landing on the first face along the aim, or on the
    // ground under the end of its reach; the projectile carries the normal.
    kTargetedStrikeSurface = 7,
    // A targeted strike on an actor: the nearest hostile in the weapon's lock
    // cone, carried by the projectile as its expiry's target.
    kTargetedStrikeActor = 8,
};

inline constexpr bool is_targeted_strike(WeaponFireMode mode) {
    return mode == WeaponFireMode::kTargetedStrike ||
        mode == WeaponFireMode::kTargetedStrikeSurface ||
        mode == WeaponFireMode::kTargetedStrikeActor;
}

enum class ProjectileMotionModel : std::uint8_t {
    kLinear = 0,
    kParabolic = 1,
    kHoming = 2,
};

// How a projectile's start and velocity are derived from where it is spawned.
// kNone: the spawn point is the start and speed is authored. kDescent: the
// spawn point is a landing target the projectile falls onto from above.
enum class ProjectileLaunchType : std::uint8_t {
    kNone = 0,
    kDescent = 1,
};

enum class ProjectileSyncMode : std::uint8_t {
    kLocalPredictedDeterministic = 0,
    kHybridDeterministicThenSnapshot = 1,
    kServerSnapshotOnly = 2,
};

enum class MissileGuidancePhase : std::uint8_t {
    kBoost = 0,
    kGuided = 1,
    kLostTarget = 2,
    kExpired = 3,
};

enum class HomingMode : std::uint8_t {
    kFireAndForget = 0,
};

enum class ProjectileHitResponse : std::uint8_t {
    kDestroy = 0,
    kContinue = 1,
    kBounce = 2,
    kAttach = 3,
};

enum class ProjectileDamageShape : std::uint8_t {
    kDirectHit = 0,
    kNone = 1,
    kPiercingSegment = 2,
};

enum class ProjectileType : std::uint8_t {
    kStandard = 0,
    kAreaEffect = 1,
    kBeam = 2,
};

// What an area effect's overlap is: a ball, or an upright column that is
// bounded by its height as well as its radius.
enum class AreaEffectShape : std::uint8_t {
    kSphere = 0,
    kCylinder = 1,
};

// How a travelling area effect moves. Ground-following rides the terrain at a
// hover height (simulation/public/ground_follow.h) instead of flying the
// straight line its spawn velocity draws.
struct AreaEffectGroundFollow {
    bool enabled = false;
    float hover_height = 0.0f;
    float max_slope_degrees = 50.0f;
    float step_up = 0.5f;
    float probe_depth = 0.5f;
};

enum class ProjectileDamageFalloff : std::uint8_t {
    kNone = 0,
    kLinear = 1,
};

enum class ProjectileCollisionQueryMode : std::uint8_t {
    // Select overlap, sweep, or ray from collider geometry and projectile motion.
    kAuto = 0,
    // Test the projectile volume only at its current transform.
    kOverlap = 1,
    // Test the projectile volume swept from its previous to current transform.
    kSweep = 2,
    // Test a thin segment/ray and ignore projectile volume extents.
    kRay = 3,
};

struct ProjectileCollisionGeometry {
    ColliderShapeType shape_type = ColliderShapeType::kSegment;
    glm::vec3 center{0.0f, 0.0f, 0.0f};
    glm::vec3 half_extents{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
};

inline constexpr std::uint32_t kCollisionLayerPlayerSide = 0x00000001u;
inline constexpr std::uint32_t kCollisionLayerHostileSide = 0x00000002u;
inline constexpr std::uint32_t kCollisionLayerProjectile = 0x00000004u;
inline constexpr std::uint32_t kCollisionLayerNeutral = 0x00000020u;
inline constexpr std::uint32_t kCollisionLayerTerrain = 0x00000040u;
inline constexpr std::uint32_t kCollisionLayerStaticObstacle = 0x00000080u;
inline constexpr std::uint32_t kCollisionMaskNone = 0x00000000u;
inline constexpr std::uint32_t kCollisionMaskDamageable =
    kCollisionLayerPlayerSide | kCollisionLayerHostileSide | kCollisionLayerNeutral;
inline constexpr std::uint32_t kCollisionMaskStaticWorld =
    kCollisionLayerTerrain | kCollisionLayerStaticObstacle;

// The weapon group of the support staffs (Jump, Teleport). They have a button
// of their own, so one never comes to hand by itself while another weapon is
// held (user, 2026-12-26).
inline constexpr std::uint8_t kSupportWeaponCategory = 3u;

struct WeaponState {
    std::uint8_t active_weapon_slot = 0;
    std::uint8_t weapon_slot_count = 0;
    std::array<std::uint32_t, kWeaponSlotCount> weapon_ids{};
    std::array<std::uint16_t, kWeaponSlotCount> ammo{};
    // reserve_magazines counts spare full magazines, not spare bullets.
    // UINT16_MAX is allowed as an authored practical maximum for match lengths
    // that should not exhaust reserves in normal play. It is not a sentinel:
    // reload logic decrements it like any other count and must not special-case 65535.
    std::array<std::uint16_t, kWeaponSlotCount> reserve_magazines{};
    std::array<std::uint32_t, kWeaponSlotCount> next_primary_commit_tick{};
    // The weapon item each slot is, when the loadout comes from a weapon
    // container; 0 for a loadout authored on the template. The slot's ammo
    // and reserve are written back to that item, wherever it has gone.
    std::array<std::uint64_t, kWeaponSlotCount> item_ids{};
    // The slot's item is destroyed once its magazine and reserve are both
    // empty and what it was doing is over (its template's
    // use_policy.destroy_when_empty). Nothing refills one.
    std::array<bool, kWeaponSlotCount> destroy_when_empty{};
    // The weapon container slot each came from; the loadout packs them.
    std::array<std::uint8_t, kWeaponSlotCount> container_slots{};
    // Holstered auto-reload (K8, D21): the tick each slot was put away, while
    // it is away. Taking it back out after its reload time refills it as a
    // reload would have, one reserve for a full magazine. Taken out sooner,
    // the ticks it had waited are kept in holstered_elapsed and count again
    // once it is put back; firing it or reloading it in hand clears them.
    std::array<std::uint32_t, kWeaponSlotCount> holstered_tick{};
    std::array<bool, kWeaponSlotCount> holstered{};
    std::array<std::uint32_t, kWeaponSlotCount> holstered_elapsed{};
    // A jump weapon's own refill (move_jump.h): the tick its magazine is full
    // again after a MoveJump, in hand or not; 0 with none running.
    std::array<std::uint32_t, kWeaponSlotCount> jump_refill_tick{};
    NetId active_effect_net_id = 0;
    bool is_reloading = false;
};

inline std::size_t find_weapon_slot(
    const WeaponState& weapon,
    std::uint8_t weapon_id) {
    for (std::size_t slot = 0; slot < weapon.weapon_slot_count; ++slot) {
        if (weapon.weapon_ids[slot] == weapon_id) {
            return slot;
        }
    }
    return kWeaponSlotCount;
}

inline std::uint8_t active_weapon_id(const WeaponState& weapon) {
    if (weapon.active_weapon_slot >= weapon.weapon_slot_count) {
        return 0;
    }
    return static_cast<std::uint8_t>(
        weapon.weapon_ids[weapon.active_weapon_slot]);
}

inline bool projected_primary_commit_is_blocked(
    std::uint32_t current_tick,
    std::uint32_t commit_offset_ticks,
    std::uint32_t next_primary_commit_tick) {
    if (next_primary_commit_tick == 0u) {
        return false;
    }
    const std::uint32_t projected_commit_tick =
        current_tick + commit_offset_ticks;
    return static_cast<std::int32_t>(
               projected_commit_tick - next_primary_commit_tick) < 0;
}

struct RuntimeActionTemplate {
    std::uint32_t action_template_id = 0;
    std::uint8_t trigger_mode = 0;
    std::uint8_t flags = 0;
    std::uint16_t ammo_cost_per_commit = 0;
    std::uint32_t commit_offset_ticks = 0;
    std::uint32_t commit_interval_ticks = 0;
    std::uint32_t max_commit_count = 0;
    std::uint32_t recovery_ticks = 0;
    std::uint32_t hold_input_timeout_ticks = 0;
};

struct ActionIntentState {
    std::uint32_t action_instance_id = 0;
    std::uint16_t binding_id = 0;
    std::uint8_t flags = 0;
    std::uint8_t reserved = 0;
};

struct ContinuousActionInputState {
    std::uint32_t action_instance_id = 0;
    std::uint8_t held = 0;
    std::uint8_t flags = 0;
    std::uint16_t reserved = 0;
};

struct ActionInputState {
    std::uint32_t buttons = 0;
    std::uint32_t last_input_tick = 0;
    ActionIntentState intent{};
    ContinuousActionInputState continuous{};
    std::uint8_t selected_weapon = 0;
    glm::vec3 aim_direction{1.0f, 0.0f, 0.0f};
};

// Set by a committed item request that takes the hands (Throw, Consume,
// Place, Carry); the next action pass ends whatever weapon action is under
// way with `reason`, then removes this.
struct PendingActionInterrupt {
    std::uint16_t reason = 0;
};

struct ActionRuntimeState {
    std::uint32_t action_template_id = 0;
    std::uint32_t action_instance_id = 0;
    std::uint32_t next_generated_instance_id = 1;
    std::uint32_t start_tick = 0;
    std::uint32_t next_commit_tick = 0;
    std::uint32_t last_commit_tick = 0;
    std::uint32_t recovery_end_tick = 0;
    std::uint32_t commit_count = 0;
    std::uint32_t last_advanced_tick = UINT32_MAX;
    std::uint16_t binding_id = 0;
    std::uint8_t source_weapon_id = 0;
    std::uint8_t phase = 0;
    bool cancel_after_first_commit = false;
};

// What InputButton_MoveJump does with a weapon that authors move_jump, resolved
// once when the weapon is configured: the apply_impulse its shot fires on
// expiry, its fire action's cost and interval, and its reload's length. One
// source for both ways to jump with it.
struct WeaponJump {
    bool enabled = false;
    bool cancel_fall = false;
    std::uint16_t ammo_cost = 0;
    std::uint32_t interval_ticks = 0;
    std::uint32_t reload_ticks = 0;
    float horizontal_speed = 0.0f;
    float vertical_speed = 0.0f;
    float air_acceleration = 0.0f;
};

struct WeaponMechanicsDefinition {
    std::uint8_t id = 0;
    WeaponFireMode mode = WeaponFireMode::kHitscan;
    std::uint16_t magazine_size = 0;
    std::uint16_t reserve_magazines = 0;
    std::uint16_t damage = 0;
    float max_range = 0.0f;
    std::uint8_t pellet_count = 1;
    // kTargetedStrike: how far ahead of a moving actor it lands, in ticks.
    std::uint8_t strike_lead_ticks = 0;
    float pellet_spread = 0.0f;
    std::uint32_t segment_collider_template_id = 0;
    std::uint32_t projectile_template_id = 0;
    std::uint32_t fire_action_template_id = 0;
    std::uint32_t reload_action_template_id = 0;
    // KERNEL_COLLISION_LAYER_* bits; zero keeps the engine default.
    std::uint32_t collision_mask = 0;
    // kMelee, kLockInstant and kLockMissile. The cone's shape, and the reach
    // with it -- a
    // cone template's range and fov are read from here, not from max_range.
    std::uint32_t melee_collider_template_id = 0;
    // The two numbers that template stands for, resolved once when the weapon
    // is configured. They are cached here because the simulation layer has no
    // collider-template lookup at all -- the same reason an area effect's
    // radius is baked into its projectile template at load rather than read
    // back from the collider it was authored on.
    float melee_range = 0.0f;
    float melee_fov_degrees = 0.0f;
    // As authored; `jump` is what they resolve to.
    std::uint8_t move_jump = 0;
    std::uint8_t jump_air_acceleration = 0;
    WeaponJump jump{};
    // Projectile weapons: above the feet, in metres. Zero is the usual metre.
    float muzzle_height = 0.0f;
};

struct WeaponTuning {
    std::array<bool, kWeaponIdCount> configured{};
    std::array<WeaponMechanicsDefinition, kWeaponIdCount> definitions{};
};

// The carried weapon InputButton_MoveJump jumps with: the first slot that
// authors move_jump.
inline std::optional<std::size_t> find_jump_weapon_slot(
    const WeaponState& weapon,
    const WeaponTuning& tuning) {
    for (std::size_t slot = 0;
         slot < weapon.weapon_slot_count && slot < kWeaponSlotCount; ++slot) {
        const std::size_t id = weapon.weapon_ids[slot];
        if (id < kWeaponIdCount && tuning.configured[id] &&
            tuning.definitions[id].jump.enabled) {
            return slot;
        }
    }
    return std::nullopt;
}

// The tick a jump weapon's empty magazine fills, or 0 with nothing running: its
// own timer after a MoveJump, or the holstered reload after an ordinary cast,
// whichever is sooner.
inline std::uint32_t jump_refill_tick(
    const WeaponState& weapon,
    std::size_t slot,
    const WeaponJump& jump) {
    std::uint32_t tick = weapon.jump_refill_tick[slot];
    if (weapon.holstered[slot]) {
        const std::uint32_t holstered = weapon.holstered_tick[slot] + jump.reload_ticks;
        if (tick == 0u || static_cast<std::int32_t>(holstered - tick) < 0) {
            tick = holstered;
        }
    }
    return tick;
}

// How many reserve magazines a refill puts into the active weapon: `count`, or
// `percent` of the weapon template's reserve_magazines rounded half up and at
// least 1, capped so the reserve never passes the template's. Zero when there
// is nothing to refill -- no active weapon, one that is destroyed when empty,
// or its reserve already full.
inline std::uint16_t weapon_reserve_refill_amount(
    const WeaponState& weapon,
    const WeaponTuning& tuning,
    std::uint16_t count,
    std::uint16_t percent) {
    if (weapon.active_weapon_slot >= weapon.weapon_slot_count ||
        weapon.active_weapon_slot >= kWeaponSlotCount) {
        return 0u;
    }
    const std::size_t slot = weapon.active_weapon_slot;
    if (weapon.destroy_when_empty[slot]) {
        return 0u;
    }
    const std::uint32_t weapon_id = weapon.weapon_ids[slot];
    if (weapon_id >= kWeaponIdCount || !tuning.configured[weapon_id]) {
        return 0u;
    }
    const std::uint32_t max = tuning.definitions[weapon_id].reserve_magazines;
    const std::uint32_t current = weapon.reserve_magazines[slot];
    if (current >= max) {
        return 0u;
    }
    std::uint32_t amount = count;
    if (percent != 0u) {
        amount = (max * percent + 50u) / 100u;
        if (amount == 0u) {
            amount = 1u;
        }
    }
    return static_cast<std::uint16_t>(std::min(amount, max - current));
}

struct Hitbox {
    glm::vec3 center{0.0f, 0.0f, 0.0f};
    glm::vec3 half_extents{0.5f, 0.5f, 0.5f};
    std::uint32_t collider_template_id = 0;
    std::uint16_t hit_zone = kHitZoneUnscaled;
    // The box is the actor's bounds, not a damage volume: its collider is
    // KernelColliderPurpose_Bounds, and its bones are what gets hit. Set from
    // the collider whenever the collider is materialized.
    bool bounds_only = false;
};

struct ProjectileState {
    std::uint8_t weapon_id = 0;
    std::uint32_t projectile_template_id = 0;
    std::uint16_t damage = 0;
    std::uint32_t spawn_tick = 0;
    std::uint32_t action_instance_id = 0;
    // Which of its action's commits fired it (0 for the first), and which of
    // that commit's pellets it is: with action_instance_id, what names one
    // shot of a held or burst fire to the client that predicted it.
    std::uint16_t commit_index = 0;
    std::uint8_t burst_index = 0;
    NetId shooter_net_id = 0;
    // The actor an actor strike (WeaponFireMode::kTargetedStrikeActor, ABI
    // 110) locked when it fired; this projectile's expiry reports it as the
    // event's target. Zero for everything else.
    NetId strike_target_net_id = 0;
    ProjectileMotionModel motion_model = ProjectileMotionModel::kLinear;
    ProjectileHitResponse hit_response = ProjectileHitResponse::kDestroy;
    ProjectileDamageShape damage_shape = ProjectileDamageShape::kDirectHit;
    ProjectileCollisionQueryMode collision_query_mode =
        ProjectileCollisionQueryMode::kAuto;
    ProjectileCollisionGeometry collision_geometry{};
    bool has_collision_geometry = false;
    std::uint32_t collision_mask = kCollisionMaskDamageable;
    std::uint32_t max_hit_count = 1;
    std::uint32_t hit_count = 0;
    std::uint32_t max_lifetime_ticks = 0;
    std::uint32_t age_ticks = 0;
    glm::vec3 spawn_position{0.0f, 0.0f, 0.0f};
    glm::vec3 initial_velocity{0.0f, 0.0f, 0.0f};
    // Future non-deterministic physics projectiles should use authoritative
    // snapshots plus render-side correction after a physics module exists.
    glm::vec3 gravity{0.0f, 0.0f, 0.0f};
    glm::vec3 previous_position{0.0f, 0.0f, 0.0f};
    // The unit direction it was spawned facing. Travel reports its own heading,
    // but a stationary marker has no travel and a zero initial_velocity, so
    // without this its on_expired would point wherever the fallback does.
    glm::vec3 spawn_direction{1.0f, 0.0f, 0.0f};
    // Carried into the provenance of its triggers; see ActionExecutionProvenance.
    std::uint32_t launch_salt = 0;
    // Copied from the template at spawn so relevance can skip it cheaply.
    bool derived = false;
    // Non-zero once a root has expired and is held for its derived chain:
    // the tick it is finally destroyed on. Held, it hits nothing and fires
    // nothing more.
    std::uint32_t hold_until_tick = 0;
};

// The actors a bouncing projectile (hit_response kBounce) has been through
// already: each is hit once in its whole flight.
struct ProjectileBounceRuntime {
    std::vector<NetId> hit_actors;
};

struct ThrownPropMotion {
    ProjectileMotionModel motion_model = ProjectileMotionModel::kLinear;
    std::uint32_t age_ticks = 0;
    glm::vec3 spawn_position{0.0f};
    glm::vec3 initial_velocity{0.0f};
    glm::vec3 gravity{0.0f};
    glm::vec3 previous_position{0.0f};
    // Who threw it, or zero for a prop launched some other way. The prop
    // starts inside its thrower's hitbox, so the in-flight collision check
    // skips this entity -- otherwise a downward throw collides with the
    // thrower on its first tick and detonates in their hand.
    NetId thrower_net_id = 0;
};

// Ticks left before an entity expires (docs/SUMMON_FOLLOW_PLAN.md E3): a
// prop whose template has a lifetime, or anything a spawn_entity gave one. On
// the last tick an actor despawns as Destroyed -- the client reads it as a
// kill, as for an enemy -- and a prop as Expired, which the client does not
// read as broken.
struct EntityLifetime {
    std::uint32_t remaining_ticks = 0;
};

// What a prop is to its population group, and when it appeared. Its presence
// is also what sends a spawn tick to the client (render state, spawn packet),
// so it is a prop's alone.
struct PropLifecycle {
    std::uint32_t spawn_tick = 0;
    std::uint32_t population_group_id = 0;
    // KernelPropDefinition::importance: lower goes first when the group is
    // over its cap.
    std::uint8_t importance = 0;
};

enum class TriggerEventType : std::uint8_t {
    kCollision,
    kProjectileImpact,
    kActivated,
    kItemUsed,
    kHealthDepleted,
    kDestroyEntity,
    kExpired,
    kStatusApplied,
    kStatusTick,
    kStatusExpired,
    // A trigger volume's (ABI 103): an actor came in, is still in, went out.
    kEnter,
    kOverlap,
    kExit,
};

struct OnCollisionTriggerTag {};
struct OnProjectileImpactTriggerTag {};
struct OnActivatedTriggerTag {};
struct OnHealthDepletedTriggerTag {};
struct OnDestroyEntityTriggerTag {};
struct OnExpiredTriggerTag {};

struct ProjectileImpactPayload {
    std::uint32_t projectile_template_id = 0;
    std::uint32_t action_instance_id = 0;
    std::uint8_t source_weapon_id = 0;
    bool historical = false;
};

struct ItemUsedPayload {
    std::uint64_t item_instance_id = 0;
    std::uint32_t item_template_id = 0;
    std::uint8_t domain_action = 0;
    std::uint32_t quantity = 0;
};

struct TriggerEvent {
    TriggerEventType type = TriggerEventType::kCollision;
    NetId subject = 0;
    NetId instigator = 0;
    NetId target = 0;
    glm::vec3 position{0.0f};
    glm::vec3 direction{0.0f};
    std::optional<ProjectileImpactPayload> projectile_impact;
    std::optional<ItemUsedPayload> item_used;
    // Where the subject was heading when this happened, as opposed to where
    // the event itself pointed. The two differ most for an area effect, whose
    // `direction` is radial and so is a different vector for every target it
    // reports; this one is the same for all of them. Zero when the subject was
    // not moving -- the loader is what keeps a graph from asking a motionless
    // template for it. Last so that a producer with nothing to say about it
    // simply leaves it out.
    glm::vec3 subject_direction{0.0f};
    // Where the subject was when this happened: an area effect's centre, the
    // point a projectile struck, the attacker a melee swing came from. For an
    // area effect `position` is where each target was hit; this is the one
    // point the whole blast shares, which is what apply_pull gathers onto.
    glm::vec3 subject_position{0.0f};
    // The face a projectile struck, when what it struck was the world --
    // terrain or a static obstacle -- rather than an actor. Zero for an actor
    // hit, for every other producer, and for a rewound hit, which only ever
    // meets actors. A spawn that takes its direction from this drops itself
    // on zero rather than flying off along the spawner's fallback axis.
    glm::vec3 surface_normal{0.0f};
};

enum class ActionAuthoritySource : std::uint8_t {
    kAuthoritativeSimulation,
    kClientPrediction,
};

struct ActionExecutionProvenance {
    std::uint64_t request_id = 0;
    std::uint32_t action_instance_id = 0;
    std::uint32_t server_tick = 0;
    NetId instigator = 0;
    PeerId owner_peer = 0;
    std::uint8_t source_weapon_id = 0;
    ActionAuthoritySource authority_source =
        ActionAuthoritySource::kAuthoritativeSimulation;
    PeerId requester_peer = 0;
    std::uint32_t status_instance_id = 0;
    // Tells apart launches that share an instigator and action instance --
    // the iterations of a repeated spawn, and whatever each of them later
    // spawns in turn -- so their seeded picks differ. Zero for a single spawn.
    std::uint32_t launch_salt = 0;
};

struct EntityIdValue {
    NetId value = 0;
};

struct ProjectileTemplateIdValue {
    std::uint32_t value = 0;
};

struct EntityTemplateIdValue {
    std::uint32_t value = 0;
};

struct StatusEffectIdValue {
    std::uint32_t value = 0;
};

struct ItemInstanceIdValue {
    std::uint64_t value = 0;
};

using ActionGraphParameterValue = std::variant<
    std::monostate,
    EntityIdValue,
    ProjectileTemplateIdValue,
    EntityTemplateIdValue,
    StatusEffectIdValue,
    ItemInstanceIdValue,
    glm::vec3,
    float>;

enum class EntityRefSource : std::uint8_t {
    kSelf,
    kEventSubject,
    kEventTarget,
    kEventInstigator,
};

struct EntityRefExpression {
    EntityRefSource source = EntityRefSource::kSelf;
};

enum class EventVec3Source : std::uint8_t {
    kPosition,
    kDirection,
    kSubjectDirection,
    kSubjectPosition,
    kSurfaceNormal,
};

enum class ActionConditionType : std::uint8_t {
    kAlways,
    kEventHasTarget,
};

struct EventVec3Expression {
    EventVec3Source source = EventVec3Source::kPosition;
};

struct ItemRefExpression {};

using ActionGraphParameterExpression = std::variant<
    ActionGraphParameterValue,
    EntityRefExpression,
    EventVec3Expression,
    ItemRefExpression>;

struct ActionGraphParameterDefinition {
    std::string name;
    ActionGraphParameterValue default_value;
};

struct ActionGraphParameterBinding {
    std::string name;
    ActionGraphParameterExpression expression;
};

struct ActionSpawnProjectileDefinition {
    std::string projectile_template_parameter;
    std::string position_parameter;
    std::string direction_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
    // Zero keeps the spawned template's lifetime.
    std::uint32_t lifetime_ticks = 0;
    // repeat_count_max zero is one spawn; see KernelActionDefinition.
    std::uint32_t repeat_count_min = 0;
    std::uint32_t repeat_count_max = 0;
    float repeat_scatter_radius = 0.0f;
    std::uint32_t repeat_stagger_lifetime_ticks = 0;
    // KERNEL_ACTION_REPEAT_LAYOUT_LINE: repeat_scatter_radius is the spacing.
    bool repeat_line = false;
    // KERNEL_ACTION_REPEAT_LAYOUT_CYLINDER: repeat_scatter_radius is also how
    // high the disc reaches.
    bool repeat_cylinder = false;
    // Where the action sits in its graph, so two repeated actions in one
    // graph draw different spreads.
    std::uint32_t action_index = 0;
    // Set when the direction is the struck surface's normal: an impact that
    // met an actor has none, and the spawn is skipped rather than launched
    // along the spawner's fallback axis.
    bool drop_on_zero_direction = false;
};

struct ActionApplyDamageDefinition {
    std::string target_parameter;
    std::string amount_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
    // The stagger meter this hit adds. Absent derives it from the damage
    // through the target's StaggerProfile::stagger_per_damage.
    std::optional<float> stagger;
};

struct ActionApplyHealthChangeDefinition {
    std::string target_parameter;
    std::string amount_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
};

struct ActionApplyImpulseDefinition {
    std::string target_parameter;
    std::string strength_parameter;
    std::string direction_parameter;
    std::uint32_t lockout_ticks = 0;
    // KERNEL_IMPULSE_STRENGTH_MODE_RADIAL / _SPLIT. Spelled as a plain zero
    // default because this header sits below the kernel's public types and
    // must not pull them in; RADIAL is zero, so an unset field still means
    // the historical single-scalar reading.
    std::uint32_t strength_mode = 0;
    float vertical_strength = 0.0f;
    // KERNEL_IMPULSE_FLAG_*.
    std::uint32_t flags = 0;
    std::optional<glm::vec3> direction_literal;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// Lands an actor at a destination rather than pushing it: the target's
// velocity is replaced, not added to. See KernelActionDefinition's pull_*
// fields for what the numbers mean.
struct ActionApplyPullDefinition {
    std::string target_parameter;
    // A point for KERNEL_PULL_MODE_TO_POINT, a direction for _ALONG.
    std::string point_parameter;
    // KERNEL_PULL_MODE_*, spelled as a plain integer for the same reason as
    // ActionApplyImpulseDefinition::strength_mode; TO_POINT is zero.
    std::uint32_t mode = 0;
    float distance = 0.0f;
    std::uint32_t airtime_ticks = 0;
    float max_speed = 0.0f;
    // Weighed against force_resistance; never scales the launch.
    float strength = 0.0f;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// A building asking for its interface; see KernelEventType_UiOpened. The
// target is the actor the interface opens for.
struct ActionOpenUiDefinition {
    std::string target_parameter;
    std::uint32_t ui_id = 0;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// A portal sending its target to the portal's destination; see
// KernelEntityTriggerActionType_Portal.
struct ActionPortalDefinition {
    std::string target_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// A teleport moving its target along the event's direction; see
// KernelEntityTriggerActionType_Teleport.
struct ActionTeleportDefinition {
    std::string target_parameter;
    std::string direction_parameter;
    float distance = 0.0f;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// A lock taken from the event and struck at once or by missiles; see
// KernelEntityTriggerActionType_LockStrike. The volume and the shot are
// catalog ids, fixed when the binding is compiled; the position and the
// direction are the event's. A sphere has no direction parameter.
struct ActionLockStrikeDefinition {
    std::string position_parameter;
    std::string direction_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
    std::uint32_t collider_template_id = 0;
    std::uint32_t projectile_template_id = 0;
    std::uint8_t mode = 0;  // KernelLockStrikeMode
    std::uint16_t repeat_count = 0;
    std::uint32_t repeat_interval_ticks = 0;
    float origin_lift = 0.0f;
    // ABI 110 (I2): a [min, max] count picked per run, seeded, instead of the
    // fixed repeat_count; zero max is the fixed count.
    std::uint8_t repeat_count_min = 0;
    std::uint8_t repeat_count_max = 0;
    // ABI 110 (I2): set, the strike is at the event's target only -- every
    // repeat, no search -- and stops once that target is no longer there.
    std::string target_parameter;
};

// An item refilling its user's active weapon; see
// KernelEntityTriggerActionType_RefillWeaponReserve. Exactly one of count and
// percent is non-zero.
struct ActionRefillWeaponReserveDefinition {
    std::string target_parameter;
    std::uint16_t count = 0;
    std::uint16_t percent = 0;
    ActionConditionType condition = ActionConditionType::kAlways;
};

struct ActionApplyStatusDefinition {
    std::string target_parameter;
    std::string status_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
    // Optional, a vec3 parameter: the direction the status is applied with.
    // Empty applies it with none.
    std::string direction_parameter;
    // A literal, like apply_pull's strength: when > 0 the status lands only on
    // a target whose force_resistance is strictly below it. Zero: anyone.
    float strength = 0.0f;
};

struct ActionRemoveStatusDefinition {
    std::string target_parameter;
    std::string status_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
};

struct ActionApplySpeedModifierDefinition {
    std::string target_parameter;
    std::string operation_parameter;
    std::string value_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// KernelEntityTriggerActionType_ApplyBlockActions. Status on_apply only, like
// a speed modifier: the block lives exactly as long as that status instance.
struct ActionApplyBlockActionsDefinition {
    std::string target_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
    // KernelEntityTriggerActionType_ApplyBlockMovement (ABI 110): the same
    // status-held block, of the actor's own movement instead of its actions.
    bool movement = false;
};

// KernelEntityTriggerActionType_ApplyUntargetable, on the same terms.
struct ActionApplyUntargetableDefinition {
    std::string target_parameter;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// KernelEntityTriggerActionType_ApplyDamageTaken, on the same terms. The
// multiplier and the floor are literals, recorded on the status instance.
struct ActionApplyDamageTakenDefinition {
    std::string target_parameter;
    float multiplier = 1.0f;
    std::uint16_t health_floor_percent = 0;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// KernelEntityTriggerActionType_ApplySuspendMovement, on the same terms. The
// speeds are literals, as apply_pull's numbers are.
struct ActionApplySuspendMovementDefinition {
    std::string target_parameter;
    float rise_speed = 0.0f;
    float drift_speed = 0.0f;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// KernelEntityTriggerActionType_ApplyHoverMovement, on the same terms. The
// height and speed are literals, as the suspension's speeds are.
struct ActionApplyHoverMovementDefinition {
    std::string target_parameter;
    float height_meters = 0.0f;
    float vertical_speed = 0.0f;
    ActionConditionType condition = ActionConditionType::kAlways;
};

// KernelEntityTriggerActionType_ApplySlip (ABI 112), on the terms of the
// hover above: literals, recorded on the status instance.
struct ActionApplySlipDefinition {
    std::string target_parameter;
    float run_distance_meters = 0.0f;
    float slide_distance_meters = 0.0f;
    std::uint16_t grace_ticks = 0;
    std::uint16_t recover_ticks = 0;
    // ABI 116: the fall before the slide, the slide's own length, and the
    // immunity after getting up, ticks.
    std::uint16_t fall_ticks = 0;
    std::uint16_t slide_ticks = 0;
    std::uint16_t immune_ticks = 0;
    ActionConditionType condition = ActionConditionType::kAlways;
};

struct ActionSpawnEntityDefinition {
    std::string entity_template_parameter;
    std::string position_parameter;
    std::string direction_parameter;
    std::string owner_parameter;
    std::uint32_t item_template_id = 0;
    std::uint32_t quantity = 0;
    ActionConditionType condition = ActionConditionType::kAlways;
    // KERNEL_SPAWN_PLACEMENT_*, a plain integer like ActionApplyPullDefinition
    // ::mode; EXACT is zero.
    std::uint32_t placement = 0;
    // How long what it spawns lasts; zero keeps the spawned template's own.
    std::uint32_t lifetime_ticks = 0;
};

using ActionGraphAction = std::variant<
    ActionSpawnProjectileDefinition,
    ActionApplyDamageDefinition,
    ActionApplyHealthChangeDefinition,
    ActionApplyImpulseDefinition,
    ActionApplyStatusDefinition,
    ActionRemoveStatusDefinition,
    ActionApplySpeedModifierDefinition,
    ActionSpawnEntityDefinition,
    ActionApplyPullDefinition,
    ActionOpenUiDefinition,
    ActionPortalDefinition,
    ActionRefillWeaponReserveDefinition,
    ActionApplyBlockActionsDefinition,
    ActionApplySuspendMovementDefinition,
    ActionApplyUntargetableDefinition,
    ActionLockStrikeDefinition,
    ActionApplyHoverMovementDefinition,
    ActionApplySlipDefinition,
    ActionTeleportDefinition,
    ActionApplyDamageTakenDefinition>;

struct ActionGraphTemplate {
    std::string id;
    std::vector<ActionGraphParameterDefinition> parameters;
    std::vector<ActionGraphAction> actions;
    // KernelActionDefinition::possibility_percent, one per action, or empty
    // for a graph built in code: 0 and 100 always run the action, 1-99 run it
    // that many times in 100 (deterministic_random.h).
    std::vector<std::uint8_t> possibility_percent;
};

struct CompiledActionGraphBinding {
    TriggerEventType event_type = TriggerEventType::kCollision;
    ActionGraphTemplate graph;
    std::vector<ActionGraphParameterBinding> parameters;
};

struct ActionGraphActivatedBinding {
    CompiledActionGraphBinding binding;
};

struct ActionGraphCollisionBinding {
    CompiledActionGraphBinding binding;
    std::uint32_t collision_mask = kCollisionMaskNone;
};

struct ActionGraphHealthDepletedBinding {
    CompiledActionGraphBinding binding;
};

struct ActionGraphDestroyEntityBinding {
    CompiledActionGraphBinding binding;
};

// A portal (ABI 103): where it sends whoever walks in, and the exit prop that
// marks that spot -- destroyed with the portal, for the same reason.
struct PortalLink {
    NetId exit_net_id = 0;
    glm::vec3 destination{0.0f};
    glm::vec3 forward{0.0f, 0.0f, 1.0f};
    std::uint32_t arrival_grace_ticks = 0;
    std::uint32_t arrival_immunity_ticks = 0;
};

// An actor just sent through a portal: until this tick no portal takes it, so
// one thrown on the destination cannot bounce it back every tick.
struct PortalArrivalGrace {
    std::uint32_t until_tick = 0;
};

// An actor the server has said no portal may take
// (Kernel_ServerSetEntityPortalBlocked): it is never inside a portal's gate
// until cleared.
struct PortalBlocked {};

// A prop's trigger volume and the actors in it as of the last tick, sorted.
// The volume itself is a collider with the trigger purpose that is never a
// physics body; OverlapTriggerSystem queries with its shape every tick.
struct OverlapTriggerVolume {
    std::uint32_t collider_template_id = 0;
    // Camps that count, as KERNEL_COLLISION_LAYER_*_SIDE / _NEUTRAL bits.
    std::uint32_t collision_mask = 0;
    bool players_only = false;
    std::optional<CompiledActionGraphBinding> on_enter;
    std::optional<CompiledActionGraphBinding> on_overlap;
    std::optional<CompiledActionGraphBinding> on_exit;
    std::vector<NetId> inside;
    // A portal with no body of its own can be walked through from behind (its
    // local +z side). Everyone touching its gate as of the last tick, and
    // those of them that came from behind: the portal does not take these
    // until they have left the gate. Both sorted; empty for any other volume.
    std::vector<NetId> touching;
    std::vector<NetId> from_behind;
};

struct RuntimeStatusEffectTemplate {
    std::uint32_t status_effect_id = 0;
    std::uint32_t channel_id = 0;
    std::uint32_t duration_ticks = 0;
    std::uint32_t interval_ticks = 0;
    std::uint8_t replacement_policy = 0;
    std::uint16_t max_stacks = 1u;
    bool refresh_on_stack = false;
    std::optional<CompiledActionGraphBinding> on_apply_binding;
    std::optional<CompiledActionGraphBinding> on_tick_binding;
    std::optional<CompiledActionGraphBinding> on_expire_binding;
};

inline constexpr std::size_t kMaxActiveStatusEffects = 32u;

struct ActiveStatusEffect {
    std::uint32_t instance_id = 0;
    std::uint32_t status_effect_id = 0;
    std::uint32_t channel_id = 0;
    NetId source = 0;
    PeerId source_peer = 0;
    std::uint32_t applied_tick = 0;
    std::uint32_t expire_tick = 0;
    std::uint32_t next_tick = 0;
    std::uint16_t stack_count = 1u;
    // Set by this instance's on_apply running apply_block_actions. Kept on the
    // instance rather than in a list beside it, as speed modifiers are, so
    // every path that ends the instance -- expiry, removal, replacement, a
    // revive dropping them all -- ends the block with it.
    bool blocks_actions = false;
    // Set by apply_block_movement, on the same terms: the actor does not move
    // itself while this instance stands (paralysis).
    bool blocks_movement = false;
    // The direction apply_status was given, zero when it was given none. Its
    // on_apply graph reads it as event.direction.
    glm::vec3 applied_direction{0.0f};
    // Set by this instance's on_apply running apply_suspend_movement, and kept
    // here for the same reason as blocks_actions. The drift is already the
    // horizontal velocity, worked out from applied_direction.
    bool suspends_movement = false;
    float suspend_rise_speed = 0.0f;
    glm::vec3 suspend_drift_velocity{0.0f};
    // Set by this instance's on_apply running apply_untargetable, on the same
    // terms.
    bool untargetable = false;
    // Set by this instance's on_apply running apply_hover_movement, on the
    // same terms: the clearance its subject holds and how fast it seeks it.
    bool hovers = false;
    float hover_height_meters = 0.0f;
    float hover_vertical_speed = 0.0f;
    // Set by this instance's on_apply running apply_slip, on the same terms:
    // what its subject's slip meter fills to, how far it slides, and the
    // grace and recovery (docs/SLIP_SPRINT_STAMINA_PLAN.md §4).
    bool slips = false;
    float slip_run_distance_meters = 0.0f;
    float slip_slide_distance_meters = 0.0f;
    std::uint16_t slip_grace_ticks = 0;
    std::uint16_t slip_recover_ticks = 0;
    std::uint16_t slip_fall_ticks = 0;
    std::uint16_t slip_slide_ticks = 0;
    std::uint16_t slip_immune_ticks = 0;
    // Set by this instance's on_apply running apply_damage_taken, on the
    // same terms: what the damage its subject takes is multiplied by, and the
    // percent of its max health no hit takes it below (0, none).
    bool modifies_damage_taken = false;
    float damage_taken_multiplier = 1.0f;
    std::uint16_t health_floor_percent = 0;
};

struct SpeedModifier {
    std::uint32_t status_instance_id = 0;
    float additive = 0.0f;
    float multiplier = 1.0f;
};

struct StatusEffectState {
    std::vector<ActiveStatusEffect> active;
    std::vector<SpeedModifier> speed_modifiers;
    std::uint32_t revision = 0;
};

struct RuntimeProjectileTemplate {
    std::uint32_t projectile_template_id = 0;
    ProjectileType projectile_type = ProjectileType::kStandard;
    ProjectileMotionModel motion_model = ProjectileMotionModel::kLinear;
    ProjectileSyncMode sync_mode = ProjectileSyncMode::kHybridDeterministicThenSnapshot;
    ProjectileHitResponse hit_response = ProjectileHitResponse::kDestroy;
    ProjectileDamageShape damage_shape = ProjectileDamageShape::kDirectHit;
    ProjectileCollisionQueryMode collision_query_mode =
        ProjectileCollisionQueryMode::kAuto;
    ProjectileCollisionGeometry collision_geometry{};
    bool has_collision_geometry = false;
    ProjectileDamageFalloff damage_falloff = ProjectileDamageFalloff::kNone;
    std::uint16_t damage = 0;
    // The stagger each hit's damage adds; kStaggerDerivedFromDamage unless
    // the template authors one.
    float stagger = kStaggerDerivedFromDamage;
    float speed = 0.0f;
    std::uint32_t lifetime_ticks = 0;
    glm::vec3 gravity{0.0f, 0.0f, 0.0f};
    std::uint32_t collider_template_id = 0;
    float area_radius = 0.0f;
    // Area effects only. Whether the effect may reach the actor that fired it.
    bool area_hit_instigator = false;
    // Area effects only. What stops the effect as it travels, as static-world
    // layer bits. Zero means nothing does and no sweep is run at all.
    std::uint32_t area_motion_collision_mask = 0;
    // Area effects only. The overlap's shape; a cylinder's half height is
    // area_half_height and its radius is area_radius.
    AreaEffectShape area_shape = AreaEffectShape::kSphere;
    float area_half_height = 0.0f;
    // Area effects only. Disabled unless authored.
    AreaEffectGroundFollow area_ground_follow{};
    std::uint32_t collision_mask = kCollisionMaskDamageable;
    std::uint32_t max_hit_count = 1;
    std::optional<CompiledActionGraphBinding> projectile_impact_binding;
    std::optional<CompiledActionGraphBinding> expired_binding;
    std::uint32_t damage_interval_ticks = 1;
    float beam_length = 0.0f;
    float beam_radius = 0.0f;
    HomingMode homing_mode = HomingMode::kFireAndForget;
    std::uint32_t homing_boost_ticks = 0;
    float homing_lock_on_range = 0.0f;
    float homing_lose_target_range = 0.0f;
    float homing_lock_cone_degrees = 0.0f;
    float homing_max_turn_degrees_per_tick = 0.0f;
    float homing_acceleration = 0.0f;
    float homing_max_speed = 0.0f;
    // hit_response kBounce only; see KernelProjectileBounceDefinition.
    float bounce_up_speed = 0.0f;
    float bounce_horizontal_speed = 0.0f;
    // Never sent to clients; see KernelProjectileReplication.
    bool derived = false;
    // How long the derived projectiles this one spawns, and theirs in turn,
    // can outlive its own expiry. Computed from the catalog when templates
    // are installed, not authored. A replicated root that has any is held
    // this much longer after it expires, so a client can still be handed it.
    std::uint32_t derived_chain_ticks = 0;
    ProjectileLaunchType launch_type = ProjectileLaunchType::kNone;
    float launch_elevation_min_degrees = 0.0f;
    float launch_elevation_max_degrees = 0.0f;
    float launch_height = 0.0f;
    std::uint32_t launch_fall_ticks = 0;
    // Look for a fall nothing of the map stands in the way of; see
    // descent_launch.
    bool launch_clear_path = false;
};

/*
 * The loaded gameplay catalog in the form the simulation reads it.
 *
 * It is a type of its own, rather than three vectors inside World, because it
 * outlives a World: a World is one session's entities and is replaced whenever
 * a server starts, while the catalog is content that was loaded once and is
 * still the same content afterwards. Holding it here lets exactly one copy
 * exist, with World referring to it rather than owning a duplicate that can
 * fall out of step with the kernel's own tables -- which is what let a catalog
 * loaded before start_listen_server disappear from gameplay while every query
 * API still reported it as present.
 */
struct GameplayCatalogRuntime {
    std::vector<RuntimeProjectileTemplate> projectile_templates;
    std::vector<RuntimeActionTemplate> action_templates;
    std::vector<RuntimeStatusEffectTemplate> status_effect_templates;

    const RuntimeProjectileTemplate* find_projectile_template(
        std::uint32_t projectile_template_id) const {
        const auto found = std::find_if(
            projectile_templates.begin(),
            projectile_templates.end(),
            [projectile_template_id](const RuntimeProjectileTemplate& candidate) {
                return candidate.projectile_template_id == projectile_template_id;
            });
        return found == projectile_templates.end() ? nullptr : &*found;
    }

    const RuntimeActionTemplate* find_action_template(
        std::uint32_t action_template_id) const {
        const auto found = std::find_if(
            action_templates.begin(),
            action_templates.end(),
            [action_template_id](const RuntimeActionTemplate& candidate) {
                return candidate.action_template_id == action_template_id;
            });
        return found == action_templates.end() ? nullptr : &*found;
    }

    const RuntimeStatusEffectTemplate* find_status_effect_template(
        std::uint32_t status_effect_id) const {
        const auto found = std::find_if(
            status_effect_templates.begin(),
            status_effect_templates.end(),
            [status_effect_id](const RuntimeStatusEffectTemplate& candidate) {
                return candidate.status_effect_id == status_effect_id;
            });
        return found == status_effect_templates.end() ? nullptr : &*found;
    }
};

struct HomingState {
    HomingMode homing_mode = HomingMode::kFireAndForget;
    ProjectileSyncMode sync_mode = ProjectileSyncMode::kHybridDeterministicThenSnapshot;
    MissileGuidancePhase phase = MissileGuidancePhase::kBoost;
    NetId target_net_id = 0;
    std::uint32_t boost_ticks = 0;
    std::uint32_t guidance_start_tick = 0;
    float lock_on_range = 0.0f;
    float lose_target_range = 0.0f;
    float lock_cone_degrees = 0.0f;
    float max_turn_degrees_per_tick = 0.0f;
    float acceleration = 0.0f;
    float max_speed = 0.0f;
};

struct ProjectileAreaEffectRuntime {
    float radius = 0.0f;
    std::uint16_t damage_per_interval = 0;
    std::uint32_t damage_interval_ticks = 1;
    std::uint32_t expire_tick = 0;
    std::uint8_t source_code = 0;
    std::uint32_t collision_mask = kCollisionMaskDamageable;
    ProjectileDamageFalloff damage_falloff = ProjectileDamageFalloff::kNone;
    bool hit_instigator = false;
    std::uint32_t motion_collision_mask = 0;
    // The whole field's clock, not one per target. It ticks from the first
    // evaluation rather than from spawn, because an effect spawned by an action
    // graph is created after simulate_area_effects has already run for the
    // tick, and anchoring on spawn_tick would push a one-shot blast's only
    // evaluation past its own lifetime.
    std::uint32_t next_damage_tick = 0;
    std::optional<CompiledActionGraphBinding> action_graph_binding;
    // Appended after the binding so the positional initialisers at both spawn
    // sites stay as they are; each site copies these from the template.
    AreaEffectShape shape = AreaEffectShape::kSphere;
    float half_height = 0.0f;
    AreaEffectGroundFollow ground_follow{};
};

struct ProjectileInteractionRule {
    std::uint8_t lhs_weapon_id = 0;
    std::uint8_t rhs_weapon_id = 0;
    bool symmetric = true;
    bool destroy_lhs = true;
    bool destroy_rhs = true;
    std::uint32_t spawn_projectile_template_id = 0;
};

struct ProjectileBeamRuntime {
    NetId shooter_net_id = 0;
    glm::vec3 origin{0.0f, 0.0f, 0.0f};
    glm::vec3 direction{1.0f, 0.0f, 0.0f};
    float length = 0.0f;
    float radius = 0.0f;
    std::uint16_t damage_per_tick = 0;
    std::uint32_t expire_tick = 0;
    std::uint8_t source_code = 0;
    std::uint32_t collision_mask = kCollisionMaskDamageable;
    std::unordered_map<NetId, std::uint32_t> damage_remainder_by_target;
    // How far the beam actually reached this tick: `length`, or the distance to
    // whatever stopped it first. Recomputed every tick by simulate_beams and
    // replicated as the beam's far endpoint, so presentation draws a beam that
    // ends at the wall instead of through it. Deliberately last in the struct so
    // the positional initialisers at the two spawn sites keep working.
    float effective_length = 0.0f;
};

struct MovementState {
    // The run speed, and the run speed with the status speed modifiers on it
    // (recompute_speed).
    float base_speed_meters_per_second = 0.0f;
    float speed_meters_per_second = 0.0f;
    // The sprint speed (ABI 111), 0 for an actor that only runs, and the
    // modifiers recompute_speed last applied, so the sprint is modified the
    // same way: sprint * speed_multiplier + speed_additive.
    float sprint_speed_meters_per_second = 0.0f;
    float speed_multiplier = 1.0f;
    float speed_additive = 0.0f;
    // It moved at its sprint speed this tick: KERNEL_VISUAL_FLAG_SPRINTING.
    // Rewritten by every movement step.
    bool sprinting = false;
    enum class ControllerType : std::uint8_t {
        kNone = 0,
        kGrounded = 1,
        kKinematic = 2,
        kCharacter = 3,
        kHover = 4,
    } controller_type = ControllerType::kNone;
    enum class GroundState : std::uint8_t {
        kAirborne = 0,
        kGrounded = 1,
        kSteepGround = 2,
    } ground_state = GroundState::kAirborne;
    std::uint32_t movement_collider_template_id = 0;
    std::uint32_t movement_collider_id = 0;
    // Layers this actor's movement sweeps against. Zero means the engine
    // default (physics::kMovementCollisionMask). Authored per template because
    // the collision volume that carries a body is not always the shape that
    // should stop it -- a legged actor's capsule rides metres above open ground.
    std::uint32_t movement_collision_mask = 0;
    // Set when procedural locomotion owns transform.position.y (body follow on).
    // The controller then keeps its own vertical anchor below instead of reading
    // the transform back, because the two answers are no longer the same height
    // and feeding it the body's would bury the capsule.
    bool locomotion_owns_height = false;
    // The height the character controller last resolved for itself, and whether
    // it holds one. Only consulted while locomotion_owns_height. Must be dropped
    // whenever the entity is moved by anything other than the controller --
    // a respawn or an authoritative teleport -- or the capsule resumes from
    // wherever it used to be.
    float controller_height = 0.0f;
    bool has_controller_height = false;
    glm::vec3 gravity{0.0f, -9.81f, 0.0f};
    glm::vec3 ground_normal{0.0f, 1.0f, 0.0f};
    NetId supporting_entity_net_id = 0;
    std::uint32_t supporting_collider_id = 0;
    float max_slope_degrees = 50.0f;
    float step_height = 0.4f;
    float ground_probe_distance = 0.25f;
    float ground_snap_distance = 0.5f;
    // Hover only: clearance held above whatever is beneath the capsule, and
    // the cap on how fast it climbs or sinks to hold it.
    float hover_height_meters = 0.0f;
    float hover_vertical_speed_meters_per_second = 0.0f;
    glm::vec3 last_queried_position{0.0f};
    bool has_last_queried_position = false;
    bool landed_this_tick = false;
    // A status hover moved it this tick (docs/PLAYER_HOVER_PLAN.md §2.1): what
    // KERNEL_VISUAL_FLAG_HOVERING reports, and a knockback anchor's zero
    // gravity. Rewritten by every movement step.
    bool hovering = false;
    // How far this tick's movement step actually carried the actor, per
    // second, and whether this tick's step set it. Velocity cannot answer
    // that for a character: Jolt hands back the velocity it was asked for,
    // whatever blocked it (step_character_at_velocity), so an agent pressed
    // against a player keeps its full move speed while standing still.
    // Replication reads this instead (replicated_velocity). Cleared for an
    // actor the step skipped.
    glm::vec3 made_good_velocity{0.0f};
    bool has_made_good_velocity = false;
    // Where the last movement step left the transform. An idle agent whose
    // transform is still exactly here skips its character move (see
    // kIdleRefreshTicks in player_movement.cc); anything else that moved it
    // -- a teleport, a respawn, an AI transform, a locomotion height rewrite
    // -- leaves the two apart and so wakes it.
    glm::vec3 idle_anchor{0.0f};
    bool has_idle_anchor = false;
    // The last real character step left it where it started (under 1 mm).
    // Velocity cannot say so: a capsule being pushed out of an overlap moves
    // with zero velocity, and skipping it would leave it half way out.
    bool idle_settled = false;
};

// Composable presentation hints only; gameplay systems must not treat them as
// authority. Zero means no active flags, and published bits never change meaning.
inline constexpr std::uint32_t kVisualFlagMoving = 0x00000001u;
inline constexpr std::uint32_t kVisualFlagReloading = 0x00000002u;
inline constexpr std::uint32_t kVisualFlagDead = 0x00000004u;
inline constexpr std::uint32_t kVisualFlagHpUnknown = 0x00000008u;
inline constexpr std::uint32_t kVisualFlagGrounded = 0x00000010u;
inline constexpr std::uint32_t kVisualFlagFalling = 0x00000020u;
inline constexpr std::uint32_t kVisualFlagLanded = 0x00000040u;
inline constexpr std::uint32_t kVisualFlagStaggered = 0x00000080u;
inline constexpr std::uint32_t kVisualFlagAiming = 0x00000100u;
inline constexpr std::uint32_t kVisualFlagFiring = 0x00000200u;
inline constexpr std::uint32_t kVisualFlagSuspended = 0x00000400u;
// An impulse flight, excluding the post-landing recovery and suspension drop.
inline constexpr std::uint32_t kVisualFlagKnockedBack = 0x00000800u;
// A leap (LeapLockout), from the arming tick until it lands.
inline constexpr std::uint32_t kVisualFlagLeaping = 0x00001000u;
// A charge (ChargeLockout), from the arming tick until it ends.
inline constexpr std::uint32_t kVisualFlagCharging = 0x00002000u;
// A status hover (ActiveStatusEffect::hovers) the movement step is honouring.
inline constexpr std::uint32_t kVisualFlagHovering = 0x00004000u;
// KERNEL_VISUAL_FLAG_DOWNED: a status holds the actor where it is.
inline constexpr std::uint32_t kVisualFlagDowned = 0x00008000u;
// KERNEL_VISUAL_FLAG_SPRINTING: MovementState::sprinting.
inline constexpr std::uint32_t kVisualFlagSprinting = 0x00010000u;
// KERNEL_VISUAL_FLAG_SLIPPING: SlipState::locked.
inline constexpr std::uint32_t kVisualFlagSlipping = 0x00020000u;

// KERNEL_VISUAL_FLAG_SLIP_FALLING / _SLIP_DOWN (ABI 116): which part of a slip.
inline constexpr std::uint32_t kVisualFlagSlipFalling = 0x00040000u;
inline constexpr std::uint32_t kVisualFlagSlipDown = 0x00080000u;
// KERNEL_VISUAL_FLAG_JUMPING.
inline constexpr std::uint32_t kVisualFlagJumping = 0x00100000u;

enum class SlipPhase : std::uint8_t {
    kNone = 0,
    kFall = 1,   // in place, before the slide
    kSlide = 2,
    kDown = 3,   // after the slide
};

// An actor's slip (docs/SLIP_SPRINT_STAMINA_PLAN.md §4), on the authority and,
// for the local player, in its prediction: the meter its own movement fills
// while a slip status stands, and the slide and recovery once it fills. Kept
// on the actor, not the status instance, so a status the AOE refreshes keeps
// the meter; it empties when no slip status stands.
struct SlipState {
    float meter_meters = 0.0f;
    // Sliding at velocity (horizontal) for remaining_meters more, until
    // until_tick at the latest; then down until recover_until_tick.
    bool locked = false;
    glm::vec3 velocity{0.0f};
    float remaining_meters = 0.0f;
    std::uint32_t until_tick = 0;
    std::uint32_t recover_until_tick = 0;  // 0 while falling or sliding
    std::uint16_t recover_ticks = 0;
    // ABI 116: the slip speeds up to velocity until slide_start_tick, then
    // slides for slide_ticks, slowing to a stop. Up again,
    // it does not slip before immune_until_tick (0: not immune).
    std::uint32_t slide_start_tick = 0;
    std::uint16_t slide_ticks = 0;
    std::uint16_t immune_ticks = 0;
    std::uint32_t immune_until_tick = 0;
    // What the tick just stepped did, for the visual flags.
    SlipPhase phase = SlipPhase::kNone;
};

// KERNEL_VISUAL_FLAG_SLIPPING and the part of the slip (ABI 116), from the
// state as the tick just stepped left it.
inline std::uint32_t slip_visual_flags(const SlipState& slip) {
    if (!slip.locked) {
        return 0u;
    }
    return kVisualFlagSlipping |
        (slip.phase == SlipPhase::kFall ? kVisualFlagSlipFalling : 0u) |
        (slip.phase == SlipPhase::kDown ? kVisualFlagSlipDown : 0u);
}

// An actor's sprint stamina (docs/SLIP_SPRINT_STAMINA_PLAN.md §3.2), on actors
// with a sprint speed only. Integer units so the authority and the owner's
// prediction agree to the unit: max = lcm(sprint_ticks, recover_ticks), a
// sprinting tick costs drain, any other tick gives back regen. Run dry, it
// cannot sprint again until it is back to a fifth of max.
struct Stamina {
    std::uint16_t value = 0;
    std::uint16_t max = 0;
    std::uint16_t drain = 0;
    std::uint16_t regen = 0;
    bool exhausted = false;
};

struct ReplicationState {
    std::uint16_t animation_state = 0;
    std::uint32_t visual_flags = 0;
};

}  // namespace network_example

#endif  // WORLD_PUBLIC_COMPONENTS_H_
