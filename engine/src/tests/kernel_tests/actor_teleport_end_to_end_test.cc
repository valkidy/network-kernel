// Teleport notices from the server's world to the client's, through the
// encoder, a transport and the decoder.
//
// A client that is not told an actor jumped blends across the jump -- a slide
// across the map for one snapshot interval -- and keeps any knockback anchor
// it holds for it. Three movers: a blink (the Teleport staff), which queues
// its own notice with no portal; Kernel_ServerSetEntityTransform, which a
// respawn and the camp's return use; and the AI's per-tick re-aim, which
// writes back the position it read and must never read as a jump.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "transport/public/loopback_transport.h"
#include "world/public/components.h"

#define private public
#include "kernel/src/kernel.h"
#undef private
#include "kernel/src/kernel_api_internal.h"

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

struct Pair {
    Pair() : server(make_config(KernelMode_DedicatedServer)),
             client(make_config(KernelMode_Client)) {
        server_link = attach_loopback(&server, KernelMode_DedicatedServer, 7795);
        client_link = attach_loopback(&client, KernelMode_Client, 7796);
        player = server.world_.spawn_player(1, glm::vec3{0.0f});
        agent = server.world_.spawn_enemy(glm::vec3{5.0f, 0.0f, 0.0f});
        server.peer_sessions_.push_back(
            ne::KernelEngine::PeerSession{1, player, 0, true, {}});
        for (int index = 0; index < 8; ++index) {
            step();
        }
        require(server.peer_sessions_.front().relevant_entities.contains(agent));
        client.local_player_net_id_ = player;
    }

    static KernelConfig make_config(KernelMode mode) {
        KernelConfig config{};
        config.mode = mode;
        config.tick.server_tick_rate = 30;
        config.tick.snapshot_rate = 15;
        config.max_events = 1024;
        config.max_render_states = 256;
        return config;
    }

    void step() {
        server.events_.clear();
        client.events_.clear();
        server.simulate_tick();
        shuttle(server_link, client_link);
        client.poll_transport();
    }

    // The ActorTeleported the client raised for net_id this step, if any.
    const KernelEvent* teleported(ne::NetId net_id) const {
        for (const KernelEvent& event : client.events_) {
            if (event.type == KernelEventType_ActorTeleported &&
                event.net_id == net_id) {
                return &event;
            }
        }
        return nullptr;
    }

    bool server_send_failed() const {
        for (const KernelEvent& event : server.events_) {
            if (event.type == KernelEventType_Error && event.code == 34u) {
                return true;
            }
        }
        return false;
    }

    glm::vec3 position(ne::NetId net_id) const {
        return server.world_.registry()
            .get<ne::Transform>(*server.world_.find_entity(net_id))
            .position;
    }

    ne::KernelEngine server;
    ne::KernelEngine client;
    ne::LoopbackTransport* server_link = nullptr;
    ne::LoopbackTransport* client_link = nullptr;
    ne::NetId player = 0;
    ne::NetId agent = 0;
};

KernelVec3 to_kernel(const glm::vec3& value) {
    return KernelVec3{value.x, value.y, value.z};
}

constexpr KernelQuat kFacing{0.0f, 0.0f, 0.0f, 1.0f};

// A blink queues a notice with no portal template. The decoder has taken that
// since packet schema 35; the encoder refused it, so every blink failed to send
// (Error 34) and no client cut its blend.
void a_blink_reaches_the_client() {
    Pair pair;
    pair.server.queue_actor_teleport(pair.agent, 0u, 0u);
    pair.step();
    require(!pair.server_send_failed());
    const KernelEvent* event = pair.teleported(pair.agent);
    require(event != nullptr);
    require(event->code == 0u);
    require(pair.client.client_teleport_ticks_.contains(pair.agent));
}

// Kernel_ServerSetEntityTransform: a respawn, the camp's return. Told, with
// the placement code -- not zero, or the actor's own client would play the
// Teleport staff's shot for it -- and its anchor goes with it.
void a_server_placement_reaches_the_client() {
    Pair pair;
    pair.client.client_knockback_anchors_[pair.agent] = ne::RemoteKnockbackAnchor{};
    const glm::vec3 to = pair.position(pair.agent) + glm::vec3{4.0f, 0.0f, 3.0f};
    const KernelVec3 destination = to_kernel(to);
    require(pair.server.server_set_entity_transform(pair.agent, destination, kFacing));
    pair.step();
    require(!pair.server_send_failed());
    const KernelEvent* event = pair.teleported(pair.agent);
    require(event != nullptr);
    require(event->code == KERNEL_ACTOR_TELEPORT_CODE_PLACED);
    require(!pair.client.client_knockback_anchors_.contains(pair.agent));

    // The same through the command queue, from anything but the AI.
    const KernelVec3 back = to_kernel(to - glm::vec3{4.0f, 0.0f, 3.0f});
    require(pair.server.server_enqueue_entity_transform(
        KernelCommandSource_ControlPlane, pair.agent, back, kFacing));
    pair.step();
    require(pair.teleported(pair.agent) != nullptr);
}

// Written where it already is -- only the facing changes -- it did not move,
// and nothing is sent. The AI does exactly this for every agent every tick.
void a_rewrite_in_place_is_not_a_teleport() {
    Pair pair;
    const KernelVec3 here = to_kernel(pair.position(pair.agent));
    const KernelQuat turned{0.0f, 0.7071068f, 0.0f, 0.7071068f};
    require(pair.server.server_set_entity_transform(pair.agent, here, turned));
    pair.step();
    require(pair.teleported(pair.agent) == nullptr);
}

// The AI's writes are never notices, even one that does move the agent: a
// position it read a tick ago is how it re-aims, not a jump it means.
void the_ais_writes_are_not_teleports() {
    Pair pair;
    const KernelVec3 nudged =
        to_kernel(pair.position(pair.agent) + glm::vec3{0.05f, 0.0f, 0.0f});
    require(pair.server.server_enqueue_entity_transform(
        KernelCommandSource_AI, pair.agent, nudged, kFacing));
    pair.step();
    require(pair.teleported(pair.agent) == nullptr);
}

}  // namespace

int main() {
    a_blink_reaches_the_client();
    a_server_placement_reaches_the_client();
    a_rewrite_in_place_is_not_a_teleport();
    the_ais_writes_are_not_teleports();
    std::printf("actor_teleport_end_to_end_test: PASS\n");
    return 0;
}
