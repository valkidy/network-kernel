// A slide goes through other actors; only the world stops it.
//
// Measured on the Unity Host (issue_20261205_144949): with actor blocking on,
// gingerbread packs running into a slip puddle dropped where they stood. The
// slide's wall test (a tick that makes good under a quarter of the slide
// speed) took the next gingerbread for a wall, so 18 of 47 slips moved under
// 1 m. Here, with KernelActorBlockingMode_Predicted:
//   - a column of three runners each slides the full distance;
//   - a runner slides through an actor standing in its path;
//   - an ice block (a static obstacle) still stops a slide short.
// Players stand in for agents: both move through the same input branch.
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


struct Probe {
    KernelHandle* kernel = nullptr;
    std::vector<std::uint32_t> ids;
    std::vector<std::uint32_t> seq;

    ~Probe() {
        if (kernel != nullptr) Kernel_Destroy(kernel);
    }

    // One tick. Index 0 is the thrower, aiming at its own feet throughout:
    // the shell leaves a few ticks after the press, along the aim it has then.
    void tick(const std::vector<KernelVec2>& moves, std::uint32_t action = 0, bool press = false) {
        for (std::size_t i = 0; i < ids.size(); ++i) {
            KernelPlayerInput input{};
            input.aim_dir = i == 0 ? KernelVec3{0.3f, -1.0f, 0.0f} : KernelVec3{1.0f, 0.0f, 0.0f};
            input.selected_weapon = kLauncher;
            input.move = moves[i];
            input.input_seq = seq[i]++;
            if (i == 0 && action != 0) {
                if (press) {
                    input.action_intent =
                        KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
                }
                input.action_input =
                    KernelActionInput{action, static_cast<std::uint8_t>(press ? 1u : 0u), 0u, 0u};
            }
            require(Kernel_ServerSubmitEntityInput(kernel, ids[i], &input));
        }
        Kernel_Update(kernel, kTickSeconds);
    }

    void place(std::uint32_t id, KernelVec3 at) {
        const KernelServerEntityState state = state_of(kernel, id);
        require(Kernel_ServerSetEntityTransform(kernel, id, &at, &state.rotation));
    }
};

// Where each runner starts, relative to the puddle: `back` metres further
// behind the 7 m run-up, `lateral` to the side; a runner that does not run
// stands there.
struct Slot {
    float back;
    float lateral;
    bool runs;
};

// Each runner's slide, in metres; -1 for a runner that never slipped.
std::vector<float> slides(
    const gs::GameServerGameplayConfig& config,
    const std::vector<std::uint8_t>& scene,
    std::uint16_t port,
    const char* name,
    const std::vector<Slot>& slots,
    float wall_ahead_meters) {
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 2048;
    kernel_config.max_render_states = 64;
    Probe p;
    p.kernel = Kernel_Create(&kernel_config);
    require(p.kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(p.kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(p.kernel, &scene_config));
    KernelSessionRulesConfig rules{};
    rules.struct_size = sizeof(rules);
    rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
    require(Kernel_SetSessionRules(p.kernel, &rules));
    require(Kernel_StartDedicatedServer(p.kernel, port));

    const KernelVec3 origin{20.0f, 1.0f, 20.0f};
    p.ids.push_back(spawn_player(p.kernel, config, 1, origin, {1, 0, 0}));
    for (std::size_t i = 0; i < slots.size(); ++i) {
        p.ids.push_back(spawn_player(
            p.kernel, config, 2 + static_cast<std::uint32_t>(i),
            {40.0f + 3.0f * static_cast<float>(i), 1.0f, 40.0f}, {1, 0, 0}));
    }
    p.seq.assign(p.ids.size(), 1u);
    const std::vector<KernelVec2> still(p.ids.size(), KernelVec2{0, 0});
    for (int i = 0; i < 30; ++i) p.tick(still);

    // Move {0, 1}'s direction in the world, from runner 0.
    std::vector<KernelVec2> calibrate = still;
    calibrate[1] = {0.0f, 1.0f};
    const KernelVec3 c0 = state_of(p.kernel, p.ids[1]).position;
    for (int i = 0; i < 15; ++i) p.tick(calibrate);
    const KernelVec3 c1 = state_of(p.kernel, p.ids[1]).position;
    const float length = std::hypot(c1.x - c0.x, c1.z - c0.z);
    require(length > 1.0f);
    const float dx = (c1.x - c0.x) / length;
    const float dz = (c1.z - c0.z) / length;
    for (int i = 0; i < 20; ++i) p.tick(still);

    // The puddle at the thrower's feet; once it has the status, it leaves.
    p.tick(still, 4001, true);
    p.tick(still, 4001, false);
    for (int i = 0; i < 90 && !has_slip(p.kernel, p.ids[0]); ++i) p.tick(still);
    require(has_slip(p.kernel, p.ids[0]));
    const KernelVec3 at = state_of(p.kernel, p.ids[0]).position;
    p.place(p.ids[0], {at.x + 60.0f, at.y, at.z - 60.0f});
    if (wall_ahead_meters > 0.0f) {
        std::uint32_t block = 0;
        for (const auto& entity : config.entity_templates) {
            if (entity.name == "ice_block") block = entity.actor_template_id;
        }
        require(block != 0u);
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_template_id = block;
        create.position = {at.x + dx * wall_ahead_meters, at.y, at.z + dz * wall_ahead_meters};
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t block_id = 0;
        require(Kernel_ServerCreateEntity(p.kernel, &create, &block_id));
    }
    const float lx = -dz;
    const float lz = dx;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const float back = 7.0f + slots[i].back;
        p.place(p.ids[1 + i], {at.x - dx * back + lx * slots[i].lateral, at.y,
                               at.z - dz * back + lz * slots[i].lateral});
    }
    for (int i = 0; i < 5; ++i) p.tick(still);

    std::vector<KernelVec2> go = still;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].runs) go[1 + i] = {0.0f, 1.0f};
    }
    struct Record {
        bool slipped = false;
        bool stopped = false;
        bool done = false;
        float furthest = 0.0f;
        KernelVec3 stop{};
        KernelVec3 before{};
        KernelVec3 last{};
        KernelVec3 previous{};
    };
    std::vector<Record> records(slots.size());
    for (std::size_t i = 0; i < slots.size(); ++i) {
        records[i].previous = state_of(p.kernel, p.ids[1 + i]).position;
    }
    for (int t = 0; t < 150; ++t) {
        p.tick(go);
        for (std::size_t i = 0; i < slots.size(); ++i) {
            const KernelServerEntityState state = state_of(p.kernel, p.ids[1 + i]);
            const bool slipping = (state.visual_flags & KERNEL_VISUAL_FLAG_SLIPPING) != 0u;
            Record& r = records[i];
            if (slipping && !r.slipped) {
                r.slipped = true;
                r.before = r.previous;
            }
            // The slide is how far it got. Where the slide ends inside
            // another actor, the step after it pushes the two apart (the
            // overlap a slide through a crowd leaves); counted apart.
            // The slide's last step, a centimetre or a wall's stop, already
            // reads as down.
            const bool down =
                (state.visual_flags & KERNEL_VISUAL_FLAG_SLIP_DOWN) != 0u;
            if (slipping && r.slipped && !r.stopped) {
                if (down) {
                    r.stopped = true;
                    r.stop = state.position;
                } else {
                    r.furthest = std::max(
                        r.furthest, horizontal_distance(r.before, state.position));
                }
            }
            if (!slipping && r.slipped && !r.done) {
                r.done = true;
                r.last = r.previous;
            }
            r.previous = state.position;
        }
    }
    std::vector<float> out;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const Record& r = records[i];
        const float slide = r.slipped && r.stopped ? r.furthest : -1.0f;
        const float down = r.stopped && r.done ? horizontal_distance(r.stop, r.last) : 0.0f;
        std::fprintf(stderr, "slip_crowd: %s runner %zu slid %.2f m, then moved %.2f m\n",
                     name, i, slide, down);
        out.push_back(slide);
    }
    return out;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = catalog_with_puddle_shell();
    const std::vector<std::uint8_t> scene =
        read_bytes(runfiles_catalog() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh");

    // Alone: the full 8 m, fall and slide (the last step may overshoot
    // a little).
    const std::vector<float> lone = slides(config, scene, 8115, "lone", {{0, 0, true}}, 0.0f);
    require(lone[0] > 7.8f && lone[0] < 8.2f);

    // Three in a column, 0.9 m apart: before the fix, 4.13 / 2.98 / 2.49 m.
    const std::vector<float> column = slides(
        config, scene, 8116, "column", {{0, 0, true}, {0.9f, 0, true}, {1.8f, 0, true}}, 0.0f);
    for (const float slide : column) require(slide > 7.8f);

    // An actor standing 1.5 m past the puddle's centre, in the slide's path:
    // before the fix, the slide ended against it after 0.85 m.
    const std::vector<float> blocker = slides(
        config, scene, 8117, "blocker", {{0, 0, true}, {-8.5f, 0, false}}, 0.0f);
    require(blocker[0] > 7.8f);
    require(blocker[1] < 0.0f);

    // The world still stops it: an ice block 2.5 m past the centre.
    const std::vector<float> walled =
        slides(config, scene, 8118, "wall", {{0, 0, true}}, 2.5f);
    require(walled[0] > 0.0f && walled[0] < 2.5f);

    std::puts("slip_crowd_test passed");
    return 0;
}
