// A player knocked back at the edge of a level stays on the map.
//
// forest_patrol_soak (2026-12-04) watched patrol knockback -- 11.4 m/s
// outward, 3 m/s up -- carry players off the edge of level_forest_216 (|z|
// 115-123 on a 216 m map), where there is no ground, and down. No level
// authored map_edge_barrier then. Here: level_forest_216 loaded the way
// GameServer::commit_scene loads it, a player 8 m inside the -z edge, and the
// same knockback the kernel's impulse handler leaves behind
// (actor_impulse_end_to_end_test's knock_back), again and again toward the
// edge. With the slot's barriers registered the player holds; with them left
// out (the control) it is carried off and falls, so the knockback does reach
// the edge and the walls are what stop it.
//
// Every standard and third-party header goes in before the `private` define.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <entt/entt.hpp>
#include <glm/glm.hpp>
#include "game_server/public/game_server_types.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_placement.h"
#include "game_server/src/scene_table.h"
#include "kernel/public/kernel_api.h"
#include "world/public/components.h"
#define private public
#include "kernel/src/kernel.h"
#undef private

namespace {

namespace gs = network_example::game_server;
namespace ne = network_example;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kDt = 1.0f / 30.0f;

struct KernelHandleLayout {
    std::unique_ptr<ne::KernelEngine> engine;
};

ne::KernelEngine& engine_of(KernelHandle* handle) {
    return *reinterpret_cast<KernelHandleLayout*>(handle)->engine;
}

std::vector<std::uint8_t> read_file(const char* path) {
    std::ifstream in(path, std::ios::binary);
    require(in.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// What the impulse handler leaves behind on an actor it knocks back.
void knock_back(ne::KernelEngine* server, ne::NetId net_id, const glm::vec3& velocity) {
    const std::optional<entt::entity> entity = server->world_.find_entity(net_id);
    require(entity.has_value());
    auto& registry = server->world_.registry();
    const std::uint32_t tick = server->current_tick();
    registry.get_or_emplace<ne::Velocity>(*entity).linear = velocity;
    registry.emplace_or_replace<ne::ImpulseLockout>(*entity, ne::ImpulseLockout{tick + 40u, tick});
    registry.get_or_emplace<ne::MovementState>(*entity).gravity = glm::vec3{0.0f, -9.81f, 0.0f};
    server->queue_actor_impulse(net_id, registry.get<ne::Transform>(*entity).position.y);
}

// Whether the knocked-back player fell off the map.
bool knocked_player_falls(const std::shared_ptr<const std::vector<std::uint8_t>>& bundle, std::uint16_t port,
    bool register_walls) {
    gs::SceneCatalogSource source;
    source.bundle = bundle;
    source.entry_path = "gameplay_catalog.yaml";
    source.seed_override = 1;
    const gs::PreparedScene prepared = gs::prepare_scene(source, "level_forest_216", 1u);
    if (!prepared.ok) std::fprintf(stderr, "%s\n", prepared.error.c_str());
    require(prepared.ok);
    const gs::GameServerGameplayConfig& config = prepared.config;
    const gs::KernelGameplayCatalogStorage storage = gs::build_kernel_gameplay_catalog(config);
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 1024;
    kernel_config.max_render_states = 512;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr));
    KernelStaticSceneSlotConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.slot = 1u;
    scene.artifact_bytes = prepared.collision_artifact.data();
    scene.artifact_size = static_cast<std::uint32_t>(prepared.collision_artifact.size());
    scene.scene_id = config.static_collision_scene.scene_id;
    scene.collider_id = config.static_collision_scene.collider_id + 1u;
    scene.collision_layer = config.static_collision_scene.collision_layer;
    scene.offset = config.scene_offset;
    require(Kernel_AddStaticSceneSlot(kernel, &scene));
    if (register_walls) require(gs::register_player_barriers(kernel, 1u, config));

    // 8 m inside the -z edge, on the ground.
    const float half_z = static_cast<float>(prepared.terrain_heights.samples_z - 1) * 0.15f;
    const float local_x = -39.4f, local_z = -(half_z - 8.0f);
    const float ground = gs::terrain_ground_height(prepared.terrain_heights, local_x, local_z);
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.position = KernelVec3{config.scene_offset.x + local_x, config.scene_offset.y + ground + 1.0f,
        config.scene_offset.z + local_z};
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t player = 0;
    require(Kernel_ServerCreateEntity(kernel, &create, &player));
    for (int i = 0; i < 30; ++i) Kernel_Update(kernel, kDt);
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, player, &state));
    const float start_y = state.position.y;
    // Grounded control: standing on the map before anything knocks it.
    require(start_y > config.scene_offset.y + ground - 1.0f && start_y < config.scene_offset.y + ground + 3.0f);

    ne::KernelEngine& engine = engine_of(kernel);
    bool fell = false;
    float farthest = 0.0f;
    // A knock every 1.5 s for 10 s, the patrol's 11.4 m/s outward and 3 up.
    for (int i = 0; i < 300 && !fell; ++i) {
        if (i % 45 == 0) knock_back(&engine, player, glm::vec3{0.0f, 3.0f, -11.4f});
        Kernel_Update(kernel, kDt);
        require(Kernel_ServerGetEntityState(kernel, player, &state));
        farthest = std::min(farthest, state.position.z - config.scene_offset.z);
        fell = state.position.y < start_y - 5.0f;
    }
    std::printf("walls %s: farthest z %.2f (map edge %.2f), %s\n", register_walls ? "on " : "off", farthest,
        -half_z, fell ? "fell off the map" : "held on the map");
    Kernel_Destroy(kernel);
    return fell;
}

}  // namespace

int main() {
    const auto bundle = std::make_shared<const std::vector<std::uint8_t>>(
        read_file("game_server/gameplay_catalog_bundle/bundle.zip"));
    // 8248-8249 are unused elsewhere (test-port-collisions).
    require(!knocked_player_falls(bundle, 8248, true));
    require(knocked_player_falls(bundle, 8249, false));
    std::printf("level_edge_knockback_test passed\n");
    return 0;
}
