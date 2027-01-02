#include "simulation/public/simulation.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace network_example {

namespace {

// What the actor's standing apply_damage_taken instances make of a hit of
// `amount`: their multipliers multiplied together (rounded half up, capped at
// what a hit can carry), then held so the hit takes health no lower than the
// highest floor among them. A target already at or under that floor takes
// nothing more.
struct DamageTaken {
    std::uint16_t amount = 0;      // after the multipliers
    std::uint16_t health_loss = 0; // after the floor too
};

DamageTaken damage_taken(
    const World& world,
    entt::entity target,
    const Health& health,
    std::uint16_t amount) {
    double multiplier = 1.0;
    std::uint16_t floor_percent = 0u;
    if (const StatusEffectState* state =
            world.registry().try_get<StatusEffectState>(target)) {
        for (const ActiveStatusEffect& active : state->active) {
            if (!active.modifies_damage_taken) {
                continue;
            }
            multiplier *= static_cast<double>(active.damage_taken_multiplier);
            floor_percent = std::max(floor_percent, active.health_floor_percent);
        }
    }
    DamageTaken result;
    result.amount = multiplier == 1.0
        ? amount
        : static_cast<std::uint16_t>(std::min<double>(
              std::floor(static_cast<double>(amount) * multiplier + 0.5),
              static_cast<double>(UINT16_MAX)));
    result.health_loss = std::min(result.amount, health.hp);
    if (floor_percent != 0u) {
        // Rounded up, so a floor of 80% of 15000 is 12000 and of 80% of 1001
        // is 801: never a hair under what was authored.
        const std::uint32_t floor_hp =
            (static_cast<std::uint32_t>(health.max_hp) * floor_percent + 99u) / 100u;
        const std::uint32_t room =
            health.hp > floor_hp ? health.hp - floor_hp : 0u;
        result.health_loss = static_cast<std::uint16_t>(
            std::min<std::uint32_t>(result.health_loss, room));
    }
    return result;
}

}  // namespace

bool damage_source_may_damage(
    const World& world,
    std::uint32_t attacker_collision_mask,
    NetId target_net_id) {
    if (target_net_id == 0) {
        return false;
    }
    const std::optional<entt::entity> target = world.find_entity(target_net_id);
    if (!target.has_value() || !world.registry().all_of<Health>(*target)) {
        return false;
    }
    const GameplaySide* side = world.registry().try_get<GameplaySide>(*target);
    return side == nullptr || (attacker_collision_mask & side->category) != 0u;
}

bool apply_stagger(
    World& world,
    NetId target_net_id,
    std::uint16_t damage,
    float explicit_stagger,
    PeerId source_peer,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events) {
    const std::optional<entt::entity> target = world.find_entity(target_net_id);
    if (!target.has_value()) {
        return false;
    }
    const StaggerProfile* profile =
        world.registry().try_get<StaggerProfile>(*target);
    if (profile == nullptr || !(profile->threshold > 0.0f)) {
        return false;
    }
    if (world.registry().all_of<Health>(*target) &&
        world.registry().get<Health>(*target).hp == 0u) {
        return false;
    }
    // A rider is off its feet: its mount's meter decides whether it stays on.
    if (world.registry().all_of<Riding>(*target)) {
        return false;
    }
    // Downed (plan D11): already held where it lies, so the meter does not
    // build either -- a paralysis does not end in a stagger on top of it.
    if (status_blocks_movement(world, *target)) {
        return false;
    }
    const float amount = explicit_stagger >= 0.0f
        ? explicit_stagger
        : static_cast<float>(damage) * profile->stagger_per_damage;
    if (!std::isfinite(amount) || amount <= 0.0f) {
        return false;
    }
    StaggerState& state = world.registry().get_or_emplace<StaggerState>(*target);
    if (current_tick < state.until_tick || current_tick < state.immune_until_tick) {
        return false;
    }
    // Decay is settled lazily here rather than by a per-tick pass: the meter
    // is only ever read when a hit lands.
    const std::uint32_t idle_ticks = current_tick - state.last_hit_tick;
    if (state.meter > 0.0f && idle_ticks > profile->decay_delay_ticks) {
        state.meter = std::max(
            0.0f,
            state.meter - profile->decay_per_tick *
                static_cast<float>(idle_ticks - profile->decay_delay_ticks));
    }
    state.meter += amount;
    state.last_hit_tick = current_tick;
    if (state.meter < profile->threshold) {
        return false;
    }
    state.meter = 0.0f;
    // Damage lands at the end of the tick, after the action pass, so the
    // first tick the target can feel this is the next one. The +1 makes
    // stagger_ticks the number of ticks the target is actually held.
    state.until_tick = current_tick + 1u + profile->stagger_ticks;
    state.immune_until_tick = state.until_tick + profile->immunity_ticks;
    ++state.trigger_count;
    world.registry().get_or_emplace<ReplicationState>(*target).visual_flags |=
        kVisualFlagStaggered;
    if (events != nullptr) {
        events->push_back(KernelEvent{
            KernelEventType_Staggered,
            current_tick,
            target_net_id,
            source_peer,
            profile->stagger_ticks,
        });
    }
    return true;
}

bool status_blocks_movement(const World& world, entt::entity entity) {
    const StatusEffectState* state = world.registry().try_get<StatusEffectState>(entity);
    return state != nullptr &&
        std::any_of(
            state->active.begin(),
            state->active.end(),
            [](const ActiveStatusEffect& active) { return active.blocks_movement; });
}

bool status_blocks_actions(const World& world, entt::entity entity) {
    const StatusEffectState* state = world.registry().try_get<StatusEffectState>(entity);
    return state != nullptr &&
        std::any_of(
            state->active.begin(),
            state->active.end(),
            [](const ActiveStatusEffect& active) { return active.blocks_actions; });
}

bool is_slipping(const World& world, entt::entity entity) {
    const SlipState* slip = world.registry().try_get<SlipState>(entity);
    return slip != nullptr && slip->locked;
}

bool is_staggered(const World& world, entt::entity entity, std::uint32_t current_tick) {
    const StaggerState* state = world.registry().try_get<StaggerState>(entity);
    return state != nullptr && current_tick < state->until_tick;
}

void apply_stagger_profile(
    World& world,
    entt::entity entity,
    const KernelEntityTemplateDefinition& entity_template) {
    if (entity_template.stagger_threshold > 0.0f) {
        world.registry().emplace_or_replace<StaggerProfile>(
            entity,
            StaggerProfile{
                entity_template.stagger_threshold,
                entity_template.stagger_per_damage,
                entity_template.stagger_decay_per_tick,
                entity_template.stagger_decay_delay_ticks,
                entity_template.stagger_ticks,
                entity_template.stagger_immunity_ticks,
            });
    } else {
        world.registry().remove<StaggerProfile>(entity);
    }
}

void apply_knockdown_profile(
    World& world,
    entt::entity entity,
    const KernelEntityTemplateDefinition& entity_template) {
    if (entity_template.knockdown_recovery_ticks > 0u) {
        world.registry().emplace_or_replace<KnockdownProfile>(
            entity, KnockdownProfile{entity_template.knockdown_recovery_ticks});
    } else {
        world.registry().remove<KnockdownProfile>(entity);
    }
}

void clear_stagger(World& world, entt::entity entity) {
    world.registry().remove<StaggerState>(entity);
    if (ReplicationState* replication =
            world.registry().try_get<ReplicationState>(entity)) {
        replication->visual_flags &= ~kVisualFlagStaggered;
    }
}

KernelLocalActionResultReason action_block_reason(
    const World& world,
    entt::entity entity,
    std::uint32_t current_tick) {
    if (world.registry().all_of<Sheltered>(entity)) {
        return KernelLocalActionResultReason_Sheltered;
    }
    if (status_blocks_actions(world, entity)) {
        return KernelLocalActionResultReason_StatusBlocked;
    }
    // A slip's slide and the recovery after it start nothing, as a status
    // block does: it is a status's doing.
    if (is_slipping(world, entity)) {
        return KernelLocalActionResultReason_StatusBlocked;
    }
    if (is_staggered(world, entity, current_tick)) {
        return KernelLocalActionResultReason_Staggered;
    }
    const ImpulseLockout* lockout = world.registry().try_get<ImpulseLockout>(entity);
    // Its own jump is not a knockback: it may fire and charge in the air.
    if (lockout != nullptr && !lockout->jump && current_tick < lockout->until_tick) {
        return KernelLocalActionResultReason_KnockedBack;
    }
    return KernelLocalActionResultReason_None;
}

std::vector<ConfirmedDamage> apply_damage_applications(
    World& world,
    const std::vector<ConfirmedDamage>& damage_applications,
    std::uint32_t current_tick,
    std::vector<KernelEvent>* events,
    std::vector<ConfirmedDamage>* applied) {
    std::vector<ConfirmedDamage> health_depleted;
    for (const ConfirmedDamage& damage : damage_applications) {
        const std::optional<entt::entity> target =
            world.find_entity(damage.target_net_id);
        if (!target.has_value() ||
            !world.registry().all_of<Health>(*target)) {
            continue;
        }
        // The dead take nothing more: no second death, and no stagger or hit
        // events on a corpse. This is what catches a hit that was already on
        // its way when the killing blow landed in the same tick -- one
        // scheduled from further back is cancelled when the target dies.
        // Dead is what destroy_dead_entities means by it: health that had a
        // maximum and ran out. A zeroed Health{0, 0} was never alive to die.
        const Health& target_health = world.registry().get<Health>(*target);
        if (target_health.max_hp > 0u && target_health.hp == 0u) {
            continue;
        }
        if (const DamageImmunity* immunity =
                world.registry().try_get<DamageImmunity>(*target);
            immunity != nullptr && current_tick < immunity->until_tick) {
            continue;
        }
        // An occupant is immune for as long as it is inside, however long
        // that is -- not until a tick, which a revive would also write.
        // Discarded whole, like immunity above: no stagger, no hit events.
        if (world.registry().all_of<Sheltered>(*target)) {
            continue;
        }
        // The same for a status that makes it untargetable. Its hit volumes
        // are already out of every query, so this only catches what was
        // already on its way: a rewound shot at where it stood a moment ago,
        // a damage-over-time tick, an area effect resolved before it.
        if (status_untargetable(world, *target)) {
            continue;
        }
        const std::uint16_t hp_before =
            world.registry().get<Health>(*target).hp;
        // A status changing the damage this actor takes (apply_damage_taken):
        // the hit as it lands is the multiplied one -- its events, its
        // stagger, its record -- and the floor only limits the health it
        // takes. Here, where every damage path meets, so a burn tick or a
        // blast is held at the floor as surely as a shot.
        const DamageTaken taken = damage_taken(
            world, *target, world.registry().get<Health>(*target), damage.damage);
        ConfirmedDamage landed = damage;
        landed.damage = taken.amount;
        if (!world.apply_damage(damage.target_net_id, taken.health_loss)) {
            continue;
        }
        if (hp_before > 0u && world.registry().get<Health>(*target).hp == 0u) {
            health_depleted.push_back(landed);
        }
        if (applied != nullptr) {
            applied->push_back(landed);
        }
        if (events != nullptr) {
            events->push_back(KernelEvent{
                KernelEventType_HitConfirmed,
                current_tick,
                damage.target_net_id,
                damage.source_peer,
                damage.source_code,
                damage.hit_time_us,
                damage.hit_time_us,
            });
            events->push_back(KernelEvent{
                KernelEventType_DamageApplied,
                current_tick,
                damage.target_net_id,
                damage.source_peer,
                landed.damage,
                damage.hit_time_us,
                damage.hit_time_us,
            });
            const std::uint16_t hp_after =
                world.registry().get<Health>(*target).hp;
            if (hp_after < hp_before) {
                events->push_back(KernelEvent{
                    KernelEventType_HealthChanged,
                    current_tick,
                    damage.target_net_id,
                    damage.source_peer,
                    0u,
                    damage.hit_time_us,
                    damage.hit_time_us,
                    -static_cast<std::int32_t>(hp_before - hp_after),
                });
            }
        }
        // Every damage path funnels through here -- this is the only caller
        // of World::apply_damage -- so this is the one place a hit can stagger.
        (void)apply_stagger(
            world,
            damage.target_net_id,
            landed.damage,
            damage.stagger,
            damage.source_peer,
            current_tick,
            events);
    }
    return health_depleted;
}

}  // namespace network_example
