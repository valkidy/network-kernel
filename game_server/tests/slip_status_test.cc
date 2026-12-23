// The slip status end to end (docs/SLIP_SPRINT_STAMINA_PLAN.md §4): the
// shipped status (1009), applied by a real hit, on the shipped player
// (run 4 m/s, sprint 6 m/s; action_slip_apply: run 3 m, fall 12 ticks, slide
// 7 m in 30 ticks, grace 6, recover 15, immune 30 ticks; ABI 116):
//
//   - standing still never slips;
//   - a run slips once it has asked for 3 m (23 ticks at 4 m/s), and carries
//     KERNEL_VISUAL_FLAG_SLIPPING from that tick;
//   - it spins on for 12 ticks and 1 m (SLIP_FALLING), then slides along the
//     run's direction whatever the stick says, 7 m slowing to a stop, then
//     is down for 15 ticks (SLIP_DOWN), then it is its own again;
//   - a weapon will not fire while it slips, and one held down since before
//     stops -- firing or still winding up -- and stays stopped once it is up,
//     until it is pressed again;
//   - up again, a sprint does not slip for 30 ticks;
//   - a sprint slips on its first tick, falls, and slides at the slide's own
//     speed (14 m/s at its fastest), not the sprint's;
//   - a slide off the edge of the ground falls on, its horizontal speed kept;
//   - once the status ends, a long run never slips.
//
// The hit is the water bubble staff's bullet with its status swapped for slip
// in a copy of the shipped catalog (as freeze_status_test does), and the
// slip's 6 ticks raised to 900 there so one hit covers every phase. Player
// one shoots; player two, 3 m away, is the one that slips.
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
constexpr std::uint8_t kRocket = 3;
constexpr std::uint8_t kIceLance = 0;    // fires on while held
constexpr std::uint8_t kBeamRifle = 5;   // winds up 45 ticks while held
constexpr std::uint32_t kSlipId = 1009;
constexpr std::uint32_t kSlipTicks = 900;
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

void replace_once(std::string& text, const std::string& from, const std::string& to) {
    const std::size_t at = text.find(from);
    require(at != std::string::npos);
    text.replace(at, from.size(), to);
}

// The copy's files are symlinks into the runfiles: drop the link first.
void rewrite(const fs::path& path, const std::string& text) {
    fs::remove(path);
    std::ofstream(path, std::ios::binary) << text;
}

// The shipped catalog with the water bubble bullet applying slip, and slip
// lasting kSlipTicks.
gs::GameServerGameplayConfig slipping_catalog() {
    const char* tmp = std::getenv("TEST_TMPDIR");
    require(tmp != nullptr);
    const fs::path root = fs::path(tmp) / "slip_catalog";
    fs::remove_all(root);
    fs::copy(runfiles_catalog(), root,
             fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    const fs::path bullet =
        root / "projectile_templates" / "31_projectile_water_bubble_spammer_bullet.yaml";
    std::string text = read_text(bullet);
    replace_once(text, "status: water_bubble", "status: slip");
    rewrite(bullet, text);
    const fs::path status = root / "status_effect_templates" / "1009_status_effect_slip.yaml";
    text = read_text(status);
    replace_once(text, "duration_ticks: 6", "duration_ticks: " + std::to_string(kSlipTicks));
    rewrite(status, text);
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

    // As target_tick, the trigger of `weapon` held under `action`.
    bool target_holds(std::uint8_t weapon, std::uint32_t action, KernelVec2 move) {
        KernelPlayerInput input = idle_input({-1.0f, 0.0f, 0.0f});
        input.move = move;
        input.selected_weapon = weapon;
        input.action_intent =
            KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
        input.action_input = KernelActionInput{action, 1u, 0u, 0u};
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
    // Two weapons, slot 0 the bubble staff and slot 1 the rocket, full.
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 2;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kWaterBubble;
    combat.weapon_ids[1] = kRocket;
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
    const gs::GameServerGameplayConfig config = slipping_catalog();
    std::uint32_t slip_ticks = 0;
    for (const auto& status : config.status_effect_templates) {
        if (status.name == "slip") slip_ticks = status.duration_ticks;
    }
    require(slip_ticks == kSlipTicks);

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
    require(Kernel_StartDedicatedServer(arena.kernel, 8096));

    arena.shooter.net_id = spawn_player(
        arena.kernel, config, kShooterPeer, {0.0f, 1.0f, 0.0f}, {1.0f, 0.0f, 0.0f});
    arena.target.net_id = spawn_player(
        arena.kernel, config, kTargetPeer, {3.0f, 1.0f, 0.0f}, {-1.0f, 0.0f, 0.0f});
    arena.idle(30);
    const KernelVec3 home = arena.target_at();
    require(!has_slip(arena.kernel, arena.target.net_id));

    // Control: free, the target's shot spends a round.
    const std::uint16_t ammo_free = state_of(arena.kernel, arena.target.net_id).ammo[0];
    arena.target_tick({0.0f, 0.0f}, false, true);
    arena.target_tick({0.0f, 0.0f}, false);
    arena.idle(30);
    const std::uint16_t ammo_fired = state_of(arena.kernel, arena.target.net_id).ammo[0];
    std::fprintf(stderr, "slip: free shot ammo %u -> %u\n", ammo_free, ammo_fired);
    require(ammo_fired < ammo_free);

    // The hit.
    arena.shooter_fires(1);
    int waited = 0;
    while (!has_slip(arena.kernel, arena.target.net_id) && waited < 60) {
        arena.idle(1);
        ++waited;
    }
    require(has_slip(arena.kernel, arena.target.net_id));
    // Past the grace, and any push from the bullet settled.
    arena.idle(15);
    arena.put_back(home);
    arena.idle(5);

    // Standing still: no slip.
    for (int index = 0; index < 30; ++index) require(!arena.target_tick({0.0f, 0.0f}, false));

    // Run forward (-z): slips on the tick its asked-for distance reaches 3 m.
    const KernelVec2 forward{0.0f, -1.0f};
    const KernelVec2 back{0.0f, 1.0f};
    int ran = 0;
    while (!arena.target_tick(forward, false) && ran < 100) ++ran;
    ++ran;
    std::fprintf(stderr, "slip: a run slipped on its tick %d\n", ran);
    require(ran == 23);
    KernelVec3 slide_from = arena.target_at();

    // Sliding, the stick held the other way: it goes on forward, then is down.
    // The weapon will not fire meanwhile.
    const std::uint16_t ammo_before = state_of(arena.kernel, arena.target.net_id).ammo[0];
    // The trigger tick itself is the fall's first.
    require((state_of(arena.kernel, arena.target.net_id).visual_flags &
             KERNEL_VISUAL_FLAG_SLIP_FALLING) != 0u);
    int locked = 1;
    int falling_ticks = 1;
    int down_ticks = 0;
    float fall_moved = 0.0f;
    float farthest = -slide_from.z;
    float back_step = 0.0f;
    while (arena.target_tick(back, false, locked == 5) && locked < 200) {
        const KernelVec3 at = arena.target_at();
        const std::uint32_t flags = state_of(arena.kernel, arena.target.net_id).visual_flags;
        if ((flags & KERNEL_VISUAL_FLAG_SLIP_FALLING) != 0u) {
            ++falling_ticks;
            fall_moved = std::max(fall_moved, horizontal_distance(slide_from, at));
        }
        if ((flags & KERNEL_VISUAL_FLAG_SLIP_DOWN) != 0u) {
            ++down_ticks;
        }
        back_step = std::max(back_step, farthest + at.z);
        farthest = std::max(farthest, -at.z);
        ++locked;
    }
    const float slide = farthest + slide_from.z - fall_moved;
    std::fprintf(stderr, "slip: fell %d ticks (moved %.4f m), slid %.3f m, down %d "
                 "ticks, held %d ticks, back step %.4f m\n",
                 falling_ticks, fall_moved, slide, down_ticks, locked, back_step);
    require(state_of(arena.kernel, arena.target.net_id).ammo[0] == ammo_before);
    require(back_step < 0.01f);  // the stick moved nothing
    require(falling_ticks == 12);
    // The trigger tick's 0.13 m is before slide_from.
    require(fall_moved > 0.8f && fall_moved < 1.05f);
    // 7 m in all; the last step may overshoot a little.
    require(slide > 6.9f && slide < 7.05f);
    // The last slide tick's step already reads as down.
    require(down_ticks >= 15 && down_ticks <= 16);
    // 12 of fall, 30 of slide and 15 down, give or take the ends.
    require(locked >= 55 && locked <= 58);
    // Its own again: the stick moves it back.
    const KernelVec3 free_at = arena.target_at();
    require(!arena.target_tick(back, false));
    arena.target_tick(back, false);
    require(arena.target_at().z > free_at.z + 0.05f);

    // Up again: immune. A sprint, which would slip at once, does not for the
    // rest of the 30 ticks (two of them spent above).
    arena.put_back(home);
    for (int index = 0; index < 25; ++index) require(!arena.target_tick(forward, true));

    // Sprint: slips on its first tick once the immunity is over, spins
    // on for the run's own 1 m, then slides at the slide's own speed.
    arena.put_back(home);
    arena.idle(10);
    require(arena.target_tick(forward, true));
    slide_from = arena.target_at();
    for (int index = 0; index < 11; ++index) arena.target_tick(back, false);
    const float sprint_spin = horizontal_distance(slide_from, arena.target_at());
    require(sprint_spin > 0.8f && sprint_spin < 1.05f);
    // From 1 m/s up over 4 ticks, not at once; fastest on the fifth.
    float sprint_first = 0.0f;
    float sprint_step = 0.0f;
    float sprint_z = arena.target_at().z;
    int sprint_locked = 12;
    while (arena.target_tick(back, false) && sprint_locked < 200) {
        const float z = arena.target_at().z;
        if (sprint_locked == 12) sprint_first = sprint_z - z;
        sprint_step = std::max(sprint_step, sprint_z - z);
        sprint_z = z;
        ++sprint_locked;
    }
    const float expect_step = 14.0f * (25.5f / 26.0f) * kTickSeconds;
    std::fprintf(stderr, "slip: sprint spun %.3f m, slide first step %.4f m, longest %.4f (expect %.4f)\n",
                 sprint_spin, sprint_first, sprint_step, expect_step);
    require(sprint_first < 0.1f);
    require(std::fabs(sprint_step - expect_step) < 0.02f);
    std::fprintf(stderr, "slip: sprint slip held %d ticks\n", sprint_locked);
    // The same 12 + 30 + 15 as the run's: the slide's length is its own.
    require(sprint_locked >= 55 && sprint_locked <= 58);

    // Held down since before the slip: it ends with the slip's start, and does
    // not start again by itself. The trigger goes down 5 ticks before the run
    // slips, so the beam rifle is still winding up.
    for (const std::uint8_t weapon : {kIceLance, kBeamRifle}) {
        KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
        combat.weapon_slot_count = 1;
        combat.active_weapon_slot = 0;
        combat.weapon_ids[0] = weapon;
        KernelWeaponMechanicsDefinition mechanics = config.weapons.definitions[weapon];
        combat.ammo[0] = mechanics.magazine_size;
        combat.reserve_magazines[0] = mechanics.reserve_magazines;
        require(Kernel_ServerSetEntityWeaponMechanics(
            arena.kernel, arena.target.net_id, &mechanics));
        require(Kernel_ServerSetEntityCombatState(
            arena.kernel, arena.target.net_id, &combat));
        arena.put_back(home);
        arena.idle(35);
        for (int index = 0; index < 17; ++index) require(!arena.target_tick(forward, false));
        const std::uint32_t action = 9000u + arena.next_action++;
        const auto ammo = [&] {
            return state_of(arena.kernel, arena.target.net_id).ammo[0];
        };
        const std::uint16_t before = ammo();
        int held = 0;
        while (!arena.target_holds(weapon, action, forward) && held < 30) ++held;
        require(arena.slipping());
        const std::uint16_t at_slip = ammo();
        while (arena.target_holds(weapon, action, forward) && held < 200) ++held;
        for (int index = 0; index < 10; ++index) arena.target_holds(weapon, action, {0.0f, 0.0f});
        const std::uint16_t after = ammo();
        std::fprintf(stderr, "slip: weapon %u held into a slip, ammo %u -> %u -> %u\n",
                     weapon, before, at_slip, after);
        require(weapon == kIceLance ? at_slip < before : at_slip == before);
        require(after == at_slip);
        // Pressed again, it fires.
        arena.idle(10);
        const std::uint32_t again = 9000u + arena.next_action++;
        for (int index = 0; index < 60; ++index) arena.target_holds(weapon, again, {0.0f, 0.0f});
        require(ammo() < at_slip);
        arena.idle(20);
    }

    // Off the edge: the plane ends at z = -100. A sprint slip from -98
    // slides off it and falls on, whatever the stick says.
    arena.put_back({home.x, home.y, -98.0f});
    arena.idle(35);
    require(arena.target_tick(forward, true));
    bool left = false;
    for (int index = 0; index < 60 && !left; ++index) {
        arena.target_tick(back, false);
        left = arena.target_at().y < home.y - 0.2f;
    }
    require(left);
    const KernelVec3 falling = arena.target_at();
    std::fprintf(stderr, "slip: off the edge at z %.3f y %.3f, flags 0x%x\n",
                 falling.z, falling.y, state_of(arena.kernel, arena.target.net_id).visual_flags);
    require(falling.z < -100.0f);
    require(!arena.slipping());
    for (int index = 0; index < 5; ++index) arena.target_tick(back, false);
    const KernelVec3 fell = arena.target_at();
    require(fell.z < falling.z - 4.0f * 6.0f * kTickSeconds);
    require(fell.y < falling.y);

    // The status ends; a long run never slips. Back on the ground first: the
    // fall's knockback lockout refuses a velocity until it lands.
    {
        const KernelServerEntityState state = state_of(arena.kernel, arena.target.net_id);
        require(Kernel_ServerSetEntityTransform(
            arena.kernel, arena.target.net_id, &home, &state.rotation));
    }
    arena.idle(30);
    arena.put_back(home);
    int idled = 0;
    while (has_slip(arena.kernel, arena.target.net_id) && idled < 1000) {
        arena.idle(1);
        ++idled;
    }
    require(!has_slip(arena.kernel, arena.target.net_id));
    arena.put_back(home);
    arena.idle(5);
    for (int index = 0; index < 60; ++index) require(!arena.target_tick(forward, false));

    std::puts("slip_status_test passed");
    return 0;
}
