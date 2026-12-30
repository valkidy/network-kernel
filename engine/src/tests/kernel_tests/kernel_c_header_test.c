#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "kernel/public/kernel_api.h"

static void require_impl(int condition, const char* expression, int line) {
    if (!condition) {
        fprintf(stderr, "require failed at line %d: %s\n", line, expression);
        abort();
    }
}

#define require(condition) require_impl((condition) ? 1 : 0, #condition, __LINE__)

_Static_assert(
    KERNEL_ABI_VERSION == 118u,
    "action possibility");
_Static_assert(
    offsetof(KernelActionDefinition, possibility_percent) ==
            offsetof(KernelActionDefinition, modifier_operation) + 1u &&
        offsetof(KernelActionDefinition, impulse_flags) ==
            offsetof(KernelActionDefinition, possibility_percent) + 1u,
    "ABI 110: possibility_percent is the old reserved1 byte, layout unchanged");
_Static_assert(
    KernelWeaponFireMode_TargetedStrikeSurface == 7 &&
        KernelWeaponFireMode_LockMissile == 6,
    "ABI 110: the surface strike is an appended fire mode");
_Static_assert(
    KernelEntityTriggerActionType_ApplyBlockMovement == 18 &&
        KERNEL_VISUAL_FLAG_DOWNED == 0x00008000u,
    "ABI 110: the movement block and the downed flag are appended");
_Static_assert(
    KernelEntityTriggerActionType_ApplyHoverMovement == 17 &&
        KERNEL_VISUAL_FLAG_HOVERING == 0x00004000u,
    "ABI 109: the hover action type and visual flag are appended");
_Static_assert(
    offsetof(KernelActionDefinition, hover_height_meters) ==
            offsetof(KernelActionDefinition, lock_origin_lift) + 4u &&
        offsetof(KernelActionDefinition, hover_vertical_speed) ==
            offsetof(KernelActionDefinition, hover_height_meters) + 4u &&
        offsetof(KernelActionDefinition, slip_run_distance_meters) ==
            offsetof(KernelActionDefinition, hover_vertical_speed) + 4u,
    "the ABI 109 hover fields are appended after lock_origin_lift");
_Static_assert(
    KernelEntityTriggerActionType_ApplySlip == 19 &&
        KERNEL_VISUAL_FLAG_SLIPPING == 0x00020000u &&
        offsetof(KernelActionDefinition, slip_slide_distance_meters) ==
            offsetof(KernelActionDefinition, slip_run_distance_meters) + 4u &&
        offsetof(KernelActionDefinition, slip_grace_ticks) ==
            offsetof(KernelActionDefinition, slip_slide_distance_meters) + 4u &&
        offsetof(KernelActionDefinition, slip_recover_ticks) ==
            offsetof(KernelActionDefinition, slip_grace_ticks) + 2u &&
        offsetof(KernelActionDefinition, slip_fall_ticks) ==
            offsetof(KernelActionDefinition, slip_recover_ticks) + 2u &&
        offsetof(KernelActionDefinition, slip_slide_ticks) ==
            offsetof(KernelActionDefinition, slip_fall_ticks) + 2u &&
        offsetof(KernelActionDefinition, slip_immune_ticks) ==
            offsetof(KernelActionDefinition, slip_slide_ticks) + 2u &&
        sizeof(KernelActionDefinition) ==
            offsetof(KernelActionDefinition, reserved_slip0) + 2u,
    "ABI 112: the slip action type, visual flag and slip fields are appended "
    "after the hover fields; ABI 116 appends the fall, slide and immunity "
    "ticks");
_Static_assert(
    KernelEventVec3Source_SurfaceNormal == 5,
    "ABI 108: the surface normal source is an appended enum value");
_Static_assert(
    KernelEntityTriggerActionType_LockStrike == 16 &&
        KernelLockStrikeMode_Instant == 0 && KernelLockStrikeMode_Missile == 1,
    "lock_strike: the action type is appended");
_Static_assert(
    offsetof(KernelActionDefinition, lock_collider_template_id) ==
            offsetof(KernelActionDefinition, status_strength) + 4u &&
        offsetof(KernelActionDefinition, lock_mode) ==
            offsetof(KernelActionDefinition, lock_collider_template_id) + 4u &&
        offsetof(KernelActionDefinition, lock_repeat_count) ==
            offsetof(KernelActionDefinition, lock_mode) + 2u &&
        offsetof(KernelActionDefinition, lock_repeat_interval_ticks) ==
            offsetof(KernelActionDefinition, lock_repeat_count) + 2u &&
        offsetof(KernelActionDefinition, lock_origin_lift) ==
            offsetof(KernelActionDefinition, lock_repeat_interval_ticks) + 4u,
    "the ABI 107 lock_strike fields are appended after status_strength");
_Static_assert(
    sizeof(KernelLockMissileView) == 40u &&
        offsetof(KernelLockMissileView, flags) == 14u &&
        offsetof(KernelLockMissileView, origin) == 24u &&
        offsetof(KernelLockMissileView, projectile_template_id) == 36u &&
        offsetof(KernelLockStrikeEvent, flags) == 14u &&
        KERNEL_LOCK_STRIKE_FLAG_GRAPH == 1u &&
        KERNEL_LOCK_MISSILE_FLAG_FROM_ORIGIN == 1u,
    "ABI 107: lock records name a graph's strike, and a missile its origin");
_Static_assert(
    KernelWeaponFireMode_LockInstant == 5 &&
        KernelWeaponFireMode_LockMissile == 6,
    "lock-on weapons: the lock_instant fire mode");
_Static_assert(
    KernelEntityTriggerActionType_ApplyBlockActions == 12 &&
        KernelEntityTriggerActionType_ApplySuspendMovement == 13 &&
        KernelEntityTriggerActionType_ApplyUntargetable == 14 &&
        KernelLocalActionResultReason_StatusBlocked == 17,
    "the ABI 102 enum values are appended");
_Static_assert(
    offsetof(KernelActionDefinition, status_direction_authored) >
            offsetof(KernelActionDefinition, reserve_refill_percent) &&
        offsetof(KernelActionDefinition, suspend_rise_speed) >
            offsetof(KernelActionDefinition, status_direction_authored) &&
        offsetof(KernelActionDefinition, suspend_drift_speed) >
            offsetof(KernelActionDefinition, suspend_rise_speed) &&
        offsetof(KernelActionDefinition, status_strength) >
            offsetof(KernelActionDefinition, suspend_drift_speed),
    "the ABI 102 action fields are appended after the reserve refill");
_Static_assert(
    offsetof(KernelActionDefinition, pull_strength) >
        offsetof(KernelActionDefinition, spawn_placement),
    "pull_strength is appended after every field that existed before ABI 100");
_Static_assert(
    offsetof(KernelMovementDefinition, hover_height_meters) >
            offsetof(KernelMovementDefinition, movement_collision_mask) &&
        offsetof(KernelMovementDefinition, hover_vertical_speed_meters_per_second) >
            offsetof(KernelMovementDefinition, hover_height_meters),
    "the hover fields are appended after every field that existed before ABI 99");
_Static_assert(
    KernelMovementControllerType_Hover == 4,
    "the ABI 99 enum value is appended");
_Static_assert(
    offsetof(KernelAreaEffectMechanicsDefinition, shape) >
            offsetof(KernelAreaEffectMechanicsDefinition, motion_collision_mask) &&
        offsetof(KernelAreaEffectMechanicsDefinition, probe_depth) >
            offsetof(KernelAreaEffectMechanicsDefinition, half_height),
    "the area effect shape and motion fields are appended after ABI 97's");
_Static_assert(
    KernelAreaEffectShape_Cylinder == 1 &&
        KernelAreaEffectMotion_GroundFollow == 1,
    "the ABI 98 enum values");
_Static_assert(
    offsetof(RenderEntityState, shelter_net_id) >
            offsetof(RenderEntityState, beam_end) &&
        offsetof(RenderEntityState, shelter_seat) >
            offsetof(RenderEntityState, shelter_net_id),
    "the shelter fields are appended after every field that existed before ABI 97");
_Static_assert(
    offsetof(KernelActionDefinition, ui_id) >
        offsetof(KernelActionDefinition, pull_max_speed),
    "ui_id is appended after every field that existed before ABI 96");
_Static_assert(
    KernelEntityTriggerActionType_OpenUi == 10 &&
        KernelEventType_UiOpened == 16 &&
        KernelEventType_ShelterChanged == 17 &&
        KernelGameplayRequestRejection_InstigatorSheltered == 18 &&
        KernelLocalActionResultReason_Sheltered == 15,
    "the ABI 96 enum values are appended");
_Static_assert(
    KernelLocalActionResultReason_ItemAction == 16,
    "the ABI 101 enum value is appended");
_Static_assert(
    offsetof(KernelEvent, related_net_id) >
            offsetof(KernelEvent, health_delta) &&
        sizeof(KernelEvent) == 48u,
    "related_net_id fills KernelEvent's tail padding: the size is unchanged");
_Static_assert(
    offsetof(KernelPropPopulationRuleDefinition, cleanup_runs_on_destroy) ==
            12u &&
        sizeof(KernelPropPopulationRuleDefinition) == 16u,
    "cleanup_runs_on_destroy is appended to the population rule in ABI 96");
_Static_assert(
    sizeof(KernelLocalShelterState) == 16u &&
        offsetof(KernelAbiInfo, local_shelter_state_size) >
            offsetof(KernelAbiInfo, local_weapon_state_size) &&
        KERNEL_CAPABILITY_LOCAL_SHELTER_STATE == UINT64_C(0x0002000000000000),
    "the local shelter query is added in ABI 96");
_Static_assert(
    KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT == UINT64_C(0x0008000000000000) &&
        (KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT &
         (KERNEL_CAPABILITY_LOG_CAPTURE | KERNEL_CAPABILITY_LOCAL_SHELTER_STATE |
          KERNEL_CAPABILITY_GAME_MESSAGES)) == 0,
    "the fall death height is additive within ABI 108, on a bit of its own");
_Static_assert(
    KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES == UINT32_C(256) * 1024u * 1024u,
    "a static collision scene may be 256 MiB: a 2880 m terrain's is ~145 MB");
_Static_assert(
    KERNEL_CAPABILITY_SERVER_PORTALS == UINT64_C(0x0100000000000000) &&
        (KERNEL_CAPABILITY_SERVER_PORTALS &
         (KERNEL_CAPABILITY_PLAYER_BARRIERS | KERNEL_CAPABILITY_STATIC_SCENE_SLOTS |
          KERNEL_CAPABILITY_AGENT_COMMANDS | KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS |
          KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT)) == 0,
    "server portals are additive within ABI 109, on a bit of its own");
_Static_assert(
    KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION == UINT64_C(0x0200000000000000) &&
        (KERNEL_CAPABILITY_SERVER_PORTAL_EXIT_ROTATION &
         (KERNEL_CAPABILITY_SERVER_PORTALS | KERNEL_CAPABILITY_PLAYER_BARRIERS |
          KERNEL_CAPABILITY_STATIC_SCENE_SLOTS | KERNEL_CAPABILITY_AGENT_COMMANDS |
          KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS | KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT |
          KERNEL_CAPABILITY_LOG_CAPTURE | KERNEL_CAPABILITY_LOCAL_SHELTER_STATE |
          KERNEL_CAPABILITY_GAME_MESSAGES)) == 0,
    "the portal exit rotation is additive within ABI 110, on a bit of its own");
_Static_assert(
    sizeof(KernelServerPortalCreateInfo) == 64u &&
        offsetof(KernelServerPortalCreateInfo, position) == 12u &&
        offsetof(KernelServerPortalCreateInfo, rotation) == 24u &&
        offsetof(KernelServerPortalCreateInfo, destination) == 40u &&
        offsetof(KernelServerPortalCreateInfo, forward) == 52u,
    "KernelServerPortalCreateInfo is 64 bytes");
_Static_assert(
    KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS == UINT64_C(0x0010000000000000) &&
        (KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS &
         (KERNEL_CAPABILITY_LOG_CAPTURE | KERNEL_CAPABILITY_LOCAL_SHELTER_STATE |
          KERNEL_CAPABILITY_GAME_MESSAGES |
          KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT)) == 0 &&
        sizeof(KernelDamageRecord) == 32u &&
        offsetof(KernelDamageRecord, hit_position) == 16u,
    "damage records are additive within ABI 109, on a bit of their own; a "
    "managed mirror must match this layout");
_Static_assert(
    KERNEL_CAPABILITY_AGENT_COMMANDS == UINT64_C(0x0020000000000000) &&
        (KERNEL_CAPABILITY_AGENT_COMMANDS &
         (KERNEL_CAPABILITY_LOG_CAPTURE | KERNEL_CAPABILITY_LOCAL_SHELTER_STATE |
          KERNEL_CAPABILITY_GAME_MESSAGES |
          KERNEL_CAPABILITY_SERVER_FALL_DEATH_HEIGHT |
          KERNEL_CAPABILITY_SERVER_DAMAGE_RECORDS)) == 0 &&
        sizeof(KernelAgentCommand) == 48u &&
        offsetof(KernelAgentCommand, request_id) == 16u &&
        offsetof(KernelAgentCommand, behavior) == 30u &&
        offsetof(KernelAgentCommand, flags) == 31u &&
        offsetof(KernelAgentCommand, position) == 32u &&
        sizeof(KernelAgentCommandOutcome) == 24u &&
        offsetof(KernelAgentCommandOutcome, status) == 20u,
    "agent commands are additive within ABI 109, on a bit of their own; a "
    "managed mirror must match these layouts");
_Static_assert(
    offsetof(KernelActionDefinition, pull_mode) >
        offsetof(KernelActionDefinition, repeat_stagger_lifetime_ticks),
    "the pull block is appended after every field that existed before ABI 95");
_Static_assert(
    KernelEntityTriggerActionType_ApplyPull == 9 &&
        KernelEventVec3Source_SubjectPosition == 4,
    "apply_pull and the subject position source are appended enum values");
_Static_assert(
    offsetof(KernelProjectileMechanicsDefinition, launch) >
        offsetof(KernelProjectileMechanicsDefinition, collision_query_mode),
    "launch is appended after every field that existed before ABI 94");
_Static_assert(
    sizeof(KernelLogMessage) == 24u + KERNEL_LOG_MESSAGE_TEXT_SIZE,
    "a managed mirror of a log line must match this layout");
_Static_assert(
    offsetof(KernelLogMessage, sequence) == 16u &&
        offsetof(KernelLogMessage, text) == 24u,
    "Unity's KernelLogBridge reads a log line at these fixed offsets");
_Static_assert(
    offsetof(KernelEntityTemplateDefinition, knockdown_recovery_ticks) >
        offsetof(KernelEntityTemplateDefinition, death_policy),
    "the knockdown recovery is appended to KernelEntityTemplateDefinition");
_Static_assert(
    sizeof(KernelServerReviveInfo) == 16u,
    "a managed mirror of the revive arguments must match this layout");
_Static_assert(
    offsetof(KernelEntityTemplateDefinition, death_policy) >
        offsetof(KernelEntityTemplateDefinition, stagger_immunity_ticks),
    "the death policy is appended to KernelEntityTemplateDefinition");
_Static_assert(
    offsetof(KernelActionDefinition, damage_stagger) >
        offsetof(KernelActionDefinition, impulse_strength_vertical),
    "damage stagger is appended to KernelActionDefinition");
_Static_assert(
    offsetof(KernelActionTriggerDefinition, damage_stagger) >
        offsetof(KernelActionTriggerDefinition, impulse_strength_vertical),
    "damage stagger is appended to KernelActionTriggerDefinition");
_Static_assert(
    offsetof(KernelEntityTemplateDefinition, stagger_immunity_ticks) >
        offsetof(KernelEntityTemplateDefinition, force_resistance),
    "the stagger profile is appended to KernelEntityTemplateDefinition");
_Static_assert(
    sizeof(KernelLocalWeaponState) == 20u,
    "a managed mirror of the local weapon state must match this layout");
_Static_assert(
    offsetof(KernelWeaponMechanicsDefinition, melee_collider_template_id) >
        offsetof(KernelWeaponMechanicsDefinition, collision_mask),
    "the melee collider template is appended");
_Static_assert(
    offsetof(KernelAreaEffectMechanicsDefinition, motion_collision_mask) >
        offsetof(KernelAreaEffectMechanicsDefinition, collision_mask),
    "the area effect motion mask is appended");
_Static_assert(
    offsetof(KernelAreaEffectMechanicsDefinition, hit_instigator) >
        offsetof(KernelAreaEffectMechanicsDefinition, collision_mask),
    "the area effect instigator switch is appended");
_Static_assert(
    offsetof(KernelWeaponMechanicsDefinition, collision_mask) >
        offsetof(KernelWeaponMechanicsDefinition, reload_action_template_id),
    "the weapon collision mask is appended");
_Static_assert(
    KERNEL_HIT_ZONE_UNSCALED != 0u,
    "the neutral multiplier must not be zero, or unauthored volumes are immune");
_Static_assert(
    (KERNEL_COLLISION_MASK_DAMAGEABLE & KERNEL_COLLISION_LAYER_LIMB) == 0u,
    "limbs stay out of the damageable aggregate");
_Static_assert(
    (KERNEL_MOVEMENT_MASK_DEFAULT & KERNEL_MOVEMENT_LAYER_LIMB) == 0u,
    "limbs stay out of what zero selects");
_Static_assert(
    (KERNEL_MOVEMENT_MASK_SUPPORTED & KERNEL_MOVEMENT_LAYER_LIMB) != 0u,
    "limbs are authorable");
_Static_assert(
    (KERNEL_MOVEMENT_MASK_DEFAULT & KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER) == 0u,
    "player barriers stay out of what zero selects");
_Static_assert(
    (KERNEL_MOVEMENT_MASK_SUPPORTED & KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER) != 0u,
    "player barriers are authorable");
_Static_assert(
    offsetof(RenderEntityState, beam_end) >
        offsetof(RenderEntityState, carrier_entity_id),
    "beam endpoint is appended");
_Static_assert(
    offsetof(KernelStatusEffectDefinition, max_stacks) >
        offsetof(KernelStatusEffectDefinition, on_expire_trigger),
    "status stack authoring fields are appended");
_Static_assert(
    offsetof(KernelStatusEffectView, stack_count) >
        offsetof(KernelStatusEffectView, expire_tick),
    "status stack query fields are appended");
_Static_assert(
    offsetof(KernelRemoteActionPresentationEvent, stack_count) >
        offsetof(KernelRemoteActionPresentationEvent, duration_ticks),
    "status stack presentation fields are appended");
_Static_assert(
    offsetof(KernelSkeletonBindingDefinition, colliders) >
        offsetof(KernelSkeletonBindingDefinition, stance_crouch_meters),
    "limb colliders are appended to the skeleton binding ABI");
_Static_assert(
    offsetof(KernelMovementDefinition, movement_collision_mask) >
        offsetof(KernelMovementDefinition, max_yaw_degrees_per_second),
    "movement collision mask is appended to the movement ABI");
_Static_assert(
    offsetof(KernelSkeletonBindingDefinition, stance_crouch_meters) >
        offsetof(KernelSkeletonBindingDefinition, processing_order),
    "stance crouch is appended to the skeleton binding ABI");
_Static_assert(
    sizeof(KernelActionDefinition) ==
        84u + 16u + 16u + 8u + 4u + 4u + 16u + 16u + 8u + 12u + 8u,
    "KernelActionDefinition ABI size: 84 bytes before ABI 94, plus the "
    "16-byte spawn lifetime and repeat block, plus ABI 95's 16-byte pull "
    "block, plus ABI 96's ui_id and spawn_placement, plus ABI 100's "
    "pull_strength, plus ABI 101's two reserve refill fields, plus ABI 102's "
    "status direction flag, two suspend speeds and status strength, plus "
    "ABI 107's 16-byte lock_strike block, plus ABI 109's two hover fields, "
    "plus ABI 112's 12-byte slip block, plus ABI 116's 8-byte slip phases");
_Static_assert(
    sizeof(KernelActionTriggerDefinition) ==
        764u + 8u * 16u + 8u * 16u + 8u * 8u + 8u * 4u + 8u * 4u + 8u * 16u +
            8u * 16u + 8u * 8u + 8u * 12u + 8u * 8u,
    "KernelActionTriggerDefinition ABI size: its eight actions each grew by "
    "the ABI 94 repeat block, the ABI 95 pull block, ABI 96's ui_id and "
    "spawn_placement, ABI 100's pull_strength, ABI 101's reserve refill and "
    "ABI 102's status direction, suspend speeds and status strength, ABI "
    "107's lock_strike block, ABI 109's hover fields and ABI 112's slip "
    "block");
_Static_assert(
    offsetof(KernelActionDefinition, spawn_placement) >
            offsetof(KernelActionDefinition, ui_id) &&
        KERNEL_SPAWN_PLACEMENT_EXACT == 0u && KERNEL_SPAWN_PLACEMENT_CLEAR == 1u,
    "spawn_placement is appended after ui_id; exact is the zero default");
_Static_assert(
    offsetof(KernelActionDefinition, reserve_refill_count) >
            offsetof(KernelActionDefinition, pull_strength) &&
        offsetof(KernelActionDefinition, reserve_refill_percent) >
            offsetof(KernelActionDefinition, reserve_refill_count) &&
        KernelEntityTriggerActionType_RefillWeaponReserve == 11,
    "the reserve refill is appended after pull_strength in ABI 101");
_Static_assert(
    offsetof(KernelPropDefinition, importance) >
        offsetof(KernelPropDefinition, population_group_id),
    "the eviction importance is appended to KernelPropDefinition");
_Static_assert(
    offsetof(KernelEntityTemplateDefinition, shelter_capacity) >
            offsetof(KernelEntityTemplateDefinition, knockdown_recovery_ticks) &&
        offsetof(KernelEntityTemplateDefinition, shelter_hides_occupants) >
            offsetof(KernelEntityTemplateDefinition, shelter_capacity),
    "the shelter fields are appended to the entity template in ABI 96");
_Static_assert(
    offsetof(KernelActionDefinition, spawn_lifetime_ticks) >
        offsetof(KernelActionDefinition, damage_stagger),
    "spawn lifetime and repeat are appended to KernelActionDefinition");
_Static_assert(
    offsetof(KernelActionDefinition, impulse_strength_vertical) >
        offsetof(KernelActionDefinition, impulse_lockout_ticks),
    "impulse strength split is appended to KernelActionDefinition");
_Static_assert(
    offsetof(KernelActionTriggerDefinition, impulse_strength_vertical) >
        offsetof(KernelActionTriggerDefinition, impulse_lockout_ticks),
    "impulse strength split is appended to KernelActionTriggerDefinition");
_Static_assert(
    offsetof(KernelActionDefinition, impulse_lockout_ticks) >
        offsetof(KernelActionDefinition, modifier_value),
    "impulse_lockout_ticks is appended to KernelActionDefinition");
_Static_assert(
    offsetof(KernelActionTriggerDefinition, impulse_lockout_ticks) >
        offsetof(KernelActionTriggerDefinition, modifier_value),
    "impulse_lockout_ticks is appended to KernelActionTriggerDefinition");
_Static_assert(
    offsetof(KernelActionDefinition, health_change_amount) >
        offsetof(KernelActionDefinition, spawn_item_quantity),
    "health change amount is appended to action ABI");
_Static_assert(
    offsetof(KernelActionDefinition, condition_type) >
        offsetof(KernelActionDefinition, health_change_amount),
    "action condition is appended to action ABI");
_Static_assert(
    offsetof(KernelActionDefinition, impulse_strength) >
        offsetof(KernelActionDefinition, condition_type),
    "impulse strength is appended to action ABI");
_Static_assert(
    offsetof(KernelActionDefinition, retired_impulse_collision_mask) >
        offsetof(KernelActionDefinition, impulse_strength),
    "the retired impulse collision mask keeps its slot");
_Static_assert(
    offsetof(KernelActionDefinition, impulse_direction) >
        offsetof(KernelActionDefinition, retired_impulse_collision_mask),
    "impulse direction is appended to action ABI");
_Static_assert(
    offsetof(KernelEntityTemplateDefinition, collision_trigger_mask) >
        offsetof(KernelEntityTemplateDefinition, prop),
    "collision trigger mask follows prop definition");
_Static_assert(
    offsetof(KernelEntityTemplateDefinition, force_resistance) >
        offsetof(KernelEntityTemplateDefinition, skeleton),
    "impulse resistance is appended to entity template ABI");
_Static_assert(
    offsetof(KernelEvent, health_delta) >
        offsetof(KernelEvent, presentation_time_us),
    "health delta is appended to event ABI");
_Static_assert(sizeof(KernelActionIntent) == 8u, "KernelActionIntent ABI size");
_Static_assert(sizeof(KernelActionInput) == 8u, "KernelActionInput ABI size");
_Static_assert(
    offsetof(KernelWeaponMechanicsDefinition, reserve_magazines) >
        offsetof(KernelWeaponMechanicsDefinition, magazine_size),
    "weapon mechanics include authored reserve magazine count");
_Static_assert(
    offsetof(KernelWeaponMechanicsDefinition, projectile_template_id) >
        offsetof(KernelWeaponMechanicsDefinition, pellet_spread),
    "weapon mechanics reference projectile templates instead of duplicating mechanics");
_Static_assert(
    offsetof(KernelProjectileTemplateDefinition, mechanics) >
        offsetof(KernelProjectileTemplateDefinition, reserved_weapon_id),
    "projectile templates own projectile mechanics");
_Static_assert(
    offsetof(KernelProjectileMechanicsDefinition, projectile_type) >
        offsetof(KernelProjectileMechanicsDefinition, struct_size),
    "projectile mechanics use projectile_type naming");
_Static_assert(
    offsetof(KernelSkeletonLegDefinition, gait_group) >
        offsetof(KernelSkeletonLegDefinition, foot_bone_index),
    "skeleton leg gait group follows the IK bone chain");
_Static_assert(
    offsetof(KernelSkeletonBindingDefinition, step_threshold_meters) >
        offsetof(KernelSkeletonBindingDefinition, input_deadzone),
    "displacement gait fields follow locomotion input settings");

int main(void) {
    KernelAbiInfo abi_info;
    KernelBuildInfo build_info;
    KernelLANDiscoveryServerConfig lan_discovery_server_config;
    KernelLANDiscoveryQueryConfig lan_discovery_query_config;
    KernelLANDiscoveryResult lan_discovery_result;
    KernelConfig config;
    KernelNetworkStatsConfig network_stats_config;
    KernelLocalPlayerInfo local_player_info;
    KernelPlayerInput input;
    RenderEntityState state;
    KernelBoneLocalTransform bone_transform;
    KernelSkeletonRenderState skeleton_state;
    KernelSkeletonRenderStateResult skeleton_result;
    KernelSkeletonAssetDefinition skeleton_asset;
    KernelSkeletonBindingDefinition skeleton_binding;
    KernelSkeletonLegDefinition skeleton_leg;
    KernelEvent event;
    KernelServerEntityCreateInfo create_info;
    KernelServerEntityState server_state;
    KernelCombatStateDefinition combat_state;
    KernelWeaponMechanicsDefinition weapon_mechanics;
    KernelProjectileMechanicsDefinition projectile_mechanics;
    KernelHomingMechanicsDefinition homing_mechanics;
    KernelHomingState homing_state;
    KernelGameplayCatalogDefinition gameplay_catalog;
    KernelGameplayCatalogLoadResult gameplay_catalog_load_result;
    KernelActorTemplateDefinition actor_template;
    KernelEntityAiDefinition entity_ai;
    KernelEntityTemplateDefinition entity_template;
    KernelProjectileTemplateDefinition projectile_template;
    KernelColliderTemplateDefinition collider_template;
    KernelColliderBindingDefinition collider_binding;
    KernelBenchmarkStats benchmark_stats;
    KernelNetworkStats network_stats;
    KernelDebugRecordFilter debug_filter;
    KernelDebugInfo debug_info;
    KernelColliderShapeQuery collider_query;
    KernelColliderShapeView collider_shape;
    KernelVec4 shape_params;
    KernelAgentVisionConfig agent_vision_config;
    KernelVisionStateQuery vision_query;
    KernelVisionStateView vision_state;

    (void)config;
    (void)network_stats_config;
    (void)build_info;
    (void)lan_discovery_server_config;
    (void)lan_discovery_query_config;
    (void)lan_discovery_result;
    (void)local_player_info;
    (void)input;
    (void)state;
    (void)bone_transform;
    (void)skeleton_state;
    (void)skeleton_result;
    (void)skeleton_asset;
    (void)skeleton_binding;
    (void)skeleton_leg;
    (void)event;
    (void)create_info;
    (void)server_state;
    (void)combat_state;
    (void)weapon_mechanics;
    (void)projectile_mechanics;
    (void)homing_mechanics;
    (void)homing_state;
    (void)gameplay_catalog;
    (void)gameplay_catalog_load_result;
    (void)actor_template;
    (void)entity_ai;
    (void)entity_template;
    (void)projectile_template;
    (void)collider_template;
    (void)collider_binding;
    (void)benchmark_stats;
    (void)network_stats;
    (void)debug_filter;
    (void)debug_info;
    (void)collider_query;
    (void)collider_shape;
    (void)shape_params;
    (void)agent_vision_config;
    (void)vision_query;
    (void)vision_state;

    require(KernelEventVec3Source_SubjectDirection == 3);
    require(sizeof(KernelAreaEffectMechanicsDefinition) >
           offsetof(KernelAreaEffectMechanicsDefinition, hit_instigator));
    require(KERNEL_HIT_ZONE_UNSCALED == 100u);
    require(KERNEL_COLLISION_LAYER_LIMB == (1u << 3));
    require((KERNEL_COLLISION_MASK_DAMAGEABLE & KERNEL_COLLISION_LAYER_LIMB) == 0u);
    require(KERNEL_MOVEMENT_LAYER_LIMB == (1u << 4));
    require((KERNEL_MOVEMENT_MASK_DEFAULT & KERNEL_MOVEMENT_LAYER_LIMB) == 0u);
    require(KERNEL_MOVEMENT_LAYER_PLAYER_BARRIER == (1u << 5));
    require(sizeof(KernelPlayerBarrierBox) == 7u * sizeof(float));
    require(KERNEL_MAX_PLAYER_BARRIERS_PER_SLOT > 0u);
    require(sizeof(KernelSkeletonColliderDefinition) > 0u);
    require(KERNEL_MAX_SKELETON_COLLIDERS > 0u);
    require(KernelColliderPurpose_Limb == (1u << 5));
    require(sizeof(KernelStatusEffectView) == 32u);
    require(KERNEL_CAPABILITY_SKELETON_BIND_POSE != 0u);
    require(sizeof(KernelBoneLocalTransform) > 0u);
    require(sizeof(KernelSkeletonRenderState) > 0u);
    require(sizeof(KernelSkeletonRenderStateResult) > 0u);
    require(sizeof(KernelSkeletonAssetDefinition) > 0u);
    require(sizeof(KernelSkeletonBindingDefinition) > 0u);
    require(sizeof(KernelSkeletonLegDefinition) > 0u);
    require(KERNEL_GAMEPLAY_CATALOG_LOAD_STATUS_FAILED == 0u);
    require(KERNEL_GAMEPLAY_CATALOG_LOAD_STATUS_SUCCESS == 1u);
    require(KERNEL_GAMEPLAY_CATALOG_LOAD_ERROR_UNKNOWN_FIELD == 4u);
    require(KERNEL_MAX_WEAPON_SLOTS == 8u);
    require(KERNEL_MAX_VISIBLE_HOSTILES == 16u);
    require(KERNEL_MAX_VISIBLE_ALLIES == 16u);
    require(KERNEL_LAN_DISCOVERY_DEFAULT_PORT == 47777u);
    require(sizeof(KernelAbiInfo) > 0u);
    require(sizeof(KernelBuildInfo) > 0u);
    require(sizeof(KernelLANDiscoveryServerConfig) > 0u);
    require(sizeof(KernelLANDiscoveryQueryConfig) > 0u);
    require(sizeof(KernelLANDiscoveryResult) > 0u);
    require(sizeof(KernelLocalPlayerInfo) > 0u);
    require(sizeof(KernelConfig) > 0u);
    require(sizeof(KernelPlayerInput) > 0u);
    require(sizeof(RenderEntityState) > 0u);
    require(sizeof(KernelEvent) > 0u);
    require(sizeof(KernelServerEntityCreateInfo) > 0u);
    require(sizeof(KernelServerEntityState) > 0u);
    require(sizeof(KernelCombatStateDefinition) > 0u);
    require(sizeof(KernelWeaponMechanicsDefinition) > 0u);
    require(sizeof(KernelProjectileMechanicsDefinition) > 0u);
    require(sizeof(KernelHomingMechanicsDefinition) > 0u);
    require(sizeof(KernelHomingState) > 0u);
    require(sizeof(KernelGameplayCatalogDefinition) > 0u);
    require(sizeof(KernelGameplayCatalogLoadResult) > 0u);
    require(sizeof(KernelActorTemplateDefinition) > 0u);
    require(sizeof(KernelEntityAiDefinition) > 0u);
    require(sizeof(KernelEntityTemplateDefinition) > 0u);
    require(sizeof(KernelAreaEffectMechanicsDefinition) > 0u);
    require(sizeof(KernelBeamMechanicsDefinition) > 0u);
    require(sizeof(KernelProjectileTemplateDefinition) > 0u);
    require(sizeof(KernelColliderTemplateDefinition) > 0u);
    require(sizeof(KernelColliderBindingDefinition) > 0u);
    require(sizeof(KernelBenchmarkStats) > 0u);
    require(sizeof(KernelNetworkStats) > 0u);
    require(sizeof(KernelDebugRecordFilter) > 0u);
    require(sizeof(KernelDebugInfo) > 0u);
    require(sizeof(KernelColliderShapeQuery) > 0u);
    require(sizeof(KernelColliderShapeView) > 0u);
    require(sizeof(KernelVec4) == 16u);
    require(sizeof(KernelAgentVisionConfig) > 0u);
    require(sizeof(KernelVisionStateQuery) > 0u);
    require(sizeof(KernelVisionStateView) > 0u);
    require(KERNEL_MAX_VISIBLE_NEUTRALS == 16u);
    require(KernelActorType_Player == 1);
    require(KernelActorType_Agent == 2);
    require(KernelEntityType_Actor == 1);
    require(KernelEntityType_Projectile == 3);
    require(KernelEntityType_Director == 5);
    require(KernelAiControllerType_Sentry == 1);
    require(KernelAiControllerType_Chaser == 3);
    require((KERNEL_ENTITY_COMPONENT_SERVER_ONLY &
            KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME) == 0u);
    require(KernelProjectileCollisionQueryMode_Auto == 0);
    require(KernelProjectileCollisionQueryMode_Overlap == 1);
    require(KernelProjectileCollisionQueryMode_Sweep == 2);
    require(KernelProjectileCollisionQueryMode_Ray == 3);
    require(offsetof(KernelProjectileMechanicsDefinition, collision_query_mode) >
           offsetof(KernelProjectileMechanicsDefinition,
                    expired_trigger));
    require(offsetof(KernelProjectileMechanicsDefinition, lifetime_ticks) >
           offsetof(KernelProjectileMechanicsDefinition, speed));
    require(offsetof(KernelHomingMechanicsDefinition, max_turn_degrees_per_tick) >
           offsetof(KernelHomingMechanicsDefinition, lock_cone_degrees));
    require(offsetof(KernelBeamMechanicsDefinition, damage_per_tick) >
           offsetof(KernelBeamMechanicsDefinition, radius));
    require(offsetof(KernelAgentVisionConfig, max_visible_neutrals) >
           offsetof(KernelAgentVisionConfig, max_visible_allies));
    require(offsetof(KernelVisionStateView, visible_neutrals) >
           offsetof(KernelVisionStateView, visible_ally_count));
    require(sizeof(&Kernel_ServerSetEntityHealth) > 0u);
    require(KernelAgentCamp_PlayerSide == 1);
    require(KernelAgentRelation_Hostile == 2);
    require(KernelColliderShapeType_Cone == 4);
    require(KernelColliderPurpose_Vision == (1u << 3));
    require((KERNEL_CAPABILITY_CLIENT_MODE & KERNEL_CAPABILITY_RENDER_STATES) == 0u);
    require((KERNEL_CAPABILITY_LAG_COMPENSATED_PROJECTILE &
            KERNEL_CAPABILITY_EVENT_PRESENTATION_TIME) == 0u);
    require((KERNEL_CAPABILITY_RENDER_STATES_AT_TIME &
            KERNEL_CAPABILITY_RENDER_STATES) == 0u);
    require((KERNEL_CAPABILITY_SERVER_MECHANICS_CONFIG &
            KERNEL_CAPABILITY_SERVER_ENTITY_CREATE) == 0u);
    require((KERNEL_CAPABILITY_WEAPON_METADATA_QUERY &
            KERNEL_CAPABILITY_SERVER_MECHANICS_CONFIG) == 0u);
    require((KERNEL_CAPABILITY_VISION_STATE_QUERY &
            KERNEL_CAPABILITY_COLLIDER_SHAPE_QUERY) == 0u);
    require((KERNEL_CAPABILITY_PROJECTILE_RESPONSE_MASKS &
            KERNEL_CAPABILITY_HOMING_PROJECTILES) == 0u);
    require((KERNEL_CAPABILITY_LAN_DISCOVERY &
            KERNEL_CAPABILITY_HOMING_PROJECTILES) == 0u);
    require((KERNEL_COLLISION_LAYER_PLAYER_SIDE & KERNEL_COLLISION_LAYER_HOSTILE_SIDE) == 0u);
    require((KERNEL_COLLISION_MASK_DAMAGEABLE & KERNEL_COLLISION_LAYER_PLAYER_SIDE) != 0u);
    require((KERNEL_COLLISION_MASK_DAMAGEABLE & KERNEL_COLLISION_LAYER_HOSTILE_SIDE) != 0u);
    require((KERNEL_COLLISION_MASK_DAMAGEABLE & KERNEL_COLLISION_LAYER_NEUTRAL) != 0u);
    require((KERNEL_VISUAL_FLAG_MOVING & KERNEL_VISUAL_FLAG_RELOADING) == 0u);
    require((KERNEL_VISUAL_FLAG_MOVING & KERNEL_VISUAL_FLAG_DEAD) == 0u);
    require((InputButton_Dodge & InputButton_Parry) == 0u);
    require(sizeof(abi_info.abi_version) == sizeof(uint32_t));
    require(offsetof(KernelPlayerInput, client_action_time_us) > offsetof(KernelPlayerInput, input_seq));
    require(offsetof(KernelPlayerInput, action_intent) > offsetof(KernelPlayerInput, selected_weapon));
    require(offsetof(KernelPlayerInput, action_input) > offsetof(KernelPlayerInput, action_intent));
    require(offsetof(RenderEntityState, entity_id) == 0u);
    require(offsetof(RenderEntityState, hp) > offsetof(RenderEntityState, velocity));
    require(offsetof(RenderEntityState, max_hp) > offsetof(RenderEntityState, hp));
    require(offsetof(RenderEntityState, status) >
           offsetof(RenderEntityState, action_instance_id));
    require(offsetof(RenderEntityState, template_id) >
           offsetof(RenderEntityState, status));
    require(offsetof(RenderEntityState, collider_template_id) >
           offsetof(RenderEntityState, template_id));
    require(sizeof(RenderEntityState) == 168u);
    require(offsetof(KernelCombatStateDefinition, collider_template_id) >
           offsetof(KernelCombatStateDefinition, active_weapon_slot));
    require(offsetof(KernelServerEntityCreateInfo, entity_template_id) >
           offsetof(KernelServerEntityCreateInfo, actor_template_id));
    require(offsetof(KernelEntityTemplateDefinition, ai) >
           offsetof(KernelEntityTemplateDefinition, vision));
    require(offsetof(KernelEntityTemplateDefinition, activated_trigger) >
           offsetof(KernelEntityTemplateDefinition, movement));
    require(offsetof(KernelEntityTemplateDefinition, collision_trigger) >
           offsetof(KernelEntityTemplateDefinition, activated_trigger));
    require(offsetof(KernelEntityTemplateDefinition, health_depleted_trigger) >
           offsetof(KernelEntityTemplateDefinition, collision_trigger));
    require(offsetof(KernelEntityTemplateDefinition, destroy_entity_trigger) >
           offsetof(KernelEntityTemplateDefinition, health_depleted_trigger));
    require(RenderEntityStatus_Active == 0u);
    require((KERNEL_VISUAL_FLAG_HP_UNKNOWN & KERNEL_VISUAL_FLAG_DEAD) == 0u);
    require(sizeof(KernelEntityLifecycleEvent) > 0u);
    require(offsetof(KernelEvent, event_time_us) > offsetof(KernelEvent, code));
    require(offsetof(KernelEvent, presentation_time_us) > offsetof(KernelEvent, event_time_us));
    require(sizeof(state.entity_id) == sizeof(uint64_t));
    require(sizeof(build_info.module_name) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.module_file_name) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.module_version) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.git_commit) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.build_timestamp) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.build_platform) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.build_config) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(build_info.compiler_info) == KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(lan_discovery_server_config.server_name) ==
           KERNEL_LAN_DISCOVERY_TEXT_SIZE);
    require(sizeof(lan_discovery_result.server_name) == KERNEL_LAN_DISCOVERY_TEXT_SIZE);
    require(sizeof(lan_discovery_result.server_endpoint_ip) ==
           KERNEL_LAN_DISCOVERY_TEXT_SIZE);
    require(sizeof(lan_discovery_result.module_version) ==
           KERNEL_BUILD_INFO_TEXT_SIZE);
    require(sizeof(lan_discovery_result.git_commit) == KERNEL_BUILD_INFO_TEXT_SIZE);

    return 0;
}
