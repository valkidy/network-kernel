// Who cast a strike, as a client's render state tells it: the marker on the
// ground and the blast after it both name the cast (action_instance_id) and
// the caster's peer (owner_peer), for the local player's strike and an
// enemy's alike.
//
// A stationary marker is in no snapshot at all -- its reliable spawn record is
// all the client ever hears of it -- so this is a property of what the client
// keeps from that record, not of the snapshot layout.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/simulation.h"
#include "transport/public/loopback_transport.h"
#include "world/public/components.h"
#include "world/public/world.h"

#define private public
#include "kernel/src/kernel.h"
#undef private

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

constexpr std::uint32_t kMarkerTemplate = 78;
constexpr std::uint32_t kBlastTemplate = 79;
constexpr std::uint32_t kMarkerTicks = 45;
constexpr std::uint32_t kBlastTicks = 6;
// The peer a listen host's own player has, so also the hardest case for
// telling it from an enemy.
constexpr ne::PeerId kPeer = 1;
constexpr std::uint32_t kPlayerAction = 7001;
constexpr std::uint32_t kEnemyAction = 9;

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

// Ice Spike's shape: a mark that stands for 45 ticks, then one blast there.
std::vector<ne::RuntimeProjectileTemplate> strike_templates() {
    ne::RuntimeProjectileTemplate marker{};
    marker.projectile_template_id = kMarkerTemplate;
    marker.projectile_type = ne::ProjectileType::kStandard;
    marker.sync_mode = ne::ProjectileSyncMode::kServerSnapshotOnly;
    marker.damage_shape = ne::ProjectileDamageShape::kNone;
    marker.speed = 0.0f;
    marker.lifetime_ticks = kMarkerTicks;
    marker.collision_mask = KERNEL_COLLISION_MASK_NONE;
    marker.expired_binding = ne::compile_spawn_projectile_binding(
        ne::TriggerEventType::kExpired, kBlastTemplate);
    // Not a marker: this one is in the snapshots, in the compact section.
    ne::RuntimeProjectileTemplate blast{};
    blast.projectile_template_id = kBlastTemplate;
    blast.projectile_type = ne::ProjectileType::kAreaEffect;
    blast.sync_mode = ne::ProjectileSyncMode::kServerSnapshotOnly;
    blast.damage = 1;
    blast.damage_interval_ticks = 2;
    blast.lifetime_ticks = kBlastTicks;
    blast.area_radius = 2.5f;
    blast.collision_mask = KERNEL_COLLISION_LAYER_HOSTILE_SIDE;
    blast.collider_template_id = 4;
    return {marker, blast};
}

void install(ne::KernelEngine* engine, ne::physics::PhysicsWorld* physics) {
    const std::vector<ne::RuntimeProjectileTemplate> templates = strike_templates();
    engine->world_.set_projectile_templates(templates);
    engine->catalog_runtime_.projectile_templates = templates;
    ne::compute_derived_chain_ticks(&engine->catalog_runtime_.projectile_templates);
    engine->world_.set_collision_world(physics);
}

struct Seen {
    int marker_frames = 0;
    int blast_frames = 0;
};

}  // namespace

int main() {
    ne::physics::PhysicsWorld server_ground;
    ne::physics::PhysicsWorld client_ground;
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;
    config.max_events = 4096;
    config.max_render_states = 256;
    ne::KernelEngine server(config);
    ne::LoopbackTransport* server_link =
        attach_loopback(&server, KernelMode_DedicatedServer, 7960);
    install(&server, &server_ground);
    config.mode = KernelMode_Client;
    ne::KernelEngine client(config);
    ne::LoopbackTransport* client_link =
        attach_loopback(&client, KernelMode_Client, 7961);
    install(&client, &client_ground);

    const ne::NetId player = server.world_.spawn_player(kPeer, glm::vec3{0.0f});
    const ne::NetId enemy =
        server.world_.spawn_enemy(glm::vec3{12.0f, 0.0f, 0.0f});
    server.peer_sessions_.push_back(
        ne::KernelEngine::PeerSession{kPeer, player, 0, true, {}});
    const std::uint64_t tick_us = static_cast<std::uint64_t>(
        server.tick_loop_.fixed_delta_seconds() * 1000000.0f);

    int marker_records = 0;
    int blast_records = 0;
    const auto step = [&] {
        client.client_local_time_us_ += tick_us;
        server.simulate_tick();
        ne::TransportEvent event;
        while (server_link->PollClientEvent(event)) {
            require(client_link->SendClient(
                event.peer, event.payload.data(),
                static_cast<std::uint32_t>(event.payload.size()),
                event.mode, event.channel));
        }
        client.poll_transport();
        for (const ne::EntitySnapshot& entity :
             client.latest_client_snapshot_.entities) {
            for (const auto& replicated : client.client_replicated_entities_) {
                if (replicated.net_id != entity.net_id) {
                    continue;
                }
                marker_records +=
                    replicated.projectile_template_id == kMarkerTemplate;
                blast_records +=
                    replicated.projectile_template_id == kBlastTemplate;
            }
        }
    };
    for (int index = 0; index < 8; ++index) {
        step();
    }
    client.local_player_net_id_ = player;
    client.local_client_peer_id_ = kPeer;

    // Each as its caster's own commit spawns it: under the caster's peer.
    const auto cast = [&](ne::NetId caster, std::uint32_t action, float x) {
        const ne::PeerId peer =
            server.world_.registry()
                .get<ne::NetworkIdentity>(*server.world_.find_entity(caster))
                .owner_peer;
        require(ne::spawn_projectile_at(
            server.world_, *server.world_.find_projectile_template(kMarkerTemplate),
            peer, caster, 0, action, glm::vec3{x, 0.0f, 4.0f},
            glm::vec3{1.0f, 0.0f, 0.0f}, server.current_tick(),
            server.tick_loop_.fixed_delta_seconds(), nullptr));
    };
    cast(player, kPlayerAction, 2.0f);
    cast(enemy, kEnemyAction, 8.0f);

    Seen own;
    Seen hostile;
    std::array<RenderEntityState, 96> states{};
    for (int index = 0; index < 80; ++index) {
        step();
        const std::uint32_t count = client.get_render_states_at_time(
            client.client_local_time_us_, states.data(),
            static_cast<std::uint32_t>(states.size()));
        require(count < states.size());
        for (std::uint32_t at = 0; at < count; ++at) {
            const RenderEntityState& state = states[at];
            if (state.template_id != kMarkerTemplate &&
                state.template_id != kBlastTemplate) {
                continue;
            }
            const bool is_own = state.position.x < 5.0f;
            // Nobody's peer for an enemy: no player has it, a listen host's
            // own included.
            require(state.owner_peer == (is_own ? kPeer : 0u));
            require(state.action_instance_id ==
                    (is_own ? kPlayerAction : kEnemyAction));
            Seen& seen = is_own ? own : hostile;
            ++(state.template_id == kMarkerTemplate ? seen.marker_frames
                                                    : seen.blast_frames);
        }
    }
    std::printf(
        "own: marker %d frames, blast %d; enemy: marker %d, blast %d; "
        "snapshot records: marker %d, blast %d\n",
        own.marker_frames, own.blast_frames, hostile.marker_frames,
        hostile.blast_frames, marker_records, blast_records);
    require(own.marker_frames > 30 && hostile.marker_frames > 30);
    require(own.blast_frames > 0 && hostile.blast_frames > 0);
    // The marker was drawn from its spawn record alone; the blast was not.
    require(marker_records == 0);
    require(blast_records > 0);
    std::printf("strike_caster_render_state_test passed\n");
    return 0;
}
