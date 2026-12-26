// The freeze status end to end: the shipped status (1007), applied by a real
// hit, slows a player's walk to a quarter (speed x0.25) for its 180 ticks,
// then the walk is back to full speed. Each walk is measured over its last
// 20 ticks, past the start-up acceleration, against a free walk before the
// hit. The status is read with Kernel_QueryStatusEffects, the call C# wraps
// as Kernel.QueryStatusEffects.
//
// The hit is the water bubble staff's bullet with its status swapped for
// freeze in a copy of the shipped catalog (as paralysis_status_test does).
// Player one shoots; player two, 3 m away, is the one slowed.
//
// Every check uses require(), never assert(): -c opt compiles assert out along
// with the call inside it.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace {

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint8_t kWaterBubble = 17;
constexpr std::uint8_t kFireBall = 25;
constexpr std::uint32_t kFreezeId = 1007;
constexpr std::uint32_t kShooterPeer = 1;
constexpr std::uint32_t kTargetPeer = 2;

fs::path runfiles_catalog() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

std::string read_text(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// The shipped catalog with the water bubble bullet applying freeze.
gs::GameServerGameplayConfig freezing_catalog() {
    const char* tmp = std::getenv("TEST_TMPDIR");
    require(tmp != nullptr);
    const fs::path root = fs::path(tmp) / "freeze_catalog";
    fs::remove_all(root);
    fs::copy(runfiles_catalog(), root,
             fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    const fs::path bullet =
        root / "projectile_templates" / "31_projectile_water_bubble_spammer_bullet.yaml";
    std::string text = read_text(bullet);
    const std::string from = "status: water_bubble";
    const std::size_t at = text.find(from);
    require(at != std::string::npos);
    text.replace(at, from.size(), "status: freeze");
    // The copy's files are symlinks into the runfiles: drop the link first.
    fs::remove(bullet);
    std::ofstream(bullet, std::ios::binary) << text;
    return gs::load_gameplay_config_from_catalog_file((root / "gameplay_catalog.yaml").string());
}

KernelServerEntityState state_of(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state;
}

float horizontal_distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

// Whether `net_id` carries the freeze status, as Kernel_QueryStatusEffects
// (the call the C# Kernel.QueryStatusEffects wraps) reports it.
bool frozen(KernelHandle* kernel, std::uint32_t net_id) {
    KernelStatusEffectView views[8]{};
    const std::uint32_t count = Kernel_QueryStatusEffects(kernel, net_id, views, 8u);
    for (std::uint32_t index = 0; index < std::min<std::uint32_t>(count, 8u); ++index) {
        if (views[index].status_effect_id == kFreezeId) return true;
    }
    return false;
}

struct Player {
    std::uint32_t net_id = 0;
    std::uint32_t next_seq = 1;
};

struct Arena {
    KernelHandle* kernel = nullptr;
    Player shooter;
    Player target;
    std::uint32_t next_action = 1;

    ~Arena() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    void tick(const KernelPlayerInput& shooter_input, const KernelPlayerInput& target_input) {
        KernelPlayerInput a = shooter_input;
        a.input_seq = shooter.next_seq++;
        require(Kernel_ServerSubmitEntityInput(kernel, shooter.net_id, &a));
        KernelPlayerInput b = target_input;
        b.input_seq = target.next_seq++;
        require(Kernel_ServerSubmitEntityInput(kernel, target.net_id, &b));
        Kernel_Update(kernel, kTickSeconds);
    }

    static KernelPlayerInput idle_input(KernelVec3 aim) {
        KernelPlayerInput input{};
        input.aim_dir = aim;
        input.selected_weapon = kWaterBubble;
        return input;
    }

    void idle(int ticks) {
        for (int index = 0; index < ticks; ++index) {
            tick(idle_input({1.0f, 0.0f, 0.0f}), idle_input({-1.0f, 0.0f, 0.0f}));
        }
    }

    void shooter_fires(int held_ticks) {
        const std::uint32_t action = 4000u + next_action++;
        for (int index = 0; index <= held_ticks; ++index) {
            KernelPlayerInput input = idle_input({1.0f, 0.0f, 0.0f});
            if (index == 0) {
                input.action_intent =
                    KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            }
            input.action_input = KernelActionInput{
                action, static_cast<std::uint8_t>(index < held_ticks ? 1u : 0u), 0u, 0u};
            tick(input, idle_input({-1.0f, 0.0f, 0.0f}));
        }
    }

    // The target walks +x for `ticks`; the distance covered over the last
    // `measure` of them, so the start-up acceleration is left out.
    float target_walks(int ticks, int measure) {
        KernelVec3 from = state_of(kernel, target.net_id).position;
        for (int index = 0; index < ticks; ++index) {
            if (index == ticks - measure) from = state_of(kernel, target.net_id).position;
            KernelPlayerInput walk = idle_input({-1.0f, 0.0f, 0.0f});
            walk.move = KernelVec2{0.0f, -1.0f};
            tick(idle_input({1.0f, 0.0f, 0.0f}), walk);
        }
        return horizontal_distance(from, state_of(kernel, target.net_id).position);
    }

    void put_back(const KernelVec3& at) {
        const KernelServerEntityState state = state_of(kernel, target.net_id);
        require(Kernel_ServerSetEntityTransform(kernel, target.net_id, &at, &state.rotation));
        const KernelVec3 zero{0.0f, 0.0f, 0.0f};
        require(Kernel_ServerSetEntityVelocity(kernel, target.net_id, &zero));
    }
};

std::uint32_t spawn_player(
    KernelHandle* kernel,
    const gs::GameServerGameplayConfig& config,
    std::uint32_t peer,
    const KernelVec3& position,
    const KernelVec3& facing) {
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.owner_peer = peer;
    create.position = position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    (void)facing;
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
    require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, config.player.actor_template_id));
    // Two weapons, slot 0 the bubble staff and slot 1 the rocket, full.
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 2;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kWaterBubble;
    combat.weapon_ids[1] = kFireBall;
    for (std::uint8_t slot = 0; slot < 2; ++slot) {
        const KernelWeaponMechanicsDefinition& weapon =
            config.weapons.definitions[combat.weapon_ids[slot]];
        combat.ammo[slot] = weapon.magazine_size;
        combat.reserve_magazines[slot] = weapon.reserve_magazines;
        KernelWeaponMechanicsDefinition mechanics = weapon;
        require(Kernel_ServerSetEntityWeaponMechanics(kernel, net_id, &mechanics));
    }
    require(Kernel_ServerSetEntityCombatState(kernel, net_id, &combat));
    return net_id;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = freezing_catalog();
    std::uint32_t freeze_ticks = 0;
    for (const auto& status : config.status_effect_templates) {
        if (status.name == "freeze") freeze_ticks = status.duration_ticks;
    }
    require(freeze_ticks == 180u);

    const std::vector<std::uint8_t> scene =
        read_bytes(runfiles_catalog() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh");
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 2048;
    kernel_config.max_render_states = 64;
    Arena arena;
    arena.kernel = Kernel_Create(&kernel_config);
    require(arena.kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(arena.kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(arena.kernel, &scene_config));
    require(Kernel_StartDedicatedServer(arena.kernel, 8098));

    arena.shooter.net_id = spawn_player(
        arena.kernel, config, kShooterPeer, {0.0f, 1.0f, 0.0f}, {1.0f, 0.0f, 0.0f});
    arena.target.net_id = spawn_player(
        arena.kernel, config, kTargetPeer, {3.0f, 1.0f, 0.0f}, {-1.0f, 0.0f, 0.0f});
    arena.idle(30);
    const KernelVec3 home = state_of(arena.kernel, arena.target.net_id).position;
    require(!frozen(arena.kernel, arena.target.net_id));

    // Control: 30 ticks of walk, measured over the last 20.
    const float free_walk = arena.target_walks(30, 20);
    std::fprintf(stderr, "freeze: free walk %.3f m in 20 ticks\n", free_walk);
    require(free_walk > 1.0f);
    arena.put_back(home);
    arena.idle(15);

    // The hit: one bubble bullet from 3 m.
    arena.shooter_fires(1);
    int waited = 0;
    while (!frozen(arena.kernel, arena.target.net_id) && waited < 60) {
        arena.idle(1);
        ++waited;
    }
    require(frozen(arena.kernel, arena.target.net_id));
    std::fprintf(stderr, "freeze: frozen %d ticks after the shot\n", waited);
    // Let any push from the bullet settle before measuring.
    arena.idle(15);
    arena.put_back(home);
    arena.idle(5);
    int frozen_ticks = 20;

    // Frozen: the same walk covers a quarter of the distance (speed x0.25).
    const float frozen_walk = arena.target_walks(30, 20);
    frozen_ticks += 30;
    require(frozen(arena.kernel, arena.target.net_id));
    const float ratio = frozen_walk / free_walk;
    std::fprintf(stderr, "freeze: frozen walk %.3f m in 20 ticks, ratio %.3f\n",
                 frozen_walk, ratio);
    require(frozen_walk > 0.05f);  // slowed, not held
    require(ratio > 0.20f && ratio < 0.30f);

    // It ends with the status, and the speed comes back.
    while (frozen(arena.kernel, arena.target.net_id) && frozen_ticks < 260) {
        arena.idle(1);
        ++frozen_ticks;
    }
    std::fprintf(stderr, "freeze: thawed after ~%d ticks (status %u)\n",
                 frozen_ticks, freeze_ticks);
    require(!frozen(arena.kernel, arena.target.net_id));
    require(frozen_ticks >= static_cast<int>(freeze_ticks) - 25);
    require(frozen_ticks <= static_cast<int>(freeze_ticks) + 5);
    arena.put_back(home);
    arena.idle(5);
    const float after_walk = arena.target_walks(30, 20);
    std::fprintf(stderr, "freeze: walk after %.3f m in 20 ticks\n", after_walk);
    require(std::fabs(after_walk - free_walk) < 0.1f * free_walk);

    std::puts("freeze_status_test passed");
    return 0;
}
