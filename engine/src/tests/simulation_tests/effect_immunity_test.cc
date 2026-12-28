// KernelEntityTemplateDefinition::immune_effects: an effect of a kind the
// actor is immune to never lands, however strong, and every other kind lands
// as it always did. By kind, where force_resistance weighs one number against
// all of them.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#define private public
#include "kernel/src/kernel.h"
#undef private
#include "simulation/public/action_graph.h"
#include "simulation/public/simulation.h"
#include "simulation/src/systems.h"

namespace {

using namespace network_example;

void require_impl(bool condition, const char* text, int line) {
    if (!condition) {
        std::fprintf(stderr, "effect_immunity_test:%d: %s\n", line, text);
        std::abort();
    }
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr std::uint32_t kPlainStatus = 1501u;
constexpr std::uint32_t kBubble = 1502u;
constexpr std::uint32_t kParalysis = 1503u;
// Blocks actions but not movement: phasing, not paralysis.
constexpr std::uint32_t kPhasing = 1504u;

RuntimeStatusEffectTemplate status(std::uint32_t id, std::vector<std::uint8_t> on_apply) {
    RuntimeStatusEffectTemplate result;
    result.status_effect_id = id;
    result.channel_id = id;
    result.duration_ticks = 30u;
    if (on_apply.empty()) return result;
    KernelActionTriggerDefinition trigger{};
    trigger.struct_size = sizeof(trigger);
    trigger.action_count = static_cast<std::uint32_t>(on_apply.size());
    for (std::size_t index = 0; index < on_apply.size(); ++index) {
        trigger.actions[index].action_type = on_apply[index];
        trigger.actions[index].target_source = KernelEntityRefSource_EventSubject;
        trigger.actions[index].suspend_rise_speed = 1.0f;
    }
    result.on_apply_binding =
        compile_action_trigger_definition(TriggerEventType::kStatusApplied, trigger);
    require(result.on_apply_binding.has_value());
    return result;
}

struct Outcome {
    bool impulse = false;
    bool pull = false;
    bool plain = false;
    bool bubble = false;
    bool paralysis = false;
    bool phasing = false;
    std::size_t damage = 0;
};

// Everything at once, each in a batch of its own, on a target immune to
// `effects`.
Outcome hit_with_everything(std::uint32_t effects) {
    KernelEngine engine(KernelConfig{});
    World& world = engine.simulation_world();
    constexpr std::uint8_t kSuspend = KernelEntityTriggerActionType_ApplySuspendMovement;
    constexpr std::uint8_t kBlockActions = KernelEntityTriggerActionType_ApplyBlockActions;
    constexpr std::uint8_t kBlockMovement = KernelEntityTriggerActionType_ApplyBlockMovement;
    world.set_status_effect_templates({
        status(kPlainStatus, {}),
        status(kBubble, {kSuspend}),
        status(kParalysis, {kBlockActions, kBlockMovement}),
        status(kPhasing, {kBlockActions}),
    });
    const NetId source = world.spawn_player(1, glm::vec3{0.0f, 0.0f, -10.0f});

    const auto run = [&](auto make) {
        const NetId target = world.spawn_enemy(glm::vec3{0.0f});
        const entt::entity entity = *world.find_entity(target);
        world.registry().get_or_emplace<Health>(entity) = Health{50, 50};
        if (effects != 0u) {
            world.registry().emplace<EffectImmunity>(entity, EffectImmunity{effects});
        }
        const TriggerEvent event{TriggerEventType::kCollision, source, source, target};
        ActionExecutionProvenance provenance;
        provenance.request_id = target;
        provenance.server_tick = engine.current_tick();
        provenance.instigator = source;
        // Damage beside it: an immunity spares nobody that.
        (void)execute_action_graph_command_batch(
            engine,
            ActionGraphCommandBatch{
                event, provenance, target,
                {ActionApplyDamageCommand{source, target, 10, provenance},
                 make(target, provenance)}},
            0u);
        return entity;
    };
    const auto moved = [&](entt::entity entity) {
        const Velocity* velocity = world.registry().try_get<Velocity>(entity);
        return velocity != nullptr && glm::length(velocity->linear) > 0.1f;
    };

    Outcome outcome;
    outcome.impulse = moved(run([&](NetId target, const ActionExecutionProvenance& from) {
        ActionApplyImpulseCommand impulse;
        impulse.source = source;
        impulse.target = target;
        impulse.strength = 1000.0f;
        impulse.direction = glm::vec3{0.0f, 0.0f, 1.0f};
        impulse.provenance = from;
        return ActionGraphCommand{impulse};
    }));
    outcome.pull = moved(run([&](NetId target, const ActionExecutionProvenance& from) {
        ActionApplyPullCommand pull;
        pull.source = source;
        pull.target = target;
        pull.point = glm::vec3{0.0f, 0.0f, -4.0f};
        pull.airtime_ticks = 25u;
        pull.max_speed = 12.0f;
        pull.strength = 1000.0f;
        pull.provenance = from;
        return ActionGraphCommand{pull};
    }));
    const auto lands = [&](std::uint32_t id) {
        const entt::entity entity = run(
            [&](NetId target, const ActionExecutionProvenance& from) {
                return ActionGraphCommand{ActionApplyStatusCommand{
                    source, target, id, from, glm::vec3{0.0f}, 0.0f}};
            });
        const StatusEffectState* state = world.registry().try_get<StatusEffectState>(entity);
        return state != nullptr &&
            std::any_of(state->active.begin(), state->active.end(),
                        [&](const ActiveStatusEffect& active) {
                            return active.status_effect_id == id;
                        });
    };
    outcome.plain = lands(kPlainStatus);
    outcome.bubble = lands(kBubble);
    outcome.paralysis = lands(kParalysis);
    outcome.phasing = lands(kPhasing);
    outcome.damage = engine.damage_pipeline_.pending_count();
    return outcome;
}

}  // namespace

int main() {
    const Outcome open = hit_with_everything(0u);
    require(open.impulse && open.pull && open.plain && open.bubble && open.paralysis &&
            open.phasing);
    require(open.damage == 6u);

    const Outcome immune = hit_with_everything(KERNEL_IMMUNE_EFFECT_ALL);
    require(!immune.impulse && !immune.pull && !immune.bubble && !immune.paralysis);
    require(immune.plain && immune.phasing);
    require(immune.damage == 6u);

    // One kind at a time leaves the other three.
    const Outcome impulse = hit_with_everything(KERNEL_IMMUNE_EFFECT_IMPULSE);
    require(!impulse.impulse && impulse.pull && impulse.bubble && impulse.paralysis);
    const Outcome pull = hit_with_everything(KERNEL_IMMUNE_EFFECT_PULL);
    require(pull.impulse && !pull.pull && pull.bubble && pull.paralysis);
    const Outcome suspend = hit_with_everything(KERNEL_IMMUNE_EFFECT_SUSPEND);
    require(suspend.impulse && suspend.pull && !suspend.bubble && suspend.paralysis);
    const Outcome paralysis = hit_with_everything(KERNEL_IMMUNE_EFFECT_PARALYSIS);
    require(paralysis.impulse && paralysis.pull && paralysis.bubble && !paralysis.paralysis);
    std::puts("effect_immunity_test passed");
    return 0;
}
