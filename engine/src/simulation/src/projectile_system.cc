#include "simulation/public/simulation.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "physics/public/physics_world.h"
#include "simulation/public/collision_filter.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/deterministic_random.h"

namespace network_example {
namespace {

void push_event(
    std::vector<KernelEvent>* events,
    KernelEventType type,
    std::uint32_t tick,
    NetId net_id,
    PeerId peer_id,
    std::uint32_t code = 0,
    std::uint64_t event_time_us = 0,
    std::uint64_t presentation_time_us = 0) {
    if (events == nullptr) {
        return;
    }
    events->push_back(KernelEvent{
        type,
        tick,
        net_id,
        peer_id,
        code,
        event_time_us,
        presentation_time_us});
}

std::uint64_t tick_time_us(std::uint32_t tick, float fixed_delta_seconds);
glm::vec3 normalized_or(const glm::vec3& value, const glm::vec3& fallback);

bool spawn_projectile_from_template(
    World& world,
    const RuntimeProjectileTemplate& projectile_template,
    PeerId owner_peer,
    NetId shooter_net_id,
    std::uint8_t source_weapon_id,
    std::uint32_t action_instance_id,
    const glm::vec3& position,
    const glm::vec3& direction,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    std::vector<KernelEvent>* events,
    std::uint32_t* out_entity_type,
    std::uint32_t lifetime_ticks = 0,
    std::uint32_t extra_lifetime_ticks = 0,
    std::uint32_t launch_salt = 0,
    NetId strike_target_net_id = 0) {
    // The weapon is the firing event's, never the template's: one template may
    // be fired by several weapons, or spawned by an item or another
    // projectile's impact, and each of those knows what it was (ABI 106).
    const std::uint8_t weapon_id = source_weapon_id;
    // An area effect used to be forced to a standstill here regardless of what
    // it authored. It no longer needs the special case: its speed defaults to
    // zero, so a blast still spawns exactly as motionless as before, while a
    // template that authors one travels like anything else. The weapon-fired
    // path never had the special case to begin with.
    glm::vec3 start = position;
    glm::vec3 velocity =
        normalized_or(direction, glm::vec3{1.0f, 0.0f, 0.0f}) *
        projectile_template.speed;
    if (projectile_template.launch_type == ProjectileLaunchType::kDescent) {
        const ProjectileLaunch launch = descent_launch(
            projectile_template,
            position,
            projectile_launch_seed(
                shooter_net_id,
                action_instance_id,
                projectile_template.projectile_template_id,
                launch_salt),
            fixed_delta_seconds,
            world.collision_world());
        start = launch.origin;
        velocity = launch.velocity;
    }
    bool ground_following_parked = false;
    if (projectile_template.projectile_type == ProjectileType::kAreaEffect &&
        projectile_template.area_ground_follow.enabled) {
        velocity = ground_following_launch_velocity(
            normalized_or(direction, glm::vec3{1.0f, 0.0f, 0.0f}),
            projectile_template.speed);
        const ground_follow::State spawn_state = ground_following_spawn_state(
            world.collision_world(),
            area_ground_follow_config(
                projectile_template.area_ground_follow,
                velocity,
                projectile_template.area_motion_collision_mask),
            start,
            0u,
            fixed_delta_seconds);
        start = spawn_state.position;
        ground_following_parked = spawn_state.parked;
    }
    const NetId projectile_net_id = world.spawn_projectile(
        owner_peer,
        start,
        velocity);
    const auto projectile_entity = world.find_entity(projectile_net_id);
    if (!projectile_entity.has_value()) {
        return false;
    }
    ProjectileState& projectile =
        world.registry().get<ProjectileState>(*projectile_entity);
    projectile.weapon_id = weapon_id;
    projectile.projectile_template_id = projectile_template.projectile_template_id;
    projectile.damage = projectile_template.damage;
    projectile.spawn_tick = current_tick;
    projectile.action_instance_id = action_instance_id;
    projectile.shooter_net_id = shooter_net_id;
    projectile.strike_target_net_id = strike_target_net_id;
    projectile.motion_model = projectile_template.motion_model;
    projectile.hit_response = projectile_template.hit_response;
    projectile.damage_shape = projectile_template.damage_shape;
    projectile.collision_query_mode = projectile_template.collision_query_mode;
    projectile.collision_geometry = projectile_template.collision_geometry;
    projectile.has_collision_geometry = projectile_template.has_collision_geometry;
    projectile.collision_mask = projectile_template.collision_mask;
    projectile.max_hit_count = std::max(1u, projectile_template.max_hit_count);
    projectile.max_lifetime_ticks =
        (lifetime_ticks != 0u ? lifetime_ticks
                              : projectile_template.lifetime_ticks) +
        extra_lifetime_ticks;
    projectile.launch_salt = launch_salt;
    projectile.derived = projectile_template.derived;
    projectile.spawn_position = start;
    projectile.initial_velocity =
        ground_following_parked ? glm::vec3{0.0f} : velocity;
    projectile.gravity = projectile_template.gravity;
    projectile.previous_position = start;
    // A descent falls along its own path, not the heading it was handed.
    projectile.spawn_direction = normalized_or(
        velocity, normalized_or(direction, glm::vec3{1.0f, 0.0f, 0.0f}));
    if (projectile_template.projectile_impact_binding.has_value()) {
        world.registry().emplace<OnProjectileImpactTriggerTag>(
            *projectile_entity);
    }
    if (projectile_template.expired_binding.has_value()) {
        world.registry().emplace<OnExpiredTriggerTag>(*projectile_entity);
    }
    if (projectile_template.projectile_type == ProjectileType::kAreaEffect) {
        world.registry().replace<Hitbox>(
            *projectile_entity,
            Hitbox{
                {0.0f, 0.0f, 0.0f},
                {projectile_template.area_radius,
                 projectile_template.area_shape == AreaEffectShape::kCylinder
                     ? projectile_template.area_half_height
                     : projectile_template.area_radius,
                 projectile_template.area_radius},
                projectile_template.collider_template_id});
        world.registry().emplace<ProjectileAreaEffectRuntime>(
            *projectile_entity,
            ProjectileAreaEffectRuntime{
                projectile_template.area_radius,
                projectile_template.damage,
                projectile_template.damage_interval_ticks == 0
                    ? 1u
                    : projectile_template.damage_interval_ticks,
                // The resolved lifetime, so a graph's override and stagger
                // reach an area effect as they reach anything else.
                current_tick + std::max(1u, projectile.max_lifetime_ticks),
                weapon_id,
                projectile_template.collision_mask,
                projectile_template.damage_falloff,
                projectile_template.area_hit_instigator,
                projectile_template.area_motion_collision_mask,
                {},
                projectile_template.projectile_impact_binding,
            });
        ProjectileAreaEffectRuntime& area_effect =
            world.registry().get<ProjectileAreaEffectRuntime>(*projectile_entity);
        area_effect.shape = projectile_template.area_shape;
        area_effect.half_height = projectile_template.area_half_height;
        area_effect.ground_follow = projectile_template.area_ground_follow;
    }
    if (projectile_template.projectile_type == ProjectileType::kBeam) {
        world.registry().emplace<ProjectileBeamRuntime>(
            *projectile_entity,
            ProjectileBeamRuntime{
                shooter_net_id,
                position,
                normalized_or(direction, glm::vec3{1.0f, 0.0f, 0.0f}),
                projectile_template.beam_length,
                projectile_template.beam_radius,
                projectile_template.damage,
                current_tick + std::max(1u, projectile_template.lifetime_ticks),
                weapon_id,
                projectile_template.collision_mask,
                {},
            });
    }
    push_event(
        events,
        KernelEventType_EntitySpawned,
        current_tick,
        projectile_net_id,
        owner_peer,
        static_cast<std::uint32_t>(EntityType::kProjectile),
        tick_time_us(current_tick, fixed_delta_seconds),
        tick_time_us(current_tick, fixed_delta_seconds));
    if (out_entity_type != nullptr) {
        *out_entity_type = static_cast<std::uint32_t>(EntityType::kProjectile);
    }
    return true;
}

std::uint64_t tick_time_us(std::uint32_t tick, float fixed_delta_seconds) {
    return static_cast<std::uint64_t>(
        static_cast<double>(tick) * static_cast<double>(fixed_delta_seconds) *
        1000000.0);
}

glm::vec3 normalized_or(const glm::vec3& value, const glm::vec3& fallback) {
    if (glm::length(value) <= 0.0001f) {
        return fallback;
    }
    return glm::normalize(value);
}

float degrees_to_radians(float degrees) {
    return degrees * 0.017453292519943295f;
}

glm::vec3 hitbox_center(const Transform& transform, const Hitbox& hitbox) {
    return transform.position + hitbox.center;
}

std::uint32_t entity_gameplay_collision_category(
    const World& world,
    NetId net_id) {
    std::uint32_t category = 0;
    for (const ColliderInstance& collider : world.collider_registry().instances()) {
        if (collider.entity_net_id == net_id && collider.lifetime_ticks == 0 &&
            collider.enabled) {
            category |= collider.layer_mask;
        }
    }
    return category;
}

bool homing_target_is_valid(
    World& world,
    NetId target_net_id,
    PeerId owner_peer,
    std::uint32_t collision_mask,
    const glm::vec3& projectile_position,
    const HomingState& homing,
    glm::vec3* out_target_center) {
    const auto target_entity = world.find_entity(target_net_id);
    if (!target_entity.has_value() ||
        !world.registry().all_of<NetworkIdentity, Transform, Hitbox, Health>(
            *target_entity)) {
        return false;
    }
    const NetworkIdentity& identity =
        world.registry().get<NetworkIdentity>(*target_entity);
    if (owner_peer != 0 && identity.owner_peer == owner_peer) {
        return false;
    }
    const Health& health = world.registry().get<Health>(*target_entity);
    if (health.hp == 0) {
        return false;
    }
    const std::uint32_t layer =
        entity_gameplay_collision_category(world, target_net_id);
    if (layer != 0 && (layer & collision_mask) == 0) {
        return false;
    }
    const Transform& transform = world.registry().get<Transform>(*target_entity);
    const Hitbox& hitbox = world.registry().get<Hitbox>(*target_entity);
    const glm::vec3 center = hitbox_center(transform, hitbox);
    if (glm::length(center - projectile_position) > homing.lose_target_range) {
        return false;
    }
    if (out_target_center != nullptr) {
        *out_target_center = center;
    }
    return true;
}

NetId acquire_homing_target(
    World& world,
    NetId shooter_net_id,
    PeerId owner_peer,
    std::uint32_t collision_mask,
    const glm::vec3& origin,
    const glm::vec3& forward,
    const HomingState& homing) {
    const glm::vec3 aim = normalized_or(forward, glm::vec3{1.0f, 0.0f, 0.0f});
    const float cone_cos =
        std::cos(degrees_to_radians(homing.lock_cone_degrees) * 0.5f);
    NetId best_net_id = 0;
    float best_dot = -std::numeric_limits<float>::max();
    float best_distance = std::numeric_limits<float>::max();

    auto view = world.registry().view<NetworkIdentity, Transform, Hitbox, Health>();
    for (const entt::entity entity : view) {
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        if (identity.net_id == shooter_net_id ||
            (owner_peer != 0 && identity.owner_peer == owner_peer)) {
            continue;
        }
        const Health& health = view.get<Health>(entity);
        if (health.hp == 0) {
            continue;
        }
        const std::uint32_t layer =
            entity_gameplay_collision_category(world, identity.net_id);
        if (layer != 0 && (layer & collision_mask) == 0) {
            continue;
        }
        const glm::vec3 center =
            hitbox_center(view.get<Transform>(entity), view.get<Hitbox>(entity));
        const glm::vec3 to_target = center - origin;
        const float distance = glm::length(to_target);
        if (distance <= 0.0001f || distance > homing.lock_on_range) {
            continue;
        }
        const float dot = glm::dot(aim, to_target / distance);
        if (dot < cone_cos) {
            continue;
        }
        const bool better_dot = dot > best_dot + 0.0001f;
        const bool tied_dot = std::abs(dot - best_dot) <= 0.0001f;
        if (better_dot ||
            (tied_dot && distance < best_distance - 0.0001f) ||
            (tied_dot && std::abs(distance - best_distance) <= 0.0001f &&
             (best_net_id == 0 || identity.net_id < best_net_id))) {
            best_net_id = identity.net_id;
            best_dot = dot;
            best_distance = distance;
        }
    }
    return best_net_id;
}

glm::vec3 steer_direction(
    const glm::vec3& current_direction,
    const glm::vec3& desired_direction,
    float max_turn_radians) {
    const glm::vec3 current =
        normalized_or(current_direction, glm::vec3{1.0f, 0.0f, 0.0f});
    const glm::vec3 desired = normalized_or(desired_direction, current);
    const float dot = glm::clamp(glm::dot(current, desired), -1.0f, 1.0f);
    const float angle = std::acos(dot);
    if (angle <= 0.0001f || angle <= max_turn_radians) {
        return desired;
    }
    const float t = max_turn_radians / angle;
    return normalized_or(current + (desired - current) * t, current);
}

void advance_homing_projectile(
    World& world,
    PeerId owner_peer,
    ProjectileState& projectile,
    Transform& transform,
    Velocity& velocity,
    HomingState& homing,
    float fixed_delta_seconds,
    std::uint32_t current_tick) {
    const std::uint32_t next_age_ticks = projectile.age_ticks + 1;
    const float next_age_duration =
        static_cast<float>(next_age_ticks) * fixed_delta_seconds;
    if (homing.phase == MissileGuidancePhase::kBoost) {
        transform.position = projectile_position_at(
            projectile.spawn_position,
            projectile.initial_velocity,
            ProjectileMotionModel::kLinear,
            glm::vec3{0.0f},
            next_age_duration);
        velocity.linear = projectile.initial_velocity;
        projectile.age_ticks = next_age_ticks;
        if (current_tick >= homing.guidance_start_tick) {
            const NetId target = acquire_homing_target(
                world,
                projectile.shooter_net_id,
                owner_peer,
                projectile.collision_mask,
                transform.position,
                velocity.linear,
                homing);
            homing.target_net_id = target;
            homing.phase = target == 0 ? MissileGuidancePhase::kLostTarget
                                       : MissileGuidancePhase::kGuided;
        }
        return;
    }

    glm::vec3 target_center{0.0f, 0.0f, 0.0f};
    if (homing.phase == MissileGuidancePhase::kGuided &&
        !homing_target_is_valid(
            world,
            homing.target_net_id,
            owner_peer,
            projectile.collision_mask,
            transform.position,
            homing,
            &target_center)) {
        homing.target_net_id = 0;
        homing.phase = MissileGuidancePhase::kLostTarget;
    }

    if (homing.phase == MissileGuidancePhase::kGuided) {
        const float max_turn =
            degrees_to_radians(homing.max_turn_degrees_per_tick);
        const glm::vec3 direction = steer_direction(
            velocity.linear,
            target_center - transform.position,
            max_turn);
        const float speed = std::min(
            homing.max_speed,
            glm::length(velocity.linear) + homing.acceleration * fixed_delta_seconds);
        velocity.linear = direction * speed;
    }

    transform.position += velocity.linear * fixed_delta_seconds;
    projectile.age_ticks = next_age_ticks;
}

enum class ProjectileCollisionQueryType {
    kSegment,
    kSweptSphere,
    kSphereOverlap,
    kSweptBox,
    kBoxOverlap,
    kUnsupported,
};

struct ProjectileCollisionQuery {
    ProjectileCollisionQueryType query_type = ProjectileCollisionQueryType::kSegment;
    glm::vec3 previous_position{0.0f, 0.0f, 0.0f};
    glm::vec3 current_position{0.0f, 0.0f, 0.0f};
    glm::vec3 center{0.0f, 0.0f, 0.0f};
    glm::vec3 half_extents{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
    glm::vec3 bounds_center{0.0f, 0.0f, 0.0f};
    glm::vec3 bounds_half_extents{0.0f, 0.0f, 0.0f};
};

struct ProjectileHitRecord {
    NetId projectile_net_id = 0;
    NetId target_net_id = 0;
    physics::CollisionHit hit{};
    std::uint32_t sequence_id = 0;
};

struct ProjectileHitOutcome {
    bool destroy_projectile = false;
};

struct ProjectileEntityRef {
    NetId net_id = 0;
    entt::entity entity = entt::null;
};

struct ProjectileInteractionMatch {
    NetId lhs_net_id = 0;
    NetId rhs_net_id = 0;
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    const ProjectileInteractionRule* rule = nullptr;
    bool lhs_is_rule_lhs = true;
};

ProjectileCollisionQuery make_segment_projectile_query(
    const glm::vec3& previous_position,
    const glm::vec3& current_position) {
    const glm::vec3 min_corner = glm::min(previous_position, current_position);
    const glm::vec3 max_corner = glm::max(previous_position, current_position);
    ProjectileCollisionQuery query;
    query.query_type = ProjectileCollisionQueryType::kSegment;
    query.previous_position = previous_position;
    query.current_position = current_position;
    query.bounds_center = (min_corner + max_corner) * 0.5f;
    query.bounds_half_extents = (max_corner - min_corner) * 0.5f;
    return query;
}

ProjectileCollisionQuery build_projectile_collision_query(
    const ProjectileState& projectile,
    const glm::vec3& previous_position,
    const glm::vec3& current_position) {
    if (!projectile.has_collision_geometry) {
        return make_segment_projectile_query(previous_position, current_position);
    }

    const ProjectileCollisionGeometry& geometry = projectile.collision_geometry;
    const glm::vec3 previous_center = previous_position + geometry.center;
    const glm::vec3 current_center = current_position + geometry.center;
    const glm::vec3 displacement = current_center - previous_center;
    const bool moved = glm::length(displacement) > 0.0001f;

    ProjectileCollisionQuery query;
    query.previous_position = previous_center;
    query.current_position = current_center;
    query.center = current_center;
    query.half_extents = geometry.half_extents;
    query.radius = geometry.radius;

    const ProjectileCollisionQueryMode mode = projectile.collision_query_mode;
    const bool force_overlap = mode == ProjectileCollisionQueryMode::kOverlap;
    const bool force_sweep = mode == ProjectileCollisionQueryMode::kSweep;
    const bool force_ray = mode == ProjectileCollisionQueryMode::kRay;

    if (force_ray || geometry.shape_type == ColliderShapeType::kSegment) {
        // A stationary segment used to be extended by the collider template's
        // `length` along world +X -- an axis that had nothing to do with where
        // the projectile was pointing, fed by a field no weapon path read. The
        // field is gone; the query is the path travelled this tick, which is
        // what every projectile that actually uses a segment wants.
        return make_segment_projectile_query(
            query.previous_position,
            query.current_position);
    }

    if (geometry.shape_type == ColliderShapeType::kSphere && geometry.radius > 0.0f) {
        if (force_overlap || (!force_sweep && !moved)) {
            query.query_type = ProjectileCollisionQueryType::kSphereOverlap;
            query.bounds_center = current_center;
            query.bounds_half_extents = glm::vec3{geometry.radius};
            return query;
        }
        query.query_type = ProjectileCollisionQueryType::kSweptSphere;
        const glm::vec3 min_corner =
            glm::min(previous_center, current_center) - glm::vec3{geometry.radius};
        const glm::vec3 max_corner =
            glm::max(previous_center, current_center) + glm::vec3{geometry.radius};
        query.bounds_center = (min_corner + max_corner) * 0.5f;
        query.bounds_half_extents = (max_corner - min_corner) * 0.5f;
        return query;
    }

    if ((geometry.shape_type == ColliderShapeType::kAabb ||
         geometry.shape_type == ColliderShapeType::kOrientedBox) &&
        geometry.half_extents.x >= 0.0f && geometry.half_extents.y >= 0.0f &&
        geometry.half_extents.z >= 0.0f) {
        if (force_overlap || (!force_sweep && !moved)) {
            query.query_type = ProjectileCollisionQueryType::kBoxOverlap;
            query.bounds_center = current_center;
            query.bounds_half_extents = geometry.half_extents;
            return query;
        }
        query.query_type = ProjectileCollisionQueryType::kSweptBox;
        const glm::vec3 min_corner =
            glm::min(previous_center, current_center) - geometry.half_extents;
        const glm::vec3 max_corner =
            glm::max(previous_center, current_center) + geometry.half_extents;
        query.bounds_center = (min_corner + max_corner) * 0.5f;
        query.bounds_half_extents = (max_corner - min_corner) * 0.5f;
        return query;
    }

    query.query_type = ProjectileCollisionQueryType::kUnsupported;
    return query;
}

std::vector<physics::CollisionHit> query_projectile_collision_hits_impl(
    const physics::PhysicsWorld& collision_world,
    const ProjectileState& projectile,
    const glm::vec3& previous_position,
    const glm::vec3& current_position,
    const physics::CollisionQueryFilter& filter) {
    const ProjectileCollisionQuery query = build_projectile_collision_query(
        projectile,
        previous_position,
        current_position);
    switch (query.query_type) {
        case ProjectileCollisionQueryType::kSweptSphere:
        {
            physics::ShapeCastRequest request{};
            request.shape.type = physics::CollisionShapeType::kSphere;
            request.shape.radius = query.radius;
            request.start = query.previous_position;
            request.displacement =
                query.current_position - query.previous_position;
            request.filter = filter;
            return collision_world.shape_cast_all(request);
        }
        case ProjectileCollisionQueryType::kSphereOverlap:
        {
            physics::OverlapRequest request{};
            request.shape.type = physics::CollisionShapeType::kSphere;
            request.shape.radius = query.radius;
            request.position = query.center;
            request.filter = filter;
            return collision_world.overlap_all(request);
        }
        case ProjectileCollisionQueryType::kSweptBox:
        {
            physics::ShapeCastRequest request{};
            request.shape.type = physics::CollisionShapeType::kBox;
            request.shape.half_extents = query.half_extents;
            request.start = query.previous_position;
            request.displacement =
                query.current_position - query.previous_position;
            request.filter = filter;
            return collision_world.shape_cast_all(request);
        }
        case ProjectileCollisionQueryType::kBoxOverlap:
        {
            physics::OverlapRequest request{};
            request.shape.type = physics::CollisionShapeType::kBox;
            request.shape.half_extents = query.half_extents;
            request.position = query.center;
            request.filter = filter;
            return collision_world.overlap_all(request);
        }
        case ProjectileCollisionQueryType::kUnsupported:
            return {};
        case ProjectileCollisionQueryType::kSegment:
        default:
        {
            const glm::vec3 displacement =
                query.current_position - query.previous_position;
            physics::RayCastRequest request{};
            request.origin = query.previous_position;
            request.direction = displacement;
            request.max_distance = glm::length(displacement);
            request.filter = filter;
            return collision_world.ray_cast_all(request);
        }
    }
}

std::vector<ProjectileEntityRef> sorted_projectile_entities(World& world) {
    std::vector<ProjectileEntityRef> projectiles;
    auto view = world.registry().view<NetworkIdentity, ProjectileState, ProjectileTag>();
    for (const entt::entity entity : view) {
        projectiles.push_back(ProjectileEntityRef{
            view.get<NetworkIdentity>(entity).net_id,
            entity,
        });
    }
    std::sort(
        projectiles.begin(),
        projectiles.end(),
        [](const ProjectileEntityRef& lhs, const ProjectileEntityRef& rhs) {
            return lhs.net_id < rhs.net_id;
        });
    return projectiles;
}

bool contains_net_id(const std::vector<NetId>& net_ids, NetId net_id) {
    return std::find(net_ids.begin(), net_ids.end(), net_id) != net_ids.end();
}

void push_unique_net_id(std::vector<NetId>* net_ids, NetId net_id) {
    if (!contains_net_id(*net_ids, net_id)) {
        net_ids->push_back(net_id);
    }
}

std::vector<ProjectileHitRecord> make_projectile_hit_records(
    NetId projectile_net_id,
    const std::vector<physics::CollisionHit>& hits) {
    std::vector<ProjectileHitRecord> records;
    records.reserve(hits.size());
    std::uint32_t sequence_id = 0;
    for (const physics::CollisionHit& hit : hits) {
        records.push_back(ProjectileHitRecord{
            projectile_net_id,
            hit.identity.entity_net_id,
            hit,
            sequence_id++,
        });
    }
    return records;
}

std::uint64_t trigger_request_id(
    std::uint32_t current_tick,
    NetId subject,
    TriggerEventType event_type,
    std::uint32_t sequence) {
    std::uint64_t hash = UINT64_C(1469598103934665603);
    const auto mix = [&](std::uint32_t value) {
        for (std::uint32_t shift = 0; shift < 32u; shift += 8u) {
            hash ^= (value >> shift) & 0xffu;
            hash *= UINT64_C(1099511628211);
        }
    };
    mix(current_tick);
    mix(subject);
    mix(static_cast<std::uint32_t>(event_type));
    mix(sequence);
    return hash;
}

std::optional<CompiledActionGraphBinding> projectile_trigger_binding(
    World& world,
    const ProjectileState& projectile,
    TriggerEventType event_type) {
    const RuntimeProjectileTemplate* projectile_template =
        world.find_projectile_template(projectile.projectile_template_id);
    if (projectile_template == nullptr) {
        return std::nullopt;
    }
    return event_type == TriggerEventType::kExpired
        ? projectile_template->expired_binding
        : projectile_template->projectile_impact_binding;
}

void queue_projectile_trigger(
    World& world,
    const NetworkIdentity& identity,
    const ProjectileState& projectile,
    TriggerEventType event_type,
    NetId target,
    const glm::vec3& position,
    const glm::vec3& direction,
    std::uint32_t current_tick,
    std::uint32_t sequence,
    bool historical,
    std::vector<ActionGraphQueuedTrigger>* trigger_events,
    const glm::vec3& surface_normal = glm::vec3{0.0f}) {
    if (trigger_events == nullptr) {
        return;
    }
    const auto entity = world.find_entity(identity.net_id);
    const bool subscribed = entity.has_value() &&
        (event_type == TriggerEventType::kExpired
             ? world.registry().all_of<OnExpiredTriggerTag>(*entity)
             : world.registry().all_of<OnProjectileImpactTriggerTag>(*entity));
    if (!subscribed) {
        return;
    }
    std::optional<CompiledActionGraphBinding> binding =
        projectile_trigger_binding(world, projectile, event_type);
    if (!binding.has_value()) {
        return;
    }
    const TriggerEvent event{
        event_type,
        identity.net_id,
        projectile.shooter_net_id,
        target,
        position,
        direction,
        event_type == TriggerEventType::kProjectileImpact
            ? std::optional<ProjectileImpactPayload>{ProjectileImpactPayload{
                  projectile.projectile_template_id,
                  projectile.action_instance_id,
                  projectile.weapon_id,
                  historical,
              }}
            : std::nullopt,
        std::nullopt,
        // The heading the projectile itself was on, which is not what
        // `direction` reports once an area effect fans this event out per
        // target. Read from initial_velocity rather than the live velocity so
        // that a parabolic shot reports where it was aimed rather than where
        // gravity has since turned it; a stationary area effect has no heading
        // at all and reports zero, which the loader is what keeps a graph from
        // asking for.
        normalized_or(projectile.initial_velocity, glm::vec3{0.0f}),
        // A projectile is where it struck or expired, so its own position is
        // the event's. An area effect reports its centre separately, from
        // area_effect_system, since there the two differ per target.
        position,
        surface_normal,
    };
    ActionExecutionProvenance provenance{
        trigger_request_id(current_tick, identity.net_id, event_type, sequence),
        projectile.action_instance_id,
        current_tick,
        projectile.shooter_net_id,
        identity.owner_peer,
        projectile.weapon_id,
        ActionAuthoritySource::kAuthoritativeSimulation,
    };
    provenance.launch_salt = projectile.launch_salt;
    trigger_events->push_back(ActionGraphQueuedTrigger{
        std::move(*binding),
        identity.net_id,
        event,
        provenance,
        sequence,
    });
}

// `committed_subjects`, when given, receives the subject of every batch that
// committed or had already committed -- so a caller can tell which of the
// triggers it queued actually took effect.
// Spawns are run here, against the world alone. A batch that does anything
// else -- puts a status on what a bolt struck -- needs the engine's executor,
// so it goes to `forwarded`, which the engine drains once per tick with the
// area effect and melee batches; with nowhere to forward it, it is dropped as
// it always was.
void execute_queued_trigger_events(
    World& world,
    std::vector<ActionGraphQueuedTrigger>* trigger_events,
    float fixed_delta_seconds,
    std::vector<KernelEvent>* events,
    std::vector<NetId>* committed_subjects = nullptr,
    std::vector<ActionGraphCommandBatch>* forwarded = nullptr) {
    if (trigger_events == nullptr) {
        return;
    }
    std::vector<ActionGraphCommandBatch> command_batches;
    if (!dispatch_action_graph_triggers(
            trigger_events, &command_batches, nullptr)) {
        return;
    }
    for (const ActionGraphCommandBatch& batch : command_batches) {
        const World::ActionGraphDedupKey dedup_key{
            batch.provenance.requester_peer != 0u
                ? batch.provenance.requester_peer
                : batch.provenance.owner_peer,
            batch.provenance.request_id,
            batch.event.type,
            batch.sequence,
        };
        if (batch.provenance.request_id == 0u) {
            continue;
        }
        if (world.action_graph_batch_processed(
                dedup_key.requester_peer,
                dedup_key.request_id,
                dedup_key.event_type,
                dedup_key.sequence)) {
            if (committed_subjects != nullptr) {
                committed_subjects->push_back(batch.event.subject);
            }
            continue;
        }
        const bool spawns_only = std::all_of(
            batch.commands.begin(),
            batch.commands.end(),
            [](const ActionGraphCommand& graph_command) {
                return std::holds_alternative<ActionSpawnProjectileCommand>(graph_command);
            });
        if (!spawns_only) {
            if (forwarded != nullptr) {
                forwarded->push_back(batch);
                if (committed_subjects != nullptr) {
                    committed_subjects->push_back(batch.event.subject);
                }
            }
            continue;
        }
        const bool valid = std::all_of(
            batch.commands.begin(),
            batch.commands.end(),
            [&](const ActionGraphCommand& graph_command) {
                return world.find_projectile_template(
                           std::get<ActionSpawnProjectileCommand>(graph_command)
                               .projectile_template_id) != nullptr;
            });
        if (!valid) {
            continue;
        }
        if (!world.reserve_action_graph_batch_capacity(1u)) {
            continue;
        }
        const World::ActionGraphDedupReservationResult reservation =
            world.reserve_action_graph_batch(dedup_key);
        if (reservation != World::ActionGraphDedupReservationResult::kReserved) {
            world.release_action_graph_batch_capacity(1u);
            continue;
        }
        bool committed = true;
        float line_ground_y = 0.0f;
        for (const ActionGraphCommand& graph_command : batch.commands) {
            const auto* command =
                std::get_if<ActionSpawnProjectileCommand>(&graph_command);
            glm::vec3 spawn_position = command->position;
            if (command->line_index != 0u &&
                !settle_line_spawn(
                    world.collision_world(),
                    command->line_index,
                    command->line_origin,
                    &line_ground_y,
                    &spawn_position)) {
                continue;
            }
            const RuntimeProjectileTemplate* projectile_template =
                world.find_projectile_template(command->projectile_template_id);
            if (!spawn_projectile_from_template(
                world,
                *projectile_template,
                command->provenance.owner_peer,
                command->provenance.instigator,
                command->provenance.source_weapon_id,
                command->provenance.action_instance_id,
                spawn_position,
                command->direction,
                command->provenance.server_tick,
                fixed_delta_seconds,
                events,
                nullptr,
                command->lifetime_ticks,
                command->extra_lifetime_ticks,
                command->provenance.launch_salt)) {
                committed = false;
                break;
            }
        }
        if (committed) {
            world.commit_action_graph_batch(
                dedup_key, batch.provenance.server_tick);
            if (committed_subjects != nullptr) {
                committed_subjects->push_back(batch.event.subject);
            }
        } else {
            world.cancel_action_graph_batch(dedup_key);
        }
    }
}

ProjectileHitOutcome process_projectile_hit_records(
    World& world,
    const NetworkIdentity& identity,
    ProjectileState& projectile,
    const std::vector<ProjectileHitRecord>& records,
    const glm::vec3& fallback_position,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    std::uint64_t hit_time_us,
    std::vector<KernelEvent>* events,
    DamagePipeline* damage_pipeline,
    std::vector<ActionGraphQueuedTrigger>* trigger_events) {
    ProjectileHitOutcome outcome{};
    if (records.empty()) {
        return outcome;
    }

    if (projectile.hit_response == ProjectileHitResponse::kContinue &&
        projectile.damage_shape == ProjectileDamageShape::kPiercingSegment &&
        projectile.damage > 0) {
        for (const ProjectileHitRecord& record : records) {
            if (projectile.hit_count >= projectile.max_hit_count) {
                break;
            }
            if (!is_actor_hit(record.hit.identity.kind)) {
                queue_projectile_trigger(
                    world,
                    identity,
                    projectile,
                    TriggerEventType::kProjectileImpact,
                    0,
                    record.hit.position,
                    normalized_or(
                        record.hit.position - projectile.previous_position,
                        glm::vec3{1.0f, 0.0f, 0.0f}),
                    current_tick,
                    record.sequence_id,
                    false,
                    trigger_events,
                    record.hit.normal);
                outcome.destroy_projectile = true;
                return outcome;
            }
            if (!damage_source_may_damage(
                    world, projectile.collision_mask, record.target_net_id)) {
                continue;
            }
            damage_pipeline->submit_damage_request(with_projectile_stagger(
                damage_request_from_hit(
                    current_tick,
                    record.sequence_id,
                    identity.net_id,
                    identity.owner_peer,
                    projectile.weapon_id,
                    projectile.damage,
                    hit_time_us,
                    record.hit),
                world,
                projectile.projectile_template_id));
            ++projectile.hit_count;
        }
        outcome.destroy_projectile = projectile.hit_count >= projectile.max_hit_count;
        return outcome;
    }

    const glm::vec3 impact_position =
        records.empty() ? fallback_position : records.front().hit.position;
    const glm::vec3 impact_direction =
        normalized_or(
            impact_position - projectile.previous_position,
            glm::vec3{1.0f, 0.0f, 0.0f});
    queue_projectile_trigger(
        world,
        identity,
        projectile,
        TriggerEventType::kProjectileImpact,
        is_actor_hit(records.front().hit.identity.kind)
            ? records.front().target_net_id
            : 0,
        impact_position,
        impact_direction,
        current_tick,
        records.front().sequence_id,
        false,
        trigger_events,
        is_actor_hit(records.front().hit.identity.kind)
            ? glm::vec3{0.0f}
            : records.front().hit.normal);

    // No-op while only actors are reachable here -- they carry no GameplaySide,
    // so the rule admits every one of them. It is in place so that widening what
    // a direct hit can touch cannot silently reintroduce a weapon that levels
    // its own side's cover.
    if (projectile.damage_shape == ProjectileDamageShape::kDirectHit &&
        projectile.damage > 0 &&
        is_actor_hit(records.front().hit.identity.kind) &&
        damage_source_may_damage(
            world, projectile.collision_mask, records.front().target_net_id)) {
        damage_pipeline->submit_damage_request(with_projectile_stagger(
            damage_request_at(
                current_tick,
                0,
                identity.net_id,
                records.front().target_net_id,
                identity.owner_peer,
                projectile.weapon_id,
                projectile.damage,
                hit_time_us,
                impact_position,
                static_cast<std::uint16_t>(
                    records.front().hit.identity.hit_zone)),
            world,
            projectile.projectile_template_id));
    }

    outcome.destroy_projectile = true;
    return outcome;
}

// One tick of a projectile that hops along the ground (hit_response kBounce).
// Each contact with the world starts the next hop, as a new closed-form flight
// from where it is; the max_hit_count-th ends it. Actors are not contacts: each
// is hit once in the whole flight and passed. Returns false when it is over.
bool advance_bouncing_projectile(
    World& world,
    entt::entity entity,
    const NetworkIdentity& identity,
    const RuntimeProjectileTemplate& projectile_template,
    Transform& transform,
    Velocity& velocity,
    ProjectileState& projectile,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    DamagePipeline* damage_pipeline,
    std::vector<ActionGraphQueuedTrigger>* trigger_events) {
    // More than one contact in a tick is a corner; past this it waits there.
    constexpr int kMaxLegsPerTick = 4;
    constexpr float kLevelNormalY = 0.5f;
    constexpr float kSkinMeters = 0.01f;
    std::vector<NetId>& hit_actors =
        world.registry().get_or_emplace<ProjectileBounceRuntime>(entity).hit_actors;
    const auto velocity_at = [&](std::uint32_t age) {
        return projectile_velocity_at(
            projectile.initial_velocity,
            projectile.motion_model,
            projectile.gravity,
            static_cast<float>(age) * fixed_delta_seconds);
    };
    glm::vec3 from = transform.position;
    glm::vec3 leg_velocity = velocity_at(projectile.age_ticks);
    ++projectile.age_ticks;
    glm::vec3 to = projectile_position_at(
        projectile.spawn_position,
        projectile.initial_velocity,
        projectile.motion_model,
        projectile.gravity,
        static_cast<float>(projectile.age_ticks) * fixed_delta_seconds);
    velocity.linear = velocity_at(projectile.age_ticks);
    transform.position = to;
    if (world.collision_world() == nullptr) {
        return true;
    }
    physics::CollisionQueryFilter filter =
        collision_filter_from_mask(projectile.collision_mask);
    filter.ignored_entity_net_id = projectile.shooter_net_id;
    // Nor whom its shooter rides: it can come back off a wall.
    NetId shooter_mount = 0;
    if (const auto shooter = world.find_entity(projectile.shooter_net_id);
        shooter.has_value() && world.registry().all_of<Riding, CarriedBy>(*shooter)) {
        shooter_mount = world.registry().get<CarriedBy>(*shooter).carrier_entity_id;
    }
    const std::uint64_t hit_time_us = tick_time_us(current_tick, fixed_delta_seconds);
    float remaining_seconds = fixed_delta_seconds;
    bool bounced = false;
    for (int leg = 0; leg < kMaxLegsPerTick; ++leg) {
        const glm::vec3 displacement = to - from;
        const std::vector<physics::CollisionHit> hits = query_projectile_collision_hits(
            *world.collision_world(), projectile, from, to, filter);
        const physics::CollisionHit* contact = nullptr;
        for (const physics::CollisionHit& hit : hits) {
            // Leaving a surface it is still against is not meeting it.
            if (!is_actor_hit(hit.identity.kind) &&
                glm::dot(hit.normal, displacement) < 0.0f &&
                (contact == nullptr || hit.fraction < contact->fraction)) {
                contact = &hit;
            }
        }
        const glm::vec3 heading = normalized_or(
            glm::vec3{displacement.x, 0.0f, displacement.z},
            projectile.spawn_direction);
        std::uint32_t sequence = static_cast<std::uint32_t>(hit_actors.size());
        for (const physics::CollisionHit& hit : hits) {
            const NetId actor = hit.identity.entity_net_id;
            if (!is_actor_hit(hit.identity.kind) ||
                (shooter_mount != 0u && actor == shooter_mount) ||
                (contact != nullptr && hit.fraction > contact->fraction) ||
                contains_net_id(hit_actors, actor) ||
                !damage_source_may_damage(world, projectile.collision_mask, actor)) {
                continue;
            }
            hit_actors.push_back(actor);
            queue_projectile_trigger(
                world,
                identity,
                projectile,
                TriggerEventType::kProjectileImpact,
                actor,
                hit.position,
                heading,
                current_tick,
                sequence,
                false,
                trigger_events);
            if (projectile.damage_shape != ProjectileDamageShape::kNone &&
                projectile.damage > 0) {
                damage_pipeline->submit_damage_request(with_projectile_stagger(
                    damage_request_from_hit(
                        current_tick,
                        sequence,
                        identity.net_id,
                        identity.owner_peer,
                        projectile.weapon_id,
                        projectile.damage,
                        hit_time_us,
                        hit),
                    world,
                    projectile.projectile_template_id));
            }
            ++sequence;
        }
        if (contact == nullptr) {
            break;
        }
        const glm::vec3 at =
            from + displacement * contact->fraction + contact->normal * kSkinMeters;
        transform.position = at;
        if (++projectile.hit_count >= projectile.max_hit_count) {
            return false;
        }
        bounced = true;
        const float used = remaining_seconds * contact->fraction;
        remaining_seconds -= used;
        leg_velocity += projectile.gravity * used;
        if (contact->normal.y > kLevelNormalY) {
            leg_velocity = heading * projectile_template.bounce_horizontal_speed;
            leg_velocity.y = projectile_template.bounce_up_speed;
        } else {
            leg_velocity -=
                2.0f * std::min(0.0f, glm::dot(leg_velocity, contact->normal)) *
                contact->normal;
        }
        from = at;
        to = at + leg_velocity * remaining_seconds +
            0.5f * projectile.gravity * remaining_seconds * remaining_seconds;
        transform.position = to;
    }
    if (bounced) {
        // The next hop is flown from here; what is left of its life goes along.
        projectile.spawn_position = transform.position;
        projectile.initial_velocity =
            leg_velocity + projectile.gravity * remaining_seconds;
        projectile.max_lifetime_ticks -=
            std::min(projectile.max_lifetime_ticks - 1u, projectile.age_ticks);
        projectile.age_ticks = 0;
        velocity.linear = projectile.initial_velocity;
    }
    return true;
}

std::optional<ProjectileInteractionMatch> match_projectile_interaction_rule(
    const std::vector<ProjectileInteractionRule>& rules,
    NetId lhs_net_id,
    const ProjectileState& lhs_projectile,
    NetId rhs_net_id,
    const ProjectileState& rhs_projectile,
    const glm::vec3& position) {
    for (const ProjectileInteractionRule& rule : rules) {
        if (rule.lhs_weapon_id == lhs_projectile.weapon_id &&
            rule.rhs_weapon_id == rhs_projectile.weapon_id) {
            return ProjectileInteractionMatch{
                lhs_net_id,
                rhs_net_id,
                position,
                &rule,
                true,
            };
        }
        if (rule.symmetric &&
            rule.lhs_weapon_id == rhs_projectile.weapon_id &&
            rule.rhs_weapon_id == lhs_projectile.weapon_id) {
            return ProjectileInteractionMatch{
                lhs_net_id,
                rhs_net_id,
                position,
                &rule,
                false,
            };
        }
    }
    return std::nullopt;
}

bool projectile_can_interact_with_projectiles(const ProjectileState& projectile) {
    return (projectile.collision_mask & kCollisionLayerProjectile) != 0;
}

float projectile_interaction_radius(const ProjectileState& projectile) {
    if (!projectile.has_collision_geometry) {
        return 0.25f;
    }
    if (projectile.collision_geometry.shape_type == ColliderShapeType::kSphere) {
        return std::max(0.0f, projectile.collision_geometry.radius);
    }
    if (projectile.collision_geometry.shape_type == ColliderShapeType::kAabb ||
        projectile.collision_geometry.shape_type ==
            ColliderShapeType::kOrientedBox) {
        return glm::length(projectile.collision_geometry.half_extents);
    }
    return 0.25f;
}

void collect_projectile_interaction_matches(
    World& world,
    std::vector<ProjectileInteractionMatch>* matches) {
    matches->clear();
    if (world.projectile_interaction_rules().empty()) {
        return;
    }

    const std::vector<ProjectileEntityRef> projectiles =
        sorted_projectile_entities(world);
    for (std::size_t lhs_index = 0; lhs_index < projectiles.size(); ++lhs_index) {
        const ProjectileEntityRef& lhs_ref = projectiles[lhs_index];
        if (!world.registry().valid(lhs_ref.entity) ||
            !world.registry().all_of<NetworkIdentity, Transform, ProjectileState>(
                lhs_ref.entity)) {
            continue;
        }
        const NetworkIdentity& lhs_identity =
            world.registry().get<NetworkIdentity>(lhs_ref.entity);
        const Transform& lhs_transform =
            world.registry().get<Transform>(lhs_ref.entity);
        const ProjectileState& lhs_projectile =
            world.registry().get<ProjectileState>(lhs_ref.entity);
        if (!projectile_can_interact_with_projectiles(lhs_projectile)) {
            continue;
        }
        for (std::size_t rhs_index = lhs_index + 1;
             rhs_index < projectiles.size();
             ++rhs_index) {
            const ProjectileEntityRef& rhs_ref = projectiles[rhs_index];
            if (!world.registry().valid(rhs_ref.entity) ||
                !world.registry().all_of<NetworkIdentity, Transform, ProjectileState>(
                    rhs_ref.entity)) {
                continue;
            }
            const NetworkIdentity& rhs_identity =
                world.registry().get<NetworkIdentity>(rhs_ref.entity);
            const Transform& rhs_transform =
                world.registry().get<Transform>(rhs_ref.entity);
            const ProjectileState& rhs_projectile =
                world.registry().get<ProjectileState>(rhs_ref.entity);
            if (!projectile_can_interact_with_projectiles(rhs_projectile) ||
                (lhs_identity.owner_peer != 0 &&
                 lhs_identity.owner_peer == rhs_identity.owner_peer)) {
                continue;
            }

            const glm::vec3 relative_start =
                lhs_projectile.previous_position -
                rhs_projectile.previous_position;
            const glm::vec3 relative_delta =
                (lhs_transform.position - rhs_transform.position) -
                relative_start;
            const float delta_length_squared = glm::dot(
                relative_delta, relative_delta);
            const float fraction = delta_length_squared <= 0.000001f
                ? 0.0f
                : glm::clamp(
                      -glm::dot(relative_start, relative_delta) /
                          delta_length_squared,
                      0.0f,
                      1.0f);
            const glm::vec3 separation =
                relative_start + relative_delta * fraction;
            const float radius = projectile_interaction_radius(lhs_projectile) +
                                 projectile_interaction_radius(rhs_projectile);
            if (glm::dot(separation, separation) > radius * radius) {
                continue;
            }
            const glm::vec3 lhs_position = glm::mix(
                lhs_projectile.previous_position,
                lhs_transform.position,
                fraction);
            const glm::vec3 rhs_position = glm::mix(
                rhs_projectile.previous_position,
                rhs_transform.position,
                fraction);
            const std::optional<ProjectileInteractionMatch> match =
                match_projectile_interaction_rule(
                    world.projectile_interaction_rules(),
                    lhs_identity.net_id,
                    lhs_projectile,
                    rhs_identity.net_id,
                    rhs_projectile,
                    (lhs_position + rhs_position) * 0.5f);
            if (match.has_value()) {
                matches->push_back(*match);
            }
        }
    }

    std::sort(
        matches->begin(),
        matches->end(),
        [](const ProjectileInteractionMatch& lhs,
           const ProjectileInteractionMatch& rhs) {
            const NetId lhs_min = std::min(lhs.lhs_net_id, lhs.rhs_net_id);
            const NetId lhs_max = std::max(lhs.lhs_net_id, lhs.rhs_net_id);
            const NetId rhs_min = std::min(rhs.lhs_net_id, rhs.rhs_net_id);
            const NetId rhs_max = std::max(rhs.lhs_net_id, rhs.rhs_net_id);
            if (lhs_min != rhs_min) {
                return lhs_min < rhs_min;
            }
            return lhs_max < rhs_max;
        });
}

void process_projectile_interactions(
    World& world,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    std::vector<KernelEvent>* events,
    std::vector<NetId>* projectiles_to_destroy) {
    std::vector<ProjectileInteractionMatch> matches;
    collect_projectile_interaction_matches(world, &matches);
    std::vector<NetId> consumed_projectiles;
    for (const ProjectileInteractionMatch& match : matches) {
        if (contains_net_id(consumed_projectiles, match.lhs_net_id) ||
            contains_net_id(consumed_projectiles, match.rhs_net_id)) {
            continue;
        }
        if (match.rule == nullptr) {
            continue;
        }

        const bool destroy_lhs = match.lhs_is_rule_lhs ? match.rule->destroy_lhs
                                                       : match.rule->destroy_rhs;
        const bool destroy_rhs = match.lhs_is_rule_lhs ? match.rule->destroy_rhs
                                                       : match.rule->destroy_lhs;
        if (destroy_lhs) {
            push_unique_net_id(projectiles_to_destroy, match.lhs_net_id);
            push_unique_net_id(&consumed_projectiles, match.lhs_net_id);
        }
        if (destroy_rhs) {
            push_unique_net_id(projectiles_to_destroy, match.rhs_net_id);
            push_unique_net_id(&consumed_projectiles, match.rhs_net_id);
        }

        if (match.rule->spawn_projectile_template_id != 0u) {
            const NetId source_net_id =
                match.lhs_is_rule_lhs ? match.lhs_net_id : match.rhs_net_id;
            PeerId owner_peer = 0;
            // What it spawns was fired, in effect, by the rule's left-hand
            // projectile, so it carries that projectile's weapon.
            std::uint8_t source_weapon_id = 0;
            const auto source_entity = world.find_entity(source_net_id);
            if (source_entity.has_value() &&
                world.registry().all_of<NetworkIdentity>(*source_entity)) {
                owner_peer =
                    world.registry().get<NetworkIdentity>(*source_entity).owner_peer;
            }
            if (source_entity.has_value() &&
                world.registry().all_of<ProjectileState>(*source_entity)) {
                source_weapon_id =
                    world.registry().get<ProjectileState>(*source_entity).weapon_id;
            }
            const RuntimeProjectileTemplate* spawn_template =
                world.find_projectile_template(
                    match.rule->spawn_projectile_template_id);
            if (spawn_template == nullptr) {
                continue;
            }
            (void)spawn_projectile_from_template(
                world,
                *spawn_template,
                owner_peer,
                source_net_id,
                source_weapon_id,
                0,
                match.position,
                glm::vec3{1.0f, 0.0f, 0.0f},
                current_tick,
                fixed_delta_seconds,
                events,
                nullptr);
        }
    }
}

// The way a descent travels, from its two picks.
glm::vec3 descent_travel(float elevation, float azimuth) {
    const glm::vec3 across{std::cos(azimuth), 0.0f, std::sin(azimuth)};
    return across * std::cos(elevation) -
        glm::vec3{0.0f, std::sin(elevation), 0.0f};
}

// Whether a fall along `travel` reaches `landing` with nothing of the map in
// the way. Terrain only, on purpose: every static obstacle is an entity (a
// prop, an ice pillar, a dropped item), which a client may not have, or may
// have in another place, on the tick it derives this -- and it must come to
// the server's answer.
bool descent_is_clear(
    const RuntimeProjectileTemplate& projectile_template,
    const physics::PhysicsWorld& map,
    const glm::vec3& landing,
    const glm::vec3& travel,
    float path_length) {
    // What it touches this close to the landing is the landing: the slope it
    // comes down on, a step beside it.
    const float arrival = 1.0f + projectile_template.collision_geometry.radius;
    if (path_length <= arrival) {
        return true;
    }
    const physics::CollisionQueryFilter filter = collision_filter_from_mask(
        projectile_template.collision_mask & KERNEL_COLLISION_LAYER_TERRAIN);
    // Looked at from the landing first. A cast meets a mesh's front faces
    // only, so a fall that starts inside a hill or a trunk leaves it unseen;
    // backwards, its way in is a front face.
    physics::RayCastRequest back{};
    back.origin = landing - travel * arrival;
    back.direction = -travel;
    back.max_distance = path_length - arrival;
    back.filter = filter;
    physics::CollisionHit hit{};
    if (map.ray_cast_closest(back, &hit)) {
        return false;
    }
    // Then the very query the flight makes, over all of it at once.
    ProjectileState body;
    body.collision_query_mode = projectile_template.collision_query_mode;
    body.collision_geometry = projectile_template.collision_geometry;
    body.has_collision_geometry = projectile_template.has_collision_geometry;
    const std::vector<physics::CollisionHit> hits =
        query_projectile_collision_hits_impl(
            map, body, landing - travel * path_length, landing, filter);
    return hits.empty() ||
        glm::length(hits.front().position - landing) <= arrival;
}

}  // namespace

std::uint64_t projectile_launch_seed(
    NetId instigator,
    std::uint32_t action_instance_id,
    std::uint32_t projectile_template_id,
    std::uint32_t salt) {
    // splitmix64's finalizer, applied once per 64-bit word of input
    // (deterministic_random.h). Unchanged since before that header: every
    // seeded spread already shipped depends on these exact bits.
    std::uint64_t seed = deterministic_mix(
        (static_cast<std::uint64_t>(instigator) << 32) | action_instance_id);
    seed = deterministic_combine(
        seed, (static_cast<std::uint64_t>(projectile_template_id) << 32) | salt);
    return seed;
}

bool spawn_projectile_at(
    World& world,
    const RuntimeProjectileTemplate& projectile_template,
    PeerId owner_peer,
    NetId shooter_net_id,
    std::uint8_t weapon_id,
    std::uint32_t action_instance_id,
    const glm::vec3& position,
    const glm::vec3& direction,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    std::vector<KernelEvent>* events,
    NetId strike_target_net_id,
    std::uint32_t launch_salt) {
    return spawn_projectile_from_template(
        world,
        projectile_template,
        owner_peer,
        shooter_net_id,
        weapon_id,
        action_instance_id,
        position,
        direction,
        current_tick,
        fixed_delta_seconds,
        events,
        nullptr,
        0,
        0,
        launch_salt,
        strike_target_net_id);
}

ProjectileLaunch descent_launch(
    const RuntimeProjectileTemplate& projectile_template,
    const glm::vec3& target,
    std::uint64_t seed,
    float fixed_delta_seconds,
    const physics::PhysicsWorld* ground) {
    const float height = projectile_template.launch_height;
    // Land on whatever is under the target within the fall height. A steep
    // fall probes from as high as it starts: its path is close to vertical, so
    // the first surface under that point is the one the fall would meet anyway
    // -- a hill above the target, or a roof over it. A slanted one comes in
    // under a roof, so it only looks for the ground near the target.
    constexpr float kSlantedBelowDegrees = 70.0f;
    constexpr float kSlantedProbeMeters = 10.0f;
    const float probe_height =
        projectile_template.launch_elevation_max_degrees < kSlantedBelowDegrees
        ? std::min(height, kSlantedProbeMeters)
        : height;
    glm::vec3 landing = target;
    // The same with props left out: what a clear path is looked for from.
    glm::vec3 map_landing = target;
    if (ground != nullptr && height > 0.0f) {
        physics::RayCastRequest probe{};
        probe.origin = target + glm::vec3{0.0f, probe_height, 0.0f};
        probe.direction = glm::vec3{0.0f, -1.0f, 0.0f};
        probe.max_distance = probe_height + height;
        probe.filter = collision_filter_from_mask(
            KERNEL_COLLISION_LAYER_TERRAIN |
            KERNEL_COLLISION_LAYER_STATIC_OBSTACLE);
        const std::vector<physics::CollisionHit> hits =
            ground->ray_cast_all(probe);
        if (!hits.empty()) {
            landing = hits.front().position;
        }
        for (const physics::CollisionHit& hit : hits) {
            if (hit.identity.kind == physics::CollisionObjectKind::kTerrain) {
                map_landing = hit.position;
                break;
            }
        }
    }

    // Two separate 24-bit fields of the seed as fractions in [0, 1): exact in
    // a float, and the same on every platform. The top one picks the
    // elevation, the next one the azimuth.
    const float fraction =
        static_cast<float>(seed >> 40) * (1.0f / 16777216.0f);
    const float turn =
        static_cast<float>((seed >> 16) & 0xFFFFFFu) * (1.0f / 16777216.0f);
    float elevation = glm::radians(
        projectile_template.launch_elevation_min_degrees +
        (projectile_template.launch_elevation_max_degrees -
         projectile_template.launch_elevation_min_degrees) *
            fraction);
    constexpr float kFullTurn = 6.28318530717958647692f;
    float azimuth = turn * kFullTurn;
    if (projectile_template.launch_clear_path && ground != nullptr) {
        // The pick itself, then the same elevation from ever further to either
        // side of it, all the way round; then all of that again at the
        // steepest authored elevation. With none clear, the steepest from the
        // picked side: it has the least to fall past.
        constexpr int kAzimuths = 12;
        const float steepest = glm::radians(
            projectile_template.launch_elevation_max_degrees);
        const float picked[] = {elevation, steepest};
        const float picked_azimuth = azimuth;
        elevation = steepest;
        bool found = false;
        for (int index = 0; index < 2 * kAzimuths && !found; ++index) {
            const int step = index % kAzimuths;
            const int side = step % 2 == 0 ? -(step / 2) : (step + 1) / 2;
            const float try_elevation = picked[index / kAzimuths];
            const float try_azimuth = picked_azimuth +
                static_cast<float>(side) * (kFullTurn / kAzimuths);
            if (descent_is_clear(
                    projectile_template,
                    *ground,
                    map_landing,
                    descent_travel(try_elevation, try_azimuth),
                    height / std::sin(try_elevation))) {
                elevation = try_elevation;
                azimuth = try_azimuth;
                found = true;
            }
        }
    }
    const glm::vec3 travel = descent_travel(elevation, azimuth);
    const float path_length = height / std::sin(elevation);
    const float fall_seconds =
        static_cast<float>(projectile_template.launch_fall_ticks) *
        fixed_delta_seconds;

    ProjectileLaunch launch;
    launch.origin = landing - travel * path_length;
    launch.velocity = fall_seconds > 0.0f
        ? travel * (path_length / fall_seconds)
        : glm::vec3{0.0f};
    return launch;
}

bool settle_line_spawn(
    const physics::PhysicsWorld* ground,
    std::uint32_t line_index,
    const glm::vec3& line_origin,
    float* ground_y,
    glm::vec3* position) {
    constexpr float kRise = 5.0f;
    constexpr float kDrop = 8.0f;
    // Far enough under the origin for a caster in mid-jump.
    constexpr float kOriginDrop = 40.0f;
    if (ground == nullptr) {
        return true;
    }
    physics::RayCastRequest probe{};
    probe.direction = glm::vec3{0.0f, -1.0f, 0.0f};
    probe.filter = collision_filter_from_mask(
        KERNEL_COLLISION_LAYER_TERRAIN |
        KERNEL_COLLISION_LAYER_STATIC_OBSTACLE);
    physics::CollisionHit hit{};
    if (line_index == 1u) {
        probe.origin = line_origin + glm::vec3{0.0f, 0.1f, 0.0f};
        probe.max_distance = kOriginDrop;
        *ground_y = ground->ray_cast_closest(probe, &hit)
            ? hit.position.y
            : line_origin.y;
    }
    probe.origin = glm::vec3{position->x, *ground_y + kRise, position->z};
    probe.max_distance = kRise + kDrop;
    hit = {};
    // A hit at no distance is a probe that began inside a solid: something
    // taller than the rise stands there.
    if (!ground->ray_cast_closest(probe, &hit) || hit.distance <= 1e-3f) {
        return false;
    }
    *ground_y = hit.position.y;
    *position = hit.position;
    return true;
}

bool spawn_action_graph_projectile(
    World& world,
    std::uint32_t projectile_template_id,
    PeerId owner_peer,
    NetId instigator,
    std::uint32_t action_instance_id,
    const glm::vec3& position,
    const glm::vec3& direction,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    std::uint32_t lifetime_ticks,
    std::uint32_t extra_lifetime_ticks,
    std::uint32_t launch_salt) {
    const RuntimeProjectileTemplate* projectile_template =
        world.find_projectile_template(projectile_template_id);
    // Speed 0 on a standard projectile is a marker, which the catalog only
    // admits with nothing to hit; anything else still needs to travel.
    const bool stationary_marker = projectile_template != nullptr &&
        projectile_template->speed == 0.0f &&
        projectile_template->collision_mask == KERNEL_COLLISION_MASK_NONE;
    const bool derived_speed = projectile_template != nullptr &&
        projectile_template->launch_type != ProjectileLaunchType::kNone;
    if (projectile_template == nullptr ||
        (projectile_template->projectile_type != ProjectileType::kAreaEffect &&
         !stationary_marker && !derived_speed &&
         (!std::isfinite(projectile_template->speed) ||
          projectile_template->speed <= 0.0f))) {
        return false;
    }
    return spawn_projectile_from_template(
        world,
        *projectile_template,
        owner_peer,
        instigator,
        0u,
        action_instance_id,
        position,
        direction,
        current_tick,
        fixed_delta_seconds,
        nullptr,
        nullptr,
        lifetime_ticks,
        extra_lifetime_ticks,
        launch_salt);
}

glm::vec3 projectile_position_at(
    const glm::vec3& origin,
    const glm::vec3& initial_velocity,
    ProjectileMotionModel motion_model,
    const glm::vec3& gravity,
    float elapsed_seconds) {
    if (motion_model == ProjectileMotionModel::kParabolic) {
        return origin + initial_velocity * elapsed_seconds +
               0.5f * gravity * elapsed_seconds * elapsed_seconds;
    }
    return origin + initial_velocity * elapsed_seconds;
}

glm::vec3 projectile_velocity_at(
    const glm::vec3& initial_velocity,
    ProjectileMotionModel motion_model,
    const glm::vec3& gravity,
    float elapsed_seconds) {
    if (motion_model == ProjectileMotionModel::kParabolic) {
        return initial_velocity + gravity * elapsed_seconds;
    }
    return initial_velocity;
}

ground_follow::Config area_ground_follow_config(
    const AreaEffectGroundFollow& ground_follow,
    const glm::vec3& initial_velocity,
    std::uint32_t motion_collision_mask) {
    ground_follow::Config config{};
    config.horizontal_velocity =
        glm::vec3{initial_velocity.x, 0.0f, initial_velocity.z};
    config.hover_height = ground_follow.hover_height;
    config.max_slope_degrees = ground_follow.max_slope_degrees;
    config.step_up = ground_follow.step_up;
    config.probe_depth = ground_follow.probe_depth;
    // A ray at the field's centre. The swept volume a standard projectile
    // takes from its collider would have to stay under hover_height to keep
    // off the ground it rides, and the probe already stops it at anything
    // taller than step_up.
    config.sweep_radius = 0.0f;
    config.filter = collision_filter_from_mask(motion_collision_mask);
    return config;
}

glm::vec3 ground_following_launch_velocity(
    const glm::vec3& direction,
    float speed) {
    const glm::vec3 horizontal{direction.x, 0.0f, direction.z};
    const float length = glm::length(horizontal);
    if (length <= 0.0001f) {
        return glm::vec3{0.0f};
    }
    return horizontal / length * speed;
}

ground_follow::State ground_following_spawn_state(
    const physics::PhysicsWorld* physics_world,
    const ground_follow::Config& config,
    const glm::vec3& spawn_position,
    std::uint32_t catch_up_ticks,
    float fixed_delta_seconds) {
    ground_follow::State state{spawn_position, false};
    if (physics_world == nullptr) {
        return state;
    }
    // Far enough to find the ground under a launch from hand height: the
    // field's own ride plus everything the probe reaches below it. Further
    // than that and it holds its spawn height, as it would over a cliff.
    ground_follow::settle(
        *physics_world,
        config,
        config.hover_height + config.step_up + config.probe_depth,
        &state);
    for (std::uint32_t tick = 0; tick < catch_up_ticks && !state.parked; ++tick) {
        ground_follow::step(*physics_world, config, fixed_delta_seconds, &state);
    }
    return state;
}

std::vector<physics::CollisionHit> query_projectile_collision_hits(
    const physics::PhysicsWorld& collision_world,
    const ProjectileState& projectile,
    const glm::vec3& previous_position,
    const glm::vec3& current_position,
    const physics::CollisionQueryFilter& filter) {
    return query_projectile_collision_hits_impl(
        collision_world,
        projectile,
        previous_position,
        current_position,
        filter);
}

void simulate_projectiles(World& world, float fixed_delta_seconds) {
    simulate_projectiles(world, fixed_delta_seconds, 0, nullptr);
}

void simulate_projectiles(
    World& world,
    float fixed_delta_seconds,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events) {
    simulate_projectiles(world, fixed_delta_seconds, current_tick, events, nullptr);
}

void simulate_projectiles(
    World& world,
    float fixed_delta_seconds,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events,
    DamagePipeline* damage_pipeline) {
    simulate_projectiles(
        world, fixed_delta_seconds, current_tick, events, damage_pipeline, nullptr);
}

void simulate_projectiles(
    World& world,
    float fixed_delta_seconds,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events,
    DamagePipeline* damage_pipeline,
    std::vector<ActionGraphCommandBatch>* forwarded_batches) {
    DamagePipeline local_damage_pipeline;
    DamagePipeline* active_damage_pipeline = damage_pipeline;
    if (active_damage_pipeline == nullptr) {
        active_damage_pipeline = &local_damage_pipeline;
    }
    std::vector<NetId> projectiles_to_destroy;
    std::vector<NetId> held_roots;
    std::vector<ActionGraphQueuedTrigger> trigger_events;

    auto view = world.registry().view<NetworkIdentity, Transform, Velocity, ProjectileState, ProjectileTag>();
    for (const entt::entity entity : view) {
        // Beams carry ProjectileState so they replicate like any other
        // projectile, but simulate_beams owns their lifetime and their
        // transform. Ageing them here expires them on max_lifetime_ticks --
        // which apply_projectile_mechanics sets from beam.lifetime_ticks --
        // while the weapon is still refreshing them, and the refresh never
        // reset age_ticks. The beam was destroyed and respawned under a new
        // net_id every other tick.
        //
        // An area effect is half of that story: simulate_area_effects still
        // owns its expiry, but it is no longer true that it cannot travel.
        // One that authors no speed is still skipped outright, which is what
        // keeps every blast template exactly as cheap here as it was -- the
        // gate below is the authored speed, not the type. Reading
        // initial_velocity is enough to decide it: the loader keeps an area
        // effect on the linear model, so a start of zero stays zero.
        //
        // Advancing is all this does. The hit loop further down still leaves
        // an area effect alone, so a travelling one passes through terrain
        // until a swept query is added there.
        if (world.registry().all_of<ProjectileBeamRuntime>(entity)) {
            continue;
        }
        if (world.registry().all_of<ProjectileAreaEffectRuntime>(entity)) {
            const glm::vec3& area_initial_velocity =
                view.get<ProjectileState>(entity).initial_velocity;
            if (glm::dot(area_initial_velocity, area_initial_velocity) <= 0.0f) {
                continue;
            }
        }
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        Transform& transform = view.get<Transform>(entity);
        Velocity& velocity = view.get<Velocity>(entity);
        ProjectileState& projectile = view.get<ProjectileState>(entity);

        projectile.previous_position = transform.position;
        if (projectile.hit_response == ProjectileHitResponse::kBounce) {
            const RuntimeProjectileTemplate* bouncing =
                world.find_projectile_template(projectile.projectile_template_id);
            if (bouncing == nullptr ||
                !advance_bouncing_projectile(
                    world,
                    entity,
                    identity,
                    *bouncing,
                    transform,
                    velocity,
                    projectile,
                    current_tick,
                    fixed_delta_seconds,
                    active_damage_pipeline,
                    &trigger_events)) {
                push_unique_net_id(&projectiles_to_destroy, identity.net_id);
            }
            continue;
        }
        // A ground-following field is stepped, not evaluated: where it is now
        // depends on every slope it has crossed, so there is no closed form
        // from its spawn point. The solver also owns what stops it, so the
        // straight-line sweep further down is not for it.
        if (const auto* area_effect =
                world.registry().try_get<ProjectileAreaEffectRuntime>(entity);
            area_effect != nullptr && area_effect->ground_follow.enabled) {
            projectile.age_ticks += 1;
            if (world.collision_world() == nullptr) {
                velocity.linear = glm::vec3{0.0f};
                continue;
            }
            ground_follow::State state{transform.position, false};
            const ground_follow::StepResult step = ground_follow::step(
                *world.collision_world(),
                area_ground_follow_config(
                    area_effect->ground_follow,
                    projectile.initial_velocity,
                    area_effect->motion_collision_mask),
                fixed_delta_seconds,
                &state);
            transform.position = state.position;
            velocity.linear = step.velocity;
            if (state.parked) {
                // Parked the way a straight-line field is: a zero
                // initial_velocity is what the gate at the top of this loop
                // reads, so from now on it runs nothing here -- including
                // this assignment, so the velocity has to read zero now or it
                // keeps the parking tick's last step for good.
                projectile.spawn_position = transform.position;
                projectile.initial_velocity = glm::vec3{0.0f};
                velocity.linear = glm::vec3{0.0f};
            }
            continue;
        }
        if (projectile.motion_model == ProjectileMotionModel::kHoming &&
            world.registry().all_of<HomingState>(entity)) {
            advance_homing_projectile(
                world,
                identity.owner_peer,
                projectile,
                transform,
                velocity,
                world.registry().get<HomingState>(entity),
                fixed_delta_seconds,
                current_tick);
        } else {
            const std::uint32_t next_age_ticks = projectile.age_ticks + 1;
            const float next_age_duration =
                static_cast<float>(next_age_ticks) * fixed_delta_seconds;
            transform.position = projectile_position_at(
                projectile.spawn_position,
                projectile.initial_velocity,
                projectile.motion_model,
                projectile.gravity,
                next_age_duration);
            velocity.linear = projectile_velocity_at(
                projectile.initial_velocity,
                projectile.motion_model,
                projectile.gravity,
                next_age_duration);
            projectile.age_ticks = next_age_ticks;
        }

        // A travelling field is swept against the world only if it authored
        // something that stops it. That mask is zero unless asked for, so a
        // field that is happy to cross walls -- and every field that does not
        // move at all, which never reaches this line -- runs no query here.
        if (auto* area_effect =
                world.registry().try_get<ProjectileAreaEffectRuntime>(entity);
            area_effect != nullptr &&
            area_effect->motion_collision_mask != 0u &&
            world.collision_world() != nullptr) {
            physics::CollisionQueryFilter filter =
                collision_filter_from_mask(area_effect->motion_collision_mask);
            const std::vector<physics::CollisionHit> hits =
                query_projectile_collision_hits(
                    *world.collision_world(),
                    projectile,
                    projectile.previous_position,
                    transform.position,
                    filter);
            if (!hits.empty()) {
                // It stops where it met the wall and keeps working from there
                // for the rest of its lifetime, rather than being destroyed:
                // an area effect's expiry belongs to simulate_area_effects, and
                // there is no impact trigger on this path to announce anything
                // else. Zeroing initial_velocity is what parks it -- the gate
                // above reads that, so from now on this entity skips the whole
                // block, sweep included.
                transform.position = hits.front().position;
                projectile.spawn_position = transform.position;
                projectile.initial_velocity = glm::vec3{0.0f};
                velocity.linear = glm::vec3{0.0f};
            }
        }
    }

    process_projectile_interactions(
        world,
        current_tick,
        fixed_delta_seconds,
        events,
        &projectiles_to_destroy);

    auto hit_view = world.registry().view<NetworkIdentity, Transform, ProjectileState, ProjectileTag>();
    for (const entt::entity entity : hit_view) {
        // See the ageing loop above: simulate_beams resolves beam hits and
        // beam expiry. A beam is also the wrong shape for this loop -- it does
        // not travel, so the swept query degenerates -- and any hit it did
        // report would destroy it outright, which is not how a held beam that
        // rests against a wall should behave.
        //
        // The same is true of an area effect, and it is no longer hypothetical:
        // now that fire_projectile copies collision geometry, a weapon-fired
        // field (fire_floor) arrives here with a real overlap volume instead of
        // a degenerate ray, and hit_response kDestroy would kill it on the tick
        // it lands. simulate_area_effects is what resolves its hits.
        if (world.registry().all_of<ProjectileBeamRuntime>(entity) ||
            world.registry().all_of<ProjectileAreaEffectRuntime>(entity)) {
            continue;
        }
        const NetworkIdentity& identity = hit_view.get<NetworkIdentity>(entity);
        if (contains_net_id(projectiles_to_destroy, identity.net_id)) {
            continue;
        }
        const Transform& transform = hit_view.get<Transform>(entity);
        ProjectileState& projectile = hit_view.get<ProjectileState>(entity);

        // A root held for its derived chain has already expired: it hits
        // nothing and fires nothing more, and goes when the chain is over.
        if (projectile.hold_until_tick != 0u) {
            if (current_tick >= projectile.hold_until_tick) {
                push_unique_net_id(&projectiles_to_destroy, identity.net_id);
            }
            continue;
        }

        physics::CollisionQueryFilter filter =
            collision_filter_from_mask(projectile.collision_mask);
        filter.ignored_entity_net_id = projectile.shooter_net_id;
        const physics::PhysicsWorld* collision_world = world.collision_world();
        // A mask of none is a marker that only exists to expire: it has
        // nothing to hit, so it runs no query rather than one that matches
        // nothing.
        const std::vector<physics::CollisionHit> hits =
            collision_world == nullptr ||
                    projectile.collision_mask == KERNEL_COLLISION_MASK_NONE ||
                    // Swept already, hop by hop, as it was moved.
                    projectile.hit_response == ProjectileHitResponse::kBounce
                ? std::vector<physics::CollisionHit>{}
                : query_projectile_collision_hits(
                      *collision_world,
                      projectile,
                      projectile.previous_position,
                      transform.position,
                      filter);
        const bool expired = projectile.max_lifetime_ticks > 0u &&
                             projectile.age_ticks >= projectile.max_lifetime_ticks;
        if (hits.empty() && !expired) {
            continue;
        }

        const std::uint64_t hit_time_us =
            tick_time_us(current_tick, fixed_delta_seconds);
        const std::vector<ProjectileHitRecord> records =
            make_projectile_hit_records(identity.net_id, hits);
        if (!records.empty()) {
            const ProjectileHitOutcome outcome = process_projectile_hit_records(
                world,
                identity,
                projectile,
                records,
                transform.position,
                current_tick,
                fixed_delta_seconds,
                hit_time_us,
                events,
                active_damage_pipeline,
                &trigger_events);
            if (outcome.destroy_projectile) {
                push_unique_net_id(&projectiles_to_destroy, identity.net_id);
            }
            continue;
        }

        queue_projectile_trigger(
            world,
            identity,
            projectile,
            TriggerEventType::kExpired,
            // An actor strike's projectile names the actor it was locked on.
            projectile.strike_target_net_id,
            transform.position,
            normalized_or(
                transform.position - projectile.previous_position,
                projectile.spawn_direction),
            current_tick,
            0,
            false,
            &trigger_events);
        // A replicated root whose expiry starts a derived chain stays until
        // the chain is over, so a client coming into range mid-chain is still
        // handed it and can derive the rest. Only its own spawn is ever sent.
        const RuntimeProjectileTemplate* expired_template =
            world.find_projectile_template(projectile.projectile_template_id);
        if (!projectile.derived && expired_template != nullptr &&
            expired_template->derived_chain_ticks > 0u) {
            projectile.hold_until_tick =
                current_tick + expired_template->derived_chain_ticks + 1u;
            held_roots.push_back(identity.net_id);
            continue;
        }
        push_unique_net_id(&projectiles_to_destroy, identity.net_id);
    }

    std::vector<NetId> committed_subjects;
    execute_queued_trigger_events(
        world, &trigger_events, fixed_delta_seconds, events, &committed_subjects,
        forwarded_batches);
    // A root whose chain did not start is removed now rather than held: a
    // client reads a root that goes before its chain could have ended as the
    // chain being called off.
    for (const NetId root : held_roots) {
        if (std::find(committed_subjects.begin(), committed_subjects.end(), root) ==
            committed_subjects.end()) {
            push_unique_net_id(&projectiles_to_destroy, root);
        }
    }

    std::sort(projectiles_to_destroy.begin(), projectiles_to_destroy.end());
    projectiles_to_destroy.erase(
        std::unique(projectiles_to_destroy.begin(), projectiles_to_destroy.end()),
        projectiles_to_destroy.end());
    for (NetId projectile : projectiles_to_destroy) {
        if (world.destroy(projectile)) {
            push_event(
                events,
                KernelEventType_EntityDestroyed,
                current_tick,
                projectile,
                0,
                KernelDespawnReason_Destroyed);
        }
    }
    if (damage_pipeline == nullptr) {
        active_damage_pipeline->confirm_ready(
            world,
            tick_time_us(current_tick, fixed_delta_seconds),
            current_tick,
            events);
    }
}

bool resolve_projectile_historical_hit(
    World& world,
    const HistoryBuffer& history_buffer,
    NetId projectile_net_id,
    NetId ignored_net_id,
    PeerId owner_peer,
    const ProjectileState& projectile,
    const glm::vec3& origin,
    const glm::vec3& velocity,
    std::uint32_t rewind_tick,
    std::uint32_t current_tick,
    float fixed_delta_seconds,
    std::vector<KernelEvent>* events,
    DamagePipeline* damage_pipeline,
    std::vector<ActionGraphCommandBatch>* forwarded_batches) {
    if (fixed_delta_seconds <= 0.0f || current_tick <= rewind_tick) {
        return false;
    }

    // Only query historical hitboxes along the deterministic catch-up path; the
    // surviving projectile's current transform remains the fast-forwarded state.
    // The frames record no side, so the mask's sides are applied by net id,
    // built once for the whole catch-up rather than once per tick.
    const std::vector<NetId> excluded =
        net_ids_outside_collision_mask(world, projectile.collision_mask);
    glm::vec3 previous_position = origin;
    for (std::uint32_t tick = rewind_tick + 1; tick <= current_tick; ++tick) {
        const float elapsed_seconds =
            static_cast<float>(tick - rewind_tick) * fixed_delta_seconds;
        const glm::vec3 current_position = projectile_position_at(
            origin,
            velocity,
            projectile.motion_model,
            projectile.gravity,
            elapsed_seconds);
        const HistoryFrame* frame = history_buffer.find_frame(tick);
        if (frame != nullptr) {
            HistoricalHitResult hit;
            if (sweep_history_frame(
                    *frame,
                    previous_position,
                    current_position,
                    ignored_net_id,
                    &hit,
                    (projectile.collision_mask &
                     KERNEL_COLLISION_LAYER_LIMB) != 0u,
                    &excluded)) {
                const std::uint64_t hit_time_us =
                    tick_time_us(frame->server_tick, fixed_delta_seconds);
                const NetworkIdentity identity{projectile_net_id, owner_peer};
                std::vector<ActionGraphQueuedTrigger> trigger_events;
                queue_projectile_trigger(
                    world,
                    identity,
                    projectile,
                    TriggerEventType::kProjectileImpact,
                    hit.net_id,
                    hit.impact_position,
                    normalized_or(
                        current_position - previous_position,
                        glm::vec3{1.0f, 0.0f, 0.0f}),
                    current_tick,
                    0,
                    true,
                    &trigger_events);
                if (projectile.damage_shape == ProjectileDamageShape::kDirectHit &&
                    projectile.damage > 0 &&
                    damage_pipeline != nullptr) {
                    damage_pipeline->submit_damage_request(with_projectile_stagger(
                        damage_request_at(
                            current_tick,
                            0,
                            projectile_net_id,
                            hit.net_id,
                            owner_peer,
                            projectile.weapon_id,
                            projectile.damage,
                            hit_time_us,
                            hit.impact_position,
                            hit.volume.hit_zone),
                        world,
                        projectile.projectile_template_id));
                }
                execute_queued_trigger_events(
                    world, &trigger_events, fixed_delta_seconds, events, nullptr,
                    forwarded_batches);
                world.destroy(projectile_net_id);
                return true;
            }
        }
        previous_position = current_position;
    }

    return false;
}

}  // namespace network_example
