// The altars' components (ALTAR_ADJUSTMENT_PLAN AL1), against the shipped
// catalog on a flat ground: four ways to unlock one (hold, guards, wait, instant)
// and two things it can give (items by the party's size, and the marks), read
// back through GameRuleDirector::altars() and through MISSION_STATE, which is
// made of it.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "game_server/src/game_rule_director.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/mission_state.h"
#include "game_server/tests/mission_state_wire.h"
#include "kernel/public/kernel_api.h"

namespace gs = network_example::game_server;
namespace wire = mission_state_wire;

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kFacing{0.0f, 0.0f, 0.0f, 1.0f};
using State = gs::GameRuleDirector::AltarStatus::State;

std::vector<std::uint8_t> read_ground_scene() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr && test_workspace != nullptr);
    std::ifstream file(
        std::filesystem::path(test_srcdir) / test_workspace /
            "game_server/gameplay_catalog/mesh_assets/jolt/plane_200x200.joltmesh",
        std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const gs::EntityTemplateConfig& candidate : config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    std::fprintf(stderr, "no template %s\n", name.c_str());
    std::abort();
}

// A server on the plane, and one rule run beside its own directors, sharing
// their spawner.
struct World {
    explicit World(const gs::GameServerGameplayConfig& shipped, std::uint16_t port)
        : config(shipped), scene(read_ground_scene()) {
        config.game_rules.clear();
        config.world_rule_spawns.clear();
        config.patrols.clear();
        KernelConfig kernel_config{};
        kernel_config.mode = KernelMode_DedicatedServer;
        kernel_config.tick.server_tick_rate = 30;
        kernel_config.tick.snapshot_rate = 30;
        kernel_config.max_events = 256;
        kernel_config.max_render_states = 64;
        kernel = Kernel_Create(&kernel_config);
        require(kernel != nullptr);
        require(gs::load_kernel_gameplay_catalog(kernel, config));
        KernelStaticCollisionSceneConfig ground{};
        ground.struct_size = sizeof(ground);
        ground.artifact_bytes = scene.data();
        ground.artifact_size = static_cast<std::uint32_t>(scene.size());
        ground.scene_id = config.static_collision_scene.scene_id;
        ground.collider_id = config.static_collision_scene.collider_id;
        ground.collision_layer = config.static_collision_scene.collision_layer;
        require(Kernel_SetStaticCollisionScene(kernel, &ground));
        require(Kernel_StartDedicatedServer(kernel, port));
        server = std::make_unique<gs::GameServer>(kernel, config);
    }
    ~World() {
        server.reset();
        Kernel_Destroy(kernel);
    }

    void run(int ticks) {
        for (int tick = 0; tick < ticks; ++tick) {
            // Ahead of the agents, as the server runs its own: what they do this
            // tick is decided from where the rule left them.
            if (director != nullptr) {
                gs::AgentBudget budget;
                budget.ceiling = budget_ceiling;
                budget.live = budget_live;
                director->tick(kernel, nullptr, &budget, &server->agent_runtime_manager().spawner_director());
            }
            server->tick(kTickSeconds);
            Kernel_Update(kernel, kTickSeconds);
        }
    }
    bool run_until(int most, const std::function<bool()>& done) {
        for (int tick = 0; tick < most; ++tick) {
            if (done()) return true;
            run(1);
        }
        return done();
    }
    std::uint32_t add_player(const KernelVec3& at) {
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        info.entity_template_id = template_id_of(config, "player");
        info.position = at;
        info.rotation = kFacing;
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &info, &net_id));
        require(Kernel_ServerSetEntityHealth(kernel, net_id, 100u));
        return net_id;
    }
    void move(std::uint32_t net_id, const KernelVec3& to) {
        require(Kernel_ServerSetEntityTransform(kernel, net_id, &to, &kFacing));
    }
    KernelServerEntityState state(std::uint32_t net_id) {
        KernelServerEntityState out{};
        out.struct_size = sizeof(out);
        require(Kernel_ServerGetEntityState(kernel, net_id, &out));
        return out;
    }
    // Doors standing now.
    std::uint32_t doors() {
        std::array<KernelServerEntityState, 128> states{};
        for (KernelServerEntityState& s : states) s.struct_size = sizeof(s);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, KernelEntityType_Prop, states.data(), static_cast<std::uint32_t>(states.size()));
        const std::uint32_t door = template_id_of(config, "reinforcement_portal");
        return static_cast<std::uint32_t>(std::count_if(
            states.begin(), states.begin() + count, [door](const KernelServerEntityState& s) {
                return s.valid != 0u && s.entity_template_id == door;
            }));
    }
    void start(std::vector<gs::GameRuleNodeConfig> nodes) {
        gs::GameRuleConfig rule;
        rule.name = "altars";
        rule.nodes = std::move(nodes);
        director = std::make_unique<gs::GameRuleDirector>(std::vector<gs::GameRuleConfig>{rule});
        run(4);
    }
    gs::GameRuleDirector::AltarStatus altar(std::size_t index = 0) { return director->altars().at(index); }
    // As a client has it, off the wire.
    wire::Mission mission() {
        wire::Mission out;
        require(wire::read(gs::encode_mission_state(gs::describe_mission(kernel, *director)), &out));
        return out;
    }
    void light(std::size_t index = 0) {
        director->note_activated(altar(index).net_id);
        run(2);
    }
    const gs::GameRuleDirector::RuleRuntime& runtime() { return director->runtimes()[0]; }

    gs::GameServerGameplayConfig config;
    std::vector<std::uint8_t> scene;
    KernelHandle* kernel = nullptr;
    std::unique_ptr<gs::GameServer> server;
    std::unique_ptr<gs::GameRuleDirector> director;
    std::uint32_t budget_ceiling = 0;
    std::uint32_t budget_live = 0;
};

gs::GameRuleNodeConfig altar_node(const World& world, std::uint32_t id, const KernelVec3& at) {
    gs::GameRuleNodeConfig node;
    node.node_id = id;
    node.condition_type = gs::GameRuleConditionType::kGroupActivated;
    node.condition_group_id = id;
    node.has_spawn_effect = true;
    node.optional = true;
    node.spawn.group_id = id;
    node.spawn.count = 1;
    node.spawn.entity_template_id = template_id_of(world.config, "mission_altar_staff");
    node.spawn.position = at;
    return node;
}

gs::GameRuleRewardConfig item_reward(
    const World& world, const std::string& name, std::array<std::uint32_t, 4> counts) {
    gs::GameRuleRewardConfig reward;
    reward.type = gs::GameRuleRewardType::kItems;
    for (const gs::ItemTemplateConfig& item : world.config.item_templates) {
        if (item.name != name) continue;
        reward.item_template_id = item.definition.item_template_id;
        reward.is_weapon = item.definition.is_weapon != 0u;
    }
    require(reward.item_template_id != 0u);
    reward.count_by_players = counts;
    return reward;
}

gs::GameRuleGuardsConfig warriors(const World& world, std::uint32_t count) {
    gs::GameRuleGuardsConfig guards;
    guards.members.push_back(
        {"gingerbread_warrior", template_id_of(world.config, "gingerbread_warrior"), count, 700u});
    guards.kind_id = GAME_SERVER_GUARD_KIND_WARRIOR;
    guards.portal_template_id = template_id_of(world.config, "reinforcement_portal");
    return guards;
}

float from(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

// Lit is unlocked; how many it gives goes by who is in the level then, the
// dead among them, and more than four count as four.
void an_instant_altar_gives_by_the_party_size(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7461);
    std::vector<gs::GameRuleNodeConfig> nodes;
    for (std::uint32_t k = 0; k < 5u; ++k) {
        nodes.push_back(altar_node(world, k + 1u, KernelVec3{20.0f * static_cast<float>(k) - 40.0f, 0.0f, 0.0f}));
        nodes.back().reward = k == 0u
            ? item_reward(world, "fungible_demo_potion", {4u, 4u, 8u, 8u})
            : item_reward(world, "stateful_weapon_call_lightning", {1u, 2u, 2u, 3u});
    }
    std::vector<std::uint32_t> players{world.add_player(KernelVec3{0.0f, 0.0f, 20.0f})};
    world.start(nodes);
    require(world.altar(0).function == gs::GameRuleAltarFunction::kSupplies);
    require(world.altar(1).function == gs::GameRuleAltarFunction::kStaff);
    require(world.altar(0).unlock == gs::GameRuleUnlockType::kInstant);
    require(world.altar(0).state == State::kOpen && world.altar(0).progress == 0.0f);
    wire::Mission mission = world.mission();
    require(mission.phase == GAME_SERVER_MISSION_PHASE_ALTARS && mission.objectives.size() == 5u);
    require(mission.objectives[0].kind == GAME_SERVER_MISSION_OBJECTIVE_ALTAR);
    require(mission.objectives[0].function == GAME_SERVER_ALTAR_FUNCTION_SUPPLIES);
    require(mission.objectives[1].function == GAME_SERVER_ALTAR_FUNCTION_STAFF);
    require(mission.objectives[0].unlock == GAME_SERVER_ALTAR_UNLOCK_INSTANT);
    require(mission.objectives[0].state == GAME_SERVER_MISSION_OBJECTIVE_OPEN);
    require(mission.objectives[0].hp == 0u && mission.objectives[0].max_hp == 1000u);
    require(mission.objectives[0].net_id == world.altar(0).net_id && mission.objectives[0].at.x == -40.0f);
    world.light(0);
    require(world.altar(0).state == State::kDone && world.altar(0).progress == 1.0f);
    mission = world.mission();
    require(mission.objectives[0].state == GAME_SERVER_MISSION_OBJECTIVE_DONE);
    require(mission.objectives[0].hp == 1000u && mission.objectives[0].total == 0u);
    require(world.runtime().drop_items.size() == 4u && world.runtime().reward_items.empty());
    // 1, 2, 4 (one of them dead) and 5 players: 1, 2, 3 and 3 staffs.
    const auto lit_gives = [&](std::size_t altar, std::size_t expected) {
        const std::size_t before = world.runtime().reward_items.size();
        world.light(altar);
        require(world.runtime().reward_items.size() == before + expected);
    };
    lit_gives(1, 1u);
    players.push_back(world.add_player(KernelVec3{2.0f, 0.0f, 20.0f}));
    lit_gives(2, 2u);
    players.push_back(world.add_player(KernelVec3{4.0f, 0.0f, 20.0f}));
    players.push_back(world.add_player(KernelVec3{6.0f, 0.0f, 20.0f}));
    require(Kernel_ServerSetEntityHealth(world.kernel, players[0], 0u));
    lit_gives(3, 3u);
    world.add_player(KernelVec3{8.0f, 0.0f, 20.0f});
    lit_gives(4, 3u);
    require(world.runtime().drop_items.size() == 4u);
    // Staffs are taken back with the level: they carry the map-weapon tag.
    for (const KernelItemInstanceId item : world.runtime().reward_items) {
        KernelItemInstanceView view{};
        view.struct_size = sizeof(view);
        require(Kernel_GetItemInstance(world.kernel, item, &view));
        require(view.drop_tag == KERNEL_DROP_TAG_MAP_WEAPON);
    }
}

// The time runs from the lighting with nobody near, and with nobody alive; the
// reward comes at the end of it, once.
void a_wait_runs_out_whoever_leaves(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7480);
    gs::GameRuleNodeConfig node = altar_node(world, 1, KernelVec3{0.0f, 0.0f, 0.0f});
    node.wait_ticks = 90;
    node.reward = item_reward(world, "stateful_weapon_tornado", {1u, 1u, 2u, 2u});
    const std::uint32_t player = world.add_player(KernelVec3{3.0f, 0.0f, 0.0f});
    world.start({node});
    require(world.altar().unlock == gs::GameRuleUnlockType::kWait && world.altar().state == State::kOpen);
    // Nothing runs before it is lit.
    world.run(120);
    wire::Objective told = world.mission().objectives[0];
    require(told.unlock == GAME_SERVER_ALTAR_UNLOCK_WAIT && told.state == GAME_SERVER_MISSION_OBJECTIVE_OPEN);
    require(told.guard_kind == GAME_SERVER_GUARD_KIND_NONE);
    require(told.hp == 0u && told.max_hp == 1000u && told.left == 30u && told.total == 30u);

    world.director->note_activated(world.altar().net_id);
    require(world.run_until(4, [&] { return world.altar().state == State::kUnlocking; }));
    world.move(player, KernelVec3{70.0f, 0.0f, 70.0f});
    world.run(45);
    told = world.mission().objectives[0];
    std::printf("[wait] halfway: hp %u, left %u of %u\n", told.hp, told.left, told.total);
    require(told.state == GAME_SERVER_MISSION_OBJECTIVE_WAITING && told.unlock == GAME_SERVER_ALTAR_UNLOCK_WAIT);
    require(told.hp > 450u && told.hp < 550u && told.left > 13u && told.left < 17u && told.total == 30u);
    require(world.runtime().reward_items.empty() && world.director->patrol_combat_zones().empty());
    require(Kernel_ServerSetEntityHealth(world.kernel, player, 0u));
    // Pressing it again starts nothing over.
    world.director->note_activated(world.altar().net_id);
    world.run(40);
    require(world.altar().state == State::kUnlocking);
    require(world.run_until(8, [&] { return world.altar().state == State::kDone; }));
    told = world.mission().objectives[0];
    require(told.state == GAME_SERVER_MISSION_OBJECTIVE_DONE && told.unlock == GAME_SERVER_ALTAR_UNLOCK_WAIT);
    require(told.hp == 1000u && told.left == 0u && told.total == 30u);
    require(world.runtime().reward_items.size() == 1u);
    world.run(120);
    require(world.runtime().reward_items.size() == 1u);
}

// Out of the circle the time stops where it was; the reveal then marks every
// altar still to do, the king's among them, and an altar done loses its mark.
void a_hold_pauses_and_a_reveal_marks_what_is_left(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7462);
    gs::GameRuleNodeConfig hold = altar_node(world, 1, KernelVec3{0.0f, 0.0f, 0.0f});
    hold.hold_ticks = 60;
    hold.hold_radius = 10.0f;
    hold.reward.type = gs::GameRuleRewardType::kReveal;
    gs::GameRuleNodeConfig other = altar_node(world, 2, KernelVec3{40.0f, 0.0f, 0.0f});
    gs::GameRuleNodeConfig king = altar_node(world, 3, KernelVec3{-60.0f, 0.0f, 0.0f});
    king.hold_ticks = 60;
    king.hold_radius = 10.0f;
    king.boss.entity_template_id = template_id_of(world.config, "gingerbread_king");
    king.boss.time_limit_ticks = 9000;
    const std::uint32_t player = world.add_player(KernelVec3{3.0f, 0.0f, 0.0f});
    world.start({hold, other, king});
    require(world.altar(0).function == gs::GameRuleAltarFunction::kReveal);
    require(world.altar(0).unlock == gs::GameRuleUnlockType::kHold);
    require(world.altar(2).is_boss_altar && !world.altar(0).is_boss_altar);
    // How long it takes is told before it is lit.
    wire::Objective held = world.mission().objectives[0];
    require(held.function == GAME_SERVER_ALTAR_FUNCTION_REVEAL && held.unlock == GAME_SERVER_ALTAR_UNLOCK_HOLD);
    require(held.state == GAME_SERVER_MISSION_OBJECTIVE_OPEN && held.left == 20u && held.total == 20u);
    require(world.mission().objectives[2].boss() && !held.boss());
    world.light(0);
    world.run(20);
    held = world.mission().objectives[0];
    require(held.state == GAME_SERVER_MISSION_OBJECTIVE_HOLDING);
    require(held.hp > 200u && held.hp < 600u && held.max_hp == 1000u);
    require(held.left > 8u && held.left < 17u && held.total == 20u);
    require(world.altar(0).state == State::kUnlocking);
    require(world.altar(0).progress > 0.2f && world.altar(0).progress < 0.6f);
    world.move(player, KernelVec3{20.0f, 0.0f, 0.0f});
    world.run(3);
    const std::uint32_t left = world.altar(0).ticks_left;
    world.run(90);
    require(world.altar(0).state == State::kPaused && world.altar(0).ticks_left == left);
    require(!world.altar(1).marked && !world.altar(2).marked);
    require(world.mission().objectives[0].state == GAME_SERVER_MISSION_OBJECTIVE_HOLD_PAUSED);
    for (const wire::Objective& objective : world.mission().objectives) require(!objective.marked());
    world.move(player, KernelVec3{3.0f, 0.0f, 0.0f});
    require(world.run_until(80, [&] { return world.altar(0).state == State::kDone; }));
    require(!world.altar(0).marked && world.altar(1).marked && world.altar(2).marked);
    held = world.mission().objectives[0];
    require(held.hp == 1000u && held.left == 0u && held.total == 20u && !held.marked());
    require(world.mission().objectives[1].marked() && world.mission().objectives[2].marked());
    world.light(1);
    require(world.altar(1).state == State::kDone && !world.altar(1).marked && world.altar(2).marked);
    require(!world.mission().objectives[1].marked() && world.mission().objectives[2].marked());
}

// Out through a door once, whole; the progress is the health they lost; dead
// players leave it all as it was; unlocked when the last one dies.
void guards_come_once_and_unlock_when_dead(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7463);
    gs::GameRuleNodeConfig altar = altar_node(world, 1, KernelVec3{0.0f, 0.0f, 0.0f});
    altar.guards = warriors(world, 3u);
    altar.patrol_combat = true;
    altar.reward = item_reward(world, "stateful_weapon_tornado", {1u, 1u, 2u, 2u});
    const std::uint32_t player = world.add_player(KernelVec3{0.0f, 0.0f, -80.0f});
    world.start({altar});
    require(world.altar().unlock == gs::GameRuleUnlockType::kGuards);
    require(world.doors() == 0u && world.director->patrol_combat_zones().empty());
    const auto told = [&] { return world.mission().objectives[0]; };
    require(told().unlock == GAME_SERVER_ALTAR_UNLOCK_GUARDS && told().left == 3u && told().total == 3u);
    require(told().guard_kind == GAME_SERVER_GUARD_KIND_WARRIOR);
    world.light();
    // Behind the door they are still to kill, but nobody to show.
    require(told().state == GAME_SERVER_MISSION_OBJECTIVE_GUARDS && told().hp == 0u && told().left == 3u);
    require(world.mission().guards.empty());
    require(world.altar().state == State::kUnlocking && world.altar().progress == 0.0f);
    // The door is the warning: there, and nobody out of it yet.
    require(world.doors() == 1u && world.altar().guard_net_ids.empty());
    require(world.director->patrol_combat_zones().size() == 1u);
    require(world.run_until(300, [&] { return !world.altar().guard_net_ids.empty(); }));
    const std::vector<std::uint32_t> guards = world.altar().guard_net_ids;
    require(guards.size() == 3u);
    require(world.mission().guards.size() == 3u);
    for (std::size_t k = 0; k < 3u; ++k) {
        require(world.mission().guards[k].net_id == guards[k] && world.mission().guards[k].objective == 0u);
    }
    world.run(120);
    require(world.doors() == 0u);
    for (const std::uint32_t guard : guards) {
        const float distance = from(world.state(guard).position, KernelVec3{0.0f, 0.0f, 0.0f});
        std::printf("[guards] %u stands %.1f m from the altar\n", guard, distance);
        require(distance > 3.0f && distance < 15.0f);
    }

    // 700 and then 350 of 2100.
    require(Kernel_ServerSetEntityHealth(world.kernel, guards[0], 0u));
    world.run(3);
    require(std::abs(world.altar().progress - 1.0f / 3.0f) < 1e-3f);
    require(world.altar().guard_net_ids.size() == 2u);
    require(told().hp == 333u && told().left == 2u && told().total == 3u);
    require(told().guard_kind == GAME_SERVER_GUARD_KIND_WARRIOR);
    require(world.mission().guards.size() == 2u && world.mission().guards[0].net_id == guards[1]);
    require(Kernel_ServerSetEntityHealth(world.kernel, guards[1], 350u));
    world.run(3);
    require(std::abs(world.altar().progress - 0.5f) < 1e-3f);
    // Everyone dead, for a while: nothing heals, nobody new comes.
    require(Kernel_ServerSetEntityHealth(world.kernel, player, 0u));
    world.run(400);
    require(std::abs(world.altar().progress - 0.5f) < 1e-3f);
    require(world.altar().guard_net_ids.size() == 2u && world.doors() == 0u);
    require(world.altar().state == State::kUnlocking && world.runtime().reward_items.empty());

    require(Kernel_ServerSetEntityHealth(world.kernel, guards[1], 0u));
    require(Kernel_ServerSetEntityHealth(world.kernel, guards[2], 0u));
    world.run(3);
    require(world.altar().state == State::kDone && world.altar().progress == 1.0f);
    require(world.runtime().reward_items.size() == 1u);
    require(world.director->patrol_combat_zones().empty());
    require(told().state == GAME_SERVER_MISSION_OBJECTIVE_DONE && told().hp == 1000u && told().left == 0u);
    require(world.mission().guards.empty());
}

// The HUD's first line in each of its five states, and the king leaving
// unbeaten, from the message alone.
void the_king_is_told_stage_by_stage(const gs::GameServerGameplayConfig& shipped) {
    using wire::MainTask;
    // The king first or the charge first, or a king who runs out of time.
    enum class Way { kKingFirst, kChargeFirst, kTimedOut };
    for (const Way way : {Way::kKingFirst, Way::kChargeFirst, Way::kTimedOut}) {
        World world(shipped, static_cast<std::uint16_t>(7467 + static_cast<int>(way)));
        gs::GameRuleNodeConfig altar = altar_node(world, 1, KernelVec3{0.0f, 0.0f, 0.0f});
        altar.optional = false;
        altar.hold_ticks = way == Way::kTimedOut ? 90 : 60;
        altar.hold_radius = 10.0f;
        altar.boss.entity_template_id = template_id_of(world.config, "gingerbread_king");
        altar.boss.distance_meters = 14.0f;
        altar.boss.time_limit_ticks = way == Way::kTimedOut ? 45 : 9000;
        altar.boss.must_defeat = true;
        const std::uint32_t player = world.add_player(KernelVec3{3.0f, 0.0f, 0.0f});
        // He is not what this is about: the player lives and stays.
        const auto stay = [&](int most, const std::function<bool()>& done) {
            for (int tick = 0; tick < most && !done(); ++tick) {
                require(Kernel_ServerSetEntityHealth(world.kernel, player, 100u));
                world.move(player, KernelVec3{3.0f, 0.0f, 0.0f});
                world.run(1);
            }
            return done();
        };
        const auto task = [&] { return wire::main_task(world.mission()); };
        world.start({altar});
        require(world.mission().objectives.size() == 1u && task() == MainTask::kFindAltar);
        world.light();
        require(stay(10, [&] { return world.mission().objectives.size() == 2u; }));
        const wire::Mission fight = world.mission();
        const wire::Objective king = fight.objectives[1];
        require(fight.phase == GAME_SERVER_MISSION_PHASE_BOSS && fight.countdown_ms > 0u);
        require(king.kind == GAME_SERVER_MISSION_OBJECTIVE_KILL && king.boss());
        require(king.net_id != 0u && king.hp > 0u && king.hp <= king.max_hp);
        require(task() == MainTask::kDefeatKing);
        const auto charged = [&] {
            return world.mission().objectives[0].state == GAME_SERVER_MISSION_OBJECTIVE_DONE;
        };
        if (way == Way::kChargeFirst) {
            require(stay(120, charged));
            require(task() == MainTask::kDefeatKingGateOpen);
            require(Kernel_ServerSetEntityHealth(world.kernel, king.net_id, 0u));
            world.run(3);
        } else {
            if (way == Way::kKingFirst) {
                require(Kernel_ServerSetEntityHealth(world.kernel, king.net_id, 0u));
            }
            require(stay(80, [&] { return task() == MainTask::kFinishCharging; }));
            require(world.mission().objectives[1].state ==
                (way == Way::kTimedOut ? GAME_SERVER_MISSION_OBJECTIVE_TIMED_OUT
                                       : GAME_SERVER_MISSION_OBJECTIVE_DONE));
            require(world.mission().objectives[1].net_id == 0u && !charged());
            require(stay(120, charged));
        }
        require(task() == MainTask::kLeave);
    }
}

// No room: no door, no part of the squad, however long; and when the room goes
// while the door stands, it closes empty and another opens later.
void guards_wait_for_the_agent_budget(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7464);
    gs::GameRuleNodeConfig altar = altar_node(world, 1, KernelVec3{0.0f, 0.0f, 0.0f});
    altar.guards = warriors(world, 3u);
    world.add_player(KernelVec3{0.0f, 0.0f, -80.0f});
    world.budget_ceiling = 10u;
    world.budget_live = 8u;
    world.start({altar});
    world.light();
    world.run(600);
    require(world.doors() == 0u && world.altar().guard_net_ids.empty());
    require(world.altar().state == State::kUnlocking && world.altar().progress == 0.0f);
    world.budget_live = 7u;
    require(world.run_until(30, [&] { return world.doors() == 1u; }));
    // The door is lost before anyone is out (a full budget closes it the same
    // way): it still owes all three.
    require(Kernel_ServerDestroyEntity(
        world.kernel, world.runtime().guards[0].carrier_net_id, KernelDespawnReason_Expired));
    world.budget_live = 8u;
    world.run(300);
    require(world.doors() == 0u && world.altar().guard_net_ids.empty() && world.altar().progress == 0.0f);
    require(world.runtime().guards[0].pending_template_ids.size() == 3u);
    world.budget_live = 0u;
    require(world.run_until(400, [&] { return world.altar().guard_net_ids.size() == 3u; }));
}

// Away for return_ticks, a door opens and the same guard steps out of it, its
// health as it was; one that comes back by itself is left alone.
void a_guard_that_leaves_is_put_back(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7465);
    gs::GameRuleNodeConfig altar = altar_node(world, 1, KernelVec3{0.0f, 0.0f, 0.0f});
    altar.guards = warriors(world, 2u);
    world.add_player(KernelVec3{0.0f, 0.0f, -80.0f});
    world.start({altar});
    world.light();
    require(world.run_until(300, [&] { return world.altar().guard_net_ids.size() == 2u; }));
    world.run(120);
    const std::uint32_t guard = world.altar().guard_net_ids[0];
    require(Kernel_ServerSetEntityHealth(world.kernel, guard, 300u));
    const KernelVec3 far{70.0f, 0.0f, 40.0f};
    const KernelVec3 altar_at{0.0f, 0.0f, 0.0f};
    // It walks home meanwhile, but slowly.
    world.move(guard, far);
    world.run(280);
    require(world.doors() == 0u && from(world.state(guard).position, altar_at) > 30.0f);
    require(world.run_until(40, [&] { return world.doors() == 1u; }));
    world.move(guard, far);
    require(world.run_until(240, [&] { return from(world.state(guard).position, altar_at) < 15.0f; }));
    require(world.state(guard).hp == 300u);
    require(world.run_until(60, [&] { return world.doors() == 0u; }));
    require(world.altar().guard_net_ids.size() == 2u);

    // Gone and back within the time.
    world.move(guard, far);
    world.run(200);
    world.move(guard, KernelVec3{8.0f, 0.0f, 0.0f});
    world.run(200);
    require(world.doors() == 0u && !world.runtime().guards[0].members[0].away);

    // Killed out there, it is dead: no door is left standing for it.
    world.move(guard, far);
    require(world.run_until(320, [&] { return world.doors() == 1u; }));
    require(Kernel_ServerSetEntityHealth(world.kernel, guard, 0u));
    world.run(3);
    require(world.doors() == 0u && world.altar().guard_net_ids.size() == 1u);
}

// On a canopy the deck's height counts: here the deck is 20 m up with nothing
// to stand on, so the guard falls to the ground right under it and is put back
// at deck height, the horizontal distance never mattering.
void a_guard_that_falls_off_the_canopy_is_put_back(const gs::GameServerGameplayConfig& shipped) {
    World world(shipped, 7466);
    gs::GameRuleNodeConfig altar = altar_node(world, 1, KernelVec3{0.0f, 20.0f, 0.0f});
    altar.hold_on_canopy = true;
    altar.guards = warriors(world, 1u);
    world.add_player(KernelVec3{0.0f, 0.0f, -80.0f});
    world.start({altar});
    world.light();
    require(world.run_until(300, [&] { return world.altar().guard_net_ids.size() == 1u; }));
    const std::uint32_t guard = world.altar().guard_net_ids[0];
    require(world.run_until(200, [&] { return world.state(guard).position.y < 1.0f; }));
    require(from(world.state(guard).position, KernelVec3{}) < 30.0f);
    require(world.run_until(600, [&] { return world.state(guard).position.y > 18.0f; }));
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig shipped = gs::default_game_server_gameplay_config();
    an_instant_altar_gives_by_the_party_size(shipped);
    a_wait_runs_out_whoever_leaves(shipped);
    a_hold_pauses_and_a_reveal_marks_what_is_left(shipped);
    guards_come_once_and_unlock_when_dead(shipped);
    the_king_is_told_stage_by_stage(shipped);
    guards_wait_for_the_agent_budget(shipped);
    a_guard_that_leaves_is_put_back(shipped);
    a_guard_that_falls_off_the_canopy_is_put_back(shipped);
    std::printf("altar_components_test passed\n");
    return 0;
}
