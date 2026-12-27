// The descent launch rule: a projectile spawned at a landing target starts
// above it and falls onto it in a straight line after fall_ticks.
//
// Every check uses require(), never assert(): -c opt compiles assert out along
// with the call inside it.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/simulation.h"
#include "world/public/world.h"

namespace {

constexpr float kTickSeconds = 1.0f / 30.0f;

void require(
    bool condition,
    const std::source_location& location = std::source_location::current()) {
    if (!condition) {
        std::fprintf(
            stderr,
            "require failed at %s:%u\n",
            location.file_name(),
            location.line());
        std::abort();
    }
}

bool near(const glm::vec3& lhs, const glm::vec3& rhs, float tolerance) {
    return glm::length(lhs - rhs) <= tolerance;
}

network_example::RuntimeProjectileTemplate descent_template(
    float elevation_min,
    float elevation_max) {
    network_example::RuntimeProjectileTemplate projectile_template;
    projectile_template.projectile_template_id = 41;
    projectile_template.projectile_type =
        network_example::ProjectileType::kStandard;
    projectile_template.motion_model =
        network_example::ProjectileMotionModel::kLinear;
    projectile_template.sync_mode =
        network_example::ProjectileSyncMode::kServerSnapshotOnly;
    projectile_template.damage = 0;
    projectile_template.damage_shape =
        network_example::ProjectileDamageShape::kNone;
    projectile_template.speed = 0.0f;
    projectile_template.lifetime_ticks = 20;
    projectile_template.collision_mask = KERNEL_COLLISION_LAYER_TERRAIN;
    projectile_template.launch_type =
        network_example::ProjectileLaunchType::kDescent;
    projectile_template.launch_elevation_min_degrees = elevation_min;
    projectile_template.launch_elevation_max_degrees = elevation_max;
    projectile_template.launch_height = 40.0f;
    projectile_template.launch_fall_ticks = 15;
    return projectile_template;
}

float elevation_degrees(const glm::vec3& velocity) {
    return glm::degrees(std::asin(-velocity.y / glm::length(velocity)));
}

// A flat slab of terrain whose top is at y = 1.
void add_ground(network_example::physics::PhysicsWorld* physics) {
    network_example::physics::CollisionObjectDescriptor ground;
    ground.identity = network_example::physics::CollisionObjectIdentity{
        0,
        200,
        0,
        network_example::physics::CollisionObjectKind::kTerrain,
        network_example::physics::CollisionLayer::kTerrain,
    };
    ground.shape.type = network_example::physics::CollisionShapeType::kBox;
    ground.shape.half_extents = glm::vec3{50.0f, 0.5f, 50.0f};
    ground.position = glm::vec3{0.0f, 0.5f, 0.0f};
    std::string error;
    require(physics->upsert_object(ground, &error));
}

// At a fixed 80 degrees the start is 40 m up and 40 / tan(80) out from the
// target horizontally, in whichever direction the seed picked.
void descent_starts_above_and_lands_on_time() {
    const network_example::RuntimeProjectileTemplate projectile_template =
        descent_template(80.0f, 80.0f);
    const glm::vec3 target{10.0f, 2.0f, -3.0f};
    const network_example::ProjectileLaunch launch =
        network_example::descent_launch(
            projectile_template,
            target,
            network_example::projectile_launch_seed(1, 2, 41, 0),
            kTickSeconds,
            nullptr);
    const float out = 40.0f / std::tan(glm::radians(80.0f));
    require(std::fabs(launch.origin.y - 42.0f) < 1e-3f);
    require(std::fabs(
                glm::length(glm::vec2{launch.origin.x - target.x,
                                      launch.origin.z - target.z}) -
                out) < 1e-3f);
    const glm::vec3 arrival =
        launch.origin + launch.velocity * (15.0f * kTickSeconds);
    require(near(arrival, target, 1e-3f));
    require(std::fabs(elevation_degrees(launch.velocity) - 80.0f) < 1e-3f);
}

// The elevation is picked per seed inside the authored range, spreads across
// it, and repeats for a repeated seed.
void elevation_is_picked_per_seed_within_the_range() {
    const network_example::RuntimeProjectileTemplate ranged =
        descent_template(75.0f, 85.0f);
    float lowest = 90.0f;
    float highest = 0.0f;
    for (std::uint32_t action = 1; action <= 64; ++action) {
        const std::uint64_t seed =
            network_example::projectile_launch_seed(7, action, 41, 0);
        const network_example::ProjectileLaunch launch =
            network_example::descent_launch(
                ranged, glm::vec3{0.0f}, seed, kTickSeconds, nullptr);
        const float elevation = elevation_degrees(launch.velocity);
        require(elevation >= 75.0f - 1e-3f && elevation <= 85.0f + 1e-3f);
        lowest = std::min(lowest, elevation);
        highest = std::max(highest, elevation);

        const network_example::ProjectileLaunch again =
            network_example::descent_launch(
                ranged, glm::vec3{0.0f}, seed, kTickSeconds, nullptr);
        require(launch.origin == again.origin);
        require(launch.velocity == again.velocity);
    }
    // 64 draws that stayed within two degrees of each other would mean the
    // seed is not reaching the pick.
    require(lowest < 77.0f);
    require(highest > 83.0f);
}

// The seed picks the azimuth too, independently of the elevation, and nothing
// else does: 64 seeds come from every quarter of the compass.
void azimuth_is_picked_per_seed() {
    const network_example::RuntimeProjectileTemplate projectile_template =
        descent_template(80.0f, 80.0f);
    bool quarters[4] = {false, false, false, false};
    for (std::uint32_t action = 1; action <= 64; ++action) {
        const network_example::ProjectileLaunch launch =
            network_example::descent_launch(
                projectile_template, glm::vec3{0.0f},
                network_example::projectile_launch_seed(7, action, 41, 0),
                kTickSeconds, nullptr);
        // It comes from the origin's side, travelling towards the target.
        const float angle = std::atan2(launch.origin.z, launch.origin.x);
        const int quarter = static_cast<int>(
            std::floor((angle + 3.14159265f) / (3.14159265f / 2.0f))) & 3;
        quarters[quarter] = true;
    }
    require(quarters[0] && quarters[1] && quarters[2] && quarters[3]);
}

void every_seed_input_changes_the_seed() {
    const std::uint64_t base =
        network_example::projectile_launch_seed(1, 2, 3, 4);
    require(network_example::projectile_launch_seed(1, 2, 3, 4) == base);
    require(network_example::projectile_launch_seed(9, 2, 3, 4) != base);
    require(network_example::projectile_launch_seed(1, 9, 3, 4) != base);
    require(network_example::projectile_launch_seed(1, 2, 9, 4) != base);
    require(network_example::projectile_launch_seed(1, 2, 3, 9) != base);
}

// A roof 24 m over the target takes a steep fall; a slanted one is aimed at
// the ground under it.
void a_slanted_fall_comes_in_under_a_roof() {
    network_example::physics::PhysicsWorld physics;
    add_ground(&physics);
    network_example::physics::CollisionObjectDescriptor roof;
    roof.identity = network_example::physics::CollisionObjectIdentity{
        0,
        201,
        0,
        network_example::physics::CollisionObjectKind::kTerrain,
        network_example::physics::CollisionLayer::kTerrain,
    };
    roof.shape.type = network_example::physics::CollisionShapeType::kBox;
    roof.shape.half_extents = glm::vec3{5.0f, 0.5f, 5.0f};
    roof.position = glm::vec3{0.0f, 24.5f, 0.0f};
    std::string error;
    require(physics.upsert_object(roof, &error));
    const std::uint64_t seed =
        network_example::projectile_launch_seed(1, 2, 41, 0);
    const auto landing_y = [&](float low, float high) {
        const network_example::ProjectileLaunch launch =
            network_example::descent_launch(
                descent_template(low, high), glm::vec3{0.0f, 1.0f, 0.0f},
                seed, kTickSeconds, &physics);
        return (launch.origin + launch.velocity * (15.0f * kTickSeconds)).y;
    };
    require(std::fabs(landing_y(75.0f, 85.0f) - 25.0f) < 1e-2f);
    require(std::fabs(landing_y(45.0f, 60.0f) - 1.0f) < 1e-2f);
}

// A target above the ground is dropped onto it; with no ground under it, it is
// used as given.
void target_is_dropped_onto_the_ground_under_it() {
    network_example::physics::PhysicsWorld physics;
    add_ground(&physics);
    const network_example::RuntimeProjectileTemplate projectile_template =
        descent_template(80.0f, 80.0f);
    const std::uint64_t seed =
        network_example::projectile_launch_seed(1, 2, 41, 0);

    const glm::vec3 floating{3.0f, 6.0f, 4.0f};
    const network_example::ProjectileLaunch grounded =
        network_example::descent_launch(
            projectile_template, floating, seed, kTickSeconds, &physics);
    const glm::vec3 landing =
        grounded.origin + grounded.velocity * (15.0f * kTickSeconds);
    require(near(landing, glm::vec3{3.0f, 1.0f, 4.0f}, 1e-3f));

    const glm::vec3 off_the_edge{300.0f, 6.0f, 4.0f};
    const network_example::ProjectileLaunch unsupported =
        network_example::descent_launch(
            projectile_template, off_the_edge, seed, kTickSeconds, &physics);
    require(near(
        unsupported.origin + unsupported.velocity * (15.0f * kTickSeconds),
        off_the_edge,
        1e-3f));
}

// Spawned through the action-graph path, the projectile is still in the air
// the tick before it lands, and it fires on_projectile_impact on the ground at
// the target the tick its sweep crosses the surface.
void graph_spawned_descent_impacts_the_target() {
    network_example::World world;
    network_example::physics::PhysicsWorld physics;
    add_ground(&physics);
    world.set_collision_world(&physics);

    network_example::RuntimeProjectileTemplate meteor =
        descent_template(80.0f, 80.0f);
    meteor.projectile_impact_binding =
        network_example::compile_spawn_projectile_binding(
            network_example::TriggerEventType::kProjectileImpact, 9);
    network_example::RuntimeProjectileTemplate blast;
    blast.projectile_template_id = 9;
    blast.projectile_type = network_example::ProjectileType::kAreaEffect;
    blast.damage = 1;
    blast.damage_interval_ticks = 1;
    blast.lifetime_ticks = 2;
    blast.area_radius = 1.0f;
    blast.collision_mask = network_example::kCollisionMaskDamageable;
    world.set_projectile_templates({meteor, blast});

    const glm::vec3 target{5.0f, 1.0f, 5.0f};
    require(network_example::spawn_action_graph_projectile(
        world, 41, 1, 77, 5001, target, glm::vec3{0.0f, 0.0f, 1.0f}, 0,
        kTickSeconds));

    const auto find_by_template = [&world](std::uint32_t template_id) {
        auto view = world.registry()
                        .view<network_example::NetworkIdentity,
                              network_example::ProjectileState>();
        for (const entt::entity entity : view) {
            if (view.get<network_example::ProjectileState>(entity)
                    .projectile_template_id == template_id) {
                return view.get<network_example::NetworkIdentity>(entity).net_id;
            }
        }
        return network_example::NetId{0};
    };
    const network_example::NetId meteor_id = find_by_template(41);
    require(meteor_id != 0);
    const auto meteor_entity = world.find_entity(meteor_id);
    require(meteor_entity.has_value());
    require(world.registry()
                .get<network_example::Transform>(*meteor_entity)
                .position.y > 40.0f);

    std::vector<KernelEvent> events;
    std::uint32_t impact_tick = 0;
    for (std::uint32_t tick = 1; tick <= 20 && impact_tick == 0; ++tick) {
        network_example::simulate_projectiles(world, kTickSeconds, tick, &events);
        if (find_by_template(9) != 0) {
            impact_tick = tick;
        }
    }
    require(impact_tick == 15 || impact_tick == 16);
    require(!world.find_entity(meteor_id).has_value());
    const auto blast_entity = world.find_entity(find_by_template(9));
    require(blast_entity.has_value());
    const glm::vec3 blast_position =
        world.registry()
            .get<network_example::ProjectileState>(*blast_entity)
            .spawn_position;
    require(near(blast_position, target, 0.05f));
}

// A static box of the world, `kind` terrain (part of the map) or an obstacle
// (a prop).
void add_box(
    network_example::physics::PhysicsWorld* physics,
    std::uint32_t collider_id,
    const glm::vec3& position,
    const glm::vec3& half_extents,
    network_example::physics::CollisionObjectKind kind =
        network_example::physics::CollisionObjectKind::kTerrain) {
    network_example::physics::CollisionObjectDescriptor box;
    box.identity = network_example::physics::CollisionObjectIdentity{
        0,
        collider_id,
        0,
        kind,
        kind == network_example::physics::CollisionObjectKind::kTerrain
            ? network_example::physics::CollisionLayer::kTerrain
            : network_example::physics::CollisionLayer::kStaticObstacle,
    };
    box.shape.type = network_example::physics::CollisionShapeType::kBox;
    box.shape.half_extents = half_extents;
    box.position = position;
    std::string error;
    require(physics->upsert_object(box, &error));
}

// The Lesser Meteor Storm's body: a slanted fall with a half-metre sphere.
network_example::RuntimeProjectileTemplate meteor_template(bool clear_path) {
    network_example::RuntimeProjectileTemplate meteor =
        descent_template(45.0f, 60.0f);
    meteor.has_collision_geometry = true;
    meteor.collision_geometry.shape_type =
        network_example::ColliderShapeType::kSphere;
    meteor.collision_geometry.radius = 0.5f;
    meteor.collision_mask = KERNEL_COLLISION_LAYER_TERRAIN |
        KERNEL_COLLISION_LAYER_STATIC_OBSTACLE;
    meteor.launch_clear_path = clear_path;
    return meteor;
}

// Where the meteor's blast goes off, flown the way a server flies it.
glm::vec3 blast_point(
    network_example::physics::PhysicsWorld* physics,
    network_example::RuntimeProjectileTemplate meteor,
    const glm::vec3& target,
    std::uint32_t action) {
    network_example::World world;
    world.set_collision_world(physics);
    meteor.projectile_impact_binding =
        network_example::compile_spawn_projectile_binding(
            network_example::TriggerEventType::kProjectileImpact, 9);
    meteor.expired_binding = network_example::compile_spawn_projectile_binding(
        network_example::TriggerEventType::kExpired, 9);
    network_example::RuntimeProjectileTemplate blast;
    blast.projectile_template_id = 9;
    blast.projectile_type = network_example::ProjectileType::kAreaEffect;
    blast.damage = 1;
    blast.damage_interval_ticks = 1;
    blast.lifetime_ticks = 2;
    blast.area_radius = 1.0f;
    blast.collision_mask = network_example::kCollisionMaskDamageable;
    world.set_projectile_templates({meteor, blast});
    require(network_example::spawn_action_graph_projectile(
        world, 41, 1, 77, action, target, glm::vec3{0.0f, 0.0f, 1.0f}, 0,
        kTickSeconds));
    std::vector<KernelEvent> events;
    for (std::uint32_t tick = 1; tick <= 20; ++tick) {
        network_example::simulate_projectiles(world, kTickSeconds, tick, &events);
        auto view = world.registry().view<network_example::ProjectileState>();
        for (const entt::entity entity : view) {
            const auto& state = view.get<network_example::ProjectileState>(entity);
            if (state.projectile_template_id == 9) {
                return state.spawn_position;
            }
        }
    }
    require(false);
    return glm::vec3{0.0f};
}

// The playtest's fault (2026-12-27, issue 5): walls round the target on three
// sides stop most slanted falls well short of it. Without clear_path they blow
// up on the wall; with it the open side is found every time, and a fall that
// was clear already is the very same fall.
void clear_path_goes_round_what_is_in_the_way() {
    network_example::physics::PhysicsWorld physics;
    add_ground(&physics);
    add_box(&physics, 301, {8.0f, 20.0f, 0.0f}, {0.5f, 20.0f, 9.0f});
    add_box(&physics, 302, {-8.0f, 20.0f, 0.0f}, {0.5f, 20.0f, 9.0f});
    add_box(&physics, 303, {0.0f, 20.0f, 8.0f}, {9.0f, 20.0f, 0.5f});
    const glm::vec3 target{0.0f, 1.0f, 0.0f};
    int blocked = 0;
    int unchanged = 0;
    for (std::uint32_t action = 1; action <= 64; ++action) {
        const glm::vec3 before =
            blast_point(&physics, meteor_template(false), target, action);
        const glm::vec3 after =
            blast_point(&physics, meteor_template(true), target, action);
        require(near(after, target, 1.5f));
        const std::uint64_t seed =
            network_example::projectile_launch_seed(77, action, 41, 0);
        const auto old_launch = network_example::descent_launch(
            meteor_template(false), target, seed, kTickSeconds, &physics);
        const auto new_launch = network_example::descent_launch(
            meteor_template(true), target, seed, kTickSeconds, &physics);
        if (near(before, target, 1.5f)) {
            require(old_launch.origin == new_launch.origin);
            require(old_launch.velocity == new_launch.velocity);
            ++unchanged;
        } else {
            ++blocked;
        }
        const float elevation = elevation_degrees(new_launch.velocity);
        require(elevation >= 45.0f - 1e-3f && elevation <= 60.0f + 1e-3f);
    }
    std::printf("clear_path: %d of 64 were blocked, %d unchanged\n", blocked, unchanged);
    require(blocked >= 32);
    require(unchanged >= 5);
}

// A fall that would start inside a hill leaves it through the back of its
// faces, which no cast meets, and so looks clear from where it starts. Every
// side but the open one is such a hill.
void clear_path_does_not_start_inside_something() {
    network_example::physics::PhysicsWorld physics;
    add_ground(&physics);
    add_box(&physics, 301, {40.0f, 41.0f, 0.0f}, {20.0f, 5.0f, 60.0f});
    add_box(&physics, 302, {-40.0f, 41.0f, 0.0f}, {20.0f, 5.0f, 60.0f});
    add_box(&physics, 303, {0.0f, 41.0f, 40.0f}, {60.0f, 5.0f, 20.0f});
    int buried = 0;
    for (std::uint32_t action = 1; action <= 64; ++action) {
        const std::uint64_t seed =
            network_example::projectile_launch_seed(77, action, 41, 0);
        const auto open = [](const glm::vec3& origin) {
            return std::fabs(origin.x) < 20.0f && origin.z < 20.0f;
        };
        buried += !open(network_example::descent_launch(
                            meteor_template(false), glm::vec3{0.0f, 1.0f, 0.0f},
                            seed, kTickSeconds, &physics)
                            .origin);
        require(open(network_example::descent_launch(
                         meteor_template(true), glm::vec3{0.0f, 1.0f, 0.0f},
                         seed, kTickSeconds, &physics)
                         .origin));
    }
    require(buried >= 32);
}

// Under a roof with no way in, it falls at the steepest authored elevation
// from the side it picked.
void clear_path_falls_back_to_the_steepest() {
    network_example::physics::PhysicsWorld physics;
    add_ground(&physics);
    add_box(&physics, 301, {0.0f, 20.0f, 0.0f}, {48.0f, 0.5f, 48.0f});
    for (std::uint32_t action = 1; action <= 16; ++action) {
        const std::uint64_t seed =
            network_example::projectile_launch_seed(77, action, 41, 0);
        const glm::vec3 target{0.0f, 1.0f, 0.0f};
        const glm::vec3 picked = network_example::descent_launch(
            meteor_template(false), target, seed, kTickSeconds, &physics).velocity;
        const glm::vec3 fallen = network_example::descent_launch(
            meteor_template(true), target, seed, kTickSeconds, &physics).velocity;
        require(std::fabs(elevation_degrees(fallen) - 60.0f) < 1e-3f);
        require(std::fabs(
                    std::atan2(picked.z, picked.x) -
                    std::atan2(fallen.z, fallen.x)) < 1e-4f);
    }
}

// Props are not looked at: the server may have one the client does not, and
// both must pick the same fall. One stands on the target too, which moves the
// landing but not the side it is reached from.
void props_do_not_steer_the_clear_path() {
    network_example::physics::PhysicsWorld with_props;
    network_example::physics::PhysicsWorld without;
    for (auto* physics : {&with_props, &without}) {
        add_ground(physics);
        add_box(physics, 301, {8.0f, 20.0f, 0.0f}, {0.5f, 20.0f, 9.0f});
        add_box(physics, 302, {0.0f, 20.0f, 8.0f}, {9.0f, 20.0f, 0.5f});
    }
    const auto prop =
        network_example::physics::CollisionObjectKind::kStaticObstacle;
    add_box(&with_props, 401, {-8.0f, 20.0f, 0.0f}, {0.5f, 20.0f, 9.0f}, prop);
    add_box(&with_props, 402, {0.0f, 2.5f, 0.0f}, {0.8f, 1.5f, 0.8f}, prop);
    for (std::uint32_t action = 1; action <= 64; ++action) {
        const std::uint64_t seed =
            network_example::projectile_launch_seed(77, action, 41, 0);
        const glm::vec3 target{0.0f, 1.0f, 0.0f};
        require(near(
            network_example::descent_launch(
                meteor_template(true), target, seed, kTickSeconds, &with_props)
                .velocity,
            network_example::descent_launch(
                meteor_template(true), target, seed, kTickSeconds, &without)
                .velocity,
            0.0f));
    }
}

// Two spawns of the same launch -- same instigator, cast and template -- that
// differ only in the direction they were spawned facing start from the same
// point. A client that never learns the spawn direction must still derive the
// same fall.
void spawn_direction_does_not_steer_the_fall() {
    const auto start_facing = [](const glm::vec3& direction) {
        network_example::World world;
        world.set_projectile_templates({descent_template(75.0f, 85.0f)});
        require(network_example::spawn_action_graph_projectile(
            world, 41, 1, 77, 5001, glm::vec3{4.0f, 0.0f, 4.0f}, direction, 0,
            kTickSeconds));
        auto view = world.registry().view<network_example::ProjectileState>();
        for (const entt::entity entity : view) {
            return view.get<network_example::ProjectileState>(entity).spawn_position;
        }
        require(false);
        return glm::vec3{0.0f};
    };
    const glm::vec3 north = start_facing(glm::vec3{0.0f, 0.0f, 1.0f});
    const glm::vec3 west = start_facing(glm::vec3{-1.0f, 0.0f, 0.0f});
    require(north == west);
    require(std::fabs(north.y - 40.0f) < 1e-3f);
}

}  // namespace

int main() {
    descent_starts_above_and_lands_on_time();
    azimuth_is_picked_per_seed();
    spawn_direction_does_not_steer_the_fall();
    elevation_is_picked_per_seed_within_the_range();
    every_seed_input_changes_the_seed();
    target_is_dropped_onto_the_ground_under_it();
    a_slanted_fall_comes_in_under_a_roof();
    graph_spawned_descent_impacts_the_target();
    clear_path_goes_round_what_is_in_the_way();
    clear_path_does_not_start_inside_something();
    clear_path_falls_back_to_the_steepest();
    props_do_not_steer_the_clear_path();
    std::printf("descent_launch_test passed\n");
    return 0;
}
