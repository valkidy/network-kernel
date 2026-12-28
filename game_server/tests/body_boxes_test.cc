// An actor hit on boxes fixed to its body (KernelEntityTemplateDefinition::
// body_boxes), as a rig is hit on its bones: a tall head box ahead and a low
// rear box behind, on a gingerbread warrior given them for the test.
//
//   A  the authority and a client place the same two boxes, turned with the
//      actor;
//   B  a player walks into the rear box and is stopped at its side, where the
//      movement capsule is nowhere near; the client that predicts the walk
//      stops there too, and holds still;
//   C  a shot at the rear box hurts; a shot over it, inside the
//      bounds, does not;
//   D  a box outside the bounds is refused.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

using network_example::game_server::GameServerGameplayConfig;

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};
constexpr std::uint16_t kPort = 8487;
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
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>());
}

std::uint32_t entity_template_id_of(
    const GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& candidate : config.entity_templates) {
        if (candidate.name == name) {
            return candidate.actor_template_id;
        }
    }
    return 0;
}

constexpr float kHeadCenterZ = 0.623f;
constexpr float kRearCenterZ = -0.878f;
constexpr float kRearHalfWidth = 0.79f;

// The shipped catalog with the warrior hit on two boxes, `rear_z` behind it.
bool load_with_boxes(
    KernelHandle* kernel, const GameServerGameplayConfig& config, float rear_z) {
    auto storage = network_example::game_server::build_kernel_gameplay_catalog(config);
    KernelColliderTemplateDefinition bounds{};
    for (const auto& collider : storage.collider_templates) {
        if (collider.purpose_flags == KernelColliderPurpose_Bounds) bounds = collider;
    }
    require(bounds.template_id != 0u);
    bounds.template_id = 9901u;
    bounds.center = KernelVec3{0.0f, 1.05f, 0.0f};
    bounds.shape_params = KernelVec4{1.6f, 1.05f, 1.6f, 0.0f};
    storage.collider_templates.push_back(bounds);
    storage.definition.collider_templates = storage.collider_templates.data();
    storage.definition.collider_template_count =
        static_cast<std::uint32_t>(storage.collider_templates.size());
    const std::uint32_t warrior = entity_template_id_of(config, "gingerbread_warrior");
    bool found = false;
    for (KernelEntityTemplateDefinition& entity : storage.entity_templates) {
        if (entity.actor_template_id != warrior) continue;
        entity.collider_template_id = bounds.template_id;
        // The rewound shot's first test is this, which the config loader copies
        // from the bounds.
        entity.combat.hitbox_center = bounds.center;
        entity.combat.hitbox_half_extents = KernelVec3{1.6f, 1.05f, 1.6f};
        entity.body_box_count = 2u;
        entity.body_boxes[0] = KernelBodyBoxDefinition{
            {0.0f, 1.05f, kHeadCenterZ}, {0.95f, 1.05f, 0.8775f}, KERNEL_HIT_ZONE_UNSCALED, 0u};
        entity.body_boxes[1] = KernelBodyBoxDefinition{
            {0.0f, 0.75f, rear_z}, {kRearHalfWidth, 0.75f, 0.6225f}, KERNEL_HIT_ZONE_UNSCALED, 0u};
        found = true;
    }
    require(found);
    for (KernelActorTemplateDefinition& actor : storage.actor_templates) {
        if (actor.actor_template_id == warrior) actor.collider_template_id = bounds.template_id;
    }
    return Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr);
}

KernelHandle* make_engine(
    KernelMode mode,
    const GameServerGameplayConfig& config,
    const std::vector<std::uint8_t>& scene) {
    KernelConfig kernel_config{};
    kernel_config.mode = mode;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 256;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(load_with_boxes(kernel, config, kRearCenterZ));
    return kernel;
}

// A server registers its ground before it starts, a client after it connects
// and before its Welcome.
void set_ground(
    KernelHandle* kernel,
    const GameServerGameplayConfig& config,
    const std::vector<std::uint8_t>& scene) {
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
}


// As Unity's GameRunner reads them: rebuilt at an accumulated render time.
std::uint64_t g_render_time_us = 0;

std::optional<RenderEntityState> drawn(KernelHandle* client, std::uint32_t net_id) {
    std::array<RenderEntityState, 256> states{};
    const std::uint32_t count = Kernel_GetRenderStatesAtTime(
        client, g_render_time_us, states.data(), static_cast<std::uint32_t>(states.size()));
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].net_id == net_id) return states[index];
    }
    return std::nullopt;
}

std::vector<KernelColliderShapeView> boxes_of(KernelHandle* kernel, std::uint32_t net_id) {
    KernelColliderShapeQuery query{};
    query.struct_size = sizeof(query);
    query.entity_net_id = net_id;
    query.purpose_mask = KernelColliderPurpose_Limb;
    std::array<KernelColliderShapeView, 16> shapes{};
    const std::uint32_t count = Kernel_QueryColliderShapes(
        kernel, &query, shapes.data(), static_cast<std::uint32_t>(shapes.size()));
    std::vector<KernelColliderShapeView> found(shapes.begin(), shapes.begin() + count);
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return a.world_center.y > b.world_center.y;
    });
    return found;
}

KernelServerEntityState state_of(KernelHandle* server, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(server, net_id, &state));
    return state;
}

}  // namespace

int main() {
    GameServerGameplayConfig config =
        network_example::game_server::default_game_server_gameplay_config();
    config.game_rules.clear();
    // D: a box that reaches out of its bounds would be missed by a rewound
    // shot, so the catalog is refused rather than half working.
    {
        KernelConfig kernel_config{};
        kernel_config.mode = KernelMode_DedicatedServer;
        kernel_config.tick.server_tick_rate = 30;
        kernel_config.tick.snapshot_rate = 30;
        KernelHandle* kernel = Kernel_Create(&kernel_config);
        require(!load_with_boxes(kernel, config, -1.2f));
        Kernel_Destroy(kernel);
    }

    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelSessionRulesConfig rules{};
    rules.struct_size = sizeof(rules);
    rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
    KernelHandle* server = make_engine(KernelMode_DedicatedServer, config, scene);
    set_ground(server, config, scene);
    require(Kernel_SetSessionRules(server, &rules));
    // Handles the join; never ticked once the actor is there, so no AI moves it.
    network_example::game_server::GameServer game_server(server, config);
    // It loads the shipped catalog over ours.
    require(load_with_boxes(server, config, kRearCenterZ));
    require(Kernel_StartDedicatedServer(server, kPort));
    KernelHandle* client = make_engine(KernelMode_Client, config, scene);
    require(Kernel_StartClient(client, ("127.0.0.1:" + std::to_string(kPort)).c_str()));
    set_ground(client, config, scene);

    KernelPlayerInput input{};
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    bool ai = true;
    const auto frame = [&](auto&& sample) {
        for (int half = 0; half < 2; ++half) {
            ++input.input_seq;
            Kernel_SubmitPlayerInput(client, 0, &input);
            input.action_intent = KernelActionIntent{};
            Kernel_Update(client, kTickSeconds * 0.5f);
            g_render_time_us += static_cast<std::uint64_t>(kTickSeconds * 0.5f * 1000000.0f);
            std::array<KernelEvent, 256> events{};
            if (half == 1) {
                if (ai) game_server.tick(kTickSeconds);
                Kernel_Update(server, kTickSeconds);
                const std::uint32_t count = Kernel_PollEvents(server, events.data(), 256u);
                for (std::uint32_t i = 0; ai && i < count; ++i) game_server.handle_event(events[i]);
            }
            (void)Kernel_PollEvents(client, events.data(), 256u);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            sample();
        }
    };
    KernelLocalPlayerInfo info{};
    for (int attempt = 0; attempt < 600 && info.has_welcome == 0u; ++attempt) {
        frame([] {});
        require(Kernel_GetLocalPlayerInfo(client, &info));
    }
    require(info.has_welcome != 0u);
    for (int i = 0; i < 30; ++i) frame([] {});
    ai = false;
    const std::uint32_t player = info.player_net_id;

    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = KernelEntityType_Actor;
    create.actor_type = KernelActorType_Agent;
    create.entity_template_id = entity_template_id_of(config, "gingerbread_warrior");
    create.actor_template_id = create.entity_template_id;
    create.position = KernelVec3{0.0f, 0.0f, 0.0f};
    create.rotation = kIdentityRotation;
    std::uint32_t mount = 0;
    require(Kernel_ServerCreateEntity(server, &create, &mount));
    const KernelVec3 beside{-6.0f, 0.0f, kRearCenterZ - 0.2f};
    require(Kernel_ServerSetEntityTransform(server, player, &beside, &kIdentityRotation));
    for (int i = 0; i < 60; ++i) frame([] {});

    // A. Head ahead of the origin and rear behind it, on both sides; then a
    // quarter turn puts the head on +x.
    const auto expect_boxes = [&](float head_x, float head_z) {
        for (KernelHandle* kernel : {server, client}) {
            const auto boxes = boxes_of(kernel, mount);
            require(boxes.size() == 2u);
            for (const auto& box : boxes) {
                require((box.purpose_flags & KernelColliderPurpose_Hit) != 0u);
            }
            require(std::fabs(boxes[0].world_center.x - head_x) < 0.03f);
            require(std::fabs(boxes[0].world_center.z - head_z) < 0.03f);
            require(std::fabs(boxes[0].world_center.y - 1.05f) < 0.05f);
        }
    };
    expect_boxes(0.0f, kHeadCenterZ);
    const KernelVec3 origin{0.0f, 0.0f, 0.0f};
    const KernelQuat quarter{0.0f, 0.70710678f, 0.0f, 0.70710678f};
    require(Kernel_ServerSetEntityTransform(server, mount, &origin, &quarter));
    for (int i = 0; i < 30; ++i) frame([] {});
    expect_boxes(kHeadCenterZ, 0.0f);
    require(Kernel_ServerSetEntityTransform(server, mount, &origin, &kIdentityRotation));
    for (int i = 0; i < 30; ++i) frame([] {});

    // C first, from where it stands: a burst at 1.0 m, the muzzle's height,
    // meets the rear box; one that crosses it at 1.8 m passes over its 1.5 m.
    std::uint32_t action = 100;
    const auto shoot = [&](float at_height) {
        const std::uint16_t before = state_of(server, mount).hp;
        input.aim_dir = KernelVec3{6.0f - kRearHalfWidth, at_height - 1.0f, 0.0f};
        input.action_intent =
            KernelActionIntent{++action, KernelActionBinding_PrimaryFire, 0u, 0u};
        for (int i = 0; i < 30; ++i) {
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(i < 6 ? 1u : 0u), 0u, 0u};
            frame([] {});
        }
        input.action_input = KernelActionInput{};
        return before - state_of(server, mount).hp;
    };
    const int over = shoot(1.8f);
    const int into = shoot(1.0f);
    std::printf("shot over the rear box: %d hp, into it: %d hp\n", over, into);
    require(over == 0);
    require(into > 0);

    // B. Straight at the rear box's side.
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    input.move = KernelVec2{1.0f, 0.0f};
    float drawn_min = 1e9f;
    float drawn_max = -1e9f;
    for (int i = 0; i < 90; ++i) {
        frame([&] {
            const auto own = drawn(client, player);
            if (i < 60 || !own.has_value()) return;
            drawn_min = std::min<float>(drawn_min, own->position.x);
            drawn_max = std::max<float>(drawn_max, own->position.x);
        });
    }
    const KernelVec3 stopped = state_of(server, player).position;
    std::printf("stopped at x %.3f z %.3f; drawn %.3f..%.3f\n",
                stopped.x, stopped.z, drawn_min, drawn_max);
    require(stopped.x < -kRearHalfWidth - 0.2f && stopped.x > -kRearHalfWidth - 0.7f);
    require(drawn_max - drawn_min < 0.05f);
    require(std::fabs(drawn_min - stopped.x) < 0.1f);

    Kernel_Destroy(client);
    Kernel_Destroy(server);
    std::puts("body_boxes_test passed");
    return 0;
}
