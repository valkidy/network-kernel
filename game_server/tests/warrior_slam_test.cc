// The gingerbread warrior's slam (weapon 151, playtest 2026-12-28): it raises
// a hand for three seconds before it hits, so a player has time to leave, and
// stands open for a second after.
//
// The shipped game, headless, driven by the warrior's own AI. Per swing:
//  - a player who stays in front is hit once, on the commit tick, and thrown;
//  - one who walks off is not followed, nor charged at, until it is over;
//  - one who runs round it is turned after, and is hit where it stops;
//  - one who steps aside once the hand is coming down is missed.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <vector>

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

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr float kPi = 3.14159265f;
constexpr std::uint32_t kSlamAction = 4176u;
constexpr int kCommitTicks = 90;
constexpr int kLockTicks = 8;
constexpr int kSwingTicks = 120;
constexpr float kReach = 1.6f;
constexpr KernelQuat kIdentity{0.0f, 0.0f, 0.0f, 1.0f};

std::vector<std::uint8_t> read_ground_scene() {
    const std::filesystem::path path =
        std::filesystem::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") /
        "game_server" / "gameplay_catalog" / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

float horizontal(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

float yaw_degrees(const KernelQuat& q) {
    return std::atan2(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.y * q.y + q.x * q.x)) *
        180.0f / kPi;
}

float turned(float from, float to) {
    return std::fabs(std::remainder(to - from, 360.0f));
}

struct Result {
    int hits = 0;
    int hit_tick = -1;       // ticks into the swing
    int swing_ticks = 0;     // how long the action ran
    int next_swing = -1;     // ticks from this swing's start to the next
    float moved = 0.0f;      // the warrior, while it ran
    float turned = 0.0f;     // the warrior, over the whole swing
    float turned_locked = 0.0f;
    bool thrown = false;
    bool charged = false;
};

// Where the player is `tick` ticks into the swing: degrees round the warrior
// from where the swing began, and how far out.
struct Place {
    float degrees = 0.0f;
    float out = kReach;
};

Result run(
    const gs::GameServerGameplayConfig& config,
    const std::vector<std::uint8_t>& scene,
    std::uint16_t port,
    const char* name,
    const std::function<Place(int)>& place) {
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_ListenServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 4096;
    kernel_config.max_render_states = 512;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    KernelSessionRulesConfig rules{};
    rules.struct_size = sizeof(rules);
    rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
    require(Kernel_SetSessionRules(kernel, &rules));
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartListenServer(kernel, port));

    Result result;
    {
        gs::GameServer game_server(kernel, config);
        require(game_server.preload_directors());
        std::array<KernelEvent, 4096> events{};
        const auto step = [&]() {
            Kernel_Update(kernel, kTickSeconds);
            const std::uint32_t n = Kernel_PollEvents(
                kernel, events.data(), static_cast<std::uint32_t>(events.size()));
            for (std::uint32_t i = 0; i < n; ++i) game_server.handle_event(events[i]);
            game_server.tick(kTickSeconds);
        };
        for (int tick = 0; tick < 30 * 5; ++tick) step();
        KernelLocalPlayerInfo local{};
        require(Kernel_GetLocalPlayerInfo(kernel, &local));
        const std::uint32_t player = local.player_net_id;

        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_template_id = 29u;
        create.position = KernelVec3{-70.0f, 0.0f, -70.0f};
        create.rotation = kIdentity;
        std::uint32_t warrior = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &warrior));

        const auto state_of = [&](std::uint32_t id) {
            KernelServerEntityState state{};
            state.struct_size = sizeof(state);
            require(Kernel_ServerGetEntityState(kernel, id, &state));
            return state;
        };
        // Out on -x, where it looks, until it swings.
        float bearing = kPi;
        const auto put = [&](const Place& at) {
            const KernelVec3 centre = state_of(warrior).position;
            const float angle = bearing + at.degrees * kPi / 180.0f;
            const KernelVec3 spot{
                centre.x + at.out * std::cos(angle), centre.y, centre.z + at.out * std::sin(angle)};
            require(Kernel_ServerSetEntityTransform(kernel, player, &spot, &kIdentity));
        };
        const auto swinging = [&](const KernelServerEntityState& state) {
            return state.action.action_template_id == kSlamAction &&
                state.action.phase != KernelActionPhase_None;
        };
        KernelServerEntityState body = state_of(warrior);
        for (int tick = 0; tick < 30 * 12 && !swinging(body); ++tick) {
            put(Place{});
            step();
            body = state_of(warrior);
        }
        require(swinging(body));

        const std::uint32_t instance = body.action.action_instance_id;
        const KernelVec3 stood = body.position;
        const float faced = yaw_degrees(body.rotation);
        float locked_yaw = 0.0f;
        std::uint16_t hp = state_of(player).hp;
        bool hit = false;
        for (int tick = 1; tick < 30 * 9; ++tick) {
            if (!hit) put(place(tick));
            step();
            body = state_of(warrior);
            const KernelServerEntityState target = state_of(player);
            if (target.hp < hp) {
                ++result.hits;
                if (!hit) result.hit_tick = tick;
                hit = true;
            }
            hp = target.hp;
            const bool same = swinging(body) && body.action.action_instance_id == instance;
            if (same) {
                result.swing_ticks = tick;
                result.moved = std::max(result.moved, horizontal(body.position, stood));
                result.turned = std::max(result.turned, turned(faced, yaw_degrees(body.rotation)));
                result.charged = result.charged ||
                    (body.visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
                // Two ticks of slack: a turn asked for before the lock shows then.
                if (tick == kCommitTicks - kLockTicks + 2) locked_yaw = yaw_degrees(body.rotation);
                if (tick > kCommitTicks - kLockTicks + 2) {
                    result.turned_locked = std::max(
                        result.turned_locked, turned(locked_yaw, yaw_degrees(body.rotation)));
                }
            }
            result.thrown = result.thrown ||
                (hit && (target.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) != 0u);
            if (swinging(body) && !same) {
                result.next_swing = tick;
                break;
            }
            if (hit && tick > kSwingTicks + 5) break;
        }
    }
    Kernel_Destroy(kernel);
    std::printf(
        "%-10s hits %d at %d, swing ran %d, next at %d, moved %.3f m, turned %.0f deg "
        "(locked %.1f), thrown %d, charged %d\n",
        name, result.hits, result.hit_tick, result.swing_ticks, result.next_swing, result.moved,
        result.turned, result.turned_locked, result.thrown, result.charged);
    std::fflush(stdout);
    return result;
}

}  // namespace

int main() {
    const auto config = gs::default_game_server_gameplay_config();
    const std::vector<std::uint8_t> scene = read_ground_scene();

    const Result stays = run(config, scene, 8231, "stays", [](int) { return Place{}; });
    require(stays.hits == 1 && stays.thrown);
    // The hp lands a few ticks behind the commit.
    require(stays.hit_tick >= kCommitTicks - 1 && stays.hit_tick <= kCommitTicks + 4);
    require(std::abs(stays.swing_ticks - kSwingTicks) <= 2);
    require(stays.moved < 0.05f);

    // Off to 7 m, inside its charge band, a second in.
    const Result leaves = run(config, scene, 8232, "leaves", [](int tick) {
        return Place{0.0f, tick < 30 ? kReach : std::min(7.0f, kReach + 0.15f * (tick - 30))};
    });
    require(leaves.hits == 0 && !leaves.charged);
    require(leaves.moved < 0.05f);
    require(std::abs(leaves.swing_ticks - kSwingTicks) <= 2);

    const Result circles = run(config, scene, 8233, "circles", [](int tick) {
        return Place{3.0f * std::min(tick, 60), kReach};
    });
    require(circles.hits == 1 && circles.turned > 150.0f);

    // A quarter of the way round, started as the hand comes down.
    const Result steps = run(config, scene, 8234, "steps", [](int tick) {
        const int since = std::max(0, tick - (kCommitTicks - kLockTicks + 1));
        return Place{std::min(90.0f, 15.0f * since), kReach};
    });
    require(steps.hits == 0 && steps.turned_locked < 1.0f);
    require(steps.next_swing < 0 || steps.next_swing >= 150);
    return 0;
}
