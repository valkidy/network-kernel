// One actor on another's back (Kernel_ServerMountEntity): a gingerbread warrior
// on the gingerbread mount.
//
//   A  who may ride what;
//   B  the rider is in the seat every tick, turned with the mount, which its
//      body neither stops nor slows; a client draws it there, and names the
//      mount;
//   C  nothing that would move, root, slip or slow the rider lands on it; a
//      burn does; it is hit where it sits, and its stagger meter stays empty;
//   D  it blocks a player there, on the authority and in the prediction;
//   E  a mount that slips throws it: beside the mount, on the ground, down for
//      as long as was asked, then its own again;
//   F  so does one that is staggered, or destroyed.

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
constexpr std::uint16_t kPort = 8523;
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
    auto storage = network_example::game_server::build_kernel_gameplay_catalog(config);
    require(Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr));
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

KernelServerEntityState state_of(KernelHandle* server, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(server, net_id, &state));
    return state;
}

constexpr KernelVec3 kSeat{0.845f, 0.84f, 0.0f};
constexpr std::uint32_t kThrownTicks = 60u;

float distance(const KernelVec3& a, const KernelVec3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) +
                     (a.z - b.z) * (a.z - b.z));
}

// The seat, with the mount turned `yaw` about +y.
KernelVec3 seat_at(const KernelVec3& mount, float yaw) {
    return KernelVec3{mount.x + kSeat.x * std::cos(yaw) + kSeat.z * std::sin(yaw),
                      mount.y + kSeat.y,
                      mount.z - kSeat.x * std::sin(yaw) + kSeat.z * std::cos(yaw)};
}

}  // namespace

int main() {
    GameServerGameplayConfig config =
        network_example::game_server::default_game_server_gameplay_config();
    config.game_rules.clear();
    // Half a magazine staggers either on foot.
    for (auto& entity : config.entity_templates) {
        if (entity.name == "gingerbread_warrior" || entity.name == "gingerbread_mount") {
            entity.stagger.threshold = 60.0f;
        }
    }
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelSessionRulesConfig rules{};
    rules.struct_size = sizeof(rules);
    rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
    KernelHandle* server = make_engine(KernelMode_DedicatedServer, config, scene);
    set_ground(server, config, scene);
    require(Kernel_SetSessionRules(server, &rules));
    // Handles the join; not ticked once the actors are there, so no AI moves them.
    network_example::game_server::GameServer game_server(server, config);
    require(Kernel_StartDedicatedServer(server, kPort));
    KernelHandle* client = make_engine(KernelMode_Client, config, scene);
    require(Kernel_StartClient(client, ("127.0.0.1:" + std::to_string(kPort)).c_str()));
    set_ground(client, config, scene);

    KernelPlayerInput input{};
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    bool ai = true;
    std::uint32_t staggered = 0;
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
                for (std::uint32_t i = 0; i < count; ++i) {
                    if (events[i].type == KernelEventType_Staggered) staggered = events[i].net_id;
                    if (ai) game_server.handle_event(events[i]);
                }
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
    const auto spawn = [&](const char* name, KernelVec3 at) {
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = KernelEntityType_Actor;
        create.actor_type = KernelActorType_Agent;
        create.entity_template_id = entity_template_id_of(config, name);
        create.actor_template_id = create.entity_template_id;
        create.position = at;
        create.rotation = kIdentityRotation;
        std::uint32_t net_id = 0;
        require(create.entity_template_id != 0u);
        require(Kernel_ServerCreateEntity(server, &create, &net_id));
        return net_id;
    };
    const auto wait = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) frame([] {});
    };
    const auto place = [&](std::uint32_t net_id, KernelVec3 at, float yaw = 0.0f) {
        const KernelQuat turn{0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
        require(Kernel_ServerSetEntityTransform(server, net_id, &at, &turn));
    };
    std::uint32_t mount = spawn("gingerbread_mount", KernelVec3{0.0f, 0.0f, 0.0f});
    const std::uint32_t rider = spawn("gingerbread_warrior", KernelVec3{0.0f, 0.0f, 6.0f});
    const std::uint32_t other = spawn("gingerbread_warrior", KernelVec3{0.0f, 0.0f, 12.0f});
    place(player, KernelVec3{-12.0f, 0.0f, 0.0f});
    wait(30);

    // A.
    require(!Kernel_ServerMountEntity(nullptr, rider, mount, 0u));
    require(!Kernel_ServerMountEntity(server, player, mount, 0u));
    require(!Kernel_ServerMountEntity(server, mount, mount, 0u));
    require(!Kernel_ServerMountEntity(server, rider, other, 0u));  // no seat
    require(!Kernel_ServerMountEntity(
        server, rider, mount, KERNEL_MAX_KNOCKDOWN_RECOVERY_TICKS + 1u));
    require(Kernel_ServerMountEntity(server, rider, mount, kThrownTicks));
    require(!Kernel_ServerMountEntity(server, rider, mount, 0u));
    require(!Kernel_ServerMountEntity(server, other, mount, 0u));
    require(state_of(server, rider).carrier_entity_id == mount);

    // B. A quarter turn at a time, and moving: it covers what its speed says.
    // The rider's own velocity is written too, and does nothing.
    for (const float yaw : {0.0f, 1.5707963f, 3.1415927f}) {
        place(mount, KernelVec3{0.0f, 0.0f, 0.0f}, yaw);
        const KernelVec3 run{-5.0f, 0.0f, 0.0f};
        const KernelVec3 stray{0.0f, 0.0f, 3.0f};
        wait(2);
        const KernelVec3 from = state_of(server, mount).position;
        float worst = 0.0f;
        float drawn_worst = 0.0f;
        int drawn_count = 0;
        for (int i = 0; i < 30; ++i) {
            require(Kernel_ServerSetEntityVelocity(server, mount, &run));
            require(Kernel_ServerSetEntityVelocity(server, rider, &stray));
            frame([&] {
                worst = std::max(worst, distance(
                    state_of(server, rider).position,
                    seat_at(state_of(server, mount).position, yaw)));
                const auto on = drawn(client, rider);
                const auto under = drawn(client, mount);
                if (i < 15 || !on.has_value() || !under.has_value()) return;
                require(on->carrier_entity_id == mount);
                ++drawn_count;
                drawn_worst = std::max(
                    drawn_worst, distance(on->position, seat_at(under->position, yaw)));
            });
        }
        const float ran = from.x - state_of(server, mount).position.x;
        std::printf("yaw %.2f: ran %.2f m; rider off its seat by %.4f m, drawn %.4f m\n",
                    yaw, ran, worst, drawn_worst);
        require(std::fabs(ran - 5.0f) < 0.2f);
        require(worst < 0.001f);
        require(drawn_count > 20 && drawn_worst < 0.01f);
    }
    const KernelVec3 still{0.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityVelocity(server, mount, &still));
    place(mount, still);
    wait(30);

    // C.
    for (const char* refused : {"freeze", "paralysis", "slip", "water_bubble"}) {
        std::uint32_t status = 0;
        for (const auto& candidate : config.status_effect_templates) {
            if (candidate.name == refused) status = candidate.status_effect_id;
        }
        require(status != 0u);
        require(!Kernel_ServerApplyStatusEffect(server, rider, status, 0u));
    }
    std::uint32_t action = 100;
    // The muzzle is 1.0 m up and the player 6 m off, on the mount's flank.
    place(player, KernelVec3{kSeat.x, 0.0f, -6.0f});
    wait(30);
    const std::uint16_t rider_hp = state_of(server, rider).hp;
    const std::uint16_t mount_hp = state_of(server, mount).hp;
    input.aim_dir = KernelVec3{0.0f, 3.0f - 1.0f, 5.5f};
    input.action_intent =
        KernelActionIntent{++action, KernelActionBinding_PrimaryFire, 0u, 0u};
    for (int i = 0; i < 90; ++i) {
        input.action_input =
            KernelActionInput{action, static_cast<std::uint8_t>(i < 60 ? 1u : 0u), 0u, 0u};
        frame([] {});
    }
    input.action_input = KernelActionInput{};
    const int hurt = rider_hp - state_of(server, rider).hp;
    std::printf("shots at the rider: %d hp off it, %d off the mount\n", hurt,
                mount_hp - state_of(server, mount).hp);
    require(hurt > 60);  // its threshold
    require(staggered == 0u);
    require(mount_hp == state_of(server, mount).hp);
    require(state_of(server, rider).carrier_entity_id == mount);

    // D. Dropped on it from above. Falling free it would be past the rider's
    // head, 2.64 m up, in half a second.
    place(player, KernelVec3{kSeat.x, 3.4f, 0.0f});
    float apart = 0.0f;
    for (int i = 0; i < 18; ++i) {
        frame([&] {
            const KernelVec3 own = state_of(server, player).position;
            const auto shown = drawn(client, player);
            if (i > 8 && shown.has_value()) {
                apart = std::max(apart, std::fabs(shown->position.y - own.y));
            }
            // Never inside it: two capsules of 0.4 m and the player's own.
            const float beside = std::hypot(own.x - kSeat.x, own.z);
            require(own.y > 2.2f || beside > 0.5f);
        });
    }
    const KernelVec3 rested = state_of(server, player).position;
    std::printf("dropped on the rider: at %.2f %.2f %.2f, drawn %.2f m apart at most\n",
                rested.x, rested.y, rested.z, apart);
    require(rested.y > 2.4f || std::hypot(rested.x - kSeat.x, rested.z) > 0.5f);
    require(apart < 0.6f);
    place(player, KernelVec3{-12.0f, 0.0f, 0.0f});
    wait(20);

    // E and F. What a throw leaves: `throw_it` makes the mount let go.
    const auto expect_thrown = [&](const char* how, auto&& throw_it) {
        KernelVec3 under = state_of(server, mount).position;
        throw_it();
        int ticks = 0;
        for (; ticks < 60 && state_of(server, rider).carrier_entity_id != 0u; ++ticks) {
            frame([] {});
        }
        require(state_of(server, rider).carrier_entity_id == 0u);
        const KernelVec3 landed = state_of(server, rider).position;
        KernelServerEntityState left{};
        left.struct_size = sizeof(left);
        if (Kernel_ServerGetEntityState(server, mount, &left)) under = left.position;
        const float beside = std::hypot(landed.x - under.x, landed.z - under.z);
        std::printf("%s: thrown after %d ticks, %.2f m beside it, %.2f m up\n",
                    how, ticks, beside, landed.y);
        // Clear of its capsule (0.81 m) by its own (0.4 m).
        require(beside > 1.21f && beside < 3.0f);
        require(std::fabs(landed.y) < 0.1f);
        // Down, whatever its controller asks, for as long as was asked.
        const KernelVec3 walk{0.0f, 0.0f, landed.z > under.z ? 2.0f : -2.0f};
        int down = 0;
        for (; down < 120; ++down) {
            (void)Kernel_ServerSetEntityVelocity(server, rider, &walk);  // refused while down
            frame([] {});
            const KernelVec3 now = state_of(server, rider).position;
            if (std::hypot(now.x - landed.x, now.z - landed.z) > 0.03f) break;
        }
        std::printf("  up after %d ticks\n", down);
        require(down >= static_cast<int>(kThrownTicks) - 1 &&
                down <= static_cast<int>(kThrownTicks) + 3);
        require(Kernel_ServerSetEntityVelocity(server, rider, &still));
        wait(20);
        const auto shown = drawn(client, rider);
        require(shown.has_value() && shown->carrier_entity_id == 0u);
        require(distance(shown->position, state_of(server, rider).position) < 0.1f);
    };
    expect_thrown("slip", [&] {
        std::uint32_t slip = 0;
        for (const auto& candidate : config.status_effect_templates) {
            if (candidate.name == "slip") slip = candidate.status_effect_id;
        }
        require(Kernel_ServerApplyStatusEffect(server, mount, slip, 90u));
        // On its own feet: only that wears a slip's grip.
        KernelPlayerInput run{};
        run.move = KernelVec2{-1.0f, 0.0f};
        run.aim_dir = KernelVec3{-1.0f, 0.0f, 0.0f};
        for (int i = 0; i < 90 && state_of(server, rider).carrier_entity_id != 0u; ++i) {
            ++run.input_seq;
            require(Kernel_ServerSubmitEntityInput(server, mount, &run));
            frame([] {});
        }
    });
    require(Kernel_ServerDestroyEntity(server, mount, KernelDespawnReason_Destroyed));
    const auto remount = [&] {
        place(rider, KernelVec3{0.0f, 0.0f, 6.0f});
        mount = spawn("gingerbread_mount", KernelVec3{0.0f, 0.0f, 0.0f});
        wait(30);
        require(Kernel_ServerMountEntity(server, rider, mount, kThrownTicks));
        wait(10);
    };
    remount();
    expect_thrown("stagger", [&] {
        // A charge into a wall staggers on the spot; here, the player's fire.
        place(player, KernelVec3{-6.0f, 0.0f, 0.0f});
        wait(20);
        input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
        input.action_intent =
            KernelActionIntent{++action, KernelActionBinding_PrimaryFire, 0u, 0u};
        for (int i = 0; i < 150 && state_of(server, rider).carrier_entity_id != 0u; ++i) {
            input.action_input = KernelActionInput{action, 1u, 0u, 0u};
            frame([] {});
        }
        input.action_input = KernelActionInput{};
        require(staggered == mount);
    });
    require(Kernel_ServerDestroyEntity(server, mount, KernelDespawnReason_Destroyed));
    remount();
    expect_thrown("destroyed", [&] {
        require(Kernel_ServerDestroyEntity(server, mount, KernelDespawnReason_Destroyed));
    });

    Kernel_Destroy(client);
    Kernel_Destroy(server);
    std::puts("riding_test passed");
    return 0;
}
