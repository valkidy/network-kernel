// Each gingerbread draws how it closes in (playtest 2026-12-18 item 21):
// straight, with a sidestep off a player's line of fire, or round a flank.
//
//   A  the draw follows the catalog's weights (50 / 20 / 30), once per agent,
//      off a stream of its own;
//   B  "aimed at" is the aim line passing within aim_miss_meters, held to the
//      authored angle band, inside within_meters;
//   C  firing is a fire action in Windup (a charge, commit_count 0) or
//      Active, kept firing_grace_ticks after; a reload or a harmless
//      weapon's action is not;
//   D  a landing off the navmesh, at its edge or on another actor is refused,
//      and the other side is tried;
//   E  in the kernel, on the shipped gingerbread: aimed at by a player who is
//      not firing, it walks on; firing, it leaps sideways after the reaction
//      time and swings nothing; with no safe landing either side it walks on;
//   F  a flanker goes round to the target's side, and with no way round it
//      goes straight.
//
// `--bench N` instead times the controller tick for N gingerbread with the
// approach on and off (bazel run -c opt //game_server:gingerbread_approach_bench).

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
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

float horizontal(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

// --- A ---------------------------------------------------------------------

void a_the_draw_follows_the_weights() {
    gs::AgentApproachTuning approach;
    approach.weight_direct = 50;
    approach.weight_sidestep = 20;
    approach.weight_flank = 30;
    std::array<int, 4> counts{};
    constexpr int kAgents = 20000;
    for (int id = 1; id <= kAgents; ++id) {
        gs::AgentRuntimeState agent;
        agent.net_id = static_cast<std::uint32_t>(id);
        const auto style = gs::draw_approach_style(approach, &agent);
        ++counts[static_cast<std::size_t>(style)];
        // Its own stream: the skill draws are left as they were.
        require(agent.skill_random == 0u);
        // The same agent draws the same, so a run replays.
        gs::AgentRuntimeState again;
        again.net_id = agent.net_id;
        require(gs::draw_approach_style(approach, &again) == style);
    }
    const auto share = [&](gs::AgentApproachStyle style) {
        return 100.0 * counts[static_cast<std::size_t>(style)] / kAgents;
    };
    std::printf("A draw: direct %.1f%% sidestep %.1f%% flank %.1f%%\n",
        share(gs::AgentApproachStyle::kDirect), share(gs::AgentApproachStyle::kSidestep),
        share(gs::AgentApproachStyle::kFlank));
    require(std::fabs(share(gs::AgentApproachStyle::kDirect) - 50.0) < 1.5);
    require(std::fabs(share(gs::AgentApproachStyle::kSidestep) - 20.0) < 1.5);
    require(std::fabs(share(gs::AgentApproachStyle::kFlank) - 30.0) < 1.5);
    require(counts[0] == 0);
    // A squad is consecutive net ids: neighbours match only as often as
    // independent draws would (0.5^2 + 0.2^2 + 0.3^2 = 0.38).
    int same = 0;
    gs::AgentApproachStyle previous = gs::AgentApproachStyle::kUndrawn;
    for (int id = 1; id <= kAgents; ++id) {
        gs::AgentRuntimeState agent;
        agent.net_id = static_cast<std::uint32_t>(id);
        const auto style = gs::draw_approach_style(approach, &agent);
        if (style == previous) ++same;
        previous = style;
    }
    const double neighbours = static_cast<double>(same) / (kAgents - 1);
    std::printf("A neighbours alike: %.3f (independent 0.380)\n", neighbours);
    require(std::fabs(neighbours - 0.38) < 0.02);
    // No weights: every one direct.
    gs::AgentRuntimeState lone;
    lone.net_id = 7;
    require(gs::draw_approach_style(gs::AgentApproachTuning{}, &lone) ==
            gs::AgentApproachStyle::kDirect);
}

// --- B ---------------------------------------------------------------------

gs::PlayerThreat threat_at(const KernelVec3& feet, float yaw_degrees_off, const KernelVec3& at) {
    // Aimed from the eye at the agent's middle, then turned about +y.
    const float tx = at.x - feet.x;
    const float ty = (at.y + 0.9f) - (feet.y + 1.5f);
    const float tz = at.z - feet.z;
    const float r = yaw_degrees_off * 3.14159265f / 180.0f;
    gs::PlayerThreat threat;
    threat.net_id = 1;
    threat.position = feet;
    threat.aim_direction = KernelVec3{
        tx * std::cos(r) - tz * std::sin(r), ty, tx * std::sin(r) + tz * std::cos(r)};
    return threat;
}

void b_aimed_at_is_a_narrow_cone_that_narrows_with_range() {
    const gs::AgentSidestepTuning sidestep;  // 1.2 m, 4..10 degrees, 25 m
    const KernelVec3 player{0.0f, 0.0f, 0.0f};
    for (const float range : {5.0f, 7.0f, 12.0f, 17.0f, 24.0f}) {
        const KernelVec3 agent{range, 0.0f, 0.0f};
        const float limit = std::clamp(
            std::atan2(1.2f, range) * 180.0f / 3.14159265f, 4.0f, 10.0f);
        require(gs::sidestep_aimed_at(sidestep, threat_at(player, 0.0f, agent), agent));
        require(gs::sidestep_aimed_at(sidestep, threat_at(player, limit - 0.5f, agent), agent));
        require(!gs::sidestep_aimed_at(sidestep, threat_at(player, limit + 0.5f, agent), agent));
        require(!gs::sidestep_aimed_at(sidestep, threat_at(player, -(limit + 0.5f), agent), agent));
    }
    // Out of range, and aimed the other way.
    const KernelVec3 far{26.0f, 0.0f, 0.0f};
    require(!gs::sidestep_aimed_at(sidestep, threat_at(player, 0.0f, far), far));
    const KernelVec3 near{8.0f, 0.0f, 0.0f};
    require(!gs::sidestep_aimed_at(sidestep, threat_at(player, 180.0f, near), near));
    std::printf("B aim cone: ok\n");
}

// --- C ---------------------------------------------------------------------

KernelServerEntityState actor(std::uint32_t net_id, std::uint16_t actor_type) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    state.valid = 1u;
    state.net_id = net_id;
    state.entity_type = KernelEntityType_Actor;
    state.actor_type = actor_type;
    state.hp = 100;
    state.aim_direction = KernelVec3{1.0f, 0.0f, 0.0f};
    return state;
}

void c_firing_is_a_hurting_action_under_way_plus_grace() {
    constexpr std::uint32_t kGun = 500, kJump = 501, kReload = 502;
    gs::FiringPlayerTracker tracker;
    tracker.set_ignored_actions({kJump, kReload});
    std::vector<KernelServerEntityState> states{
        actor(1, gs::kActorTypePlayer), actor(2, gs::kActorTypeAgent)};
    const auto update = [&]() {
        tracker.update(gs::ActorStateView{states.data(), static_cast<std::uint32_t>(states.size())});
    };
    // Nothing under way.
    update();
    require(tracker.threats().empty());
    // A charge held: Windup with nothing committed.
    states[0].action.action_template_id = kGun;
    states[0].action.phase = KernelActionPhase_Windup;
    states[0].action.commit_count = 0;
    update();
    require(tracker.threats().size() == 1u);
    require(tracker.threats()[0].net_id == 1u && tracker.threats()[0].ticks_since_firing == 0u);
    // Released and over: counted up, then dropped after kKeepTicks.
    states[0].action.phase = KernelActionPhase_None;
    for (std::uint32_t tick = 1; tick <= gs::FiringPlayerTracker::kKeepTicks; ++tick) {
        update();
        require(tracker.threats().size() == 1u && tracker.threats()[0].ticks_since_firing == tick);
    }
    update();
    require(tracker.threats().empty());
    // Active (a held stream) counts; Recovery alone does not start one.
    states[0].action.phase = KernelActionPhase_Active;
    update();
    require(tracker.threats().size() == 1u && tracker.threats()[0].ticks_since_firing == 0u);
    gs::FiringPlayerTracker fresh;
    fresh.set_ignored_actions({kJump, kReload});
    states[0].action.phase = KernelActionPhase_Recovery;
    fresh.update(gs::ActorStateView{states.data(), static_cast<std::uint32_t>(states.size())});
    require(fresh.threats().empty());
    // A harmless weapon's action, a reload, and an agent firing: none count.
    for (const std::uint32_t ignored : {kJump, kReload}) {
        gs::FiringPlayerTracker t;
        t.set_ignored_actions({kJump, kReload});
        states[0].action.action_template_id = ignored;
        states[0].action.phase = KernelActionPhase_Windup;
        t.update(gs::ActorStateView{states.data(), static_cast<std::uint32_t>(states.size())});
        require(t.threats().empty());
    }
    {
        gs::FiringPlayerTracker t;
        states[0].action.action_template_id = kGun;
        states[0].is_reloading = 1u;
        t.update(gs::ActorStateView{states.data(), static_cast<std::uint32_t>(states.size())});
        require(t.threats().empty());
        states[0].is_reloading = 0u;
    }
    {
        gs::FiringPlayerTracker t;
        states[0].action = {};
        states[1].action.action_template_id = kGun;
        states[1].action.phase = KernelActionPhase_Active;
        t.update(gs::ActorStateView{states.data(), static_cast<std::uint32_t>(states.size())});
        require(t.threats().empty());
    }
    std::printf("C firing: ok\n");
}

// The catalog's harmless weapons are the two the issue names.
void c_the_catalog_marks_jump_and_teleport_harmless(const gs::GameServerGameplayConfig& config) {
    std::vector<std::string> harmless;
    for (std::size_t id = 0; id < config.weapons.harmless.size(); ++id) {
        if (config.weapons.configured[id] && config.weapons.harmless[id]) {
            harmless.push_back(config.weapons.names[id]);
        }
    }
    std::sort(harmless.begin(), harmless.end());
    require((harmless == std::vector<std::string>{"Jump", "Teleport"}));
}

// --- D ---------------------------------------------------------------------

void d_a_landing_must_be_walkable_level_ground_clear_of_others() {
    gs::PatrolNavigation navigation;
    std::string error;
    // x -50..50, z -1..6.
    require(test_flat_navmesh::build(&navigation, -50.0f, 50.0f, -1.0f, 6.0f, 0.0f, &error));
    const KernelVec3 from{0.0f, 0.0f, 0.0f};
    const gs::ActorStateView nobody{};
    // +z, 3 m: on, with a metre beyond.
    const auto plus = gs::sidestep_landing(from, {0.0f, 0.0f, 1.0f}, 3.0f, &navigation, nobody, 9u);
    require(plus.has_value() && std::fabs(plus->z - 3.0f) < 0.05f);
    // -z, 3 m: off the navmesh.
    require(!gs::sidestep_landing(from, {0.0f, 0.0f, -1.0f}, 3.0f, &navigation, nobody, 9u));
    // +z, 5.5 m: on, but at the edge.
    require(!gs::sidestep_landing(from, {0.0f, 0.0f, 1.0f}, 5.5f, &navigation, nobody, 9u));
    // Someone standing there; itself does not count.
    std::vector<KernelServerEntityState> others{actor(4, gs::kActorTypeAgent)};
    others[0].position = KernelVec3{0.5f, 0.0f, 3.0f};
    const gs::ActorStateView crowd{others.data(), 1u};
    require(!gs::sidestep_landing(from, {0.0f, 0.0f, 1.0f}, 3.0f, &navigation, crowd, 9u));
    require(gs::sidestep_landing(from, {0.0f, 0.0f, 1.0f}, 3.0f, &navigation, crowd, 4u).has_value());
    // With no navmesh only the others are checked.
    require(gs::sidestep_landing(from, {0.0f, 0.0f, -1.0f}, 3.0f, nullptr, nobody, 9u).has_value());
    std::printf("D landing: ok\n");
}

// --- E / F: the kernel -----------------------------------------------------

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
    // One port per kernel, counted from 8270 (docs: test port collisions);
    // this binary makes at most ten.
    static std::uint16_t next_port = 8270;
    require(next_port < 8280);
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

struct SidestepRun {
    bool leapt = false;
    std::uint32_t leap_tick = 0;
    KernelVec3 before{};
    KernelVec3 landed{};
    // Any action the agent started from the first tick to 10 after landing.
    bool swung = false;
};

// One gingerbread at the origin, looking down -x (where identity looks), at a
// player 9 m off: inside its eyes, short of its leap band.
SidestepRun run_sidestep(
    const gs::GameServerGameplayConfig& config,
    const gs::PatrolNavigation* navigation,
    std::uint32_t ticks_since_firing,
    std::uint32_t ticks) {
    const gs::ActorTemplateConfig* gingerbread = template_named(config, "gingerbread");
    KernelHandle* kernel = make_kernel(config);
    const std::uint32_t player = spawn(kernel, player_template(config), gs::kActorTypePlayer, {-9.0f, 0.0f, 0.0f});
    const std::uint32_t unit = spawn(kernel, gingerbread, gs::kActorTypeAgent, {0.0f, 0.0f, 0.0f});
    arm(kernel, config, *gingerbread, unit);
    gs::AgentChaserConfig chaser = chaser_of(*gingerbread);
    // Certain, so a run says what the rule does rather than what a roll did.
    chaser.chase.approach.sidestep.chance = 1.0f;
    // Straight into the pursuit: the alert swings nothing whatever leaps, so
    // only a sidestep in the pursuit says the landing swing is held back.
    chaser.sentry.alert_ticks = 1;
    const gs::AgentChaserController controller(chaser);
    std::vector<gs::AgentRuntimeState> agents(1);
    agents[0].net_id = unit;
    agents[0].actor_template_id = gingerbread->actor_template_id;
    agents[0].sentry_config = gingerbread->sentry;
    agents[0].approach_style = static_cast<std::uint8_t>(gs::AgentApproachStyle::kSidestep);
    // Settle onto the ground.
    for (int tick = 0; tick < 10; ++tick) Kernel_Update(kernel, kTick);
    SidestepRun run;
    run.before = state_of(kernel, unit).position;
    const std::uint32_t first_action = state_of(kernel, unit).action.action_instance_id;
    std::uint32_t landed_tick = 0;
    bool was_leaping = false;
    for (std::uint32_t tick = 0; tick < ticks; ++tick) {
        const KernelServerEntityState self = state_of(kernel, unit);
        const KernelServerEntityState shooter = state_of(kernel, player);
        gs::PerceptionFrame frame;
        frame.refresh(kernel);
        gs::PlayerThreat threat = threat_at(shooter.position, 0.0f, self.position);
        threat.net_id = player;
        threat.ticks_since_firing = ticks_since_firing;
        frame.set_player_threats({threat});
        controller.tick(kernel, frame, gs::whole_batch(&agents), kTick, navigation);
        Kernel_Update(kernel, kTick);
        const KernelServerEntityState after = state_of(kernel, unit);
        const bool leaping = (after.visual_flags & KERNEL_VISUAL_FLAG_LEAPING) != 0u;
        if (leaping && !run.leapt) {
            run.leapt = true;
            run.leap_tick = tick;
            run.before = self.position;
        }
        if (was_leaping && !leaping) {
            run.landed = after.position;
            landed_tick = tick;
        }
        was_leaping = leaping;
        if (after.action.action_instance_id != first_action &&
            after.action.phase != KernelActionPhase_None) {
            run.swung = true;
        }
        if (landed_tick != 0u && tick >= landed_tick + 10u) break;
    }
    Kernel_Destroy(kernel);
    return run;
}

void e_a_sidestep_waits_for_fire_and_swings_nothing(const gs::GameServerGameplayConfig& config) {
    const gs::ActorTemplateConfig* gingerbread = template_named(config, "gingerbread");
    require(gingerbread != nullptr);
    const gs::AgentApproachTuning& approach = gingerbread->chaser.approach;
    require(approach.weight_direct == 50u && approach.weight_sidestep == 20u &&
            approach.weight_flank == 30u);
    const gs::AgentSidestepTuning& sidestep = approach.sidestep;

    // Aimed at, but the player stopped firing longer ago than the grace.
    const SidestepRun idle = run_sidestep(config, nullptr, sidestep.firing_grace_ticks + 1u, 20u);
    require(!idle.leapt);
    // Firing (or charging): a leap once the reaction time is up.
    const SidestepRun fired = run_sidestep(config, nullptr, 0u, 60u);
    require(fired.leapt);
    const float across = std::fabs(fired.landed.z - fired.before.z);
    const float along = std::fabs(fired.landed.x - fired.before.x);
    std::printf("E sidestep: leapt on tick %u, %.2f m across, %.2f m along, swung %d\n",
        fired.leap_tick, across, along, fired.swung ? 1 : 0);
    require(fired.leap_tick + 1u >= sidestep.reaction_ticks &&
            fired.leap_tick <= sidestep.reaction_ticks + 2u);
    require(across >= sidestep.distance_min_meters - 0.3f &&
            across <= sidestep.distance_max_meters + 0.3f);
    require(along < 0.5f);
    require(!fired.swung);
    // Inside the grace it still counts.
    require(run_sidestep(config, nullptr, sidestep.firing_grace_ticks, 20u).leapt);

    // No safe landing on either side: a strip 1.6 m wide. It walks on.
    gs::PatrolNavigation strip;
    std::string error;
    require(test_flat_navmesh::build(&strip, -60.0f, 60.0f, -0.8f, 0.8f, 0.0f, &error));
    const SidestepRun boxed = run_sidestep(config, &strip, 0u, 30u);
    require(!boxed.leapt);
    // One side open: it lands there.
    gs::PatrolNavigation one_side;
    require(test_flat_navmesh::build(&one_side, -60.0f, 60.0f, -0.8f, 8.0f, 0.0f, &error));
    const SidestepRun open = run_sidestep(config, &one_side, 0u, 60u);
    require(open.leapt && open.landed.z > 1.5f);
    std::printf("E fallback: boxed in walks on, one side open lands at z %.2f\n", open.landed.z);
}

// The widest it strays off the straight line in, before it is near.
float flank_run(const gs::GameServerGameplayConfig& config, const gs::PatrolNavigation* navigation) {
    const gs::ActorTemplateConfig* gingerbread = template_named(config, "gingerbread");
    KernelHandle* kernel = make_kernel(config);
    const std::uint32_t player = spawn(kernel, player_template(config), gs::kActorTypePlayer, {-20.0f, 0.0f, 0.0f});
    const std::uint32_t unit = spawn(kernel, gingerbread, gs::kActorTypeAgent, {0.0f, 0.0f, 0.0f});
    arm(kernel, config, *gingerbread, unit);
    gs::AgentChaserConfig chaser = chaser_of(*gingerbread);
    const gs::AgentChaserController controller(chaser);
    std::vector<gs::AgentRuntimeState> agents(1);
    agents[0].net_id = unit;
    agents[0].actor_template_id = gingerbread->actor_template_id;
    agents[0].sentry_config = gingerbread->sentry;
    agents[0].approach_style = static_cast<std::uint8_t>(gs::AgentApproachStyle::kFlank);
    agents[0].flank_side = 1;
    agents[0].flank_angle_degrees = 90.0f;
    for (int tick = 0; tick < 10; ++tick) Kernel_Update(kernel, kTick);
    float widest = 0.0f;
    bool lost = false;
    for (int tick = 0; tick < 30 * 8; ++tick) {
        gs::PerceptionFrame frame;
        frame.refresh(kernel);
        controller.tick(kernel, frame, gs::whole_batch(&agents), kTick, navigation);
        Kernel_Update(kernel, kTick);
        const KernelServerEntityState self = state_of(kernel, unit);
        widest = std::max(widest, std::fabs(self.position.z));
        lost = lost || agents[0].sentry.state == gs::AgentSentryState::kSearch;
        if (horizontal(self.position, state_of(kernel, player).position) < 3.0f) break;
    }
    require(!lost);
    Kernel_Destroy(kernel);
    return widest;
}

void f_a_flank_goes_round_unless_there_is_no_way(const gs::GameServerGameplayConfig& config) {
    const float open = flank_run(config, nullptr);
    gs::PatrolNavigation strip;
    std::string error;
    require(test_flat_navmesh::build(&strip, -60.0f, 60.0f, -1.0f, 1.0f, 0.0f, &error));
    const float boxed = flank_run(config, &strip);
    std::printf("F flank: widest %.2f m off the line in the open, %.2f m on a 2 m strip\n",
        open, boxed);
    require(open > 4.0f);
    require(boxed < 1.0f);
}

// --- bench -----------------------------------------------------------------

void bench(const gs::GameServerGameplayConfig& config, int count) {
    const gs::ActorTemplateConfig* gingerbread = template_named(config, "gingerbread");
    gs::PatrolNavigation navigation;
    std::string error;
    require(test_flat_navmesh::build(&navigation, -98.0f, 98.0f, -98.0f, 98.0f, 0.0f, &error));
    for (const bool on : {false, true}) {
        KernelHandle* kernel = make_kernel(config);
        // Four players in a square, every agent within 8-24 m of one.
        const std::array<KernelVec3, 4> players_at{{
            {-40.0f, 0.0f, -40.0f}, {40.0f, 0.0f, -40.0f}, {-40.0f, 0.0f, 40.0f}, {40.0f, 0.0f, 40.0f}}};
        std::vector<std::uint32_t> players;
        for (const KernelVec3& at : players_at) {
            players.push_back(spawn(kernel, player_template(config), gs::kActorTypePlayer, at));
        }
        gs::AgentChaserConfig chaser = chaser_of(*gingerbread);
        if (!on) chaser.chase.approach = gs::AgentApproachTuning{};
        const gs::AgentChaserController controller(chaser);
        std::vector<gs::AgentRuntimeState> agents(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index) {
            const KernelVec3& centre = players_at[static_cast<std::size_t>(index) % 4u];
            // In front of it: an agent looks down -x, so on its player's +x
            // side, within its 45-degree half-cone.
            const float angle = 0.69f * std::sin(2.399963f * static_cast<float>(index));
            const float radius = 8.0f + 16.0f * static_cast<float>((index * 7919) % 1000) / 1000.0f;
            const KernelVec3 at{centre.x + radius * std::cos(angle), 0.0f,
                                centre.z + radius * std::sin(angle)};
            agents[static_cast<std::size_t>(index)].net_id =
                spawn(kernel, gingerbread, gs::kActorTypeAgent, at);
            arm(kernel, config, *gingerbread, agents[static_cast<std::size_t>(index)].net_id);
            agents[static_cast<std::size_t>(index)].actor_template_id = gingerbread->actor_template_id;
            agents[static_cast<std::size_t>(index)].sentry_config = gingerbread->sentry;
        }
        for (int tick = 0; tick < 10; ++tick) Kernel_Update(kernel, kTick);
        gs::PerceptionFrame frame;
        double ai_us = 0.0;
        double slice_us = 0.0;
        std::uint32_t sidesteps = 0;
        constexpr int kTicks = 150;
        for (int tick = 0; tick < kTicks; ++tick) {
            frame.refresh(kernel);
            // Every player firing, holding its aim on one of its own crowd
            // for a second at a time, then the next.
            std::vector<gs::PlayerThreat> threats;
            for (std::size_t p = 0; p < players.size(); ++p) {
                gs::PlayerThreat threat;
                threat.net_id = players[p];
                threat.position = state_of(kernel, players[p]).position;
                const std::size_t pick =
                    (p + 4u * static_cast<std::size_t>(tick / 30) * 37u) % agents.size();
                const std::size_t mine = pick - pick % 4u + p;
                const KernelVec3 at = state_of(kernel, agents[mine % agents.size()].net_id).position;
                threat.aim_direction = KernelVec3{
                    at.x - threat.position.x, at.y + 0.9f - (threat.position.y + 1.5f),
                    at.z - threat.position.z};
                threats.push_back(threat);
            }
            frame.set_player_threats(threats);
            const auto start = std::chrono::steady_clock::now();
            controller.tick(kernel, frame, gs::whole_batch(&agents), kTick, &navigation);
            const double us = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - start).count();
            ai_us += us;
            slice_us += us;
            Kernel_Update(kernel, kTick);
            if ((tick + 1) % 30 == 0) {
                int engaged = 0;
                for (const gs::AgentRuntimeState& agent : agents) {
                    engaged += gs::is_engaged(agent.sentry.state) ? 1 : 0;
                }
                std::printf("  second %d: %.1f us/tick, %d engaged\n", (tick + 1) / 30,
                    slice_us / 30.0, engaged);
                slice_us = 0.0;
            }
        }
        std::array<int, 8> states{};
        std::array<int, 4> styles{};
        for (const gs::AgentRuntimeState& agent : agents) {
            sidesteps += agent.sidesteps_this_approach;
            ++states[static_cast<std::size_t>(agent.sentry.state) % states.size()];
            ++styles[agent.approach_style % 4u];
        }
        std::printf("  states idle %d alert %d attack %d / others:", states[0], states[1], states[2]);
        for (std::size_t i = 3; i < states.size(); ++i) std::printf(" %d", states[i]);
        std::printf(" | styles undrawn %d direct %d sidestep %d flank %d\n",
            styles[0], styles[1], styles[2], styles[3]);
        std::printf("bench %d gingerbread, approach %s: controller %.1f us/tick (%.2f us/agent), "
                    "sidesteps so far %u\n",
            count, on ? "on " : "off", ai_us / kTicks, ai_us / kTicks / count, sidesteps);
        Kernel_Destroy(kernel);
    }
}

}  // namespace

int main(int argc, char** argv) {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    if (argc > 2 && std::string(argv[1]) == "--bench") {
        bench(config, std::atoi(argv[2]));
        return 0;
    }
    a_the_draw_follows_the_weights();
    b_aimed_at_is_a_narrow_cone_that_narrows_with_range();
    c_firing_is_a_hurting_action_under_way_plus_grace();
    c_the_catalog_marks_jump_and_teleport_harmless(config);
    d_a_landing_must_be_walkable_level_ground_clear_of_others();
    e_a_sidestep_waits_for_fire_and_swings_nothing(config);
    f_a_flank_goes_round_unless_there_is_no_way(config);
    std::printf("gingerbread_approach_test passed\n");
    return 0;
}
