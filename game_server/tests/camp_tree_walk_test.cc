// The initial camp with its giant tree (tools/camp/build_camp.py), on a real
// listen host and by player input: the road up the bank and the vine is one
// unbroken walk to the platform, everything that stands in the camp can be
// walked up to, and nobody gets out over the rim, from the platform included.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "engine/src/kernel/public/kernel_api.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_placement.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "camp_tree_walk_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

constexpr const char* kEntry = "gameplay_catalog.yaml";
constexpr std::uint16_t kPort = 8301;
constexpr float kDt = 1.0f / 30.0f;
// Where player_barriers stop a player: the 36 walls meet 17.12 m out, and the
// ground goes on to 17.5 m at the least.
constexpr float kRim = 17.2f;

// The way up, as the generator prints it.
constexpr KernelVec3 kWay[] = {
    {14.71f, 0.00f, 2.35f},
    {14.88f, 0.41f, -0.74f},
    {14.41f, 0.63f, -3.79f},
    {13.32f, 0.80f, -6.68f},
    {11.65f, 1.13f, -9.29f},
    {9.48f, 1.58f, -11.49f},
    {6.91f, 1.89f, -13.20f},
    {4.03f, 2.05f, -14.34f},
    {0.99f, 2.29f, -14.87f},
    {-2.10f, 2.72f, -14.75f},
    {-5.10f, 3.11f, -14.00f},
    {-7.88f, 3.32f, -12.64f},
    {-10.32f, 3.49f, -10.74f},
    {-12.32f, 3.85f, -8.38f},
    {-12.94f, 4.28f, -5.51f},
    {-11.62f, 4.87f, -2.79f},
    {-9.52f, 5.48f, -0.51f},
    {-6.81f, 6.08f, 0.90f},
    {-3.83f, 6.68f, 1.43f},
    {-0.75f, 7.28f, 1.29f},
    {2.38f, 7.90f, 1.34f},
    {5.39f, 8.50f, 0.78f},
    {8.06f, 9.10f, -0.66f},
    {10.09f, 9.70f, -2.91f},
    {11.11f, 10.31f, -5.86f},
    {10.78f, 10.90f, -8.82f},
    {9.01f, 11.51f, -11.34f},
    {6.53f, 12.10f, -13.06f},
    {3.61f, 12.72f, -14.14f},
    {0.49f, 13.33f, -14.36f},
    {-2.48f, 13.94f, -13.52f},
    {-4.99f, 14.55f, -11.71f},
    {-6.67f, 15.16f, -9.13f},
    {-7.13f, 15.78f, -6.02f},
    {-6.18f, 16.40f, -3.05f},
    {-4.58f, 16.74f, -0.39f},
    {-3.31f, 16.74f, 0.95f},
};
constexpr int kWayPoints = static_cast<int>(sizeof(kWay) / sizeof(kWay[0]));

struct Host {
    KernelHandle* kernel = nullptr;
    std::unique_ptr<gs::GameServer> server;
    std::uint32_t player = 0;
    std::uint32_t sequence = 1;

    void frame(float x, float z) {
        KernelPlayerInput input{};
        input.input_seq = sequence++;
        input.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
        input.move = KernelVec2{x, z};
        Kernel_SubmitPlayerInput(kernel, 1, &input);
        Kernel_Update(kernel, kDt);
        KernelEvent events[64];
        std::uint32_t count = 0;
        while ((count = Kernel_PollEvents(kernel, events, 64u)) != 0u) {
            for (std::uint32_t i = 0; i < count; ++i) server->handle_event(events[i]);
        }
        server->tick(kDt);
    }

    void frames(int n, float x = 0.0f, float z = 0.0f) {
        for (int i = 0; i < n; ++i) frame(x, z);
    }

    KernelVec3 at() const {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, player, &state));
        return state.position;
    }

    void teleport(const KernelVec3& to) {
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &to, &facing));
        frames(30);
    }

    // Straight to a place, until within `reach` metres of it on the plan.
    bool walk(const KernelVec3& to, float reach, float seconds) {
        for (float t = 0.0f; t < seconds; t += kDt) {
            const KernelVec3 p = at();
            const float dx = to.x - p.x, dz = to.z - p.z, d = std::sqrt(dx * dx + dz * dz);
            if (d < reach) return true;
            frame(dx / d, dz / d);
        }
        const KernelVec3 p = at();
        std::fprintf(stderr, "stopped at (%.2f, %.2f, %.2f) on the way to (%.2f, %.2f, %.2f)\n", p.x, p.y, p.z, to.x, to.y, to.z);
        return false;
    }
};

}  // namespace

int main() {
    std::ifstream in("game_server/gameplay_catalog_bundle/bundle.zip", std::ios::binary);
    require(in.good());
    const std::vector<std::uint8_t> bundle{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const auto size = static_cast<std::uint32_t>(bundle.size());
    gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_bundle_memory(bundle.data(), size, kEntry);
    require(config.start_scene == "initial_camp");
    const std::vector<std::uint8_t> scene =
        gs::load_gameplay_bundle_entry_bytes(bundle.data(), size, config.static_collision_scene.entry_path);
    std::string error;
    require(gs::finish_scene_placement(&config, gs::SceneGround{nullptr, scene}, &error));
    require(config.resolved_player_barriers.size() == 36u);

    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_ListenServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 1024;
    kernel_config.max_render_states = 2048;
    Host host;
    host.kernel = Kernel_Create(&kernel_config);
    require(host.kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(host.kernel, config));
    KernelStaticCollisionSceneConfig camp{};
    camp.struct_size = sizeof(camp);
    camp.artifact_bytes = scene.data();
    camp.artifact_size = static_cast<std::uint32_t>(scene.size());
    camp.scene_id = config.static_collision_scene.scene_id;
    camp.collider_id = config.static_collision_scene.collider_id;
    camp.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(host.kernel, &camp));
    require(gs::register_player_barriers(host.kernel, 0u, config));
    require(Kernel_StartListenServer(host.kernel, kPort));
    host.server = std::make_unique<gs::GameServer>(host.kernel, config);
    require(host.server->preload_directors());
    KernelLocalPlayerInfo local{};
    require(Kernel_GetLocalPlayerInfo(host.kernel, &local));
    host.player = local.player_net_id;
    host.frames(60);

    const KernelVec3 spawn = config.player.spawn_position;
    require(std::fabs(host.at().x - spawn.x) < 0.5f && std::fabs(host.at().z - spawn.z) < 0.5f);
    const float standing = host.at().y;  // the ground there is at 0
    require(std::fabs(standing) < 1.2f);

    // From the spawn, in a straight line, to all that stands in the camp.
    const struct { const char* name; KernelVec3 at; float reach; } places[] = {
        {"tent", {3.84f, 0.0f, -3.03f}, 2.4f},
        {"level terminal", {-12.74f, 0.0f, 9.93f}, 2.0f},
        {"network terminal", {-12.97f, 0.0f, -0.39f}, 2.0f},
        {"level gate", {2.35f, 0.0f, 15.01f}, 0.4f},
        {"arrival", {14.49f, 0.0f, 7.21f}, 0.4f},
        {"foot of the road", kWay[0], 0.4f},
    };
    for (const auto& place : places) {
        host.teleport(spawn);
        std::printf("to the %s\n", place.name);
        require(host.walk(place.at, place.reach, 12.0f));
    }

    // Up. A step off the road would show in the height long before the plan.
    float seconds = 0.0f;
    for (int i = 1; i < kWayPoints; ++i) {
        const std::uint32_t before = host.sequence;
        require(host.walk(kWay[i], 0.3f, 3.0f));
        seconds += static_cast<float>(host.sequence - before) * kDt;
        const float off = host.at().y - standing - kWay[i].y;
        if (std::fabs(off) > 0.45f) {
            std::fprintf(stderr, "%.2f m off the road's height at point %d (%.2f, %.2f)\n", off, i, kWay[i].x, kWay[i].z);
        }
        require(std::fabs(off) <= 0.45f);
    }
    const KernelVec3 platform = kWay[kWayPoints - 1];
    std::printf("up to the platform in %.1f s\n", seconds);
    require(seconds < 40.0f);

    // And back down, with the slope.
    for (int i = kWayPoints - 1; i >= 0; --i) require(host.walk(kWay[i], 0.3f, 3.0f));

    // Off the platform, whichever way: down inside the camp, never past the rim.
    for (int k = 0; k < 12; ++k) {
        const float angle = 6.2831853f * static_cast<float>(k) / 12.0f;
        const float x = std::cos(angle), z = std::sin(angle);
        host.teleport(KernelVec3{platform.x, platform.y + standing + 0.1f, platform.z});
        for (int i = 0; i < 240; ++i) {
            host.frame(x, z);
            const KernelVec3 p = host.at();
            if (std::hypot(p.x, p.z) >= kRim) std::fprintf(stderr, "out at (%.2f, %.2f, %.2f), %.2f m\n", p.x, p.y, p.z, std::hypot(p.x, p.z));
            require(std::hypot(p.x, p.z) < kRim);
            require(p.y > standing - 0.6f);
        }
    }
    // Nor from the ground, all round.
    for (int k = 0; k < 24; ++k) {
        const float angle = 6.2831853f * static_cast<float>(k) / 24.0f;
        host.teleport(KernelVec3{15.5f * std::cos(angle), 6.0f, 15.5f * std::sin(angle)});
        host.frames(90, std::cos(angle), std::sin(angle));
        const KernelVec3 p = host.at();
        require(std::hypot(p.x, p.z) < kRim);
        require(p.y > standing - 0.6f);
    }

    host.server.reset();
    Kernel_Destroy(host.kernel);
    std::printf("camp_tree_walk_test passed\n");
    return 0;
}
