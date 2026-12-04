// apply_impulse's input lockout.
//
// A horizontal knockback used to be invisible on anything that steers itself.
// The impulse landed in Velocity correctly, and then the very next tick threw
// the horizontal half away again: player_movement rebuilds desired_horizontal
// from input for any actor that sent one, and EntityStateSystem::set_velocity
// overwrites all three axes for any AI controller that pushes a velocity every
// tick. Only the Y component survived, which is why knockback read as "pop up
// in place". lockout_ticks holds both of those off for a while.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/src/systems.h"

// reset_runtime_state is the only way to reach a running server engine without
// binding a socket, and it is private. command_queue_test.cc reaches it the
// same way; a port bind in a unit test is what made the sentry test flaky.
#define private public
#include "kernel/src/kernel.h"
#undef private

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
        std::fprintf(stderr, "impulse_lockout_test:%d: %s\n", line, text);
        std::abort();
    }
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr float kSpeed = 5.0f;
constexpr float kKnockbackX = 8.0f;

// ---------------------------------------------------------------------------
// The authoring path: a graph that authors lockout_ticks arms the component.
// ---------------------------------------------------------------------------

CompiledActionGraphBinding impulse_binding(std::uint32_t lockout_ticks) {
    CompiledActionGraphBinding binding;
    binding.event_type = TriggerEventType::kActivated;
    binding.graph.id = "apply_impulse";
    binding.graph.parameters = {
        {"target", std::monostate{}},
        {"strength", kKnockbackX},
        // A level blast: the radial direction out of an explosion at the
        // target's own height has essentially no Y, which is exactly the case
        // the lockout exists for -- the surviving axis used to be the ~zero one.
        {"direction", glm::vec3{1.0f, 0.0f, 0.0f}},
    };
    ActionApplyImpulseDefinition impulse;
    impulse.target_parameter = "target";
    impulse.strength_parameter = "strength";
    impulse.direction_parameter = "direction";
    impulse.lockout_ticks = lockout_ticks;
    binding.graph.actions = {impulse};
    binding.parameters = {
        {"target", EntityRefExpression{EntityRefSource::kEventTarget}},
    };
    return binding;
}

bool fire_impulse(
    KernelEngine& engine,
    NetId source,
    NetId target,
    std::uint32_t lockout_ticks,
    std::uint32_t request_id) {
    const TriggerEvent event{
        TriggerEventType::kActivated,
        source,
        source,
        target,
    };
    ActionExecutionProvenance provenance;
    provenance.request_id = request_id;
    provenance.server_tick = engine.current_tick();
    provenance.instigator = source;
    provenance.owner_peer = 1u;
    std::vector<ActionGraphCommand> commands;
    if (!evaluate_action_graph(
            impulse_binding(lockout_ticks),
            source,
            event,
            provenance,
            &commands,
            nullptr)) {
        return false;
    }
    require(commands.size() == 1u);
    return execute_action_graph_command_batch(
        engine,
        ActionGraphCommandBatch{
            event, provenance, request_id, std::move(commands)},
        0u);
}

void authored_lockout_ticks_arm_the_component() {
    KernelEngine engine(KernelConfig{});
    World& world = engine.simulation_world();
    const NetId source = world.spawn_player(1, glm::vec3{0.0f});
    const NetId target = world.spawn_enemy(glm::vec3{5.0f, 0.0f, 0.0f});
    const entt::entity target_entity = *world.find_entity(target);

    require(fire_impulse(engine, source, target, 12u, 1u));

    // The impulse itself still lands exactly as before.
    const Velocity& velocity = world.registry().get<Velocity>(target_entity);
    require(velocity.linear.x > kKnockbackX - 0.001f);
    require(velocity.linear.x < kKnockbackX + 0.001f);

    require(world.registry().all_of<ImpulseLockout>(target_entity));
    require(
        world.registry().get<ImpulseLockout>(target_entity).until_tick ==
        engine.current_tick() + 12u);
}

// The whole point of defaulting to zero: every template authored before this
// existed keeps behaving exactly as it did.
void an_impulse_without_lockout_ticks_arms_nothing() {
    KernelEngine engine(KernelConfig{});
    World& world = engine.simulation_world();
    const NetId source = world.spawn_player(1, glm::vec3{0.0f});
    const NetId target = world.spawn_enemy(glm::vec3{5.0f, 0.0f, 0.0f});
    const entt::entity target_entity = *world.find_entity(target);

    require(fire_impulse(engine, source, target, 0u, 1u));

    const Velocity& velocity = world.registry().get<Velocity>(target_entity);
    require(velocity.linear.x > kKnockbackX - 0.001f);
    require(!world.registry().all_of<ImpulseLockout>(target_entity));
}

// A second impulse mid-lockout re-arms from zero rather than extending the
// remainder, so a heavy hit is never shortened by a light one that preceded it.
void a_second_impulse_re_arms_the_full_duration() {
    KernelEngine engine(KernelConfig{});
    World& world = engine.simulation_world();
    const NetId source = world.spawn_player(1, glm::vec3{0.0f});
    const NetId target = world.spawn_enemy(glm::vec3{5.0f, 0.0f, 0.0f});
    const entt::entity target_entity = *world.find_entity(target);

    require(fire_impulse(engine, source, target, 4u, 1u));
    require(fire_impulse(engine, source, target, 30u, 2u));
    require(
        world.registry().get<ImpulseLockout>(target_entity).until_tick ==
        engine.current_tick() + 30u);
}

// ---------------------------------------------------------------------------
// The AI-controller seam: one gate for every controller, present and future.
// ---------------------------------------------------------------------------

void set_velocity_is_refused_while_the_lockout_stands() {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;
    KernelEngine engine(config);
    engine.reset_runtime_state(KernelMode_DedicatedServer);
    World& world = engine.simulation_world();
    const NetId agent = world.spawn_enemy(glm::vec3{0.0f});
    const entt::entity entity = *world.find_entity(agent);
    world.registry().get_or_emplace<Velocity>(entity).linear =
        glm::vec3{kKnockbackX, 3.0f, 0.0f};

    const EntityStateSystem entity_state;
    const KernelVec3 zero{0.0f, 0.0f, 0.0f};

    // This is what a sentry controller does every single tick.
    require(entity_state.set_velocity(engine, agent, zero));
    require(world.registry().get<Velocity>(entity).linear.x == 0.0f);

    // Armed: the same unconditional write is now refused outright, so the
    // controller does not have to know the rule.
    world.registry().get<Velocity>(entity).linear =
        glm::vec3{kKnockbackX, 3.0f, 0.0f};
    world.registry().emplace<ImpulseLockout>(
        entity, ImpulseLockout{engine.current_tick() + 5u});
    require(!entity_state.set_velocity(engine, agent, zero));
    require(world.registry().get<Velocity>(entity).linear.x == kKnockbackX);
    require(world.registry().get<Velocity>(entity).linear.y == 3.0f);

    // Expired: control goes straight back to the controller.
    world.registry().get<ImpulseLockout>(entity).until_tick =
        engine.current_tick();
    require(entity_state.set_velocity(engine, agent, zero));
    require(world.registry().get<Velocity>(entity).linear.x == 0.0f);
}

// ---------------------------------------------------------------------------
// The movement seam: input does not get to redefine the horizontal velocity.
// ---------------------------------------------------------------------------

struct MovementFixture {
    explicit MovementFixture(glm::vec3 spawn) : world(false) {
        world.set_collision_world(&physics);
        add_ground();
        actor = world.spawn_player(7, spawn);
        entity = *world.find_entity(actor);
        MovementState& movement = world.registry().get<MovementState>(entity);
        movement.speed_meters_per_second = kSpeed;
        movement.controller_type = MovementState::ControllerType::kCharacter;
        movement.movement_collider_template_id = 10;
        movement.gravity = glm::vec3{0.0f, -9.81f, 0.0f};
        movement.max_slope_degrees = 50.0f;
        movement.step_height = 0.4f;
        movement.ground_probe_distance = 0.25f;
        movement.ground_snap_distance = 0.5f;

        ColliderInstance collider{};
        collider.collider_template_id = 10;
        collider.owner_net_id = actor;
        collider.entity_net_id = actor;
        collider.entity_type = EntityType::kActor;
        collider.actor_type = ActorType::kPlayer;
        collider.shape_type = ColliderShapeType::kCapsule;
        collider.purpose_flags = KernelColliderPurpose_Movement;
        collider.local_center = glm::vec3{0.0f, 0.9f, 0.0f};
        collider.world_center = spawn + collider.local_center;
        collider.radius = 0.35f;
        collider.capsule_half_height = 0.55f;
        const ColliderInstance& stored =
            world.collider_registry().upsert_entity_collider(actor, 10, collider);
        movement.movement_collider_id = stored.collider_id;
        movement_collider_id = stored.collider_id;
        sync_body();
    }

    void add_ground() {
        CollisionObjectDescriptor object{};
        object.identity = CollisionObjectIdentity{
            0, 100, 0,
            CollisionObjectKind::kStaticObstacle,
            CollisionLayer::kStaticObstacle,
        };
        object.shape.type = CollisionShapeType::kBox;
        object.shape.half_extents = glm::vec3{50.0f, 0.5f, 50.0f};
        object.position = glm::vec3{0.0f, -0.5f, 0.0f};
        std::string error;
        require(physics.upsert_object(object, &error));
    }

    void sync_body() {
        const Transform& transform = world.registry().get<Transform>(entity);
        CollisionObjectDescriptor object{};
        object.identity = CollisionObjectIdentity{
            actor, movement_collider_id, 0,
            CollisionObjectKind::kActorMovement,
            CollisionLayer::kActorMovement,
        };
        object.shape.type = CollisionShapeType::kCapsule;
        object.shape.radius = 0.35f;
        object.shape.capsule_half_height = 0.55f;
        object.position = transform.position + glm::vec3{0.0f, 0.9f, 0.0f};
        std::string error;
        require(physics.upsert_object(object, &error));
    }

    // Every tick carries an input, which is what makes this the failing case:
    // a player holding a key, and equally every AI controller in the repo,
    // which all send exactly one input per tick on purpose.
    void tick_pushing_back() {
        KernelPlayerInput input{};
        input.move = KernelVec2{-1.0f, 0.0f};
        const std::vector<QueuedInput> inputs{
            QueuedInput{7, input, tick_index, 0, false, 0},
        };
        simulate_actor_movement(
            world, inputs, 1.0f / 30.0f, tick_index, &events, &stats);
        sync_body();
        ++tick_index;
    }

    // Exactly what the impulse handler does: velocity, forced airborne, and a
    // lockout armed on the current tick.
    void arm_lockout(std::uint32_t ticks, float launch_y = 0.0f) {
        world.registry().emplace_or_replace<ImpulseLockout>(
            entity, ImpulseLockout{tick_index + ticks, tick_index});
        world.registry().get<Velocity>(entity).linear =
            glm::vec3{kKnockbackX, launch_y, 0.0f};
        MovementState& movement = world.registry().get<MovementState>(entity);
        movement.ground_state = MovementState::GroundState::kAirborne;
        movement.has_controller_height = false;
    }

    bool grounded() const {
        return world.registry().get<MovementState>(entity).ground_state ==
            MovementState::GroundState::kGrounded;
    }

    float velocity_x() const {
        return world.registry().get<Velocity>(entity).linear.x;
    }

    bool locked() const {
        return world.registry().all_of<ImpulseLockout>(entity);
    }

    PhysicsWorld physics;
    World world;
    NetId actor = 0;
    entt::entity entity = entt::null;
    std::uint32_t movement_collider_id = 0;
    std::uint32_t tick_index = 1;
    std::vector<KernelEvent> events;
    MovementSimulationStats stats{};
};

void input_does_not_redefine_horizontal_velocity_during_lockout() {
    // High enough that the fall never reaches the ground inside the window --
    // landing is a separate release condition, tested below.
    MovementFixture fixture({0.0f, 40.0f, 0.0f});
    constexpr std::uint32_t kLockoutTicks = 6;
    fixture.arm_lockout(kLockoutTicks);

    // Without the lockout this is the bug: one tick of input and x is -5.
    for (std::uint32_t tick = 0; tick < kLockoutTicks; ++tick) {
        fixture.tick_pushing_back();
        require(fixture.velocity_x() > kKnockbackX - 0.001f);
        require(fixture.velocity_x() < kKnockbackX + 0.001f);
    }

    // The tick after the window belongs to input again, and the component is
    // reaped on the same tick it stops applying.
    fixture.tick_pushing_back();
    require(!fixture.locked());
    require(fixture.velocity_x() < -kSpeed + 0.001f);
    require(fixture.velocity_x() > -kSpeed - 0.001f);
}

void landing_releases_the_lockout_early() {
    // A real knockback arc off the ground, with a lockout ceiling far longer
    // than the flight, so only the landing can end it.
    MovementFixture fixture({0.0f, 0.05f, 0.0f});
    fixture.arm_lockout(300u, 6.0f);

    bool released = false;
    std::uint32_t ticks = 0;
    for (; ticks < 90 && !released; ++ticks) {
        fixture.tick_pushing_back();
        released = !fixture.locked();
    }
    require(released);
    require(fixture.grounded());
    // It flew first -- a release on the arming tick would be the bug below.
    require(ticks > 1);

    // And control is immediately back with whoever is driving.
    fixture.tick_pushing_back();
    require(fixture.velocity_x() < 0.0f);
}

// The regression this pairs with: applying an impulse forces the actor
// airborne, so a flat knockback on someone already standing re-lands during
// the very same movement step. If the landing release fired on the arming
// tick, the long horizontal knockback -- the case the split strength form
// exists to author -- would be released before it held anything off, and the
// next tick of input would erase it exactly as before the lockout existed.
void a_flat_knockback_on_a_grounded_actor_is_not_released_by_relanding() {
    MovementFixture fixture({0.0f, 0.0f, 0.0f});
    // Settle on the ground first, so the actor really is standing.
    fixture.tick_pushing_back();
    require(fixture.grounded());

    constexpr std::uint32_t kLockoutTicks = 5;
    fixture.arm_lockout(kLockoutTicks);

    for (std::uint32_t tick = 0; tick < kLockoutTicks; ++tick) {
        fixture.tick_pushing_back();
        require(fixture.velocity_x() > 0.0f);
    }
    fixture.tick_pushing_back();
    require(!fixture.locked());
    require(fixture.velocity_x() < 0.0f);
}

// The client does not simulate a remote actor's knockback; it replays one from
// the anchor the server sends, through knockback_flight_position_at and
// knockback_flight_ticks. This pins that replay to the real character solver
// tick by tick, and the tick the replay says the flight ends to the tick the
// server actually hands the actor back.
//
// The fixture arms between ticks, so the state read here is the one a snapshot
// taken at the end of the tick before would carry, and the lockout it sends is
// one longer than the fixture's count.
void check_flight_replay(float launch_y, std::uint32_t lockout_ticks, bool expect_landing) {
    MovementFixture fixture({0.0f, 0.0f, 0.0f});
    fixture.tick_pushing_back();
    require(fixture.grounded());
    const float floor_y = fixture.world.registry().get<Transform>(fixture.entity).position.y;

    fixture.arm_lockout(lockout_ticks, launch_y);
    const glm::vec3 origin =
        fixture.world.registry().get<Transform>(fixture.entity).position;
    const glm::vec3 velocity = fixture.world.registry().get<Velocity>(fixture.entity).linear;
    constexpr float kDt = 1.0f / 30.0f;
    const std::uint32_t flight_ticks = knockback_flight_ticks(
        origin, velocity, -9.81f, floor_y, kDt, lockout_ticks + 1u);
    require(flight_ticks >= 1u);
    require(expect_landing ? flight_ticks < lockout_ticks : flight_ticks == lockout_ticks);

    float worst_x = 0.0f;
    float worst_y = 0.0f;
    for (std::uint32_t tick = 1; tick <= flight_ticks; ++tick) {
        require(fixture.locked());
        fixture.tick_pushing_back();
        glm::vec3 replay = knockback_flight_position_at(
            origin, velocity, -9.81f, kDt, static_cast<float>(tick) * kDt);
        replay.y = std::max(replay.y, floor_y);
        const glm::vec3 server =
            fixture.world.registry().get<Transform>(fixture.entity).position;
        worst_x = std::max(worst_x, std::fabs(server.x - replay.x));
        worst_y = std::max(worst_y, std::fabs(server.y - replay.y));
    }
    std::printf(
        "flight replay launch_y=%.1f ticks=%u worst |dx|=%.5f |dy|=%.5f\n",
        launch_y, flight_ticks, worst_x, worst_y);
    require(worst_x < 0.001f);
    require(worst_y < 0.001f);
    // The replay's last tick is the server's last locked one: the very next
    // tick belongs to the controller again.
    require(!fixture.locked() || !expect_landing);
    fixture.tick_pushing_back();
    require(!fixture.locked());
    require(fixture.velocity_x() < 0.0f);
}

void the_client_flight_replay_matches_the_server_tick_by_tick() {
    check_flight_replay(6.0f, 300u, true);
    check_flight_replay(0.0f, 12u, false);
}

// A stagger roots the actor: input may not move it, whether or not it sends any.
void a_stagger_holds_the_actor_against_its_input() {
    MovementFixture fixture({0.0f, 0.0f, 0.0f});
    fixture.tick_pushing_back();
    require(fixture.grounded());
    // Control: input moves the actor at full speed before the stagger.
    require(fixture.velocity_x() < -kSpeed + 0.001f);

    constexpr std::uint32_t kStaggerTicks = 4;
    StaggerState stagger;
    stagger.until_tick = fixture.tick_index + kStaggerTicks;
    fixture.world.registry().emplace<StaggerState>(fixture.entity, stagger);
    for (std::uint32_t tick = 0; tick < kStaggerTicks; ++tick) {
        fixture.tick_pushing_back();
        require(fixture.velocity_x() == 0.0f);
    }
    fixture.tick_pushing_back();
    require(fixture.velocity_x() < 0.0f);
}

// The dead do not move themselves, whatever they send, and the same input moves
// them again once they are alive.
void a_dead_actor_ignores_its_input() {
    MovementFixture fixture({0.0f, 0.0f, 0.0f});
    fixture.tick_pushing_back();
    require(fixture.grounded());
    // Control: input moves the living actor at full speed.
    require(fixture.velocity_x() < -kSpeed + 0.001f);

    fixture.world.registry().emplace_or_replace<Health>(fixture.entity, Health{0, 100});
    const float x_at_death =
        fixture.world.registry().get<Transform>(fixture.entity).position.x;
    for (std::uint32_t tick = 0; tick < 5u; ++tick) {
        fixture.tick_pushing_back();
        require(fixture.velocity_x() == 0.0f);
    }
    require(
        fixture.world.registry().get<Transform>(fixture.entity).position.x ==
        x_at_death);

    fixture.world.registry().replace<Health>(fixture.entity, Health{100, 100});
    fixture.tick_pushing_back();
    require(fixture.velocity_x() < 0.0f);
}

// A slab of static obstacle spanning `underside`..`top` metres above `base`.
void add_slab(MovementFixture& fixture, std::uint32_t collider_id,
              const glm::vec3& base, float underside, float top) {
    CollisionObjectDescriptor slab{};
    slab.identity = CollisionObjectIdentity{
        0, collider_id, 0,
        CollisionObjectKind::kStaticObstacle,
        CollisionLayer::kStaticObstacle,
    };
    slab.shape.type = CollisionShapeType::kBox;
    slab.shape.half_extents = glm::vec3{10.0f, 0.5f * (top - underside), 10.0f};
    slab.position = base + glm::vec3{0.0f, 0.5f * (underside + top), 0.0f};
    std::string error;
    require(fixture.physics.upsert_object(slab, &error));
}

// A revive under a deck comes back standing on it: the lowest surface above
// the ceiling, within the lift, with room for the body (1.8 m) and 3 m of
// camera headroom. With none in reach it stays 3 m under the ceiling, or does
// not rise when there is less room than that. The ground the body stands on
// never counts as something above it. (issue_20261204_144322)
void revive_lift_lands_on_the_deck_above() {
    const auto lift_with = [](const std::vector<std::pair<float, float>>& slabs) {
        MovementFixture fixture({0.0f, 0.0f, 0.0f});
        fixture.tick_pushing_back();
        require(fixture.grounded());
        const Transform& transform =
            fixture.world.registry().get<Transform>(fixture.entity);
        std::uint32_t collider_id = 101;
        for (const auto& [underside, top] : slabs) {
            add_slab(fixture, collider_id++, transform.position, underside, top);
        }
        return available_lift(
            fixture.world, fixture.actor, transform.position,
            transform.rotation, 50.0f);
    };
    // Control: open sky gives the whole lift.
    require(lift_with({}) == 50.0f);
    // A canopy ramp 10..11 m up: stand on its top.
    require(std::fabs(lift_with({{10.0f, 11.0f}}) - 11.05f) < 0.02f);
    // A second deck 1.5 m over the first leaves no room for the body there:
    // the upper one.
    require(std::fabs(lift_with({{10.0f, 11.0f}, {12.5f, 13.5f}}) - 13.55f) <
            0.02f);
    // 4 m over it fits the body but not the camera's 3 m: the upper one.
    require(std::fabs(lift_with({{10.0f, 11.0f}, {15.0f, 16.0f}}) - 16.05f) <
            0.02f);
    // A deck whose top is past the lift: 10 - 1.8 - 3 = 5.2 m, under it.
    require(std::fabs(lift_with({{10.0f, 60.0f}}) - 5.2f) < 0.02f);
    // The same 3 m up: 1.2 m of room is under the 3 m kept, so no lift.
    require(lift_with({{3.0f, 60.0f}}) == 0.0f);
}

// Only the world is a ceiling. An actor standing over the body -- a giant's
// capsule and leg boxes -- is in the movement mask, but it walks on, and
// counting it took the whole lift away.
void revive_lift_passes_actors_overhead() {
    MovementFixture fixture({0.0f, 0.0f, 0.0f});
    fixture.tick_pushing_back();
    require(fixture.grounded());
    const Transform& transform =
        fixture.world.registry().get<Transform>(fixture.entity);
    // The player's mask: the engine default plus limb.
    fixture.world.registry().get<MovementState>(fixture.entity).movement_collision_mask =
        network_example::physics::kMovementCollisionMask |
        collision_layer_bit(CollisionLayer::kActorLimb);
    const std::pair<CollisionObjectKind, CollisionLayer> actors[] = {
        {CollisionObjectKind::kActorMovement, CollisionLayer::kActorMovement},
        {CollisionObjectKind::kActorLimb, CollisionLayer::kActorLimb},
    };
    std::uint32_t collider_id = 201;
    for (const auto& [kind, layer] : actors) {
        CollisionObjectDescriptor body{};
        body.identity = CollisionObjectIdentity{0, collider_id++, 0, kind, layer};
        body.shape.type = CollisionShapeType::kBox;
        body.shape.half_extents = glm::vec3{2.0f, 0.5f, 2.0f};
        // Touching the capsule's top: the lift was clamped to zero here.
        body.position = transform.position + glm::vec3{0.0f, 2.3f, 0.0f};
        std::string error;
        require(fixture.physics.upsert_object(body, &error));
    }
    require(available_lift(
                fixture.world, fixture.actor, transform.position,
                transform.rotation, 5.0f) == 5.0f);
}

// A hit that both knocks back and staggers keeps its knockback: the lockout is
// tested first, so the stagger's rooting never zeroes a flight in progress.
void a_knockback_outranks_a_stagger_in_movement() {
    MovementFixture fixture({0.0f, 40.0f, 0.0f});
    StaggerState stagger;
    stagger.until_tick = fixture.tick_index + 20u;
    fixture.world.registry().emplace<StaggerState>(fixture.entity, stagger);
    fixture.arm_lockout(6u);
    fixture.tick_pushing_back();
    require(fixture.velocity_x() > kKnockbackX - 0.001f);
}

}  // namespace

int main() {
    the_client_flight_replay_matches_the_server_tick_by_tick();
    authored_lockout_ticks_arm_the_component();
    an_impulse_without_lockout_ticks_arms_nothing();
    a_second_impulse_re_arms_the_full_duration();
    set_velocity_is_refused_while_the_lockout_stands();
    input_does_not_redefine_horizontal_velocity_during_lockout();
    landing_releases_the_lockout_early();
    a_flat_knockback_on_a_grounded_actor_is_not_released_by_relanding();
    a_stagger_holds_the_actor_against_its_input();
    a_knockback_outranks_a_stagger_in_movement();
    a_dead_actor_ignores_its_input();
    revive_lift_lands_on_the_deck_above();
    revive_lift_passes_actors_overhead();
    return 0;
}
