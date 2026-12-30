// The Jump staff (weapon 30) and the Tornado staff (weapon 29) on the shipped
// catalog:
//
//   - Jump throws its holder up and along the aim: [5, 9.2] m/s, so about 4.15 m
//     up (onto a 4 m ledge) and some 9.4 m along before landing on flat ground, one charge spent;
//   - fired in a long fall, or in the fall after another throw, it goes as high
//     above where it was fired as from the ground (cancel_fall);
//   - Tornado lobs a gust that raises a tornado (projectile 29) where it lands.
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
constexpr std::uint8_t kJump = 30;
constexpr std::uint8_t kTornado = 29;
constexpr std::uint32_t kPeer = 1;

fs::path runfiles_catalog() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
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
struct Arena {
    KernelHandle* kernel = nullptr;
    std::uint32_t player = 0;
    std::uint32_t next_seq = 1;
    std::uint32_t next_action = 1;

    ~Arena() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    void tick(std::uint8_t weapon, KernelVec3 aim, std::uint32_t action, bool held) {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.aim_dir = aim;
        input.selected_weapon = weapon;
        if (action != 0u) {
            if (held) {
                input.action_intent =
                    KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            }
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        }
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        Kernel_Update(kernel, kTickSeconds);
    }

    void idle(std::uint8_t weapon, int ticks) {
        for (int index = 0; index < ticks; ++index) tick(weapon, {1.0f, 0.0f, 0.0f}, 0u, false);
    }

    // Held for `hold` ticks, then released.
    void cast(std::uint8_t weapon, KernelVec3 aim, int hold) {
        const std::uint32_t action = 5000u + next_action++;
        for (int index = 0; index < hold; ++index) tick(weapon, aim, action, true);
        tick(weapon, aim, action, false);
    }

    std::uint16_t ammo_of(std::uint8_t weapon) const {
        const KernelServerEntityState me = state_of(kernel, player);
        for (std::uint8_t slot = 0; slot < me.weapon_slot_count; ++slot) {
            if (me.weapon_ids[slot] == weapon) return me.ammo[slot];
        }
        require(false);
        return 0;
    }
};

std::uint32_t spawn_player(
    KernelHandle* kernel, const gs::GameServerGameplayConfig& config, const KernelVec3& position) {
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.owner_peer = kPeer;
    create.position = position;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
    require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, config.player.actor_template_id));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 2;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kJump;
    combat.weapon_ids[1] = kTornado;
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

std::vector<KernelServerEntityState> projectiles(KernelHandle* kernel) {
    std::vector<KernelServerEntityState> states(64);
    for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel, KernelEntityType_Projectile, states.data(), static_cast<std::uint32_t>(states.size()));
    states.resize(std::min<std::size_t>(count, states.size()));
    return states;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (runfiles_catalog() / "gameplay_catalog.yaml").string());
    require(config.weapons.configured[kJump] && config.weapons.configured[kTornado]);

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
    require(Kernel_StartDedicatedServer(arena.kernel, 8137));

    // Away from the origin, where GameServer tests may put the camp.
    arena.player = spawn_player(arena.kernel, config, {20.0f, 1.0f, 20.0f});
    arena.idle(kJump, 30);

    // Jump, aimed +x and level.
    const KernelVec3 start = state_of(arena.kernel, arena.player).position;
    const std::uint16_t charges = arena.ammo_of(kJump);
    arena.cast(kJump, {1.0f, 0.0f, 0.0f}, 1);
    float highest = start.y;
    int airborne = 0;
    KernelVec3 at = start;
    for (int tick = 0; tick < 90; ++tick) {
        arena.idle(kJump, 1);
        at = state_of(arena.kernel, arena.player).position;
        highest = std::max(highest, at.y);
        if (at.y > start.y + 0.2f) ++airborne;
    }
    const float along = at.x - start.x;
    std::fprintf(stderr, "jump: up %.2f m, %d ticks off the ground, %.2f m along, landed at y %.2f\n",
                 highest - start.y, airborne, along, at.y);
    require(arena.ammo_of(kJump) + 1u == charges);
    require(highest - start.y > 4.0f && highest - start.y < 4.5f);
    require(airborne > 40 && airborne < 70);
    require(along > 5.0f && along < 11.0f);
    require(std::fabs(at.y - start.y) < 0.3f);
    require(std::fabs(at.z - start.z) < 0.5f);

    // In a fall: the same height, above where it was fired.
    const float ground_jump = highest - start.y;
    const auto refill = [&] {
        KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
        combat.weapon_slot_count = 2;
        combat.active_weapon_slot = 0;
        combat.weapon_ids[0] = kJump;
        combat.weapon_ids[1] = kTornado;
        for (std::uint8_t slot = 0; slot < 2; ++slot) {
            combat.ammo[slot] = config.weapons.definitions[combat.weapon_ids[slot]].magazine_size;
        }
        require(Kernel_ServerSetEntityCombatState(arena.kernel, arena.player, &combat));
    };
    // The lowest point of the fall, where the throw takes hold, to the peak.
    const auto jump_in_fall = [&](const char* what) {
        refill();
        require(state_of(arena.kernel, arena.player).velocity.y < -12.0f);
        const std::uint32_t action = 5000u + arena.next_action++;
        float last = state_of(arena.kernel, arena.player).position.y;
        float lowest = last;
        float peak = last;
        bool rose = false;
        for (int tick = 0; tick < 45; ++tick) {
            arena.tick(kJump, {1.0f, 0.0f, 0.0f}, tick < 2 ? action : 0u, tick == 0);
            const float now = state_of(arena.kernel, arena.player).position.y;
            if (!rose && now > last) {
                rose = true;
                lowest = last;
                peak = now;
            }
            if (rose) peak = std::max(peak, now);
            last = now;
        }
        std::fprintf(stderr, "jump in a %s: up %.2f m\n", what, peak - lowest);
        require(rose);
        require(std::fabs((peak - lowest) - ground_jump) < 0.1f);
    };
    const KernelVec3 high{20.0f, 90.0f, 20.0f};
    const KernelQuat level{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(arena.kernel, arena.player, &high, &level));
    arena.idle(kJump, 50);
    jump_in_fall("long fall");
    // Still in the air: past that throw's own hold (56 ticks), falling again.
    arena.idle(kJump, 45);
    require(state_of(arena.kernel, arena.player).position.y > 20.0f);
    jump_in_fall("fall after a throw");
    // Back down before the Tornado.
    require(Kernel_ServerSetEntityTransform(arena.kernel, arena.player, &start, &level));
    arena.idle(kJump, 60);
    refill();

    // Tornado: charged (30 ticks) and released at the ground 8 m ahead.
    arena.idle(kTornado, 20);
    const KernelVec3 from = state_of(arena.kernel, arena.player).position;
    const std::uint16_t gusts = arena.ammo_of(kTornado);
    arena.cast(kTornado, {1.0f, -0.25f, 0.0f}, 32);
    // The gust lands within a second; what is still out there two seconds
    // after the release is the tornado it raised (it lives ten), riding on.
    arena.idle(kTornado, 60);
    const std::vector<KernelServerEntityState> live = projectiles(arena.kernel);
    const bool tornado = live.size() == 1u && live.front().position.x > from.x + 3.0f;
    if (!live.empty()) {
        std::fprintf(stderr, "tornado: 2 s after the release, %zu projectile(s), %.1f m ahead\n",
                     live.size(), live.front().position.x - from.x);
    }
    require(tornado);
    require(arena.ammo_of(kTornado) + 1u == gusts);

    std::puts("jump_staff_test passed");
    return 0;
}
