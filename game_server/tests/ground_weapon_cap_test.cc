// How many weapons may lie on the ground (2026-12-12): past
// kMaxGroundWeaponsPerScene in one scene, the one that landed first goes.
//
// On a listen host with the shipped catalog. Only what a loadout gives counts:
// a map weapon (one the map laid out, or one tagged as a hold reward is) is
// neither counted nor removed, and other items are not weapons. Picked up and
// put down again, a weapon has just landed. Each scene slot has its own count.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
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

struct Harness {
    KernelHandle* kernel = nullptr;
    gs::GameServer* server = nullptr;
    std::array<KernelEvent, 4096> events{};

    void step(int count = 1) {
        for (int index = 0; index < count; ++index) {
            Kernel_Update(kernel, kTick);
            const std::uint32_t n = Kernel_PollEvents(
                kernel, events.data(), static_cast<std::uint32_t>(events.size()));
            for (std::uint32_t i = 0; i < n; ++i) server->handle_event(events[i]);
            server->tick(kTick);
        }
    }

    KernelItemInstanceView item(KernelItemInstanceId id) {
        KernelItemInstanceView view{};
        view.struct_size = sizeof(view);
        require(Kernel_GetItemInstance(kernel, id, &view));
        return view;
    }

    bool lies(KernelItemInstanceId id) {
        KernelItemInstanceView view{};
        view.struct_size = sizeof(view);
        return Kernel_GetItemInstance(kernel, id, &view) && view.terminal == 0u &&
            view.residency == KernelItemResidency_World;
    }

    KernelItemInstanceId lay(std::uint32_t item_template, const KernelVec3& at,
                             std::uint8_t tag = KERNEL_DROP_TAG_NONE) {
        KernelItemInstanceId id = 0;
        std::uint32_t prop = 0;
        require(Kernel_ServerCreateWorldItem(kernel, item_template, 1u, &at, &id, &prop));
        require(Kernel_ServerSetItemDropTag(kernel, id, tag));
        step(4);
        return id;
    }
};

}  // namespace

int main() {
    gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    // The shipped camp lays out no weapon, so this one puts a Jump staff there.
    gs::SceneItemConfig map_item{};
    map_item.item_template_ref = "stateful_weapon_jump";
    map_item.item_template_id = item_id(config, "stateful_weapon_jump");
    map_item.position = KernelVec3{-13.76f, 4.0f, -14.11f};
    config.scene_items.push_back(map_item);
    const std::uint32_t staff = item_id(config, "stateful_weapon_ice_spike");
    const std::uint32_t reward = item_id(config, "stateful_weapon_fire_ball");
    const std::uint32_t potion = item_id(config, "fungible_potion");
    constexpr std::size_t kCap = gs::kMaxGroundWeaponsPerScene;
    require(kCap == 16u);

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
    require(Kernel_StartListenServer(kernel, 8065));

    gs::GameServer server(kernel, config);
    require(server.preload_directors());
    Harness harness{kernel, &server};
    harness.step(30);
    KernelLocalPlayerInfo local{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local));

    // The Jump staff laid out by the map.
    KernelItemInstanceId map_staff = 0;
    {
        std::vector<KernelServerEntityState> props(512);
        for (KernelServerEntityState& state : props) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, KernelEntityType_Prop, props.data(), static_cast<std::uint32_t>(props.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            if (props[index].item_template_id == item_id(config, "stateful_weapon_jump")) {
                map_staff = props[index].item_instance_id;
            }
        }
    }
    require(map_staff != 0u);

    const auto spot = [](std::size_t index, float x = 0.0f) {
        return KernelVec3{x - 8.0f + static_cast<float>(index % 8u), 0.1f,
                          8.0f + static_cast<float>(index / 8u)};
    };

    // Tagged and not a weapon: both older than everything below.
    const KernelItemInstanceId tagged =
        harness.lay(reward, KernelVec3{-6.0f, 0.1f, 0.0f}, KERNEL_DROP_TAG_MAP_WEAPON);
    const KernelItemInstanceId bottle = harness.lay(potion, KernelVec3{-6.0f, 0.1f, 2.0f});

    // Up to the cap nothing goes.
    std::vector<KernelItemInstanceId> laid;
    for (std::size_t index = 0; index < kCap; ++index) {
        laid.push_back(harness.lay(staff, spot(index)));
    }
    for (const KernelItemInstanceId id : laid) require(harness.lies(id));

    // One more, and the first to land goes, prop and item; only it.
    const std::uint32_t first_prop = harness.item(laid[0]).prop_entity_id;
    laid.push_back(harness.lay(staff, spot(kCap)));
    require(!harness.lies(laid[0]));
    KernelServerEntityState gone{};
    gone.struct_size = sizeof(gone);
    require(!Kernel_ServerGetEntityState(kernel, first_prop, &gone));
    for (std::size_t index = 1; index < laid.size(); ++index) require(harness.lies(laid[index]));

    // Tagged ones land without pushing anything out.
    const KernelItemInstanceId late_reward =
        harness.lay(reward, KernelVec3{-6.0f, 0.1f, 4.0f}, KERNEL_DROP_TAG_MAP_WEAPON);
    require(harness.lies(laid[1]));

    // Another scene's ground is its own: nothing goes here or there.
    const float level_x = gs::scene_slot_offset(1u).x;
    const KernelItemInstanceId elsewhere = harness.lay(staff, spot(0, level_x));
    require(harness.lies(elsewhere));
    require(harness.lies(laid[1]));

    // The oldest left, taken up and dropped again by the player, has just
    // landed: the next out is the one after it. In hand it does not count.
    KernelInventoryContainerId weapons = 0;
    {
        KernelInventoryContainerView owned[2]{};
        for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
        const std::uint32_t count =
            Kernel_CopyOwnedInventoryContainers(kernel, local.player_net_id, owned, 2u);
        for (std::uint32_t index = 0; index < count; ++index) {
            if (owned[index].container_kind == KernelInventoryContainerKind_Weapons) {
                weapons = owned[index].inventory_container_id;
            }
        }
    }
    require(weapons != 0u);
    require(Kernel_ServerClearInventoryContainer(kernel, weapons));
    const auto request = [&](std::uint8_t action, KernelItemInstanceId id, std::uint32_t target,
                             KernelVec3 placement) {
        static std::uint64_t next_request = 1;
        KernelGameplayRequest ask{};
        ask.struct_size = sizeof(ask);
        ask.requester_peer = local.peer_id;
        ask.request_id = next_request++;
        ask.instigator_net_id = local.player_net_id;
        ask.domain_action = action;
        ask.selected_item_instance_id = id;
        ask.target_net_id = target;
        ask.requested_quantity = 1u;
        ask.placement_position = placement;
        require(Kernel_SubmitGameplayRequest(kernel, &ask));
        KernelGameplayRequestOutcome outcome{};
        outcome.struct_size = sizeof(outcome);
        require(Kernel_PollGameplayRequestOutcomes(kernel, &outcome, 1) == 1u);
        if (outcome.status != KernelGameplayRequestStatus_Committed) {
            std::fprintf(stderr, "request action=%u rejected reason=%u\n",
                         action, outcome.rejection_reason);
        }
        require(outcome.status == KernelGameplayRequestStatus_Committed);
        harness.step(4);
    };
    {
        const KernelVec3 beside{spot(1).x, 0.5f, spot(1).z - 1.0f};
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(kernel, local.player_net_id, &beside, &facing));
        harness.step(5);
    }
    request(KernelDomainAction_Pickup, laid[1], harness.item(laid[1]).prop_entity_id, {});
    require(harness.item(laid[1]).residency == KernelItemResidency_Inventory);
    // Straight back down, nothing having landed meanwhile: sixteen again, and
    // it is now the newest.
    request(KernelDomainAction_Place, laid[1], 0u,
            KernelVec3{spot(1).x, 0.1f, spot(1).z - 3.0f});
    require(harness.lies(laid[1]));
    require(harness.lies(laid[2]));
    laid.push_back(harness.lay(staff, KernelVec3{4.0f, 0.1f, 12.0f}));
    require(harness.lies(laid[1]));
    require(!harness.lies(laid[2]));
    // In hand it leaves room for one.
    request(KernelDomainAction_Pickup, laid[1], harness.item(laid[1]).prop_entity_id, {});
    laid.push_back(harness.lay(staff, KernelVec3{5.0f, 0.1f, 12.0f}));
    require(harness.lies(laid[3]));
    // Dropped by the player, it is the seventeenth: the oldest goes, not it.
    request(KernelDomainAction_Place, laid[1], 0u,
            KernelVec3{spot(1).x, 0.1f, spot(1).z - 3.0f});
    require(harness.lies(laid[1]));
    require(!harness.lies(laid[3]));
    require(harness.lies(laid[4]));

    // Through all of it, the exempt are where they were.
    for (const KernelItemInstanceId id : {map_staff, tagged, late_reward, bottle, elsewhere}) {
        require(harness.lies(id));
    }

    Kernel_Destroy(kernel);
    std::puts("ground_weapon_cap_test passed");
    return 0;
}
