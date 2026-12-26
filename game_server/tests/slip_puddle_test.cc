// The slip puddle end to end on the shipped catalog
// (docs/SLIP_SPRINT_STAMINA_PLAN.md P3, §4.5-4.6):
//
//   - a thrown shell spills slip_puddle where it lands;
//   - the puddle puts slip on everyone inside, the thrower included (Q6), and
//     keeps it on them for its 210 ticks, plus the status's 6 after; one
//     who leaves loses it on its own;
//   - on the puddle a sprint slips at once (the puddle's status is the
//     shipped one, so this is the P2 slip, reached through a throw);
//   - the gate: the puddle's strength is 1.0, the legged walkers, the drone
//     and the airship resist 1.0 or more, the player nothing, and every other
//     shipped force stays above 1.0 (read from the loaded catalog).
//
// The shooter throws the shell at its own feet, 2 m from the target, so both
// stand in the puddle.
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
constexpr std::uint8_t kLauncher = 129;  // throws the puddle, see below
constexpr std::uint8_t kFireBall = 25;
constexpr std::uint32_t kSlipId = 1009;
constexpr std::uint32_t kShooterPeer = 1;
constexpr std::uint32_t kTargetPeer = 2;

fs::path runfiles_catalog() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

// No shipped weapon spills the puddle since the Slip Flask was removed
// (2026-12-26), so the Grenade Launcher's shell -- a parabolic throw that bursts
// on whatever it hits -- is pointed at slip_puddle instead of its explosion.
gs::GameServerGameplayConfig catalog_with_puddle_shell() {
    gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (runfiles_catalog() / "gameplay_catalog.yaml").string());
    std::uint32_t puddle = 0;
    for (const auto& projectile : config.projectile_templates) {
        if (projectile.name == "slip_puddle") {
            puddle = projectile.definition.projectile_template_id;
        }
    }
    require(puddle != 0u);
    bool pointed = false;
    for (auto& projectile : config.projectile_templates) {
        if (projectile.name != "grenade_shell") continue;
        KernelActionTriggerDefinition& impact =
            projectile.definition.mechanics.projectile_impact_trigger;
        require(impact.action_count == 1u);
        require(impact.actions[0].action_type ==
                KernelEntityTriggerActionType_SpawnProjectile);
        impact.actions[0].spawn_projectile_template_id = puddle;
        impact.spawn_projectile_template_id = puddle;
        pointed = true;
    }
    require(pointed);
    return config;
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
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

// Whether `net_id` carries the slip status, as Kernel_QueryStatusEffects
// (the call the C# Kernel.QueryStatusEffects wraps) reports it.
bool has_slip(KernelHandle* kernel, std::uint32_t net_id) {
    KernelStatusEffectView views[8]{};
    const std::uint32_t count = Kernel_QueryStatusEffects(kernel, net_id, views, 8u);
    for (std::uint32_t index = 0; index < std::min<std::uint32_t>(count, 8u); ++index) {
        if (views[index].status_effect_id == kSlipId) return true;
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
    std::uint32_t release_action = 0;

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
        input.selected_weapon = kLauncher;
        return input;
    }

    void idle(int ticks) {
        for (int index = 0; index < ticks; ++index) {
            tick(idle_input({1.0f, 0.0f, 0.0f}), idle_input({-1.0f, 0.0f, 0.0f}));
        }
    }

    // One press of the shooter's launcher, thrown along `aim`.
    void shooter_throws(KernelVec3 aim) {
        const std::uint32_t action = 4000u + next_action++;
        for (int index = 0; index < 2; ++index) {
            KernelPlayerInput input = idle_input(aim);
            if (index == 0) {
                input.action_intent =
                    KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            }
            input.action_input = KernelActionInput{
                action, static_cast<std::uint8_t>(index == 0 ? 1u : 0u), 0u, 0u};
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

    // One tick of the target's input, the shooter idle; whether the target
    // was flagged slipping after it.
    bool target_tick(KernelVec2 move, bool sprint, bool fire = false) {
        KernelPlayerInput input = idle_input({-1.0f, 0.0f, 0.0f});
        input.move = move;
        if (sprint) input.buttons = InputButton_Sprint;
        // A press: held on its first tick, released on the next.
        if (fire) {
            const std::uint32_t action = 9000u + next_action++;
            input.action_intent =
                KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            input.action_input = KernelActionInput{action, 1u, 0u, 0u};
            release_action = action;
        } else if (release_action != 0u) {
            input.action_input = KernelActionInput{release_action, 0u, 0u, 0u};
            release_action = 0u;
        }
        tick(idle_input({1.0f, 0.0f, 0.0f}), input);
        return slipping();
    }

    bool slipping() const {
        return (state_of(kernel, target.net_id).visual_flags &
                KERNEL_VISUAL_FLAG_SLIPPING) != 0u;
    }

    KernelVec3 target_at() const { return state_of(kernel, target.net_id).position; }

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
    // Two weapons, slot 0 the launcher and slot 1 the fire ball, full.
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 2;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kLauncher;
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
    const gs::GameServerGameplayConfig config = catalog_with_puddle_shell();

    // The resistance gate, from the loaded catalog.
    const gs::ActorTemplateConfig* player =
        gs::find_actor_template(config, config.player.actor_template_id);
    require(player != nullptr && player->force_resistance < 1.0f);
    for (const std::uint32_t spared : {21u, 22u, 23u, 36u, 37u, 39u, 40u, 43u, 211u}) {
        const gs::ActorTemplateConfig* actor = gs::find_actor_template(config, spared);
        require(actor != nullptr);
        std::fprintf(stderr, "slip_puddle: template %u resists %.1f\n", spared,
                     actor->force_resistance);
        require(actor->force_resistance >= 1.0f);
    }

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
    require(Kernel_StartDedicatedServer(arena.kernel, 8100));

    // Away from the origin, where GameServer tests may put the camp.
    arena.shooter.net_id = spawn_player(
        arena.kernel, config, kShooterPeer, {20.0f, 1.0f, 20.0f}, {1.0f, 0.0f, 0.0f});
    arena.target.net_id = spawn_player(
        arena.kernel, config, kTargetPeer, {22.0f, 1.0f, 20.0f}, {-1.0f, 0.0f, 0.0f});
    arena.idle(30);
    require(!has_slip(arena.kernel, arena.shooter.net_id));
    require(!has_slip(arena.kernel, arena.target.net_id));
    const std::uint16_t ammo = state_of(arena.kernel, arena.shooter.net_id).ammo[0];

    // At the shooter's feet, a little toward the target.
    arena.shooter_throws({0.3f, -1.0f, 0.0f});
    int waited = 0;
    while (!has_slip(arena.kernel, arena.target.net_id) && waited < 60) {
        arena.idle(1);
        ++waited;
    }
    std::fprintf(stderr, "slip_puddle: target slipped %d ticks after the throw\n", waited);
    require(has_slip(arena.kernel, arena.target.net_id));
    require(state_of(arena.kernel, arena.shooter.net_id).ammo[0] == ammo - 1u);
    // The thrower too, friend and foe alike.
    arena.idle(5);
    require(has_slip(arena.kernel, arena.shooter.net_id));

    // On the puddle, past the grace: a sprint slips on its first tick.
    arena.idle(10);
    require(!arena.slipping());
    require(arena.target_tick({0.0f, 1.0f}, true));
    // Let the slip play out (slide + 15 down), then stand still back in it.
    int slipping = 1;
    while (arena.target_tick({0.0f, 0.0f}, false) && slipping < 200) ++slipping;
    std::fprintf(stderr, "slip_puddle: sprint slip held %d ticks\n", slipping);
    require(slipping > 15);
    // The slide (4 m at 6 m/s) took the target out of the 3.5 m puddle, and
    // off it the status lapses on its own.
    require(!has_slip(arena.kernel, arena.target.net_id));

    // The thrower never moved: the puddle keeps the status on it for the
    // puddle's lifetime, and it ends ~6 ticks after the puddle does (a
    // 15-tick status, as first shipped, ends past the bound).
    int held = waited + 2 + 5 + 10 + 1 + slipping;
    while (has_slip(arena.kernel, arena.shooter.net_id) && held < 400) {
        arena.idle(1);
        ++held;
    }
    std::fprintf(stderr, "slip_puddle: thrower's status held ~%d ticks from the throw\n", held);
    require(!has_slip(arena.kernel, arena.shooter.net_id));
    require(held >= 210 && held <= 210 + 6 + 5);

    std::puts("slip_puddle_test passed");
    return 0;
}
