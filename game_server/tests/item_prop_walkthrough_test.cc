// Items lying in the world are walked through (2026-12-11).
//
// A dropped staff or a potion is an item-backed prop. Its collider used to be
// a static obstacle like any prop's, so it stopped a player walking into it,
// while the client's prediction -- which leaves item props out of its world --
// walked straight on and was pulled back. Now movement passes through it. A
// prop that is not an item (the control) still stops the walk.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;

std::vector<std::uint8_t> read_ground_scene() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    const std::filesystem::path path = std::filesystem::path(test_srcdir) /
        test_workspace / "game_server" / "gameplay_catalog" / "mesh_assets" /
        "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t item_id(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const gs::ItemTemplateConfig& item : config.item_templates) {
        if (item.name == name) return item.definition.item_template_id;
    }
    require(false);
    return 0;
}

std::uint32_t entity_id(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const gs::EntityTemplateConfig& entity : config.entity_templates) {
        if (entity.name == name) return entity.actor_template_id;
    }
    require(false);
    return 0;
}

KernelServerEntityState state(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState out{};
    out.struct_size = sizeof(out);
    require(Kernel_ServerGetEntityState(kernel, net_id, &out));
    return out;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    const std::uint32_t staff_item = item_id(config, "stateful_weapon_jump");
    const std::uint32_t potion_item = item_id(config, "fungible_potion");
    const std::uint32_t plain_prop = entity_id(config, "collision_damage");

    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 2048;
    kernel_config.max_render_states = 128;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartDedicatedServer(kernel, 8063));
    const auto tick = [&](int count) {
        for (int index = 0; index < count; ++index) Kernel_Update(kernel, kTick);
    };

    // Three lanes along +x, 10 m apart, something lying 3 m ahead in each.
    const float lanes[3] = {0.0f, 10.0f, 20.0f};
    std::uint32_t players[3]{};
    for (int lane = 0; lane < 3; ++lane) {
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = gs::kEntityTypeActor;
        create.actor_type = gs::kActorTypePlayer;
        create.entity_template_id = config.player.actor_template_id;
        create.actor_template_id = config.player.actor_template_id;
        create.owner_peer = 7u + static_cast<std::uint32_t>(lane);
        create.position = KernelVec3{0.0f, 1.0f, lanes[lane]};
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerCreateEntity(kernel, &create, &players[lane]));
        require(Kernel_ServerSetEntityActorTemplate(
            kernel, players[lane], config.player.actor_template_id));
    }
    tick(30);

    const KernelVec3 staff_at{3.0f, 0.0f, lanes[0]};
    const KernelVec3 potion_at{3.0f, 0.0f, lanes[1]};
    KernelItemInstanceId staff = 0;
    KernelItemInstanceId potion = 0;
    std::uint32_t staff_prop = 0;
    std::uint32_t potion_prop = 0;
    require(Kernel_ServerCreateWorldItem(kernel, staff_item, 1, &staff_at, &staff, &staff_prop));
    require(Kernel_ServerCreateWorldItem(kernel, potion_item, 1, &potion_at, &potion, &potion_prop));
    std::uint32_t wall = 0;
    {
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = KernelEntityType_Prop;
        create.entity_template_id = plain_prop;
        create.position = KernelVec3{3.0f, 0.0f, lanes[2]};
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerCreateEntity(kernel, &create, &wall));
    }
    tick(5);

    std::uint32_t seq = 1;
    for (int step = 0; step < 60; ++step) {
        for (std::uint32_t player : players) {
            KernelPlayerInput input{};
            input.input_seq = seq;
            input.move = KernelVec2{1.0f, 0.0f};
            input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
            require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        }
        ++seq;
        tick(1);
    }

    const float staff_lane_x = state(kernel, players[0]).position.x;
    const float potion_lane_x = state(kernel, players[1]).position.x;
    const float wall_lane_x = state(kernel, players[2]).position.x;
    std::fprintf(stderr, "walked to x: staff %.2f potion %.2f plain prop %.2f\n",
                 staff_lane_x, potion_lane_x, wall_lane_x);
    // The control: a plain prop is still a wall.
    require(wall_lane_x < 3.0f);
    // The items are walked through, and are still lying there.
    require(staff_lane_x > 5.0f);
    require(potion_lane_x > 5.0f);
    require(state(kernel, staff_prop).net_id == staff_prop);
    require(state(kernel, potion_prop).net_id == potion_prop);

    Kernel_Destroy(kernel);
    return 0;
}
