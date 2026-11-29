// An agent standing idle on static ground skips its character move
// (kIdleRefreshTicks in player_movement.cc), and wakes whenever a real step
// would have done something.
//
// The claims:
// - an idle agent skips 7 of every 8 moves and does not move;
// - taking the ground away drops it within one refresh period;
// - a teleport, a velocity (a knockback or a pull) and an overlapping body
//   each wake it at once, or within one refresh;
// - agents spawned into a wall or into each other end clear, then idle;
// - a player standing just as still is never skipped (its client predicts
//   every step, so the authority must run them too).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "kernel/src/kernel.h"
#include "physics/public/physics_world.h"
#include "simulation/public/simulation.h"

namespace {

using namespace network_example;

using network_example::physics::CollisionLayer;
using network_example::physics::CollisionObjectDescriptor;
using network_example::physics::CollisionObjectIdentity;
using network_example::physics::CollisionObjectKind;
using network_example::physics::CollisionShapeType;
using network_example::physics::PhysicsWorld;

void require_impl(bool condition, const char* text, int line) {
    if (!condition) {
        std::fprintf(stderr, "idle_agent_move_skip_test:%d: %s\n", line, text);
        std::abort();
    }
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr float kTick = 1.0f / 30.0f;
constexpr float kRadius = 0.35f;
// kIdleRefreshTicks in player_movement.cc.
constexpr int kRefresh = 8;
constexpr std::uint32_t kSlabColliderId = 100;

float horizontal(const glm::vec3& v) {
    return glm::length(glm::vec2{v.x, v.z});
}

struct Actor {
    NetId net_id = 0;
    entt::entity entity = entt::null;
    std::uint32_t movement_collider_id = 0;
};

// Actors on a 100 m slab whose top is y = 0 (static scene ground: no entity
// behind it), driven by the real movement solver, each with a movement body
// synced after every pass as the kernel does.
struct Fixture {
    Fixture() : engine(KernelConfig{}), world(engine.simulation_world()) {
        world.set_collision_world(&physics);
        CollisionObjectDescriptor slab{};
        slab.identity = CollisionObjectIdentity{
            0, kSlabColliderId, 0,
            CollisionObjectKind::kStaticObstacle,
            CollisionLayer::kStaticObstacle,
        };
        slab.shape.type = CollisionShapeType::kBox;
        slab.shape.half_extents = glm::vec3{50.0f, 0.5f, 50.0f};
        slab.position = glm::vec3{0.0f, -0.5f, 0.0f};
        std::string error;
        require(physics.upsert_object(slab, &error));
        tick = engine.current_tick();
    }

    std::size_t add(glm::vec3 feet, bool player = false) {
        Actor actor;
        actor.net_id = player ? world.spawn_player(1, feet) : world.spawn_enemy(feet);
        actor.entity = *world.find_entity(actor.net_id);
        MovementState& movement = world.registry().get<MovementState>(actor.entity);
        movement.speed_meters_per_second = 5.0f;
        movement.controller_type = MovementState::ControllerType::kCharacter;
        movement.movement_collider_template_id = 10;
        movement.gravity = glm::vec3{0.0f, -9.81f, 0.0f};
        movement.max_slope_degrees = 50.0f;
        movement.step_height = 0.4f;
        movement.ground_probe_distance = 0.25f;
        movement.ground_snap_distance = 0.5f;

        ColliderInstance collider{};
        collider.collider_template_id = 10;
        collider.owner_net_id = actor.net_id;
        collider.entity_net_id = actor.net_id;
        collider.entity_type = EntityType::kActor;
        collider.actor_type = player ? ActorType::kPlayer : ActorType::kAgent;
        collider.shape_type = ColliderShapeType::kCapsule;
        collider.purpose_flags = KernelColliderPurpose_Movement;
        collider.local_center = glm::vec3{0.0f, 0.9f, 0.0f};
        collider.world_center = feet + collider.local_center;
        collider.radius = kRadius;
        collider.capsule_half_height = 0.55f;
        const ColliderInstance& stored = world.collider_registry()
            .upsert_entity_collider(actor.net_id, 10, collider);
        movement.movement_collider_id = stored.collider_id;
        actor.movement_collider_id = stored.collider_id;
        actors.push_back(actor);
        return actors.size() - 1;
    }

    void sync_bodies() {
        for (const Actor& actor : actors) {
            const Transform& transform = world.registry().get<Transform>(actor.entity);
            CollisionObjectDescriptor object{};
            object.identity = CollisionObjectIdentity{
                actor.net_id, actor.movement_collider_id, 0,
                CollisionObjectKind::kActorMovement,
                CollisionLayer::kActorMovement,
            };
            object.shape.type = CollisionShapeType::kCapsule;
            object.shape.radius = kRadius;
            object.shape.capsule_half_height = 0.55f;
            object.position = transform.position + glm::vec3{0.0f, 0.9f, 0.0f};
            std::string error;
            require(physics.upsert_object(object, &error));
        }
    }

    // No input: nothing but the world moves anyone.
    void step(int steps) {
        for (int i = 0; i < steps; ++i) {
            sync_bodies();
            simulate_actor_movement(world, {}, kTick, tick, &events, &stats);
            ++tick;
        }
        sync_bodies();
    }

    glm::vec3 position(std::size_t index) const {
        return world.registry().get<Transform>(actors[index].entity).position;
    }
    Transform& transform(std::size_t index) {
        return world.registry().get<Transform>(actors[index].entity);
    }
    Velocity& velocity(std::size_t index) {
        return world.registry().get<Velocity>(actors[index].entity);
    }
    const MovementState& movement(std::size_t index) const {
        return world.registry().get<MovementState>(actors[index].entity);
    }

    PhysicsWorld physics;
    KernelEngine engine;
    World& world;
    std::vector<Actor> actors;
    std::uint32_t tick = 0;
    std::vector<KernelEvent> events;
    MovementSimulationStats stats{};
};

// Settles one agent onto the slab and resets the counters.
std::size_t settled_agent(Fixture& f, glm::vec3 feet = glm::vec3{0.0f, 0.0f, 0.0f}) {
    const std::size_t a = f.add(feet);
    f.step(30);
    require(f.movement(a).ground_state == MovementState::GroundState::kGrounded);
    f.stats = MovementSimulationStats{};
    return a;
}

void idle_agent_skips_and_stays() {
    Fixture f;
    const std::size_t a = settled_agent(f);
    const glm::vec3 before = f.position(a);
    f.step(kRefresh * 10);
    std::printf("idle: %llu moves, %llu skipped, moved %.6f m\n",
        static_cast<unsigned long long>(f.stats.character_move_count),
        static_cast<unsigned long long>(f.stats.character_idle_skip_count),
        glm::length(f.position(a) - before));
    require(f.stats.character_idle_skip_count == static_cast<std::uint64_t>(kRefresh * 10 - 10));
    require(f.stats.character_move_count == 10u);
    require(glm::length(f.position(a) - before) < 1e-4f);
    require(f.movement(a).ground_state == MovementState::GroundState::kGrounded);
    require(glm::length(f.velocity(a).linear) == 0.0f);
}

void ground_taken_away_drops_it_within_a_refresh() {
    Fixture f;
    const std::size_t a = settled_agent(f);
    require(f.physics.remove_object(kSlabColliderId));
    int fell_at = -1;
    for (int t = 0; t < kRefresh * 3 && fell_at < 0; ++t) {
        f.step(1);
        if (f.position(a).y < -0.01f) fell_at = t;
    }
    std::printf("ground removed: falling after %d ticks, y %.3f\n", fell_at, f.position(a).y);
    require(fell_at >= 0 && fell_at <= kRefresh);
    f.step(30);
    require(f.position(a).y < -1.0f);   // and it keeps falling: no skip in the air
}

// A bare transform write -- what an AI transform command does. A respawn or an
// authoritative teleport also marks the actor airborne, which stops the skip
// on its own; this one leaves the movement state saying "grounded", so only
// the anchor can notice. The step it wakes behaves as it always did (one tick
// with the stale ground state, then the fall).
void teleport_wakes_it_at_once() {
    Fixture f;
    const std::size_t a = settled_agent(f);
    f.transform(a).position = glm::vec3{5.0f, 3.0f, 0.0f};
    const std::uint64_t moves = f.stats.character_move_count;
    f.step(1);
    require(f.stats.character_move_count == moves + 1u);
    f.step(60);
    std::printf("teleport: landed at (%.3f, %.3f, %.3f)\n", f.position(a).x, f.position(a).y, f.position(a).z);
    require(std::fabs(f.position(a).y) < 0.05f);
    require(horizontal(f.position(a) - glm::vec3{5.0f, 0.0f, 0.0f}) < 0.05f);
}

void velocity_wakes_it_at_once() {
    Fixture f;
    const std::size_t a = settled_agent(f);
    f.velocity(a).linear = glm::vec3{3.0f, 0.0f, 0.0f};
    f.step(1);
    std::printf("velocity: moved %.3f m in one tick\n", f.position(a).x);
    require(f.position(a).x > 0.05f);
}

void overlapping_body_is_resolved_within_a_refresh() {
    Fixture f;
    const std::size_t a = settled_agent(f);
    // A second agent placed overlapping it by 0.4 m, as a spawn or a landing
    // would. The newcomer's own steps push it clear (measured: the idle one
    // never needed to move); the refresh step is there for the case where
    // nothing else is stepping.
    const std::size_t b = f.add(glm::vec3{0.3f, 0.0f, 0.0f});
    f.step(kRefresh * 4);
    const float gap = horizontal(f.position(a) - f.position(b));
    std::printf("overlap: gap %.3f m, idle agent at (%.3f, %.3f)\n", gap, f.position(a).x, f.position(a).z);
    require(gap >= 2.0f * kRadius - 0.05f);
}

// Spawned overlapping a static wall: it ends clear of it. Jolt resolves this
// overlap in one step, so the case does not depend on idle_settled; the case
// that does -- a grounding step at zero velocity followed by one more push --
// is guarded by //game_server:pull_grenade_test, which fails without it (a
// unit skipped part way stood 8.5 cm off and caught the bottle).
void spawned_into_a_wall_ends_clear() {
    Fixture f;
    CollisionObjectDescriptor wall{};
    wall.identity = CollisionObjectIdentity{
        0, 101, 0,
        CollisionObjectKind::kStaticObstacle,
        CollisionLayer::kStaticObstacle,
    };
    wall.shape.type = CollisionShapeType::kBox;
    wall.shape.half_extents = glm::vec3{1.0f, 2.0f, 1.0f};
    wall.position = glm::vec3{2.0f, 2.0f, 0.0f};   // face at x = 1
    std::string error;
    require(f.physics.upsert_object(wall, &error));
    const std::size_t a = f.add(glm::vec3{0.85f, 0.0f, 0.0f});   // 0.2 m into the face
    float last_x = 0.0f;
    for (int t = 0; t < 60; ++t) {
        f.step(1);
        last_x = f.position(a).x;
    }
    const float clearance = 1.0f - last_x;
    std::printf("wall: ended at x %.3f, clearance %.3f m (radius %.2f), %llu moves, %llu skipped\n", last_x,
        clearance, kRadius, static_cast<unsigned long long>(f.stats.character_move_count),
        static_cast<unsigned long long>(f.stats.character_idle_skip_count));
    require(clearance >= kRadius - 0.02f);
}

// Two agents spawned overlapping on the same tick: they come apart, symmetric
// about where they started, and are then skipped like any idle pair.
void spawned_overlapping_pair_comes_apart() {
    Fixture f;
    const std::size_t a = f.add(glm::vec3{0.0f, 0.0f, 0.0f});
    const std::size_t b = f.add(glm::vec3{0.3f, 0.0f, 0.0f});
    std::vector<float> ax, bx;
    for (int t = 0; t < 60; ++t) {
        f.step(1);
        ax.push_back(f.position(a).x);
        bx.push_back(f.position(b).x);
    }
    std::printf("pair: a %.4f b %.4f (moves %llu skipped %llu); per tick a:", ax.back(), bx.back(),
        static_cast<unsigned long long>(f.stats.character_move_count),
        static_cast<unsigned long long>(f.stats.character_idle_skip_count));
    for (int t = 0; t < 12; ++t) std::printf(" %.3f", ax[static_cast<std::size_t>(t)]);
    std::printf("\n");
    require(horizontal(f.position(a) - f.position(b)) >= 2.0f * kRadius - 0.05f);
    // Symmetric: each moved the same distance from the midpoint 0.15.
    require(std::fabs((0.15f - ax.back()) - (bx.back() - 0.15f)) < 0.01f);
}

void still_player_is_never_skipped() {
    Fixture f;
    const std::size_t p = f.add(glm::vec3{0.0f, 0.0f, 0.0f}, true);
    f.step(30);
    f.stats = MovementSimulationStats{};
    f.step(kRefresh * 4);
    std::printf("player: %llu moves, %llu skipped\n",
        static_cast<unsigned long long>(f.stats.character_move_count),
        static_cast<unsigned long long>(f.stats.character_idle_skip_count));
    require(f.stats.character_idle_skip_count == 0u);
    require(f.stats.character_move_count == static_cast<std::uint64_t>(kRefresh * 4));
    (void)p;
}

}  // namespace

int main() {
    idle_agent_skips_and_stays();
    ground_taken_away_drops_it_within_a_refresh();
    teleport_wakes_it_at_once();
    velocity_wakes_it_at_once();
    overlapping_body_is_resolved_within_a_refresh();
    spawned_into_a_wall_ends_clear();
    spawned_overlapping_pair_comes_apart();
    still_player_is_never_skipped();
    std::printf("idle_agent_move_skip_test passed\n");
    return 0;
}
