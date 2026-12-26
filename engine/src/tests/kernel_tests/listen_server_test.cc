#include <array>
#include <cstdio>
#include <cstdlib>

#include "kernel/public/kernel_api.h"
#include "world/public/components.h"

namespace {

void require_impl(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
        std::abort();
    }
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr std::uint32_t kChargeActionId = 4004u;
constexpr std::uint32_t kChargeTicks = 10u;
constexpr std::uint32_t kChargeRecoveryTicks = 15u;

RenderEntityState find_player(const std::array<RenderEntityState, 16>& states, std::uint32_t count) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].entity_type == 1 &&
            states[index].actor_type == KernelActorType_Player) {
            return states[index];
        }
    }
    require(false);
    return RenderEntityState{};
}

bool has_non_player_state(
    const std::array<RenderEntityState, 16>& states,
    std::uint32_t count) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].entity_type != 1 ||
            states[index].actor_type != KernelActorType_Player) {
            return true;
        }
    }
    return false;
}

bool has_entity(
    const std::array<RenderEntityState, 16>& states,
    std::uint32_t count,
    std::uint32_t net_id) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].net_id == net_id) {
            return true;
        }
    }
    return false;
}

RenderEntityState find_entity(
    const std::array<RenderEntityState, 16>& states,
    std::uint32_t count,
    std::uint32_t net_id) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].net_id == net_id) {
            return states[index];
        }
    }
    require(false);
    return RenderEntityState{};
}

RenderEntityState find_projectile_action(
    const std::array<RenderEntityState, 16>& states,
    std::uint32_t count,
    std::uint32_t action_instance_id) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].entity_type == 3 &&
            states[index].action_instance_id == action_instance_id) {
            return states[index];
        }
    }
    require(false);
    return RenderEntityState{};
}

bool has_projectile_action(
    const std::array<RenderEntityState, 16>& states,
    std::uint32_t count,
    std::uint32_t action_instance_id) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].entity_type == 3 &&
            states[index].action_instance_id == action_instance_id) {
            return true;
        }
    }
    return false;
}

KernelServerEntityState find_server_entity(
    const std::array<KernelServerEntityState, 16>& states,
    std::uint32_t count,
    std::uint32_t net_id) {
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].net_id == net_id) {
            return states[index];
        }
    }
    require(false);
    return KernelServerEntityState{};
}

KernelWeaponMechanicsDefinition projectile_weapon(std::uint8_t weapon_id) {
    KernelWeaponMechanicsDefinition weapon{};
    weapon.struct_size = sizeof(weapon);
    weapon.weapon_id = weapon_id;
    weapon.fire_mode = KernelWeaponFireMode_Projectile;
    weapon.magazine_size = 30;
    weapon.damage = 40;
    weapon.projectile_template_id = weapon_id;
    weapon.fire_action_template_id = 4001u;
    weapon.reload_action_template_id = 4002u;
    return weapon;
}

KernelProjectileTemplateDefinition projectile_template(
    std::uint32_t template_id,
    std::uint8_t weapon_id,
    float speed,
    std::uint32_t lifetime_ticks,
    std::uint8_t motion_model) {
    KernelProjectileTemplateDefinition projectile{};
    projectile.struct_size = sizeof(projectile);
    projectile.projectile_template_id = template_id;
    projectile.mechanics.struct_size = sizeof(KernelProjectileMechanicsDefinition);
    projectile.mechanics.projectile_type = KernelProjectileType_Standard;
    projectile.mechanics.motion_model = motion_model;
    projectile.mechanics.sync_mode =
        KernelProjectileSyncMode_HybridDeterministicThenSnapshot;
    projectile.mechanics.hit_response = KernelProjectileHitResponse_Destroy;
    projectile.mechanics.damage_shape = KernelProjectileDamageShape_DirectHit;
    projectile.mechanics.damage = weapon_id == 3 ? 45 : 40;
    projectile.mechanics.speed = speed;
    projectile.mechanics.lifetime_ticks = lifetime_ticks;
    projectile.mechanics.collider_template_id = 10;
    projectile.mechanics.collision_mask = KERNEL_COLLISION_MASK_DAMAGEABLE;
    projectile.mechanics.max_hit_count = 1;
    if (motion_model == KernelProjectileMotionModel_Parabolic) {
        projectile.mechanics.gravity = KernelVec3{0.0f, -9.8f, 0.0f};
    }
    return projectile;
}

void load_minimal_gameplay_catalog(KernelHandle* kernel) {
    KernelColliderTemplateDefinition player_hit{};
    player_hit.struct_size = sizeof(player_hit);
    player_hit.template_id = 1;
    player_hit.shape_type = KernelColliderShapeType_Aabb;
    player_hit.center = KernelVec3{0.0f, 0.9f, 0.0f};
    player_hit.shape_params = KernelVec4{0.35f, 0.9f, 0.35f, 0.0f};
    player_hit.purpose_flags = KernelColliderPurpose_Hit;
    player_hit.layer_mask = KERNEL_COLLISION_LAYER_PLAYER_SIDE;

    KernelColliderTemplateDefinition rifle_segment{};
    rifle_segment.struct_size = sizeof(rifle_segment);
    rifle_segment.template_id = 5;
    rifle_segment.shape_type = KernelColliderShapeType_Segment;
    rifle_segment.purpose_flags = KernelColliderPurpose_Damage;
    rifle_segment.layer_mask = KERNEL_COLLISION_MASK_DAMAGEABLE;
    rifle_segment.shape_params = KernelVec4{100.0f, 0.0f, 0.0f, 0.0f};
    rifle_segment.lifetime_ticks = 1;

    KernelColliderTemplateDefinition projectile_hit{};
    projectile_hit.struct_size = sizeof(projectile_hit);
    projectile_hit.template_id = 10;
    projectile_hit.shape_type = KernelColliderShapeType_Sphere;
    projectile_hit.purpose_flags = KernelColliderPurpose_Damage;
    projectile_hit.layer_mask = KERNEL_COLLISION_LAYER_PROJECTILE;
    projectile_hit.shape_params = KernelVec4{0.25f, 0.0f, 0.0f, 0.0f};

    KernelColliderTemplateDefinition actor_movement{};
    actor_movement.struct_size = sizeof(actor_movement);
    actor_movement.template_id = 11;
    actor_movement.shape_type = KernelColliderShapeType_Capsule;
    actor_movement.center = KernelVec3{0.0f, 0.9f, 0.0f};
    actor_movement.shape_params = KernelVec4{0.55f, 0.35f, 0.0f, 0.0f};
    actor_movement.purpose_flags = KernelColliderPurpose_Movement;
    actor_movement.layer_mask =
        KERNEL_COLLISION_LAYER_PLAYER_SIDE |
        KERNEL_COLLISION_LAYER_HOSTILE_SIDE;

    const std::array<KernelColliderTemplateDefinition, 4> collider_templates = {
        player_hit,
        rifle_segment,
        projectile_hit,
        actor_movement,
    };
    const std::array<KernelProjectileTemplateDefinition, 2> projectile_templates = {
        projectile_template(2, 2, 15.0f, 90, KernelProjectileMotionModel_Parabolic),
        projectile_template(3, 3, 35.0f, 75, KernelProjectileMotionModel_Linear),
    };
    KernelActionTemplateDefinition fire_action{};
    fire_action.struct_size = sizeof(fire_action);
    fire_action.action_template_id = 4001u;
    fire_action.trigger_mode = KernelActionTriggerMode_Press;
    fire_action.ammo_cost_per_commit = 1u;
    fire_action.max_commit_count = 1u;
    KernelActionTemplateDefinition reload_action{};
    reload_action.struct_size = sizeof(reload_action);
    reload_action.action_template_id = 4002u;
    reload_action.trigger_mode = KernelActionTriggerMode_Press;
    reload_action.commit_offset_ticks = 30u;
    reload_action.max_commit_count = 1u;
    // Held fire with no commit cap, like rifle_fire: a hold never completes by
    // count, so nothing but its end settles the host's prediction record.
    KernelActionTemplateDefinition held_fire_action{};
    held_fire_action.struct_size = sizeof(held_fire_action);
    held_fire_action.action_template_id = 4003u;
    held_fire_action.trigger_mode = KernelActionTriggerMode_Hold;
    held_fire_action.flags =
        KernelActionTemplateFlag_CancelOnRelease |
        KernelActionTemplateFlag_CancelBeforeFirstCommit;
    held_fire_action.ammo_cost_per_commit = 1u;
    held_fire_action.commit_interval_ticks = 3u;
    held_fire_action.max_commit_count = 0u;
    held_fire_action.recovery_ticks = 4u;
    held_fire_action.hold_input_timeout_ticks = 6u;
    // meteor_storm_cast, shortened: held to charge, cast on release.
    KernelActionTemplateDefinition charge_action{};
    charge_action.struct_size = sizeof(charge_action);
    charge_action.action_template_id = kChargeActionId;
    charge_action.trigger_mode = KernelActionTriggerMode_Charge;
    charge_action.flags = KernelActionTemplateFlag_CancelBeforeFirstCommit;
    charge_action.ammo_cost_per_commit = 1u;
    charge_action.commit_offset_ticks = kChargeTicks;
    charge_action.commit_interval_ticks = 150u;
    charge_action.max_commit_count = 1u;
    charge_action.recovery_ticks = kChargeRecoveryTicks;
    charge_action.hold_input_timeout_ticks = 6u;
    const std::array<KernelActionTemplateDefinition, 4> action_templates = {
        fire_action,
        reload_action,
        held_fire_action,
        charge_action,
    };
    KernelActorTemplateDefinition player_actor_template{};
    player_actor_template.struct_size = sizeof(player_actor_template);
    player_actor_template.actor_template_id = 1u;
    player_actor_template.entity_type = KernelEntityType_Actor;
    player_actor_template.actor_type = KernelActorType_Player;
    player_actor_template.collider_template_id = 1u;
    player_actor_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    player_actor_template.vision.camp = KernelAgentCamp_PlayerSide;

    KernelActorTemplateDefinition agent_actor_template = player_actor_template;
    agent_actor_template.actor_template_id = 2u;
    agent_actor_template.actor_type = KernelActorType_Agent;
    agent_actor_template.vision.camp = KernelAgentCamp_EnemySide;
    const std::array<KernelActorTemplateDefinition, 2> actor_templates = {
        player_actor_template,
        agent_actor_template,
    };

    KernelEntityTemplateDefinition player_entity_template{};
    player_entity_template.struct_size = sizeof(player_entity_template);
    player_entity_template.entity_template_id = 101u;
    player_entity_template.entity_type = KernelEntityType_Actor;
    player_entity_template.actor_type = KernelActorType_Player;
    player_entity_template.actor_template_id = 1u;
    player_entity_template.component_flags =
        KERNEL_ENTITY_COMPONENT_TRANSFORM |
        KERNEL_ENTITY_COMPONENT_VELOCITY |
        KERNEL_ENTITY_COMPONENT_HEALTH |
        KERNEL_ENTITY_COMPONENT_HITBOX;
    player_entity_template.collider_template_id = 1u;
    player_entity_template.combat.struct_size =
        sizeof(player_entity_template.combat);
    player_entity_template.combat.hp = 100;
    player_entity_template.combat.max_hp = 100;
    player_entity_template.combat.move_speed_meters_per_second = 5.0f;
    player_entity_template.combat.hitbox_center =
        KernelVec3{0.0f, 0.9f, 0.0f};
    player_entity_template.combat.hitbox_half_extents =
        KernelVec3{0.35f, 0.9f, 0.35f};
    player_entity_template.movement.struct_size =
        sizeof(KernelMovementDefinition);
    player_entity_template.movement.controller_type =
        KernelMovementControllerType_Character;
    player_entity_template.movement.movement_collider_template_id = 11u;
    player_entity_template.movement.gravity = KernelVec3{0.0f, -9.8f, 0.0f};
    player_entity_template.movement.max_slope_degrees = 45.0f;
    player_entity_template.movement.ground_probe_distance = 0.2f;
    player_entity_template.movement.ground_snap_distance = 0.2f;
    player_entity_template.ai.struct_size = sizeof(KernelEntityAiDefinition);
    player_entity_template.vision.struct_size =
        sizeof(KernelAgentVisionConfig);
    player_entity_template.vision.camp = KernelAgentCamp_PlayerSide;

    KernelEntityTemplateDefinition agent_entity_template =
        player_entity_template;
    agent_entity_template.entity_template_id = 102u;
    agent_entity_template.actor_type = KernelActorType_Agent;
    agent_entity_template.actor_template_id = 2u;
    agent_entity_template.component_flags |=
        KERNEL_ENTITY_COMPONENT_AGENT_RUNTIME |
        KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME;
    agent_entity_template.combat.move_speed_meters_per_second = 2.5f;
    agent_entity_template.movement.controller_type =
        KernelMovementControllerType_Grounded;
    agent_entity_template.ai.controller_type =
        KernelAiControllerType_Sentry;
    agent_entity_template.ai.tick_interval = 1u;
    agent_entity_template.vision.camp = KernelAgentCamp_EnemySide;
    const std::array<KernelEntityTemplateDefinition, 2> entity_templates = {
        player_entity_template,
        agent_entity_template,
    };

    KernelGameplayCatalogDefinition catalog{};
    catalog.struct_size = sizeof(catalog);
    catalog.catalog_version = 1;
    catalog.collider_templates = collider_templates.data();
    catalog.collider_template_count =
        static_cast<std::uint32_t>(collider_templates.size());
    catalog.projectile_templates = projectile_templates.data();
    catalog.projectile_template_count =
        static_cast<std::uint32_t>(projectile_templates.size());
    catalog.action_templates = action_templates.data();
    catalog.action_template_count =
        static_cast<std::uint32_t>(action_templates.size());
    catalog.actor_templates = actor_templates.data();
    catalog.actor_template_count =
        static_cast<std::uint32_t>(actor_templates.size());
    catalog.entity_templates = entity_templates.data();
    catalog.entity_template_count =
        static_cast<std::uint32_t>(entity_templates.size());
    require(Kernel_LoadGameplayCatalog(kernel, &catalog, nullptr));
}

void configure_local_player(KernelHandle* kernel, std::uint32_t player_net_id) {
    KernelCombatStateDefinition combat{};
    combat.struct_size = sizeof(combat);
    combat.hp = 100;
    combat.max_hp = 100;
    combat.active_weapon_slot = 0;
    combat.weapon_slot_count = 3;
    combat.weapon_ids[0] = 0;
    combat.weapon_ids[1] = 2;
    combat.weapon_ids[2] = 3;
    combat.collider_template_id = 1;
    combat.move_speed_meters_per_second = 5.0f;
    combat.hitbox_center = KernelVec3{0.0f, 0.9f, 0.0f};
    combat.hitbox_half_extents = KernelVec3{0.35f, 0.9f, 0.35f};
    combat.ammo[0] = 30;
    combat.reserve_magazines[0] = 3;
    combat.ammo[1] = 30;
    combat.reserve_magazines[1] = 3;
    combat.ammo[2] = 6;
    combat.reserve_magazines[2] = 3;
    require(Kernel_ServerSetEntityCombatState(kernel, player_net_id, &combat));
    require(Kernel_ServerSetEntityActorTemplate(kernel, player_net_id, 1u));

    KernelWeaponMechanicsDefinition rifle{};
    rifle.struct_size = sizeof(rifle);
    rifle.weapon_id = 0;
    rifle.fire_mode = KernelWeaponFireMode_Hitscan;
    rifle.magazine_size = 30;
    rifle.damage = 25;
    rifle.max_range = 100.0f;
    rifle.pellet_count = 1;
    rifle.segment_collider_template_id = 5;
    rifle.fire_action_template_id = 4001u;
    rifle.reload_action_template_id = 4002u;
    require(Kernel_ServerSetEntityWeaponMechanics(kernel, player_net_id, &rifle));

    KernelWeaponMechanicsDefinition grenade = projectile_weapon(2);
    require(Kernel_ServerSetEntityWeaponMechanics(kernel, player_net_id, &grenade));
    KernelWeaponMechanicsDefinition rocket = projectile_weapon(3);
    rocket.magazine_size = 6;
    rocket.damage = 45;
    require(Kernel_ServerSetEntityWeaponMechanics(kernel, player_net_id, &rocket));
}

/*
 * The Unity host loads the gameplay catalog and only then starts the server,
 * which is the reverse of main()'s order below. Starting resets the runtime
 * state, so a catalog loaded first has to survive that reset.
 *
 * It used to survive only halfway: the kernel's own template tables came
 * through, so every query API reported the catalog as loaded, while the world
 * -- which is what gameplay reads -- was replaced empty. The result was a
 * kernel that could name an action template it would not act on, and every
 * weapon's fire and reload intent rejected with MissingTemplate.
 */
void catalog_loaded_before_the_server_starts_survives_the_reset() {
    KernelConfig config{};
    config.mode = KernelMode_ListenServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;

    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    load_minimal_gameplay_catalog(kernel);
    require(Kernel_StartListenServer(kernel, 7778));

    KernelLocalPlayerInfo local_info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local_info));
    configure_local_player(kernel, local_info.player_net_id);
    Kernel_Update(kernel, 1.0f / 30.0f);

    KernelPlayerInput fire_input{};
    fire_input.input_seq = 1;
    fire_input.client_action_time_us = 33333;
    fire_input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    fire_input.action_intent = KernelActionIntent{
        3100u, KernelActionBinding_PrimaryFire, 0u, 0u};
    fire_input.selected_weapon = 0;
    Kernel_SubmitPlayerInput(kernel, 1, &fire_input);
    Kernel_Update(kernel, 1.0f / 30.0f);

    std::array<KernelLocalActionResult, 8> results{};
    const std::uint32_t result_count = Kernel_PollLocalActionResults(
        kernel,
        results.data(),
        static_cast<std::uint32_t>(results.size()));
    for (std::uint32_t index = 0; index < result_count; ++index) {
        require(results[index].result != KernelLocalActionResultType_Rejected);
    }

    std::array<KernelEvent, 16> fire_events{};
    const std::uint32_t fire_event_count = Kernel_PollEvents(
        kernel,
        fire_events.data(),
        static_cast<std::uint32_t>(fire_events.size()));
    bool saw_fire_confirmed = false;
    for (std::uint32_t index = 0; index < fire_event_count; ++index) {
        saw_fire_confirmed =
            saw_fire_confirmed ||
            fire_events[index].type == KernelEventType_FireConfirmed;
    }
    require(saw_fire_confirmed);

    Kernel_Destroy(kernel);
}

/*
 * A listen host predicts its own player's actions through the client path,
 * and that path remembers the ammo a held action started with so it can undo
 * a prediction the server never confirmed. On a host the world it reads that
 * from is the authority itself: rolling back there refilled the real magazine
 * after every hold (Unity issues 20261121_053556/053641 -- the Ice Lance
 * counted down while firing, came back to 600 after release, and never ran
 * dry). The ammo a hold spent must stay spent once the hold has ended and the
 * prediction record's timeout has passed.
 */
void listen_host_hold_keeps_the_ammo_it_spent() {
    KernelConfig config{};
    config.mode = KernelMode_ListenServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;

    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    load_minimal_gameplay_catalog(kernel);
    require(Kernel_StartListenServer(kernel, 7779));

    KernelLocalPlayerInfo local_info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local_info));
    configure_local_player(kernel, local_info.player_net_id);
    KernelWeaponMechanicsDefinition held_rifle{};
    held_rifle.struct_size = sizeof(held_rifle);
    held_rifle.weapon_id = 0;
    held_rifle.fire_mode = KernelWeaponFireMode_Hitscan;
    held_rifle.magazine_size = 30;
    held_rifle.damage = 25;
    held_rifle.max_range = 100.0f;
    held_rifle.pellet_count = 1;
    held_rifle.segment_collider_template_id = 5;
    held_rifle.fire_action_template_id = 4003u;
    held_rifle.reload_action_template_id = 4002u;
    require(Kernel_ServerSetEntityWeaponMechanics(
        kernel, local_info.player_net_id, &held_rifle));
    // No ground here: start high so the 2.5 s this test takes stays clear of
    // the fall-death floor (a dead player's second hold is rejected Dead).
    const KernelVec3 high{0.0f, 500.0f, 0.0f};
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(
        kernel, local_info.player_net_id, &high, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);

    const auto ammo_now = [kernel]() {
        KernelLocalWeaponState state{};
        state.struct_size = sizeof(state);
        require(Kernel_GetLocalWeaponState(kernel, &state));
        require(state.weapon_id == 0u);
        return state.ammo;
    };
    require(ammo_now() == 30u);

    constexpr std::uint32_t kInstance = 3200u;
    std::uint32_t input_seq = 1;
    const auto tick = [&](bool held) {
        KernelPlayerInput input{};
        input.input_seq = input_seq++;
        input.client_action_time_us = static_cast<std::uint64_t>(input.input_seq) * 33333u;
        input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
        input.selected_weapon = 0;
        if (held) {
            input.action_intent = KernelActionIntent{
                kInstance, KernelActionBinding_PrimaryFire, 0u, 0u};
            input.action_input = KernelActionInput{kInstance, 1u, 0u, 0u};
        } else {
            input.action_input = KernelActionInput{kInstance, 0u, 0u, 0u};
        }
        Kernel_SubmitPlayerInput(kernel, 1, &input);
        Kernel_Update(kernel, 1.0f / 30.0f);
    };

    for (int index = 0; index < 12; ++index) {
        tick(true);
    }
    const std::uint16_t after_hold = ammo_now();
    require(after_hold < 30u);

    // Release, then idle well past the 1 s prediction-record timeout.
    for (int index = 0; index < 60; ++index) {
        tick(false);
    }
    require(ammo_now() == after_hold);

    // A second hold keeps counting down from there, not from a full magazine.
    constexpr std::uint32_t kSecondInstance = 3201u;
    for (int index = 0; index < 6; ++index) {
        KernelPlayerInput input{};
        input.input_seq = input_seq++;
        input.client_action_time_us = static_cast<std::uint64_t>(input.input_seq) * 33333u;
        input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
        input.selected_weapon = 0;
        input.action_intent = KernelActionIntent{
            kSecondInstance, KernelActionBinding_PrimaryFire, 0u, 0u};
        input.action_input = KernelActionInput{kSecondInstance, 1u, 0u, 0u};
        Kernel_SubmitPlayerInput(kernel, 1, &input);
        Kernel_Update(kernel, 1.0f / 30.0f);
    }
    require(ammo_now() < after_hold);

    Kernel_Destroy(kernel);
}

/*
 * A charged strike released at nothing is refused (EffectFailed) after its
 * commit: it costs nothing, but the authority still runs its recovery. The
 * refusal dropped the host's own prediction of that recovery along with its
 * end tick, so every snapshot drew Recovery and the next predicted tick, with
 * no end to wait for, drew None -- the drawn phase flipped once a tick for the
 * whole recovery, and Unity's upper body shook with it (Unity issue
 * 20261226_063341, meteor storm at the sky). It must read as one recovery,
 * then none, on every rendered frame.
 */
void listen_host_failed_cast_draws_one_recovery(int frames_per_tick, std::uint16_t port) {
    KernelConfig config{};
    config.mode = KernelMode_ListenServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;

    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    load_minimal_gameplay_catalog(kernel);
    require(Kernel_StartListenServer(kernel, port));

    KernelLocalPlayerInfo local_info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local_info));
    configure_local_player(kernel, local_info.player_net_id);
    KernelWeaponMechanicsDefinition strike{};
    strike.struct_size = sizeof(strike);
    strike.weapon_id = 0;
    strike.fire_mode = KernelWeaponFireMode_TargetedStrike;
    strike.magazine_size = 30;
    strike.max_range = 65.0f;
    strike.pellet_count = 1;
    strike.projectile_template_id = 3;
    strike.fire_action_template_id = kChargeActionId;
    strike.reload_action_template_id = 4002u;
    require(Kernel_ServerSetEntityWeaponMechanics(
        kernel, local_info.player_net_id, &strike));
    // No ground here: start high, clear of the fall-death floor.
    const KernelVec3 high{0.0f, 500.0f, 0.0f};
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(
        kernel, local_info.player_net_id, &high, &facing));

    constexpr std::uint32_t kInstance = 3300u;
    const float frame_seconds = 1.0f / (30.0f * static_cast<float>(frames_per_tick));
    std::uint32_t input_seq = 1;
    double seconds = 0.0;
    bool refused = false;
    // One rendered frame, as GameRunner runs it: input every frame, then the
    // update, then the drawn state.
    const auto frame = [&](bool press, bool held) {
        KernelPlayerInput input{};
        input.input_seq = input_seq++;
        input.client_action_time_us = static_cast<std::uint64_t>(seconds * 1000000.0);
        input.aim_dir = KernelVec3{0.0f, 1.0f, 0.0f};
        input.selected_weapon = 0;
        if (press) {
            input.action_intent = KernelActionIntent{
                kInstance, KernelActionBinding_PrimaryFire, 0u, 0u};
        }
        input.action_input = KernelActionInput{
            kInstance, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        Kernel_SubmitPlayerInput(kernel, 1, &input);
        Kernel_Update(kernel, frame_seconds);
        seconds += frame_seconds;

        std::array<KernelLocalActionResult, 8> results{};
        const std::uint32_t result_count = Kernel_PollLocalActionResults(
            kernel, results.data(), static_cast<std::uint32_t>(results.size()));
        for (std::uint32_t index = 0; index < result_count; ++index) {
            refused = refused ||
                (results[index].result == KernelLocalActionResultType_Corrected &&
                 results[index].reason == KernelLocalActionResultReason_EffectFailed);
        }
        std::array<RenderEntityState, 16> states{};
        const std::uint32_t count = Kernel_GetRenderStatesAtTime(
            kernel,
            static_cast<std::uint64_t>(seconds * 1000000.0),
            states.data(),
            static_cast<std::uint32_t>(states.size()));
        // Nothing is drawn until the first snapshot lands.
        return count == 0u
            ? static_cast<int>(KernelActionPhase_None)
            : static_cast<int>(find_player(states, count).action.phase);
    };

    for (int index = 0; index < 10 * frames_per_tick; ++index) {
        frame(false, false);
    }
    for (int index = 0; index < 20 * frames_per_tick; ++index) {
        frame(index == 0, true);
    }
    require(frame(false, true) == KernelActionPhase_Windup);

    int changes = 0;
    int recovery_frames = 0;
    int last = KernelActionPhase_Windup;
    for (int index = 0; index < 40 * frames_per_tick; ++index) {
        const int phase = frame(false, false);
        if (phase != last) {
            ++changes;
        }
        if (phase == KernelActionPhase_Recovery) {
            ++recovery_frames;
        }
        last = phase;
    }
    std::printf(
        "failed cast, %d frames a tick: %d phase changes, %d recovery frames\n",
        frames_per_tick, changes, recovery_frames);
    require(refused);
    // Windup -> Recovery -> None, and nothing in between.
    require(last == KernelActionPhase_None);
    require(changes == 2);
    const int recovery_ticks = recovery_frames / frames_per_tick;
    require(recovery_ticks + 2 >= static_cast<int>(kChargeRecoveryTicks));
    require(recovery_ticks <= static_cast<int>(kChargeRecoveryTicks) + 2);

    Kernel_Destroy(kernel);
}

/*
 * The same recovery, reached by a hold let go of: the authority ends it with
 * a Cancelled correction and recovers, and nothing predicted that recovery.
 */
void listen_host_released_hold_draws_one_recovery(int frames_per_tick, std::uint16_t port) {
    KernelConfig config{};
    config.mode = KernelMode_ListenServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;

    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    load_minimal_gameplay_catalog(kernel);
    require(Kernel_StartListenServer(kernel, port));
    KernelLocalPlayerInfo local_info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local_info));
    configure_local_player(kernel, local_info.player_net_id);
    KernelWeaponMechanicsDefinition held_rifle{};
    held_rifle.struct_size = sizeof(held_rifle);
    held_rifle.weapon_id = 0;
    held_rifle.fire_mode = KernelWeaponFireMode_Hitscan;
    held_rifle.magazine_size = 30;
    held_rifle.damage = 25;
    held_rifle.max_range = 100.0f;
    held_rifle.pellet_count = 1;
    held_rifle.segment_collider_template_id = 5;
    held_rifle.fire_action_template_id = 4003u;
    held_rifle.reload_action_template_id = 4002u;
    require(Kernel_ServerSetEntityWeaponMechanics(
        kernel, local_info.player_net_id, &held_rifle));
    const KernelVec3 high{0.0f, 500.0f, 0.0f};
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(
        kernel, local_info.player_net_id, &high, &facing));

    constexpr std::uint32_t kInstance = 3400u;
    const float frame_seconds = 1.0f / (30.0f * static_cast<float>(frames_per_tick));
    std::uint32_t input_seq = 1;
    double seconds = 0.0;
    const auto frame = [&](bool press, bool held) {
        KernelPlayerInput input{};
        input.input_seq = input_seq++;
        input.client_action_time_us = static_cast<std::uint64_t>(seconds * 1000000.0);
        input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
        input.selected_weapon = 0;
        if (press) {
            input.action_intent = KernelActionIntent{
                kInstance, KernelActionBinding_PrimaryFire, 0u, 0u};
        }
        input.action_input = KernelActionInput{
            kInstance, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        Kernel_SubmitPlayerInput(kernel, 1, &input);
        Kernel_Update(kernel, frame_seconds);
        seconds += frame_seconds;
        std::array<RenderEntityState, 16> states{};
        const std::uint32_t count = Kernel_GetRenderStatesAtTime(
            kernel,
            static_cast<std::uint64_t>(seconds * 1000000.0),
            states.data(),
            static_cast<std::uint32_t>(states.size()));
        return count == 0u
            ? static_cast<int>(KernelActionPhase_None)
            : static_cast<int>(find_player(states, count).action.phase);
    };
    for (int index = 0; index < 10 * frames_per_tick; ++index) {
        frame(false, false);
    }
    for (int index = 0; index < 20 * frames_per_tick; ++index) {
        frame(index == 0, true);
    }
    // Entries into Recovery after the release. One: it is never left and
    // come back to.
    int recoveries = 0;
    int last = frame(false, true);
    require(last != KernelActionPhase_None);
    for (int index = 0; index < 20 * frames_per_tick; ++index) {
        const int phase = frame(false, false);
        if (phase == KernelActionPhase_Recovery && last != KernelActionPhase_Recovery) {
            ++recoveries;
        }
        last = phase;
    }
    std::printf(
        "released hold, %d frames a tick: %d recoveries\n", frames_per_tick, recoveries);
    require(last == KernelActionPhase_None);
    require(recoveries == 1);
    Kernel_Destroy(kernel);
}

}  // namespace

int main() {
    listen_host_failed_cast_draws_one_recovery(1, 7781);
    listen_host_failed_cast_draws_one_recovery(16, 7782);
    listen_host_released_hold_draws_one_recovery(1, 7783);
    listen_host_released_hold_draws_one_recovery(16, 7784);
    catalog_loaded_before_the_server_starts_survives_the_reset();
    listen_host_hold_keeps_the_ammo_it_spent();

    KernelConfig config{};
    config.mode = KernelMode_ListenServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;

    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartListenServer(kernel, 8048));
    load_minimal_gameplay_catalog(kernel);

    std::array<KernelEvent, 16> events{};
    const std::uint32_t event_count =
        Kernel_PollEvents(kernel, events.data(), static_cast<std::uint32_t>(events.size()));
    bool saw_player_joined = false;
    bool saw_player_spawned = false;
    for (std::uint32_t index = 0; index < event_count; ++index) {
        saw_player_joined =
            saw_player_joined || events[index].type == KernelEventType_PlayerJoined;
        saw_player_spawned =
            saw_player_spawned || events[index].type == KernelEventType_EntitySpawned;
    }
    require(saw_player_joined);
    require(saw_player_spawned);

    std::array<RenderEntityState, 16> before_states{};
    std::uint32_t before_count = Kernel_GetRenderStates(
        kernel,
        before_states.data(),
        static_cast<std::uint32_t>(before_states.size()));
    require(before_count == 0);
    KernelLocalPlayerInfo local_info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local_info));
    configure_local_player(kernel, local_info.player_net_id);
    Kernel_Update(kernel, 0.0f);
    before_count = Kernel_GetRenderStates(
        kernel,
        before_states.data(),
        static_cast<std::uint32_t>(before_states.size()));
    require(before_count == 0);
    Kernel_Update(kernel, 1.0f / 30.0f);
    before_count = Kernel_GetRenderStates(
        kernel,
        before_states.data(),
        static_cast<std::uint32_t>(before_states.size()));
    require(before_count == 1);
    require(!has_non_player_state(before_states, before_count));
    const RenderEntityState before_player =
        find_player(before_states, before_count);
    require(local_info.player_net_id == before_player.net_id);
    require(before_player.hp == 100);
    require(before_player.max_hp == 100);
    std::array<KernelServerEntityState, 16> queried_players{};
    for (KernelServerEntityState& state : queried_players) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t player_query_count = Kernel_ServerQueryEntities(
        kernel,
        1,
        queried_players.data(),
        static_cast<std::uint32_t>(queried_players.size()));
    require(player_query_count == 1);
    const KernelServerEntityState queried_player =
        find_server_entity(queried_players, player_query_count, before_player.net_id);
    require(queried_player.valid != 0u);
    require(queried_player.entity_type == 1);
    require(queried_player.actor_type == KernelActorType_Player);
    require(queried_player.hp == 100);
    require(queried_player.max_hp == 100);

    KernelPlayerInput input{};
    input.input_seq = 1;
    input.client_action_time_us = 0;
    input.move = KernelVec2{1.0f, 0.0f};
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    Kernel_SubmitPlayerInput(kernel, 1, &input);

    Kernel_Update(kernel, 0.0f);
    std::array<RenderEntityState, 16> predicted_states{};
    const std::uint32_t predicted_count = Kernel_GetRenderStates(
        kernel,
        predicted_states.data(),
        static_cast<std::uint32_t>(predicted_states.size()));
    require(predicted_count == 1);
    require(!has_non_player_state(predicted_states, predicted_count));
    const RenderEntityState predicted_player =
        find_player(predicted_states, predicted_count);
    require(predicted_player.position.x == before_player.position.x);
    require(predicted_player.hp == 100);
    require(predicted_player.max_hp == 100);

    Kernel_Update(kernel, 1.0f / 30.0f);

    std::array<RenderEntityState, 16> after_states{};
    const std::uint32_t after_count = Kernel_GetRenderStates(
        kernel,
        after_states.data(),
        static_cast<std::uint32_t>(after_states.size()));
    require(after_count == 1);
    require(!has_non_player_state(after_states, after_count));
    const RenderEntityState after_player = find_player(after_states, after_count);
    require(after_player.position.x > before_player.position.x);
    require(after_player.hp == 100);
    require(after_player.max_hp == 100);

    Kernel_Update(kernel, 1.0f / 30.0f);
    std::array<RenderEntityState, 16> held_states{};
    const std::uint32_t held_count = Kernel_GetRenderStates(
        kernel,
        held_states.data(),
        static_cast<std::uint32_t>(held_states.size()));
    const RenderEntityState held_player = find_player(held_states, held_count);
    require(held_player.position.x > after_player.position.x);

    KernelPlayerInput fire_input{};
    fire_input.input_seq = 2;
    fire_input.client_action_time_us = 66666;
    fire_input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    fire_input.action_intent = KernelActionIntent{
        3000u, KernelActionBinding_PrimaryFire, 0u, 0u};
    fire_input.selected_weapon = 0;
    Kernel_SubmitPlayerInput(kernel, 1, &fire_input);
    Kernel_Update(kernel, 1.0f / 30.0f);

    std::array<KernelEvent, 16> combat_events{};
    const std::uint32_t combat_event_count = Kernel_PollEvents(
        kernel,
        combat_events.data(),
        static_cast<std::uint32_t>(combat_events.size()));
    bool saw_fire_confirmed = false;
    for (std::uint32_t index = 0; index < combat_event_count; ++index) {
        saw_fire_confirmed =
            saw_fire_confirmed ||
            combat_events[index].type == KernelEventType_FireConfirmed;
        require(combat_events[index].type != KernelEventType_DamageApplied);
    }
    require(saw_fire_confirmed);

    KernelPlayerInput projectile_input{};
    projectile_input.input_seq = 3;
    projectile_input.client_action_time_us = 100000;
    projectile_input.action_intent = KernelActionIntent{
        3001u, KernelActionBinding_PrimaryFire, 0u, 0u};
    projectile_input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    projectile_input.selected_weapon = 2;
    Kernel_SubmitPlayerInput(kernel, 1, &projectile_input);

    std::array<RenderEntityState, 16> before_projectile_states{};
    const std::uint32_t before_projectile_count = Kernel_GetRenderStates(
        kernel,
        before_projectile_states.data(),
        static_cast<std::uint32_t>(before_projectile_states.size()));
    require(!has_projectile_action(
        before_projectile_states,
        before_projectile_count,
        projectile_input.action_intent.action_instance_id));

    Kernel_Update(kernel, 1.0f / 30.0f);

    std::array<RenderEntityState, 16> predicted_projectile_states{};
    const std::uint32_t predicted_projectile_count = Kernel_GetRenderStates(
        kernel,
        predicted_projectile_states.data(),
        static_cast<std::uint32_t>(predicted_projectile_states.size()));
    const RenderEntityState predicted_projectile = find_projectile_action(
        predicted_projectile_states,
        predicted_projectile_count,
        projectile_input.action_intent.action_instance_id);
    require(predicted_projectile.entity_id != 0);

    std::array<KernelEvent, 16> projectile_events{};
    const std::uint32_t projectile_event_count = Kernel_PollEvents(
        kernel,
        projectile_events.data(),
        static_cast<std::uint32_t>(projectile_events.size()));
    bool saw_projectile_fire_confirmed = false;
    std::uint32_t projectile_net_id = 0;
    for (std::uint32_t index = 0; index < projectile_event_count; ++index) {
        saw_projectile_fire_confirmed =
            saw_projectile_fire_confirmed ||
            projectile_events[index].type == KernelEventType_FireConfirmed;
        if (projectile_events[index].type == KernelEventType_EntitySpawned &&
            projectile_events[index].net_id != local_info.player_net_id) {
            projectile_net_id = projectile_events[index].net_id;
            require(projectile_events[index].code == 3);
        }
    }
    require(saw_projectile_fire_confirmed);
    require(projectile_net_id != 0);

    std::array<RenderEntityState, 16> projectile_states{};
    const std::uint32_t projectile_count = Kernel_GetRenderStates(
        kernel,
        projectile_states.data(),
        static_cast<std::uint32_t>(projectile_states.size()));
    const RenderEntityState projectile_state =
        find_entity(projectile_states, projectile_count, projectile_net_id);
    require(projectile_state.entity_type == 3);
    require(projectile_state.entity_id == predicted_projectile.entity_id);
    require(projectile_state.action_instance_id ==
           projectile_input.action_intent.action_instance_id);

    Kernel_Update(kernel, 1.0f / 30.0f);
    std::array<RenderEntityState, 16> moved_projectile_states{};
    const std::uint32_t moved_projectile_count = Kernel_GetRenderStates(
        kernel,
        moved_projectile_states.data(),
        static_cast<std::uint32_t>(moved_projectile_states.size()));
    const RenderEntityState moved_projectile_state =
        find_entity(moved_projectile_states, moved_projectile_count, projectile_net_id);
    require(moved_projectile_state.entity_type == 3);
    require(moved_projectile_state.position.x > projectile_state.position.x);

    KernelPlayerInput rocket_input{};
    rocket_input.input_seq = 4;
    rocket_input.client_action_time_us = 133333;
    rocket_input.action_intent = KernelActionIntent{
        3002u, KernelActionBinding_PrimaryFire, 0u, 0u};
    rocket_input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    rocket_input.selected_weapon = network_example::kWeaponSlot3;
    Kernel_SubmitPlayerInput(kernel, 1, &rocket_input);

    std::array<RenderEntityState, 16> before_rocket_states{};
    const std::uint32_t before_rocket_count = Kernel_GetRenderStates(
        kernel,
        before_rocket_states.data(),
        static_cast<std::uint32_t>(before_rocket_states.size()));
    require(!has_projectile_action(
        before_rocket_states,
        before_rocket_count,
        rocket_input.action_intent.action_instance_id));

    Kernel_Update(kernel, 1.0f);
    std::array<RenderEntityState, 16> predicted_rocket_states{};
    const std::uint32_t predicted_rocket_count = Kernel_GetRenderStates(
        kernel,
        predicted_rocket_states.data(),
        static_cast<std::uint32_t>(predicted_rocket_states.size()));
    const RenderEntityState predicted_rocket = find_projectile_action(
        predicted_rocket_states,
        predicted_rocket_count,
        rocket_input.action_intent.action_instance_id);
    require(predicted_rocket.entity_id != 0);
    std::array<KernelEvent, 16> rocket_events{};
    const std::uint32_t rocket_event_count = Kernel_PollEvents(
        kernel,
        rocket_events.data(),
        static_cast<std::uint32_t>(rocket_events.size()));
    std::uint32_t rocket_net_id = 0;
    for (std::uint32_t index = 0; index < rocket_event_count; ++index) {
        if (rocket_events[index].type == KernelEventType_EntitySpawned &&
            rocket_events[index].net_id != local_info.player_net_id) {
            rocket_net_id = rocket_events[index].net_id;
            require(rocket_events[index].code == 3);
        }
    }
    require(rocket_net_id != 0);

    std::array<RenderEntityState, 16> rocket_states{};
    const std::uint32_t rocket_count = Kernel_GetRenderStates(
        kernel,
        rocket_states.data(),
        static_cast<std::uint32_t>(rocket_states.size()));
    const RenderEntityState rocket_state =
        find_entity(rocket_states, rocket_count, rocket_net_id);
    require(rocket_state.entity_type == 3);
    require(rocket_state.entity_id == predicted_rocket.entity_id);
    require(rocket_state.action_instance_id ==
           rocket_input.action_intent.action_instance_id);

    KernelPlayerInput rejected_projectile_input{};
    rejected_projectile_input.input_seq = 5;
    rejected_projectile_input.client_action_time_us = 166666;
    rejected_projectile_input.action_intent = KernelActionIntent{
        3003u, KernelActionBinding_PrimaryFire, 0u, 0u};
    rejected_projectile_input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    rejected_projectile_input.selected_weapon = 2;
    Kernel_SubmitPlayerInput(kernel, 1, &rejected_projectile_input);
    std::array<RenderEntityState, 16> rejected_predicted_states{};
    const std::uint32_t rejected_predicted_count = Kernel_GetRenderStates(
        kernel,
        rejected_predicted_states.data(),
        static_cast<std::uint32_t>(rejected_predicted_states.size()));
    require(!has_projectile_action(
        rejected_predicted_states,
        rejected_predicted_count,
        rejected_projectile_input.action_intent.action_instance_id));
    Kernel_Update(kernel, 1.0f / 30.0f);
    std::array<RenderEntityState, 16> rejected_after_states{};
    const std::uint32_t rejected_after_count = Kernel_GetRenderStates(
        kernel,
        rejected_after_states.data(),
        static_cast<std::uint32_t>(rejected_after_states.size()));
    require(has_projectile_action(
        rejected_after_states,
        rejected_after_count,
        rejected_projectile_input.action_intent.action_instance_id));

    KernelServerEntityCreateInfo enemy_create{};
    enemy_create.struct_size = sizeof(enemy_create);
    enemy_create.entity_template_id = 102u;
    enemy_create.position = KernelVec3{6.0f, 25.0f, 0.0f};
    enemy_create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    enemy_create.animation_state = 4;
    enemy_create.visual_flags = 8;
    std::uint32_t enemy_net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &enemy_create, &enemy_net_id));
    require(enemy_net_id != 0);
    std::array<KernelServerEntityState, 16> queried_enemies{};
    for (KernelServerEntityState& state : queried_enemies) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t enemy_query_count = Kernel_ServerQueryEntities(
        kernel,
        1,
        queried_enemies.data(),
        static_cast<std::uint32_t>(queried_enemies.size()));
    require(enemy_query_count >= 2);
    const KernelServerEntityState queried_enemy =
        find_server_entity(queried_enemies, enemy_query_count, enemy_net_id);
    require(queried_enemy.valid != 0u);
    require(queried_enemy.entity_type == 1);
    require(queried_enemy.actor_type == KernelActorType_Agent);
    require(queried_enemy.position.x == enemy_create.position.x);
    require(queried_enemy.position.y == enemy_create.position.y);

    Kernel_Update(kernel, 0.0f);
    std::array<RenderEntityState, 16> spawned_states{};
    std::uint32_t spawned_count = Kernel_GetRenderStates(
        kernel,
        spawned_states.data(),
        static_cast<std::uint32_t>(spawned_states.size()));
    require(!has_entity(spawned_states, spawned_count, enemy_net_id));

    Kernel_Update(kernel, 1.0f / 30.0f);
    spawned_count = Kernel_GetRenderStates(
        kernel,
        spawned_states.data(),
        static_cast<std::uint32_t>(spawned_states.size()));
    require(spawned_count >= 2);
    const RenderEntityState first_enemy_render =
        find_entity(spawned_states, spawned_count, enemy_net_id);
    KernelServerEntityState finalized_enemy{};
    finalized_enemy.struct_size = sizeof(finalized_enemy);
    require(Kernel_ServerGetEntityState(
        kernel,
        enemy_net_id,
        &finalized_enemy));
    require(finalized_enemy.position.y < enemy_create.position.y);
    require(first_enemy_render.position.x == finalized_enemy.position.x);
    require(first_enemy_render.position.y == finalized_enemy.position.y);
    require(first_enemy_render.position.z == finalized_enemy.position.z);

    KernelServerEntityCreateInfo far_enemy_create = enemy_create;
    far_enemy_create.position = KernelVec3{100.0f, 25.0f, 0.0f};
    std::uint32_t far_enemy_net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &far_enemy_create, &far_enemy_net_id));
    require(far_enemy_net_id != 0);
    Kernel_Update(kernel, 1.0f / 30.0f);
    std::array<RenderEntityState, 16> filtered_states{};
    const std::uint32_t filtered_count = Kernel_GetRenderStates(
        kernel,
        filtered_states.data(),
        static_cast<std::uint32_t>(filtered_states.size()));
    require(!has_entity(filtered_states, filtered_count, far_enemy_net_id));

    std::array<KernelEvent, 16> spawn_events{};
    const std::uint32_t spawn_event_count = Kernel_PollEvents(
        kernel,
        spawn_events.data(),
        static_cast<std::uint32_t>(spawn_events.size()));
    bool saw_enemy_spawned = false;
    for (std::uint32_t index = 0; index < spawn_event_count; ++index) {
        saw_enemy_spawned =
            saw_enemy_spawned ||
            (spawn_events[index].type == KernelEventType_EntitySpawned &&
             spawn_events[index].net_id == enemy_net_id);
    }
    require(saw_enemy_spawned);

    require(Kernel_ServerDestroyEntity(
        kernel,
        enemy_net_id,
        KernelDespawnReason_Destroyed));
    require(Kernel_ServerDestroyEntity(
        kernel,
        far_enemy_net_id,
        KernelDespawnReason_Destroyed));
    Kernel_Update(kernel, 0.0f);

    std::array<RenderEntityState, 16> despawned_states{};
    const std::uint32_t despawned_count = Kernel_GetRenderStates(
        kernel,
        despawned_states.data(),
        static_cast<std::uint32_t>(despawned_states.size()));
    require(!has_entity(despawned_states, despawned_count, enemy_net_id));
    require(!has_entity(despawned_states, despawned_count, far_enemy_net_id));

    Kernel_Destroy(kernel);
    return 0;
}
