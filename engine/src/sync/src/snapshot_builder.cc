#include "sync/public/snapshot.h"

namespace network_example {

glm::vec3 replicated_velocity(const World& world, entt::entity entity) {
    const Velocity* velocity = world.registry().try_get<Velocity>(entity);
    if (velocity == nullptr) {
        return glm::vec3{0.0f};
    }
    glm::vec3 replicated = velocity->linear;
    const MovementState* movement = world.registry().try_get<MovementState>(entity);
    if (movement == nullptr || !movement->has_made_good_velocity ||
        world.registry().all_of<PlayerTag>(entity)) {
        return replicated;
    }
    const glm::vec2 asked{replicated.x, replicated.z};
    const glm::vec2 made_good{
        movement->made_good_velocity.x, movement->made_good_velocity.z};
    // Only ever toward zero, as the solver treats the vertical part: a step
    // up or a ground snap can carry the body further than it was asked to
    // walk, and that is not speed.
    if (glm::length(made_good) < glm::length(asked)) {
        replicated.x = made_good.x;
        replicated.z = made_good.y;
    }
    return replicated;
}

std::uint32_t derived_visual_flags(const World& world, entt::entity entity) {
    std::uint32_t flags = 0;
    if (glm::length(replicated_velocity(world, entity)) > 0.001f) {
        flags |= kVisualFlagMoving;
    }
    if (world.registry().all_of<WeaponState>(entity) &&
        world.registry().get<WeaponState>(entity).is_reloading) {
        flags |= kVisualFlagReloading;
    }
    if (world.registry().all_of<Health>(entity) &&
        world.registry().get<Health>(entity).hp == 0) {
        flags |= kVisualFlagDead;
    }
    if (world.registry().all_of<MovementState>(entity)) {
        const MovementState& movement =
            world.registry().get<MovementState>(entity);
        // A hover is airborne the whole time without falling: it says so
        // instead, or every hovering player would be drawn mid-fall.
        flags |= movement.hovering
            ? kVisualFlagHovering
            : movement.ground_state == MovementState::GroundState::kGrounded
            ? kVisualFlagGrounded
            : kVisualFlagFalling;
        if (movement.landed_this_tick) {
            flags |= kVisualFlagLanded;
        }
        if (movement.sprinting) {
            flags |= kVisualFlagSprinting;
        }
    }
    if (const SlipState* slip = world.registry().try_get<SlipState>(entity)) {
        flags |= slip_visual_flags(*slip);
    }
    if ((flags & kVisualFlagDead) == 0u) {
        if (const ImpulseLockout* lockout =
                world.registry().try_get<ImpulseLockout>(entity);
            lockout != nullptr && lockout->until_tick > lockout->armed_tick &&
            !lockout->recovering && !lockout->free_fall) {
            flags |= lockout->jump ? kVisualFlagJumping : kVisualFlagKnockedBack;
        }
        if (world.registry().all_of<LeapLockout>(entity)) {
            flags |= kVisualFlagLeaping;
        }
        if (world.registry().all_of<ChargeLockout>(entity)) {
            flags |= kVisualFlagCharging;
        }
    }
    return flags;
}


WorldSnapshot build_world_snapshot(
    const World& world,
    std::uint32_t server_tick,
    std::uint32_t server_time_ms,
    std::uint32_t last_processed_input_seq) {
    WorldSnapshot snapshot;
    snapshot.header = SnapshotHeader{
        server_tick,
        server_time_ms,
        last_processed_input_seq,
    };

    auto view = world.registry().view<
        const NetworkIdentity,
        const EntityKind,
        const Transform>();
    for (const entt::entity entity : view) {
        if (world.registry().all_of<ServerOnly>(entity)) {
            continue;
        }
        EntitySnapshot entity_snapshot;
        const NetworkIdentity& identity = view.get<const NetworkIdentity>(entity);
        entity_snapshot.net_id = identity.net_id;
        entity_snapshot.owner_peer = identity.owner_peer;
        const EntityKind& kind = view.get<const EntityKind>(entity);
        entity_snapshot.type = kind.type;
        entity_snapshot.actor_type = kind.actor_type;
        entity_snapshot.position = view.get<const Transform>(entity).position;
        entity_snapshot.rotation = view.get<const Transform>(entity).rotation;
        if (world.registry().all_of<Velocity>(entity)) {
            entity_snapshot.velocity = replicated_velocity(world, entity);
        }
        if (world.registry().all_of<ProjectileBeamRuntime>(entity)) {
            // effective_length, not the authored length: the authored one
            // reaches through walls. The transform above already carries the
            // matching origin and aim, because simulate_beams writes both onto
            // it from this same runtime, and it runs after the weapon refresh
            // that re-aims the beam.
            const ProjectileBeamRuntime& beam =
                world.registry().get<ProjectileBeamRuntime>(entity);
            entity_snapshot.state_flags |= kSnapshotStateFlagProjectileBeam;
            entity_snapshot.beam_effective_length = beam.effective_length;
        }
        if (world.registry().all_of<MovementState>(entity)) {
            const MovementState& movement =
                world.registry().get<MovementState>(entity);
            entity_snapshot.has_authoritative_movement_state = true;
            entity_snapshot.ground_state =
                static_cast<std::uint16_t>(movement.ground_state);
            entity_snapshot.ground_normal = movement.ground_normal;
            entity_snapshot.supporting_entity_net_id =
                movement.supporting_entity_net_id;
            entity_snapshot.supporting_collider_id =
                movement.supporting_collider_id;
        }
        if (const ImpulseLockout* lockout =
                world.registry().try_get<ImpulseLockout>(entity);
            lockout != nullptr && server_tick < lockout->until_tick) {
            entity_snapshot.has_impulse_lockout = true;
            entity_snapshot.impulse_lockout_until_tick = lockout->until_tick;
            entity_snapshot.impulse_lockout_armed_tick = lockout->armed_tick;
            entity_snapshot.impulse_lockout_recovering = lockout->recovering;
            entity_snapshot.in_jump = lockout->jump;
            entity_snapshot.jump_flight_weapon_id = lockout->jump_weapon_id;
        }
        if (world.registry().all_of<PlayerTag, WeaponState, WeaponTuning>(entity)) {
            const WeaponState& weapon = world.registry().get<WeaponState>(entity);
            const WeaponTuning& tuning = world.registry().get<WeaponTuning>(entity);
            if (const std::optional<std::size_t> slot =
                    find_jump_weapon_slot(weapon, tuning)) {
                const std::uint8_t id =
                    static_cast<std::uint8_t>(weapon.weapon_ids[*slot]);
                entity_snapshot.has_jump_weapon = true;
                entity_snapshot.jump_weapon_id = id;
                entity_snapshot.jump_ammo = weapon.ammo[*slot];
                entity_snapshot.jump_reserve_magazines =
                    weapon.reserve_magazines[*slot];
                entity_snapshot.jump_refill_tick =
                    jump_refill_tick(weapon, *slot, tuning.definitions[id].jump);
                entity_snapshot.jump_next_tick =
                    weapon.next_primary_commit_tick[*slot];
            }
        }
        if (const ActiveStatusEffect* suspension = active_suspension(world, entity);
            suspension != nullptr && server_tick < suspension->expire_tick) {
            entity_snapshot.has_suspension = true;
            entity_snapshot.suspension_velocity = glm::vec3{
                suspension->suspend_drift_velocity.x,
                suspension->suspend_rise_speed,
                suspension->suspend_drift_velocity.z};
            entity_snapshot.suspension_until_tick = suspension->expire_tick;
        }
        if (const ActiveStatusEffect* hover = active_hover(world, entity);
            hover != nullptr && server_tick < hover->expire_tick) {
            entity_snapshot.has_hover = true;
            entity_snapshot.hover_height_meters = hover->hover_height_meters;
            entity_snapshot.hover_vertical_speed = hover->hover_vertical_speed;
            entity_snapshot.hover_until_tick = hover->expire_tick;
        }
        if (const Stamina* stamina = world.registry().try_get<Stamina>(entity)) {
            entity_snapshot.has_stamina = true;
            entity_snapshot.stamina = stamina->value;
            entity_snapshot.stamina_exhausted = stamina->exhausted;
        }
        if (const SlipState* slip = world.registry().try_get<SlipState>(entity)) {
            entity_snapshot.has_slip = true;
            entity_snapshot.slip_meter_meters = slip->meter_meters;
            entity_snapshot.slip_locked = slip->locked;
            entity_snapshot.slip_velocity =
                glm::vec3{slip->velocity.x, 0.0f, slip->velocity.z};
            entity_snapshot.slip_remaining_meters = slip->remaining_meters;
            entity_snapshot.slip_until_tick = slip->until_tick;
            entity_snapshot.slip_recover_until_tick = slip->recover_until_tick;
            entity_snapshot.slip_recover_ticks = slip->recover_ticks;
            entity_snapshot.slip_slide_start_tick = slip->slide_start_tick;
            entity_snapshot.slip_slide_ticks = slip->slide_ticks;
            entity_snapshot.slip_immune_ticks = slip->immune_ticks;
            entity_snapshot.slip_immune_until_tick = slip->immune_until_tick;
            entity_snapshot.slip_phase = static_cast<std::uint8_t>(slip->phase);
        }
        if (const Sheltered* sheltered = world.registry().try_get<Sheltered>(entity)) {
            entity_snapshot.shelter_net_id = sheltered->shelter_net_id;
            entity_snapshot.shelter_seat = sheltered->seat;
        }
        if (world.registry().all_of<WeaponState>(entity)) {
            const WeaponState& weapon = world.registry().get<WeaponState>(entity);
            if (entity_snapshot.actor_type == ActorType::kPlayer) {
                entity_snapshot.has_held_weapon = true;
                entity_snapshot.held_weapon_id =
                    weapon.active_weapon_slot < weapon.weapon_slot_count &&
                            weapon.active_weapon_slot < kWeaponSlotCount
                        ? static_cast<std::uint8_t>(
                              weapon.weapon_ids[weapon.active_weapon_slot])
                        : kHeldWeaponNone;
            }
            // An actor with no configured weapon has no magazine to report, and
            // leaving the block off is what tells the client so.
            if (weapon.active_weapon_slot < weapon.weapon_slot_count &&
                weapon.active_weapon_slot < kWeaponSlotCount) {
                entity_snapshot.has_owner_weapon_state = true;
                entity_snapshot.active_weapon_slot = weapon.active_weapon_slot;
                entity_snapshot.weapon_state_flags = weapon.is_reloading
                    ? kSnapshotWeaponStateFlagReloading
                    : 0u;
                entity_snapshot.active_weapon_ammo =
                    weapon.ammo[weapon.active_weapon_slot];
            }
        }
        if (world.registry().all_of<Health>(entity)) {
            const Health& health = world.registry().get<Health>(entity);
            entity_snapshot.hp = health.hp;
            entity_snapshot.max_hp = health.max_hp;
        }
        // Landed holds for the one tick the actor touched down, and snapshots
        // go out less often than ticks: a client would see some landings and
        // not others. Grounded and Falling are states and survive the gap;
        // a client wanting the moment of touchdown reads their edge.
        entity_snapshot.flags =
            derived_visual_flags(world, entity) & ~kVisualFlagLanded;
        if (world.registry().all_of<ReplicationState>(entity)) {
            const ReplicationState& replication =
                world.registry().get<ReplicationState>(entity);
            entity_snapshot.state = replication.animation_state;
            entity_snapshot.flags |= replication.visual_flags;
        }
        entity_snapshot.flags &= ~kVisualFlagFiring;
        if (world.registry().all_of<ProjectileState>(entity)) {
            const ProjectileState& projectile =
                world.registry().get<ProjectileState>(entity);
            entity_snapshot.spawn_tick = projectile.spawn_tick;
            entity_snapshot.action_instance_id = projectile.action_instance_id;
        }
        if (world.registry().all_of<ActionInputState>(entity)) {
            entity_snapshot.aim_direction =
                world.registry().get<ActionInputState>(entity).aim_direction;
        }
        if (world.registry().all_of<ActionRuntimeState>(entity)) {
            const ActionRuntimeState& action =
                world.registry().get<ActionRuntimeState>(entity);
            entity_snapshot.action_template_id = action.action_template_id;
            entity_snapshot.action_instance_id = action.action_instance_id;
            entity_snapshot.action_start_tick = action.start_tick;
            entity_snapshot.action_commit_count = action.commit_count;
            entity_snapshot.action_phase = action.phase;
        }
        if (world.registry().all_of<HomingState>(entity)) {
            entity_snapshot.state = static_cast<std::uint16_t>(
                world.registry().get<HomingState>(entity).phase);
        }
        if (world.registry().all_of<ItemTemplateRef>(entity)) {
            entity_snapshot.item_template_id =
                world.registry().get<ItemTemplateRef>(entity).item_template_id;
        }
        if (world.registry().all_of<ItemInstanceRef>(entity)) {
            entity_snapshot.item_instance_id =
                world.registry().get<ItemInstanceRef>(entity).item_instance_id;
        }
        if (world.registry().all_of<PropWorldMode>(entity)) {
            entity_snapshot.world_item_mode = static_cast<std::uint8_t>(
                world.registry().get<PropWorldMode>(entity).mode);
        }
        if (world.registry().all_of<CarriedBy>(entity)) {
            entity_snapshot.carrier_entity_id =
                world.registry().get<CarriedBy>(entity).carrier_entity_id;
        }
        snapshot.entities.push_back(entity_snapshot);
    }

    return snapshot;
}

}  // namespace network_example
