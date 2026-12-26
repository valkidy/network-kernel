// A listen host's own fire prediction, when a weapon leaves its loadout.
//
// The host predicts its shots behind a cooldown kept per loadout slot, and the
// loadout is packed: a weapon that leaves moves those after it down one. The
// cooldown has to move with its weapon. It did not, so the weapon that took
// Call Lightning's slot took its 150 ticks with it: the host did not predict
// the start of its next action, and drew it late, off a snapshot.

#include <array>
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

std::filesystem::path catalog_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_ground_scene() {
    const std::filesystem::path path =
        catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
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

constexpr std::uint8_t kIceLance = 0;
constexpr std::uint8_t kCallLightning = 26;

struct Host {
    KernelHandle* kernel = nullptr;
    gs::GameServer* server = nullptr;
    std::uint32_t player = 0;
    KernelInventoryContainerId weapons = 0;
    std::uint32_t next_seq = 1;
    std::uint32_t next_action = 5000;
    std::array<KernelEvent, 4096> events{};

    // One tick with `weapon` in hand; `action` non-zero is a press or hold.
    void step(std::uint8_t weapon, std::uint32_t action = 0, bool press = false,
              bool held = false) {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.client_action_time_us = static_cast<std::uint64_t>(input.input_seq) * 33333u;
        input.aim_dir = KernelVec3{1.0f, -0.3f, 0.0f};
        input.selected_weapon = weapon;
        if (press) {
            input.action_intent =
                KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
        }
        if (action != 0u) {
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        }
        Kernel_SubmitPlayerInput(kernel, 1, &input);
        Kernel_Update(kernel, kTick);
        const std::uint32_t n = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t i = 0; i < n; ++i) server->handle_event(events[i]);
        server->tick(kTick);
    }

    std::uint8_t drawn_phase() {
        std::vector<RenderEntityState> states(512);
        const std::uint32_t count = Kernel_GetRenderStates(
            kernel, states.data(), static_cast<std::uint32_t>(states.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            if (states[index].net_id == player) return states[index].action.phase;
        }
        require(false);
        return 0;
    }

    KernelItemInstanceId give(std::uint32_t item_template) {
        KernelItemInstanceId id = 0;
        require(Kernel_ServerCreateInventoryItem(kernel, item_template, 1u, weapons, &id));
        return id;
    }

    std::uint16_t ammo() {
        KernelLocalWeaponState state{};
        state.struct_size = sizeof(state);
        require(Kernel_GetLocalWeaponState(kernel, &state));
        return state.ammo;
    }

    // Holds the trigger for `ticks` and returns how many of them drew an action.
    int fire_drawn(std::uint8_t weapon, int ticks) {
        const std::uint32_t action = next_action++;
        int drawn = 0;
        for (int index = 0; index < ticks; ++index) {
            step(weapon, action, index == 0, true);
            drawn += drawn_phase() != KernelActionPhase_None ? 1 : 0;
        }
        for (int index = 0; index < 10; ++index) step(weapon, action, false, false);
        return drawn;
    }
};

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config(100);
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_ListenServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 4096;
    kernel_config.max_render_states = 512;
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
    require(Kernel_StartListenServer(kernel, 8143));
    gs::GameServer server(kernel, config);
    KernelLocalPlayerInfo local{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local));
    Host host{kernel, &server, local.player_net_id};
    for (int index = 0; index < 30; ++index) host.step(kIceLance);
    // Onto this test's ground; the level's own spawn is past its edge.
    const KernelVec3 start{0.0f, 0.5f, 0.0f};
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(kernel, host.player, &start, &facing));
    for (int index = 0; index < 10; ++index) host.step(kIceLance);

    KernelInventoryContainerView owned[4]{};
    for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
    const std::uint32_t count =
        Kernel_CopyOwnedInventoryContainers(kernel, host.player, owned, 4u);
    for (std::uint32_t index = 0; index < count; ++index) {
        if (owned[index].container_kind == KernelInventoryContainerKind_Weapons) {
            host.weapons = owned[index].inventory_container_id;
        }
    }
    require(host.weapons != 0u);
    require(Kernel_ServerClearInventoryContainer(kernel, host.weapons));
    const KernelItemInstanceId lightning =
        host.give(item_id(config, "stateful_weapon_call_lightning"));
    host.give(item_id(config, "stateful_weapon_ice_lance"));

    // The control: the lance's shots are drawn, from its own slot.
    constexpr int kHold = 12;
    for (int index = 0; index < 5; ++index) host.step(kIceLance);
    // Every tick from the press on: a predicted start shows on the press's own.
    const int control = host.fire_drawn(kIceLance, kHold);
    std::printf("before: %d of %d ticks drawn\n", control, kHold);
    require(control == kHold);

    // One cast of Call Lightning, then it leaves and the lance takes its slot.
    const std::uint32_t cast = host.next_action++;
    for (int index = 0; index < 50; ++index) host.step(kCallLightning, cast, index == 0, true);
    require(host.ammo() == 1u);
    host.step(kCallLightning, cast, false, false);
    for (int index = 0; index < 20; ++index) host.step(kCallLightning);
    require(host.ammo() == 0u);
    const KernelVec3 at{3.0f, 0.1f, 3.0f};
    std::uint32_t prop = 0;
    require(Kernel_ServerDropInventoryItem(kernel, lightning, &at, &prop));

    host.step(kIceLance);
    const std::uint16_t before = host.ammo();
    const int drawn = host.fire_drawn(kIceLance, kHold);
    std::printf("after: %d of %d ticks drawn, %d rounds fired\n", drawn, kHold,
                before - host.ammo());
    require(host.ammo() < before);
    require(drawn == control);

    Kernel_Destroy(kernel);
    std::puts("listen_host_weapon_slot_gate_test passed");
    return 0;
}
