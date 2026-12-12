// The Teleport staff (weapon 31): one press teleports its holder 8 m along the
// aim, levelled (ABI 113). On open ground it lands 8 m on, on the ground; a
// wall in the way stops it short, on the near side; past the edge of the
// ground it is left in the air and falls. Three charges; a fourth press with
// the magazine empty does nothing.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/src/agent_runtime.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace {

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint8_t kTeleport = 31;
constexpr std::uint32_t kIceBlock = 204;

fs::path catalog_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr && test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

struct Arena {
    KernelHandle* kernel = nullptr;
    std::uint32_t player = 0;
    std::uint32_t seq = 1;
    std::uint32_t next_action = 1;

    ~Arena() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    KernelServerEntityState state() {
        KernelServerEntityState out{};
        out.struct_size = sizeof(out);
        require(Kernel_ServerGetEntityState(kernel, player, &out));
        return out;
    }

    void tick(KernelPlayerInput input) {
        input.input_seq = seq++;
        input.selected_weapon = kTeleport;
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        Kernel_Update(kernel, kTickSeconds);
    }

    void idle(int ticks, KernelVec3 aim) {
        for (int index = 0; index < ticks; ++index) {
            KernelPlayerInput input{};
            input.aim_dir = aim;
            tick(input);
        }
    }

    void place(KernelVec3 at) {
        const KernelQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &at, &rotation));
        idle(20, {1.0f, 0.0f, 0.0f});
    }

    // One press of the staff along `aim`; the position a few ticks later.
    KernelVec3 teleport(KernelVec3 aim) {
        const std::uint32_t action = 5000u + next_action++;
        for (int index = 0; index < 2; ++index) {
            KernelPlayerInput input{};
            input.aim_dir = aim;
            if (index == 0) {
                input.action_intent =
                    KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            }
            input.action_input = KernelActionInput{
                action, static_cast<std::uint8_t>(index == 0 ? 1u : 0u), 0u, 0u};
            tick(input);
        }
        idle(4, aim);
        return state().position;
    }
};

float horizontal(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_catalog_file(
        (catalog_root() / "gameplay_catalog.yaml").string());
    const KernelWeaponMechanicsDefinition& staff = config.weapons.definitions[kTeleport];
    require(staff.magazine_size == 3u);

    const std::vector<std::uint8_t> plane =
        read_bytes(catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh");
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
    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = plane.data();
    scene.artifact_size = static_cast<std::uint32_t>(plane.size());
    scene.scene_id = config.static_collision_scene.scene_id;
    scene.collider_id = config.static_collision_scene.collider_id;
    scene.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(arena.kernel, &scene));
    require(Kernel_StartDedicatedServer(arena.kernel, 8123));

    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = gs::kEntityTypeActor;
    create.actor_type = gs::kActorTypePlayer;
    create.entity_template_id = config.player.actor_template_id;
    create.actor_template_id = config.player.actor_template_id;
    create.owner_peer = 1;
    create.position = KernelVec3{20.0f, 1.0f, 20.0f};
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerCreateEntity(arena.kernel, &create, &arena.player));
    require(Kernel_ServerSetEntityActorTemplate(
        arena.kernel, arena.player, config.player.actor_template_id));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    combat.weapon_slot_count = 1;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kTeleport;
    combat.ammo[0] = staff.magazine_size;
    combat.reserve_magazines[0] = staff.reserve_magazines;
    KernelWeaponMechanicsDefinition mechanics = staff;
    require(Kernel_ServerSetEntityWeaponMechanics(arena.kernel, arena.player, &mechanics));
    require(Kernel_ServerSetEntityCombatState(arena.kernel, arena.player, &combat));
    arena.idle(30, {1.0f, 0.0f, 0.0f});
    const float ground_y = arena.state().position.y;

    // Open ground: 8 m along the aim, the aim's tilt ignored, back on the
    // ground.
    const KernelVec3 start = arena.state().position;
    const KernelVec3 open = arena.teleport({0.0f, 0.4f, 1.0f});
    std::fprintf(stderr, "teleport: open (%.2f,%.2f,%.2f) -> (%.2f,%.2f,%.2f)\n",
                 start.x, start.y, start.z, open.x, open.y, open.z);
    require(std::fabs(horizontal(start, open) - 8.0f) < 0.1f);
    require(std::fabs(open.x - start.x) < 0.05f);
    require(std::fabs(open.y - ground_y) < 0.1f);
    require(arena.state().ammo[0] == staff.magazine_size - 1u);

    // A wall: an ice block's near face 5 m ahead. It stops short of it, on
    // this side, a capsule's radius or so off the face.
    arena.place({40.0f, 1.0f, 20.0f});
    KernelServerEntityCreateInfo block{};
    block.struct_size = sizeof(block);
    block.entity_type = KernelEntityType_Prop;
    block.entity_template_id = kIceBlock;
    block.position = KernelVec3{40.0f, 0.0f, 25.8f};
    block.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t block_id = 0;
    require(Kernel_ServerCreateEntity(arena.kernel, &block, &block_id));
    arena.idle(2, {0.0f, 0.0f, 1.0f});
    const KernelVec3 before_wall = arena.state().position;
    const KernelVec3 walled = arena.teleport({0.0f, 0.0f, 1.0f});
    std::fprintf(stderr, "teleport: wall (%.2f,%.2f,%.2f) -> (%.2f,%.2f,%.2f)\n",
                 before_wall.x, before_wall.y, before_wall.z,
                 walled.x, walled.y, walled.z);
    require(walled.z > before_wall.z + 3.5f);
    require(walled.z < 25.0f);
    require(std::fabs(walled.y - ground_y) < 0.1f);
    // The third charge, back the way it came, once the staff can cast again
    // (20 ticks between casts).
    require(arena.state().ammo[0] == 1u);
    arena.idle(20, {0.0f, 0.0f, -1.0f});
    const KernelVec3 last = arena.teleport({0.0f, 0.0f, -1.0f});
    require(std::fabs(horizontal(last, walled) - 8.0f) < 0.1f);
    // The magazine is empty now: a fourth press does nothing until reloaded,
    // the wait between casts over or not.
    require(arena.state().ammo[0] == 0u);
    arena.idle(20, {0.0f, 0.0f, -1.0f});
    const KernelVec3 dry = arena.teleport({0.0f, 0.0f, -1.0f});
    require(horizontal(dry, last) < 0.5f);

    // Off the edge of the 200 m plane (x = 100): over nothing, it falls.
    combat.ammo[0] = staff.magazine_size;
    require(Kernel_ServerSetEntityCombatState(arena.kernel, arena.player, &combat));
    arena.place({97.0f, 1.0f, 20.0f});
    const KernelVec3 edge = arena.teleport({1.0f, 0.0f, 0.0f});
    std::fprintf(stderr, "teleport: off the edge -> (%.2f,%.2f,%.2f)\n",
                 edge.x, edge.y, edge.z);
    require(edge.x > 104.5f);
    require(edge.y < ground_y + 1.0f);  // lifted a metre to cross, then falling
    arena.idle(10, {1.0f, 0.0f, 0.0f});
    require(arena.state().position.y < edge.y - 0.5f);

    std::puts("teleport_staff_test passed");
    return 0;
}
