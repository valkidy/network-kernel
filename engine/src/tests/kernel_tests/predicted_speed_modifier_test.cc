// The local player's prediction walks at the authority's speed while a status
// speed modifier stands (docs/SLIP_SPRINT_STAMINA_PLAN.md P0). The status
// reaches the client as the owner's StatusEffectStatePacket, which carries no
// speed; the client runs the status's on_apply graph itself, as the authority
// does, and applies the modifier over the ticks the status stands. Before
// this, a frozen player predicted full speed and was pulled back by every
// correction.
//
// Two engines and a loopback shuttle standing in for the network, as
// suspension_end_to_end_test does it. The check is parity: the client's
// predicted speed equals the server's MovementState speed, before, during and
// after the status.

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

constexpr std::uint32_t kStatusId = 1701u;
constexpr std::uint32_t kDurationTicks = 30u;
constexpr float kMultiplier = 0.25f;
constexpr float kBaseSpeed = 5.0f;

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

// A freeze: on_apply multiplies the subject's speed by kMultiplier.
ne::RuntimeStatusEffectTemplate freeze() {
    KernelActionTriggerDefinition on_apply{};
    on_apply.struct_size = sizeof(on_apply);
    on_apply.action_count = 1u;
    on_apply.actions[0].action_type = KernelEntityTriggerActionType_ApplySpeedModifier;
    on_apply.actions[0].target_source = KernelEntityRefSource_EventSubject;
    on_apply.actions[0].modifier_operation = KernelStatModifierOperation_Multiplier;
    on_apply.actions[0].modifier_value = kMultiplier;
    ne::RuntimeStatusEffectTemplate status;
    status.status_effect_id = kStatusId;
    status.channel_id = 71u;
    status.duration_ticks = kDurationTicks;
    status.on_apply_binding = ne::compile_action_trigger_definition(
        ne::TriggerEventType::kStatusApplied, on_apply);
    require(status.on_apply_binding.has_value());
    return status;
}

void apply_freeze(ne::KernelEngine* server, ne::NetId target) {
    const ne::TriggerEvent event{
        ne::TriggerEventType::kCollision, target, target, target,
        glm::vec3{0.0f}, glm::vec3{0.0f}};
    ne::ActionExecutionProvenance provenance;
    provenance.request_id = 1u;
    provenance.server_tick = server->current_tick();
    provenance.instigator = target;
    ne::ActionApplyStatusCommand apply{target, target, kStatusId, provenance};
    require(ne::execute_action_graph_command_batch(
        *server,
        ne::ActionGraphCommandBatch{event, provenance, 1u, {apply}},
        0u));
}

float server_speed(ne::KernelEngine& server, ne::NetId player) {
    return server.world_.registry()
        .get<ne::MovementState>(*server.world_.find_entity(player))
        .speed_meters_per_second;
}

void step(ne::KernelEngine* server, ne::LoopbackTransport* server_link,
          ne::KernelEngine* client, ne::LoopbackTransport* client_link) {
    server->simulate_tick();
    shuttle(server_link, client_link);
    client->poll_transport();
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
        attach_loopback(&server, KernelMode_DedicatedServer, 7805);

    KernelConfig client_config = server_config;
    client_config.mode = KernelMode_Client;
    ne::KernelEngine client(client_config);
    ne::LoopbackTransport* client_link =
        attach_loopback(&client, KernelMode_Client, 7806);

    server.world_.set_status_effect_templates({freeze()});
    client.world_.set_status_effect_templates({freeze()});
    const ne::NetId player = server.world_.spawn_player(1, glm::vec3{0.0f});
    ne::MovementState& movement = server.world_.registry().get_or_emplace<ne::MovementState>(
        *server.world_.find_entity(player));
    movement.base_speed_meters_per_second = kBaseSpeed;
    movement.speed_meters_per_second = kBaseSpeed;
    server.peer_sessions_.push_back(ne::KernelEngine::PeerSession{1, player, 0, true, {}});

    for (int index = 0; index < 8; ++index) {
        step(&server, server_link, &client, client_link);
    }
    client.local_player_net_id_ = player;
    client.local_player_move_speed_meters_per_second_ = kBaseSpeed;

    // Before: both at the base speed.
    require(client.local_prediction_move_speed(server.current_tick()) == kBaseSpeed);
    require(server_speed(server, player) == kBaseSpeed);

    // Applied: the server's speed drops, and once the owner's status packet
    // lands the prediction's does too, from the applied tick on.
    apply_freeze(&server, player);
    step(&server, server_link, &client, client_link);
    const float frozen = server_speed(server, player);
    std::fprintf(stderr, "server frozen speed %.3f\n", frozen);
    require(std::fabs(frozen - kBaseSpeed * kMultiplier) < 1e-5f);
    require(client.client_local_speed_modifiers_.size() == 1u);
    const auto& modifier = client.client_local_speed_modifiers_.front();
    require(modifier.expire_tick == modifier.applied_tick + kDurationTicks);
    std::fprintf(stderr, "client window [%u, %u)\n",
                 modifier.applied_tick, modifier.expire_tick);
    require(client.local_prediction_move_speed(modifier.applied_tick) == frozen);
    require(client.local_prediction_move_speed(modifier.expire_tick - 1u) == frozen);
    // Outside its window the prediction is at full speed: a tick before it
    // was applied (a replay of an older input), and the tick it ends.
    require(client.local_prediction_move_speed(modifier.applied_tick - 1u) == kBaseSpeed);
    require(client.local_prediction_move_speed(modifier.expire_tick) == kBaseSpeed);

    // Expired: the server is back at full speed, and the packet that drops
    // the status drops the modifier.
    const std::uint32_t expire_tick = modifier.expire_tick;
    while (server.current_tick() <= expire_tick + 2u) {
        step(&server, server_link, &client, client_link);
    }
    require(server_speed(server, player) == kBaseSpeed);
    require(client.client_local_speed_modifiers_.empty());
    require(client.local_prediction_move_speed(server.current_tick()) == kBaseSpeed);

    std::printf("predicted_speed_modifier_test: PASS\n");
    return 0;
}
