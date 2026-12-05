// Owner snapshot stamina end to end (snapshot schema 34,
// docs/SLIP_SPRINT_STAMINA_PLAN.md P1): the server sends a player's stamina to
// that player's session alone, and the owner's prediction takes it as its own
// at reconciliation (adopt_authoritative_stamina) -- value and exhausted --
// keeping the template's scale. Two engines and a loopback shuttle, as
// suspension_end_to_end_test does it.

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

KernelCombatStateDefinition sprinting_combat() {
    KernelCombatStateDefinition combat{};
    combat.struct_size = sizeof(combat);
    combat.move_speed_meters_per_second = 4.0f;
    combat.sprint_speed_meters_per_second = 6.0f;
    combat.stamina_sprint_ticks = 240u;
    combat.stamina_recover_ticks = 360u;
    return combat;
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
        attach_loopback(&server, KernelMode_DedicatedServer, 7807);

    KernelConfig client_config = server_config;
    client_config.mode = KernelMode_Client;
    ne::KernelEngine client(client_config);
    ne::LoopbackTransport* client_link =
        attach_loopback(&client, KernelMode_Client, 7808);

    const ne::NetId own = server.world_.spawn_player(1, glm::vec3{0.0f});
    const ne::NetId other = server.world_.spawn_player(2, glm::vec3{3.0f, 0.0f, 0.0f});
    for (const ne::NetId player : {own, other}) {
        require(ne::movement_solver::apply_combat_sprint(
            server.world_.registry(), *server.world_.find_entity(player),
            sprinting_combat()));
    }
    server.world_.registry().get<ne::Stamina>(*server.world_.find_entity(own)) =
        ne::Stamina{517u, 720u, 3u, 2u, true};
    server.world_.registry().get<ne::Stamina>(*server.world_.find_entity(other)) =
        ne::Stamina{100u, 720u, 3u, 2u, false};
    server.peer_sessions_.push_back(ne::KernelEngine::PeerSession{1, own, 0, true, {}});

    for (int index = 0; index < 8; ++index) {
        step(&server, server_link, &client, client_link);
    }
    require(server.peer_sessions_.front().relevant_entities.contains(other));

    // The owner's own record carries its stamina; the other player's does not.
    const ne::EntitySnapshot* own_record = in_latest(client, own);
    const ne::EntitySnapshot* other_record = in_latest(client, other);
    require(own_record != nullptr && other_record != nullptr);
    std::fprintf(stderr, "own stamina %u exhausted %d\n",
                 own_record->stamina, own_record->stamina_exhausted ? 1 : 0);
    require(own_record->has_stamina);
    require(!other_record->has_stamina);
    // The server's movement step skips these collider-less players, so the
    // value is the one set above, untouched.
    require(own_record->stamina == 517u);
    require(own_record->stamina_exhausted);

    // Adopted by the prediction: value and exhausted, the scale kept.
    client.has_predicted_stamina_ = true;
    require(ne::movement_solver::make_stamina(240u, 360u, &client.predicted_stamina_));
    require(client.predicted_stamina_.value == 720u);
    client.adopt_authoritative_stamina(*own_record);
    require(client.predicted_stamina_.value == 517u);
    require(client.predicted_stamina_.exhausted);
    require(client.predicted_stamina_.max == 720u);
    require(client.predicted_stamina_.drain == 3u);
    require(client.predicted_stamina_.regen == 2u);
    // A record without stamina leaves the prediction's alone.
    client.adopt_authoritative_stamina(*other_record);
    require(client.predicted_stamina_.value == 517u);

    std::printf("owner_stamina_end_to_end_test: PASS\n");
    return 0;
}
