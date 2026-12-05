// AI sprint (docs/SLIP_SPRINT_STAMINA_PLAN.md P4, §5): a chaser closing on a
// far target, and a turn_and_run running off, ask for a sprint, and the
// kernel's stamina decides how long they get one -- the same rule a player's
// sprint follows.
//
// The catalog half edits a copy of the shipped templates and checks which
// sprint settings load: movement.sprint is required, sprint_beyond_meters must
// lie past resume_distance_meters, sprint is turn_and_run's, and legged
// templates are refused one.
//
// The behavior half runs on flat ground with the tuning set in code:
//   A  a grunt (2.5 m/s, sprint 5.0) with sprint_beyond_meters 4 and a
//      target 11 m off sprints at 5 m/s, flagged SPRINTING, until it is
//      within 4 m, then runs;
//   B  the same with a 20-tick sprint: it sprints exactly 20 ticks, then
//      runs, though the target is still far;
//   C  without sprint_beyond_meters it never sprints (the control);
//   D  a mage on turn_and_run with sprint runs off flagged SPRINTING, at the
//      sprint speed; without sprint it runs at its run speed.
// The player is pinned in place every tick, and healed. The units' alert is
// cut to a tick: an alert walks, and it is the pursuit that sprints.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <yaml-cpp/yaml.h>

#include "game_server/src/agent_runtime.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_navigation.h"
#include "kernel/public/kernel_api.h"
#include "kernel/src/kernel_api_internal.h"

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
constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};

fs::path catalog_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr && test_workspace != nullptr);
    return fs::path(test_srcdir) / test_workspace / "game_server" / "gameplay_catalog";
}

// Edits one catalog file in a copy; the config it loads to, or nothing when
// it is refused.
std::optional<gs::GameServerGameplayConfig> load_after(
    const char* label, const std::string& relative,
    const std::function<void(YAML::Node&)>& edit) {
    const fs::path root = fs::path(std::getenv("TEST_TMPDIR")) / "edited";
    fs::remove_all(root);
    fs::copy(catalog_root(), root, fs::copy_options::recursive);
    const fs::path file = root / relative;
    YAML::Node node = YAML::LoadFile(file.string());
    edit(node);
    YAML::Emitter out;
    out << node;
    std::ofstream(file) << out.c_str() << "\n";
    try {
        gs::GameServerGameplayConfig config =
            gs::load_gameplay_config_from_catalog_file((root / "gameplay_catalog.yaml").string());
        std::printf("[loads] %s\n", label);
        return config;
    } catch (const std::exception& error) {
        std::printf("[refused] %s: %s\n", label, error.what());
        return std::nullopt;
    }
}

void catalog_checks() {
    const char* kMage = "entity_templates/31_gingerbread_mage.yaml";
    const char* kQuadruped = "entity_templates/21_quadruped_actor.yaml";
    const auto with = [](const std::string& sprint_block, const std::string& locomotion) {
        return [sprint_block, locomotion](YAML::Node& node) {
            // Empty: no movement.sprint at all, whatever the template ships.
            if (sprint_block.empty()) {
                node["movement"].remove("sprint");
            } else {
                node["movement"]["sprint"] = YAML::Load(sprint_block);
            }
            const YAML::Node extra = YAML::Load(locomotion);
            for (const auto& entry : extra) {
                node["ai"]["locomotion"][entry.first.as<std::string>()] = entry.second;
            }
        };
    };
    const std::string sprint =
        "{speed_meters_per_second: 3.6, sprint_ticks: 90, recover_ticks: 180}";

    // The mage holds from 16 m (stop) to 20 m (resume).
    const auto chase = load_after("mage sprint_beyond 25", kMage,
        with(sprint, "{sprint_beyond_meters: 25}"));
    require(chase.has_value());
    const gs::ActorTemplateConfig* mage = gs::find_actor_template(*chase, 31u);
    require(mage != nullptr);
    require(mage->chaser.sprint_beyond_meters == 25.0f);
    require(mage->sentry.sprint_speed_meters_per_second == 3.6f);
    require(!load_after("mage sprint_beyond without movement.sprint", kMage,
        with("", "{sprint_beyond_meters: 25}")).has_value());
    require(!load_after("mage sprint_beyond inside its resume distance", kMage,
        with(sprint, "{sprint_beyond_meters: 18}")).has_value());

    const auto run = load_after("mage turn_and_run with sprint", kMage,
        with(sprint, "{retreat: {style: turn_and_run, trigger_distance_meters: 8, "
                     "run_ticks: 60, sprint: true}}"));
    require(run.has_value());
    require(gs::find_actor_template(*run, 31u)->chaser.retreat.sprint);
    require(!load_after("mage backpedal with sprint", kMage,
        with(sprint, "{retreat: {trigger_distance_meters: 8, sprint: true}}")).has_value());
    require(!load_after("mage turn_and_run sprint without movement.sprint", kMage,
        with("", "{retreat: {style: turn_and_run, trigger_distance_meters: 8, "
                 "run_ticks: 60, sprint: true}}")).has_value());

    // Legged: its speed is bound to its swing timing.
    require(!load_after("quadruped sprint_beyond", kQuadruped,
        with(sprint, "{sprint_beyond_meters: 20}")).has_value());
}

std::vector<std::uint8_t> read_ground_scene() {
    const fs::path path = catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& candidate : config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    return 0;
}

struct Tuning {
    float sprint_speed = 0.0f;
    std::uint16_t sprint_ticks = 0;
    std::uint16_t recover_ticks = 0;
    float sprint_beyond = 0.0f;
    bool retreat_sprint = false;
    bool turn_and_run = false;
    // Run the template as shipped: none of the above is applied, only the
    // one-tick alert.
    bool shipped = false;
};

struct Outcome {
    // Ticks flagged SPRINTING, the longest unbroken run of them, and the
    // distance to the player on the last flagged tick.
    int sprinting_ticks = 0;
    int longest_sprint = 0;
    float distance_at_last_sprint = 0.0f;
    // The longest step of a flagged and of an unflagged moving tick, after
    // the first of either (which may carry the other gait's velocity).
    float sprint_step = 0.0f;
    float run_step = 0.0f;
    float closest = 1e9f;
    int retreat_ticks = 0;
    // Ticks between the end of the first sprint and the start of the second,
    // or -1 when there was no second.
    int first_gap = -1;
};

Outcome run(const char* label, const std::string& unit, const Tuning& tuning,
            float start_distance, int ticks, std::uint16_t port) {
    gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    config.spawner_carriers.clear();
    const std::uint32_t unit_id = template_id_of(config, unit);
    require(unit_id != 0u);
    for (auto* templates : {&config.actor_templates, &config.entity_templates}) {
        for (gs::ActorTemplateConfig& actor : *templates) {
            if (actor.actor_template_id != unit_id) continue;
            // Straight into the pursuit: the alert walks (it does not
            // sprint), and its 90 ticks would close the gap first.
            actor.sentry.alert_ticks = 1;
            if (tuning.shipped) continue;
            actor.movement_sprint_speed_meters_per_second = tuning.sprint_speed;
            actor.movement_sprint_ticks = tuning.sprint_ticks;
            actor.movement_sprint_recover_ticks = tuning.recover_ticks;
            actor.sentry.sprint_speed_meters_per_second = tuning.sprint_speed;
            actor.chaser.sprint_beyond_meters = tuning.sprint_beyond;
            if (tuning.turn_and_run) {
                gs::AgentRetreatTuning& retreat = actor.chaser.retreat;
                retreat = gs::AgentRetreatTuning{};
                retreat.style = gs::AgentRetreatStyle::kTurnAndRun;
                retreat.trigger_distance_meters = 8.0f;
                retreat.run_ticks = 60;
                retreat.fire_while_retreating = false;
                retreat.sprint = tuning.retreat_sprint;
            }
        }
    }
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 64;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartDedicatedServer(kernel, port));
    gs::GameServer game_server(kernel, config);
    std::array<KernelEvent, 256> events{};
    const auto step = [&]() {
        game_server.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t count = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
    };
    const auto state_of = [&](std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, net_id, &state));
        return state;
    };
    const auto create = [&](std::uint32_t template_id, const KernelVec3& position) {
        KernelServerEntityCreateInfo create_info{};
        create_info.struct_size = sizeof(create_info);
        create_info.entity_template_id = template_id;
        create_info.position = position;
        create_info.rotation = kIdentityRotation;
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
        return net_id;
    };

    const std::uint32_t agent_id = create(unit_id, {0.0f, 1.0f, 0.0f});
    for (int i = 0; i < 20; ++i) step();
    // In front of it: an agent looks down its local -x.
    const KernelVec3 agent_start = state_of(agent_id).position;
    KernelVec3 player_at{agent_start.x - start_distance, agent_start.y + 0.5f, agent_start.z};
    const std::uint32_t player = create(template_id_of(config, "player"), player_at);
    KernelAgentVisionConfig vision{};
    vision.struct_size = sizeof(vision);
    vision.camp = KernelAgentCamp_PlayerSide;
    require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
    const std::uint16_t full_hp = state_of(player).max_hp;

    Outcome outcome;
    int unbroken = 0;
    bool was_sprinting = false;
    bool was_moving = false;
    int sprints = 0;
    int gap = 0;
    KernelVec3 before = agent_start;
    for (int tick = 0; tick < ticks; ++tick) {
        const KernelServerEntityState player_state = state_of(player);
        require(Kernel_ServerSetEntityTransform(kernel, player, &player_at, &player_state.rotation));
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        step();
        const KernelServerEntityState after = state_of(agent_id);
        const bool sprinting = (after.visual_flags & KERNEL_VISUAL_FLAG_SPRINTING) != 0u;
        const float stride =
            std::hypot(after.position.x - before.x, after.position.z - before.z);
        const float distance =
            std::hypot(after.position.x - player_at.x, after.position.z - player_at.z);
        outcome.closest = std::min(outcome.closest, distance);
        if (sprinting && !was_sprinting) {
            if (++sprints == 2) outcome.first_gap = gap;
        }
        if (!sprinting && sprints == 1) ++gap;
        if (sprinting) {
            ++outcome.sprinting_ticks;
            outcome.longest_sprint = std::max(outcome.longest_sprint, ++unbroken);
            outcome.distance_at_last_sprint = distance;
            if (was_sprinting) outcome.sprint_step = std::max(outcome.sprint_step, stride);
        } else {
            unbroken = 0;
            if (was_moving && !was_sprinting && stride > 1e-3f) {
                outcome.run_step = std::max(outcome.run_step, stride);
            }
        }
        for (const gs::AgentRuntimeState& candidate :
             game_server.agent_runtime_manager().agents()) {
            if (candidate.net_id == agent_id && candidate.retreating) ++outcome.retreat_ticks;
        }
        was_sprinting = sprinting;
        was_moving = stride > 1e-3f;
        before = after.position;
    }
    std::printf("[%s] sprinting %d ticks (longest %d, last at %.2f m) | sprint step %.4f, "
                "run step %.4f | closest %.2f m | retreat %d ticks\n",
                label, outcome.sprinting_ticks, outcome.longest_sprint,
                outcome.distance_at_last_sprint, outcome.sprint_step, outcome.run_step,
                outcome.closest, outcome.retreat_ticks);
    Kernel_Destroy(kernel);
    return outcome;
}

bool near(float value, float expected) { return std::fabs(value - expected) < 0.01f; }

}  // namespace

int main() {
    catalog_checks();

    // A: sprints from 11 m until within 4 m, at 5 m/s, then runs.
    Tuning grunt{5.0f, 90, 180, 4.0f, false, false};
    const Outcome a = run("A grunt sprint_beyond 4", "chaser_grunt", grunt, 11.0f, 150, 8102);
    require(a.sprinting_ticks > 20);
    require(a.longest_sprint == a.sprinting_ticks);  // one sprint, unbroken
    require(near(a.sprint_step, 5.0f * kTickSeconds));
    // Decided before the step: the last sprint starts past 4 m and its stride
    // may end up to one sprint step inside.
    require(a.distance_at_last_sprint > 4.0f - 5.0f * kTickSeconds - 0.01f &&
            a.distance_at_last_sprint < 4.0f + 0.4f);
    require(a.closest < 3.0f);  // it went on in at a run
    require(a.run_step < 2.5f * kTickSeconds + 0.01f);

    // B: a 20-tick sprint runs dry far from the target, runs until a fifth of
    // its stamina is back -- 40-tick recovery: 8 ticks -- and sprints again.
    Tuning short_sprint = grunt;
    short_sprint.sprint_ticks = 20;
    short_sprint.recover_ticks = 40;
    const Outcome b = run("B grunt 20-tick sprint", "chaser_grunt", short_sprint, 11.0f, 60, 8103);
    require(b.longest_sprint == 20);
    std::printf("    B gap between sprints %d ticks\n", b.first_gap);
    require(b.first_gap == 8);

    // C: no sprint_beyond_meters, no sprint, though it has the gait.
    Tuning control = grunt;
    control.sprint_beyond = 0.0f;
    const Outcome c = run("C grunt, no sprint_beyond", "chaser_grunt", control, 11.0f, 150, 8104);
    require(c.sprinting_ticks == 0);
    require(c.closest < 3.0f);

    // D: a mage that turns and runs from a player 5 m off, with and without
    // sprint. The mage runs at 1.8 m/s; its sprint here is 3.6.
    Tuning flee{3.6f, 90, 180, 0.0f, true, true};
    const Outcome d = run("D mage turn_and_run sprint", "gingerbread_mage", flee, 5.0f, 90, 8105);
    require(d.retreat_ticks > 30);
    require(d.sprinting_ticks > 30);
    require(near(d.sprint_step, 3.6f * kTickSeconds));
    Tuning walk_off = flee;
    walk_off.retreat_sprint = false;
    const Outcome e = run("D' mage turn_and_run, no sprint", "gingerbread_mage", walk_off, 5.0f,
                          90, 8106);
    require(e.retreat_ticks > 30);
    require(e.sprinting_ticks == 0);
    require(e.run_step < 1.8f * kTickSeconds + 0.01f);

    // The shipped set (P4b): five chasers sprint beyond 6 m, the archer and
    // the mage turn and sprint off. Each between the player's run (4.0) and
    // sprint (6.0) -- the ranged two below it.
    struct Shipped { std::uint32_t id; float run; float sprint; std::uint16_t ticks;
                     std::uint16_t recover; bool chaser; };
    const gs::GameServerGameplayConfig shipped_config = gs::default_game_server_gameplay_config();
    for (const Shipped& unit : {Shipped{26, 2.5f, 4.5f, 90, 270, true},
                                Shipped{35, 2.5f, 4.5f, 90, 270, true},
                                Shipped{30, 3.2f, 5.0f, 90, 270, true},
                                Shipped{33, 2.2f, 4.0f, 60, 300, true},
                                Shipped{34, 2.2f, 4.0f, 60, 300, true},
                                Shipped{41, 2.0f, 3.6f, 90, 270, false},
                                Shipped{31, 1.8f, 3.4f, 90, 270, false}}) {
        const gs::ActorTemplateConfig* actor = gs::find_actor_template(shipped_config, unit.id);
        require(actor != nullptr);
        require(actor->move_speed_meters_per_second == unit.run);
        require(actor->movement_sprint_speed_meters_per_second == unit.sprint);
        require(actor->movement_sprint_ticks == unit.ticks);
        require(actor->movement_sprint_recover_ticks == unit.recover);
        require(actor->movement_sprint_speed_meters_per_second < 6.0f);
        if (unit.chaser) {
            require(actor->chaser.sprint_beyond_meters == 6.0f);
            require(!actor->chaser.retreat.sprint);
        } else {
            require(actor->chaser.sprint_beyond_meters == 0.0f);
            require(actor->chaser.retreat.style == gs::AgentRetreatStyle::kTurnAndRun);
            require(actor->chaser.retreat.sprint);
            require(actor->chaser.retreat.run_ticks == 45u);
        }
    }
    // Nothing else sprints.
    int sprinters = 0;
    for (const gs::ActorTemplateConfig& actor : shipped_config.actor_templates) {
        if (actor.chaser.sprint_beyond_meters > 0.0f || actor.chaser.retreat.sprint) ++sprinters;
    }
    require(sprinters == 7);

    // The shipped grunt from 11 m: sprints at 4.5 m/s, runs the last 6 m.
    Tuning as_shipped;
    as_shipped.shipped = true;
    const Outcome f = run("F shipped grunt", "chaser_grunt", as_shipped, 11.0f, 150, 8107);
    require(f.sprinting_ticks > 10);
    require(f.longest_sprint == f.sprinting_ticks);
    require(near(f.sprint_step, 4.5f * kTickSeconds));
    require(f.distance_at_last_sprint > 6.0f - 4.5f * kTickSeconds - 0.01f &&
            f.distance_at_last_sprint < 6.4f);
    require(f.closest < 3.0f);
    // The shipped mage from 5 m: turns and sprints off at 3.4 m/s for its 45
    // ticks.
    const Outcome g = run("G shipped mage", "gingerbread_mage", as_shipped, 5.0f, 90, 8108);
    require(g.retreat_ticks >= 40);
    require(g.sprinting_ticks >= 40);
    require(near(g.sprint_step, 3.4f * kTickSeconds));

    std::printf("ai_sprint_test passed\n");
    return 0;
}
