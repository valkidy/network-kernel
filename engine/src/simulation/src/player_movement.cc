#include "simulation/public/simulation.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>

#include "physics/public/physics_world.h"
#include "simulation/public/move_jump.h"
#include "simulation/public/movement_solver.h"

namespace network_example {
namespace {

// An agent standing idle on static ground skips its character move: the
// controller would only confirm, every tick, that nothing happened. Measured
// (agent_cpu_bench --open-world-2880, 2026-11-29): 1300 agents on a
// heightfield cost ~4x a plane mesh, nearly all of it CharacterVirtual
// against the terrain triangles under agents that were not moving; skipping
// them brought the terrain back to the plane's cost.
//
// What it cannot see -- the ground taken away, another body landing on or
// overlapping it -- it catches with a real step every kIdleRefreshTicks
// ticks, staggered by net id so the refreshes spread over the ticks: at the
// 30 Hz server tick a skipped agent is never more than ~0.27 s behind.
constexpr std::uint32_t kIdleRefreshTicks = 8;
// Under this the agent counts as standing still.
constexpr float kIdleSpeedMetersPerSecond = 0.01f;
// A real step that moves the actor less than this leaves it settled.
constexpr float kIdleSettledMeters = 0.001f;

using Clock = std::chrono::steady_clock;

constexpr float kInitialGroundingSearchDistance = 10000.0f;

std::uint64_t elapsed_us(Clock::time_point start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start)
            .count());
}

physics::CollisionShapeDescriptor movement_shape(
    const ColliderInstance& collider) {
    physics::CollisionShapeDescriptor shape{};
    shape.type = physics::CollisionShapeType::kCapsule;
    shape.local_center = collider.local_center;
    shape.radius = collider.radius;
    shape.capsule_half_height = collider.capsule_half_height;
    return shape;
}

// The authored movement mask is carried across the ABI as KERNEL_MOVEMENT_LAYER_*
// and consumed here as physics::CollisionLayer. They are the same bits by
// construction, and this is where that is nailed down -- the two headers are
// otherwise free to drift, and the failure mode is an actor that silently walks
// through the wrong things.
static_assert(
    KERNEL_MOVEMENT_LAYER_TERRAIN ==
        physics::collision_layer_bit(physics::CollisionLayer::kTerrain),
    "movement layer bits must match physics::CollisionLayer");
static_assert(
    KERNEL_MOVEMENT_LAYER_STATIC_OBSTACLE ==
        physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle),
    "movement layer bits must match physics::CollisionLayer");
static_assert(
    KERNEL_MOVEMENT_LAYER_ACTOR ==
        physics::collision_layer_bit(physics::CollisionLayer::kActorMovement),
    "movement layer bits must match physics::CollisionLayer");
static_assert(
    KERNEL_MOVEMENT_LAYER_LIMB ==
        physics::collision_layer_bit(physics::CollisionLayer::kActorLimb),
    "movement layer bits must match physics::CollisionLayer");
static_assert(
    KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER ==
        physics::collision_layer_bit(physics::CollisionLayer::kPlayerBarrier),
    "movement layer bits must match physics::CollisionLayer");
static_assert(
    KERNEL_MOVEMENT_MASK_DEFAULT == physics::kMovementCollisionMask,
    "the default movement mask must match the engine default");
// hit_zone's neutral value is spelled three times -- once for the ABI, once for
// physics and once for world -- because the lower layers cannot see the ABI
// header without inverting the layering. Same reasoning as the collision layers
// above, and the same place to notice when one of them moves.
static_assert(
    KERNEL_HIT_ZONE_UNSCALED == physics::kHitZoneUnscaled,
    "the neutral hit_zone must match across the ABI and physics");
static_assert(
    KERNEL_HIT_ZONE_UNSCALED == kHitZoneUnscaled,
    "the neutral hit_zone must match across the ABI and world");
// The opt-in layer must stay out of the default, or every actor starts paying
// for a dozen limb boxes it never asked about.
static_assert(
    (KERNEL_MOVEMENT_MASK_DEFAULT & KERNEL_MOVEMENT_LAYER_LIMB) == 0u,
    "limbs must stay opt-in");
// A barrier stops only what names it: in the default, every agent would be
// walled in with the players.
static_assert(
    (KERNEL_MOVEMENT_MASK_DEFAULT & KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER) == 0u,
    "player barriers must stay opt-in");
static_assert(
    (physics::kCollisionMaskAll &
     physics::collision_layer_bit(physics::CollisionLayer::kPlayerBarrier)) == 0u,
    "player barriers must stay out of every gameplay query");

// collision_mask is the authored MovementState::movement_collision_mask, where
// zero means "whatever the engine has always used" -- terrain, static obstacles
// and other actors.
physics::CollisionQueryFilter movement_filter(
    NetId net_id,
    std::uint32_t collider_id,
    std::uint32_t collision_mask) {
    physics::CollisionQueryFilter filter{};
    filter.collision_mask = collision_mask == 0u
        ? physics::kMovementCollisionMask
        : collision_mask;
    filter.ignored_entity_net_id = net_id;
    filter.ignored_collider_id = collider_id;
    // Items lying in the world are walked through, not stood on or bumped
    // into; the client's prediction leaves them out of its world entirely.
    filter.skip_movement_pass_through = true;
    return filter;
}

struct GroundProbe {
    bool hit = false;
    bool walkable = false;
    physics::CollisionHit collision{};
};

GroundProbe probe_ground(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const glm::vec3& position,
    const glm::quat& rotation,
    float distance,
    float max_slope_degrees,
    std::uint32_t collision_mask,
    bool initial_placement = false) {
    GroundProbe result{};
    if (distance <= 0.0f) {
        return result;
    }
    physics::ShapeCastRequest request{};
    request.shape = movement_shape(collider);
    request.start = position;
    request.rotation = rotation;
    request.displacement = glm::vec3{0.0f, -distance, 0.0f};
    request.filter = movement_filter(
        collider.entity_net_id, collider.collider_id, collision_mask);
    if (initial_placement) {
        // Seating an actor for the first time only ever looks at the static
        // world, but it still narrows to what the template authored rather than
        // widening past it: an actor that does not collide with obstacles must
        // not be placed on one either.
        request.filter.collision_mask &=
            physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
            physics::collision_layer_bit(
                physics::CollisionLayer::kStaticObstacle);
    }
    const float walkable_normal_y =
        std::cos(glm::radians(max_slope_degrees));
    for (const physics::CollisionHit& hit :
         physics_world.shape_cast_all(request)) {
        if (!result.hit) {
            result.hit = true;
            result.collision = hit;
        }
        if (hit.normal.y >= walkable_normal_y) {
            result.hit = true;
            result.walkable = true;
            result.collision = hit;
            break;
        }
    }
    return result;
}

glm::vec3 move_kinematic_horizontal(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const Transform& transform,
    const glm::vec3& displacement,
    float max_slope_degrees,
    std::uint32_t collision_mask) {
    if (glm::dot(displacement, displacement) <= 0.00000001f) {
        return transform.position;
    }
    physics::ShapeCastRequest request{};
    request.shape = movement_shape(collider);
    request.start = transform.position;
    request.rotation = transform.rotation;
    request.displacement = displacement;
    request.filter = movement_filter(
        collider.entity_net_id, collider.collider_id, collision_mask);
    const float walkable_normal_y =
        std::cos(glm::radians(max_slope_degrees));
    float safe_fraction = 1.0f;
    float walkable_fraction = 1.0f;
    glm::vec3 walkable_normal{0.0f, 1.0f, 0.0f};
    const glm::vec3 direction = glm::normalize(displacement);
    for (const physics::CollisionHit& hit :
         physics_world.shape_cast_all(request)) {
        const bool blocks_forward = glm::dot(direction, hit.normal) < -0.0001f;
        const bool wall_or_steep = hit.normal.y < walkable_normal_y;
        if (blocks_forward && wall_or_steep) {
            safe_fraction = std::min(
                safe_fraction, std::max(0.0f, hit.fraction - 0.001f));
        } else if (blocks_forward && hit.fraction < walkable_fraction) {
            walkable_fraction = hit.fraction;
            walkable_normal = hit.normal;
        }
    }
    if (walkable_fraction < safe_fraction && walkable_fraction < 1.0f) {
        const glm::vec3 remaining =
            displacement * (1.0f - walkable_fraction);
        const glm::vec3 along_slope = remaining -
            walkable_normal * glm::dot(remaining, walkable_normal);
        return transform.position + displacement * walkable_fraction +
            along_slope;
    }
    return transform.position + displacement * safe_fraction;
}

// The first hit in a sweep that is actually in the way: its surface faces back
// against the direction of travel. A surface merely touched in passing, like
// the ground under a capsule moving sideways, does not stop anything.
float first_blocking_fraction(
    physics::PhysicsWorld& physics_world,
    const physics::ShapeCastRequest& request,
    glm::vec3* normal) {
    const glm::vec3 direction = glm::normalize(request.displacement);
    float fraction = 1.0f;
    for (const physics::CollisionHit& hit :
         physics_world.shape_cast_all(request)) {
        if (glm::dot(direction, hit.normal) < -0.0001f && hit.fraction < fraction) {
            fraction = hit.fraction;
            if (normal != nullptr) {
                *normal = hit.normal;
            }
        }
    }
    return fraction;
}

// One sweep, stopped just short of the first thing in the way.
glm::vec3 sweep(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const glm::vec3& start,
    const glm::quat& rotation,
    const glm::vec3& displacement,
    std::uint32_t collision_mask,
    glm::vec3* blocking_normal,
    float* travelled) {
    *travelled = 1.0f;
    if (glm::dot(displacement, displacement) <= 0.00000001f) {
        return start;
    }
    physics::ShapeCastRequest request{};
    request.shape = movement_shape(collider);
    request.start = start;
    request.rotation = rotation;
    request.displacement = displacement;
    request.filter = movement_filter(
        collider.entity_net_id, collider.collider_id, collision_mask);
    const float fraction =
        first_blocking_fraction(physics_world, request, blocking_normal);
    *travelled = fraction;
    if (fraction >= 1.0f) {
        return start + displacement;
    }
    return start + displacement * std::max(0.0f, fraction - 0.001f);
}

// A hovering actor's step: horizontal input as everyone else gets it, and a
// height that follows whatever is underneath at a fixed clearance.
//
// Nothing here is gravity. A hover holds height because it is told to, not
// because something holds it up, so there is no ground state to land in and
// no initial seating onto the floor the other controllers do -- that seating
// is exactly what would drop a drone placed at 9 m onto the ground.
//
// Horizontal first, then vertical, each its own sweep: rising over a box it is
// already above is the vertical step's job, so the horizontal sweep has to be
// allowed to stop short against the box's side when the climb has not kept up.
glm::vec3 step_hover(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const Transform& transform,
    const glm::vec3& desired_horizontal,
    const MovementState& movement,
    float fixed_delta_seconds) {
    const std::uint32_t mask = movement.movement_collision_mask;
    glm::vec3 position = transform.position;

    // Into the first thing in the way, then once along it, so a drone pushed
    // diagonally into a wall slides along the wall instead of sticking to it.
    const glm::vec3 displacement{
        desired_horizontal.x * fixed_delta_seconds,
        0.0f,
        desired_horizontal.z * fixed_delta_seconds};
    glm::vec3 wall_normal{0.0f};
    float travelled = 1.0f;
    position = sweep(
        physics_world, collider, position, transform.rotation, displacement,
        mask, &wall_normal, &travelled);
    if (travelled < 1.0f) {
        glm::vec3 across{wall_normal.x, 0.0f, wall_normal.z};
        if (glm::dot(across, across) > 0.00000001f) {
            across = glm::normalize(across);
            const glm::vec3 remaining = displacement * (1.0f - travelled);
            const glm::vec3 slide = remaining - across * glm::dot(remaining, across);
            float slid = 1.0f;
            position = sweep(
                physics_world, collider, position, transform.rotation, slide,
                mask, nullptr, &slid);
        }
    }

    // Three times the clearance, and never less than ten metres beyond it, is
    // how far down it looks. Past that -- off a cliff, over a pit -- it holds the
    // height it has rather than diving after a floor it cannot see. The margin
    // is that wide because anything placed or knocked above its clearance has to
    // be able to see the floor to come back down to it.
    const float clearance = movement.hover_height_meters;
    const float probe_distance = std::max(3.0f * clearance, clearance + 10.0f);
    const GroundProbe ground = probe_ground(
        physics_world, collider, position, transform.rotation, probe_distance,
        movement.max_slope_degrees, mask);
    if (ground.hit) {
        const float below = probe_distance * ground.collision.fraction;
        const float max_step =
            movement.hover_vertical_speed_meters_per_second * fixed_delta_seconds;
        const float rise = std::clamp(clearance - below, -max_step, max_step);
        float climbed = 1.0f;
        position = sweep(
            physics_world, collider, position, transform.rotation,
            glm::vec3{0.0f, rise, 0.0f}, mask, nullptr, &climbed);
    }
    return position;
}

// A status suspension's step for an actor not on the character controller:
// the drift, then the rise, each its own sweep -- as a hover moves -- so
// something overhead stops the rise and a wall stops only the drift. Nothing
// here is input or gravity.
glm::vec3 step_suspended(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const Transform& transform,
    const glm::vec3& velocity,
    std::uint32_t collision_mask,
    float fixed_delta_seconds) {
    float travelled = 1.0f;
    glm::vec3 position = sweep(
        physics_world, collider, transform.position, transform.rotation,
        glm::vec3{velocity.x, 0.0f, velocity.z} * fixed_delta_seconds,
        collision_mask, nullptr, &travelled);
    return sweep(
        physics_world, collider, position, transform.rotation,
        glm::vec3{0.0f, velocity.y * fixed_delta_seconds, 0.0f},
        collision_mask, nullptr, &travelled);
}

// A hover's drop after a suspension ended: what step_hover will not do. The
// same semi-implicit step as everything that falls -- gravity first, then
// move -- so knockback_flight_ticks predicts its landing, and it lands on the
// first walkable thing a downward sweep meets.
struct FreeFallStep {
    glm::vec3 position{0.0f};
    glm::vec3 velocity{0.0f};
    bool landed = false;
    physics::CollisionHit ground{};
};

FreeFallStep step_free_fall(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const Transform& transform,
    const glm::vec3& velocity,
    const MovementState& movement,
    float fixed_delta_seconds) {
    FreeFallStep step;
    step.velocity = velocity + movement.gravity * fixed_delta_seconds;
    float travelled = 1.0f;
    step.position = sweep(
        physics_world, collider, transform.position, transform.rotation,
        glm::vec3{step.velocity.x, 0.0f, step.velocity.z} * fixed_delta_seconds,
        movement.movement_collision_mask, nullptr, &travelled);
    const float drop = step.velocity.y * fixed_delta_seconds;
    if (drop >= 0.0f) {
        step.position.y += drop;
        return step;
    }
    const GroundProbe landing = probe_ground(
        physics_world, collider, step.position, transform.rotation, -drop,
        movement.max_slope_degrees, movement.movement_collision_mask);
    if (landing.walkable) {
        step.position.y += drop * landing.collision.fraction;
        step.velocity.y = 0.0f;
        step.landed = true;
        step.ground = landing.collision;
    } else {
        step.position.y += drop;
    }
    return step;
}

enum class ChargeStop : std::uint8_t {
    kNone,
    // Stopped short with the static world ahead: the charger staggers.
    kWorld,
    // Stopped short by another actor's body, or by nothing found: it stops.
    kOther,
};

// A charge step that covered under half its distance ran into something. The
// first non-floor contact along the run says what: the static world, or an
// actor's body. Floors are skipped, since a grounded capsule cast sideways
// touches the ground it stands on.
ChargeStop classify_charge_block(
    physics::PhysicsWorld& physics_world,
    const ColliderInstance& collider,
    const glm::vec3& position,
    const glm::quat& rotation,
    const glm::vec3& charge_velocity,
    float max_slope_degrees,
    std::uint32_t collision_mask,
    NetId rider_net_id,
    float fixed_delta_seconds) {
    const float speed = glm::length(charge_velocity);
    if (!(speed > 0.0f)) {
        return ChargeStop::kOther;
    }
    physics::ShapeCastRequest request{};
    request.shape = movement_shape(collider);
    request.start = position;
    request.rotation = rotation;
    request.displacement = (charge_velocity / speed) *
        std::max(0.1f, speed * fixed_delta_seconds);
    request.filter = movement_filter(
        collider.entity_net_id, collider.collider_id, collision_mask);
    request.filter.ignored_companion_net_id = rider_net_id;
    const float walkable_normal_y = std::cos(glm::radians(max_slope_degrees));
    const physics::CollisionHit* first = nullptr;
    const std::vector<physics::CollisionHit> hits =
        physics_world.shape_cast_all(request);
    for (const physics::CollisionHit& hit : hits) {
        if (hit.normal.y >= walkable_normal_y) {
            continue;
        }
        if (first == nullptr || hit.fraction < first->fraction) {
            first = &hit;
        }
    }
    if (first == nullptr) {
        return ChargeStop::kOther;
    }
    return first->identity.kind == physics::CollisionObjectKind::kTerrain ||
            first->identity.kind == physics::CollisionObjectKind::kStaticObstacle
        ? ChargeStop::kWorld
        : ChargeStop::kOther;
}

struct BufferedMovementResult {
    // The character move was skipped (is_idle_on_static_ground).
    bool idle_skipped = false;
    entt::entity entity = entt::null;
    NetId net_id = 0;
    PeerId owner_peer = 0;
    glm::vec3 position{0.0f};
    glm::vec3 velocity{0.0f};
    MovementState movement{};
    bool physics_finalized = false;
    // What stopped a charge this step, if anything did.
    ChargeStop charge_stop = ChargeStop::kNone;
};

}  // namespace

void simulate_player_movement(
    World& world,
    const std::vector<QueuedInput>& inputs,
    float fixed_delta_seconds) {
    for (const QueuedInput& queued_input : inputs) {
        auto view = world.registry()
                        .view<NetworkIdentity, Transform, Velocity, MovementState, PlayerTag>();
        for (const entt::entity entity : view) {
            const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
            if (identity.owner_peer != queued_input.owner_peer) {
                continue;
            }
            const MovementState& movement = view.get<MovementState>(entity);
            Velocity& velocity = view.get<Velocity>(entity);
            Transform& transform = view.get<Transform>(entity);
            velocity.linear = movement_solver::input_move_to_world(queued_input.input) *
                              movement.speed_meters_per_second;
            transform.position += velocity.linear * fixed_delta_seconds;
        }
    }
}

namespace {

// Sorts (key, value) pairs by key and keeps the first of each key in their
// original order.
template <typename Key, typename Value>
void keep_first_per_key(std::vector<std::pair<Key, Value>>* entries) {
    std::stable_sort(
        entries->begin(),
        entries->end(),
        [](const std::pair<Key, Value>& lhs, const std::pair<Key, Value>& rhs) {
            return lhs.first < rhs.first;
        });
    entries->erase(
        std::unique(
            entries->begin(),
            entries->end(),
            [](const std::pair<Key, Value>& lhs, const std::pair<Key, Value>& rhs) {
                return lhs.first == rhs.first;
            }),
        entries->end());
}

// Sorts (key, input) pairs by key and keeps, for each key, the input with the
// highest input_seq -- the earliest of those, on a tie.
template <typename Key>
void keep_newest_input_per_key(
    std::vector<std::pair<Key, const QueuedInput*>>* entries) {
    std::stable_sort(
        entries->begin(),
        entries->end(),
        [](const std::pair<Key, const QueuedInput*>& lhs,
           const std::pair<Key, const QueuedInput*>& rhs) {
            return lhs.first < rhs.first;
        });
    std::size_t kept = 0;
    for (std::size_t index = 0; index < entries->size(); ++index) {
        const std::pair<Key, const QueuedInput*>& entry = (*entries)[index];
        if (kept > 0 && (*entries)[kept - 1].first == entry.first) {
            if (entry.second->input.input_seq >
                (*entries)[kept - 1].second->input.input_seq) {
                (*entries)[kept - 1].second = entry.second;
            }
            continue;
        }
        (*entries)[kept++] = entry;
    }
    entries->resize(kept);
}

// The value for `key` in pairs sorted by key with one entry each, or null.
template <typename Key, typename Value>
Value find_by_key(const std::vector<std::pair<Key, Value>>& entries, Key key) {
    const auto found = std::lower_bound(
        entries.begin(),
        entries.end(),
        key,
        [](const std::pair<Key, Value>& entry, Key wanted) {
            return entry.first < wanted;
        });
    return found != entries.end() && found->first == key ? found->second : nullptr;
}

bool is_on_ground(const MovementState& movement) {
    return movement.ground_state == MovementState::GroundState::kGrounded;
}

bool has_coincident_offset(
    const std::vector<std::pair<NetId, glm::vec3>>& offsets, NetId net_id) {
    const auto found = std::lower_bound(
        offsets.begin(),
        offsets.end(),
        net_id,
        [](const std::pair<NetId, glm::vec3>& entry, NetId wanted) {
            return entry.first < wanted;
        });
    return found != offsets.end() && found->first == net_id;
}

// Whether this tick's character move can be skipped (kIdleRefreshTicks).
// Agents only: a player is predicted, and its client runs every step, so the
// authority must too. Every condition is one under which a real step would
// return the actor where it started -- or, failing that, one the refresh step
// catches within kIdleRefreshTicks.
bool is_idle_on_static_ground(
    const World& world,
    entt::entity entity,
    const NetworkIdentity& identity,
    const Transform& transform,
    const Velocity& velocity,
    const MovementState& movement,
    const glm::vec3& desired_horizontal,
    bool was_grounded,
    bool dead,
    bool held_or_locked,
    bool coincident,
    std::uint32_t current_tick) {
    if (world.registry().all_of<PlayerTag>(entity) || dead || held_or_locked ||
        coincident || world.registry().all_of<Sheltered>(entity)) {
        return false;
    }
    // Standing on the static scene, not on another actor or a prop that can
    // move or go away.
    if (!was_grounded || movement.supporting_entity_net_id != 0u) {
        return false;
    }
    // Locomotion rewrites the body's height every tick, so the anchor test
    // below would always fail; say so outright.
    if (movement.locomotion_owns_height || !movement.has_idle_anchor ||
        !movement.idle_settled) {
        return false;
    }
    const glm::vec3 moved = transform.position - movement.idle_anchor;
    if (glm::dot(moved, moved) > 0.0f) {
        return false;
    }
    if (glm::dot(desired_horizontal, desired_horizontal) > 0.0f ||
        glm::length(velocity.linear) >= kIdleSpeedMetersPerSecond) {
        return false;
    }
    return (current_tick + identity.net_id) % kIdleRefreshTicks != 0u;
}

}  // namespace

void simulate_actor_movement(
    World& world,
    const std::vector<QueuedInput>& inputs,
    float fixed_delta_seconds,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events,
    MovementSimulationStats* stats,
    std::uint32_t actor_blocking_mode,
    std::vector<NetId>* physics_finalized_actor_net_ids) {
    physics::PhysicsWorld* physics_world = world.collision_world();
    if (physics_world == nullptr || fixed_delta_seconds <= 0.0f) {
        return;
    }
    // Ahead of everything that reads an actor's velocity or lockout: a jump
    // taken this tick is this tick's move.
    apply_move_jumps(world, inputs, current_tick);

    auto view = world.registry().view<
        NetworkIdentity,
        EntityKind,
        Transform,
        Velocity,
        MovementState>();
    std::vector<entt::entity> actors;
    for (const entt::entity entity : view) {
        if (view.get<EntityKind>(entity).type == EntityType::kActor) {
            actors.push_back(entity);
        }
    }
    std::sort(
        actors.begin(),
        actors.end(),
        [&view](entt::entity lhs, entt::entity rhs) {
            return view.get<NetworkIdentity>(lhs).net_id <
                view.get<NetworkIdentity>(rhs).net_id;
        });

    // The lookups below are sorted vectors kept between calls rather than maps
    // built per call: a map allocates a node per entry, and with every agent in
    // the world in them that was an allocation per actor per tick. Each is
    // cleared before use, so nothing carries over from the last call.
    //
    // A capsule per actor, keeping the first one the registry lists -- what
    // the map's emplace kept.
    thread_local std::vector<std::pair<NetId, const ColliderInstance*>>
        movement_colliders;
    movement_colliders.clear();
    for (const ColliderInstance& collider :
         world.collider_registry().instances()) {
        if (collider.lifetime_ticks == 0 && collider.enabled &&
            collider.shape_type == ColliderShapeType::kCapsule &&
            (collider.purpose_flags & KernelColliderPurpose_Movement) != 0u) {
            movement_colliders.emplace_back(collider.entity_net_id, &collider);
        }
    }
    keep_first_per_key(&movement_colliders);
    // The newest input per controlled actor, and per owner for inputs that
    // name no actor. Ties keep the earliest input, as the fold this replaced
    // did.
    thread_local std::vector<std::pair<NetId, const QueuedInput*>>
        latest_input_by_net_id;
    thread_local std::vector<std::pair<PeerId, const QueuedInput*>>
        latest_input_by_owner;
    latest_input_by_net_id.clear();
    latest_input_by_owner.clear();
    for (const QueuedInput& input : inputs) {
        if (input.controlled_net_id != 0) {
            latest_input_by_net_id.emplace_back(input.controlled_net_id, &input);
        } else {
            latest_input_by_owner.emplace_back(input.owner_peer, &input);
        }
    }
    keep_newest_input_per_key(&latest_input_by_net_id);
    keep_newest_input_per_key(&latest_input_by_owner);
    // Each ridden mount and its rider, by mount.
    thread_local std::vector<std::pair<NetId, NetId>> riders_by_mount;
    riders_by_mount.clear();
    for (const auto [rider, identity, carried, riding] :
         world.registry().view<NetworkIdentity, CarriedBy, Riding>().each()) {
        (void)rider;
        (void)riding;
        riders_by_mount.emplace_back(carried.carrier_entity_id, identity.net_id);
    }
    std::sort(riders_by_mount.begin(), riders_by_mount.end());

    // Actors standing on the bit-identical spot, each given a different way
    // out. Every actor below steps against the bodies as they stood at the
    // start of the tick, so two capsules sharing a position each find the
    // other's body exactly on top of themselves -- and the push-out Jolt picks
    // for that degenerate contact is the same for both. Both were shoved the
    // full overlap the same way, ended the tick together again, and repeated:
    // a nest's pair released onto one point moved as one body at ~24 m/s with
    // nobody driving it. Starting each member a centimetre off the spot, spread
    // round a circle in net id order, turns the contact into an ordinary
    // overlap that pushes them apart. Only the solver's start moves; the pass
    // stays independent of the order it runs in.
    thread_local std::vector<std::pair<NetId, glm::vec3>> coincident_offsets;
    coincident_offsets.clear();
    {
        thread_local std::vector<std::pair<glm::vec3, NetId>> spots;
        spots.clear();
        for (const entt::entity entity : actors) {
            spots.emplace_back(
                view.get<Transform>(entity).position,
                view.get<NetworkIdentity>(entity).net_id);
        }
        // Stable on a net-id-ordered list: members keep net id order.
        std::stable_sort(
            spots.begin(),
            spots.end(),
            [](const std::pair<glm::vec3, NetId>& lhs,
               const std::pair<glm::vec3, NetId>& rhs) {
                if (lhs.first.x != rhs.first.x) return lhs.first.x < rhs.first.x;
                if (lhs.first.y != rhs.first.y) return lhs.first.y < rhs.first.y;
                return lhs.first.z < rhs.first.z;
            });
        constexpr float kCoincidentNudgeMeters = 0.01f;
        constexpr float kTwoPi = 6.28318530717958647692f;
        for (std::size_t first = 0; first < spots.size();) {
            std::size_t end = first + 1;
            while (end < spots.size() && spots[end].first == spots[first].first) {
                ++end;
            }
            const std::size_t count = end - first;
            if (count > 1) {
                for (std::size_t member = 0; member < count; ++member) {
                    const float angle = kTwoPi * static_cast<float>(member) /
                        static_cast<float>(count);
                    coincident_offsets.emplace_back(
                        spots[first + member].second,
                        glm::vec3{
                            std::cos(angle) * kCoincidentNudgeMeters,
                            0.0f,
                            std::sin(angle) * kCoincidentNudgeMeters});
                }
            }
            first = end;
        }
        std::sort(
            coincident_offsets.begin(),
            coincident_offsets.end(),
            [](const std::pair<NetId, glm::vec3>& lhs,
               const std::pair<NetId, glm::vec3>& rhs) {
                return lhs.first < rhs.first;
            });
    }

    std::vector<BufferedMovementResult> buffered;
    buffered.reserve(actors.size());
    for (const entt::entity entity : actors) {
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        const Transform& transform = view.get<Transform>(entity);
        const Velocity& current_velocity = view.get<Velocity>(entity);
        // Cleared in place, not just on the copy: an actor this loop skips
        // never has its MovementState written back, and must not go on
        // replicating the last motion it made.
        view.get<MovementState>(entity).has_made_good_velocity = false;
        view.get<MovementState>(entity).sprinting = false;
        MovementState next_movement = view.get<MovementState>(entity);
        next_movement.landed_this_tick = false;
        next_movement.hovering = false;
        // A rider goes where its mount does (settle_riders).
        if (next_movement.controller_type ==
                MovementState::ControllerType::kNone ||
            world.registry().all_of<Riding>(entity)) {
            continue;
        }
        const ColliderInstance* collider =
            find_by_key(movement_colliders, identity.net_id);
        if (collider == nullptr ||
            collider->collider_template_id !=
                next_movement.movement_collider_template_id) {
            continue;
        }

        glm::vec3 desired_horizontal{
            current_velocity.linear.x, 0.0f, current_velocity.linear.z};
        const QueuedInput* movement_input =
            find_by_key(latest_input_by_net_id, identity.net_id);
        if (movement_input == nullptr &&
            world.registry().all_of<PlayerTag>(entity)) {
            movement_input =
                find_by_key(latest_input_by_owner, identity.owner_peer);
        }
        // A knockback lives in Velocity, and this is the line that would
        // otherwise redefine the horizontal half of it from input every tick.
        // While the lockout stands, desired_horizontal keeps the value it was
        // seeded with -- the actor's current horizontal velocity -- so the
        // impulse carries instead of being overwritten one tick later.
        const ImpulseLockout* impulse_lockout =
            world.registry().try_get<ImpulseLockout>(entity);
        const bool impulse_locked = impulse_lockout != nullptr &&
            current_tick < impulse_lockout->until_tick;
        // A leap is held the same way, for the same reason: the controller
        // keeps steering at its target the whole flight.
        const LeapLockout* leap_lockout =
            world.registry().try_get<LeapLockout>(entity);
        const bool leap_locked = leap_lockout != nullptr &&
            current_tick < leap_lockout->until_tick;
        // A charge is held like a knockback, but on the ground and at one
        // speed: the authority runs it, whatever the controller asks for.
        const ChargeLockout* charge =
            world.registry().try_get<ChargeLockout>(entity);
        glm::vec3 input_move{0.0f};
        bool wants_sprint = false;
        // What moved it, for the slip below: its own input, or a charge.
        bool moved_by_input = false;
        bool moved_by_charge = false;
        // A slip (docs/SLIP_SPRINT_STAMINA_PLAN.md §4): the status's terms,
        // and the actor's meter and slide.
        const ActiveStatusEffect* slip_status = active_slip(world, entity);
        SlipState* slip = slip_status != nullptr
            ? &world.registry().get_or_emplace<SlipState>(entity)
            : world.registry().try_get<SlipState>(entity);
        const Health* health = world.registry().try_get<Health>(entity);
        const bool dead =
            health != nullptr && health->max_hp > 0u && health->hp == 0u;
        if (dead) {
            // The dead do not move themselves: ahead of the lockout, because
            // death clears the knockback that killed it. Gravity still runs, so
            // a body killed in the air comes down where it will revive from.
            desired_horizontal = glm::vec3{0.0f};
        } else if (world.registry().all_of<Sheltered>(entity)) {
            // Inside a building: it stays where entering put it. Its input is
            // still read and acknowledged, so the client's prediction is not
            // left waiting on inputs the authority never processed.
            desired_horizontal = glm::vec3{0.0f};
        } else if (impulse_locked && impulse_lockout->recovering) {
            // Down after a knockback that landed: rooted until it is up again,
            // however the controller is steering.
            desired_horizontal = glm::vec3{0.0f};
        } else if (impulse_locked || leap_locked) {
            // nothing: the seeded current-velocity horizontal stands. Ahead
            // of the stagger, so a hit that staggers a leaping actor does not
            // stop it dead in the air.
            // Its own jump is steered, unless something holds it that would
            // not let it walk either.
            if (impulse_locked && impulse_lockout->jump &&
                movement_input != nullptr &&
                !status_blocks_movement(world, entity) &&
                !is_staggered(world, entity, current_tick)) {
                desired_horizontal = steer_jump(
                    desired_horizontal,
                    movement_solver::input_move_to_world(movement_input->input),
                    impulse_lockout->jump_speed,
                    impulse_lockout->jump_air_acceleration,
                    fixed_delta_seconds);
            }
        } else if (status_blocks_movement(world, entity)) {
            // Downed by a status (paralysis, apply_block_movement): rooted
            // whatever the input or the AI asks. After the lockout test, so a
            // push still carries it (plan D11); a charge under way ends.
            desired_horizontal = glm::vec3{0.0f};
            if (charge != nullptr) {
                world.registry().remove<ChargeLockout>(entity);
                charge = nullptr;
            }
        } else if (is_staggered(world, entity, current_tick)) {
            // A stagger roots the actor. After the lockout test on purpose: a
            // hit that both knocks back and staggers keeps its knockback.
            // Unconditional on input, because an AI agent that submits none
            // would otherwise coast on whatever its controller last wrote.
            desired_horizontal = glm::vec3{0.0f};
            // And it stops a charge dead: a stagger is the counter to one.
            if (charge != nullptr) {
                world.registry().remove<ChargeLockout>(entity);
                charge = nullptr;
            }
        } else if (slip != nullptr && slip->locked) {
            // Falling, sliding, or down after the slide: neither input nor
            // its AI moves it. After the root and the stagger, which stop a
            // slide where it is; a charge it was on is over.
            desired_horizontal =
                movement_solver::slip_desired_horizontal(
                        *slip, fixed_delta_seconds, current_tick);
            if (charge != nullptr) {
                world.registry().remove<ChargeLockout>(entity);
                charge = nullptr;
            }
        } else if (charge != nullptr) {
            desired_horizontal = charge->velocity;
            moved_by_charge = true;
        } else if (movement_input != nullptr) {
            moved_by_input = true;
            input_move = movement_solver::input_move_to_world(movement_input->input);
            input_move.y = 0.0f;
            desired_horizontal = input_move * next_movement.speed_meters_per_second;
            // Run or sprint (docs/SLIP_SPRINT_STAMINA_PLAN.md §3.1): only
            // here, where the actor moves itself. Every branch above it --
            // dead, sheltered, knocked back, leaping, downed, staggered,
            // charging -- neither sprints nor pays for one.
            // A suspension (the water bubble) lets input through to here
            // and overrides it below; it does not sprint either.
            wants_sprint =
                next_movement.sprint_speed_meters_per_second > 0.0f &&
                (movement_input->input.buttons & InputButton_Sprint) != 0u &&
                glm::dot(input_move, input_move) > 1e-6f &&
                active_suspension(world, entity) == nullptr;
        } else if (world.registry().all_of<PlayerTag>(entity)) {
            desired_horizontal = glm::vec3{0.0f};
        }
        // Stamina runs every tick it has one, sprinting or not: what it does
        // not spend it gets back.
        if (Stamina* stamina = world.registry().try_get<Stamina>(entity);
            stamina != nullptr &&
            movement_solver::step_stamina(*stamina, wants_sprint)) {
            next_movement.sprinting = true;
            desired_horizontal = input_move *
                (next_movement.sprint_speed_meters_per_second *
                     next_movement.speed_multiplier +
                 next_movement.speed_additive);
        }
        if (slip != nullptr) {
            movement_solver::SlipRules rules;
            if (slip_status != nullptr) {
                rules.run_distance_meters = slip_status->slip_run_distance_meters;
                rules.slide_distance_meters = slip_status->slip_slide_distance_meters;
                rules.recover_ticks = slip_status->slip_recover_ticks;
                rules.fall_ticks = slip_status->slip_fall_ticks;
                rules.slide_ticks = slip_status->slip_slide_ticks;
                rules.immune_ticks = slip_status->slip_immune_ticks;
            }
            const bool counting = slip_status != nullptr &&
                static_cast<std::int32_t>(
                    current_tick -
                    (slip_status->applied_tick + slip_status->slip_grace_ticks)) >= 0;
            // Held in a suspension, its input does not move it (below).
            const bool suspended = active_suspension(world, entity) != nullptr;
            if (movement_solver::slip_check(
                    *slip,
                    slip_status != nullptr ? &rules : nullptr,
                    counting,
                    moved_by_input && !suspended,
                    next_movement.sprinting,
                    moved_by_charge && !suspended,
                    desired_horizontal,
                    fixed_delta_seconds,
                    current_tick)) {
                // It slips on this tick's own move: the fall starts now, or
                // with no fall the slide.
                desired_horizontal =
                    movement_solver::slip_desired_horizontal(
                        *slip, fixed_delta_seconds, current_tick);
                next_movement.sprinting = false;
                if (charge != nullptr) {
                    world.registry().remove<ChargeLockout>(entity);
                    charge = nullptr;
                }
            }
            if (slip_status == nullptr && !slip->locked) {
                world.registry().remove<SlipState>(entity);
                slip = nullptr;
            }
        }

        BufferedMovementResult result{};
        result.entity = entity;
        result.net_id = identity.net_id;
        result.owner_peer = identity.owner_peer;
        result.position = transform.position;
        result.velocity = current_velocity.linear;
        result.movement = next_movement;
        const bool was_grounded = next_movement.ground_state ==
            MovementState::GroundState::kGrounded;

        // A status suspension owns the actor outright: no input, no gravity,
        // no controller of its own -- only the rise and the drift. The dead
        // are not held; they fall as the dead do.
        const ActiveStatusEffect* suspension =
            dead ? nullptr : active_suspension(world, entity);
        // A suspension takes the actor out of its charge for good.
        if (suspension != nullptr && charge != nullptr) {
            world.registry().remove<ChargeLockout>(entity);
            charge = nullptr;
        }
        const glm::vec3 suspended = suspension == nullptr
            ? glm::vec3{0.0f}
            : movement_solver::suspended_velocity(
                  suspension->suspend_rise_speed,
                  suspension->suspend_drift_velocity);
        if (suspension != nullptr &&
            next_movement.controller_type !=
                MovementState::ControllerType::kCharacter) {
            result.physics_finalized = true;
            result.position = step_suspended(
                *physics_world, *collider, transform, suspended,
                next_movement.movement_collision_mask, fixed_delta_seconds);
            result.velocity =
                (result.position - transform.position) / fixed_delta_seconds;
            result.movement.ground_state = MovementState::GroundState::kAirborne;
            result.movement.has_controller_height = false;
            result.movement.landed_this_tick = false;
            buffered.push_back(result);
            continue;
        }

        // A status hover (docs/PLAYER_HOVER_PLAN.md §2.1) moves a character
        // only when nothing ahead of it in that order does: not the dead, not
        // a sheltered occupant, not a suspension -- a character in one reaches
        // the character branch below too, so this has to say so itself -- and
        // not the drop after one or the recovery from its landing: those come
        // down and get up as any character does, and the hover lifts it again
        // after. Everything else -- input, a knockback's horizontal, a
        // stagger's stop -- is already in desired_horizontal.
        const ActiveStatusEffect* hover =
            next_movement.controller_type ==
                    MovementState::ControllerType::kCharacter &&
                !dead && !world.registry().all_of<Sheltered>(entity) &&
                suspension == nullptr &&
                !(impulse_locked &&
                  (impulse_lockout->free_fall || impulse_lockout->recovering))
            ? active_hover(world, entity)
            : nullptr;

        if (next_movement.controller_type ==
                MovementState::ControllerType::kHover &&
            impulse_locked && impulse_lockout->free_fall) {
            result.physics_finalized = true;
            const FreeFallStep fall = step_free_fall(
                *physics_world, *collider, transform,
                glm::vec3{desired_horizontal.x, current_velocity.linear.y,
                          desired_horizontal.z},
                next_movement, fixed_delta_seconds);
            result.position = fall.position;
            result.velocity = fall.velocity;
            if (fall.landed) {
                // Grounded for this one tick, so the landing reads as one --
                // landed_this_tick, the lockout's release, ActorLanded -- and
                // step_hover lifts it off again from the next.
                result.movement.ground_state = MovementState::GroundState::kGrounded;
                result.movement.ground_normal = fall.ground.normal;
                result.movement.supporting_entity_net_id =
                    fall.ground.identity.entity_net_id;
                result.movement.supporting_collider_id =
                    fall.ground.identity.collider_id;
            } else {
                result.movement.ground_state = MovementState::GroundState::kAirborne;
            }
        } else if (next_movement.controller_type ==
            MovementState::ControllerType::kHover) {
            result.physics_finalized = true;
            result.position = step_hover(
                *physics_world,
                *collider,
                transform,
                desired_horizontal,
                next_movement,
                fixed_delta_seconds);
            result.velocity = fixed_delta_seconds > 0.0f
                ? (result.position - transform.position) / fixed_delta_seconds
                : glm::vec3{0.0f};
            result.movement.ground_state = MovementState::GroundState::kAirborne;
        } else if (next_movement.controller_type ==
                MovementState::ControllerType::kCharacter &&
            is_idle_on_static_ground(
                world, entity, identity, transform, current_velocity,
                next_movement, desired_horizontal, was_grounded, dead,
                suspension != nullptr || hover != nullptr || charge != nullptr ||
                    impulse_locked || leap_locked,
                has_coincident_offset(coincident_offsets, identity.net_id),
                current_tick)) {
            // Stays exactly where it is, still standing on what it stood on.
            result.idle_skipped = true;
            result.physics_finalized = true;
            result.position = transform.position;
            result.velocity = glm::vec3{0.0f};
            if (stats != nullptr) {
                ++stats->character_idle_skip_count;
            }
        } else if (next_movement.controller_type ==
            MovementState::ControllerType::kCharacter) {
            const Clock::time_point start = Clock::now();
            movement_solver::CharacterMovementConfig config{};
            config.character_id = identity.net_id;
            config.shape = movement_shape(*collider);
            config.gravity = next_movement.gravity;
            if (leap_locked) {
                config.gravity.y = current_tick > leap_lockout->apex_tick
                    ? leap_lockout->fall_gravity_y
                    : leap_lockout->gravity_y;
            }
            config.max_slope_degrees = next_movement.max_slope_degrees;
            config.step_height = next_movement.step_height;
            config.ground_snap_distance = next_movement.ground_snap_distance;
            config.filter = movement_filter(
                identity.net_id,
                collider->collider_id,
                next_movement.movement_collision_mask);
            const auto rider = std::lower_bound(
                riders_by_mount.begin(),
                riders_by_mount.end(),
                std::pair<NetId, NetId>{identity.net_id, 0u});
            if (rider != riders_by_mount.end() && rider->first == identity.net_id) {
                config.filter.ignored_companion_net_id = rider->second;
            }
            if (actor_blocking_mode == KernelActorBlockingMode_Disabled) {
                // Limbs are struck out with the capsule, not separately: both
                // say "another actor's body blocks this one", so a session that
                // does not block actors must not stop anyone on a leg either.
                config.filter.collision_mask &= ~(
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kActorMovement) |
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kActorLimb));
            }
            if (slip != nullptr && slip->locked && slip->recover_until_tick == 0u) {
                // A slide goes through other actors: only the world stops it
                // (a wall, a rock, a ledge's edge). Blocked by a crowd, the
                // wall test in slip_after_step would end it where it started,
                // and a pack of agents would drop in place without a slide.
                config.filter.collision_mask &= ~(
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kActorMovement) |
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kActorLimb));
            }
            movement_solver::CharacterMovementState state{};
            state.position = transform.position;
            if (!coincident_offsets.empty()) {
                const auto nudge = std::lower_bound(
                    coincident_offsets.begin(),
                    coincident_offsets.end(),
                    identity.net_id,
                    [](const std::pair<NetId, glm::vec3>& entry, NetId wanted) {
                        return entry.first < wanted;
                    });
                if (nudge != coincident_offsets.end() &&
                    nudge->first == identity.net_id) {
                    state.position += nudge->second;
                }
            }
            // When procedural locomotion owns body height, the controller runs
            // off its own vertical anchor rather than the transform's y. They
            // are answers to different questions: the transform carries the
            // body, seated on the average of footholds spread across the whole
            // stance, while the capsule has to stay resting on the ground
            // directly beneath it. Feeding the body's height back in buries the
            // capsule by however far those two differ -- measured here as a
            // 10 s patrol collapsing from ~24 m to 2.4 m of travel, the actor
            // grinding against its own depenetration.
            if (next_movement.locomotion_owns_height &&
                next_movement.has_controller_height) {
                state.position.y = next_movement.controller_height;
            }
            state.rotation = transform.rotation;
            state.velocity = current_velocity.linear;
            state.ground_state = next_movement.ground_state ==
                    MovementState::GroundState::kGrounded
                ? physics::CharacterGroundState::kGrounded
                : next_movement.ground_state ==
                          MovementState::GroundState::kSteepGround
                    ? physics::CharacterGroundState::kSteepGround
                    : physics::CharacterGroundState::kAirborne;
            state.ground_normal = next_movement.ground_normal;
            std::string error;
            if (suspension != nullptr || hover != nullptr) {
                // Off the ground for good while held, so the controller never
                // follows a floor it is rising away from. A hover is the same:
                // it is never standing on what it holds its height above.
                state.ground_state = physics::CharacterGroundState::kAirborne;
            }
            const bool stepped = suspension != nullptr
                ? movement_solver::step_character_at_velocity(
                      *physics_world, config, suspended, fixed_delta_seconds,
                      &state, &error)
                : hover != nullptr
                ? movement_solver::step_character_at_velocity(
                      *physics_world, config,
                      glm::vec3{
                          desired_horizontal.x,
                          movement_solver::hover_vertical_velocity(
                              *physics_world, config.shape, config.filter,
                              state.position, state.rotation,
                              config.max_slope_degrees,
                              hover->hover_height_meters,
                              hover->hover_vertical_speed,
                              fixed_delta_seconds),
                          desired_horizontal.z},
                      fixed_delta_seconds, &state, &error)
                : movement_solver::step_character(
                      *physics_world, config, desired_horizontal,
                      fixed_delta_seconds, &state, &error);
            if (stepped && (suspension != nullptr || hover != nullptr)) {
                state.ground_state = physics::CharacterGroundState::kAirborne;
            }
            result.movement.hovering = stepped && hover != nullptr;
            if (stepped) {
                result.physics_finalized = true;
                result.position = state.position;
                result.velocity = state.velocity;
                // Remember where the capsule ended up before anything else
                // rewrites y, so the next tick resumes from the controller's own
                // answer. Kept unconditionally: an entity that later turns body
                // follow on then already has a usable anchor.
                result.movement.controller_height = state.position.y;
                result.movement.has_controller_height = true;
                result.movement.ground_normal = state.ground_normal;
                result.movement.supporting_entity_net_id =
                    state.supporting_identity.entity_net_id;
                result.movement.supporting_collider_id =
                    state.supporting_identity.collider_id;
                result.movement.ground_state =
                    state.ground_state ==
                            physics::CharacterGroundState::kGrounded
                        ? MovementState::GroundState::kGrounded
                        : state.ground_state ==
                                  physics::CharacterGroundState::kSteepGround
                            ? MovementState::GroundState::kSteepGround
                            : MovementState::GroundState::kAirborne;
                if (charge != nullptr) {
                    const glm::vec3 moved{
                        state.position.x - transform.position.x,
                        0.0f,
                        state.position.z - transform.position.z};
                    const float expected =
                        glm::length(charge->velocity) * fixed_delta_seconds;
                    if (glm::length(moved) < 0.5f * expected) {
                        result.charge_stop = classify_charge_block(
                            *physics_world,
                            *collider,
                            state.position,
                            transform.rotation,
                            charge->velocity,
                            next_movement.max_slope_degrees,
                            config.filter.collision_mask,
                            config.filter.ignored_companion_net_id,
                            fixed_delta_seconds);
                    }
                }
            }
            if (stats != nullptr) {
                ++stats->character_move_count;
                stats->character_move_cost_us += elapsed_us(start);
            }
        } else {
            result.physics_finalized = true;
            const bool kinematic = next_movement.controller_type ==
                MovementState::ControllerType::kKinematic;
            const Clock::time_point start = Clock::now();
            result.position = kinematic
                ? move_kinematic_horizontal(
                    *physics_world,
                    *collider,
                    transform,
                    desired_horizontal * fixed_delta_seconds,
                    next_movement.max_slope_degrees,
                    next_movement.movement_collision_mask)
                : transform.position + desired_horizontal * fixed_delta_seconds;
            result.velocity.x = desired_horizontal.x;
            result.velocity.z = desired_horizontal.z;

            bool placed_on_initial_ground = false;
            if (!next_movement.has_last_queried_position && !was_grounded) {
                glm::vec3 initial_probe_start = result.position;
                initial_probe_start.y += kInitialGroundingSearchDistance;
                const Clock::time_point initial_ground_start = Clock::now();
                GroundProbe initial_ground = probe_ground(
                    *physics_world,
                    *collider,
                    initial_probe_start,
                    transform.rotation,
                    kInitialGroundingSearchDistance * 2.0f,
                    next_movement.max_slope_degrees,
                    next_movement.movement_collision_mask,
                    true);
                if (stats != nullptr) {
                    ++stats->grounded_query_count;
                    stats->grounded_query_cost_us +=
                        elapsed_us(initial_ground_start);
                }
                if (initial_ground.walkable) {
                    result.position = initial_probe_start + glm::vec3{
                        0.0f,
                        -kInitialGroundingSearchDistance * 2.0f *
                            initial_ground.collision.fraction,
                        0.0f};
                    result.velocity.y = 0.0f;
                    result.movement.ground_state =
                        MovementState::GroundState::kGrounded;
                    result.movement.ground_normal =
                        initial_ground.collision.normal;
                    result.movement.supporting_entity_net_id =
                        initial_ground.collision.identity.entity_net_id;
                    result.movement.supporting_collider_id =
                        initial_ground.collision.identity.collider_id;
                    result.movement.last_queried_position = result.position;
                    result.movement.has_last_queried_position = true;
                    placed_on_initial_ground = true;
                }
            }

            const bool unchanged_grounded = was_grounded &&
                glm::dot(
                    result.position - transform.position,
                    result.position - transform.position) <=
                    0.00000001f &&
                next_movement.has_last_queried_position &&
                glm::dot(
                    transform.position - next_movement.last_queried_position,
                    transform.position - next_movement.last_queried_position) <=
                    0.00000001f;
            if (!placed_on_initial_ground &&
                (!unchanged_grounded || kinematic)) {
                const float probe_distance = was_grounded
                    ? next_movement.ground_snap_distance
                    : next_movement.ground_probe_distance;
                const Clock::time_point ground_start = Clock::now();
                GroundProbe ground = probe_ground(
                    *physics_world,
                    *collider,
                    result.position,
                    transform.rotation,
                    probe_distance,
                    next_movement.max_slope_degrees,
                    next_movement.movement_collision_mask);
                result.movement.last_queried_position = result.position;
                result.movement.has_last_queried_position = true;
                if (stats != nullptr) {
                    ++stats->grounded_query_count;
                    stats->grounded_query_cost_us += elapsed_us(ground_start);
                }
                if (ground.walkable) {
                    result.position.y -= probe_distance * ground.collision.fraction;
                    result.velocity.y = 0.0f;
                    result.movement.ground_state =
                        MovementState::GroundState::kGrounded;
                    result.movement.ground_normal = ground.collision.normal;
                    result.movement.supporting_entity_net_id =
                        ground.collision.identity.entity_net_id;
                    result.movement.supporting_collider_id =
                        ground.collision.identity.collider_id;
                } else {
                    result.movement.ground_state = ground.hit
                        ? MovementState::GroundState::kSteepGround
                        : MovementState::GroundState::kAirborne;
                }
            }

            if (result.movement.ground_state !=
                MovementState::GroundState::kGrounded) {
                result.velocity +=
                    next_movement.gravity * fixed_delta_seconds;
                const glm::vec3 vertical_displacement{
                    0.0f,
                    result.velocity.y * fixed_delta_seconds,
                    0.0f};
                if (vertical_displacement.y < 0.0f) {
                    const Clock::time_point landing_start = Clock::now();
                    GroundProbe landing = probe_ground(
                        *physics_world,
                        *collider,
                        result.position,
                        transform.rotation,
                        -vertical_displacement.y,
                        next_movement.max_slope_degrees,
                        next_movement.movement_collision_mask);
                    if (stats != nullptr) {
                        ++stats->grounded_query_count;
                        stats->grounded_query_cost_us +=
                            elapsed_us(landing_start);
                    }
                    if (landing.walkable) {
                        result.position.y +=
                            vertical_displacement.y * landing.collision.fraction;
                        result.velocity.y = 0.0f;
                        result.movement.ground_state =
                            MovementState::GroundState::kGrounded;
                        result.movement.ground_normal = landing.collision.normal;
                        result.movement.supporting_entity_net_id =
                            landing.collision.identity.entity_net_id;
                        result.movement.supporting_collider_id =
                            landing.collision.identity.collider_id;
                    } else {
                        result.position += vertical_displacement;
                    }
                } else {
                    result.position += vertical_displacement;
                }
            }
            const std::uint64_t cost = elapsed_us(start);
            if (stats != nullptr) {
                if (kinematic) {
                    ++stats->kinematic_move_count;
                    stats->kinematic_move_cost_us += cost;
                }
            }
        }

        const bool is_grounded = result.movement.ground_state ==
            MovementState::GroundState::kGrounded;
        result.movement.landed_this_tick = !was_grounded && is_grounded;
        buffered.push_back(result);
    }

    for (const BufferedMovementResult& result : buffered) {
        Transform& moved = world.registry().get<Transform>(result.entity);
        const glm::vec3 made_good = fixed_delta_seconds > 0.0f
            ? (result.position - moved.position) / fixed_delta_seconds
            : glm::vec3{0.0f};
        moved.position = result.position;
        world.registry().get<Velocity>(result.entity).linear = result.velocity;
        MovementState& stored = world.registry().get<MovementState>(result.entity);
        stored = result.movement;
        stored.made_good_velocity = made_good;
        stored.has_made_good_velocity = fixed_delta_seconds > 0.0f;
        stored.idle_anchor = result.position;
        stored.has_idle_anchor = true;
        // A skipped tick keeps what the last real step said.
        stored.idle_settled = result.idle_skipped
            ? stored.idle_settled
            : glm::length(made_good) * fixed_delta_seconds < kIdleSettledMeters;
        // Landing ends the lockout early: once the ground is back under the
        // actor, control belongs to whoever is driving it again. The tick
        // count is only the ceiling for a knockback that never lands -- and a
        // flat knockback on a grounded actor is precisely that, which is why
        // the landing release cannot fire on the arming tick.
        //
        // Unless the actor is authored to stay down: then landing turns the
        // lockout into its recovery instead -- rooted, still refusing new
        // actions, for recovery_ticks from here -- and only the count ends it.
        // Without that the controller had it walking the tick after it came
        // down, while the client was still playing it falling flat, which
        // reads as a body sliding along the ground.
        if (ImpulseLockout* lockout =
                world.registry().try_get<ImpulseLockout>(result.entity);
            lockout != nullptr) {
            const bool landed_from_it = !lockout->recovering &&
                result.movement.landed_this_tick &&
                current_tick > lockout->armed_tick;
            const KnockdownProfile* knockdown =
                world.registry().try_get<KnockdownProfile>(result.entity);
            if (lockout->jump) {
                // Its own jump: down is down, with nothing to get up from. On
                // the ground rather than landing on it, for the jump a ceiling
                // turned back within its first tick.
                if (current_tick >= lockout->until_tick ||
                    (is_on_ground(result.movement) &&
                     current_tick > lockout->armed_tick)) {
                    world.registry().remove<ImpulseLockout>(result.entity);
                }
            } else if (landed_from_it && knockdown != nullptr &&
                knockdown->recovery_ticks > 0u) {
                lockout->recovering = true;
                lockout->until_tick = current_tick + knockdown->recovery_ticks;
            } else if (current_tick >= lockout->until_tick || landed_from_it) {
                world.registry().remove<ImpulseLockout>(result.entity);
            }
        }
        // A slip's slide counts down by what the step made good, ends at a
        // wall or its distance into the recovery, and a slide that left the
        // ground falls on as a knockback, its horizontal speed kept
        // (docs/SLIP_SPRINT_STAMINA_PLAN.md §4.3).
        if (SlipState* slip = world.registry().try_get<SlipState>(result.entity);
            slip != nullptr && slip->locked) {
            const float traveled =
                glm::length(glm::vec3{made_good.x, 0.0f, made_good.z}) *
                fixed_delta_seconds;
            if (movement_solver::slip_after_step(
                    *slip,
                    traveled,
                    result.movement.ground_state ==
                        MovementState::GroundState::kGrounded,
                    fixed_delta_seconds,
                    current_tick) == movement_solver::SlipStepEnd::kLeftGround) {
                world.registry().emplace_or_replace<ImpulseLockout>(
                    result.entity,
                    ImpulseLockout{
                        current_tick + KERNEL_MAX_IMPULSE_LOCKOUT_TICKS,
                        current_tick,
                        false,
                        false,
                    });
            }
        }
        // A leap hands the actor back the tick it lands, with no recovery:
        // landing is where the move it chose ends. The ceiling covers a
        // flight a collision kept from coming down where it was solved to.
        if (const LeapLockout* leap =
                world.registry().try_get<LeapLockout>(result.entity);
            leap != nullptr &&
            ((result.movement.landed_this_tick && current_tick > leap->armed_tick) ||
             current_tick >= leap->until_tick)) {
            world.registry().remove<LeapLockout>(result.entity);
        }
        // A charge ends where it was stopped, or on its last step. Run into
        // the static world, the charger staggers itself, as if its meter had
        // filled: inside its post-stagger immunity it only stops.
        if (const ChargeLockout* charge =
                world.registry().try_get<ChargeLockout>(result.entity);
            charge != nullptr &&
            (result.charge_stop != ChargeStop::kNone ||
             current_tick >= charge->until_tick)) {
            world.registry().remove<ChargeLockout>(result.entity);
            if (result.charge_stop == ChargeStop::kWorld) {
                if (const StaggerProfile* profile =
                        world.registry().try_get<StaggerProfile>(result.entity);
                    profile != nullptr) {
                    (void)apply_stagger(
                        world,
                        result.net_id,
                        0u,
                        profile->threshold,
                        0u,
                        current_tick,
                        events);
                }
            }
        }
        if (result.physics_finalized &&
            physics_finalized_actor_net_ids != nullptr) {
            physics_finalized_actor_net_ids->push_back(result.net_id);
        }
        if (result.movement.landed_this_tick && events != nullptr) {
            events->push_back(KernelEvent{
                KernelEventType_ActorLanded,
                current_tick,
                result.net_id,
                result.owner_peer,
                static_cast<std::uint32_t>(result.movement.controller_type),
            });
        }
    }
}

namespace {

const ColliderInstance* find_movement_capsule(World& world, NetId net_id) {
    for (const ColliderInstance& candidate :
         world.collider_registry().instances()) {
        if (candidate.entity_net_id == net_id && candidate.lifetime_ticks == 0 &&
            candidate.enabled &&
            candidate.shape_type == ColliderShapeType::kCapsule &&
            (candidate.purpose_flags & KernelColliderPurpose_Movement) != 0u) {
            return &candidate;
        }
    }
    return nullptr;
}

}  // namespace

std::optional<float> ground_height_below(
    World& world,
    NetId net_id,
    const glm::vec3& position,
    const glm::quat& rotation,
    float max_distance,
    bool static_world_only) {
    physics::PhysicsWorld* physics_world = world.collision_world();
    const ColliderInstance* collider = physics_world == nullptr
        ? nullptr
        : find_movement_capsule(world, net_id);
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    const MovementState* movement = entity.has_value()
        ? world.registry().try_get<MovementState>(*entity)
        : nullptr;
    if (collider == nullptr || movement == nullptr || max_distance <= 0.0f) {
        return std::nullopt;
    }
    const GroundProbe ground = probe_ground(
        *physics_world, *collider, position, rotation, max_distance,
        movement->max_slope_degrees, movement->movement_collision_mask,
        static_world_only);
    if (!ground.hit) {
        return std::nullopt;
    }
    return position.y - max_distance * ground.collision.fraction;
}

bool leap_arc_clear(
    World& world,
    NetId net_id,
    const glm::vec3& from,
    const glm::vec3& to,
    const LeapArc& arc,
    const glm::quat& rotation,
    std::uint32_t airtime_ticks,
    float fixed_delta_seconds) {
    // Ticks between the samples the capsule is swept through. The arc bends
    // little over a tenth of a second, and a leap is armed at most once per
    // cooldown, so this is ~20 casts a leap.
    constexpr std::uint32_t kStrideTicks = 3u;
    physics::PhysicsWorld* physics_world = world.collision_world();
    const ColliderInstance* collider = physics_world == nullptr
        ? nullptr
        : find_movement_capsule(world, net_id);
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    const MovementState* movement = entity.has_value()
        ? world.registry().try_get<MovementState>(*entity)
        : nullptr;
    if (collider == nullptr || movement == nullptr || airtime_ticks == 0u) {
        return true;
    }
    physics::ShapeCastRequest request{};
    request.shape = movement_shape(*collider);
    request.rotation = rotation;
    request.filter = movement_filter(
        collider->entity_net_id, collider->collider_id,
        movement->movement_collision_mask);
    // Only what stays put: an actor in the way now has moved by the time the
    // arc reaches it, and the flight shoves past actors anyway.
    request.filter.collision_mask &=
        physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
        physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle);
    if (request.filter.collision_mask == 0u) {
        return true;
    }
    const float walkable_normal_y =
        std::cos(glm::radians(movement->max_slope_degrees));
    glm::vec3 at = from;
    for (std::uint32_t n = kStrideTicks;; n += kStrideTicks) {
        // The last segment ends on the destination itself, not on the tick
        // boundary after it, which is already below the floor it lands on.
        const bool last = n >= airtime_ticks;
        const glm::vec3 next = last
            ? to
            : turned_flight_position_at(
                  from, arc.launch, arc.gravity_y, arc.fall_gravity_y,
                  static_cast<float>(arc.rise_ticks) * fixed_delta_seconds,
                  fixed_delta_seconds,
                  static_cast<float>(n) * fixed_delta_seconds);
        request.start = at;
        request.displacement = next - at;
        for (const physics::CollisionHit& hit :
             physics_world->shape_cast_all(request)) {
            // Floors are where it may come down -- the one it leaves, the one
            // it lands on, a ledge top it drops onto early -- not what stops it.
            if (hit.normal.y >= walkable_normal_y) {
                continue;
            }
            // A face it is touching and moving away from or along.
            if (glm::dot(hit.normal, request.displacement) >= 0.0f) {
                continue;
            }
            return false;
        }
        if (last) {
            return true;
        }
        at = next;
    }
}

std::vector<std::pair<NetId, float>> settle_status_suspensions(
    World& world,
    std::uint32_t current_tick,
    float fixed_delta_seconds) {
    // How far below the drop looks for the floor it will land on. Past this
    // the lockout's ceiling is the fall time for this far, and a hover whose
    // lockout runs out over nothing holds the height it reached.
    constexpr float kDropProbeMeters = 50.0f;
    std::vector<entt::entity> held;
    for (const entt::entity entity : world.registry().view<HeldInSuspension>()) {
        held.push_back(entity);
    }
    // KERNEL_VISUAL_FLAG_DOWNED, raised every tick for the same reason the
    // suspension's flag is below: a game_server state write replaces the
    // flags wholesale.
    // Over every replicated entity, not only those with statuses: one whose
    // last status went away has to lose the flag too.
    for (const entt::entity entity : world.registry().view<ReplicationState>()) {
        ReplicationState& replication = world.registry().get<ReplicationState>(entity);
        if (status_blocks_movement(world, entity)) {
            replication.visual_flags |= kVisualFlagDowned;
        } else {
            replication.visual_flags &= ~kVisualFlagDowned;
        }
    }
    std::vector<std::pair<NetId, float>> drops;
    for (const entt::entity entity : held) {
        // Raised again every tick rather than once: a game_server state write
        // replaces the flags wholesale, and this runs after those commands.
        ReplicationState& replication =
            world.registry().get_or_emplace<ReplicationState>(entity);
        if (active_suspension(world, entity) != nullptr) {
            replication.visual_flags |= kVisualFlagSuspended;
            continue;
        }
        replication.visual_flags &= ~kVisualFlagSuspended;
        world.registry().remove<HeldInSuspension>(entity);
        const Health* health = world.registry().try_get<Health>(entity);
        const MovementState* movement = world.registry().try_get<MovementState>(entity);
        Velocity* velocity = world.registry().try_get<Velocity>(entity);
        const Transform* transform = world.registry().try_get<Transform>(entity);
        // The dead fall as the dead do, and a revive puts the body down where
        // it stands: neither has a drop to arm.
        if ((health != nullptr && health->max_hp > 0u && health->hp == 0u) ||
            movement == nullptr || velocity == nullptr || transform == nullptr ||
            movement->ground_state == MovementState::GroundState::kGrounded ||
            !(movement->gravity.y < 0.0f)) {
            continue;
        }
        const NetId net_id = world.registry().get<NetworkIdentity>(entity).net_id;
        // Straight down: the drift ends with the bubble.
        velocity->linear = glm::vec3{0.0f};
        const float floor_y = ground_height_below(
                                  world, net_id, transform->position,
                                  transform->rotation, kDropProbeMeters)
                                  .value_or(transform->position.y - kDropProbeMeters);
        // The landing tick, and two past it for margin: landing releases it
        // anyway, so the count only matters for a drop that never lands.
        const std::uint32_t flight = knockback_flight_ticks(
            transform->position, glm::vec3{0.0f}, movement->gravity.y, floor_y,
            fixed_delta_seconds, KERNEL_MAX_IMPULSE_LOCKOUT_TICKS);
        ImpulseLockout lockout{current_tick + flight + 2u, current_tick};
        lockout.free_fall = true;
        world.registry().emplace_or_replace<ImpulseLockout>(entity, lockout);
        drops.emplace_back(net_id, floor_y);
    }
    return drops;
}

float available_lift(
    World& world,
    NetId net_id,
    const glm::vec3& position,
    const glm::quat& rotation,
    float lift) {
    // Room kept between the revived capsule's top and the ceiling above it, so
    // the follow camera, which sits above the head, is not inside the ceiling
    // (issue_20261204_144322: a death under a canopy ramp came back touching
    // its underside and the view was the inside of the deck).
    constexpr float kLiftHeadroomMeters = 3.0f;
    physics::PhysicsWorld* physics_world = world.collision_world();
    if (physics_world == nullptr || lift <= 0.0f) {
        return std::max(0.0f, lift);
    }
    const ColliderInstance* collider = find_movement_capsule(world, net_id);
    if (collider == nullptr) {
        return lift;
    }
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    const MovementState* movement = entity.has_value()
        ? world.registry().try_get<MovementState>(*entity)
        : nullptr;
    physics::ShapeCastRequest request{};
    request.shape = movement_shape(*collider);
    request.start = position;
    request.rotation = rotation;
    request.displacement = glm::vec3{0.0f, lift, 0.0f};
    request.filter = movement_filter(
        net_id,
        collider->collider_id,
        movement == nullptr ? 0u : movement->movement_collision_mask);
    // Only the world is a ceiling. An actor over the body -- a giant's legs and
    // capsule standing on the corpse -- moves on, and counting it took the
    // whole lift away: the player came back exactly where it died.
    request.filter.collision_mask &=
        physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
        physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle);

    // The lift at which the capsule's top meets something facing down. Only
    // what faces down blocks a rise: the ground the body lies on is touching
    // the capsule too, with its normal pointing the other way.
    const auto first_ceiling = [&](float from, float span) {
        physics::ShapeCastRequest up = request;
        up.start = position + glm::vec3{0.0f, from, 0.0f};
        up.displacement = glm::vec3{0.0f, span, 0.0f};
        float clear = span;
        for (const physics::CollisionHit& hit : physics_world->shape_cast_all(up)) {
            if (hit.normal.y < -0.0001f) {
                clear = std::min(clear, hit.fraction * span);
            }
        }
        return clear;
    };
    const float ceiling = first_ceiling(0.0f, lift);
    if (ceiling >= lift) {
        return lift;
    }

    // Something is overhead: come back above all of it. The highest surface
    // over the spot is found by casting down from far above; the body starts
    // the whole lift up, or 3 m over that surface when it is higher, and falls
    // onto the top deck like any revive under open sky. The layer it lands on
    // may not be the one it died on (accepted by design, 2026-12-04).
    constexpr float kOverheadSearchMeters = 300.0f;
    physics::ShapeCastRequest down = request;
    down.start = position + glm::vec3{0.0f, kOverheadSearchMeters, 0.0f};
    const float span = kOverheadSearchMeters - ceiling;
    down.displacement = glm::vec3{0.0f, -span, 0.0f};
    float highest = -1.0f;
    for (const physics::CollisionHit& hit : physics_world->shape_cast_all(down)) {
        // Fraction 0 is the cast starting inside something, not a surface.
        if (hit.normal.y > 0.0001f && hit.fraction > 0.0f) {
            highest = std::max(highest, kOverheadSearchMeters - hit.fraction * span);
        }
    }
    if (highest > ceiling) {
        return std::max(lift, highest + kLiftHeadroomMeters);
    }

    // No top found (nothing up-facing over the ceiling within the search):
    // stay under the ceiling with the camera's room kept, or no lift at all
    // when there is less than that.
    return std::max(0.0f, ceiling - kLiftHeadroomMeters);
}

namespace {

// The world box around a box collider placed at `position` under `rotation`.
ColliderWorldBounds placed_box_bounds(
    const glm::vec3& position,
    const glm::quat& rotation,
    const glm::vec3& local_center,
    const glm::vec3& half_extents) {
    const glm::mat3 axes = glm::mat3_cast(rotation);
    glm::vec3 extent{0.0f};
    for (int column = 0; column < 3; ++column) {
        extent += glm::abs(axes[column]) * half_extents[column];
    }
    return ColliderWorldBounds{position + rotation * local_center, extent};
}

// Whether a box so placed would cover some other entity's trigger volume.
// Trigger volumes are no bodies, so the physics queries that keep a placed
// prop clear of walls never see them: a portal set down over another
// portal's gate, or an exit on another exit, would go unnoticed.
bool covers_trigger_volume(
    const World& world,
    NetId self,
    NetId spawner,
    const ColliderWorldBounds& bounds) {
    for (const ColliderInstance& other : world.collider_registry().instances()) {
        if (other.entity_net_id == self || other.entity_net_id == spawner ||
            !other.enabled ||
            other.purpose_flags != KernelColliderPurpose_Trigger) {
            continue;
        }
        const glm::vec3 apart = glm::abs(bounds.center - other.world_bounds.center);
        const glm::vec3 reach = bounds.half_extents + other.world_bounds.half_extents;
        if (apart.x < reach.x && apart.y < reach.y && apart.z < reach.z) {
            return true;
        }
    }
    return false;
}

}  // namespace

std::optional<glm::vec3> find_clear_spawn_spot(
    World& world,
    NetId net_id,
    const glm::vec3& position,
    const glm::vec3& direction,
    NetId spawner) {
    // The ground is looked for from a little above the contact point, so a
    // bottle that struck a wall partway up still finds the floor in front of
    // it, down to this far below.
    constexpr float kProbeAboveMeters = 0.5f;
    constexpr float kProbeBelowMeters = 4.0f;
    constexpr float kStandSkinMeters = 0.05f;
    constexpr float kBackStepMeters = 0.5f;
    constexpr int kBackSteps = 8;
    constexpr float kMinGroundNormalY = 0.7f;
    physics::PhysicsWorld* physics_world = world.collision_world();
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (physics_world == nullptr || !entity.has_value() ||
        !world.registry().all_of<Transform>(*entity)) {
        return std::nullopt;
    }
    const ColliderInstance* volume = nullptr;
    // A trigger volume is no body, but where it reaches must be clear too: a
    // portal whose gate is in a wall cannot be walked into.
    const ColliderInstance* trigger = nullptr;
    for (const ColliderInstance& candidate :
         world.collider_registry().instances()) {
        if (candidate.entity_net_id != net_id ||
            (candidate.shape_type != ColliderShapeType::kAabb &&
             candidate.shape_type != ColliderShapeType::kOrientedBox)) {
            continue;
        }
        if (volume == nullptr &&
            (candidate.purpose_flags & KernelColliderPurpose_Hit) != 0u) {
            volume = &candidate;
        } else if (trigger == nullptr &&
                   candidate.purpose_flags == KernelColliderPurpose_Trigger) {
            trigger = &candidate;
        }
    }
    if (volume == nullptr) {
        return std::nullopt;
    }
    const glm::quat rotation = world.registry().get<Transform>(*entity).rotation;
    physics::CollisionShapeDescriptor shape{};
    shape.type = physics::CollisionShapeType::kBox;
    shape.half_extents = volume->half_extents;
    shape.local_center = volume->local_center;
    physics::CollisionQueryFilter filter{};
    filter.collision_mask =
        physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
        physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle);
    // Its own volume is a static obstacle too.
    filter.ignored_entity_net_id = net_id;
    glm::vec3 back{-direction.x, 0.0f, -direction.z};
    const float back_length = std::sqrt(back.x * back.x + back.z * back.z);
    back = back_length > 0.0001f ? back / back_length : glm::vec3{0.0f};
    for (int step = 0; step <= kBackSteps; ++step) {
        if (step > 0 && back == glm::vec3{0.0f}) {
            break;
        }
        const glm::vec3 above =
            position + back * (kBackStepMeters * static_cast<float>(step)) +
            glm::vec3{0.0f, kProbeAboveMeters, 0.0f};
        physics::ShapeCastRequest down{};
        down.shape = shape;
        down.start = above;
        down.rotation = rotation;
        down.displacement =
            glm::vec3{0.0f, -(kProbeAboveMeters + kProbeBelowMeters), 0.0f};
        down.filter = filter;
        const auto not_spawner = [spawner](const physics::CollisionHit& hit) {
            return spawner == 0u || hit.identity.entity_net_id != spawner;
        };
        const std::vector<physics::CollisionHit> hits =
            physics_world->shape_cast_all(down);
        const auto ground = std::find_if(hits.begin(), hits.end(), not_spawner);
        // Starting inside something -- the wall it struck -- is reported at
        // once: back off further.
        if (ground == hits.end() || !(ground->fraction > 0.0f) ||
            ground->normal.y < kMinGroundNormalY) {
            continue;
        }
        const glm::vec3 stand = above +
            down.displacement * ground->fraction +
            glm::vec3{0.0f, kStandSkinMeters, 0.0f};
        physics::OverlapRequest clear{};
        clear.shape = shape;
        clear.position = stand;
        clear.rotation = rotation;
        clear.filter = filter;
        const std::vector<physics::CollisionHit> touching =
            physics_world->overlap_all(clear);
        bool trigger_clear = true;
        if (trigger != nullptr) {
            physics::OverlapRequest reach = clear;
            reach.shape.half_extents = trigger->half_extents;
            reach.shape.local_center = trigger->local_center;
            const std::vector<physics::CollisionHit> reached =
                physics_world->overlap_all(reach);
            trigger_clear =
                std::none_of(reached.begin(), reached.end(), not_spawner);
        }
        // Nor over another prop's trigger volume -- another portal's gate.
        if (trigger_clear &&
            (covers_trigger_volume(
                 world, net_id, spawner,
                 placed_box_bounds(stand, rotation, volume->local_center,
                                   volume->half_extents)) ||
             (trigger != nullptr &&
              covers_trigger_volume(
                  world, net_id, spawner,
                  placed_box_bounds(stand, rotation, trigger->local_center,
                                    trigger->half_extents))))) {
            trigger_clear = false;
        }
        if (trigger_clear &&
            std::none_of(touching.begin(), touching.end(), not_spawner)) {
            return stand - glm::vec3{0.0f, kStandSkinMeters, 0.0f};
        }
    }
    return std::nullopt;
}

std::optional<glm::vec3> find_clear_exit_spot(
    World& world,
    NetId net_id,
    const glm::vec3& destination,
    const glm::vec3& forward) {
    constexpr int kSideSteps = 8;
    constexpr float kGapMeters = 0.5f;
    constexpr float kSkinMeters = 0.05f;
    // The destination's height is a hint: the ground is looked for from this
    // far above it down to this far below. Not further up, or a platform or
    // roof over the spot would take the exit.
    constexpr float kProbeAboveMeters = 5.0f;
    constexpr float kProbeBelowMeters = 10.0f;
    constexpr float kMinGroundNormalY = 0.7f;
    // An exit facing this steeply down drops its arrivals from where it was
    // authored; it is not set on the ground.
    constexpr float kDropForwardY = 0.7f;
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (!entity.has_value() || !world.registry().all_of<Transform>(*entity)) {
        return std::nullopt;
    }
    const ColliderInstance* footprint = nullptr;
    for (const ColliderInstance& candidate : world.collider_registry().instances()) {
        if (candidate.entity_net_id == net_id &&
            candidate.purpose_flags == KernelColliderPurpose_Trigger &&
            (candidate.shape_type == ColliderShapeType::kAabb ||
             candidate.shape_type == ColliderShapeType::kOrientedBox)) {
            footprint = &candidate;
            break;
        }
    }
    if (footprint == nullptr) {
        return std::nullopt;
    }
    // The footprint is the room an arrival needs, so it stands upright,
    // turned to the arrivals' heading, whatever the exit prop's own rotation:
    // a hatch the server lays flat or hangs face down
    // (Kernel_ServerCreatePortalWithExitRotation) still has its origin set on
    // the ground, not lifted by its pitched footprint. Without such a rotation
    // the prop was turned to this heading anyway.
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    if (const glm::vec3 heading{forward.x, 0.0f, forward.z}; glm::dot(heading, heading) > 0.000001f) {
        rotation = glm::angleAxis(std::atan2(heading.x, heading.z), glm::vec3{0.0f, 1.0f, 0.0f});
    }
    // Sideways from the way arrivals face, so exits stand in a row across
    // it rather than in each other's way.
    glm::vec3 level{forward.x, 0.0f, forward.z};
    glm::vec3 side{1.0f, 0.0f, 0.0f};
    if (glm::dot(level, level) > 0.000001f) {
        level = glm::normalize(level);
        side = glm::vec3{level.z, 0.0f, -level.x};
    }
    const bool grounded = std::abs(forward.y) < kDropForwardY;
    const ColliderWorldBounds at_destination = placed_box_bounds(
        destination, rotation, footprint->local_center, footprint->half_extents);
    const float step =
        2.0f * std::max(at_destination.half_extents.x, at_destination.half_extents.z) +
        kGapMeters;
    physics::PhysicsWorld* physics_world = world.collision_world();
    physics::CollisionQueryFilter filter{};
    filter.collision_mask =
        physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
        physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle);
    filter.ignored_entity_net_id = net_id;
    physics::CollisionShapeDescriptor shape{};
    shape.type = physics::CollisionShapeType::kBox;
    shape.half_extents = footprint->half_extents;
    shape.local_center = footprint->local_center;

    // Where the footprint comes to rest on the ground below `spot`: on the
    // highest ground under it, so on a slope it never sinks into the uphill
    // side. nullopt when it starts inside something or finds no ground.
    const auto ground_under = [&](const glm::vec3& spot) -> std::optional<glm::vec3> {
        if (physics_world == nullptr) {
            return std::nullopt;
        }
        physics::ShapeCastRequest down{};
        down.shape = shape;
        down.start = spot + glm::vec3{0.0f, kProbeAboveMeters, 0.0f};
        down.rotation = rotation;
        down.displacement = glm::vec3{0.0f, -(kProbeAboveMeters + kProbeBelowMeters), 0.0f};
        down.filter = filter;
        const std::vector<physics::CollisionHit> hits = physics_world->shape_cast_all(down);
        if (hits.empty() || !(hits.front().fraction > 0.0f) ||
            hits.front().normal.y < kMinGroundNormalY) {
            return std::nullopt;
        }
        return down.start + down.displacement * hits.front().fraction;
    };

    for (int index = 0; index <= 2 * kSideSteps; ++index) {
        // 0, +1, -1, +2, -2, ...: nearest the destination first.
        const int slot = (index + 1) / 2 * (index % 2 == 1 ? 1 : -1);
        glm::vec3 spot = destination + side * (step * static_cast<float>(slot));
        if (grounded) {
            const std::optional<glm::vec3> ground = ground_under(spot);
            if (!ground.has_value()) {
                continue;
            }
            spot = *ground;
        }
        const glm::vec3 lifted = spot + glm::vec3{0.0f, kSkinMeters, 0.0f};
        if (covers_trigger_volume(
                world, net_id, 0u,
                placed_box_bounds(lifted, rotation, footprint->local_center,
                                  footprint->half_extents))) {
            continue;
        }
        if (physics_world != nullptr) {
            physics::OverlapRequest clear{};
            clear.shape = shape;
            clear.position = lifted;
            clear.rotation = rotation;
            clear.filter = filter;
            if (!physics_world->overlap_all(clear).empty()) {
                continue;
            }
        }
        return spot;
    }
    // Nowhere clear: on the ground under the destination all the same, beside
    // another exit if it must be. An arrival may share a spot; it must never
    // be put inside the terrain.
    return grounded ? ground_under(destination) : std::nullopt;
}

std::optional<glm::vec3> find_clear_standing_spot(
    World& world,
    NetId net_id,
    const glm::vec3& center,
    float footprint_radius,
    const glm::vec3& preferred_direction) {
    // The ground is looked for from this far above the building's base down to
    // this far below it, which covers a building on a slope or a step.
    constexpr float kProbeAboveMeters = 2.0f;
    constexpr float kProbeBelowMeters = 3.0f;
    // Stood this far off the ground it was found on, so the clear test is not
    // failed by the very ground the capsule stands on.
    constexpr float kStandSkinMeters = 0.05f;
    constexpr int kHeadings = 8;
    constexpr int kRings = 2;
    constexpr float kRingStepMeters = 1.0f;
    // Steeper than this is a wall's top edge or a slope the actor slides off.
    constexpr float kMinGroundNormalY = 0.7f;
    constexpr float kFootprintMarginMeters = 0.25f;
    physics::PhysicsWorld* physics_world = world.collision_world();
    if (physics_world == nullptr || !(footprint_radius >= 0.0f)) {
        return std::nullopt;
    }
    const ColliderInstance* collider = find_movement_capsule(world, net_id);
    if (collider == nullptr) {
        return std::nullopt;
    }
    const float ring_radius =
        footprint_radius + collider->radius + kFootprintMarginMeters;
    const std::uint32_t static_world_mask =
        physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
        physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle);
    const float preferred_length = std::sqrt(
        preferred_direction.x * preferred_direction.x +
        preferred_direction.z * preferred_direction.z);
    const float base_angle = preferred_length > 0.0001f
        ? std::atan2(preferred_direction.z, preferred_direction.x)
        : 0.0f;
    const glm::quat upright{1.0f, 0.0f, 0.0f, 0.0f};
    for (int ring = 0; ring < kRings; ++ring) {
        const float radius =
            ring_radius + static_cast<float>(ring) * kRingStepMeters;
        for (int index = 0; index < kHeadings; ++index) {
            // 0, +1, -1, +2, -2, ...: fanning out from the preferred side.
            const int step = (index + 1) / 2 * ((index % 2) == 1 ? 1 : -1);
            const float angle = base_angle +
                static_cast<float>(step) * 6.28318530718f /
                    static_cast<float>(kHeadings);
            physics::ShapeCastRequest down{};
            down.shape = movement_shape(*collider);
            down.start = glm::vec3{
                center.x + std::cos(angle) * radius,
                center.y + kProbeAboveMeters,
                center.z + std::sin(angle) * radius};
            down.rotation = upright;
            down.displacement =
                glm::vec3{0.0f, -(kProbeAboveMeters + kProbeBelowMeters), 0.0f};
            down.filter = movement_filter(
                net_id, collider->collider_id, static_world_mask);
            const std::vector<physics::CollisionHit> hits =
                physics_world->shape_cast_all(down);
            // A cast that starts inside something reports it at once: the
            // heading runs into a wall or a block taller than the probe.
            if (hits.empty() || !(hits.front().fraction > 0.0f) ||
                hits.front().normal.y < kMinGroundNormalY) {
                continue;
            }
            const glm::vec3 stand = down.start +
                down.displacement * hits.front().fraction +
                glm::vec3{0.0f, kStandSkinMeters, 0.0f};
            physics::OverlapRequest clear{};
            clear.shape = movement_shape(*collider);
            clear.position = stand;
            clear.rotation = upright;
            clear.filter = movement_filter(
                net_id,
                collider->collider_id,
                static_world_mask |
                    physics::collision_layer_bit(
                        physics::CollisionLayer::kActorMovement));
            if (physics_world->overlap_all(clear).empty()) {
                return stand;
            }
        }
    }
    return std::nullopt;
}

void simulate_velocity_movement(World& world, float fixed_delta_seconds) {
    if (fixed_delta_seconds <= 0.0f) {
        return;
    }

    auto thrown_view = world.registry().view<
        Transform,
        Velocity,
        PropWorldMode,
        ThrownPropMotion>();
    for (const entt::entity entity : thrown_view) {
        if (thrown_view.get<PropWorldMode>(entity).mode !=
            PropMode::kInFlight) {
            continue;
        }
        Transform& transform = thrown_view.get<Transform>(entity);
        Velocity& velocity = thrown_view.get<Velocity>(entity);
        ThrownPropMotion& motion =
            thrown_view.get<ThrownPropMotion>(entity);
        motion.previous_position = transform.position;
        ++motion.age_ticks;
        const float elapsed_seconds =
            static_cast<float>(motion.age_ticks) * fixed_delta_seconds;
        transform.position = projectile_position_at(
            motion.spawn_position,
            motion.initial_velocity,
            motion.motion_model,
            motion.gravity,
            elapsed_seconds);
        velocity.linear = projectile_velocity_at(
            motion.initial_velocity,
            motion.motion_model,
            motion.gravity,
            elapsed_seconds);
    }

    auto view = world.registry().view<Transform, Velocity>();
    for (const entt::entity entity : view) {
        if (world.registry().all_of<MovementState>(entity) ||
            world.registry().all_of<ProjectileTag>(entity) ||
            world.registry().all_of<ThrownPropMotion>(entity)) {
            continue;
        }
        Transform& transform = view.get<Transform>(entity);
        const Velocity& velocity = view.get<Velocity>(entity);
        transform.position += velocity.linear * fixed_delta_seconds;
    }
}

glm::vec3 knockback_flight_position_at(
    const glm::vec3& origin,
    const glm::vec3& velocity,
    float gravity_y,
    float fixed_delta_seconds,
    float elapsed_seconds) {
    return glm::vec3{
        origin.x + velocity.x * elapsed_seconds,
        origin.y + velocity.y * elapsed_seconds +
            0.5f * gravity_y *
                (elapsed_seconds * elapsed_seconds +
                 elapsed_seconds * fixed_delta_seconds),
        origin.z + velocity.z * elapsed_seconds};
}

std::uint32_t knockback_flight_ticks(
    const glm::vec3& position,
    const glm::vec3& velocity,
    float gravity_y,
    float floor_y,
    float fixed_delta_seconds,
    std::uint32_t lockout_ticks) {
    if (lockout_ticks == 0u) {
        return 0u;
    }
    if (gravity_y < 0.0f && fixed_delta_seconds > 0.0f) {
        float before = position.y;
        for (std::uint32_t elapsed = 1u; elapsed < lockout_ticks; ++elapsed) {
            const float at = knockback_flight_position_at(
                position,
                velocity,
                gravity_y,
                fixed_delta_seconds,
                static_cast<float>(elapsed) * fixed_delta_seconds).y;
            if (before > floor_y && at <= floor_y) {
                return elapsed;
            }
            before = at;
        }
    }
    return lockout_ticks - 1u;
}

glm::vec3 leap_launch_velocity(
    const glm::vec3& from,
    const glm::vec3& to,
    std::uint32_t airtime_ticks,
    float gravity_y,
    float fixed_delta_seconds) {
    const float steps = static_cast<float>(airtime_ticks);
    const float flight_seconds = steps * fixed_delta_seconds;
    return glm::vec3{
        (to.x - from.x) / flight_seconds,
        (to.y - from.y) / (fixed_delta_seconds * (steps - 0.5f)) -
            gravity_y * fixed_delta_seconds * (steps + 0.5f) * 0.5f,
        (to.z - from.z) / flight_seconds};
}

LeapArc leap_arc(
    const glm::vec3& from,
    const glm::vec3& to,
    std::uint32_t airtime_ticks,
    std::uint32_t fall_ticks,
    float apex_meters,
    float gravity_y,
    float fixed_delta_seconds) {
    LeapArc arc{};
    arc.launch = leap_launch_velocity(
        from, to, airtime_ticks, gravity_y, fixed_delta_seconds);
    arc.gravity_y = gravity_y;
    arc.fall_gravity_y = gravity_y;
    arc.rise_ticks = airtime_ticks;
    if (fall_ticks == 0u) {
        return arc;
    }
    const float rise = apex_meters + std::max(0.0f, to.y - from.y);
    const float fall = apex_meters + std::max(0.0f, from.y - to.y);
    arc.rise_ticks = airtime_ticks - fall_ticks;
    const float up = static_cast<float>(arc.rise_ticks);
    const float down = static_cast<float>(fall_ticks) - 0.5f;
    const float step_squared = fixed_delta_seconds * fixed_delta_seconds;
    // Stopped dead after `up` steps: vy = -g*up*dt, which leaves the sum of
    // those steps at -g*dt^2*up(up-1)/2.
    arc.gravity_y = -2.0f * rise / (step_squared * up * (up - 1.0f));
    arc.launch.y = -arc.gravity_y * up * fixed_delta_seconds;
    // From rest, g*dt^2*n(n+1)/2 down after n steps.
    arc.fall_gravity_y = -2.0f * fall / (step_squared * down * (down + 1.0f));
    return arc;
}

std::uint32_t leap_airtime_ticks(
    float horizontal_distance,
    float height_difference,
    float apex_meters,
    float max_horizontal_speed,
    float gravity_y,
    float fixed_delta_seconds) {
    float seconds = 0.0f;
    if (apex_meters > 0.0f && gravity_y < 0.0f) {
        const float rise = apex_meters + std::max(0.0f, height_difference);
        const float fall = apex_meters + std::max(0.0f, -height_difference);
        seconds = std::sqrt(2.0f * rise / -gravity_y) +
            std::sqrt(2.0f * fall / -gravity_y);
    }
    if (max_horizontal_speed > 0.0f) {
        seconds = std::max(seconds, horizontal_distance / max_horizontal_speed);
    }
    const float ticks = std::ceil(seconds / fixed_delta_seconds);
    return ticks < 1.0f ? 1u : static_cast<std::uint32_t>(ticks);
}

glm::vec3 knockback_flight_velocity_at(
    const glm::vec3& velocity,
    float gravity_y,
    float elapsed_seconds) {
    return glm::vec3{
        velocity.x,
        velocity.y + gravity_y * elapsed_seconds,
        velocity.z};
}

glm::vec3 turned_flight_position_at(
    const glm::vec3& origin,
    const glm::vec3& velocity,
    float gravity_y,
    float fall_gravity_y,
    float turn_seconds,
    float fixed_delta_seconds,
    float elapsed_seconds) {
    if (elapsed_seconds <= turn_seconds) {
        return knockback_flight_position_at(
            origin, velocity, gravity_y, fixed_delta_seconds, elapsed_seconds);
    }
    return knockback_flight_position_at(
        knockback_flight_position_at(
            origin, velocity, gravity_y, fixed_delta_seconds, turn_seconds),
        knockback_flight_velocity_at(velocity, gravity_y, turn_seconds),
        fall_gravity_y,
        fixed_delta_seconds,
        elapsed_seconds - turn_seconds);
}

glm::vec3 turned_flight_velocity_at(
    const glm::vec3& velocity,
    float gravity_y,
    float fall_gravity_y,
    float turn_seconds,
    float elapsed_seconds) {
    if (elapsed_seconds <= turn_seconds) {
        return knockback_flight_velocity_at(velocity, gravity_y, elapsed_seconds);
    }
    return knockback_flight_velocity_at(
        knockback_flight_velocity_at(velocity, gravity_y, turn_seconds),
        fall_gravity_y,
        elapsed_seconds - turn_seconds);
}

namespace movement_solver {

bool teleport_destination(
    physics::PhysicsWorld& physics_world,
    const World& world,
    NetId net_id,
    const glm::vec3& direction,
    float distance,
    glm::vec3* destination) {
    const std::optional<entt::entity> entity = world.find_entity(net_id);
    if (destination == nullptr || !entity.has_value() ||
        !world.registry().all_of<Transform, MovementState>(*entity)) {
        return false;
    }
    const ColliderInstance* collider = nullptr;
    for (const ColliderInstance& candidate : world.collider_registry().instances()) {
        if (candidate.entity_net_id == net_id && candidate.lifetime_ticks == 0 &&
            candidate.enabled &&
            candidate.shape_type == ColliderShapeType::kCapsule &&
            (candidate.purpose_flags & KernelColliderPurpose_Movement) != 0u) {
            collider = &candidate;
            break;
        }
    }
    const glm::vec3 level{direction.x, 0.0f, direction.z};
    if (collider == nullptr || glm::dot(level, level) <= 0.000001f) {
        return false;
    }
    const Transform& transform = world.registry().get<Transform>(*entity);
    const MovementState& movement = world.registry().get<MovementState>(*entity);
    // The world, never another actor: a teleport passes a crowd, and lands where
    // the controller's own push-out separates it from whoever stands there.
    // A player barrier stops it only when it stops the actor's walk.
    const std::uint32_t authored = movement.movement_collision_mask == 0u
        ? physics::kMovementCollisionMask
        : movement.movement_collision_mask;
    const std::uint32_t mask = authored &
        (physics::collision_layer_bit(physics::CollisionLayer::kTerrain) |
         physics::collision_layer_bit(physics::CollisionLayer::kStaticObstacle) |
         physics::collision_layer_bit(physics::CollisionLayer::kPlayerBarrier));
    // Up first, as far as the ceiling allows, so ground rising along the way
    // -- a hill, a ramp -- does not stop it as a wall would; then across; then
    // down onto whatever is within reach below. Nothing there (it teleported off
    // a deck): it is left in the air, and falls.
    constexpr float kTeleportLiftMeters = 1.0f;
    constexpr float kTeleportDropReachMeters = 1.5f;
    glm::vec3 normal{0.0f};
    float travelled = 1.0f;
    const glm::vec3 lifted = sweep(
        physics_world, *collider, transform.position, transform.rotation,
        glm::vec3{0.0f, kTeleportLiftMeters, 0.0f}, mask, &normal, &travelled);
    const glm::vec3 across = sweep(
        physics_world, *collider, lifted, transform.rotation,
        glm::normalize(level) * distance, mask, &normal, &travelled);
    const float drop = (lifted.y - transform.position.y) + kTeleportDropReachMeters;
    const glm::vec3 landed = sweep(
        physics_world, *collider, across, transform.rotation,
        glm::vec3{0.0f, -drop, 0.0f}, mask, &normal, &travelled);
    *destination = travelled < 1.0f ? landed : across;
    return true;
}

}  // namespace movement_solver
}  // namespace network_example
