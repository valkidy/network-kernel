#ifndef PHYSICS_PUBLIC_COLLISION_TYPES_H_
#define PHYSICS_PUBLIC_COLLISION_TYPES_H_

#include <cstdint>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace network_example::physics {

enum class CollisionLayer : std::uint32_t {
    kNone = 0,
    kTerrain = 1u << 0u,
    kStaticObstacle = 1u << 1u,
    kDamageable = 1u << 2u,
    kActorMovement = 1u << 3u,
    // The per-bone colliders a legged rig hangs on its own skeleton. Separate
    // from kDamageable because a limb is not the actor's damage hitbox -- that
    // stays one coarse volume -- and separate from kActorMovement because the
    // movement capsule is one body per actor while a rig contributes a dozen.
    // A query that does not ask for limbs must be able to skip all of them, and
    // it can: they are the only occupants of their own broad phase layer.
    kActorLimb = 1u << 4u,
    // An invisible wall that only stops movement (docs/LEVEL_AUTHORING_TOOLS_PLAN.md
    // K1): static boxes a scene places at its edges. In no aggregate mask, so
    // projectiles, hitscan, vision and every movement mask that does not name it
    // pass straight through; an actor opts in by naming it in its own movement
    // mask. Alone in its broad phase layer, so a query that does not ask for it
    // skips every barrier at once.
    kPlayerBarrier = 1u << 5u,
};

constexpr std::uint32_t collision_layer_bit(CollisionLayer layer) {
    return static_cast<std::uint32_t>(layer);
}

// Deliberately excludes kActorLimb, as does kMovementCollisionMask below. Limbs
// are opt-in: every existing query keeps its current cost and its current
// results, and only a caller that names the layer pays for them.
inline constexpr std::uint32_t kCollisionMaskAll =
    collision_layer_bit(CollisionLayer::kTerrain) |
    collision_layer_bit(CollisionLayer::kStaticObstacle) |
    collision_layer_bit(CollisionLayer::kDamageable);
inline constexpr std::uint32_t kMovementCollisionMask =
    collision_layer_bit(CollisionLayer::kTerrain) |
    collision_layer_bit(CollisionLayer::kStaticObstacle) |
    collision_layer_bit(CollisionLayer::kActorMovement);

inline constexpr std::uint32_t kGameplayCategoryPlayerSide = 0x00000001u;
inline constexpr std::uint32_t kGameplayCategoryHostileSide = 0x00000002u;
inline constexpr std::uint32_t kGameplayCategoryNeutral = 0x00000020u;
inline constexpr std::uint32_t kGameplayCategoryDamageable =
    kGameplayCategoryPlayerSide |
    kGameplayCategoryHostileSide |
    kGameplayCategoryNeutral;

enum class CollisionObjectKind : std::uint8_t {
    kTerrain,
    kStaticObstacle,
    kActorHitbox,
    kActorMovement,
    // Appended, and must stay appended: object_kind_mask is a bit per kind.
    kActorLimb,
    kPlayerBarrier,
};

enum class CollisionShapeType : std::uint8_t {
    kBox,
    kSphere,
    kCapsule,
    // Query-only: a shape to ask "what is inside this upright column", never a
    // body. upsert_object refuses it, so nothing the world contains is ever a
    // cylinder and every other caller can keep assuming box/sphere/capsule.
    // Upright along local Y; its half height rides in capsule_half_height.
    kCylinder,
};

struct CollisionShapeDescriptor {
    CollisionShapeType type = CollisionShapeType::kBox;
    glm::vec3 local_center{0.0f};
    glm::vec3 half_extents{0.5f};
    float radius = 0.5f;
    float capsule_half_height = 0.5f;
};

// A damage multiplier in hundredths carried on the volume that was hit: 100 is
// unscaled, 50 halves it, 0 makes the hit harmless. Mirrors
// KERNEL_HIT_ZONE_UNSCALED, which physics cannot see from here without
// inverting the layering; player_movement.cc pins the two together the same way
// it pins the collision layers.
inline constexpr std::uint32_t kHitZoneUnscaled = 100u;

struct CollisionObjectIdentity {
    std::uint32_t entity_net_id = 0;
    std::uint32_t collider_id = 0;
    std::uint32_t hit_zone = kHitZoneUnscaled;
    CollisionObjectKind kind = CollisionObjectKind::kTerrain;
    CollisionLayer layer = CollisionLayer::kNone;
    std::uint32_t scene_id = 0;
    std::uint32_t gameplay_category = 0;
    // Something an actor walks through but everything else still meets: an
    // item lying in the world (a dropped staff, a potion). It keeps its kind
    // and layer, so projectiles, line of sight and placement see it as they
    // always did; only a query that sets skip_movement_pass_through -- every
    // movement query does -- leaves it out.
    bool movement_passes_through = false;
};

struct CollisionObjectDescriptor {
    CollisionObjectIdentity identity{};
    CollisionShapeDescriptor shape{};
    glm::vec3 position{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    bool enabled = true;
};

struct CollisionQueryFilter {
    std::uint32_t collision_mask = kCollisionMaskAll;
    std::uint32_t ignored_entity_net_id = 0;
    // A second entity to leave out: a mount's rider, which its own steps must
    // not be stopped by.
    std::uint32_t ignored_companion_net_id = 0;
    std::uint32_t ignored_collider_id = 0;
    std::uint32_t object_kind_mask = 0xffffffffu;
    std::uint32_t gameplay_category_mask = 0xffffffffu;
    // Leaves out objects marked movement_passes_through. Set by movement
    // queries (movement_filter) and nothing else.
    bool skip_movement_pass_through = false;
};

struct CollisionHit {
    CollisionObjectIdentity identity{};
    float distance = 0.0f;
    float fraction = 0.0f;
    glm::vec3 position{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    std::uint32_t subshape_id = 0;
};

struct RayCastRequest {
    glm::vec3 origin{0.0f};
    glm::vec3 direction{1.0f, 0.0f, 0.0f};
    float max_distance = 0.0f;
    CollisionQueryFilter filter{};
};

struct ShapeCastRequest {
    CollisionShapeDescriptor shape{};
    glm::vec3 start{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 displacement{0.0f};
    CollisionQueryFilter filter{};
};

struct OverlapRequest {
    CollisionShapeDescriptor shape{};
    glm::vec3 position{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    CollisionQueryFilter filter{};
};

enum class CharacterGroundState : std::uint8_t {
    kAirborne,
    kGrounded,
    kSteepGround,
};

struct CharacterDescriptor {
    std::uint32_t character_id = 0;
    CollisionShapeDescriptor shape{};
    float max_slope_degrees = 50.0f;
};

struct CharacterMoveRequest {
    std::uint32_t character_id = 0;
    glm::vec3 current_position{0.0f};
    glm::quat current_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 linear_velocity{0.0f};
    glm::vec3 gravity{0.0f, -9.81f, 0.0f};
    float delta_seconds = 0.0f;
    float step_height = 0.4f;
    float ground_snap_distance = 0.5f;
    CollisionQueryFilter filter{};
};

struct CharacterMoveResult {
    glm::vec3 position{0.0f};
    glm::vec3 linear_velocity{0.0f};
    CharacterGroundState ground_state = CharacterGroundState::kAirborne;
    glm::vec3 ground_normal{0.0f, 1.0f, 0.0f};
    CollisionObjectIdentity supporting_identity{};
};

}  // namespace network_example::physics

#endif  // PHYSICS_PUBLIC_COLLISION_TYPES_H_
