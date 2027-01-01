// The forest level's boss (49_gingerbread_warlord.yaml), the shipped game driven
// by its own AI on flat ground:
//   - at range it charges, and leaps while the charge cools down;
//   - the leap is up for 2.5 s, the last half second of it falling, comes down by where its target stood at
//     take-off, hits all round for 80 and throws outward, and is followed by
//     1.5 s on the spot;
//   - one who walks off as it leaves the ground is not hit;
//   - a charge into something solid staggers it for half a second.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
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
constexpr KernelQuat kIdentity{0.0f, 0.0f, 0.0f, 1.0f};
constexpr std::uint32_t kWarlord = 49u;
constexpr std::uint32_t kSlam = 4176u;
constexpr std::uint16_t kPlayerHp = 100u;

float flat(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

std::vector<std::uint8_t> read_ground_scene() {
    std::ifstream file(
        std::filesystem::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") /
            "game_server/gameplay_catalog/mesh_assets/jolt/plane_200x200.joltmesh",
        std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

struct World {
    World(const gs::GameServerGameplayConfig& config, const std::vector<std::uint8_t>& scene, std::uint16_t port)
        : config(config) {
        KernelConfig kernel_config{};
        kernel_config.mode = KernelMode_ListenServer;
        kernel_config.tick.server_tick_rate = 30;
        kernel_config.tick.snapshot_rate = 15;
        kernel_config.max_events = 4096;
        kernel_config.max_render_states = 512;
        kernel = Kernel_Create(&kernel_config);
        require(kernel != nullptr);
        KernelSessionRulesConfig rules{};
        rules.struct_size = sizeof(rules);
        rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
        require(Kernel_SetSessionRules(kernel, &rules));
        require(gs::load_kernel_gameplay_catalog(kernel, config));
        KernelStaticCollisionSceneConfig ground{};
        ground.struct_size = sizeof(ground);
        ground.artifact_bytes = scene.data();
        ground.artifact_size = static_cast<std::uint32_t>(scene.size());
        ground.scene_id = config.static_collision_scene.scene_id;
        ground.collider_id = config.static_collision_scene.collider_id;
        ground.collision_layer = config.static_collision_scene.collision_layer;
        require(Kernel_SetStaticCollisionScene(kernel, &ground));
        require(Kernel_StartListenServer(kernel, port));
        server = std::make_unique<gs::GameServer>(kernel, config);
        for (int tick = 0; tick < 30; ++tick) step();
        KernelLocalPlayerInfo local{};
        require(Kernel_GetLocalPlayerInfo(kernel, &local));
        player = local.player_net_id;
        boss = create(kWarlord, KernelVec3{60.0f, 0.0f, -60.0f});
    }
    ~World() {
        server.reset();
        Kernel_Destroy(kernel);
    }
    void step() {
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t n = Kernel_PollEvents(kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t i = 0; i < n; ++i) server->handle_event(events[i]);
        server->tick(kTickSeconds);
    }
    std::uint32_t create(std::uint32_t entity_template, const KernelVec3& at) {
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        info.entity_template_id = entity_template;
        info.position = at;
        info.rotation = kIdentity;
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &info, &net_id));
        return net_id;
    }
    KernelServerEntityState state(std::uint32_t net_id) {
        KernelServerEntityState out{};
        out.struct_size = sizeof(out);
        require(Kernel_ServerGetEntityState(kernel, net_id, &out));
        return out;
    }
    void put(const KernelVec3& at) { require(Kernel_ServerSetEntityTransform(kernel, player, &at, &kIdentity)); }
    void heal() { require(Kernel_ServerSetEntityHealth(kernel, player, kPlayerHp)); }

    const gs::GameServerGameplayConfig& config;
    KernelHandle* kernel = nullptr;
    std::unique_ptr<gs::GameServer> server;
    std::array<KernelEvent, 4096> events{};
    std::uint32_t player = 0;
    std::uint32_t boss = 0;
};

// The player is kept 10 m out on -x, where it looks. Returns once it has left
// the ground (true) or `most` ticks are over.
bool until_it_leaps(World& world, int most, int* charges) {
    bool was_charging = false;
    for (int tick = 0; tick < most; ++tick) {
        const KernelServerEntityState boss = world.state(world.boss);
        if ((boss.visual_flags & KERNEL_VISUAL_FLAG_LEAPING) != 0u) return true;
        const bool charging = (boss.visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
        if (charging && !was_charging) ++*charges;
        was_charging = charging;
        world.heal();
        if (!charging) {
            world.put(KernelVec3{boss.position.x - 10.0f, boss.position.y, boss.position.z});
        }
        world.step();
    }
    return false;
}

void the_leap_lands_by_its_target_and_throws(const gs::GameServerGameplayConfig& config, const std::vector<std::uint8_t>& scene) {
    World world(config, scene, 8471);
    int charges = 0;
    require(until_it_leaps(world, 30 * 30, &charges));
    const KernelVec3 from = world.state(world.boss).position;
    const KernelVec3 stood = world.state(world.player).position;
    world.heal();
    int airborne = 0;
    int rising = 0;
    float top = 0.0f;
    KernelServerEntityState boss = world.state(world.boss);
    while ((boss.visual_flags & KERNEL_VISUAL_FLAG_LEAPING) != 0u) {
        require(++airborne < 120);
        world.put(stood);
        world.step();
        boss = world.state(world.boss);
        if (boss.position.y - from.y > top + 0.01f) {
            top = boss.position.y - from.y;
            rising = airborne;
        }
    }
    const KernelVec3 landed = boss.position;
    int hit = -1;
    bool thrown = false;
    float moved = 0.0f, out = 0.0f;
    for (int tick = 0; tick < 44; ++tick) {
        world.step();
        const KernelServerEntityState target = world.state(world.player);
        if (hit < 0 && target.hp < kPlayerHp) {
            hit = tick;
            require(kPlayerHp - target.hp == 80);
        }
        thrown = thrown || (target.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) != 0u;
        moved = std::max(moved, flat(world.state(world.boss).position, landed));
        out = std::max(out, flat(target.position, landed));
    }
    std::printf("leap: after %d charges, %d ticks in the air and %d of them rising, %.1f m high, landed %.2f m from the player, hit %d ticks on, "
                "thrown %d to %.1f m, moved %.2f m in the 44 ticks after\n",
                charges, airborne, rising, top, flat(landed, stood), hit, thrown, out, moved);
    require(charges >= 1);
    require(airborne >= 72 && airborne <= 78);
    // Up for four fifths of it; the last steps of the rise are under 1 cm.
    require(rising >= 56 && rising <= 62);
    require(top > 7.3f && top < 8.3f);
    require(flat(landed, stood) < 1.5f && flat(from, landed) > 6.0f);
    require(hit >= 0 && hit <= 5 && thrown && out > flat(landed, stood) + 3.0f);
    require(moved < 0.1f);
}

void one_who_walks_off_is_not_hit(const gs::GameServerGameplayConfig& config, const std::vector<std::uint8_t>& scene) {
    World world(config, scene, 8472);
    int charges = 0;
    require(until_it_leaps(world, 30 * 30, &charges));
    world.heal();
    KernelVec3 at = world.state(world.player).position;
    // Half a second to see it, then a walk (4 m/s) to the side.
    for (int tick = 0; tick < 82; ++tick) {
        if (tick >= 15) at.z += 4.0f * kTickSeconds;
        world.put(at);
        world.step();
        require(world.state(world.player).hp == kPlayerHp);
    }
    std::printf("leap: a player walking since half a second in is %.1f m off, unhurt\n",
                flat(at, world.state(world.boss).position));
}

void a_wall_staggers_it(const gs::GameServerGameplayConfig& config, const std::vector<std::uint8_t>& scene) {
    World world(config, scene, 8475);
    std::uint32_t cone = 0;
    for (const auto& t : config.entity_templates)
        if (t.name == "king_ice_cone") cone = t.actor_template_id;
    require(cone != 0u);
    int stunned = 0, slams = 0;
    bool blocked = false;
    std::uint32_t swing = 0;
    // In reach first: it slams.
    for (int tick = 0; tick < 30 * 14; ++tick) {
        world.heal();
        const KernelServerEntityState boss = world.state(world.boss);
        if (boss.action.action_template_id == kSlam && boss.action.action_instance_id != swing) {
            swing = boss.action.action_instance_id;
            ++slams;
        }
        require((boss.visual_flags & KERNEL_VISUAL_FLAG_STAGGERED) == 0u);
        world.put(KernelVec3{boss.position.x - 2.8f, boss.position.y, boss.position.z});
        world.step();
    }
    require(slams >= 1);
    for (int tick = 0; tick < 30 * 20 && !(blocked && stunned > 0); ++tick) {
        world.heal();
        const KernelServerEntityState boss = world.state(world.boss);
        if (!blocked) world.put(KernelVec3{boss.position.x - 14.0f, boss.position.y, boss.position.z});
        if (!blocked && boss.animation_state == 2u) {
            blocked = true;
            world.create(cone, KernelVec3{boss.position.x - 5.0f, boss.position.y, boss.position.z});
        }
        world.step();
        while ((world.state(world.boss).visual_flags & KERNEL_VISUAL_FLAG_STAGGERED) != 0u) {
            require(++stunned < 60);
            world.step();
        }
    }
    std::printf("slams %d; charged into a cone %d, staggered %d ticks\n", slams, blocked, stunned);
    require(blocked && stunned >= 13 && stunned <= 17);
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    const std::vector<std::uint8_t> scene = read_ground_scene();
    the_leap_lands_by_its_target_and_throws(config, scene);
    one_who_walks_off_is_not_hit(config, scene);
    a_wall_staggers_it(config, scene);
    std::printf("gingerbread_warlord_test passed\n");
    return 0;
}
