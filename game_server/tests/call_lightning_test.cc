// Call Lightning end to end: charged for 45 ticks and released at a point on
// the ground, it calls 24-32 strikes down within 8 m of it -- each one a bolt
// that falls 40 m in 15 ticks onto a 1.25 m blast of 300, falling off
// linearly. Counted by the bolts seen falling, one per strike.
//
// Every check uses require(), never assert(): -c opt compiles assert out along
// with the call inside it.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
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
constexpr std::uint8_t kCallLightning = 26;
constexpr std::uint32_t kPeer = 1;
constexpr int kChargeTicks = 45;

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

// An agent that dies is despawned: gone counts as 0.
std::uint16_t hp_or_gone(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    return Kernel_ServerGetEntityState(kernel, net_id, &state) ? state.hp : 0u;
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const char* name) {
    for (const auto& entity : config.entity_templates) {
        if (entity.name == name) return entity.actor_template_id;
    }
    require(false);
    return 0;
}

struct Arena {
    KernelHandle* kernel = nullptr;
    std::uint32_t player = 0;
    std::uint32_t next_seq = 1;

    ~Arena() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    void send(const KernelVec3& aim, std::uint32_t action, bool start, bool held) {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.aim_dir = aim;
        input.selected_weapon = kCallLightning;
        if (action != 0u) {
            if (start) {
                input.action_intent =
                    KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            }
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        }
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        Kernel_Update(kernel, kTickSeconds);
    }

    std::vector<KernelServerEntityState> projectiles() const {
        std::vector<KernelServerEntityState> found(256);
        for (auto& state : found) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, KernelEntityType_Projectile, found.data(),
            static_cast<std::uint32_t>(found.size()));
        require(count <= found.size());
        found.resize(count);
        return found;
    }
};

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    const KernelWeaponMechanicsDefinition& weapon = config.weapons.definitions[kCallLightning];
    require(config.weapons.configured[kCallLightning]);
    bool found_blast = false;
    for (const auto& projectile : config.projectile_templates) {
        if (projectile.name == "call_lightning_strike_blast") {
            found_blast = true;
            require(projectile.definition.mechanics.damage == 300u);
            require(projectile.definition.mechanics.damage_falloff ==
                    KernelProjectileDamageFalloff_Linear);
        }
    }
    require(found_blast);

    const std::vector<std::uint8_t> scene =
        read_bytes(runfiles_catalog() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh");
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 4096;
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
    require(Kernel_StartDedicatedServer(arena.kernel, 8101));

    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.owner_peer = kPeer;
    create.position = KernelVec3{0.0f, 1.0f, 0.0f};
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerCreateEntity(arena.kernel, &create, &arena.player));
    require(Kernel_ServerSetEntityActorTemplate(
        arena.kernel, arena.player, config.player.actor_template_id));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 1;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kCallLightning;
    combat.ammo[0] = weapon.magazine_size;
    combat.reserve_magazines[0] = weapon.reserve_magazines;
    KernelWeaponMechanicsDefinition mechanics = weapon;
    require(Kernel_ServerSetEntityWeaponMechanics(arena.kernel, arena.player, &mechanics));
    require(Kernel_ServerSetEntityCombatState(arena.kernel, arena.player, &combat));


    // 20 m ahead, on the ground, well clear of the caster.
    const KernelVec3 aim{20.0f, -1.0f, 0.0f};
    for (int index = 0; index < 30; ++index) arena.send(aim, 0u, false, false);
    const std::uint16_t before = combat.ammo[0];

    const std::uint32_t action = 7100u;
    arena.send(aim, action, true, true);
    for (int index = 1; index < kChargeTicks; ++index) arena.send(aim, action, false, true);
    arena.send(aim, action, false, false);

    std::set<std::uint32_t> bolts;
    for (int tick = 0; tick < 120; ++tick) {
        arena.send(aim, action, false, false);
        for (const KernelServerEntityState& projectile : arena.projectiles()) {
            if (projectile.velocity.y < -1.0f) bolts.insert(projectile.net_id);
        }
    }
    const KernelServerEntityState me = state_of(arena.kernel, arena.player);
    std::fprintf(stderr, "call_lightning: %zu strikes, ammo %u -> %u\n",
                 bolts.size(), before, me.ammo[me.active_weapon_slot]);
    require(me.ammo[me.active_weapon_slot] + 1u == before);
    require(bolts.size() >= 24u && bolts.size() <= 32u);

    std::puts("call_lightning_test passed");
    return 0;
}
