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
// A canopy altar or king may stand right over a ground one (the deck is 24 m
// up), and whoever is up there does not hold it. High enough for a jump, a
// knockback or the ground rising round the altar.
constexpr float kGroundHoldHeightMeters = 8.0f;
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

// Guards come out on the altar's own ground: the way to it is nearly straight.
constexpr float kGuardMaxDetour = 1.5f;
// After this many failed looks round the ring, right beside the altar.
constexpr std::uint32_t kGuardPlaceFailures = 6;
constexpr float kGuardBesideMeters = 3.0f;
// How far in front of the door a returned guard stands, and how long the door
// stays behind it.
constexpr float kGuardReturnStepMeters = 1.0f;
constexpr std::uint32_t kGuardReturnDoorTicks = 30;

// Walkable ground in the ring that can walk to the target without a long way
// round: what keeps a canopy wave on the canopy.
bool place_in_ring(
    const PatrolNavigation* navigation,
    float ring_min_meters,
    float ring_max_meters,
    float max_detour,
    const KernelVec3& target,
    std::uint64_t* random_state,
    KernelVec3* out) {
    const bool navigable = navigation != nullptr && navigation->valid();
    for (int attempt = 0; attempt < kAssaultPlaceAttempts; ++attempt) {
        const float angle = next_unit(random_state) * 6.2831853f;
        const float radius = ring_min_meters +
            next_unit(random_state) * (ring_max_meters - ring_min_meters);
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
            request.max_detour_ratio = max_detour;
            std::vector<KernelVec3> route;
            if (!navigation->find_route(request, &route)) continue;
        }
        *out = at;
        return true;
    }
    return false;
}

// A door at `origin`, its front (+x) to `target`. 0 if it could not be made.
std::uint32_t open_door(
    KernelHandle* kernel, std::uint32_t template_id, const KernelVec3& origin, const KernelVec3& target) {
    const float half_yaw = 0.5f * std::atan2(target.z - origin.z, target.x - origin.x);
    KernelServerEntityCreateInfo info{};
    info.struct_size = sizeof(info);
    info.entity_template_id = template_id;
    info.position = origin;
    // A turn about +y that brings +x onto the way to the target.
    info.rotation = KernelQuat{0.0f, -std::sin(half_yaw), 0.0f, std::cos(half_yaw)};
    std::uint32_t net_id = 0;
    return Kernel_ServerCreateEntity(kernel, &info, &net_id) ? net_id : 0u;
}

void close_door(KernelHandle* kernel, std::uint32_t net_id) {
    if (net_id != 0u) (void)Kernel_ServerDestroyEntity(kernel, net_id, KernelDespawnReason_Expired);
}

GameRuleAltarFunction altar_function(const GameRuleRewardConfig& reward) {
    switch (reward.type) {
        case GameRuleRewardType::kItems:
            return reward.is_weapon ? GameRuleAltarFunction::kStaff : GameRuleAltarFunction::kSupplies;
        case GameRuleRewardType::kReveal: return GameRuleAltarFunction::kReveal;
        case GameRuleRewardType::kNone: break;
    }
    return GameRuleAltarFunction::kNone;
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
        std::uint32_t mount_net_id = 0;
        KernelServerEntityCreateInfo mount_info = create_info;
        mount_info.entity_template_id = node.spawn.mount_template_id;
        if ((node.spawn.mount_template_id != 0u &&
             (!Kernel_ServerCreateEntity(kernel, &mount_info, &mount_net_id) ||
              mount_net_id == 0u)) ||
            !Kernel_ServerCreateEntity(kernel, &create_info, &net_id) ||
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
        if (mount_net_id != 0u) group->member_net_ids.push_back(mount_net_id);
        if (!node.spawn.controller.empty() || mount_net_id != 0u) {
            spawned_controllers_.push_back(
                SpawnedControllerSpec{net_id, node.spawn.controller, 0u, mount_net_id});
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
    if (!place_in_ring(
            navigation, assault.ring_min_meters, assault.ring_max_meters, kAssaultMaxDetour,
            target.position, random_state, &origin)) {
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
        const std::uint32_t portal =
            open_door(kernel, assault.portal_template_id, origin, target.position);
        AgentControllerSpec controller;
        controller.role = AgentControllerRole::kLockTarget;
        controller.target_net_id = target.net_id;
        const auto count_out = static_cast<std::uint32_t>(template_ids.size());
        if (portal == 0u ||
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

void GameRuleDirector::grant_reward(
    KernelHandle* kernel,
    const PatrolNavigation* navigation,
    const GameRuleConfig& rule,
    const GameRuleNodeConfig& node,
    std::uint32_t player_count,
    RuleRuntime* runtime) {
    const KernelVec3& position = node.spawn.position;
    const auto put = [&](std::uint32_t item_template_id, float distance, float angle) {
        const KernelVec3 at =
            beside(navigation, position, distance * std::cos(angle), distance * std::sin(angle));
        KernelItemInstanceId item = 0;
        std::uint32_t prop = 0;
        if (!Kernel_ServerCreateWorldItem(kernel, item_template_id, 1u, &at, &item, &prop)) {
            spdlog::error("game rule reward not placed template={}", item_template_id);
            return KernelItemInstanceId{0};
        }
        return item;
    };
    // `count` of a potion, one of each apart round the altar, the staff's side
    // (+x) left out.
    const auto put_supplies = [&](std::uint32_t item_template_id, std::uint32_t count) {
        for (std::uint32_t k = 0; k < count; ++k) {
            const float angle = 6.2831853f * static_cast<float>(k + 1u) / static_cast<float>(count + 1u);
            const KernelItemInstanceId item = put(item_template_id, kDropOffsetMeters, angle);
            if (item != 0u) runtime->drop_items.push_back(item);
        }
    };
    const GameRuleRewardConfig& reward = node.reward;
    if (reward.type == GameRuleRewardType::kReveal) {
        runtime->revealed = true;
        spdlog::info("game rule altars revealed rule={} node={}", rule.name, node.node_id);
    } else if (reward.type == GameRuleRewardType::kItems) {
        const std::uint32_t count = reward.count_by_players[
            std::clamp<std::uint32_t>(player_count, 1u, 4u) - 1u];
        if (reward.is_weapon) {
            for (std::uint32_t k = 0; k < count; ++k) {
                const KernelItemInstanceId item = put(
                    reward.item_template_id, kRewardOffsetMeters,
                    6.2831853f * static_cast<float>(k) / static_cast<float>(count));
                if (item == 0u) continue;
                // Dropped at the body on a death rather than lost with the loadout.
                (void)Kernel_ServerSetItemDropTag(kernel, item, KERNEL_DROP_TAG_MAP_WEAPON);
                runtime->reward_items.push_back(item);
            }
        } else {
            put_supplies(reward.item_template_id, count);
        }
    }
    if (node.unlock() == GameRuleUnlockType::kHold) {
        put_supplies(rule.hold_drop_item_id, rule.hold_drop_count);
    }
}

bool GameRuleDirector::tick_guards(
    KernelHandle* kernel,
    const PatrolNavigation* navigation,
    AgentBudget* budget,
    SpawnerDirector* spawner,
    const GameRuleNodeConfig& node,
    std::uint64_t now,
    RuleRuntime::Guards* guards) {
    const GameRuleGuardsConfig& config = node.guards;
    const KernelVec3& altar = node.spawn.position;
    if (!guards->started) {
        guards->started = true;
        guards->random_state = config.seed * 0x9e3779b97f4a7c15ull + node.node_id;
        for (const GameRuleGuardEntry& entry : config.members) {
            guards->pending_template_ids.insert(
                guards->pending_template_ids.end(), entry.count, entry.entity_template_id);
            guards->total_hp += entry.count * entry.max_hp;
        }
    }
    // Somewhere on the altar's own ground; beside it when the ring has nowhere
    // time after time, since an altar must never be left waiting for good.
    const auto place = [&](KernelVec3* out) {
        if (place_in_ring(
                navigation, config.ring_min_meters, config.ring_max_meters, kGuardMaxDetour,
                altar, &guards->random_state, out)) {
            guards->failed_places = 0;
            return true;
        }
        if (++guards->failed_places < kGuardPlaceFailures) return false;
        const float angle = next_unit(&guards->random_state) * 6.2831853f;
        *out = beside(
            navigation, altar, kGuardBesideMeters * std::cos(angle), kGuardBesideMeters * std::sin(angle));
        return true;
    };
    const auto join = [&](std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        if (!Kernel_ServerGetEntityState(kernel, net_id, &state) || state.valid == 0u) return;
        const auto owed = std::find(
            guards->pending_template_ids.begin(), guards->pending_template_ids.end(),
            state.entity_template_id);
        if (owed == guards->pending_template_ids.end()) return;
        guards->pending_template_ids.erase(owed);
        RuleRuntime::Guards::Member member;
        member.net_id = net_id;
        member.hp = state.hp;
        guards->members.push_back(member);
    };

    if (guards->carrier_net_id != 0u) {
        SpawnerRequestOutcome outcome;
        if (spawner == nullptr || spawner->take_request_outcome(guards->carrier_net_id, &outcome)) {
            // Closed empty (no room by then), it still owes them all.
            guards->carrier_net_id = 0u;
            guards->retry_at = now + kAssaultRetryTicks;
            for (const std::uint32_t net_id : outcome.unit_net_ids) join(net_id);
        }
    }
    // Whole or not at all: short of room it waits, however long.
    if (!guards->pending_template_ids.empty() && guards->carrier_net_id == 0u && now >= guards->retry_at) {
        guards->retry_at = now + kAssaultRetryTicks;
        const auto count = static_cast<std::uint32_t>(guards->pending_template_ids.size());
        KernelVec3 origin{};
        if ((budget == nullptr || budget->room() >= count) && place(&origin)) {
            if (config.portal_template_id != 0u && spawner != nullptr) {
                const std::uint32_t door = open_door(kernel, config.portal_template_id, origin, altar);
                if (door != 0u &&
                    spawner->request_wave(
                        kernel, SpawnerWaveRequest{door, guards->pending_template_ids, {}})) {
                    guards->carrier_net_id = door;
                } else {
                    spdlog::error("game rule guards portal failed template={}", config.portal_template_id);
                    close_door(kernel, door);
                }
            } else {
                const std::vector<std::uint32_t> owed = guards->pending_template_ids;
                for (std::uint32_t k = 0; k < count; ++k) {
                    const float angle = static_cast<float>(k) * kGoldenAngleRadians;
                    KernelServerEntityCreateInfo info{};
                    info.struct_size = sizeof(info);
                    info.entity_template_id = owed[k];
                    info.position = beside(navigation, origin, std::cos(angle) * 1.5f, std::sin(angle) * 1.5f);
                    info.rotation = kIdentityRotation;
                    std::uint32_t net_id = 0;
                    if (!Kernel_ServerCreateEntity(kernel, &info, &net_id) || net_id == 0u) continue;
                    if (budget != nullptr) budget->spend(1u);
                    join(net_id);
                }
            }
        }
    }

    std::erase_if(guards->closing_doors, [&](const std::pair<std::uint32_t, std::uint64_t>& door) {
        if (now < door.second) return false;
        close_door(kernel, door.first);
        return true;
    });
    std::erase_if(guards->members, [&](RuleRuntime::Guards::Member& member) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        if (!Kernel_ServerGetEntityState(kernel, member.net_id, &state) || state.valid == 0u ||
            state.hp == 0u) {
            close_door(kernel, member.return_door);
            return true;
        }
        member.hp = state.hp;
        const bool away = horizontal_distance(state.position, altar) > config.leash_meters ||
            (node.hold_on_canopy && std::abs(state.position.y - altar.y) > kCanopyHoldHeightMeters);
        if (!away) {
            // Back by itself, or never gone.
            close_door(kernel, member.return_door);
            member.return_door = 0u;
            member.return_at = 0u;
            member.away = false;
            return false;
        }
        if (!member.away) {
            member.away = true;
            member.away_since = now;
        }
        if (member.return_at == 0u) {
            if (now - member.away_since < config.return_ticks) return false;
            KernelVec3 at{};
            if (!place(&at)) return false;
            // The door opens first, as a wave's does; then it steps out of it.
            const float to_x = altar.x - at.x;
            const float to_z = altar.z - at.z;
            const float length = std::max(std::hypot(to_x, to_z), 0.01f);
            member.return_position = beside(
                navigation, at, to_x / length * kGuardReturnStepMeters, to_z / length * kGuardReturnStepMeters);
            std::uint32_t warning = 0;
            if (config.portal_template_id != 0u && spawner != nullptr) {
                member.return_door = open_door(kernel, config.portal_template_id, at, altar);
                for (const SpawnerCarrierConfig& carrier : spawner->carriers()) {
                    if (carrier.entity_template_id == config.portal_template_id) {
                        warning = carrier.spawner.first_wave_delay_ticks;
                    }
                }
            }
            // Never 0, which is "not on its way back".
            member.return_at = std::max<std::uint64_t>(1u, now + warning);
        }
        if (now < member.return_at) return false;
        // The same entity, so its health stays as the players left it.
        const KernelVec3 still{0.0f, 0.0f, 0.0f};
        (void)Kernel_ServerSetEntityTransform(
            kernel, member.net_id, &member.return_position, &state.rotation);
        (void)Kernel_ServerSetEntityVelocity(kernel, member.net_id, &still);
        spdlog::info("game rule guard put back node={} net_id={}", node.node_id, member.net_id);
        if (member.return_door != 0u) {
            guards->closing_doors.emplace_back(member.return_door, now + kGuardReturnDoorTicks);
        }
        member.return_door = 0u;
        member.return_at = 0u;
        member.away = false;
        return false;
    });

    guards->left_hp = 0;
    for (const std::uint32_t template_id : guards->pending_template_ids) {
        for (const GameRuleGuardEntry& entry : config.members) {
            if (entry.entity_template_id == template_id) {
                guards->left_hp += entry.max_hp;
                break;
            }
        }
    }
    for (const RuleRuntime::Guards::Member& member : guards->members) guards->left_hp += member.hp;
    if (!guards->pending_template_ids.empty() || !guards->members.empty()) return false;
    for (const auto& door : guards->closing_doors) close_door(kernel, door.first);
    guards->closing_doors.clear();
    return true;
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
    std::uint32_t lit_by = 0;
    for (const KernelServerEntityState& player : players) {
        const float away_x = altar.x - player.position.x;
        const float away_z = altar.z - player.position.z;
        const float length = std::hypot(away_x, away_z);
        if (length > 0.01f && length < nearest) {
            nearest = length;
            lit_by = player.net_id;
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
    // The altar it comes out behind hides them from it, so it is told: left to
    // see for itself, it stood there until someone walked round.
    spawned_controllers_.push_back(SpawnedControllerSpec{
        .net_id = net_id, .spec = {}, .engage_net_id = lit_by});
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
        ++runtime.clock;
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
            runtime.guards.assign(rule.nodes.size(), {});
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
                if (completed && node.unlock() != GameRuleUnlockType::kHold) {
                    if (node.unlock() == GameRuleUnlockType::kWait &&
                        runtime.hold_started[offset] == 0u) {
                        runtime.hold_started[offset] = 1u;
                        runtime.countdown_ticks[offset] = node.wait_ticks;
                    }
                    completed = node.unlock() == GameRuleUnlockType::kInstant ? true
                        : node.unlock() == GameRuleUnlockType::kWait
                        ? runtime.countdown_ticks[offset] == 0u
                        : tick_guards(
                            kernel, navigation, budget, spawner, node, runtime.clock,
                            &runtime.guards[offset]);
                    if (completed) {
                        grant_reward(kernel, navigation, rule, node, player_count, &runtime);
                    }
                } else if (completed) {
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
                                (node.hold_on_canopy
                                     ? std::abs(player.position.y - centre.y) > kCanopyHoldHeightMeters
                                     : player.position.y - centre.y > kGroundHoldHeightMeters);
                        });
                        runtime.hold_paused[offset] = holders.empty() ? 1u : 0u;
                        if (runtime.countdown_ticks[offset] == 0u) {
                            runtime.hold_done[offset] = 1u;
                            runtime.hold_paused[offset] = 0u;
                            grant_reward(kernel, navigation, rule, node, player_count, &runtime);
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
                (runtime.hold_started[node] == 0u && !runtime.guards[node].started)) {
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
                std::max(config.guards.authored() ? config.guards.leash_meters : config.hold_radius,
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

std::vector<GameRuleDirector::AltarStatus> GameRuleDirector::altars() const {
    std::vector<AltarStatus> altars;
    for (std::size_t rule = 0; rule < runtimes_.size(); ++rule) {
        const RuleRuntime& runtime = runtimes_[rule];
        for (std::size_t node = 0; node < runtime.node_states.size(); ++node) {
            const GameRuleNodeConfig& config = rules_[rule].nodes[node];
            if (config.condition_type != GameRuleConditionType::kGroupActivated ||
                runtime.node_states[node] == GameRuleNodeState::kInactive) {
                continue;
            }
            AltarStatus altar;
            altar.rule = rule;
            altar.node_id = config.node_id;
            altar.position = config.spawn.position;
            altar.function = altar_function(config.reward);
            altar.unlock = config.unlock();
            altar.is_boss_altar = config.boss.entity_template_id != 0u;
            for (const GroupRuntime& group : runtime.groups) {
                if (group.group_id == config.condition_group_id && !group.member_net_ids.empty()) {
                    altar.net_id = group.member_net_ids.front();
                }
            }
            altar.guard_kind = config.guards.kind_id;
            const RuleRuntime::Guards& guards = runtime.guards[node];
            for (const GameRuleGuardEntry& entry : config.guards.members) altar.guards_total += entry.count;
            altar.guards_left = guards.started
                ? static_cast<std::uint32_t>(guards.pending_template_ids.size() + guards.members.size())
                : altar.guards_total;
            if (runtime.node_states[node] == GameRuleNodeState::kCompleted || runtime.hold_done[node] != 0u) {
                altar.state = AltarStatus::State::kDone;
                altar.progress = 1.0f;
            } else if (runtime.hold_started[node] != 0u) {
                altar.state = runtime.hold_paused[node] != 0u ? AltarStatus::State::kPaused
                                                              : AltarStatus::State::kUnlocking;
                altar.ticks_left = runtime.countdown_ticks[node];
                altar.progress = 1.0f - static_cast<float>(altar.ticks_left) /
                    static_cast<float>(altar.unlock == GameRuleUnlockType::kWait ? config.wait_ticks
                                                                                 : config.hold_ticks);
            } else if (guards.started) {
                altar.state = AltarStatus::State::kUnlocking;
                if (guards.total_hp > 0u) {
                    altar.progress = std::clamp(
                        1.0f - static_cast<float>(guards.left_hp) / static_cast<float>(guards.total_hp),
                        0.0f, 1.0f);
                }
                for (const RuleRuntime::Guards::Member& member : guards.members) {
                    altar.guard_net_ids.push_back(member.net_id);
                }
            }
            altar.marked = runtime.revealed && altar.state != AltarStatus::State::kDone;
            altars.push_back(std::move(altar));
        }
    }
    return altars;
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
