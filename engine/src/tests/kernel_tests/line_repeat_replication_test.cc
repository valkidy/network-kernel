// A line of spawns (KERNEL_ACTION_REPEAT_LAYOUT_LINE) from the server to a
// client's drawing of it: the client draws all six marks and all six blasts,
// each exactly where the server put it, on ground that rises under them.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <set>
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

constexpr std::uint32_t kRootTemplate = 40;
constexpr std::uint32_t kMarkTemplate = 41;
constexpr std::uint32_t kBlastTemplate = 42;
constexpr ne::PeerId kPeer = 1;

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

ne::RuntimeProjectileTemplate marker(std::uint32_t id, std::uint32_t lifetime) {
    ne::RuntimeProjectileTemplate value{};
    value.projectile_template_id = id;
    value.projectile_type = ne::ProjectileType::kStandard;
    value.sync_mode = ne::ProjectileSyncMode::kServerSnapshotOnly;
    value.damage_shape = ne::ProjectileDamageShape::kNone;
    value.speed = 0.0f;
    value.lifetime_ticks = lifetime;
    value.collision_mask = KERNEL_COLLISION_MASK_NONE;
    // None, as every shipped marker: it is still drawn.
    value.collider_template_id = 0;
    return value;
}

// Root (1 tick) -> six marks in a line, 3.5 m apart, 15 + 3i ticks -> a
// two-tick blast on each: the shipped Rolling Thunder. None is derived.
std::vector<ne::RuntimeProjectileTemplate> line_templates() {
    KernelActionTriggerDefinition trigger{};
    trigger.struct_size = sizeof(trigger);
    trigger.action_count = 1;
    KernelActionDefinition& action = trigger.actions[0];
    action.action_type = KernelEntityTriggerActionType_SpawnProjectile;
    action.spawn_projectile_template_id = kMarkTemplate;
    action.position_source = KernelEventVec3Source_Position;
    action.direction_source = KernelEventVec3Source_Direction;
    action.spawn_lifetime_ticks = 15;
    action.repeat_count_min = 6;
    action.repeat_count_max = 6;
    action.repeat_scatter_radius = 3.5f;
    action.repeat_stagger_lifetime_ticks = 18;
    action.repeat_layout = KERNEL_ACTION_REPEAT_LAYOUT_LINE;

    ne::RuntimeProjectileTemplate root = marker(kRootTemplate, 1);
    root.expired_binding = *ne::compile_action_trigger_definition(
        ne::TriggerEventType::kExpired, trigger);
    ne::RuntimeProjectileTemplate mark = marker(kMarkTemplate, 99);
    mark.expired_binding = ne::compile_spawn_projectile_binding(
        ne::TriggerEventType::kExpired, kBlastTemplate);
    ne::RuntimeProjectileTemplate blast{};
    blast.projectile_template_id = kBlastTemplate;
    blast.projectile_type = ne::ProjectileType::kAreaEffect;
    blast.sync_mode = ne::ProjectileSyncMode::kServerSnapshotOnly;
    blast.damage = 1;
    blast.damage_interval_ticks = 2;
    blast.lifetime_ticks = 2;
    blast.area_radius = 2.5f;
    blast.collision_mask = KERNEL_COLLISION_LAYER_HOSTILE_SIDE;
    blast.collider_template_id = 4;
    return {root, mark, blast};
}

// A stair rising 1 m every 3.5 m along +X, each step under one mark.
std::unique_ptr<ne::physics::PhysicsWorld> stair() {
    auto physics = std::make_unique<ne::physics::PhysicsWorld>();
    for (std::uint32_t step = 0; step < 8u; ++step) {
        ne::physics::CollisionObjectDescriptor slab;
        slab.identity = ne::physics::CollisionObjectIdentity{
            0, 900 + step, 0,
            ne::physics::CollisionObjectKind::kTerrain,
            ne::physics::CollisionLayer::kTerrain};
        slab.shape.type = ne::physics::CollisionShapeType::kBox;
        slab.shape.half_extents = glm::vec3{1.75f, 10.0f, 20.0f};
        slab.position = glm::vec3{
            3.5f * static_cast<float>(step), static_cast<float>(step) - 10.0f, 0.0f};
        std::string error;
        require(physics->upsert_object(slab, &error));
    }
    return physics;
}

void install(ne::KernelEngine* engine, ne::physics::PhysicsWorld* physics) {
    const std::vector<ne::RuntimeProjectileTemplate> templates = line_templates();
    engine->world_.set_projectile_templates(templates);
    engine->catalog_runtime_.projectile_templates = templates;
    ne::compute_derived_chain_ticks(&engine->catalog_runtime_.projectile_templates);
    engine->world_.set_collision_world(physics);
}

struct Piece {
    std::uint32_t template_id = 0;
    glm::vec3 position{0.0f};
};

}  // namespace

int main() {
    const auto server_ground = stair();
    const auto client_ground = stair();
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 15;
    config.max_events = 4096;
    config.max_render_states = 256;
    ne::KernelEngine server(config);
    ne::LoopbackTransport* server_link =
        attach_loopback(&server, KernelMode_DedicatedServer, 7950);
    install(&server, server_ground.get());
    config.mode = KernelMode_Client;
    ne::KernelEngine client(config);
    ne::LoopbackTransport* client_link =
        attach_loopback(&client, KernelMode_Client, 7951);
    install(&client, client_ground.get());

    const ne::NetId player = server.world_.spawn_player(kPeer, glm::vec3{0.0f});
    server.peer_sessions_.push_back(
        ne::KernelEngine::PeerSession{kPeer, player, 0, true, {}});
    const std::uint64_t tick_us = static_cast<std::uint64_t>(
        server.tick_loop_.fixed_delta_seconds() * 1000000.0f);

    std::map<ne::NetId, Piece> on_server;
    std::map<ne::NetId, Piece> on_client;
    const auto step = [&] {
        client.client_local_time_us_ += tick_us;
        server.simulate_tick();
        auto view = server.world_.registry()
                        .view<ne::NetworkIdentity, ne::ProjectileState, ne::Transform>();
        for (const entt::entity entity : view) {
            on_server[view.get<ne::NetworkIdentity>(entity).net_id] = Piece{
                view.get<ne::ProjectileState>(entity).projectile_template_id,
                view.get<ne::Transform>(entity).position};
        }
        ne::TransportEvent event;
        while (server_link->PollClientEvent(event)) {
            require(client_link->SendClient(
                event.peer, event.payload.data(),
                static_cast<std::uint32_t>(event.payload.size()),
                event.mode, event.channel));
        }
        client.poll_transport();
    };
    for (int index = 0; index < 8; ++index) {
        step();
    }
    client.local_player_net_id_ = player;
    client.local_client_peer_id_ = kPeer;

    require(ne::spawn_projectile_at(
        server.world_, *server.world_.find_projectile_template(kRootTemplate),
        kPeer, player, 0, 7001, glm::vec3{0.0f, 1.0f, 0.0f},
        glm::vec3{1.0f, 0.4f, 0.0f}, server.current_tick(),
        server.tick_loop_.fixed_delta_seconds(), nullptr));
    std::array<RenderEntityState, 96> states{};
    for (int index = 0; index < 60; ++index) {
        step();
        const std::uint32_t count = client.get_render_states_at_time(
            client.client_local_time_us_, states.data(),
            static_cast<std::uint32_t>(states.size()));
        require(count < states.size());
        for (std::uint32_t at = 0; at < count; ++at) {
            const RenderEntityState& state = states[at];
            if (state.template_id == kMarkTemplate ||
                state.template_id == kBlastTemplate) {
                // Never drawn anywhere but where it is on the server.
                const auto twin = on_server.find(state.net_id);
                require(twin != on_server.end());
                require(twin->second.template_id == state.template_id);
                const glm::vec3 drawn{
                    state.position.x, state.position.y, state.position.z};
                require(glm::length(twin->second.position - drawn) < 0.02f);
                on_client[state.net_id] = Piece{state.template_id, drawn};
            }
        }
    }
    int marks = 0;
    int blasts = 0;
    for (const auto& [net_id, piece] : on_client) {
        const int index = piece.template_id == kMarkTemplate ? ++marks : ++blasts;
        // In spawn order, each on its own step of the stair.
        const glm::vec3 expected{
            3.5f * static_cast<float>(index), static_cast<float>(index), 0.0f};
        require(glm::length(piece.position - expected) < 0.02f);
    }
    std::printf("client drew %d marks and %d blasts\n", marks, blasts);
    require(marks == 6 && blasts == 6);
    std::printf("line_repeat_replication_test passed\n");
    return 0;
}
