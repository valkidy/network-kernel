#include "simulation/public/simulation.h"

#include <algorithm>
#include <cmath>

#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/collision_filter.h"
#include "simulation/public/lock_strike.h"
#include "simulation/public/lock_target_selection.h"

namespace network_example {

glm::vec3 projectile_launch_position(
    const Transform& transform,
    float muzzle_height) {
    return transform.position +
        glm::vec3{0.0f, muzzle_height > 0.0f ? muzzle_height : 1.0f, 0.0f};
}

namespace {

// A lock-on weapon's commit as a lock (lock_strike.h): its cone from the
// weapon, aimed from `origin` along `direction`, locking as many as its shot's
// max_hit_count.
LockStrikeSpec weapon_lock_spec(
    const World& world,
    const WeaponMechanicsDefinition& definition,
    const glm::vec3& origin,
    const glm::vec3& direction) {
    const RuntimeProjectileTemplate* shot =
        world.find_projectile_template(definition.projectile_template_id);
    LockStrikeSpec spec;
    spec.volume.origin = origin;
    spec.volume.aim = direction;
    spec.volume.range = definition.melee_range;
    spec.volume.fov_degrees = definition.melee_fov_degrees;
    spec.volume.max_targets =
        shot == nullptr ? 1u : std::max(1u, shot->max_hit_count);
    spec.projectile_template_id = definition.projectile_template_id;
    spec.collision_mask = definition.collision_mask;
    spec.weapon_id = definition.id;
    spec.damage = definition.damage;
    return spec;
}

const WeaponMechanicsDefinition* weapon_definition_for_entity(
    const World& world,
    entt::entity entity,
    std::uint8_t weapon_id) {
    const std::size_t index = static_cast<std::size_t>(weapon_id);
    if (!world.registry().all_of<WeaponTuning>(entity)) {
        return nullptr;
    }

    const WeaponTuning& tuning = world.registry().get<WeaponTuning>(entity);
    if (!tuning.configured[index]) {
        return nullptr;
    }
    return &tuning.definitions[index];
}

glm::vec3 input_aim_to_world(const KernelPlayerInput& input) {
    glm::vec3 aim{input.aim_dir.x, input.aim_dir.y, input.aim_dir.z};
    if (glm::length(aim) <= 0.0001f) {
        return glm::vec3{1.0f, 0.0f, 0.0f};
    }
    return glm::normalize(aim);
}

glm::vec3 normalized_or(const glm::vec3& value, const glm::vec3& fallback) {
    if (glm::length(value) <= 0.0001f) {
        return fallback;
    }
    return glm::normalize(value);
}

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

std::vector<glm::vec3> pellet_directions(
    const glm::vec3& direction,
    const WeaponMechanicsDefinition& definition) {
    std::vector<glm::vec3> directions;
    directions.reserve(definition.pellet_count);
    if (definition.pellet_count == 0) {
        return directions;
    }

    const glm::vec3 up{0.0f, 1.0f, 0.0f};
    const glm::vec3 side{0.0f, 0.0f, 1.0f};
    for (std::uint8_t pellet = 0; pellet < definition.pellet_count; ++pellet) {
        const int offset = static_cast<int>(pellet) -
                           static_cast<int>(definition.pellet_count / 2);
        const float side_offset = static_cast<float>(offset) * definition.pellet_spread;
        const float up_offset =
            (pellet % 2 == 0 ? 0.5f : -0.5f) * definition.pellet_spread;
        directions.push_back(glm::normalize(direction + side * side_offset + up * up_offset));
    }
    return directions;
}

bool find_hitscan_target(
    World& world,
    const HistoryFrame* rewind_frame,
    NetId shooter_net_id,
    const glm::vec3& origin,
    const glm::vec3& direction,
    float max_range,
    std::uint32_t collision_mask,
    NetId* target_net_id,
    std::uint16_t* target_hit_zone) {
    // An actor with bounds is hit on its bones whatever the mask says, on the
    // rewound path and the live one alike (collision_filter_from_mask); naming
    // the limb layer only matters for a limb without bounds.
    const bool include_limbs =
        (collision_mask & KERNEL_COLLISION_LAYER_LIMB) != 0u;
    if (rewind_frame != nullptr) {
        const std::vector<NetId> excluded =
            net_ids_outside_collision_mask(world, collision_mask);
        HistoricalHitResult hit;
        if (raycast_history_frame(
                *rewind_frame,
                origin,
                direction,
                max_range,
                shooter_net_id,
                &hit,
                include_limbs,
                &excluded)) {
            if (target_net_id != nullptr) {
                *target_net_id = hit.net_id;
            }
            if (target_hit_zone != nullptr) {
                *target_hit_zone = hit.volume.hit_zone;
            }
            return true;
        }
        if (target_net_id != nullptr) {
            *target_net_id = 0;
        }
        return false;
    }

    const physics::PhysicsWorld* collision_world = world.collision_world();
    physics::CollisionHit hit{};
    physics::RayCastRequest request{};
    request.origin = origin;
    request.direction = direction;
    request.max_distance = max_range;
    request.filter.ignored_entity_net_id = shooter_net_id;
    if (collision_mask != 0u) {
        const physics::CollisionQueryFilter authored =
            collision_filter_from_mask(collision_mask);
        request.filter.collision_mask = authored.collision_mask;
        request.filter.object_kind_mask = authored.object_kind_mask;
        request.filter.gameplay_category_mask = authored.gameplay_category_mask;
    }
    if (collision_world == nullptr ||
        !collision_world->ray_cast_closest(request, &hit) ||
        !is_actor_hit(hit.identity.kind)) {
        if (target_net_id != nullptr) {
            *target_net_id = 0;
        }
        return false;
    }
    if (target_net_id != nullptr) {
        *target_net_id = hit.identity.entity_net_id;
    }
    if (target_hit_zone != nullptr) {
        *target_hit_zone = static_cast<std::uint16_t>(hit.identity.hit_zone);
    }
    return true;
}

const HitVolumeSnapshot* find_historical_volume(
    const HistoryFrame* frame,
    NetId net_id) {
    if (frame == nullptr || !frame->valid) {
        return nullptr;
    }
    for (const HitVolumeSnapshot& volume : frame->volumes) {
        if (volume.net_id == net_id && volume.alive != 0) {
            return &volume;
        }
    }
    return nullptr;
}

glm::vec3 compensated_projectile_origin(
    const HistoryFrame* rewind_frame,
    NetId shooter_net_id,
    const Hitbox& shooter_hitbox,
    float muzzle_height,
    const glm::vec3& current_origin) {
    const HitVolumeSnapshot* historical_shooter =
        find_historical_volume(rewind_frame, shooter_net_id);
    if (historical_shooter == nullptr) {
        return current_origin;
    }
    const glm::vec3 muzzle_offset =
        projectile_launch_position(Transform{}, muzzle_height) - shooter_hitbox.center;
    return historical_shooter->center + muzzle_offset;
}

// Where an actor will be in `seconds`, from where the aim met it: along its
// horizontal velocity, held to the fastest it moves under its own power, so a
// slide is not carried on for a second and a half. One thrown by a knockback is
// not going anywhere of its own: under it. A wall in the way stops it there.
glm::vec3 lead_actor(
    World& world,
    NetId actor_net_id,
    NetId shooter_net_id,
    const glm::vec3& from,
    float seconds,
    std::uint32_t ground_mask) {
    const std::optional<entt::entity> actor = world.find_entity(actor_net_id);
    if (!actor.has_value()) return from;
    const Velocity* velocity = world.registry().try_get<Velocity>(*actor);
    if (velocity == nullptr ||
        world.registry().all_of<ImpulseLockout>(*actor)) {
        return from;
    }
    glm::vec3 travel{velocity->linear.x, 0.0f, velocity->linear.z};
    const float speed = glm::length(travel);
    if (speed < 0.01f) return from;
    float led_speed = speed;
    if (const MovementState* movement =
            world.registry().try_get<MovementState>(*actor)) {
        led_speed = std::min(
            speed,
            std::max(
                movement->speed_meters_per_second,
                movement->sprint_speed_meters_per_second *
                        movement->speed_multiplier +
                    movement->speed_additive));
    }
    const glm::vec3 direction = travel / speed;
    const float distance = led_speed * seconds;
    if (distance <= 0.0f) return from;
    physics::RayCastRequest path{};
    path.origin = from;
    path.direction = direction;
    path.max_distance = distance;
    path.filter = collision_filter_from_mask(ground_mask);
    path.filter.ignored_entity_net_id = shooter_net_id;
    physics::CollisionHit wall{};
    if (world.collision_world()->ray_cast_closest(path, &wall)) {
        return wall.position + wall.normal * 0.1f;
    }
    return from + direction * distance;
}

// Where a targeted strike lands, or nothing if the aim does not reach one.
//
// Two rays. The first follows the aim up to max_range and stops on the first
// actor, terrain or static obstacle -- the actor tested where the shooter saw
// it (the rewound frame) when there is one, the world as it is otherwise, and
// the nearer of the two wins so a wall still hides whoever stands behind it.
// Aiming at nothing within range is a refusal, not a point at the end of the
// ray: a strike lands under what the reticle is on, or not at all. The second
// ray drops from that point onto terrain or a static obstacle, passing
// through actors, so aiming at someone lands at their feet.
//
// A server-driven agent (no peer) casts past its own side: it aims at a player,
// not at whichever of its own walks between them.
//
// With `lead_seconds`, an aim that meets an actor lands where that actor will
// be by then (lead_actor); with no ground there -- past a ledge -- under it, as
// without a lead.
std::optional<glm::vec3> resolve_strike_target(
    World& world,
    const HistoryFrame* rewind_frame,
    NetId shooter_net_id,
    const glm::vec3& origin,
    const glm::vec3& direction,
    float max_range,
    float lead_seconds) {
    const physics::PhysicsWorld* collision_world = world.collision_world();
    if (collision_world == nullptr || max_range <= 0.0f) {
        return std::nullopt;
    }
    constexpr std::uint32_t kGroundMask =
        KERNEL_COLLISION_LAYER_TERRAIN | KERNEL_COLLISION_LAYER_STATIC_OBSTACLE;

    bool found = false;
    NetId hit_actor = 0;
    float nearest = max_range;
    glm::vec3 point{0.0f};
    // Off the surface the first ray met, so the drop starts in the open: back
    // along a wall's normal, just above a floor.
    glm::vec3 lift{0.0f};

    physics::RayCastRequest world_ray{};
    world_ray.origin = origin;
    world_ray.direction = direction;
    world_ray.max_distance = max_range;
    world_ray.filter = collision_filter_from_mask(kGroundMask);
    world_ray.filter.ignored_entity_net_id = shooter_net_id;
    physics::CollisionHit world_hit{};
    if (collision_world->ray_cast_closest(world_ray, &world_hit)) {
        found = true;
        nearest = world_hit.distance;
        point = world_hit.position;
        lift = world_hit.normal * 0.1f;
    }

    if (rewind_frame != nullptr) {
        HistoricalHitResult actor_hit;
        if (raycast_history_frame(
                *rewind_frame,
                origin,
                direction,
                max_range,
                shooter_net_id,
                &actor_hit) &&
            actor_hit.distance < nearest) {
            found = true;
            nearest = actor_hit.distance;
            point = actor_hit.impact_position;
            lift = glm::vec3{0.0f};
            hit_actor = actor_hit.net_id;
        }
    } else {
        physics::RayCastRequest actor_ray = world_ray;
        const std::optional<entt::entity> shooter = world.find_entity(shooter_net_id);
        const bool hostile_agent = shooter.has_value() &&
            world.registry().all_of<AgentTag, NetworkIdentity>(*shooter) &&
            world.registry().get<NetworkIdentity>(*shooter).owner_peer == 0u;
        actor_ray.filter = collision_filter_from_mask(
            hostile_agent ? KERNEL_COLLISION_LAYER_PLAYER_SIDE
                          : KERNEL_COLLISION_MASK_ACTOR);
        actor_ray.filter.ignored_entity_net_id = shooter_net_id;
        physics::CollisionHit actor_hit{};
        if (collision_world->ray_cast_closest(actor_ray, &actor_hit) &&
            actor_hit.distance < nearest) {
            found = true;
            nearest = actor_hit.distance;
            point = actor_hit.position;
            lift = glm::vec3{0.0f};
            hit_actor = actor_hit.identity.entity_net_id;
        }
    }
    if (!found) {
        return std::nullopt;
    }

    physics::RayCastRequest drop{};
    drop.direction = glm::vec3{0.0f, -1.0f, 0.0f};
    drop.max_distance = max_range;
    drop.filter = collision_filter_from_mask(kGroundMask);
    physics::CollisionHit ground{};
    if (hit_actor != 0u && lead_seconds > 0.0f) {
        drop.origin =
            lead_actor(
                world, hit_actor, shooter_net_id, point, lead_seconds, kGroundMask) +
            glm::vec3{0.0f, 0.05f, 0.0f};
        if (collision_world->ray_cast_closest(drop, &ground)) {
            return ground.position;
        }
    }
    drop.origin = point + lift + glm::vec3{0.0f, 0.05f, 0.0f};
    if (!collision_world->ray_cast_closest(drop, &ground)) {
        return std::nullopt;
    }
    return ground.position;
}

void apply_hitscan_damage(
    World& world,
    const WeaponMechanicsDefinition& definition,
    const HistoryFrame* rewind_frame,
    std::uint32_t current_tick,
    NetId shooter_net_id,
    PeerId shooter_peer_id,
    const glm::vec3& origin,
    const glm::vec3& direction,
    std::uint64_t hit_time_us,
    std::vector<KernelEvent>* events,
    DamagePipeline* damage_pipeline) {
    if (definition.segment_collider_template_id != 0) {
        ColliderInstance segment{};
        segment.collider_template_id = definition.segment_collider_template_id;
        segment.owner_net_id = shooter_net_id;
        segment.entity_net_id = shooter_net_id;
        segment.entity_type = EntityType::kUnknown;
        segment.shape_type = ColliderShapeType::kSegment;
        segment.purpose_flags = KernelColliderPurpose_Damage;
        segment.layer_mask = kCollisionLayerProjectile;
        segment.segment_start = origin;
        segment.segment_end = origin + direction * definition.max_range;
        segment.world_center = (segment.segment_start + segment.segment_end) * 0.5f;
        segment.lifetime_ticks = 3;
        segment.remaining_ticks = 3;
        segment.has_resolved_damage = true;
        world.collider_registry().add_ephemeral_collider(segment);
    }

    NetId target_net_id = 0;
    std::uint16_t target_hit_zone = kHitZoneUnscaled;
    if (!find_hitscan_target(
            world,
            rewind_frame,
            shooter_net_id,
            origin,
            direction,
            definition.max_range,
            definition.collision_mask,
            &target_net_id,
            &target_hit_zone)) {
        return;
    }

    if (damage_pipeline == nullptr ||
        !damage_pipeline->submit_damage_request(with_projectile_stagger(
            damage_request_at(
                current_tick,
                0,
                shooter_net_id,
                target_net_id,
                shooter_peer_id,
                definition.id,
                definition.damage,
                hit_time_us,
                origin,
                target_hit_zone),
            world,
            definition.projectile_template_id))) {
        return;
    }
}

// A melee swing is a hitscan with a volume instead of a ray: it resolves the
// moment the action commits, spawns nothing, and leaves no entity behind -- no
// net id, no spawn packet, no snapshot record, which is what makes a crowd of
// melee units affordable at all.
//
// The cone is not a Jolt shape; there is none. The reach is queried as a sphere
// and the angle is a filter on what comes back, the same answer the vision cone
// computes. So the fov buys accuracy, not speed: a narrow swing pays the same
// broad phase as a full circle of equal reach, and only shortening the *reach*
// makes it cheaper.
//
// No lag compensation, deliberately. The rewind path can only raycast a history
// frame, and a swing that lands inside a couple of metres has far less to gain
// from rewinding than a rifle shot across the map.
void apply_melee_damage(
    World& world,
    const WeaponMechanicsDefinition& definition,
    std::uint32_t current_tick,
    NetId shooter_net_id,
    PeerId shooter_peer_id,
    const glm::vec3& origin,
    const glm::vec3& direction,
    std::uint64_t hit_time_us,
    std::uint32_t action_instance_id,
    DamagePipeline* damage_pipeline,
    std::vector<ActionGraphCommandBatch>* action_graph_batches,
    // A charge's contact runs every tick of the charge: it skips whoever it
    // has already struck, adds whoever it strikes now, and numbers its hits
    // from a base of its own so they never share a key with a swing of the
    // same actor on the same tick. A swing passes neither.
    std::vector<NetId>* already_struck = nullptr,
    std::uint32_t first_sequence = 0u) {
    if (definition.melee_range <= 0.0f || damage_pipeline == nullptr) {
        return;
    }
    physics::PhysicsWorld* collision_world = world.collision_world();
    if (collision_world == nullptr) {
        return;
    }
    // The angle is measured in the XZ plane, the way a vision cone's is, so a
    // target standing on a step is still in front of the swing rather than
    // outside it.
    glm::vec3 forward{direction.x, 0.0f, direction.z};
    if (glm::dot(forward, forward) <= 0.000001f) {
        return;
    }
    forward = glm::normalize(forward);

    physics::OverlapRequest request{};
    request.shape.type = physics::CollisionShapeType::kSphere;
    request.shape.radius = definition.melee_range;
    request.position = origin;
    request.filter = collision_filter_from_mask(definition.collision_mask);
    request.filter.ignored_entity_net_id = shooter_net_id;
    std::vector<physics::CollisionHit> hits =
        collision_world->overlap_all(request);

    // Nearest first, then by identity. Distance is what should decide which
    // targets survive max_hit_count -- a swing that reaches three should reach
    // the three closest -- and the identity keys behind it keep a tie from
    // resolving on whatever order the broad phase happened to produce.
    std::sort(
        hits.begin(),
        hits.end(),
        [](const physics::CollisionHit& lhs, const physics::CollisionHit& rhs) {
            if (lhs.distance != rhs.distance) {
                return lhs.distance < rhs.distance;
            }
            if (lhs.identity.entity_net_id != rhs.identity.entity_net_id) {
                return lhs.identity.entity_net_id < rhs.identity.entity_net_id;
            }
            if (lhs.identity.collider_id != rhs.identity.collider_id) {
                return lhs.identity.collider_id < rhs.identity.collider_id;
            }
            return lhs.subshape_id < rhs.subshape_id;
        });

    // Damage and target mask ride on the weapon; how many targets one swing
    // may reach is authored on the shot template -- the same template a
    // hitscan reads its two numbers from. Damage does not fall off with
    // distance: damage_behavior is parsed for area effects only, so a standard
    // shot template has no way to author a falloff, and inventing one for a
    // two-metre cone would be spending an authoring surface on a gradient
    // nobody could feel.
    const RuntimeProjectileTemplate* shot =
        world.find_projectile_template(definition.projectile_template_id);
    const std::uint32_t max_targets =
        shot == nullptr ? 1u : std::max(1u, shot->max_hit_count);
    const float half_fov_cos = std::cos(
        definition.melee_fov_degrees * 0.5f * (std::acos(-1.0f) / 180.0f));

    // A swing's damage is its shot template's, submitted for every target it
    // finds, as an area effect's is. A shot template that names an impact
    // graph runs it on each target as well -- the shove, the pull -- and the
    // graph adds to the damage, never replaces it. Without anywhere to put
    // the batches the graph is skipped and the damage still lands.
    const bool dispatches_impact_graph = shot != nullptr &&
        shot->projectile_impact_binding.has_value() &&
        action_graph_batches != nullptr;
    std::vector<ActionGraphQueuedTrigger> queued_triggers;

    // Measured to the contact point, not to the target's origin: a body
    // whose edge clips the cone is in it. That is the forgiving reading, and
    // the one that matches what the swing looks like.
    const auto in_cone = [&](const physics::CollisionHit& hit) {
        const glm::vec3 radial{
            hit.position.x - origin.x, 0.0f, hit.position.z - origin.z};
        return glm::dot(radial, radial) <= 0.000001f ||
            glm::dot(forward, glm::normalize(radial)) >= half_fov_cos;
    };

    std::vector<NetId> damaged;
    std::uint32_t sequence_id = first_sequence;
    for (const physics::CollisionHit& hit : hits) {
        if (damaged.size() >= max_targets) {
            break;
        }
        if (already_struck != nullptr &&
            std::find(
                already_struck->begin(),
                already_struck->end(),
                hit.identity.entity_net_id) != already_struck->end()) {
            continue;
        }
        if (!is_actor_hit(hit.identity.kind)) {
            continue;
        }
        const NetId target_net_id = hit.identity.entity_net_id;
        if (target_net_id == 0 || target_net_id == shooter_net_id) {
            continue;
        }
        // A rig contributes one collider per bone, so the same target comes
        // back several times. One swing, one wound.
        if (std::find(damaged.begin(), damaged.end(), target_net_id) !=
            damaged.end()) {
            continue;
        }
        if (!in_cone(hit)) {
            continue;
        }
        const glm::vec3 radial{
            hit.position.x - origin.x, 0.0f, hit.position.z - origin.z};
        const std::uint32_t target_sequence = sequence_id++;
        // The swing lands where it lands hardest: of the target's volumes in
        // the cone -- several, on an actor hit on its bones -- the largest
        // hit_zone, rather than whichever happened to be nearest.
        physics::CollisionHit struck = hit;
        for (const physics::CollisionHit& other : hits) {
            if (other.identity.entity_net_id == target_net_id &&
                is_actor_hit(other.identity.kind) && in_cone(other)) {
                struck.identity.hit_zone =
                    std::max(struck.identity.hit_zone, other.identity.hit_zone);
            }
        }
        const bool landed = definition.damage > 0 &&
            damage_pipeline != nullptr &&
            damage_pipeline->submit_damage_request(with_projectile_stagger(
                damage_request_from_hit(
                    current_tick,
                    target_sequence,
                    shooter_net_id,
                    shooter_peer_id,
                    definition.id,
                    definition.damage,
                    hit_time_us,
                    struck),
                world,
                definition.projectile_template_id));
        if (dispatches_impact_graph) {
            // Attacker to contact point, flattened. A knockback authored off
            // this has a y of roughly zero, so its vertical component has to be
            // stated absolutely rather than scaled -- see the split form of
            // apply_impulse's strength.
            const glm::vec3 direction = glm::dot(radial, radial) > 0.000001f
                ? glm::normalize(radial)
                : forward;
            queued_triggers.push_back(ActionGraphQueuedTrigger{
                *shot->projectile_impact_binding,
                shooter_net_id,
                TriggerEvent{
                    TriggerEventType::kProjectileImpact,
                    shooter_net_id,
                    shooter_net_id,
                    target_net_id,
                    hit.position,
                    direction,
                    ProjectileImpactPayload{
                        definition.projectile_template_id,
                        action_instance_id,
                        definition.id,
                        false},
                    std::nullopt,
                    // Each target gets its own `direction` above; this is the
                    // one vector they share -- the way the swing itself went.
                    forward,
                    // And where it came from, which is what a hook pulls
                    // its target back to.
                    origin},
                ActionExecutionProvenance{
                    (static_cast<std::uint64_t>(current_tick) << 32u) ^
                        (static_cast<std::uint64_t>(shooter_net_id) << 1u) ^
                        target_sequence,
                    action_instance_id,
                    current_tick,
                    shooter_net_id,
                    shooter_peer_id,
                    definition.id,
                    ActionAuthoritySource::kAuthoritativeSimulation,
                    0u},
                target_sequence,
            });
            damaged.push_back(target_net_id);
            continue;
        }
        if (landed) {
            damaged.push_back(target_net_id);
        }
    }

    if (already_struck != nullptr) {
        already_struck->insert(
            already_struck->end(), damaged.begin(), damaged.end());
    }

    if (!queued_triggers.empty()) {
        std::vector<ActionGraphCommandBatch> batches;
        if (dispatch_action_graph_triggers(&queued_triggers, &batches, nullptr)) {
            action_graph_batches->insert(
                action_graph_batches->end(),
                std::make_move_iterator(batches.begin()),
                std::make_move_iterator(batches.end()));
        }
    }
}

NetId fire_projectile(
    World& world,
    const WeaponMechanicsDefinition& definition,
    const RuntimeProjectileTemplate& projectile_template,
    std::uint32_t event_tick,
    std::uint32_t spawn_tick,
    NetId shooter_net_id,
    PeerId shooter_peer_id,
    std::uint32_t action_instance_id,
    std::uint16_t commit_index,
    std::uint8_t burst_index,
    const glm::vec3& origin,
    const glm::vec3& direction,
    const glm::vec3& velocity,
    float fixed_delta_seconds,
    std::uint32_t age_ticks,
    std::vector<KernelEvent>* events) {
    const float age_duration =
        static_cast<float>(age_ticks) * fixed_delta_seconds;
    glm::vec3 current_position = projectile_position_at(
        origin,
        velocity,
        projectile_template.motion_model,
        projectile_template.gravity,
        age_duration);
    glm::vec3 current_velocity = projectile_velocity_at(
        velocity,
        projectile_template.motion_model,
        projectile_template.gravity,
        age_duration);
    glm::vec3 launch_origin = origin;
    glm::vec3 launch_velocity = velocity;
    // A ground-following field has no closed form to fast-forward with, so a
    // spawn that is already age_ticks old is stepped there instead, over the
    // same terrain the per-tick advance will keep stepping it on.
    if (projectile_template.projectile_type == ProjectileType::kAreaEffect &&
        projectile_template.area_ground_follow.enabled) {
        launch_velocity =
            ground_following_launch_velocity(velocity, glm::length(velocity));
        const ground_follow::Config config = area_ground_follow_config(
            projectile_template.area_ground_follow,
            launch_velocity,
            projectile_template.area_motion_collision_mask);
        launch_origin = ground_following_spawn_state(
                            world.collision_world(),
                            config,
                            origin,
                            0u,
                            fixed_delta_seconds)
                            .position;
        const ground_follow::State current = ground_following_spawn_state(
            world.collision_world(),
            config,
            origin,
            age_ticks,
            fixed_delta_seconds);
        current_position = current.position;
        current_velocity = current.parked ? glm::vec3{0.0f} : launch_velocity;
        if (current.parked) {
            launch_origin = current_position;
            launch_velocity = glm::vec3{0.0f};
        }
    }
    const NetId projectile = world.spawn_projectile(
        shooter_peer_id,
        current_position,
        current_velocity);
    const auto projectile_entity = world.find_entity(projectile);
    if (projectile_entity.has_value()) {
        ProjectileState& projectile_state =
            world.registry().get<ProjectileState>(*projectile_entity);
        projectile_state.weapon_id = definition.id;
        projectile_state.projectile_template_id =
            projectile_template.projectile_template_id;
        projectile_state.damage = projectile_template.damage;
        projectile_state.spawn_tick = spawn_tick;
        projectile_state.action_instance_id = action_instance_id;
        projectile_state.commit_index = commit_index;
        projectile_state.burst_index = burst_index;
        projectile_state.shooter_net_id = shooter_net_id;
        projectile_state.motion_model = projectile_template.motion_model;
        projectile_state.hit_response = projectile_template.hit_response;
        projectile_state.damage_shape = projectile_template.damage_shape;
        projectile_state.collision_mask = projectile_template.collision_mask;
        // Without these a weapon-fired projectile falls back to a thin segment
        // between its previous and current position, ignoring the volume its
        // collider template authors -- a rocket with a 0.1 m box swept a ray.
        // spawn_projectile_from_template, the action-graph spawn path, has
        // always copied them, so the same template behaved differently
        // depending on which path created it.
        projectile_state.collision_geometry = projectile_template.collision_geometry;
        projectile_state.has_collision_geometry =
            projectile_template.has_collision_geometry;
        projectile_state.collision_query_mode =
            projectile_template.collision_query_mode;
        projectile_state.max_hit_count =
            std::max(1u, projectile_template.max_hit_count);
        projectile_state.hit_count = 0;
        projectile_state.max_lifetime_ticks = projectile_template.lifetime_ticks;
        projectile_state.age_ticks = age_ticks;
        projectile_state.spawn_position = launch_origin;
        projectile_state.initial_velocity = launch_velocity;
        projectile_state.gravity = projectile_template.gravity;
        projectile_state.previous_position = current_position;
        projectile_state.spawn_direction =
            normalized_or(direction, glm::vec3{1.0f, 0.0f, 0.0f});
        if (projectile_template.projectile_impact_binding.has_value()) {
            world.registry().emplace<OnProjectileImpactTriggerTag>(
                *projectile_entity);
        }
        if (projectile_template.expired_binding.has_value()) {
            world.registry().emplace<OnExpiredTriggerTag>(*projectile_entity);
        }
        if (projectile_template.motion_model == ProjectileMotionModel::kHoming) {
            world.registry().emplace<HomingState>(
                *projectile_entity,
                HomingState{
                    projectile_template.homing_mode,
                    projectile_template.sync_mode,
                    MissileGuidancePhase::kBoost,
                    0,
                    projectile_template.homing_boost_ticks,
                    spawn_tick + projectile_template.homing_boost_ticks,
                    projectile_template.homing_lock_on_range,
                    projectile_template.homing_lose_target_range,
                    projectile_template.homing_lock_cone_degrees,
                    projectile_template.homing_max_turn_degrees_per_tick,
                    projectile_template.homing_acceleration,
                    projectile_template.homing_max_speed});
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
                    event_tick + std::max(1u, projectile_template.lifetime_ticks),
                    definition.id,
                    projectile_template.collision_mask,
                    projectile_template.damage_falloff,
                    projectile_template.area_hit_instigator,
                    projectile_template.area_motion_collision_mask,
                    {},
                    projectile_template.projectile_impact_binding,
                });
            ProjectileAreaEffectRuntime& area_effect =
                world.registry().get<ProjectileAreaEffectRuntime>(
                    *projectile_entity);
            area_effect.shape = projectile_template.area_shape;
            area_effect.half_height = projectile_template.area_half_height;
            area_effect.ground_follow = projectile_template.area_ground_follow;
        }
        if (projectile_template.projectile_type == ProjectileType::kBeam) {
            world.registry().emplace<ProjectileBeamRuntime>(
                *projectile_entity,
                ProjectileBeamRuntime{
                    shooter_net_id,
                    current_position,
                    normalized_or(velocity, glm::vec3{1.0f, 0.0f, 0.0f}),
                    projectile_template.beam_length,
                    projectile_template.beam_radius,
                    projectile_template.damage,
                    event_tick + std::max(1u, projectile_template.lifetime_ticks),
                    definition.id,
                    projectile_template.collision_mask,
                    {},
                });
        }
    }
    push_event(
        events,
        KernelEventType_EntitySpawned,
        event_tick,
        projectile,
        shooter_peer_id,
        static_cast<std::uint32_t>(EntityType::kProjectile));
    return projectile;
}

}  // namespace

// The net ids a rewound shot authored with collision_mask must pass through:
// those whose colliders declare a side and none of the sides the mask names.
// This is the rule collision_filter_from_mask gives the live ray, rebuilt here
// because history volumes record no side. One pass over the registry per
// query, not one per volume -- entity_gameplay_collision_category walks the
// whole registry each time it is asked. Sorted, for raycast_history_frame.
// A mask of zero names nothing and filters nothing, as on the live ray.
std::vector<NetId> net_ids_outside_collision_mask(
    const World& world,
    std::uint32_t collision_mask) {
    if (collision_mask == 0u) {
        return {};
    }
    std::vector<std::pair<NetId, std::uint32_t>> sides;
    for (const ColliderInstance& collider : world.collider_registry().instances()) {
        const std::uint32_t side = collider.layer_mask & KERNEL_COLLISION_MASK_ACTOR;
        if (collider.lifetime_ticks == 0 && collider.enabled && side != 0u) {
            sides.emplace_back(collider.entity_net_id, side);
        }
    }
    std::sort(sides.begin(), sides.end());

    const std::uint32_t reachable = collision_mask & KERNEL_COLLISION_MASK_ACTOR;
    std::vector<NetId> excluded;
    for (std::size_t first = 0; first < sides.size();) {
        std::uint32_t side = 0;
        std::size_t last = first;
        for (; last < sides.size() && sides[last].first == sides[first].first; ++last) {
            side |= sides[last].second;
        }
        if ((side & reachable) == 0u) {
            excluded.push_back(sides[first].first);
        }
        first = last;
    }
    return excluded;
}

std::vector<glm::vec3> projectile_burst_directions(
    const glm::vec3& direction,
    const WeaponMechanicsDefinition& definition) {
    const std::uint8_t burst_count =
        definition.pellet_count == 0 ? 1 : definition.pellet_count;
    std::vector<glm::vec3> directions;
    directions.reserve(burst_count);
    if (burst_count == 1 || definition.pellet_spread == 0.0f) {
        directions.push_back(direction);
        return directions;
    }

    constexpr float kPi = 3.14159265358979323846f;
    const float center = static_cast<float>(burst_count - 1) * 0.5f;
    for (std::uint8_t index = 0; index < burst_count; ++index) {
        const float degrees =
            (static_cast<float>(index) - center) * definition.pellet_spread;
        const float radians = degrees * kPi / 180.0f;
        const float cos_angle = std::cos(radians);
        const float sin_angle = std::sin(radians);
        directions.push_back(glm::normalize(glm::vec3{
            direction.x * cos_angle + direction.z * sin_angle,
            direction.y,
            -direction.x * sin_angle + direction.z * cos_angle}));
    }
    return directions;
}

void simulate_weapons(
    World& world,
    const std::vector<QueuedInput>& inputs,
    const WeaponSimulationContext& context,
    std::vector<KernelEvent>* events) {
    const std::uint32_t current_tick = context.current_tick;
    DamagePipeline local_damage_pipeline;
    DamagePipeline* damage_pipeline = context.damage_pipeline;
    if (damage_pipeline == nullptr) {
        damage_pipeline = &local_damage_pipeline;
    }
    std::vector<ActionCommit> action_commits =
        simulate_actions(world, inputs, current_tick, context.action_outcomes);
    if (action_commits.empty()) {
        for (const QueuedInput& input : inputs) {
            if ((input.input.buttons & InputButton_Fire) == 0u) {
                continue;
            }
            const auto player_view =
                world.registry().view<NetworkIdentity, PlayerTag>();
            for (const entt::entity entity : player_view) {
                const NetworkIdentity& identity =
                    player_view.get<NetworkIdentity>(entity);
                if ((input.controlled_net_id != 0 &&
                     identity.net_id != input.controlled_net_id) ||
                    (input.controlled_net_id == 0 &&
                     identity.owner_peer != input.owner_peer)) {
                    continue;
                }
                const WeaponMechanicsDefinition* definition =
                    weapon_definition_for_entity(
                        world, entity, input.input.selected_weapon);
                if (definition != nullptr) {
                    action_commits.push_back(ActionCommit{
                        identity.net_id,
                        identity.owner_peer,
                        definition->id,
                        KernelActionBinding_PrimaryFire,
                        0,
                        input.input.input_seq == 0 ? 1u : input.input.input_seq,
                        1,
                        current_tick,
                        true,
                        input_aim_to_world(input.input),
                    });
                }
                break;
            }
        }
    }

    auto push_action_outcome = [&context](
                                   const ActionCommit& commit,
                                   ActionOutcomeType type,
                                   KernelLocalActionResultReason reason) {
        if (context.action_outcomes == nullptr) {
            return;
        }
        context.action_outcomes->push_back(ActionOutcome{
            commit.controlled_net_id,
            commit.owner_peer,
            commit.action_template_id,
            commit.action_instance_id,
            commit.binding_id,
            commit.commit_count,
            commit.authoritative_tick,
            type,
            reason,
        });
    };

    for (const ActionCommit& commit : action_commits) {
        QueuedInput queued_input{};
        queued_input.owner_peer = commit.owner_peer;
        queued_input.controlled_net_id = commit.controlled_net_id;
        queued_input.input.action_intent.action_instance_id =
            commit.action_instance_id;
        queued_input.input.aim_dir = KernelVec3{
            commit.aim_direction.x,
            commit.aim_direction.y,
            commit.aim_direction.z,
        };
        queued_input.input.selected_weapon = commit.weapon_id;
        auto player_view =
            world.registry()
                .view<NetworkIdentity, Transform, WeaponState, Hitbox>();
        for (const entt::entity player_entity : player_view) {
            const NetworkIdentity& player_identity =
                player_view.get<NetworkIdentity>(player_entity);
            if (queued_input.controlled_net_id != 0) {
                if (player_identity.net_id != queued_input.controlled_net_id) {
                    continue;
                }
            } else {
                if (!world.registry().all_of<PlayerTag>(player_entity) ||
                    player_identity.owner_peer != queued_input.owner_peer) {
                    continue;
                }
            }

            const WeaponMechanicsDefinition* definition =
                weapon_definition_for_entity(
                    world,
                    player_entity,
                    queued_input.input.selected_weapon);
            if (definition == nullptr) {
                continue;
            }
            WeaponState& weapon = player_view.get<WeaponState>(player_entity);
            const std::size_t slot = find_weapon_slot(weapon, definition->id);
            if (slot >= weapon.weapon_slot_count) {
                push_action_outcome(
                    commit,
                    ActionOutcomeType::Corrected,
                    KernelLocalActionResultReason_MissingTemplate);
                break;
            }
            weapon.active_weapon_slot = static_cast<std::uint8_t>(slot);
            if (commit.binding_id == KernelActionBinding_Reload) {
                if (weapon.reserve_magazines[slot] == 0u ||
                    weapon.ammo[slot] >= definition->magazine_size) {
                    weapon.is_reloading = false;
                    push_action_outcome(
                        commit,
                        ActionOutcomeType::Corrected,
                        KernelLocalActionResultReason_EffectFailed);
                    break;
                }
                weapon.ammo[slot] = definition->magazine_size;
                --weapon.reserve_magazines[slot];
                weapon.holstered_elapsed[slot] = 0u;
                weapon.is_reloading = false;
                push_action_outcome(
                    commit,
                    ActionOutcomeType::Committed,
                    KernelLocalActionResultReason_None);
                if (commit.completes_action) {
                    push_action_outcome(
                        commit,
                        ActionOutcomeType::Completed,
                        KernelLocalActionResultReason_None);
                }
                break;
            }
            if (commit.binding_id != KernelActionBinding_PrimaryFire) {
                push_action_outcome(
                    commit,
                    ActionOutcomeType::Corrected,
                    KernelLocalActionResultReason_MissingTemplate);
                break;
            }
            const RuntimeActionTemplate* action_template =
                world.find_action_template(commit.action_template_id);
            const bool legacy_button_commit =
                action_template == nullptr && commit.action_template_id == 0;
            const std::uint16_t ammo_cost = legacy_button_commit
                ? 1u
                : action_template == nullptr
                    ? 0u
                    : action_template->ammo_cost_per_commit;
            if ((!legacy_button_commit && action_template == nullptr) ||
                weapon.ammo[slot] < ammo_cost) {
                push_action_outcome(
                    commit,
                    ActionOutcomeType::Corrected,
                    KernelLocalActionResultReason_EffectFailed);
                break;
            }
            if (definition->mode == WeaponFireMode::kProjectile &&
                world.find_projectile_template(
                    definition->projectile_template_id) == nullptr) {
                push_action_outcome(
                    commit,
                    ActionOutcomeType::Corrected,
                    KernelLocalActionResultReason_EffectFailed);
                break;
            }
            // A strike that finds nowhere to land is refused here, before
            // any ammunition or cooldown is spent on it.
            const RuntimeProjectileTemplate* strike_template = nullptr;
            std::optional<glm::vec3> strike_target;
            // A surface strike spawns its projectile along the face's normal;
            // a ground strike along the aim, as before.
            std::optional<glm::vec3> strike_direction;
            // An actor strike: the actor its cone locked, carried by the
            // projectile to its expiry's event.target.
            NetId strike_actor = 0;
            if (is_targeted_strike(definition->mode)) {
                strike_template = world.find_projectile_template(
                    definition->projectile_template_id);
                if (strike_template != nullptr &&
                    definition->mode == WeaponFireMode::kTargetedStrikeActor) {
                    const glm::vec3 origin = projectile_launch_position(
                        player_view.get<Transform>(player_entity));
                    const glm::vec3 aim = input_aim_to_world(queued_input.input);
                    const LockSelection lock = select_lock_targets(
                        world,
                        weapon_lock_spec(world, *definition, origin, aim),
                        context.rewind_frame,
                        player_identity.net_id,
                        queued_input.owner_peer);
                    // Nearest first: the strike is at the one it locked
                    // nearest, from where the shooter stands (plan D3).
                    if (!lock.locked.empty()) {
                        strike_target = origin;
                        strike_direction = aim;
                        strike_actor = lock.locked.front().net_id;
                    }
                } else if (strike_template != nullptr &&
                    definition->mode == WeaponFireMode::kTargetedStrike) {
                    strike_target = resolve_strike_target(
                        world,
                        context.rewind_frame,
                        player_identity.net_id,
                        projectile_launch_position(
                            player_view.get<Transform>(player_entity)),
                        input_aim_to_world(queued_input.input),
                        definition->max_range,
                        static_cast<float>(definition->strike_lead_ticks) *
                            context.fixed_delta_seconds);
                } else if (strike_template != nullptr) {
                    const std::optional<SurfaceStrikeTarget> surface =
                        resolve_surface_strike_target(
                            world.collision_world(),
                            player_identity.net_id,
                            projectile_launch_position(
                                player_view.get<Transform>(player_entity)),
                            input_aim_to_world(queued_input.input),
                            definition->max_range);
                    if (surface.has_value()) {
                        strike_target = surface->point;
                        strike_direction = surface->normal;
                    }
                }
                if (!strike_target.has_value()) {
                    push_action_outcome(
                        commit,
                        ActionOutcomeType::Corrected,
                        KernelLocalActionResultReason_EffectFailed);
                    break;
                }
            }
            // A lock-on missile looks before it spends (D9 of the lock-on
            // plan): a commit that locks nothing is still a commit -- it is
            // Committed, starts the cooldown and keeps the hold running -- but
            // it costs no ammunition and fires nothing, so a magazine lasts
            // exactly as long as there was something to shoot at. Refusing it
            // instead would read as the end of the hold on the client.
            std::optional<LockSelection> missile_lock;
            if (definition->mode == WeaponFireMode::kLockMissile) {
                missile_lock = select_lock_targets(
                    world,
                    weapon_lock_spec(
                        world,
                        *definition,
                        projectile_launch_position(
                            player_view.get<Transform>(player_entity)),
                        input_aim_to_world(queued_input.input)),
                    context.rewind_frame,
                    player_identity.net_id,
                    queued_input.owner_peer);
            }
            const bool locked_nothing =
                missile_lock.has_value() && missile_lock->locked.empty();
            weapon.ammo[slot] = static_cast<std::uint16_t>(
                weapon.ammo[slot] - (locked_nothing ? 0u : ammo_cost));
            if (!locked_nothing && ammo_cost > 0u) {
                // The holstered reload starts over from the shot.
                weapon.holstered_elapsed[slot] = 0u;
            }
            weapon.next_primary_commit_tick[slot] =
                commit.authoritative_tick +
                (legacy_button_commit
                     ? 1u
                     : action_template->commit_interval_ticks);
            push_action_outcome(
                commit,
                ActionOutcomeType::Committed,
                KernelLocalActionResultReason_None);
            if (commit.completes_action) {
                push_action_outcome(
                    commit,
                    ActionOutcomeType::Completed,
                    KernelLocalActionResultReason_None);
            }
            if (!locked_nothing) {
                push_event(
                    events,
                    KernelEventType_FireConfirmed,
                    current_tick,
                    player_identity.net_id,
                    queued_input.owner_peer,
                    definition->id);
            }

            const Transform& player_transform =
                player_view.get<Transform>(player_entity);
            const glm::vec3 origin =
                projectile_launch_position(player_transform, definition->muzzle_height);
            const glm::vec3 direction = input_aim_to_world(queued_input.input);
            const std::uint64_t hit_time_us = context.action_time_us;

            if (definition->mode == WeaponFireMode::kHitscan) {
                apply_hitscan_damage(
                    world,
                    *definition,
                    context.rewind_frame,
                    current_tick,
                    player_identity.net_id,
                    queued_input.owner_peer,
                    origin,
                    direction,
                    hit_time_us,
                    events,
                    damage_pipeline);
            } else if (definition->mode == WeaponFireMode::kShotgun) {
                for (const glm::vec3& pellet_direction :
                     pellet_directions(direction, *definition)) {
                    apply_hitscan_damage(
                        world,
                        *definition,
                        context.rewind_frame,
                        current_tick,
                        player_identity.net_id,
                        queued_input.owner_peer,
                        origin,
                        pellet_direction,
                        hit_time_us,
                        events,
                        damage_pipeline);
                }
            } else if (definition->mode == WeaponFireMode::kMelee) {
                apply_melee_damage(
                    world,
                    *definition,
                    current_tick,
                    player_identity.net_id,
                    queued_input.owner_peer,
                    origin,
                    direction,
                    hit_time_us,
                    queued_input.input.action_intent.action_instance_id,
                    damage_pipeline,
                    context.action_graph_batches);
            } else if (definition->mode == WeaponFireMode::kLockInstant) {
                const LockStrikeSpec spec =
                    weapon_lock_spec(world, *definition, origin, direction);
                apply_lock_instant_damage(
                    world,
                    spec,
                    select_lock_targets(
                        world,
                        spec,
                        context.rewind_frame,
                        player_identity.net_id,
                        queued_input.owner_peer),
                    current_tick,
                    player_identity.net_id,
                    queued_input.owner_peer,
                    hit_time_us,
                    damage_pipeline);
            } else if (definition->mode == WeaponFireMode::kLockMissile) {
                // One missile per commit, at the (commit_index % locked)-th
                // nearest of what the commit locked (lock-on plan, option B).
                const std::uint16_t commit_index = commit.commit_count > 0u
                    ? static_cast<std::uint16_t>(commit.commit_count - 1u)
                    : 0u;
                if (!missile_lock->locked.empty()) {
                    const lock_targets::Candidate& target =
                        missile_lock->locked[commit_index %
                                             missile_lock->locked.size()];
                    (void)launch_lock_missile(
                        world,
                        weapon_lock_spec(world, *definition, origin, direction),
                        target,
                        missile_lock->hit_zone_of(target.net_id),
                        commit_index,
                        current_tick,
                        context.fixed_delta_seconds,
                        context.action_time_us,
                        player_identity.net_id,
                        queued_input.owner_peer,
                        queued_input.input.action_intent.action_instance_id,
                        damage_pipeline,
                        context.lock_missile_launches);
                }
            } else if (is_targeted_strike(definition->mode)) {
                (void)spawn_projectile_at(
                    world,
                    *strike_template,
                    queued_input.owner_peer,
                    player_identity.net_id,
                    definition->id,
                    queued_input.input.action_intent.action_instance_id,
                    *strike_target,
                    strike_direction.value_or(direction),
                    current_tick,
                    context.fixed_delta_seconds,
                    events,
                    strike_actor,
                    // Every commit of a cast is the same action instance, so
                    // without this each would scatter to the same spot. The
                    // first keeps salt 0, which is what a client derives a
                    // strike's chain with.
                    commit.commit_count > 0u ? commit.commit_count - 1u : 0u);
            } else if (definition->mode == WeaponFireMode::kProjectile) {
                const RuntimeProjectileTemplate* projectile_template =
                    world.find_projectile_template(definition->projectile_template_id);
                if (projectile_template == nullptr) {
                    continue;
                }
                const Hitbox& shooter_hitbox = player_view.get<Hitbox>(player_entity);
                const glm::vec3 compensated_origin =
                    compensated_projectile_origin(
                        context.rewind_frame,
                        player_identity.net_id,
                        shooter_hitbox,
                        definition->muzzle_height,
                        origin);
                const std::uint32_t spawn_tick =
                    context.rewind_frame != nullptr ? context.rewind_tick : current_tick;
                const std::uint32_t elapsed_ticks =
                    current_tick > spawn_tick ? current_tick - spawn_tick : 0u;
                if (projectile_template->projectile_type == ProjectileType::kBeam &&
                    weapon.active_effect_net_id != 0u) {
                    const std::optional<entt::entity> beam_entity =
                        world.find_entity(weapon.active_effect_net_id);
                    if (beam_entity.has_value() &&
                        world.registry().all_of<ProjectileBeamRuntime>(
                            *beam_entity)) {
                        ProjectileBeamRuntime& beam =
                            world.registry().get<ProjectileBeamRuntime>(*beam_entity);
                        beam.origin = compensated_origin;
                        beam.direction = direction;
                        beam.expire_tick = current_tick +
                            std::max(1u, projectile_template->lifetime_ticks);
                        world.registry().get<Transform>(*beam_entity).position =
                            compensated_origin;
                        continue;
                    }
                    weapon.active_effect_net_id = 0u;
                }
                // commit_count is this commit's own, counted from one.
                const std::uint16_t commit_index =
                    commit.commit_count > 0u
                        ? static_cast<std::uint16_t>(commit.commit_count - 1u)
                        : 0u;
                const std::vector<glm::vec3> burst_directions =
                    projectile_burst_directions(direction, *definition);
                for (std::size_t burst_index = 0;
                     burst_index < burst_directions.size();
                     ++burst_index) {
                    const glm::vec3& projectile_direction =
                        burst_directions[burst_index];
                    const glm::vec3 velocity =
                        projectile_direction * projectile_template->speed;
                    const NetId projectile = fire_projectile(
                        world,
                        *definition,
                        *projectile_template,
                        current_tick,
                        spawn_tick,
                        player_identity.net_id,
                        queued_input.owner_peer,
                        queued_input.input.action_intent.action_instance_id,
                        commit_index,
                        static_cast<std::uint8_t>(burst_index),
                        compensated_origin,
                        projectile_direction,
                        velocity,
                        context.fixed_delta_seconds,
                        elapsed_ticks,
                        events);
                    if (projectile_template->projectile_type ==
                        ProjectileType::kBeam) {
                        weapon.active_effect_net_id = projectile;
                    }
                    if (context.history_buffer != nullptr &&
                        context.rewind_frame != nullptr &&
                        context.fixed_delta_seconds > 0.0f &&
                        projectile_template->motion_model !=
                            ProjectileMotionModel::kHoming) {
                        const auto projectile_entity = world.find_entity(projectile);
                        if (projectile_entity.has_value()) {
                            const ProjectileState projectile_state =
                                world.registry().get<ProjectileState>(*projectile_entity);
                            resolve_projectile_historical_hit(
                                world,
                                *context.history_buffer,
                                projectile,
                                player_identity.net_id,
                                queued_input.owner_peer,
                                projectile_state,
                                compensated_origin,
                                velocity,
                                spawn_tick,
                                current_tick,
                                context.fixed_delta_seconds,
                                events,
                                damage_pipeline,
                                context.action_graph_batches);
                        }
                    }
                }
            }
        }
    }
    if (context.damage_pipeline == nullptr) {
        const std::uint64_t confirm_time_us =
            context.fixed_delta_seconds > 0.0f
                ? static_cast<std::uint64_t>(
                      static_cast<double>(current_tick) *
                      static_cast<double>(context.fixed_delta_seconds) *
                      1000000.0)
                : context.action_time_us;
        damage_pipeline->confirm_ready(world, confirm_time_us, current_tick, events);
    }
}

void simulate_weapons(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events,
    const HistoryFrame* rewind_frame) {
    simulate_weapons(
        world,
        inputs,
        WeaponSimulationContext{
            nullptr,
            rewind_frame,
            nullptr,
            rewind_frame != nullptr ? rewind_frame->server_tick : current_tick,
            current_tick,
            0.0f,
            0},
        events);
}

void simulate_weapons(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events) {
    simulate_weapons(world, inputs, current_tick, events, nullptr);
}

void simulate_charge_contacts(
    World& world,
    std::uint32_t current_tick,
    std::uint64_t hit_time_us,
    DamagePipeline* damage_pipeline,
    std::vector<ActionGraphCommandBatch>* action_graph_batches) {
    // Clear of any swing's numbering (a swing's hits count up from zero, and
    // max_hit_count is small).
    constexpr std::uint32_t kChargeContactSequenceBase = 0x8000u;
    std::vector<entt::entity> stopped;
    const auto view = world.registry()
        .view<ChargeLockout, NetworkIdentity, Transform>();
    for (const entt::entity entity : view) {
        ChargeLockout& charge = view.get<ChargeLockout>(entity);
        const WeaponMechanicsDefinition* definition =
            weapon_definition_for_entity(world, entity, charge.weapon_id);
        if (definition == nullptr || definition->mode != WeaponFireMode::kMelee) {
            stopped.push_back(entity);
            continue;
        }
        const NetworkIdentity& identity = view.get<NetworkIdentity>(entity);
        const std::size_t struck_before = charge.struck.size();
        apply_melee_damage(
            world,
            *definition,
            current_tick,
            identity.net_id,
            identity.owner_peer,
            projectile_launch_position(view.get<Transform>(entity)),
            charge.velocity,
            hit_time_us,
            charge.instance_id,
            damage_pipeline,
            action_graph_batches,
            &charge.struck,
            kChargeContactSequenceBase);
        // A charge stops on its first hit. Its velocity is left for the next
        // movement step to replace: by then no lockout holds it.
        if (charge.struck.size() > struck_before) {
            stopped.push_back(entity);
        }
    }
    for (const entt::entity entity : stopped) {
        world.registry().remove<ChargeLockout>(entity);
    }
}

void simulate_hitscan_weapons(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events) {
    simulate_weapons(world, inputs, current_tick, events);
}

void simulate_hitscan_weapons(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events,
    DamagePipeline* damage_pipeline) {
    simulate_weapons(
        world,
        inputs,
        WeaponSimulationContext{
            nullptr,
            nullptr,
            damage_pipeline,
            current_tick,
            current_tick,
            0.0f,
            0},
        events);
}

std::optional<SurfaceStrikeTarget> resolve_surface_strike_target(
    const physics::PhysicsWorld* collision_world,
    NetId shooter_net_id,
    const glm::vec3& origin,
    const glm::vec3& direction,
    float max_range) {
    if (collision_world == nullptr || !(max_range > 0.0f) ||
        glm::dot(direction, direction) < 1e-8f) {
        return std::nullopt;
    }
    constexpr std::uint32_t kGroundMask =
        KERNEL_COLLISION_LAYER_TERRAIN | KERNEL_COLLISION_LAYER_STATIC_OBSTACLE;
    const glm::vec3 aim = glm::normalize(direction);

    // The first face along the aim: a wall straight ahead or the floor the
    // aim comes down on (plan D4), whichever it meets first.
    physics::RayCastRequest ray{};
    ray.origin = origin;
    ray.direction = aim;
    ray.max_distance = max_range;
    ray.filter = collision_filter_from_mask(kGroundMask);
    ray.filter.ignored_entity_net_id = shooter_net_id;
    physics::CollisionHit hit{};
    if (collision_world->ray_cast_closest(ray, &hit)) {
        return SurfaceStrikeTarget{hit.position, hit.normal};
    }

    // Nothing in reach: the ground under the end of it.
    physics::RayCastRequest drop{};
    drop.origin = origin + aim * max_range;
    drop.direction = glm::vec3{0.0f, -1.0f, 0.0f};
    drop.max_distance = max_range;
    drop.filter = collision_filter_from_mask(kGroundMask);
    drop.filter.ignored_entity_net_id = shooter_net_id;
    physics::CollisionHit ground{};
    if (collision_world->ray_cast_closest(drop, &ground)) {
        return SurfaceStrikeTarget{ground.position, ground.normal};
    }
    return std::nullopt;
}

}  // namespace network_example
