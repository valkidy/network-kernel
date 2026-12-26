// Aim + T: a weapon lying on the initial camp's real ground is picked up from
// several metres away (issue 2026-12-11: every aimed pickup was refused for
// line of sight, because the sight line ran from the player's feet to where
// the staff rests and grazed the ground between them). Farther than the
// item's 18 m it is still refused.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;
constexpr std::uint32_t kStaffItem = 3046u;

std::filesystem::path catalog_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

struct Harness {
    KernelHandle* kernel = nullptr;
    gs::GameServer* server = nullptr;
    std::uint32_t player = 0;
    std::uint32_t peer = 0;
    std::uint64_t next_request = 1;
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

    KernelServerEntityState state_of(std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, net_id, &state));
        return state;
    }

    // Stands the player `distance` m from `at` back along the line to the
    // player spawn (open ground, clear of the camp at the origin), dropped
    // from over the ground there to settle on it.
    void stand_off(const KernelVec3& at, const KernelVec3& towards, float distance) {
        const float dx = towards.x - at.x;
        const float dz = towards.z - at.z;
        const float length = std::sqrt(dx * dx + dz * dz);
        require(length > 1.0f);
        const KernelVec3 position{
            at.x + dx / length * distance, at.y + 1.5f, at.z + dz / length * distance};
        const KernelQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &position, &rotation));
        step(30);
    }

    KernelGameplayRequestOutcome pickup(KernelItemInstanceId item, std::uint32_t target) {
        KernelGameplayRequest request{};
        request.struct_size = sizeof(request);
        request.requester_peer = peer;
        request.request_id = next_request++;
        request.instigator_net_id = player;
        request.domain_action = KernelDomainAction_Pickup;
        request.selected_item_instance_id = item;
        request.target_net_id = target;
        require(Kernel_SubmitGameplayRequest(kernel, &request));
        KernelGameplayRequestOutcome outcome{};
        outcome.struct_size = sizeof(outcome);
        require(Kernel_PollGameplayRequestOutcomes(kernel, &outcome, 1) == 1u);
        std::fprintf(stderr, "pickup status=%u rejection=%u\n",
                     outcome.status, outcome.rejection_reason);
        step(2);
        return outcome;
    }
};

}  // namespace

int main() {
    gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (catalog_root() / "gameplay_catalog.yaml").string());
    // The shipped camp lays out no weapon: a Teleport staff, which the player
    // does not start with, on the mound in its corner.
    gs::SceneItemConfig map_item{};
    map_item.item_template_ref = "stateful_weapon_teleport";
    map_item.item_template_id = kStaffItem;
    map_item.position = KernelVec3{-13.76f, 4.0f, -14.11f};
    config.scene_items.push_back(map_item);
    const std::vector<std::uint8_t> ground =
        read_file(catalog_root() / config.static_collision_scene.entry_path);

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
    scene_config.artifact_bytes = ground.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(ground.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartListenServer(kernel, 8074));

    gs::GameServer server(kernel, config);
    require(server.preload_directors());
    Harness harness{kernel, &server};
    harness.step(30);
    KernelLocalPlayerInfo local{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local));
    harness.player = local.player_net_id;
    harness.peer = local.peer_id;

    // The staff laid out on the mound.
    std::vector<KernelServerEntityState> props(512);
    for (KernelServerEntityState& state : props) state.struct_size = sizeof(state);
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel, KernelEntityType_Prop, props.data(), static_cast<std::uint32_t>(props.size()));
    KernelItemInstanceId staff = 0;
    std::uint32_t staff_prop = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (props[index].item_template_id == kStaffItem) {
            staff = props[index].item_instance_id;
            staff_prop = props[index].net_id;
        }
    }
    require(staff != 0 && staff_prop != 0);
    const KernelVec3 at = harness.state_of(staff_prop).position;
    require(config.player.has_spawn_position);
    // It lies on a 4 m mound; along +x is the camp's open ground below it.
    const KernelVec3 along{at.x + 10.0f, at.y, at.z};

    // 20 m: past the item's 18 m reach.
    harness.stand_off(at, along, 20.0f);
    require(harness.pickup(staff, staff_prop).rejection_reason ==
            KernelGameplayRequestRejection_OutOfRange);

    // 7 m off, from the foot of the mound: in reach and in sight.
    harness.stand_off(at, along, 7.0f);
    const KernelServerEntityState me = harness.state_of(harness.player);
    std::fprintf(stderr, "player (%.2f, %.2f, %.2f) staff (%.2f, %.2f, %.2f)\n",
                 me.position.x, me.position.y, me.position.z, at.x, at.y, at.z);
    require(harness.pickup(staff, staff_prop).status == KernelGameplayRequestStatus_Committed);

    Kernel_Destroy(kernel);
    std::puts("aimed_pickup_test passed");
    return 0;
}
