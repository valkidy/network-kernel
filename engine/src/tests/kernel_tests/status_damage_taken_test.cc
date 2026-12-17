// apply_damage_taken: a status that multiplies the damage its subject takes
// and keeps its health above a floor (boss demo playtest 2026-12-14, M4 the
// king's opening x1.5, M5 the phase gates at 80% / 20%), and
// Kernel_ServerRemoveStatusEffect, which lifts a gate when the transition is
// over.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "simulation/public/action_graph.h"
#include "simulation/public/simulation.h"
#include "world/public/components.h"
#include "world/public/world.h"

#define private public
#include "kernel/src/kernel.h"
#undef private
#include "physics/public/physics_world.h"

namespace ne = network_example;

namespace {

void require_impl(bool condition, const char* expression, int line) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr std::uint32_t kVulnerableId = 1013u;
constexpr std::uint32_t kGate80Id = 1014u;
constexpr std::uint32_t kGate20Id = 1015u;
constexpr std::uint32_t kResistId = 1016u;
constexpr std::uint32_t kInvulnerableId = 1017u;
constexpr std::uint32_t kBurnId = 1018u;
constexpr std::uint32_t kGate90Id = 1019u;
constexpr std::uint16_t kMaxHp = 1000u;

KernelActionDefinition damage_taken_action(float multiplier, std::uint16_t floor_percent) {
    KernelActionDefinition action{};
    action.action_type = KernelEntityTriggerActionType_ApplyDamageTaken;
    action.target_source = KernelEntityRefSource_EventSubject;
    action.modifier_value = multiplier;
    action.reserve_refill_percent = floor_percent;
    return action;
}

std::optional<ne::CompiledActionGraphBinding> compile(
    ne::TriggerEventType event_type, const KernelActionDefinition& action) {
    KernelActionTriggerDefinition trigger{};
    trigger.struct_size = sizeof(trigger);
    trigger.action_count = 1u;
    trigger.actions[0] = action;
    return ne::compile_action_trigger_definition(event_type, trigger);
}

ne::RuntimeStatusEffectTemplate damage_taken_status(
    std::uint32_t id, float multiplier, std::uint16_t floor_percent) {
    ne::RuntimeStatusEffectTemplate status;
    status.status_effect_id = id;
    status.channel_id = 200u + id;
    status.duration_ticks = 100000u;
    status.on_apply_binding = compile(
        ne::TriggerEventType::kStatusApplied,
        damage_taken_action(multiplier, floor_percent));
    require(status.on_apply_binding.has_value());
    return status;
}

// 60 damage every tick for 10 ticks: what a burn does, through the real
// damage pipeline rather than a direct call.
ne::RuntimeStatusEffectTemplate burn_status() {
    KernelActionDefinition damage{};
    damage.action_type = KernelEntityTriggerActionType_ApplyDamage;
    damage.target_source = KernelEntityRefSource_EventSubject;
    damage.damage_amount = 60u;
    ne::RuntimeStatusEffectTemplate status;
    status.status_effect_id = kBurnId;
    status.channel_id = 300u;
    status.duration_ticks = 10u;
    status.interval_ticks = 1u;
    status.on_tick_binding = compile(ne::TriggerEventType::kStatusTick, damage);
    require(status.on_tick_binding.has_value());
    return status;
}

struct Hit {
    std::uint16_t hp_after = 0;
    std::uint32_t damage_applied = 0;  // the DamageApplied event's amount
    bool health_changed = false;
    bool depleted = false;
};

Hit hit(ne::KernelEngine& engine, ne::NetId target, std::uint16_t damage) {
    ne::ConfirmedDamage confirmed;
    confirmed.server_tick = engine.current_tick();
    confirmed.source_net_id = target;
    confirmed.target_net_id = target;
    confirmed.damage = damage;
    std::vector<KernelEvent> events;
    std::vector<ne::ConfirmedDamage> applied;
    const std::vector<ne::ConfirmedDamage> depleted = ne::apply_damage_applications(
        engine.world_, {confirmed}, engine.current_tick(), &events, &applied);
    Hit result;
    result.hp_after =
        engine.world_.registry().get<ne::Health>(*engine.world_.find_entity(target)).hp;
    for (const KernelEvent& event : events) {
        if (event.type == KernelEventType_DamageApplied) {
            result.damage_applied = event.code;
        }
        if (event.type == KernelEventType_HealthChanged) {
            result.health_changed = true;
        }
    }
    // The record the server's damage query reads is the hit as it landed.
    require(applied.size() == 1u && applied[0].damage == result.damage_applied);
    result.depleted = !depleted.empty();
    return result;
}

void set_hp(ne::KernelEngine& engine, ne::NetId net_id, std::uint16_t hp) {
    engine.world_.registry().emplace_or_replace<ne::Health>(
        *engine.world_.find_entity(net_id), ne::Health{hp, kMaxHp});
}

}  // namespace

int main() {
    // Authoring: only a status on_apply, onto its own subject, with numbers in
    // range that change something.
    require(compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(1.5f, 0u)).has_value());
    require(compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(1.0f, 80u)).has_value());
    require(compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(0.0f, 0u)).has_value());
    require(!compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(1.0f, 0u)));
    require(!compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(10.5f, 0u)));
    require(!compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(-1.0f, 0u)));
    require(!compile(ne::TriggerEventType::kStatusApplied, damage_taken_action(1.0f, 101u)));
    require(!compile(ne::TriggerEventType::kStatusTick, damage_taken_action(1.5f, 0u)));
    require(!compile(ne::TriggerEventType::kCollision, damage_taken_action(1.5f, 0u)));
    {
        KernelActionDefinition other = damage_taken_action(1.5f, 0u);
        other.target_source = KernelEntityRefSource_EventInstigator;
        require(!compile(ne::TriggerEventType::kStatusApplied, other));
    }

    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;
    ne::KernelEngine engine(config);
    engine.reset_runtime_state(KernelMode_DedicatedServer);
    if (engine.physics_world_ == nullptr) {
        engine.physics_world_ = std::make_unique<ne::physics::PhysicsWorld>();
        engine.world_.set_collision_world(engine.physics_world_.get());
    }
    engine.world_.set_status_effect_templates({
        damage_taken_status(kVulnerableId, 1.5f, 0u),
        damage_taken_status(kGate80Id, 1.0f, 80u),
        damage_taken_status(kGate20Id, 1.0f, 20u),
        damage_taken_status(kResistId, 0.8f, 0u),
        damage_taken_status(kInvulnerableId, 0.0f, 0u),
        damage_taken_status(kGate90Id, 1.0f, 90u),
        burn_status(),
    });

    KernelServerEntityCreateInfo info{};
    info.struct_size = sizeof(info);
    info.entity_type = KernelEntityType_Actor;
    info.actor_type = KernelActorType_Agent;
    info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t king = 0;
    require(engine.server_create_entity(info, &king));
    info.position = KernelVec3{6.0f, 0.0f, 0.0f};
    std::uint32_t burning = 0;
    require(engine.server_create_entity(info, &burning));
    info.position = KernelVec3{-6.0f, 0.0f, 0.0f};
    std::uint32_t faller = 0;
    require(engine.server_create_entity(info, &faller));

    // Nothing on: the hit is what it was.
    set_hp(engine, king, kMaxHp);
    {
        const Hit plain = hit(engine, king, 100u);
        require(plain.hp_after == 900u && plain.damage_applied == 100u);
    }

    // M4, the opening: x1.5, and the hit lands as 150 -- events and record.
    set_hp(engine, king, kMaxHp);
    require(engine.server_apply_status_effect(king, kVulnerableId, 0u));
    {
        const Hit opened = hit(engine, king, 100u);
        require(opened.hp_after == 850u && opened.damage_applied == 150u);
        require(opened.health_changed);
    }
    // Rounded half up: 45 x 1.5 = 67.5 -> 68.
    require(hit(engine, king, 45u).damage_applied == 68u);
    // Two at once multiply: 1.5 x 0.8 = 1.2.
    require(engine.server_apply_status_effect(king, kResistId, 0u));
    set_hp(engine, king, kMaxHp);
    require(hit(engine, king, 100u).hp_after == 880u);
    require(engine.server_remove_status_effect(king, kResistId));
    require(engine.server_remove_status_effect(king, kVulnerableId));
    // Removing one already gone is not an error; an unknown status or entity is.
    require(engine.server_remove_status_effect(king, kVulnerableId));
    require(!engine.server_remove_status_effect(king, 4242u));
    require(!engine.server_remove_status_effect(99999u, kVulnerableId));
    set_hp(engine, king, kMaxHp);
    require(hit(engine, king, 100u).damage_applied == 100u);

    // Invulnerable as the same mechanism (status 1011, deferred): x0 is hit
    // but loses nothing.
    set_hp(engine, king, kMaxHp);
    require(engine.server_apply_status_effect(king, kInvulnerableId, 0u));
    {
        const Hit shrugged = hit(engine, king, 500u);
        require(shrugged.hp_after == kMaxHp && shrugged.damage_applied == 0u);
        require(!shrugged.health_changed && !shrugged.depleted);
    }
    require(engine.server_remove_status_effect(king, kInvulnerableId));

    // M5, the gates: both on from the start, the highest floor holds.
    set_hp(engine, king, kMaxHp);
    require(engine.server_apply_status_effect(king, kGate80Id, 0u));
    require(engine.server_apply_status_effect(king, kGate20Id, 0u));
    {
        // One big hit does not go through 80%: it stops at 800.
        const Hit stopped = hit(engine, king, 600u);
        require(stopped.hp_after == 800u && stopped.health_changed);
        require(stopped.damage_applied == 600u);
        // At the floor, more hits still land but take nothing.
        const Hit held = hit(engine, king, 100u);
        require(held.hp_after == 800u && !held.health_changed);
        require(held.damage_applied == 100u && !held.depleted);
    }
    // With the opening on too, the multiplied hit is what the floor holds.
    require(engine.server_apply_status_effect(king, kVulnerableId, 0u));
    set_hp(engine, king, 850u);
    require(hit(engine, king, 100u).hp_after == 800u);
    require(engine.server_remove_status_effect(king, kVulnerableId));

    // The transition is over: the 80% gate comes off and damage goes through
    // again, down to the next gate.
    require(engine.server_remove_status_effect(king, kGate80Id));
    {
        const Hit through = hit(engine, king, 500u);
        require(through.hp_after == 300u);
        const Hit stopped = hit(engine, king, 5000u);
        require(stopped.hp_after == 200u && !stopped.depleted);
    }

    // Last gate off: the killing blow kills.
    require(engine.server_remove_status_effect(king, kGate20Id));
    {
        const Hit killing = hit(engine, king, 5000u);
        require(killing.hp_after == 0u && killing.depleted);
    }

    // Damage over time goes through the same floor: 10 ticks of 60 would be
    // 600, the 90% gate keeps it at 900.
    set_hp(engine, burning, kMaxHp);
    require(engine.server_apply_status_effect(burning, kGate90Id, 0u));
    require(engine.server_apply_status_effect(burning, kBurnId, 0u));
    for (std::uint32_t tick = 0; tick < 12u; ++tick) {
        engine.simulate_tick();
    }
    require(
        engine.world_.registry().get<ne::Health>(*engine.world_.find_entity(burning)).hp ==
        900u);
    // ... and the burn did run: without the gate it bites.
    require(engine.server_remove_status_effect(burning, kGate90Id));
    require(engine.server_apply_status_effect(burning, kBurnId, 0u));
    for (std::uint32_t tick = 0; tick < 3u; ++tick) {
        engine.simulate_tick();
    }
    require(
        engine.world_.registry().get<ne::Health>(*engine.world_.find_entity(burning)).hp <
        900u);

    // Falling off the map is not damage: a gate does not hold it.
    set_hp(engine, faller, kMaxHp);
    require(engine.server_apply_status_effect(faller, kGate80Id, 0u));
    engine.world_.registry().get<ne::Transform>(*engine.world_.find_entity(faller))
        .position.y = engine.fall_death_height() - 50.0f;
    engine.simulate_tick();
    {
        const std::optional<entt::entity> fallen = engine.world_.find_entity(faller);
        require(
            !fallen.has_value() ||
            engine.world_.registry().get<ne::Health>(*fallen).hp == 0u);
    }

    // Server modes only.
    KernelConfig client_config = config;
    client_config.mode = KernelMode_Client;
    ne::KernelEngine client(client_config);
    client.reset_runtime_state(KernelMode_Client);
    require(!client.server_remove_status_effect(1u, kGate80Id));

    std::printf("status_damage_taken_test: PASS\n");
    return 0;
}
