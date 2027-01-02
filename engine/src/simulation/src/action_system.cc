#include "simulation/public/simulation.h"

#include <algorithm>
#include <unordered_set>

#include <glm/geometric.hpp>

namespace network_example {
namespace {

glm::vec3 normalized_aim(const KernelPlayerInput& input) {
    const glm::vec3 aim{input.aim_dir.x, input.aim_dir.y, input.aim_dir.z};
    return glm::length(aim) > 0.0001f
               ? glm::normalize(aim)
               : glm::vec3{1.0f, 0.0f, 0.0f};
}

entt::entity input_entity(const World& world, const QueuedInput& input) {
    if (input.controlled_net_id != 0u) {
        return world.find_entity(input.controlled_net_id).value_or(entt::null);
    }
    const auto view = world.registry().view<const NetworkIdentity, const PlayerTag>();
    for (const entt::entity entity : view) {
        if (view.get<const NetworkIdentity>(entity).owner_peer == input.owner_peer) {
            return entity;
        }
    }
    return entt::null;
}

const WeaponMechanicsDefinition* weapon_definition(
    const World& world,
    entt::entity entity,
    std::uint8_t weapon_id) {
    if (!world.registry().all_of<WeaponTuning>(entity)) {
        return nullptr;
    }
    const WeaponTuning& tuning = world.registry().get<WeaponTuning>(entity);
    const std::size_t index = static_cast<std::size_t>(weapon_id);
    return tuning.configured[index] ? &tuning.definitions[index] : nullptr;
}

std::uint32_t template_for_binding(
    const WeaponMechanicsDefinition& weapon,
    std::uint16_t binding_id) {
    if (binding_id == KernelActionBinding_PrimaryFire) {
        return weapon.fire_action_template_id;
    }
    if (binding_id == KernelActionBinding_Reload) {
        return weapon.reload_action_template_id;
    }
    return 0u;
}

void push_outcome(
    const World& world,
    entt::entity entity,
    const ActionRuntimeState& action,
    std::uint32_t current_tick,
    ActionOutcomeType type,
    KernelLocalActionResultReason reason,
    std::vector<ActionOutcome>* outcomes) {
    if (outcomes == nullptr ||
        !world.registry().all_of<NetworkIdentity>(entity)) {
        return;
    }
    const NetworkIdentity& identity =
        world.registry().get<NetworkIdentity>(entity);
    outcomes->push_back(ActionOutcome{
        identity.net_id,
        identity.owner_peer,
        action.action_template_id,
        action.action_instance_id,
        action.binding_id,
        static_cast<std::uint16_t>(
            std::min<std::uint32_t>(UINT16_MAX, action.commit_count)),
        current_tick,
        type,
        reason,
    });
}

void push_rejection(
    const World& world,
    entt::entity entity,
    const ActionIntentState& intent,
    std::uint32_t action_template_id,
    std::uint32_t current_tick,
    KernelLocalActionResultReason reason,
    std::vector<ActionOutcome>* outcomes) {
    ActionRuntimeState rejected{};
    rejected.action_template_id = action_template_id;
    rejected.action_instance_id = intent.action_instance_id;
    rejected.binding_id = intent.binding_id;
    push_outcome(
        world,
        entity,
        rejected,
        current_tick,
        ActionOutcomeType::Rejected,
        reason,
        outcomes);
}

void update_visual_flags(World& world, entt::entity entity) {
    const ActionInputState& input =
        world.registry().get_or_emplace<ActionInputState>(entity);
    ReplicationState& replication =
        world.registry().get_or_emplace<ReplicationState>(entity);
    replication.visual_flags &= ~(kVisualFlagAiming | kVisualFlagFiring);
    if ((input.buttons & InputButton_Aim) != 0u) {
        replication.visual_flags |= kVisualFlagAiming;
    }
}

void reset_action(ActionRuntimeState& action) {
    const std::uint32_t high_water = action.next_generated_instance_id;
    const std::uint32_t last_advanced_tick = action.last_advanced_tick;
    action = ActionRuntimeState{};
    action.next_generated_instance_id = high_water;
    action.last_advanced_tick = last_advanced_tick;
}

// What an action holds on the weapon beyond its own runtime state: the reload
// latch and a live beam or cast effect. Every way an action ends lets go of it.
void release_action_resources(
    World& world,
    entt::entity entity,
    const ActionRuntimeState& action) {
    if (world.registry().all_of<WeaponState>(entity)) {
        WeaponState& weapon = world.registry().get<WeaponState>(entity);
        if (action.binding_id == KernelActionBinding_Reload) {
            weapon.is_reloading = false;
        }
        if (weapon.active_effect_net_id != 0u) {
            world.destroy(weapon.active_effect_net_id);
            weapon.active_effect_net_id = 0u;
        }
    }
}

void enter_recovery(
    World& world,
    entt::entity entity,
    ActionRuntimeState& action,
    const RuntimeActionTemplate& action_template,
    std::uint32_t current_tick) {
    release_action_resources(world, entity, action);
    action.recovery_end_tick = current_tick + action_template.recovery_ticks;
    if (action_template.recovery_ticks == 0u) {
        reset_action(action);
    } else {
        action.phase = KernelActionPhase_Recovery;
        action.cancel_after_first_commit = false;
    }
}

void settle_recovery(ActionRuntimeState& action, std::uint32_t current_tick) {
    if (action.phase == KernelActionPhase_Recovery &&
        current_tick >= action.recovery_end_tick) {
        reset_action(action);
    }
}

// The weapon in hand follows the input's selection (K8), when nothing is
// being done with the one in hand. The one put away starts its holstered
// reload; the one taken out, if it has been away for its reload time and has
// room and a reserve, comes out reloaded (take_out_weapon) -- computed from
// ticks alone, so a client can work it out.
void hold_selected_weapon(
    World& world,
    entt::entity entity,
    std::uint8_t selected_weapon,
    std::uint32_t current_tick) {
    WeaponState& weapon = world.registry().get<WeaponState>(entity);
    const std::size_t slot = find_weapon_slot(weapon, selected_weapon);
    if (slot >= weapon.weapon_slot_count || slot == weapon.active_weapon_slot) {
        return;
    }
    if (const ActionRuntimeState* action =
            world.registry().try_get<ActionRuntimeState>(entity);
        action != nullptr && (action->phase == KernelActionPhase_Windup ||
                              action->phase == KernelActionPhase_Active)) {
        return;
    }
    const std::size_t previous = weapon.active_weapon_slot;
    if (previous < weapon.weapon_slot_count && previous < kWeaponSlotCount) {
        weapon.holstered[previous] = true;
        weapon.holstered_tick[previous] =
            current_tick - weapon.holstered_elapsed[previous];
    }
    take_out_weapon(world, entity, slot, current_tick);
}

bool admit_action(
    World& world,
    entt::entity entity,
    const ActionInputState& input,
    std::uint32_t current_tick,
    std::vector<ActionOutcome>* outcomes) {
    const ActionIntentState& intent = input.intent;
    if (intent.action_instance_id == 0u) {
        return false;
    }
    ActionRuntimeState& action =
        world.registry().get_or_emplace<ActionRuntimeState>(entity);
    settle_recovery(action, current_tick);
    const WeaponMechanicsDefinition* weapon_definition_value =
        weapon_definition(world, entity, input.selected_weapon);
    const std::uint32_t action_template_id =
        weapon_definition_value == nullptr
            ? 0u
            : template_for_binding(*weapon_definition_value, intent.binding_id);
    if (intent.flags != 0u || intent.reserved != 0u ||
        (intent.binding_id != KernelActionBinding_PrimaryFire &&
         intent.binding_id != KernelActionBinding_Reload)) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_InvalidActionId,
            outcomes);
        return false;
    }
    if (intent.action_instance_id <= action.next_generated_instance_id - 1u) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_InvalidActionId,
            outcomes);
        return false;
    }
    if (const KernelLocalActionResultReason blocked =
            action_block_reason(world, entity, current_tick);
        blocked != KernelLocalActionResultReason_None) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            blocked,
            outcomes);
        return false;
    }
    if (action.phase != KernelActionPhase_None) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_Busy,
            outcomes);
        return false;
    }
    if (weapon_definition_value == nullptr || action_template_id == 0u) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_MissingTemplate,
            outcomes);
        return false;
    }
    const RuntimeActionTemplate* action_template =
        world.find_action_template(action_template_id);
    if (action_template == nullptr ||
        !world.registry().all_of<WeaponState>(entity)) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_MissingTemplate,
            outcomes);
        return false;
    }
    if (world.registry().all_of<Health>(entity) &&
        world.registry().get<Health>(entity).hp == 0u) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_Dead,
            outcomes);
        return false;
    }
    WeaponState& weapon = world.registry().get<WeaponState>(entity);
    const std::size_t weapon_slot =
        find_weapon_slot(weapon, input.selected_weapon);
    if (weapon_slot >= weapon.weapon_slot_count) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_MissingTemplate,
            outcomes);
        return false;
    }
    if (intent.binding_id == KernelActionBinding_PrimaryFire) {
        if (weapon.is_reloading) {
            push_rejection(
                world,
                entity,
                intent,
                action_template_id,
                current_tick,
                KernelLocalActionResultReason_Reloading,
                outcomes);
            return false;
        }
        if (weapon.ammo[weapon_slot] < action_template->ammo_cost_per_commit) {
            push_rejection(
                world,
                entity,
                intent,
                action_template_id,
                current_tick,
                KernelLocalActionResultReason_NoAmmo,
                outcomes);
            return false;
        }
        if (projected_primary_commit_is_blocked(
                current_tick,
                action_template->commit_offset_ticks,
                weapon.next_primary_commit_tick[weapon_slot])) {
            push_rejection(
                world,
                entity,
                intent,
                action_template_id,
                current_tick,
                KernelLocalActionResultReason_Cooldown,
                outcomes);
            return false;
        }
    } else if (
        weapon.ammo[weapon_slot] >= weapon_definition_value->magazine_size ||
        weapon.reserve_magazines[weapon_slot] == 0u) {
        push_rejection(
            world,
            entity,
            intent,
            action_template_id,
            current_tick,
            KernelLocalActionResultReason_EffectFailed,
            outcomes);
        return false;
    }

    action.next_generated_instance_id = intent.action_instance_id + 1u;
    if (action.next_generated_instance_id == 0u) {
        action.next_generated_instance_id = intent.action_instance_id;
    }
    action.action_template_id = action_template_id;
    action.action_instance_id = intent.action_instance_id;
    action.binding_id = intent.binding_id;
    action.source_weapon_id = input.selected_weapon;
    action.start_tick = current_tick;
    action.next_commit_tick = current_tick + action_template->commit_offset_ticks;
    action.last_commit_tick = 0u;
    action.recovery_end_tick = 0u;
    action.commit_count = 0u;
    action.cancel_after_first_commit = false;
    action.phase = action_template->commit_offset_ticks == 0u
                       ? KernelActionPhase_Active
                       : KernelActionPhase_Windup;
    if (intent.binding_id == KernelActionBinding_Reload) {
        weapon.is_reloading = true;
    }
    push_outcome(
        world,
        entity,
        action,
        current_tick,
        ActionOutcomeType::Admitted,
        KernelLocalActionResultReason_None,
        outcomes);
    return true;
}

void advance_action(
    World& world,
    entt::entity entity,
    std::uint32_t current_tick,
    std::vector<ActionCommit>* commits,
    std::vector<ActionOutcome>* outcomes) {
    ActionRuntimeState& action =
        world.registry().get_or_emplace<ActionRuntimeState>(entity);
    if (action.last_advanced_tick == current_tick) {
        update_visual_flags(world, entity);
        return;
    }
    settle_recovery(action, current_tick);
    action.last_advanced_tick = current_tick;
    if (action.phase == KernelActionPhase_None) {
        update_visual_flags(world, entity);
        return;
    }
    const RuntimeActionTemplate* action_template =
        world.find_action_template(action.action_template_id);
    if (action_template == nullptr ||
        !world.registry().all_of<WeaponState, NetworkIdentity>(entity)) {
        push_outcome(
            world,
            entity,
            action,
            current_tick,
            ActionOutcomeType::Corrected,
            KernelLocalActionResultReason_MissingTemplate,
            outcomes);
        reset_action(action);
        update_visual_flags(world, entity);
        return;
    }
    if (action.phase == KernelActionPhase_Recovery) {
        update_visual_flags(world, entity);
        return;
    }

    const ActionInputState& input =
        world.registry().get_or_emplace<ActionInputState>(entity);
    WeaponState& weapon = world.registry().get<WeaponState>(entity);
    const bool dead = world.registry().all_of<Health>(entity) &&
                      world.registry().get<Health>(entity).hp == 0u;
    const bool matching_control =
        input.continuous.action_instance_id == action.action_instance_id;
    const bool released = matching_control && input.continuous.held == 0u;
    const bool weapon_changed = input.selected_weapon != action.source_weapon_id;
    const bool charge =
        action_template->trigger_mode == KernelActionTriggerMode_Charge;
    const bool timed_out =
        (action_template->trigger_mode == KernelActionTriggerMode_Hold || charge) &&
        action_template->hold_input_timeout_ticks != 0u &&
        current_tick - input.last_input_tick >=
            action_template->hold_input_timeout_ticks;
    // A charge (D21) casts on release, and only once charged. Anything that
    // ends it first -- death, a weapon change, silence, an early release --
    // cancels it outright: nothing has been spent, so there is nothing for
    // the cancel flags to decide.
    if (charge && action.commit_count == 0u) {
        KernelLocalActionResultReason stop = KernelLocalActionResultReason_None;
        if (dead) {
            stop = KernelLocalActionResultReason_Dead;
        } else if (weapon_changed) {
            stop = KernelLocalActionResultReason_WeaponChanged;
        } else if (timed_out) {
            stop = KernelLocalActionResultReason_TimedOut;
        } else if (released && current_tick < action.next_commit_tick) {
            stop = KernelLocalActionResultReason_Cancelled;
        }
        if (stop != KernelLocalActionResultReason_None) {
            push_outcome(
                world,
                entity,
                action,
                current_tick,
                ActionOutcomeType::Corrected,
                stop,
                outcomes);
            release_action_resources(world, entity, action);
            reset_action(action);
            update_visual_flags(world, entity);
            return;
        }
        if (!released) {
            action.phase = KernelActionPhase_Windup;
            update_visual_flags(world, entity);
            return;
        }
        // Released, charged: cast now.
    }
    KernelLocalActionResultReason cancel_reason =
        KernelLocalActionResultReason_None;
    if (dead &&
        (action_template->flags & KernelActionTemplateFlag_CancelOnDeath) != 0u) {
        cancel_reason = KernelLocalActionResultReason_Dead;
    } else if (
        weapon_changed &&
        (action_template->flags &
         KernelActionTemplateFlag_CancelOnWeaponChange) != 0u) {
        cancel_reason = KernelLocalActionResultReason_WeaponChanged;
    } else if (
        released && !charge &&
        (action_template->flags & KernelActionTemplateFlag_CancelOnRelease) != 0u) {
        cancel_reason = KernelLocalActionResultReason_Cancelled;
    } else if (timed_out) {
        cancel_reason = KernelLocalActionResultReason_TimedOut;
    }
    if (cancel_reason != KernelLocalActionResultReason_None &&
        (action.commit_count > 0u ||
         (action_template->flags &
          KernelActionTemplateFlag_CancelBeforeFirstCommit) != 0u)) {
        push_outcome(
            world,
            entity,
            action,
            current_tick,
            ActionOutcomeType::Corrected,
            cancel_reason,
            outcomes);
        enter_recovery(world, entity, action, *action_template, current_tick);
        update_visual_flags(world, entity);
        return;
    }
    if (cancel_reason != KernelLocalActionResultReason_None) {
        action.cancel_after_first_commit = true;
    }
    if (current_tick < action.next_commit_tick) {
        action.phase = KernelActionPhase_Windup;
        update_visual_flags(world, entity);
        return;
    }

    const std::size_t weapon_slot =
        find_weapon_slot(weapon, action.source_weapon_id);
    if (weapon_slot >= weapon.weapon_slot_count ||
        (action.binding_id == KernelActionBinding_PrimaryFire &&
         weapon.ammo[weapon_slot] < action_template->ammo_cost_per_commit)) {
        push_outcome(
            world,
            entity,
            action,
            current_tick,
            ActionOutcomeType::Corrected,
            KernelLocalActionResultReason_EffectFailed,
            outcomes);
        enter_recovery(world, entity, action, *action_template, current_tick);
        update_visual_flags(world, entity);
        return;
    }

    action.phase = KernelActionPhase_Active;
    action.last_commit_tick = current_tick;
    ++action.commit_count;
    action.next_commit_tick = current_tick + action_template->commit_interval_ticks;
    const bool completes_action =
        (action_template->max_commit_count != 0u &&
         action.commit_count >= action_template->max_commit_count) ||
        action.cancel_after_first_commit;
    const NetworkIdentity& identity =
        world.registry().get<NetworkIdentity>(entity);
    commits->push_back(ActionCommit{
        identity.net_id,
        identity.owner_peer,
        action.source_weapon_id,
        action.binding_id,
        action.action_template_id,
        action.action_instance_id,
        static_cast<std::uint16_t>(
            std::min<std::uint32_t>(UINT16_MAX, action.commit_count)),
        current_tick,
        completes_action,
        input.aim_direction,
    });
    if (completes_action) {
        enter_recovery(world, entity, action, *action_template, current_tick);
    }
    update_visual_flags(world, entity);
}

// Runs before any input is read, over every staggered actor rather than only
// the ones that sent input this tick: an interrupt must not wait for the
// victim's next packet. It skips recovery on purpose -- the stagger itself is
// the lockout, and a recovery on top would hold the actor for both.
void interrupt_staggered_actions(
    World& world,
    std::uint32_t current_tick,
    std::vector<ActionOutcome>* outcomes) {
    const auto view = world.registry().view<StaggerState>();
    for (const entt::entity entity : view) {
        StaggerState& stagger = view.get<StaggerState>(entity);
        ReplicationState& replication =
            world.registry().get_or_emplace<ReplicationState>(entity);
        if (current_tick < stagger.until_tick) {
            replication.visual_flags |= kVisualFlagStaggered;
        } else {
            replication.visual_flags &= ~kVisualFlagStaggered;
        }
        if (stagger.interrupted_trigger_count == stagger.trigger_count) {
            continue;
        }
        stagger.interrupted_trigger_count = stagger.trigger_count;
        ActionRuntimeState* action =
            world.registry().try_get<ActionRuntimeState>(entity);
        if (action == nullptr ||
            (action->phase != KernelActionPhase_Windup &&
             action->phase != KernelActionPhase_Active)) {
            continue;
        }
        push_outcome(
            world,
            entity,
            *action,
            current_tick,
            ActionOutcomeType::Corrected,
            KernelLocalActionResultReason_Staggered,
            outcomes);
        release_action_resources(world, entity, *action);
        reset_action(*action);
        update_visual_flags(world, entity);
    }
}

// An action in progress when its actor went into a building ends there:
// action_block_reason stops a new one starting, and this ends the one that had.
void interrupt_sheltered_actions(
    World& world,
    std::uint32_t current_tick,
    std::vector<ActionOutcome>* outcomes) {
    const auto view = world.registry().view<Sheltered, ActionRuntimeState>();
    for (const entt::entity entity : view) {
        ActionRuntimeState& action = view.get<ActionRuntimeState>(entity);
        if (action.phase != KernelActionPhase_Windup &&
            action.phase != KernelActionPhase_Active) {
            continue;
        }
        push_outcome(
            world,
            entity,
            action,
            current_tick,
            ActionOutcomeType::Corrected,
            KernelLocalActionResultReason_Sheltered,
            outcomes);
        release_action_resources(world, entity, action);
        reset_action(action);
        update_visual_flags(world, entity);
    }
}

// A status that blocks actions, a slip, or being thrown by a mount, ends the one in progress, every
// tick it stands -- the admission check refuses new ones, so after the first tick
// there is nothing left to end. Like a stagger, and unlike an item taking the
// hands, it skips the recovery: being held is the lock, and a recovery on top
// would hold the actor for both.
void interrupt_status_blocked_actions(
    World& world,
    std::uint32_t current_tick,
    std::vector<ActionOutcome>* outcomes) {
    const auto view = world.registry().view<ActionRuntimeState>();
    const auto thrown_down = [&](entt::entity entity) {
        const ImpulseLockout* lockout = world.registry().try_get<ImpulseLockout>(entity);
        return lockout != nullptr && lockout->from_mount && current_tick < lockout->until_tick;
    };
    for (const entt::entity entity : view) {
        ActionRuntimeState& action = view.get<ActionRuntimeState>(entity);
        if ((action.phase != KernelActionPhase_Windup &&
             action.phase != KernelActionPhase_Active) ||
            (!status_blocks_actions(world, entity) && !is_slipping(world, entity) &&
             !thrown_down(entity))) {
            continue;
        }
        push_outcome(
            world,
            entity,
            action,
            current_tick,
            ActionOutcomeType::Corrected,
            KernelLocalActionResultReason_StatusBlocked,
            outcomes);
        release_action_resources(world, entity, action);
        reset_action(action);
        update_visual_flags(world, entity);
    }
}

// An item request that took the hands (PendingActionInterrupt) ends the
// weapon action under way. One that has committed -- a beam that has been
// firing -- goes into its recovery as any ending does; a charge not yet cast
// simply ends, with nothing spent.
void interrupt_actions_for_items(
    World& world,
    std::uint32_t current_tick,
    std::vector<ActionOutcome>* outcomes) {
    std::vector<entt::entity> pending;
    for (const entt::entity entity : world.registry().view<PendingActionInterrupt>()) {
        pending.push_back(entity);
    }
    for (const entt::entity entity : pending) {
        const auto reason = static_cast<KernelLocalActionResultReason>(
            world.registry().get<PendingActionInterrupt>(entity).reason);
        world.registry().remove<PendingActionInterrupt>(entity);
        ActionRuntimeState* action =
            world.registry().try_get<ActionRuntimeState>(entity);
        if (action == nullptr ||
            (action->phase != KernelActionPhase_Windup &&
             action->phase != KernelActionPhase_Active)) {
            continue;
        }
        push_outcome(
            world,
            entity,
            *action,
            current_tick,
            ActionOutcomeType::Corrected,
            reason,
            outcomes);
        const RuntimeActionTemplate* action_template =
            world.find_action_template(action->action_template_id);
        if (action->commit_count > 0u && action_template != nullptr) {
            enter_recovery(world, entity, *action, *action_template, current_tick);
        } else {
            release_action_resources(world, entity, *action);
            reset_action(*action);
        }
        update_visual_flags(world, entity);
    }
}

}  // namespace

void take_out_weapon(
    World& world,
    entt::entity entity,
    std::size_t slot,
    std::uint32_t current_tick) {
    WeaponState& weapon = world.registry().get<WeaponState>(entity);
    weapon.active_weapon_slot = static_cast<std::uint8_t>(slot);
    if (!weapon.holstered[slot]) {
        return;
    }
    weapon.holstered[slot] = false;
    weapon.holstered_elapsed[slot] = 0u;
    const WeaponMechanicsDefinition* definition =
        weapon_definition(
            world, entity, static_cast<std::uint8_t>(weapon.weapon_ids[slot]));
    const RuntimeActionTemplate* reload = definition == nullptr
        ? nullptr
        : world.find_action_template(definition->reload_action_template_id);
    if (reload == nullptr ||
        weapon.ammo[slot] >= definition->magazine_size ||
        weapon.reserve_magazines[slot] == 0u) {
        return;
    }
    const std::uint32_t waited = current_tick - weapon.holstered_tick[slot];
    if (waited < reload->commit_offset_ticks) {
        // Too soon: the wait goes on from here once it is put back, unless it
        // is fired or reloaded in hand first.
        weapon.holstered_elapsed[slot] = waited;
        return;
    }
    weapon.ammo[slot] = definition->magazine_size;
    --weapon.reserve_magazines[slot];
}

std::vector<ActionCommit> simulate_actions(
    World& world,
    const std::vector<QueuedInput>& inputs,
    std::uint32_t current_tick,
    std::vector<ActionOutcome>* outcomes) {
    std::vector<ActionCommit> commits;
    interrupt_staggered_actions(world, current_tick, outcomes);
    interrupt_status_blocked_actions(world, current_tick, outcomes);
    interrupt_sheltered_actions(world, current_tick, outcomes);
    interrupt_actions_for_items(world, current_tick, outcomes);
    std::unordered_set<entt::entity> touched;
    for (const QueuedInput& queued_input : inputs) {
        const entt::entity entity = input_entity(world, queued_input);
        if (entity == entt::null ||
            !world.registry().all_of<WeaponState>(entity)) {
            continue;
        }
        ActionInputState& input =
            world.registry().get_or_emplace<ActionInputState>(entity);
        input.buttons = queued_input.input.buttons;
        input.intent = ActionIntentState{
            queued_input.input.action_intent.action_instance_id,
            queued_input.input.action_intent.binding_id,
            queued_input.input.action_intent.flags,
            queued_input.input.action_intent.reserved,
        };
        input.selected_weapon = queued_input.input.selected_weapon;
        input.aim_direction = normalized_aim(queued_input.input);
        hold_selected_weapon(world, entity, input.selected_weapon, current_tick);
        ActionRuntimeState& action =
            world.registry().get_or_emplace<ActionRuntimeState>(entity);
        if (queued_input.input.action_input.action_instance_id != 0u &&
            queued_input.input.action_input.flags == 0u &&
            queued_input.input.action_input.reserved == 0u &&
            queued_input.input.action_input.action_instance_id ==
                action.action_instance_id) {
            input.continuous = ContinuousActionInputState{
                queued_input.input.action_input.action_instance_id,
                queued_input.input.action_input.held,
                queued_input.input.action_input.flags,
                queued_input.input.action_input.reserved,
            };
            input.last_input_tick = current_tick;
        }
        if (admit_action(world, entity, input, current_tick, outcomes)) {
            // The intent that starts a hold action is itself input for that
            // action. Without this it inherits whatever tick the last held input
            // happened to land on -- zero on a fresh session -- and
            // advance_action, which runs later in this same pass, reads that as
            // "no input for a long time" and cancels the action as timed out on
            // the very tick it began. Once the world is older than
            // hold_input_timeout_ticks, which is a fraction of a second, no hold
            // weapon can ever reach its first commit.
            input.last_input_tick = current_tick;
        }
        if (queued_input.input.action_input.action_instance_id != 0u &&
            queued_input.input.action_input.action_instance_id ==
                action.action_instance_id) {
            input.continuous = ContinuousActionInputState{
                queued_input.input.action_input.action_instance_id,
                queued_input.input.action_input.held,
                queued_input.input.action_input.flags,
                queued_input.input.action_input.reserved,
            };
            input.last_input_tick = current_tick;
        }
        touched.insert(entity);
    }

    if (inputs.empty()) {
        const auto view = world.registry().view<ActionRuntimeState>();
        for (const entt::entity entity : view) {
            advance_action(world, entity, current_tick, &commits, outcomes);
        }
    } else {
        for (const entt::entity entity : touched) {
            advance_action(world, entity, current_tick, &commits, outcomes);
        }
    }
    return commits;
}

}  // namespace network_example
