// What a charge asks for before it starts (AgentChargeTuning): the skill's
// `when`, a target at about its own height, and ground it could walk straight
// over to the target. Each on the shipped warrior with the one rule switched
// on, beside a run where the rule is met, so a refusal is the rule's doing.
//
//   A  when.status: no charge without the status, one with it;
//   B  max_height_difference_meters;
//   C  walkable_line: not across a gap, but still at a target on the brink,
//      with nothing behind it to run out on;
//   D  asked again at release: a target that got off the line during the
//      wind-up is not run at, and the cooldown is spent.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "game_server/src/agent_chaser_controller.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/ai_perception_adapter.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/tests/test_flat_navmesh.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;

std::filesystem::path runfile(const std::string& relative) {
    const char* srcdir = std::getenv("TEST_SRCDIR");
    const char* workspace = std::getenv("TEST_WORKSPACE");
    if (srcdir != nullptr && workspace != nullptr) {
        return std::filesystem::path(srcdir) / workspace / relative;
    }
    // bazel run: the runfiles tree sits next to the binary's working dir.
    return std::filesystem::path(relative);
}

std::vector<std::uint8_t> read_ground_scene() {
    std::ifstream file(
        runfile("game_server/gameplay_catalog/mesh_assets/jolt/plane_200x200.joltmesh"),
        std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

const gs::ActorTemplateConfig* template_named(
    const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& candidate : config.actor_templates) {
        if (candidate.name == name) return &candidate;
    }
    return nullptr;
}

const gs::ActorTemplateConfig* player_template(const gs::GameServerGameplayConfig& config) {
    for (const auto& candidate : config.actor_templates) {
        if (candidate.actor_template_id == config.player.actor_template_id) return &candidate;
    }
    require(false);
    return nullptr;
}

KernelHandle* make_kernel(const gs::GameServerGameplayConfig& config) {
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 8192;
    kernel_config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    static const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    // One port per kernel, counted from 8488 (docs: test port collisions);
    // this binary makes at most twelve.
    static std::uint16_t next_port = 8488;
    require(next_port < 8500);
    require(Kernel_StartDedicatedServer(kernel, next_port++));
    return kernel;
}

std::uint32_t spawn(
    KernelHandle* kernel, const gs::ActorTemplateConfig* tmpl, std::uint16_t actor_type,
    const KernelVec3& at) {
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = KernelEntityType_Actor;
    create.actor_type = actor_type;
    if (tmpl != nullptr) {
        create.entity_template_id = tmpl->actor_template_id;
        create.actor_template_id = tmpl->actor_template_id;
    }
    create.position = at;
    create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
    if (tmpl != nullptr) {
        require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, tmpl->actor_template_id));
    }
    return net_id;
}

// What the manager does for an agent it discovers: its weapons' mechanics,
// without which the kernel starts none of its actions.
void arm(KernelHandle* kernel, const gs::GameServerGameplayConfig& config,
         const gs::ActorTemplateConfig& tmpl, std::uint32_t net_id) {
    for (std::uint8_t slot = 0; slot < tmpl.weapon_slot_count; ++slot) {
        require(Kernel_ServerSetEntityWeaponMechanics(
            kernel, net_id, &config.weapons.definitions[tmpl.weapon_ids[slot]]));
    }
}

// The binding the manager makes for a chaser, minus the executor's ballistic
// aim, which a claw has none of.
gs::AgentChaserConfig chaser_of(const gs::ActorTemplateConfig& tmpl) {
    gs::AgentChaserConfig chaser;
    chaser.sentry = tmpl.sentry;
    chaser.chase = tmpl.chaser;
    chaser.squad = tmpl.squad;
    chaser.guard = tmpl.guard;
    chaser.patrol = tmpl.patrol;
    for (const gs::AgentSkillConfig& skill : tmpl.skills) {
        if (skill.type != gs::AgentSkillType::kWeapon) continue;
        gs::AgentWeaponSkill weapon;
        weapon.executor.weapon_id = static_cast<std::uint16_t>(skill.weapon_id);
        weapon.range_min_meters = skill.range_min_meters;
        weapon.range_max_meters = skill.range_max_meters;
        weapon.cooldown_ticks = skill.cooldown_ticks;
        weapon.cooldown_max_ticks = skill.cooldown_max_ticks;
        weapon.weight = skill.weight;
        weapon.when = skill.when;
        chaser.weapon_skills.push_back(weapon);
    }
    chaser.gravity_y = tmpl.movement_gravity.y;
    return chaser;
}

KernelServerEntityState state_of(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state;
}

void place(KernelHandle* kernel, std::uint32_t net_id, const KernelVec3& at) {
    const KernelQuat identity{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(kernel, net_id, &at, &identity));
}

struct Setup {
    gs::AgentChargeTuning charge;
    const gs::PatrolNavigation* navigation = nullptr;
    KernelVec3 player{-12.0f, 0.0f, 0.0f};
    // Where the player is once the wind-up is under way.
    std::optional<KernelVec3> dodge_to;
    std::uint32_t status_id = 0;
};

struct Run {
    bool wound_up = false;
    bool charged = false;
    std::uint32_t cooldown_after_windup = 0;
};

Run run(const gs::GameServerGameplayConfig& config, const Setup& setup) {
    const gs::ActorTemplateConfig* warrior = template_named(config, "gingerbread_warrior");
    KernelHandle* kernel = make_kernel(config);
    const std::uint32_t player =
        spawn(kernel, player_template(config), gs::kActorTypePlayer, setup.player);
    const std::uint32_t unit = spawn(kernel, warrior, gs::kActorTypeAgent, {0.0f, 0.0f, 0.0f});
    arm(kernel, config, *warrior, unit);
    gs::AgentChaserConfig chaser = chaser_of(*warrior);
    chaser.chase.charge = setup.charge;
    chaser.sentry.alert_ticks = 1;
    const gs::AgentChaserController controller(chaser);
    std::vector<gs::AgentRuntimeState> agents(1);
    agents[0].net_id = unit;
    agents[0].actor_template_id = warrior->actor_template_id;
    agents[0].sentry_config = warrior->sentry;
    for (int tick = 0; tick < 10; ++tick) Kernel_Update(kernel, kTick);
    if (setup.status_id != 0u) {
        require(Kernel_ServerApplyStatusEffect(kernel, unit, setup.status_id, 300u));
    }
    Run out;
    KernelVec3 player_at = setup.player;
    // A second: long enough to alert, wind up and set off, too short to walk
    // out of the band first.
    for (int tick = 0; tick < 45; ++tick) {
        place(kernel, player, player_at);
        gs::PerceptionFrame frame;
        frame.refresh(kernel);
        controller.tick(kernel, frame, gs::whole_batch(&agents), kTick, setup.navigation);
        Kernel_Update(kernel, kTick);
        if (agents[0].charge_windup_ticks > 0u) {
            out.wound_up = true;
            if (setup.dodge_to.has_value()) player_at = *setup.dodge_to;
        } else if (out.wound_up && out.cooldown_after_windup == 0u) {
            out.cooldown_after_windup = agents[0].charge_cooldown_ticks;
        }
        out.charged = out.charged ||
            (state_of(kernel, unit).visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
    }
    Kernel_Destroy(kernel);
    return out;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    const gs::ActorTemplateConfig* warrior = template_named(config, "gingerbread_warrior");
    require(warrior != nullptr);
    Setup base;
    base.charge = warrior->chaser.charge;
    // The warrior itself asks for none of it.
    require(!base.charge.needs_walkable_line && base.charge.max_height_difference_meters == 0.0f);
    require(run(config, base).charged);

    // A
    std::uint32_t speed_up = 0;
    for (const auto& status : config.status_effect_templates) {
        if (status.name.find("speed_up") != std::string::npos) speed_up = status.status_effect_id;
    }
    require(speed_up != 0u);
    Setup gated = base;
    gated.charge.when.status_ref = "speed_up";
    gated.charge.when.status_id = speed_up;
    require(!run(config, gated).wound_up);
    gated.status_id = speed_up;
    require(run(config, gated).charged);

    // B. The player held up in the air stands in for one on a ledge.
    Setup high = base;
    high.player.y = 3.0f;
    require(run(config, high).charged);
    high.charge.max_height_difference_meters = 2.0f;
    require(!run(config, high).wound_up);
    high.player.y = 1.0f;
    require(run(config, high).charged);

    // C. Ground that stops 4 m short of the player.
    gs::PatrolNavigation gap;
    gs::PatrolNavigation brink;
    std::string error;
    require(test_flat_navmesh::build(&gap, -8.0f, 30.0f, -20.0f, 20.0f, 0.0f, &error));
    require(test_flat_navmesh::build(&brink, -12.3f, 30.0f, -20.0f, 20.0f, 0.0f, &error));
    Setup line = base;
    line.navigation = &gap;
    require(run(config, line).charged);
    line.charge.needs_walkable_line = true;
    require(!run(config, line).wound_up);
    line.navigation = &brink;
    require(run(config, line).charged);

    // D. Off the brink while it winds up, still in front of it.
    line.dodge_to = KernelVec3{-14.0f, 0.0f, 0.0f};
    const Run dodged = run(config, line);
    std::printf("dodged: wound up %d, charged %d, cooldown %u\n",
                dodged.wound_up, dodged.charged, dodged.cooldown_after_windup);
    require(dodged.wound_up && !dodged.charged);
    require(dodged.cooldown_after_windup >= base.charge.cooldown_ticks - 1u);
    std::puts("charge_conditions_test passed");
    return 0;
}
