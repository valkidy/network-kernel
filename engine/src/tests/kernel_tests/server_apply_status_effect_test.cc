// Kernel_ServerApplyStatusEffect: a status put on an entity by the server
// itself, with the catalog's length or the server's. The reinforcement portal
// is its first user: `phasing` (untargetable for as long as a unit takes to
// walk through the door plane) is a length only the spawner knows.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "simulation/public/action_graph.h"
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

constexpr std::uint32_t kPhasingId = 1010u;
constexpr std::uint32_t kPlainId = 1011u;
constexpr std::uint32_t kTemplateDuration = 90u;

ne::RuntimeStatusEffectTemplate phasing_status() {
    KernelActionTriggerDefinition on_apply{};
    on_apply.struct_size = sizeof(on_apply);
    on_apply.action_count = 1u;
    on_apply.actions[0].action_type = KernelEntityTriggerActionType_ApplyUntargetable;
    on_apply.actions[0].target_source = KernelEntityRefSource_EventSubject;
    ne::RuntimeStatusEffectTemplate status;
    status.status_effect_id = kPhasingId;
    status.channel_id = 70u;
    status.duration_ticks = kTemplateDuration;
    status.on_apply_binding = ne::compile_action_trigger_definition(
        ne::TriggerEventType::kStatusApplied, on_apply);
    require(status.on_apply_binding.has_value());
    return status;
}

// No on_apply at all: the length alone is under test.
ne::RuntimeStatusEffectTemplate plain_status() {
    ne::RuntimeStatusEffectTemplate status;
    status.status_effect_id = kPlainId;
    status.channel_id = 71u;
    status.duration_ticks = kTemplateDuration;
    return status;
}

const ne::ActiveStatusEffect* active(
    const ne::KernelEngine& engine, ne::NetId net_id, std::uint32_t status_id) {
    const ne::StatusEffectState* state =
        engine.world_.registry().try_get<ne::StatusEffectState>(
            *engine.world_.find_entity(net_id));
    if (state == nullptr) {
        return nullptr;
    }
    const auto found = std::find_if(
        state->active.begin(), state->active.end(),
        [status_id](const ne::ActiveStatusEffect& candidate) {
            return candidate.status_effect_id == status_id;
        });
    return found == state->active.end() ? nullptr : &*found;
}

}  // namespace

int main() {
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
    engine.world_.set_status_effect_templates({phasing_status(), plain_status()});

    KernelServerEntityCreateInfo info{};
    info.struct_size = sizeof(info);
    info.entity_type = KernelEntityType_Actor;
    info.actor_type = KernelActorType_Agent;
    info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t unit = 0;
    require(engine.server_create_entity(info, &unit));
    info.position = KernelVec3{4.0f, 0.0f, 0.0f};
    std::uint32_t other = 0;
    require(engine.server_create_entity(info, &other));
    const entt::entity unit_entity = *engine.world_.find_entity(unit);

    // Unknown entity or status: refused, nothing applied.
    require(!engine.server_apply_status_effect(0u, kPhasingId, 0u));
    require(!engine.server_apply_status_effect(99999u, kPhasingId, 0u));
    require(!engine.server_apply_status_effect(unit, 4242u, 0u));
    require(active(engine, unit, kPhasingId) == nullptr);

    // An override: the server's length, and the on_apply ran.
    const std::uint32_t now = engine.current_tick();
    require(engine.server_apply_status_effect(unit, kPhasingId, 17u));
    const ne::ActiveStatusEffect* phasing = active(engine, unit, kPhasingId);
    require(phasing != nullptr);
    require(phasing->expire_tick == now + 17u);
    require(phasing->untargetable);
    require(ne::status_untargetable(engine.world_, unit_entity));

    // Zero: the template's length.
    require(engine.server_apply_status_effect(other, kPlainId, 0u));
    require(active(engine, other, kPlainId)->expire_tick == now + kTemplateDuration);

    // Nothing may strike an untargetable unit, a server call included; said
    // so, rather than reported as done.
    require(!engine.server_apply_status_effect(unit, kPlainId, 0u));
    require(active(engine, unit, kPlainId) == nullptr);

    // And it ends when the override says, not when the template would.
    for (std::uint32_t tick = 0; tick < 18u; ++tick) {
        engine.simulate_tick();
    }
    require(active(engine, unit, kPhasingId) == nullptr);
    require(!ne::status_untargetable(engine.world_, unit_entity));
    require(active(engine, other, kPlainId) != nullptr);

    // Server modes only.
    KernelConfig client_config = config;
    client_config.mode = KernelMode_Client;
    ne::KernelEngine client(client_config);
    client.reset_runtime_state(KernelMode_Client);
    require(!client.server_apply_status_effect(1u, kPhasingId, 0u));

    std::printf("server_apply_status_effect_test: PASS\n");
    return 0;
}
