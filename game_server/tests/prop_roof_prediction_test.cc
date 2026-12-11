// Standing on a prop, as the owner draws it.
//
// A listen host predicts its own player on a physics world of its own, as a
// client does. Only a client used to fill that world with the props it draws,
// so a host's prediction had no camp building under it: in Unity the player on
// the building's roof was drawn grounded and falling on alternate ticks (the
// prediction fell, the next snapshot put it back), and the landing animation
// replayed about once a second (issue_20261211_140256). Here the prediction
// falls through the building outright.
//
// The claims, for a client and for a listen host: dropped onto the camp
// building, the owner's drawn player ends up on its roof where the authority
// has it, and once landed is drawn grounded on every frame. Standing on the
// plane beside it is the control.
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
constexpr std::uint16_t kPort = 8473;  // and 8474 for the listen host
// A jump bigger than this between two drawn frames is a snap; anything
// between this and a walking step is a slide.
constexpr float kSnapMeters = 2.0f;
// Close enough to the server's position to call the drawing caught up. Not
// tighter: a remote body is drawn ~100 ms in the past, which for a player
// walking at 5 m/s is half a metre behind wherever the server has it now.
constexpr float kCaughtUpMeters = kSnapMeters;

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
    require(network_example::game_server::load_kernel_gameplay_catalog(
        kernel, config));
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


char flag_char(std::uint32_t flags) {
    return (flags & 0x10u) != 0u ? 'G' : (flags & 0x20u) != 0u ? 'F' : '-';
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

// The last second: the authority stands, and the owner draws it standing,
// at the authority's height, on every frame of it.
void expect_settled(const char* label, const std::string& server_flags,
                    const std::string& drawn_flags, float drawn_y,
                    KernelHandle* server, std::uint32_t player) {
    KernelServerEntityState s{};
    s.struct_size = sizeof(s);
    require(Kernel_ServerGetEntityState(server, player, &s));
    require(server_flags.substr(server_flags.size() - 30) == std::string(30, 'G'));
    require(drawn_flags.size() >= 60u);
    if (drawn_flags.substr(drawn_flags.size() - 60) != std::string(60, 'G')) {
        std::fprintf(stderr, "[%s] drawn ground contact not steady\n", label);
        std::abort();
    }
    if (std::fabs(drawn_y - s.position.y) > 0.05f) {
        std::fprintf(stderr, "[%s] drawn y %.3f, authority y %.3f\n", label, drawn_y, s.position.y);
        std::abort();
    }
}

void listen_host(const GameServerGameplayConfig& config, const std::vector<std::uint8_t>& scene) {
    KernelHandle* host = make_engine(KernelMode_ListenServer, config, scene);
    set_ground(host, config, scene);
    require(Kernel_StartListenServer(host, kPort + 1));
    GameServerGameplayConfig quiet = config;
    quiet.game_rules.clear();
    network_example::game_server::GameServer game_server(host, quiet);
    auto frame = [&](auto&& sample) {
        for (int half = 0; half < 2; ++half) {
            const KernelPlayerInput idle{};
            Kernel_SubmitPlayerInput(host, 0, &idle);
            if (half == 1) game_server.tick(kTickSeconds);
            Kernel_Update(host, kTickSeconds * 0.5f);
            g_render_time_us += static_cast<std::uint64_t>(kTickSeconds * 0.5f * 1000000.0f);
            std::array<KernelEvent, 256> events{};
            const std::uint32_t count = Kernel_PollEvents(host, events.data(), 256u);
            for (std::uint32_t e = 0; e < count; ++e) game_server.handle_event(events[e]);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            sample();
        }
    };
    for (int i = 0; i < 30; ++i) frame([] {});
    KernelLocalPlayerInfo info{};
    require(Kernel_GetLocalPlayerInfo(host, &info));
    const std::uint32_t player = info.player_net_id;
    require(player != 0u);
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_template_id = entity_template_id_of(config, "initial_camp");
    create.position = KernelVec3{0.0f, 0.0f, 0.0f};
    create.rotation = kIdentityRotation;
    std::uint32_t building = 0;
    require(Kernel_ServerCreateEntity(host, &create, &building));
    auto record = [&](const char* label, const KernelVec3& at) {
        require(Kernel_ServerSetEntityTransform(host, player, &at, &kIdentityRotation));
        std::string server_flags, drawn_flags;
        float last_y = 0.0f;
        for (int i = 0; i < 90; ++i) {
            frame([&] {
                const auto own = drawn(host, player);
                drawn_flags += own.has_value() ? flag_char(own->visual_flags) : '?';
                if (own.has_value()) last_y = own->position.y;
            });
            KernelServerEntityState s{};
            s.struct_size = sizeof(s);
            require(Kernel_ServerGetEntityState(host, player, &s));
            server_flags += flag_char(s.visual_flags);
        }
        std::printf("[listen %s] server (per tick):  %s\n", label, server_flags.c_str());
        std::printf("[listen %s] drawn (per frame):  %s  drawn y=%.3f\n", label, drawn_flags.c_str(), last_y);
        expect_settled(label, server_flags, drawn_flags, last_y, host, player);
    };
    record("ground", KernelVec3{10.0f, 0.5f, 0.0f});
    record("roof", KernelVec3{0.0f, 3.0f, 0.0f});
    Kernel_Destroy(host);
}

}  // namespace

int main() {
    const GameServerGameplayConfig config =
        network_example::game_server::default_game_server_gameplay_config();
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelHandle* server = make_engine(KernelMode_DedicatedServer, config, scene);
    set_ground(server, config, scene);
    GameServerGameplayConfig quiet = config;
    quiet.game_rules.clear();
    network_example::game_server::GameServer game_server(server, quiet);
    require(Kernel_StartDedicatedServer(server, kPort));
    KernelHandle* client = make_engine(KernelMode_Client, config, scene);
    require(Kernel_StartClient(client, ("127.0.0.1:" + std::to_string(kPort)).c_str()));
    set_ground(client, config, scene);

    auto drain = [&](KernelHandle* kernel, bool to_game_server) {
        std::array<KernelEvent, 256> events{};
        const std::uint32_t count = Kernel_PollEvents(kernel, events.data(), 256u);
        for (std::uint32_t i = 0; to_game_server && i < count; ++i) game_server.handle_event(events[i]);
    };
    // One server tick drawn at 60 fps.
    auto frame = [&](auto&& sample) {
        for (int half = 0; half < 2; ++half) {
            const KernelPlayerInput idle{};
            Kernel_SubmitPlayerInput(client, 0, &idle);
            Kernel_Update(client, kTickSeconds * 0.5f);
            g_render_time_us += static_cast<std::uint64_t>(kTickSeconds * 0.5f * 1000000.0f);
            if (half == 1) {
                game_server.tick(kTickSeconds);
                Kernel_Update(server, kTickSeconds);
                drain(server, true);
            }
            drain(client, false);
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
    const std::uint32_t player = info.player_net_id;

    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_template_id = entity_template_id_of(config, "initial_camp");
    create.position = KernelVec3{0.0f, 0.0f, 0.0f};
    create.rotation = kIdentityRotation;
    std::uint32_t building = 0;
    require(Kernel_ServerCreateEntity(server, &create, &building));

    const KernelVec3 ground{10.0f, 0.5f, 0.0f};
    require(Kernel_ServerSetEntityTransform(server, player, &ground, &kIdentityRotation));
    for (int i = 0; i < 60; ++i) frame([] {});

    auto record = [&](const char* label, const KernelVec3& at) {
        require(Kernel_ServerSetEntityTransform(server, player, &at, &kIdentityRotation));
        std::string server_flags, client_flags;
        float last_y = 0.0f;
        for (int i = 0; i < 90; ++i) {
            frame([&] {
                const auto own = drawn(client, player);
                client_flags += own.has_value() ? flag_char(own->visual_flags) : '?';
                if (own.has_value()) last_y = own->position.y;
            });
            KernelServerEntityState s{};
            s.struct_size = sizeof(s);
            require(Kernel_ServerGetEntityState(server, player, &s));
            server_flags += flag_char(s.visual_flags);
        }
        std::printf("[%s] server (per tick):  %s\n", label, server_flags.c_str());
        std::printf("[%s] client (per frame): %s  drawn y=%.3f\n", label, client_flags.c_str(), last_y);
        expect_settled(label, server_flags, client_flags, last_y, server, player);
    };
    record("ground", KernelVec3{10.0f, 0.5f, 0.0f});
    record("roof", KernelVec3{0.0f, 3.0f, 0.0f});
    Kernel_Destroy(client);
    Kernel_Destroy(server);
    listen_host(config, scene);
    return 0;
}
