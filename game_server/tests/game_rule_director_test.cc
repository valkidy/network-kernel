#include "game_server/public/game_server_types.h"
#include "game_server/src/game_rule_director.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "game_server/src/agent_runtime.h"
#include "kernel/public/kernel_api.h"
#include "kernel/src/kernel_api_internal.h"

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr std::uint32_t kAgentTemplateId = 102;

KernelConfig server_config() {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;
    config.max_events = 64;
    config.max_render_states = 64;
    return config;
}

KernelColliderTemplateDefinition hit_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 1;
    collider.shape_type = KernelColliderShapeType_Aabb;
    collider.center = KernelVec3{0.0f, 0.8f, 0.0f};
    collider.shape_params = KernelVec4{0.4f, 0.8f, 0.4f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Hit;
    collider.layer_mask = KERNEL_COLLISION_MASK_DAMAGEABLE;
    return collider;
}

KernelColliderTemplateDefinition vision_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 2;
    collider.shape_type = KernelColliderShapeType_Cone;
    collider.shape_params = KernelVec4{20.0f, 90.0f, 0.0f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Vision;
    collider.layer_mask = KERNEL_COLLISION_LAYER_AGENT_VISION;
    return collider;
}

KernelColliderTemplateDefinition movement_collider_template() {
    KernelColliderTemplateDefinition collider{};
    collider.struct_size = sizeof(collider);
    collider.template_id = 11;
    collider.shape_type = KernelColliderShapeType_Capsule;
    collider.center = KernelVec3{0.0f, 0.9f, 0.0f};
    collider.shape_params = KernelVec4{0.55f, 0.35f, 0.0f, 0.0f};
    collider.purpose_flags = KernelColliderPurpose_Movement;
    collider.layer_mask =
        KERNEL_COLLISION_LAYER_PLAYER_SIDE | KERNEL_COLLISION_LAYER_HOSTILE_SIDE;
    return collider;
}

KernelEntityTemplateDefinition agent_entity_template() {
    KernelEntityTemplateDefinition entity_template{};
    entity_template.struct_size = sizeof(entity_template);
    entity_template.entity_template_id = kAgentTemplateId;
    entity_template.entity_type = KernelEntityType_Actor;
    entity_template.actor_type = KernelActorType_Agent;
    entity_template.actor_template_id = 2u;
    entity_template.component_flags =
        KERNEL_ENTITY_COMPONENT_TRANSFORM | KERNEL_ENTITY_COMPONENT_VELOCITY |
        KERNEL_ENTITY_COMPONENT_HEALTH | KERNEL_ENTITY_COMPONENT_HITBOX |
        KERNEL_ENTITY_COMPONENT_AGENT_RUNTIME |
        KERNEL_ENTITY_COMPONENT_SENTRY_RUNTIME;
    entity_template.collider_template_id = 1u;
    entity_template.combat.struct_size = sizeof(entity_template.combat);
    entity_template.combat.hp = 100;
    entity_template.combat.max_hp = 100;
    entity_template.combat.move_speed_meters_per_second = 2.5f;
    entity_template.combat.hitbox_center = KernelVec3{0.0f, 0.8f, 0.0f};
    entity_template.combat.hitbox_half_extents = KernelVec3{0.4f, 0.8f, 0.4f};
    entity_template.movement.struct_size = sizeof(KernelMovementDefinition);
    entity_template.movement.controller_type =
        KernelMovementControllerType_Grounded;
    entity_template.movement.movement_collider_template_id = 11u;
    entity_template.movement.max_slope_degrees = 50.0f;
    entity_template.movement.ground_probe_distance = 0.25f;
    entity_template.movement.ground_snap_distance = 0.5f;
    entity_template.ai.struct_size = sizeof(KernelEntityAiDefinition);
    entity_template.ai.controller_type = KernelAiControllerType_Sentry;
    entity_template.ai.tick_interval = 1u;
    entity_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    entity_template.vision.camp = KernelAgentCamp_EnemySide;
    entity_template.vision.vision_collider_template_id = 2u;
    entity_template.vision.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
    entity_template.vision.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
    return entity_template;
}

KernelActorTemplateDefinition agent_actor_template() {
    KernelActorTemplateDefinition actor_template{};
    actor_template.struct_size = sizeof(actor_template);
    actor_template.actor_template_id = 2u;
    actor_template.entity_type = KernelEntityType_Actor;
    actor_template.actor_type = KernelActorType_Agent;
    actor_template.collider_template_id = 1u;
    actor_template.vision.struct_size = sizeof(KernelAgentVisionConfig);
    actor_template.vision.camp = KernelAgentCamp_EnemySide;
    actor_template.vision.vision_collider_template_id = 2u;
    actor_template.vision.max_visible_hostiles = KERNEL_MAX_VISIBLE_HOSTILES;
    actor_template.vision.max_visible_allies = KERNEL_MAX_VISIBLE_ALLIES;
    return actor_template;
}

KernelHandle* start_server(std::uint16_t port) {
    static KernelConfig config;
    config = server_config();
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, port));
    const std::array<KernelColliderTemplateDefinition, 3> colliders = {
        hit_collider_template(),
        vision_collider_template(),
        movement_collider_template(),
    };
    const KernelEntityTemplateDefinition entity_template = agent_entity_template();
    const KernelActorTemplateDefinition actor_template = agent_actor_template();
    KernelGameplayCatalogDefinition catalog{};
    catalog.struct_size = sizeof(catalog);
    catalog.catalog_version = 1;
    catalog.catalog_hash = 1;
    catalog.collider_templates = colliders.data();
    catalog.collider_template_count =
        static_cast<std::uint32_t>(colliders.size());
    catalog.actor_templates = &actor_template;
    catalog.actor_template_count = 1;
    catalog.entity_templates = &entity_template;
    catalog.entity_template_count = 1;
    require(Kernel_LoadGameplayCatalog(kernel, &catalog, nullptr));
    return kernel;
}

std::uint32_t agent_count(KernelHandle* kernel) {
    std::array<KernelServerEntityState, 64> states{};
    for (KernelServerEntityState& state : states) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel,
        network_example::game_server::kEntityTypeActor,
        states.data(),
        static_cast<std::uint32_t>(states.size()));
    std::uint32_t agents = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].actor_type ==
            network_example::game_server::kActorTypeAgent) {
            ++agents;
        }
    }
    return agents;
}

std::vector<KernelVec3> agent_positions(KernelHandle* kernel) {
    std::array<KernelServerEntityState, 64> states{};
    for (KernelServerEntityState& state : states) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel,
        network_example::game_server::kEntityTypeActor,
        states.data(),
        static_cast<std::uint32_t>(states.size()));
    std::vector<KernelVec3> positions;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].actor_type ==
            network_example::game_server::kActorTypeAgent) {
            positions.push_back(states[index].position);
        }
    }
    return positions;
}


std::uint32_t create_player(KernelHandle* kernel) {
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_type = network_example::game_server::kEntityTypeActor;
    create_info.actor_type = network_example::game_server::kActorTypePlayer;
    create_info.position = KernelVec3{0.0f, 0.0f, 0.0f};
    create_info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
    return net_id;
}

void destroy_all_agents(KernelHandle* kernel) {
    std::array<KernelServerEntityState, 64> states{};
    for (KernelServerEntityState& state : states) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    const std::uint32_t count = Kernel_ServerQueryEntities(
        kernel,
        network_example::game_server::kEntityTypeActor,
        states.data(),
        static_cast<std::uint32_t>(states.size()));
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].actor_type !=
            network_example::game_server::kActorTypeAgent) {
            continue;
        }
        KernelEntityLifecycleCommand command{};
        command.struct_size = sizeof(command);
        command.command_type = KernelEntityLifecycleCommandType_Destroy;
        command.net_id = states[index].net_id;
        command.reason = 0;
        Kernel_ServerEnqueueEntityLifecycle(
            kernel, KernelCommandSource_Internal, &command);
    }
    Kernel_Update(kernel, 1.0f / 30.0f);
}

using network_example::game_server::GameRuleConditionType;
using network_example::game_server::GameRuleConfig;
using network_example::game_server::GameRuleDirector;
using network_example::game_server::GameRuleNodeConfig;
using network_example::game_server::GameRuleStatus;
using network_example::game_server::GameRuleNodeState;
using network_example::game_server::GameRuleAssaultConfig;
using network_example::game_server::SpawnCompositionEntry;

GameRuleNodeConfig gate_node(std::uint32_t node_id, std::uint32_t players) {
    GameRuleNodeConfig node;
    node.node_id = node_id;
    node.condition_type = GameRuleConditionType::kPlayerCountAtLeast;
    node.condition_count = players;
    return node;
}

GameRuleNodeConfig wave_node(
    std::uint32_t node_id,
    std::uint32_t group_id,
    std::uint32_t count) {
    GameRuleNodeConfig node;
    node.node_id = node_id;
    node.condition_type = GameRuleConditionType::kGroupEliminated;
    node.condition_group_id = group_id;
    node.has_spawn_effect = true;
    node.spawn.group_id = group_id;
    node.spawn.count = count;
    node.spawn.entity_template_id = kAgentTemplateId;
    node.spawn.radius = 3.0f;
    node.spawn.seed = 1;
    return node;
}

GameRuleConfig rule_of(std::vector<GameRuleNodeConfig> nodes) {
    GameRuleConfig rule;
    rule.director_template_id = 101;
    rule.name = "test_rule";
    rule.tick_interval = 1;
    rule.nodes = std::move(nodes);
    return rule;
}

// Nothing spawns until somebody is there to fight it, and then the wave opens.
void a_wave_waits_for_its_player_gate() {
    KernelHandle* kernel = start_server(7851);
    GameRuleNodeConfig gate = gate_node(1, 1);
    gate.next_node_ids = {2};
    GameRuleDirector director({rule_of({gate, wave_node(2, 10, 2)})});

    for (int tick = 0; tick < 10; ++tick) {
        director.tick(kernel);
    }
    require(agent_count(kernel) == 0u);
    require(director.runtimes()[0].status == GameRuleStatus::kRunning);

    create_player(kernel);
    Kernel_Update(kernel, 1.0f / 30.0f);
    for (int tick = 0; tick < 3; ++tick) {
        director.tick(kernel);
    }
    require(agent_count(kernel) == 2u);

    Kernel_Destroy(kernel);
}

// Clearing a wave opens the next one, and only clearing it does. A group that
// has not been filled yet must not read as cleared, which is what `sealed` is
// for.
void a_cleared_wave_opens_the_next() {
    KernelHandle* kernel = start_server(7852);
    GameRuleNodeConfig first = wave_node(1, 10, 2);
    first.next_node_ids = {2};
    GameRuleDirector director({rule_of({first, wave_node(2, 20, 3)})});

    director.tick(kernel);
    require(agent_count(kernel) == 2u);
    for (int tick = 0; tick < 5; ++tick) {
        director.tick(kernel);
    }
    // Still alive, so the second wave has not opened.
    require(agent_count(kernel) == 2u);

    destroy_all_agents(kernel);
    for (int tick = 0; tick < 3; ++tick) {
        director.tick(kernel);
    }
    require(agent_count(kernel) == 3u);

    destroy_all_agents(kernel);
    for (int tick = 0; tick < 3; ++tick) {
        director.tick(kernel);
    }
    require(director.runtimes()[0].status == GameRuleStatus::kCompleted);

    Kernel_Destroy(kernel);
}

// A join waits for every branch, not for the first one home.
void a_join_waits_for_every_branch() {
    KernelHandle* kernel = start_server(7853);
    GameRuleNodeConfig root = wave_node(1, 10, 1);
    root.next_node_ids = {2, 3};
    GameRuleNodeConfig left = wave_node(2, 20, 1);
    left.next_node_ids = {4};
    GameRuleNodeConfig right = wave_node(3, 30, 1);
    right.next_node_ids = {4};
    GameRuleDirector director(
        {rule_of({root, left, right, wave_node(4, 40, 2)})});

    director.tick(kernel);
    require(agent_count(kernel) == 1u);
    destroy_all_agents(kernel);
    for (int tick = 0; tick < 3; ++tick) {
        director.tick(kernel);
    }
    // Both branches opened together.
    require(agent_count(kernel) == 2u);

    // Clearing them opens the join, and not before: with only one branch's
    // worth of members gone the join must stay shut, which is what a join that
    // fired on the first completed predecessor would get wrong.
    const std::vector<KernelVec3> positions = agent_positions(kernel);
    require(positions.size() == 2u);
    destroy_all_agents(kernel);
    for (int tick = 0; tick < 3; ++tick) {
        director.tick(kernel);
    }
    require(agent_count(kernel) == 2u);
    require(director.runtimes()[0].node_states.size() == 4u);

    Kernel_Destroy(kernel);
}

// A wave that cannot be spawned fails the rule rather than leaving it waiting
// forever on a group that was never filled.
void a_spawn_that_cannot_happen_fails_the_rule() {
    KernelHandle* kernel = start_server(7854);
    GameRuleNodeConfig broken = wave_node(1, 10, 2);
    broken.spawn.entity_template_id = 9999;
    GameRuleDirector director({rule_of({broken})});

    director.tick(kernel);
    director.tick(kernel);
    require(director.runtimes()[0].status == GameRuleStatus::kFailed);
    require(agent_count(kernel) == 0u);

    Kernel_Destroy(kernel);
}

// An altar with a hold: lighting it starts the time, which runs only while a
// living player is near, under assault up to max_live; then it is done.
void a_hold_runs_only_with_someone_near() {
    KernelHandle* kernel = start_server(7859);
    GameRuleNodeConfig altar = wave_node(1, 10, 1);
    altar.condition_type = GameRuleConditionType::kGroupActivated;
    altar.spawn.radius = 0.0f;
    altar.hold_ticks = 60;
    altar.hold_radius = 10.0f;
    altar.assault.authored = true;
    altar.assault.interval_ticks = 10;
    altar.assault.max_live = 4;
    altar.assault.ring_min_meters = 12.0f;
    altar.assault.ring_max_meters = 14.0f;
    altar.assault.count_min = altar.assault.count_max = 2;
    altar.assault.composition.push_back({"agent", kAgentTemplateId, 2, 2});
    GameRuleDirector director({rule_of({altar})});
    const std::uint32_t player = create_player(kernel);
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const auto stand = [&](float x) {
        const KernelVec3 at{x, 0.0f, 0.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &at, &facing));
        Kernel_Update(kernel, 1.0f / 30.0f);
    };
    const auto run = [&](int ticks) {
        for (int tick = 0; tick < ticks; ++tick) director.tick(kernel);
    };
    stand(2.0f);
    run(30);
    const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
    require(runtime.hold_started[0] == 0u && agent_count(kernel) == 1u);

    director.note_activated(runtime.groups[0].member_net_ids[0]);
    run(20);
    require(runtime.status == GameRuleStatus::kRunning);
    require(runtime.hold_started[0] == 1u && runtime.hold_paused[0] == 0u);
    require(runtime.countdown_ticks[0] < 60u && runtime.countdown_ticks[0] > 30u);
    require(agent_count(kernel) == 5u);
    require(director.take_spawned_controllers().size() == 4u);

    // Away, and then back.
    stand(40.0f);
    run(4);
    const std::uint32_t left = runtime.countdown_ticks[0];
    run(200);
    require(runtime.hold_paused[0] == 1u && runtime.countdown_ticks[0] == left);
    stand(2.0f);
    run(70);
    require(runtime.status == GameRuleStatus::kCompleted);
    require(agent_count(kernel) == 5u);
    Kernel_Destroy(kernel);
}

// Issue 12: on the canopy the hold also wants the deck's height, within 4 m,
// so a player knocked off it is out; on the ground one far above it is on a
// deck over it, and out too, while below it only the distance counts.
void a_canopy_hold_wants_the_deck_height() {
    for (const bool canopy : {true, false}) {
        KernelHandle* kernel = start_server(canopy ? 7861 : 7862);
        GameRuleNodeConfig altar = wave_node(1, 10, 1);
        altar.condition_type = GameRuleConditionType::kGroupActivated;
        altar.spawn.radius = 0.0f;
        altar.hold_ticks = 600;
        altar.hold_radius = 10.0f;
        altar.hold_on_canopy = canopy;
        GameRuleDirector director({rule_of({altar})});
        const std::uint32_t player = create_player(kernel);
        require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
        // Stood at height y and held there (no ground here): paused or not.
        const auto paused_at = [&](float y) {
            const KernelVec3 at{2.0f, y, 0.0f};
            require(Kernel_ServerSetEntityTransform(kernel, player, &at, &facing));
            Kernel_Update(kernel, 1.0f / 30.0f);
            // A rule looks every other tick (tick_interval 1).
            director.tick(kernel);
            director.tick(kernel);
            return runtime.hold_paused[0] != 0u;
        };
        require(!paused_at(0.0f));
        director.note_activated(runtime.groups[0].member_net_ids[0]);
        require(!paused_at(0.0f) && runtime.hold_started[0] == 1u);
        require(!paused_at(3.0f));
        require(!paused_at(-3.0f));
        // Knocked off the deck, 6 m down; as high on a slope or in a jump.
        require(paused_at(-6.0f) == canopy);
        require(paused_at(6.0f) == canopy);
        // On a deck over it.
        require(paused_at(20.0f));
        require(!paused_at(0.0f));
        Kernel_Destroy(kernel);
    }
}

// `patrol_stage: last` counts from the node opening, not before, and goes on
// once its countdown is up.
void a_marked_node_puts_patrols_at_their_last_stage() {
    KernelHandle* kernel = start_server(7860);
    GameRuleNodeConfig gate = gate_node(1, 1);
    gate.next_node_ids = {2};
    GameRuleNodeConfig countdown;
    countdown.node_id = 2;
    countdown.condition_type = GameRuleConditionType::kCountdown;
    countdown.condition_count = 20;
    GameRuleDirector unmarked({rule_of({gate, countdown})});
    countdown.patrols_last_stage = true;
    GameRuleDirector director({rule_of({gate, countdown})});

    require(!director.patrols_at_last_stage());
    for (int tick = 0; tick < 5; ++tick) director.tick(kernel);
    require(!director.patrols_at_last_stage());

    create_player(kernel);
    Kernel_Update(kernel, 1.0f / 30.0f);
    for (int tick = 0; tick < 4; ++tick) {
        director.tick(kernel);
        unmarked.tick(kernel);
    }
    require(director.runtimes()[0].status == GameRuleStatus::kRunning);
    require(director.patrols_at_last_stage());
    require(!unmarked.patrols_at_last_stage());

    for (int tick = 0; tick < 60; ++tick) director.tick(kernel);
    require(director.runtimes()[0].status == GameRuleStatus::kCompleted);
    require(director.patrols_at_last_stage());
    Kernel_Destroy(kernel);
}

// `patrol_combat`: the hold is a combat zone from when it starts until it is
// done, and only on a node marked so.
void a_marked_hold_is_a_patrol_combat_zone() {
    KernelHandle* kernel = start_server(7847);
    GameRuleNodeConfig altar = wave_node(1, 10, 1);
    altar.condition_type = GameRuleConditionType::kGroupActivated;
    altar.spawn.radius = 0.0f;
    altar.hold_ticks = 30;
    altar.hold_radius = 10.0f;
    altar.hold_offset = KernelVec3{1.0f, 0.0f, 0.0f};
    GameRuleDirector unmarked({rule_of({altar})});
    altar.patrol_combat = true;
    GameRuleDirector director({rule_of({altar})});
    const std::uint32_t player = create_player(kernel);
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    Kernel_Update(kernel, 1.0f / 30.0f);

    for (int tick = 0; tick < 5; ++tick) {
        director.tick(kernel);
        unmarked.tick(kernel);
    }
    require(director.patrol_combat_zones().empty());
    director.note_activated(director.runtimes()[0].groups[0].member_net_ids[0]);
    unmarked.note_activated(unmarked.runtimes()[0].groups[0].member_net_ids[0]);
    for (int tick = 0; tick < 5; ++tick) {
        director.tick(kernel);
        unmarked.tick(kernel);
    }
    const std::vector<network_example::game_server::PatrolCombatZone> zones =
        director.patrol_combat_zones();
    require(zones.size() == 1u);
    require(zones[0].radius == 10.0f);
    require(zones[0].center.x == altar.spawn.position.x + 1.0f);
    require(unmarked.patrol_combat_zones().empty());

    for (int tick = 0; tick < 60; ++tick) director.tick(kernel);
    require(director.runtimes()[0].status == GameRuleStatus::kCompleted);
    require(director.patrol_combat_zones().empty());
    Kernel_Destroy(kernel);
}

// The king altar (R3, ROR2's rules of 2026-12-22): lighting it brings the
// boss out beside it and starts the charge (the hold). The charge done, the
// rule is complete -- the way home opens -- while the fight goes on; the node
// itself is done once the boss is dead too. The fight is a patrol combat zone
// as wide as the boss's combat_radius meanwhile.
GameRuleNodeConfig boss_altar() {
    GameRuleNodeConfig altar = wave_node(1, 10, 1);
    altar.condition_type = GameRuleConditionType::kGroupActivated;
    altar.spawn.radius = 0.0f;
    altar.hold_ticks = 30;
    altar.hold_radius = 10.0f;
    altar.patrol_combat = true;
    altar.boss.entity_template_id = kAgentTemplateId;
    altar.boss.distance_meters = 6.0f;
    altar.boss.time_limit_ticks = 300;
    altar.boss.combat_radius = 25.0f;
    altar.boss.must_defeat = true;
    return altar;
}

void a_boss_altar_opens_the_way_on_its_charge() {
    KernelHandle* kernel = start_server(7855);
    GameRuleDirector director({rule_of({boss_altar()})});
    const std::uint32_t player = create_player(kernel);
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const KernelVec3 near_altar{-2.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityTransform(kernel, player, &near_altar, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);
    const auto run = [&](int ticks) {
        for (int tick = 0; tick < ticks; ++tick) director.tick(kernel);
    };
    run(4);
    const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
    require(agent_count(kernel) == 1u);  // the altar alone
    require(director.boss_fights().size() == 1u && !director.boss_fights()[0].in_progress());
    // Not out yet: going home now would fail a must_defeat mission.
    require(director.required_boss_undefeated());

    director.note_activated(runtime.groups[0].member_net_ids[0]);
    run(2);
    require(agent_count(kernel) == 2u);
    const GameRuleDirector::BossFight fight = director.boss_fights().at(0);
    require(fight.in_progress() && fight.net_id != 0u && fight.ticks_left > 280u);
    require(GameRuleDirector::mission_objective_state(fight) == GAME_SERVER_MISSION_OBJECTIVE_OPEN);
    // Out beyond the altar from the player, who stands on its -x side.
    const std::vector<KernelVec3> agents = agent_positions(kernel);
    require(std::any_of(agents.begin(), agents.end(), [](const KernelVec3& at) {
        return std::abs(at.x - 6.0f) < 0.01f && std::abs(at.z) < 0.01f;
    }));
    std::vector<network_example::game_server::PatrolCombatZone> zones = director.patrol_combat_zones();
    require(zones.size() == 1u && zones[0].radius == 25.0f);

    // Charged: the way is open (the rule complete), the fight goes on, and
    // leaving now with him alive fails the mission.
    run(40);
    require(runtime.hold_done[0] == 1u && runtime.reward_items.empty());
    require(runtime.status == GameRuleStatus::kCompleted);
    require(runtime.node_states[0] == GameRuleNodeState::kActive);
    require(director.boss_fights()[0].in_progress());
    require(director.patrol_combat_zones().size() == 1u);
    require(director.required_boss_undefeated());

    require(Kernel_ServerDestroyEntity(kernel, fight.net_id, KernelDespawnReason_Expired));
    Kernel_Update(kernel, 1.0f / 30.0f);
    run(2);
    require(director.boss_fights()[0].state == GameRuleDirector::BossState::kDefeated);
    // Killed: DONE on the wire, with no time limit left to show.
    require(GameRuleDirector::mission_objective_state(director.boss_fights()[0]) ==
            GAME_SERVER_MISSION_OBJECTIVE_DONE);
    require(director.boss_fights()[0].ticks_left == 0u);
    require(runtime.status == GameRuleStatus::kCompleted);
    require(runtime.node_states[0] == GameRuleNodeState::kCompleted);
    require(director.patrol_combat_zones().empty());
    require(!director.required_boss_undefeated());
    Kernel_Destroy(kernel);
}

// Rule 4 (issue 3): the boss down before the charge is done, the charge is
// still to finish -- from inside the circle -- before the way opens.
void a_boss_killed_first_leaves_the_charge_to_finish() {
    KernelHandle* kernel = start_server(7857);
    GameRuleDirector director({rule_of({boss_altar()})});
    const std::uint32_t player = create_player(kernel);
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const KernelVec3 near_altar{-2.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityTransform(kernel, player, &near_altar, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);
    for (int tick = 0; tick < 4; ++tick) director.tick(kernel);
    director.note_activated(director.runtimes()[0].groups[0].member_net_ids[0]);
    for (int tick = 0; tick < 2; ++tick) director.tick(kernel);
    const KernelVec3 away{-40.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityTransform(kernel, player, &away, &facing));
    require(Kernel_ServerDestroyEntity(kernel, director.boss_fights().at(0).net_id, KernelDespawnReason_Expired));
    Kernel_Update(kernel, 1.0f / 30.0f);
    for (int tick = 0; tick < 60; ++tick) director.tick(kernel);
    const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
    require(director.boss_fights()[0].state == GameRuleDirector::BossState::kDefeated);
    // Killed, so going home would not fail -- but the way is not open yet.
    require(!director.required_boss_undefeated());
    require(runtime.status == GameRuleStatus::kRunning);
    require(runtime.hold_paused[0] == 1u && runtime.hold_done[0] == 0u);
    require(Kernel_ServerSetEntityTransform(kernel, player, &near_altar, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);
    for (int tick = 0; tick < 60; ++tick) director.tick(kernel);
    require(runtime.hold_done[0] == 1u);
    require(runtime.status == GameRuleStatus::kCompleted);
    require(runtime.node_states[0] == GameRuleNodeState::kCompleted);
    require(!director.required_boss_undefeated());
    Kernel_Destroy(kernel);
}

// The time limit runs from the lighting: up, the boss leaves, not defeated --
// and the way still waits on the charge. A must_defeat mission is lost from
// then on; one without it is not.
void a_boss_time_limit_leaves_the_charge_to_finish() {
    for (const bool must_defeat : {true, false}) {
        KernelHandle* kernel = start_server(must_defeat ? 7856 : 7858);
        GameRuleNodeConfig altar = boss_altar();
        altar.hold_ticks = 60;
        altar.boss.must_defeat = must_defeat;
        GameRuleDirector director({rule_of({altar})});
        const std::uint32_t player = create_player(kernel);
        require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        const KernelVec3 away{-40.0f, 0.0f, 0.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &away, &facing));
        Kernel_Update(kernel, 1.0f / 30.0f);
        for (int tick = 0; tick < 4; ++tick) director.tick(kernel);
        director.note_activated(director.runtimes()[0].groups[0].member_net_ids[0]);
        for (int tick = 0; tick < 290; ++tick) director.tick(kernel);
        const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
        require(runtime.status == GameRuleStatus::kRunning);
        const std::uint32_t boss = director.boss_fights().at(0).net_id;
        require(director.boss_fights()[0].in_progress() && agent_count(kernel) == 2u);
        for (int tick = 0; tick < 20; ++tick) director.tick(kernel);
        require(director.boss_fights()[0].state == GameRuleDirector::BossState::kTimedOut);
        // Timed out: TIMED_OUT on the wire, not DONE.
        require(GameRuleDirector::mission_objective_state(director.boss_fights()[0]) ==
                GAME_SERVER_MISSION_OBJECTIVE_TIMED_OUT);
        require(director.boss_fights()[0].ticks_left == 0u);
        require(director.boss_fights()[0].net_id == boss);
        require(runtime.status == GameRuleStatus::kRunning && runtime.hold_done[0] == 0u);
        require(director.required_boss_undefeated() == must_defeat);
        Kernel_Update(kernel, 1.0f / 30.0f);
        require(agent_count(kernel) == 1u);
        // Charged after all: the way opens, the result stays.
        const KernelVec3 near_altar{-2.0f, 0.0f, 0.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &near_altar, &facing));
        Kernel_Update(kernel, 1.0f / 30.0f);
        for (int tick = 0; tick < 80; ++tick) director.tick(kernel);
        require(runtime.status == GameRuleStatus::kCompleted);
        require(runtime.node_states[0] == GameRuleNodeState::kCompleted);
        require(director.required_boss_undefeated() == must_defeat);
        Kernel_Destroy(kernel);
    }
}

// Defeat the King: the king's altar opens with the arrival, beside optional
// altars, and the mission is done on its charge without them. An optional
// altar can still be lit and held after.
void optional_nodes_do_not_hold_the_mission() {
    KernelHandle* kernel = start_server(7848);
    GameRuleNodeConfig arrive = gate_node(1, 1);
    arrive.next_node_ids = {2, 3};
    GameRuleNodeConfig king = boss_altar();
    king.node_id = 2;
    king.condition_group_id = 20;
    king.spawn.group_id = 20;
    GameRuleNodeConfig side = boss_altar();
    side.node_id = 3;
    side.condition_group_id = 30;
    side.spawn.group_id = 30;
    side.spawn.position = KernelVec3{60.0f, 0.0f, 0.0f};
    side.boss = {};
    side.patrol_combat = false;
    side.optional = true;
    GameRuleDirector director({rule_of({arrive, king, side})});
    const std::uint32_t player = create_player(kernel);
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const KernelVec3 near_altar{-2.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityTransform(kernel, player, &near_altar, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);
    const auto run = [&](int ticks) {
        for (int tick = 0; tick < ticks; ++tick) director.tick(kernel);
    };
    run(4);
    const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
    require(runtime.node_states[1] == GameRuleNodeState::kActive);
    require(runtime.node_states[2] == GameRuleNodeState::kActive);
    const auto group = [&](std::uint32_t id) {
        return *std::find_if(runtime.groups.begin(), runtime.groups.end(),
            [id](const GameRuleDirector::GroupRuntime& g) { return g.group_id == id; });
    };
    director.note_activated(group(20).member_net_ids[0]);
    run(45);
    require(runtime.hold_done[1] == 1u);
    require(runtime.node_states[2] == GameRuleNodeState::kActive);
    require(runtime.status == GameRuleStatus::kCompleted);

    // Still there to do: lit and held, it completes on a completed rule.
    const KernelVec3 near_side{58.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityTransform(kernel, player, &near_side, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);
    director.note_activated(group(30).member_net_ids[0]);
    run(45);
    require(runtime.node_states[2] == GameRuleNodeState::kCompleted);
    require(runtime.status == GameRuleStatus::kCompleted);
    Kernel_Destroy(kernel);
}

// After the charge, a boss still out: the zone's income share climbs from
// start by step every every_ticks to max, and the late assault's first wave
// comes an interval after the charge.
void staying_past_the_charge_costs_more() {
    KernelHandle* kernel = start_server(7849);
    GameRuleNodeConfig altar = boss_altar();
    altar.boss.time_limit_ticks = 3000;
    altar.boss.after_charge_income = {true, 0.5f, 0.25f, 30u, 1.0f};
    GameRuleAssaultConfig& late = altar.boss.after_charge_assault;
    late.authored = true;
    late.interval_ticks = 40;
    late.max_live = 6;
    late.ring_min_meters = 4.0f;
    late.ring_max_meters = 6.0f;
    late.count_min = 2;
    late.count_max = 2;
    late.seed = 7;
    SpawnCompositionEntry entry;
    entry.entity_template_id = kAgentTemplateId;
    entry.min_count = 2;
    entry.max_count = 2;
    late.composition.push_back(entry);
    GameRuleDirector director({rule_of({altar})});
    const std::uint32_t player = create_player(kernel);
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const KernelVec3 near_altar{-2.0f, 0.0f, 0.0f};
    require(Kernel_ServerSetEntityTransform(kernel, player, &near_altar, &facing));
    Kernel_Update(kernel, 1.0f / 30.0f);
    const auto run = [&](int ticks) {
        for (int tick = 0; tick < ticks; ++tick) director.tick(kernel);
    };
    run(4);
    director.note_activated(director.runtimes()[0].groups[0].member_net_ids[0]);
    run(2);
    // Charging: the budget's own share.
    require(director.patrol_combat_zones().at(0).income_share < 0.0f);
    const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[0];
    while (runtime.hold_done[0] == 0u) run(1);
    require(agent_count(kernel) == 2u);
    run(1);
    require(std::abs(director.patrol_combat_zones().at(0).income_share - 0.5f) < 1e-4f);
    run(30);
    require(std::abs(director.patrol_combat_zones().at(0).income_share - 0.75f) < 1e-4f);
    require(agent_count(kernel) == 2u);  // the first wave is an interval off
    run(15);
    require(agent_count(kernel) == 4u);
    run(60);
    require(std::abs(director.patrol_combat_zones().at(0).income_share - 1.0f) < 1e-4f);
    Kernel_Destroy(kernel);
}

}  // namespace

int main() {
    a_boss_altar_opens_the_way_on_its_charge();
    a_boss_killed_first_leaves_the_charge_to_finish();
    a_boss_time_limit_leaves_the_charge_to_finish();
    optional_nodes_do_not_hold_the_mission();
    staying_past_the_charge_costs_more();
    a_marked_node_puts_patrols_at_their_last_stage();
    a_marked_hold_is_a_patrol_combat_zone();
    a_hold_runs_only_with_someone_near();
    a_canopy_hold_wants_the_deck_height();
    a_wave_waits_for_its_player_gate();
    a_cleared_wave_opens_the_next();
    a_join_waits_for_every_branch();
    a_spawn_that_cannot_happen_fails_the_rule();
    return 0;
}
