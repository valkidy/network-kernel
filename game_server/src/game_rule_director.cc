#include "game_server/src/game_rule_director.h"
#include "game_server/public/game_server_types.h"

#include <algorithm>
#include <limits>
#include <array>
#include <cmath>
#include <utility>

#include <spdlog/spdlog.h>

#include "game_server/src/agent_runtime.h"
#include "kernel/src/kernel_api_internal.h"

namespace network_example::game_server {
namespace {

constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};
// Kept exactly: changing it would move every spawn point in every authored
// wave.
constexpr float kGoldenAngleRadians = 2.39996323f;

bool entity_alive(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    return Kernel_ServerGetEntityState(kernel, net_id, &state) &&
        state.valid != 0u;
}

// Every player in the scene, dead ones included.
std::vector<KernelServerEntityState> players_in(
    KernelHandle* kernel, const SceneBounds& bounds) {
    std::vector<KernelServerEntityState> states(64);
    while (true) {
        for (KernelServerEntityState& state : states) {
            state.struct_size = sizeof(KernelServerEntityState);
        }
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel,
            kEntityTypeActor,
            states.data(),
            static_cast<std::uint32_t>(states.size()));
        // The query reports what it wrote, never what it had, so a full buffer
        // is indistinguishable from a truncated one.
        if (count >= states.size() && states.size() < 4096) {
            states.resize(states.size() * 2);
            continue;
        }
        states.resize(count);
        std::erase_if(states, [&bounds](const KernelServerEntityState& state) {
            return state.valid == 0u || state.actor_type != kActorTypePlayer ||
                !bounds.contains(state.position.x);
        });
        return states;
    }
}

// Someone knocked off a canopy altar's deck is not holding it (issue 12).
constexpr float kCanopyHoldHeightMeters = 4.0f;
// An assault member further than this from every player has lost them.
constexpr float kAssaultNearMeters = 45.0f;
constexpr std::uint32_t kAssaultRetryTicks = 10;
constexpr int kAssaultPlaceAttempts = 12;
constexpr float kAssaultMaxDetour = 2.5f;
constexpr float kRewardOffsetMeters = 1.5f;
// hold_drops lie this far round the altar, spread apart and off the reward's side.
constexpr float kDropOffsetMeters = 2.5f;

float horizontal_distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

// Walkable ground in the ring that can walk to the target without a long way
// round: what keeps a canopy wave on the canopy.
bool place_in_ring(
    const PatrolNavigation* navigation,
    const GameRuleAssaultConfig& assault,
    const KernelVec3& target,
    std::uint64_t* random_state,
    KernelVec3* out) {
    const bool navigable = navigation != nullptr && navigation->valid();
    for (int attempt = 0; attempt < kAssaultPlaceAttempts; ++attempt) {
        const float angle = next_unit(random_state) * 6.2831853f;
        const float radius = assault.ring_min_meters +
            next_unit(random_state) * (assault.ring_max_meters - assault.ring_min_meters);
        KernelVec3 at{
            target.x + std::cos(angle) * radius,
            target.y,
            target.z + std::sin(angle) * radius,
        };
        if (navigable) {
            if (!navigation->snap(at, 1.0f, &at)) continue;
            PatrolRouteRequest request;
            request.start = at;
            request.end = target;
            request.snap_half_extent_meters = 2.0f;
            request.max_detour_ratio = kAssaultMaxDetour;
            std::vector<KernelVec3> route;
            if (!navigation->find_route(request, &route)) continue;
        }
        *out = at;
        return true;
    }
    return false;
}

}  // namespace

GameRuleDirector::GameRuleDirector(std::vector<GameRuleConfig> rules)
    : rules_(std::move(rules)), runtimes_(rules_.size()) {}

void GameRuleDirector::activate_node(
    KernelHandle* kernel,
    const GameRuleConfig& rule,
    RuleRuntime* runtime,
    std::size_t node_offset) {
    const GameRuleNodeConfig& node = rule.nodes[node_offset];
    runtime->node_states[node_offset] = GameRuleNodeState::kActive;
    if (!node.has_spawn_effect) {
        // A node with nothing to spawn is only meaningful if it is waiting on
        // something other than a group it never filled.
        if (node.condition_type == GameRuleConditionType::kCountdown) {
            runtime->countdown_ticks[node_offset] = node.condition_count;
        } else if (node.condition_type != GameRuleConditionType::kPlayerCountAtLeast) {
            runtime->status = GameRuleStatus::kFailed;
        }
        return;
    }

    const auto group = std::find_if(
        runtime->groups.begin(),
        runtime->groups.end(),
        [&node](const GroupRuntime& candidate) {
            return candidate.group_id == node.spawn.group_id;
        });
    if (group == runtime->groups.end()) {
        runtime->status = GameRuleStatus::kFailed;
        return;
    }

    for (std::uint32_t index = 0; index < node.spawn.count; ++index) {
        const float angle =
            static_cast<float>(node.spawn.seed + index) * kGoldenAngleRadians;
        KernelServerEntityCreateInfo create_info{};
        create_info.struct_size = sizeof(create_info);
        create_info.owner_peer = 0;
        create_info.entity_template_id = node.spawn.entity_template_id;
        create_info.position = KernelVec3{
            node.spawn.position.x + std::cos(angle) * node.spawn.radius,
            node.spawn.position.y,
            node.spawn.position.z + std::sin(angle) * node.spawn.radius,
        };
        create_info.rotation = kIdentityRotation;
        std::uint32_t net_id = 0;
        if (!Kernel_ServerCreateEntity(kernel, &create_info, &net_id) ||
            net_id == 0) {
            // A half-spawned wave can never be cleared, so it fails the rule
            // rather than sitting there waiting for a group that will never
            // empty because it was never filled.
            group->failed = true;
            runtime->status = GameRuleStatus::kFailed;
            spdlog::error(
                "game rule spawn failed rule={} group={} template_id={}",
                rule.name,
                node.spawn.group_id,
                node.spawn.entity_template_id);
            return;
        }
        group->member_net_ids.push_back(net_id);
        if (!node.spawn.controller.empty()) {
            spawned_controllers_.push_back(
                SpawnedControllerSpec{net_id, node.spawn.controller});
        }
    }
    spdlog::info(
        "game rule spawned rule={} group={} count={}",
        rule.name,
        node.spawn.group_id,
        node.spawn.count);
}

std::vector<SpawnedControllerSpec> GameRuleDirector::take_spawned_controllers() {
    return std::exchange(spawned_controllers_, {});
}

void GameRuleDirector::tick_assault(
    KernelHandle* kernel,
    const PatrolNavigation* navigation,
    AgentBudget* budget,
    SpawnerDirector* spawner,
    const std::vector<KernelServerEntityState>& targets,
    const GameRuleAssaultConfig& assault,
    RuleRuntime::Assault* runtime) {
    if (runtime->ticks_until_wave > 0u || targets.empty()) {
        return;
    }
    std::uint32_t coming = 0;
    for (const RuleRuntime::Assault::Portal& portal : runtime->portals) {
        coming += portal.count;
    }
    std::uint32_t near = 0;
    std::erase_if(runtime->member_net_ids, [&](std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        if (!Kernel_ServerGetEntityState(kernel, net_id, &state) ||
            state.valid == 0u || state.hp == 0u) {
            return true;
        }
        near += std::any_of(
            targets.begin(), targets.end(), [&state](const KernelServerEntityState& target) {
                return horizontal_distance(state.position, target.position) < kAssaultNearMeters;
            }) ? 1u : 0u;
        return false;
    });
    if (runtime->random_state == 0u) {
        runtime->random_state = assault.seed * 0x9e3779b97f4a7c15ull + 1u;
    }
    std::uint64_t* random_state = &runtime->random_state;
    const std::uint32_t count = next_in_range(random_state, assault.count_min, assault.count_max);
    // Whole waves only, as patrols and spawners. A wave behind an open door
    // counts as here already: it will be in a few seconds.
    if (near + coming + count > assault.max_live ||
        (budget != nullptr && budget->room() < count)) {
        runtime->ticks_until_wave = kAssaultRetryTicks;
        return;
    }
    const KernelServerEntityState& target = targets[next_in_range(
        random_state, 0u, static_cast<std::uint32_t>(targets.size() - 1))];
    // One place for the wave, so it arrives together.
    KernelVec3 origin{};
    if (!place_in_ring(navigation, assault, target.position, random_state, &origin)) {
        runtime->ticks_until_wave = kAssaultRetryTicks;
        return;
    }
    // How many of each entry.
    const std::vector<std::uint32_t> drawn =
        draw_spawn_composition(assault.composition, count, random_state);
    std::vector<std::uint32_t> template_ids;
    for (std::size_t entry = 0; entry < drawn.size(); ++entry) {
        template_ids.insert(
            template_ids.end(), drawn[entry], assault.composition[entry].entity_template_id);
    }
    if (assault.portal_template_id != 0u && spawner != nullptr) {
        // A door where the wave would have appeared, its front to the
        // target: the wave walks out of it towards them once the warning is
        // over. Nothing is spent yet -- the spawner spends the budget when
        // the units exist.
        const float to_x = target.position.x - origin.x;
        const float to_z = target.position.z - origin.z;
        const float half_yaw = 0.5f * std::atan2(to_z, to_x);
        KernelServerEntityCreateInfo portal_info{};
        portal_info.struct_size = sizeof(portal_info);
        portal_info.entity_template_id = assault.portal_template_id;
        portal_info.position = origin;
        // A turn about +y that brings the door's +x onto (to_x, to_z).
        portal_info.rotation = KernelQuat{0.0f, -std::sin(half_yaw), 0.0f, std::cos(half_yaw)};
        std::uint32_t portal = 0;
        AgentControllerSpec controller;
        controller.role = AgentControllerRole::kLockTarget;
        controller.target_net_id = target.net_id;
        const auto count_out = static_cast<std::uint32_t>(template_ids.size());
        if (!Kernel_ServerCreateEntity(kernel, &portal_info, &portal) || portal == 0u ||
            !spawner->request_wave(
                kernel, SpawnerWaveRequest{portal, std::move(template_ids), controller})) {
            spdlog::error("game rule assault portal failed template={}", assault.portal_template_id);
            if (portal != 0u) {
                (void)Kernel_ServerDestroyEntity(kernel, portal, KernelDespawnReason_Expired);
            }
            runtime->ticks_until_wave = kAssaultRetryTicks;
            return;
        }
        runtime->portals.push_back(RuleRuntime::Assault::Portal{portal, count_out});
        ++runtime->waves;
        runtime->ticks_until_wave = assault.interval_ticks;
        spdlog::info(
            "game rule assault portal wave={} count={} target={} portal={}",
            runtime->waves, count_out, target.net_id, portal);
        return;
    }
    std::uint32_t spawned = 0;
    for (const std::uint32_t template_id : template_ids) {
        const float angle = static_cast<float>(spawned) * kGoldenAngleRadians;
        KernelVec3 at{origin.x + std::cos(angle) * 1.5f, origin.y, origin.z + std::sin(angle) * 1.5f};
        if (navigation != nullptr && navigation->valid() && !navigation->snap(at, 1.0f, &at)) {
            at = origin;
        }
        KernelServerEntityCreateInfo create_info{};
        create_info.struct_size = sizeof(create_info);
        create_info.entity_template_id = template_id;
        create_info.position = at;
        create_info.rotation = kIdentityRotation;
        std::uint32_t net_id = 0;
        if (!Kernel_ServerCreateEntity(kernel, &create_info, &net_id) || net_id == 0u) {
            continue;
        }
        ++spawned;
        runtime->member_net_ids.push_back(net_id);
        AgentControllerSpec controller;
        controller.role = AgentControllerRole::kLockTarget;
        controller.target_net_id = target.net_id;
        spawned_controllers_.push_back(SpawnedControllerSpec{net_id, controller});
    }
    if (budget != nullptr) budget->spend(spawned);
    ++runtime->waves;
    runtime->ticks_until_wave = assault.interval_ticks;
    spdlog::info("game rule assault wave={} count={} target={}", runtime->waves, spawned, target.net_id);
}

namespace {

// (dx, dz) from position, on the navmesh at about its height; else position.
KernelVec3 beside(const PatrolNavigation* navigation, const KernelVec3& position, float dx, float dz) {
    KernelVec3 at{position.x + dx, position.y, position.z + dz};
    if (navigation != nullptr && navigation->valid()) {
        KernelVec3 snapped{};
        at = navigation->snap(at, 1.0f, &snapped) &&
                std::abs(snapped.y - position.y) < 2.0f
            ? snapped
            : position;
    }
    return at;
}

}  // namespace

void GameRuleDirector::grant_hold_reward(
    KernelHandle* kernel,
    const PatrolNavigation* navigation,
    const GameRuleConfig& rule,
    const GameRuleNodeConfig& node,
    RuleRuntime* runtime) {
    const KernelVec3& position = node.spawn.position;
    if (node.hold_reward_item_id != 0u) {
        const KernelVec3 at = beside(navigation, position, kRewardOffsetMeters, 0.0f);
        KernelItemInstanceId item = 0;
        std::uint32_t prop = 0;
        if (!Kernel_ServerCreateWorldItem(kernel, node.hold_reward_item_id, 1u, &at, &item, &prop)) {
            spdlog::error("game rule reward not placed template={}", node.hold_reward_item_id);
        } else {
            // Dropped at the body on a death rather than lost with the loadout.
            (void)Kernel_ServerSetItemDropTag(kernel, item, KERNEL_DROP_TAG_MAP_WEAPON);
            runtime->reward_items.push_back(item);
        }
    }
    // One of each apart round the altar, the reward's side (+x) left out.
    for (std::uint32_t k = 0; k < rule.hold_drop_count; ++k) {
        const float angle = 6.2831853f * static_cast<float>(k + 1u) / static_cast<float>(rule.hold_drop_count + 1u);
        const KernelVec3 at = beside(
            navigation, position, kDropOffsetMeters * std::cos(angle), kDropOffsetMeters * std::sin(angle));
        KernelItemInstanceId item = 0;
        std::uint32_t prop = 0;
        if (!Kernel_ServerCreateWorldItem(kernel, rule.hold_drop_item_id, 1u, &at, &item, &prop)) {
            spdlog::error("game rule hold drop not placed template={}", rule.hold_drop_item_id);
            continue;
        }
        runtime->drop_items.push_back(item);
    }
}

bool GameRuleDirector::spawn_boss(
    KernelHandle* kernel,
    const PatrolNavigation* navigation,
    const GameRuleConfig& rule,
    const GameRuleNodeConfig& node,
    const std::vector<KernelServerEntityState>& players,
    RuleRuntime::Boss* boss) {
    const KernelVec3& altar = node.spawn.position;
    // Beyond the altar from the nearest player, so the fight starts across it
    // rather than on top of whoever lit it.
    float dx = 1.0f;
    float dz = 0.0f;
    float nearest = std::numeric_limits<float>::infinity();
    for (const KernelServerEntityState& player : players) {
        const float away_x = altar.x - player.position.x;
        const float away_z = altar.z - player.position.z;
        const float length = std::hypot(away_x, away_z);
        if (length > 0.01f && length < nearest) {
            nearest = length;
            dx = away_x / length;
            dz = away_z / length;
        }
    }
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_template_id = node.boss.entity_template_id;
    create_info.position =
        beside(navigation, altar, dx * node.boss.distance_meters, dz * node.boss.distance_meters);
    // Facing the altar: a turn about +y bringing +z onto (-dx, -dz).
    const float half_yaw = 0.5f * std::atan2(-dx, -dz);
    create_info.rotation = KernelQuat{0.0f, std::sin(half_yaw), 0.0f, std::cos(half_yaw)};
    std::uint32_t net_id = 0;
    if (!Kernel_ServerCreateEntity(kernel, &create_info, &net_id) || net_id == 0u) {
        spdlog::error(
            "game rule boss spawn failed rule={} node={} template_id={}",
            rule.name, node.node_id, node.boss.entity_template_id);
        return false;
    }
    boss->net_id = net_id;
    boss->ticks_left = node.boss.time_limit_ticks;
    boss->state = BossState::kFighting;
    spdlog::info(
        "game rule boss out rule={} node={} net_id={} time_limit_ticks={}",
        rule.name, node.node_id, net_id, node.boss.time_limit_ticks);
    return true;
}

void GameRuleDirector::note_activated(std::uint32_t net_id) {
    for (RuleRuntime& runtime : runtimes_) {
        for (GroupRuntime& group : runtime.groups) {
            if (std::find(group.member_net_ids.begin(), group.member_net_ids.end(), net_id) !=
                group.member_net_ids.end()) {
                group.activated = true;
            }
        }
    }
}

void GameRuleDirector::tick(
    KernelHandle* kernel,
    const PatrolNavigation* navigation,
    AgentBudget* budget,
    SpawnerDirector* spawner) {
    if (kernel == nullptr) {
        return;
    }
    // Every tick, not only on update ticks: what the doors put out last tick
    // joins the assault that opened them, and a door that closed empty stops
    // counting.
    if (spawner != nullptr) {
        for (RuleRuntime& runtime : runtimes_) {
            for (RuleRuntime::Assault& assault : runtime.after_charge_assaults) {
                std::erase_if(assault.portals, [&](const RuleRuntime::Assault::Portal& portal) {
                    SpawnerRequestOutcome outcome;
                    if (!spawner->take_request_outcome(portal.carrier_net_id, &outcome)) {
                        return false;
                    }
                    assault.member_net_ids.insert(
                        assault.member_net_ids.end(),
                        outcome.unit_net_ids.begin(), outcome.unit_net_ids.end());
                    return true;
                });
            }
            for (RuleRuntime::Assault& assault : runtime.assaults) {
                std::erase_if(assault.portals, [&](const RuleRuntime::Assault::Portal& portal) {
                    SpawnerRequestOutcome outcome;
                    if (!spawner->take_request_outcome(portal.carrier_net_id, &outcome)) {
                        return false;
                    }
                    assault.member_net_ids.insert(
                        assault.member_net_ids.end(),
                        outcome.unit_net_ids.begin(), outcome.unit_net_ids.end());
                    return true;
                });
            }
        }
    }
    for (std::size_t rule_index = 0; rule_index < rules_.size(); ++rule_index) {
        const GameRuleConfig& rule = rules_[rule_index];
        RuleRuntime& runtime = runtimes_[rule_index];
        // A completed rule (the way home is open) still ticks while a node of
        // it is active: a boss fight outlasts the charge, and optional nodes
        // can still be done.
        if (runtime.status == GameRuleStatus::kFailed ||
            (runtime.status == GameRuleStatus::kCompleted &&
             std::none_of(runtime.node_states.begin(), runtime.node_states.end(),
                          [](GameRuleNodeState state) { return state == GameRuleNodeState::kActive; }))) {
            continue;
        }
        for (std::size_t offset = 0; offset < runtime.countdown_ticks.size(); ++offset) {
            std::uint32_t& left = runtime.countdown_ticks[offset];
            if (left > 0u && runtime.hold_paused[offset] == 0u) --left;
            std::uint32_t& wave = runtime.assaults[offset].ticks_until_wave;
            if (wave > 0u) --wave;
            RuleRuntime::Boss& boss = runtime.bosses[offset];
            if (boss.state == BossState::kFighting && boss.ticks_left > 0u) --boss.ticks_left;
            if (boss.state == BossState::kFighting && runtime.hold_done[offset] != 0u) {
                ++runtime.after_charge_ticks[offset];
            }
            std::uint32_t& late_wave = runtime.after_charge_assaults[offset].ticks_until_wave;
            if (late_wave > 0u) --late_wave;
        }
        if (runtime.ticks_until_update > 0) {
            --runtime.ticks_until_update;
            continue;
        }
        runtime.ticks_until_update = std::max<std::uint32_t>(1u, rule.tick_interval);

        if (!runtime.initialized) {
            runtime.node_states.assign(
                rule.nodes.size(), GameRuleNodeState::kInactive);
            runtime.countdown_ticks.assign(rule.nodes.size(), 0u);
            runtime.hold_started.assign(rule.nodes.size(), 0u);
            runtime.hold_paused.assign(rule.nodes.size(), 0u);
            runtime.hold_done.assign(rule.nodes.size(), 0u);
            runtime.bosses.assign(rule.nodes.size(), {});
            runtime.after_charge_ticks.assign(rule.nodes.size(), 0u);
            runtime.assaults.assign(rule.nodes.size(), {});
            runtime.after_charge_assaults.assign(rule.nodes.size(), {});
            runtime.groups.clear();
            // A group exists because some node waits on it being cleared or
            // activated.
            for (const GameRuleNodeConfig& node : rule.nodes) {
                if (node.condition_type ==
                        GameRuleConditionType::kGroupEliminated ||
                    node.condition_type ==
                        GameRuleConditionType::kGroupActivated) {
                    runtime.groups.push_back(
                        GroupRuntime{node.condition_group_id, {}, false, false});
                }
            }
            runtime.initialized = true;
            // The roots: nodes nothing points at.
            for (std::size_t offset = 0; offset < rule.nodes.size(); ++offset) {
                const std::uint32_t node_id = rule.nodes[offset].node_id;
                const bool has_predecessor = std::any_of(
                    rule.nodes.begin(),
                    rule.nodes.end(),
                    [node_id](const GameRuleNodeConfig& candidate) {
                        return std::find(
                                   candidate.next_node_ids.begin(),
                                   candidate.next_node_ids.end(),
                                   node_id) != candidate.next_node_ids.end();
                    });
                if (!has_predecessor) {
                    activate_node(kernel, rule, &runtime, offset);
                }
            }
            continue;
        }

        std::vector<KernelServerEntityState> players = players_in(kernel, bounds_);
        const std::uint32_t player_count = static_cast<std::uint32_t>(players.size());
        std::erase_if(players, [](const KernelServerEntityState& player) {
            return player.hp == 0u || (player.visual_flags & KERNEL_VISUAL_FLAG_DEAD) != 0u;
        });
        for (std::size_t offset = 0; offset < rule.nodes.size(); ++offset) {
            if (runtime.node_states[offset] != GameRuleNodeState::kActive) {
                continue;
            }
            const GameRuleNodeConfig& node = rule.nodes[offset];
            bool completed = false;
            if (node.condition_type ==
                GameRuleConditionType::kGroupEliminated) {
                const auto group = std::find_if(
                    runtime.groups.begin(),
                    runtime.groups.end(),
                    [&node](const GroupRuntime& candidate) {
                        return candidate.group_id == node.condition_group_id;
                    });
                completed = group != runtime.groups.end() && !group->failed &&
                    std::none_of(
                        group->member_net_ids.begin(),
                        group->member_net_ids.end(),
                        [kernel](std::uint32_t net_id) {
                            return entity_alive(kernel, net_id);
                        });
            } else if (node.condition_type == GameRuleConditionType::kGroupActivated) {
                completed = std::any_of(
                    runtime.groups.begin(), runtime.groups.end(),
                    [&node](const GroupRuntime& candidate) {
                        return candidate.group_id == node.condition_group_id &&
                            candidate.activated;
                    });
                if (completed && node.hold_ticks > 0u) {
                    RuleRuntime::Boss& boss = runtime.bosses[offset];
                    if (runtime.hold_started[offset] == 0u) {
                        runtime.hold_started[offset] = 1u;
                        runtime.countdown_ticks[offset] = node.hold_ticks;
                        if (node.boss.entity_template_id != 0u &&
                            !spawn_boss(kernel, navigation, rule, node, players, &boss)) {
                            runtime.status = GameRuleStatus::kFailed;
                            break;
                        }
                    }
                    if (runtime.hold_done[offset] == 0u) {
                        const KernelVec3 centre{
                            node.spawn.position.x + node.hold_offset.x,
                            node.spawn.position.y + node.hold_offset.y,
                            node.spawn.position.z + node.hold_offset.z};
                        std::vector<KernelServerEntityState> holders = players;
                        std::erase_if(holders, [&](const KernelServerEntityState& player) {
                            return horizontal_distance(player.position, centre) > node.hold_radius ||
                                (node.hold_on_canopy &&
                                 std::abs(player.position.y - centre.y) > kCanopyHoldHeightMeters);
                        });
                        runtime.hold_paused[offset] = holders.empty() ? 1u : 0u;
                        if (runtime.countdown_ticks[offset] == 0u) {
                            runtime.hold_done[offset] = 1u;
                            runtime.hold_paused[offset] = 0u;
                            grant_hold_reward(kernel, navigation, rule, node, &runtime);
                            // The charge's own doors close; the late ones
                            // wait an interval before the first.
                            close_portals(kernel, spawner, &runtime.assaults[offset]);
                            runtime.after_charge_assaults[offset].ticks_until_wave =
                                node.boss.after_charge_assault.interval_ticks;
                            if (node.boss.entity_template_id != 0u) {
                                spdlog::info(
                                    "game rule charge done rule={} node={} boss_state={} boss_ticks_left={}",
                                    rule.name, node.node_id, static_cast<int>(boss.state), boss.ticks_left);
                            }
                        } else if (node.assault.authored) {
                            tick_assault(
                                kernel, navigation, budget, spawner, holders, node.assault,
                                &runtime.assaults[offset]);
                        }
                    }
                    completed = runtime.hold_done[offset] != 0u;
                    if (boss.state == BossState::kFighting) {
                        KernelServerEntityState state{};
                        state.struct_size = sizeof(state);
                        if (!Kernel_ServerGetEntityState(kernel, boss.net_id, &state) ||
                            state.valid == 0u || state.hp == 0u) {
                            boss.state = BossState::kDefeated;
                            spdlog::info(
                                "game rule boss defeated rule={} node={} net_id={} ticks_left={}",
                                rule.name, node.node_id, boss.net_id, boss.ticks_left);
                        } else if (boss.ticks_left == 0u) {
                            // R3: the way on opens without the kill. The boss
                            // goes, so the party is not chased home by it.
                            (void)Kernel_ServerDestroyEntity(
                                kernel, boss.net_id, KernelDespawnReason_Expired);
                            boss.state = BossState::kTimedOut;
                            spdlog::warn(
                                "game rule boss not defeated: time limit rule={} node={} net_id={} hold_done={}",
                                rule.name, node.node_id, boss.net_id, runtime.hold_done[offset]);
                        }
                    }
                    if (boss.state == BossState::kFighting && runtime.hold_done[offset] != 0u &&
                        node.boss.after_charge_assault.authored) {
                        // Staying to fight once the way is open costs more.
                        tick_assault(
                            kernel, navigation, budget, spawner, players,
                            node.boss.after_charge_assault,
                            &runtime.after_charge_assaults[offset]);
                    }
                    if (node.boss.entity_template_id != 0u) {
                        // Charged, and the fight over one way or the other.
                        completed = completed && boss.state != BossState::kFighting &&
                            boss.state != BossState::kNone;
                    }
                }
            } else if (node.condition_type == GameRuleConditionType::kCountdown) {
                completed = runtime.countdown_ticks[offset] == 0u;
                if (!completed && node.assault.authored) {
                    tick_assault(
                        kernel, navigation, budget, spawner, players, node.assault,
                        &runtime.assaults[offset]);
                }
            } else {
                completed = player_count >= node.condition_count;
            }
            if (completed) {
                runtime.node_states[offset] = GameRuleNodeState::kCompleted;
                // The hold is over: a door still in its warning closes with
                // nothing put out. What has already come out stays.
                close_portals(kernel, spawner, &runtime.assaults[offset]);
                close_portals(kernel, spawner, &runtime.after_charge_assaults[offset]);
            }
        }

        // A node opens once every node pointing at it has completed.
        for (std::size_t offset = 0; offset < rule.nodes.size(); ++offset) {
            if (runtime.node_states[offset] != GameRuleNodeState::kInactive) {
                continue;
            }
            const std::uint32_t node_id = rule.nodes[offset].node_id;
            bool has_predecessor = false;
            bool all_completed = true;
            for (std::size_t source = 0; source < rule.nodes.size(); ++source) {
                const GameRuleNodeConfig& candidate = rule.nodes[source];
                if (std::find(
                        candidate.next_node_ids.begin(),
                        candidate.next_node_ids.end(),
                        node_id) == candidate.next_node_ids.end()) {
                    continue;
                }
                has_predecessor = true;
                if (runtime.node_states[source] != GameRuleNodeState::kCompleted) {
                    all_completed = false;
                }
            }
            if (has_predecessor && all_completed) {
                activate_node(kernel, rule, &runtime, offset);
            }
        }

        // Done once every node that is not optional is: a boss node counts
        // once its charge is (the fight may go on past it).
        bool all_required_done = true;
        for (std::size_t offset = 0; offset < rule.nodes.size(); ++offset) {
            if (rule.nodes[offset].optional) continue;
            const bool charged = rule.nodes[offset].boss.entity_template_id != 0u &&
                runtime.hold_done[offset] != 0u;
            if (runtime.node_states[offset] != GameRuleNodeState::kCompleted && !charged) {
                all_required_done = false;
                break;
            }
        }
        if (runtime.status == GameRuleStatus::kRunning && all_required_done) {
            runtime.status = GameRuleStatus::kCompleted;
            spdlog::info("game rule completed rule={}", rule.name);
        }
    }
}

bool GameRuleDirector::patrols_at_last_stage() const {
    for (std::size_t rule = 0; rule < runtimes_.size(); ++rule) {
        // Empty until the rule's first update.
        const std::vector<GameRuleNodeState>& states = runtimes_[rule].node_states;
        for (std::size_t node = 0; node < states.size(); ++node) {
            if (rules_[rule].nodes[node].patrols_last_stage &&
                states[node] != GameRuleNodeState::kInactive) {
                return true;
            }
        }
    }
    return false;
}

std::vector<PatrolCombatZone> GameRuleDirector::patrol_combat_zones() const {
    std::vector<PatrolCombatZone> zones;
    for (std::size_t rule = 0; rule < runtimes_.size(); ++rule) {
        const RuleRuntime& runtime = runtimes_[rule];
        for (std::size_t node = 0; node < runtime.node_states.size(); ++node) {
            const GameRuleNodeConfig& config = rules_[rule].nodes[node];
            if (!config.patrol_combat ||
                runtime.node_states[node] != GameRuleNodeState::kActive ||
                node >= runtime.hold_started.size() ||
                runtime.hold_started[node] == 0u) {
                continue;
            }
            // After the charge, a boss still out: the climbing share.
            float share = -1.0f;
            const GameRuleIncomeRampConfig& ramp = config.boss.after_charge_income;
            if (ramp.authored && runtime.hold_done[node] != 0u &&
                runtime.bosses[node].state == BossState::kFighting) {
                const std::uint32_t steps = ramp.every_ticks == 0u
                    ? 0u : runtime.after_charge_ticks[node] / ramp.every_ticks;
                share = std::min(ramp.max, ramp.start + ramp.step * static_cast<float>(steps));
            }
            // The same centre and reach the hold itself is judged by.
            zones.push_back(PatrolCombatZone{
                KernelVec3{
                    config.spawn.position.x + config.hold_offset.x,
                    config.spawn.position.y + config.hold_offset.y,
                    config.spawn.position.z + config.hold_offset.z},
                std::max(config.hold_radius,
                         config.boss.entity_template_id != 0u ? config.boss.combat_radius : 0.0f),
                config.hold_on_canopy ? kCanopyHoldHeightMeters
                                      : std::numeric_limits<float>::infinity(),
                share});
        }
    }
    return zones;
}

std::uint8_t GameRuleDirector::mission_objective_state(const BossFight& fight) {
    switch (fight.state) {
        case BossState::kDefeated: return GAME_SERVER_MISSION_OBJECTIVE_DONE;
        case BossState::kTimedOut: return GAME_SERVER_MISSION_OBJECTIVE_TIMED_OUT;
        case BossState::kNone:
        case BossState::kFighting: break;
    }
    return GAME_SERVER_MISSION_OBJECTIVE_OPEN;
}

std::vector<GameRuleDirector::BossFight> GameRuleDirector::boss_fights() const {
    std::vector<BossFight> fights;
    for (std::size_t rule = 0; rule < runtimes_.size(); ++rule) {
        const RuleRuntime& runtime = runtimes_[rule];
        for (std::size_t node = 0; node < runtime.bosses.size(); ++node) {
            const GameRuleNodeConfig& config = rules_[rule].nodes[node];
            if (config.boss.entity_template_id == 0u ||
                runtime.node_states[node] == GameRuleNodeState::kInactive) {
                continue;
            }
            const RuleRuntime::Boss& boss = runtime.bosses[node];
            fights.push_back(BossFight{
                rule, config.node_id, boss.net_id, boss.state,
                boss.state == BossState::kFighting ? boss.ticks_left : 0u});
        }
    }
    return fights;
}

bool GameRuleDirector::required_boss_undefeated() const {
    for (std::size_t rule = 0; rule < rules_.size(); ++rule) {
        const RuleRuntime& runtime = runtimes_[rule];
        for (std::size_t node = 0; node < rules_[rule].nodes.size(); ++node) {
            if (!rules_[rule].nodes[node].boss.must_defeat) continue;
            if (node >= runtime.bosses.size() || runtime.bosses[node].state != BossState::kDefeated) {
                return true;
            }
        }
    }
    return false;
}

void GameRuleDirector::close_portals(
    KernelHandle* kernel, SpawnerDirector* spawner, RuleRuntime::Assault* assault) {
    for (const RuleRuntime::Assault::Portal& portal : assault->portals) {
        if (spawner != nullptr) {
            (void)spawner->cancel_request(kernel, portal.carrier_net_id);
        }
    }
    assault->portals.clear();
}

const std::vector<GameRuleConfig>& GameRuleDirector::rules() const {
    return rules_;
}

const std::vector<GameRuleDirector::RuleRuntime>&
GameRuleDirector::runtimes() const {
    return runtimes_;
}

}  // namespace network_example::game_server
