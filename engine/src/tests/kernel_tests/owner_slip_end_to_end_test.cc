// Owner snapshot slip end to end (snapshot schema 35, phases schema 37,
// docs/SLIP_SPRINT_STAMINA_PLAN.md P2): the server sends a player's slip state
// to that player's session alone, and the owner's prediction takes it as its
// own at reconciliation (adopt_authoritative_slip). The slip's terms reach the
// client as the owner's StatusEffectStatePacket, which carries none of them;
// the client runs the status's on_apply graph itself and keeps them for the
// ticks the status stands (local_slip_rules_at). Two engines and a loopback
// shuttle, as owner_stamina_end_to_end_test does it.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "simulation/public/action_graph.h"
#include "simulation/public/movement_solver.h"
#include "transport/public/loopback_transport.h"
#include "world/public/components.h"

#define private public
#include "kernel/src/kernel.h"
#undef private
#include "simulation/src/systems.h"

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


ne::LoopbackTransport* attach_loopback(
    ne::KernelEngine* engine,
    KernelMode mode,
    std::uint16_t port) {
    auto transport = std::make_unique<ne::LoopbackTransport>();
    ne::LoopbackTransport* loopback = transport.get();
    engine->transport_ = std::move(transport);
    engine->reset_runtime_state(mode);
    require(loopback->StartServer(port));
    return loopback;
}

void shuttle(ne::LoopbackTransport* from, ne::LoopbackTransport* to) {
    ne::TransportEvent event;
    while (from->PollClientEvent(event)) {
        require(to->SendClient(
            event.peer,
            event.payload.data(),
            static_cast<std::uint32_t>(event.payload.size()),
            event.mode,
            event.channel));
    }
}

constexpr std::uint32_t kStatusId = 1709u;
constexpr std::uint32_t kDurationTicks = 40u;

// A slip: on_apply puts the shipped terms on the subject.
ne::RuntimeStatusEffectTemplate slip() {
    KernelActionTriggerDefinition on_apply{};
    on_apply.struct_size = sizeof(on_apply);
    on_apply.action_count = 1u;
    on_apply.actions[0].action_type = KernelEntityTriggerActionType_ApplySlip;
    on_apply.actions[0].target_source = KernelEntityRefSource_EventSubject;
    on_apply.actions[0].slip_run_distance_meters = 3.0f;
    on_apply.actions[0].slip_slide_distance_meters = 7.0f;
    on_apply.actions[0].slip_grace_ticks = 6u;
    on_apply.actions[0].slip_recover_ticks = 15u;
    on_apply.actions[0].slip_fall_ticks = 12u;
    on_apply.actions[0].slip_slide_ticks = 30u;
    on_apply.actions[0].slip_immune_ticks = 30u;
    ne::RuntimeStatusEffectTemplate status;
    status.status_effect_id = kStatusId;
    status.channel_id = 79u;
    status.duration_ticks = kDurationTicks;
    status.on_apply_binding = ne::compile_action_trigger_definition(
        ne::TriggerEventType::kStatusApplied, on_apply);
    require(status.on_apply_binding.has_value());
    return status;
}

void apply_slip(ne::KernelEngine* server, ne::NetId target, std::uint32_t request_id) {
    const ne::TriggerEvent event{
        ne::TriggerEventType::kCollision, target, target, target,
        glm::vec3{0.0f}, glm::vec3{0.0f}};
    ne::ActionExecutionProvenance provenance;
    provenance.request_id = request_id;
    provenance.server_tick = server->current_tick();
    provenance.instigator = target;
    ne::ActionApplyStatusCommand apply{target, target, kStatusId, provenance};
    require(ne::execute_action_graph_command_batch(
        *server,
        ne::ActionGraphCommandBatch{event, provenance, 1u, {apply}},
        0u));
}

void step(ne::KernelEngine* server, ne::LoopbackTransport* server_link,
          ne::KernelEngine* client, ne::LoopbackTransport* client_link) {
    server->simulate_tick();
    shuttle(server_link, client_link);
    client->poll_transport();
}

const ne::EntitySnapshot* in_latest(const ne::KernelEngine& client, ne::NetId net_id) {
    for (const ne::EntitySnapshot& entity : client.latest_client_snapshot_.entities) {
        if (entity.net_id == net_id) {
            return &entity;
        }
    }
    return nullptr;
}

}  // namespace

int main() {
    KernelConfig server_config{};
    server_config.mode = KernelMode_DedicatedServer;
    server_config.tick.server_tick_rate = 30;
    server_config.tick.snapshot_rate = 15;
    server_config.max_events = 1024;
    server_config.max_render_states = 256;
    ne::KernelEngine server(server_config);
    ne::LoopbackTransport* server_link =
        attach_loopback(&server, KernelMode_DedicatedServer, 7809);

    KernelConfig client_config = server_config;
    client_config.mode = KernelMode_Client;
    ne::KernelEngine client(client_config);
    ne::LoopbackTransport* client_link =
        attach_loopback(&client, KernelMode_Client, 7810);

    server.world_.set_status_effect_templates({slip()});
    client.world_.set_status_effect_templates({slip()});
    const ne::NetId own = server.world_.spawn_player(1, glm::vec3{0.0f});
    const ne::NetId other = server.world_.spawn_player(2, glm::vec3{3.0f, 0.0f, 0.0f});
    // A slip lands only on an actor that moves.
    for (const ne::NetId player : {own, other}) {
        server.world_.registry().get_or_emplace<ne::MovementState>(
            *server.world_.find_entity(player));
    }
    server.peer_sessions_.push_back(ne::KernelEngine::PeerSession{1, own, 0, true, {}});
    for (int index = 0; index < 8; ++index) {
        step(&server, server_link, &client, client_link);
    }
    client.local_player_net_id_ = own;
    require(server.peer_sessions_.front().relevant_entities.contains(other));
    require(client.client_local_slip_rules_.empty());

    // Applied to both; the server's step leaves these collider-less players
    // alone, so the slide written here is what goes out.
    apply_slip(&server, own, 1u);
    apply_slip(&server, other, 2u);
    // on_apply runs in the next tick's status lifecycle.
    step(&server, server_link, &client, client_link);
    ne::SlipState sliding{
        1.25f, true, glm::vec3{-3.5f, 0.0f, 2.25f}, 2.75f, 180u, 0u, 15u};
    sliding.slide_start_tick = 150u;
    sliding.slide_ticks = 30u;
    sliding.immune_ticks = 30u;
    sliding.immune_until_tick = 77u;
    sliding.phase = ne::SlipPhase::kFall;
    for (const ne::NetId player : {own, other}) {
        ne::SlipState* state =
            server.world_.registry().try_get<ne::SlipState>(*server.world_.find_entity(player));
        require(state != nullptr);  // the status put one there
        *state = sliding;
    }
    for (int index = 0; index < 4; ++index) {
        step(&server, server_link, &client, client_link);
    }

    // The client has the terms, over the status's window only.
    require(client.client_local_slip_rules_.size() == 1u);
    const auto& rules = client.client_local_slip_rules_.front();
    std::fprintf(stderr, "client slip window [%u, %u)\n", rules.applied_tick, rules.expire_tick);
    require(rules.expire_tick == rules.applied_tick + kDurationTicks);
    require(rules.grace_ticks == 6u);
    require(rules.rules.run_distance_meters == 3.0f);
    require(rules.rules.slide_distance_meters == 7.0f);
    require(rules.rules.recover_ticks == 15u);
    require(rules.rules.fall_ticks == 12u);
    require(rules.rules.slide_ticks == 30u);
    require(rules.rules.immune_ticks == 30u);
    require(client.local_slip_rules_at(rules.applied_tick) == &rules);
    require(client.local_slip_rules_at(rules.expire_tick - 1u) == &rules);
    require(client.local_slip_rules_at(rules.applied_tick - 1u) == nullptr);
    require(client.local_slip_rules_at(rules.expire_tick) == nullptr);

    // The owner's own record carries its slip; the other player's does not.
    const ne::EntitySnapshot* own_record = in_latest(client, own);
    const ne::EntitySnapshot* other_record = in_latest(client, other);
    require(own_record != nullptr && other_record != nullptr);
    require(own_record->has_slip);
    require(!other_record->has_slip);
    require(own_record->slip_locked);
    require(own_record->slip_meter_meters == 1.25f);
    require(own_record->slip_velocity == sliding.velocity);
    require(own_record->slip_remaining_meters == 2.75f);
    require(own_record->slip_until_tick == 180u);
    require(own_record->slip_recover_ticks == 15u);
    require(own_record->slip_slide_start_tick == 150u);
    require(own_record->slip_slide_ticks == 30u);
    require(own_record->slip_immune_ticks == 30u);
    require(own_record->slip_immune_until_tick == 77u);
    require(own_record->slip_phase == static_cast<std::uint8_t>(ne::SlipPhase::kFall));
    // Both draw SLIPPING and its part: visual flags, for every viewer.
    for (const ne::EntitySnapshot* record : {own_record, other_record}) {
        require((record->flags & KERNEL_VISUAL_FLAG_SLIPPING) != 0u);
        require((record->flags & KERNEL_VISUAL_FLAG_SLIP_FALLING) != 0u);
        require((record->flags & KERNEL_VISUAL_FLAG_SLIP_DOWN) == 0u);
    }

    // Adopted by the prediction; a record without one clears it.
    client.adopt_authoritative_slip(*own_record);
    require(client.has_predicted_slip_);
    require(client.predicted_slip_.locked);
    require(client.predicted_slip_.velocity == sliding.velocity);
    require(client.predicted_slip_.remaining_meters == 2.75f);
    require(client.predicted_slip_.until_tick == 180u);
    require(client.predicted_slip_.recover_ticks == 15u);
    require(client.predicted_slip_.slide_start_tick == 150u);
    require(client.predicted_slip_.slide_ticks == 30u);
    require(client.predicted_slip_.immune_ticks == 30u);
    require(client.predicted_slip_.immune_until_tick == 77u);
    require(client.predicted_slip_.phase == ne::SlipPhase::kFall);
    client.adopt_authoritative_slip(*other_record);
    require(!client.has_predicted_slip_);
    require(!client.predicted_slip_.locked);

    // The status ends: the packet that drops it drops the terms.
    const std::uint32_t expire_tick = rules.expire_tick;
    while (server.current_tick() <= expire_tick + 2u) {
        step(&server, server_link, &client, client_link);
    }
    require(client.client_local_slip_rules_.empty());

    std::printf("owner_slip_end_to_end_test: PASS\n");
    return 0;
}
