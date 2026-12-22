// A boss's phases (W5b; docs/BOSS_DEMO_PLAYTEST_20261214_ISSUES.md, the
// gingerbread king table): as its health falls past each step's share it puts
// a status on itself, holds back for a while, keeps its health on the
// threshold through that hold (M5, W5a's health floor), uses an item on
// itself, opens doors for
// reinforcements around the players, and changes where it stops and backs
// off (K5). Its spells pick themselves by the statuses (ai.skills when).

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

#include <spdlog/spdlog.h>

#include "game_server/src/agent_runtime_manager.h"

namespace network_example::game_server {
namespace {

constexpr int kDoorPlaceAttempts = 12;
// How much further than straight a door's way to its player may be.
constexpr float kDoorMaxDetour = 2.5f;

float next_unit(std::uint64_t* state) {
    *state = *state * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<float>((*state >> 40u) & 0xFFFFFFu) / 16777216.0f;
}

// A door round `target`, on the navmesh with a way to it, as an assault's.
bool place_door(
    const PatrolNavigation& navigation,
    const BossPortalsConfig& portals,
    const KernelVec3& target,
    std::uint64_t* random_state,
    KernelVec3* out) {
    const bool navigable = navigation.valid();
    for (int attempt = 0; attempt < kDoorPlaceAttempts; ++attempt) {
        const float angle = next_unit(random_state) * 6.2831853f;
        const float radius = portals.ring_min_meters +
            next_unit(random_state) * (portals.ring_max_meters - portals.ring_min_meters);
        KernelVec3 at{target.x + std::cos(angle) * radius, target.y,
                      target.z + std::sin(angle) * radius};
        if (navigable) {
            if (!navigation.snap(at, 1.0f, &at)) continue;
            PatrolRouteRequest request;
            request.start = at;
            request.end = target;
            request.snap_half_extent_meters = 2.0f;
            request.max_detour_ratio = kDoorMaxDetour;
            std::vector<KernelVec3> route;
            if (!navigation.find_route(request, &route)) continue;
        }
        *out = at;
        return true;
    }
    return false;
}

void apply_locomotion(const BossLocomotionConfig& locomotion,
                      float* stop, float* resume, float* retreat) {
    if (locomotion.stop_distance_meters > 0.0f) *stop = locomotion.stop_distance_meters;
    if (locomotion.resume_distance_meters > 0.0f) *resume = locomotion.resume_distance_meters;
    if (locomotion.retreat_trigger_meters > 0.0f) *retreat = locomotion.retreat_trigger_meters;
}

}  // namespace

void AgentRuntimeManager::tick_boss_phases(const ActorStateView& actors) {
    // A door whose wave is out, or was refused, no longer counts as open.
    std::erase_if(boss_doors_, [&](std::uint32_t door) {
        SpawnerRequestOutcome outcome;
        if (!spawner_director_.take_request_outcome(door, &outcome)) return false;
        boss_door_units_.insert(boss_door_units_.end(), outcome.unit_net_ids.begin(),
                                outcome.unit_net_ids.end());
        boss_door_counts_.erase(door);
        return true;
    });
    std::unordered_map<std::uint32_t, const KernelServerEntityState*> by_id;
    std::vector<const KernelServerEntityState*> players;
    for (std::uint32_t index = 0; index < actors.count; ++index) {
        const KernelServerEntityState& state = actors.states[index];
        if (state.valid == 0u) continue;
        by_id[state.net_id] = &state;
        if (state.actor_type == kActorTypePlayer && state.hp > 0u &&
            (state.visual_flags & KERNEL_VISUAL_FLAG_DEAD) == 0u) {
            players.push_back(&state);
        }
    }
    std::erase_if(bosses_, [&](const auto& entry) { return by_id.count(entry.first) == 0u; });
    std::erase_if(boss_door_units_, [&](std::uint32_t net_id) {
        const auto unit = by_id.find(net_id);
        return unit == by_id.end() || unit->second->hp == 0u;
    });

    for (AgentRuntimeState& agent : agents_) {
        const ActorTemplateConfig* actor_template =
            find_actor_template(config_, agent.actor_template_id);
        if (actor_template == nullptr || !actor_template->boss_phases.any()) continue;
        const auto found = by_id.find(agent.net_id);
        if (found == by_id.end() || found->second->hp == 0u ||
            found->second->max_hp == 0u) {
            continue;
        }
        const KernelServerEntityState& self = *found->second;
        const BossPhasesConfig& phases = actor_template->boss_phases;
        const auto [entry, created] = bosses_.try_emplace(agent.net_id);
        BossRuntime& boss = entry->second;
        if (created) {
            boss.random_state = static_cast<std::uint64_t>(agent.net_id) * 0x9e3779b97f4a7c15ull + 1u;
            if (phases.has_locomotion) {
                apply_locomotion(phases.locomotion, &boss.stop_meters, &boss.resume_meters,
                                 &boss.retreat_meters);
            }
        }

        const std::uint32_t hp = self.hp;
        // M5: every gate from the start (the highest floor holds), so a hit
        // stops on the next threshold and the step sees hp sit right on it.
        if (!boss.gates_on) {
            boss.gates_on = true;
            for (std::size_t index = boss.next_step; index < phases.steps.size(); ++index) {
                const std::uint32_t gate = phases.steps[index].gate_status_id;
                if (gate != 0u && !Kernel_ServerApplyStatusEffect(kernel_, agent.net_id, gate, 0u)) {
                    boss.gates_on = false;
                }
            }
        }
        if (boss.gate_ticks_left > 0u && --boss.gate_ticks_left == 0u) {
            (void)Kernel_ServerRemoveStatusEffect(kernel_, agent.net_id, boss.gate_to_lift);
            boss.gate_to_lift = 0u;
        }
        if (boss.hold_ticks_left > 0u) --boss.hold_ticks_left;
        // M4: the opening after a slam or a big spell.
        const std::uint32_t weapon = self.weapon_ids[std::min<std::size_t>(
            self.active_weapon_slot, KERNEL_MAX_WEAPON_SLOTS - 1u)];
        if (phases.opening_status_id != 0u && self.action.phase == KernelActionPhase_Recovery &&
            self.action.action_instance_id != boss.opened_instance &&
            std::find(phases.opening_weapon_ids.begin(), phases.opening_weapon_ids.end(),
                      weapon) != phases.opening_weapon_ids.end()) {
            boss.opened_instance = self.action.action_instance_id;
            (void)Kernel_ServerApplyStatusEffect(kernel_, agent.net_id,
                                                 phases.opening_status_id, 0u);
        }

        while (boss.next_step < phases.steps.size()) {
            const BossPhaseStepConfig& step = phases.steps[boss.next_step];
            // W5a's floor rounds up: 80% of 15000 holds at 12000.
            const float threshold = std::ceil(step.below * static_cast<float>(self.max_hp));
            if (static_cast<float>(hp) > threshold) break;
            if (!shared_skills_.available(step.shared_group, step.shared_max_active)) break;
            shared_skills_.use(step.shared_group, step.shared_cooldown_ticks);
            if (step.gate_status_id != 0u) {
                if (boss.gate_ticks_left > 0u) {
                    (void)Kernel_ServerRemoveStatusEffect(kernel_, agent.net_id,
                                                          boss.gate_to_lift);
                }
                boss.gate_to_lift = step.gate_status_id;
                boss.gate_ticks_left = step.hold_ticks;
            }
            if (step.status_id != 0u) {
                (void)Kernel_ServerApplyStatusEffect(kernel_, agent.net_id, step.status_id, 0u);
            }
            if (step.hold_ticks > 0u) {
                (void)Kernel_ServerApplyStatusEffect(
                    kernel_, agent.net_id, phases.hold_status_id, step.hold_ticks);
                boss.hold_ticks_left = std::max(boss.hold_ticks_left, step.hold_ticks);
            }
            if (step.has_locomotion) {
                apply_locomotion(step.locomotion, &boss.stop_meters, &boss.resume_meters,
                                 &boss.retreat_meters);
            }
            if (step.hold_retreat_meters > 0.0f) {
                agent.retreat_cooldown_ticks = 0u;
            }
            if (step.item_template_id != 0u) {
                boss_use_item(&agent, step.item_template_id);
            }
            if (step.portals.any()) {
                boss.portal_step = boss.next_step;
                boss.portal_wave_due = true;
                boss.portal_every_left = step.portals.every_ticks;
            }
            spdlog::info("boss phase net_id={} step={} below={} hp={}/{}", agent.net_id,
                         boss.next_step, step.below, hp, self.max_hp);
            ++boss.next_step;
        }

        // K5: where its phase has it stand; a hold that backs off takes over
        // the retreat until it is over.
        agent.chase_stop_override_meters = boss.stop_meters;
        agent.chase_resume_override_meters = boss.resume_meters;
        agent.retreat_trigger_override_meters = boss.retreat_meters;
        if (boss.hold_ticks_left > 0u && boss.next_step > 0u) {
            for (std::size_t index = boss.next_step; index-- > 0u;) {
                const BossPhaseStepConfig& step = phases.steps[index];
                if (step.hold_ticks > 0u) {
                    if (step.hold_retreat_meters > 0.0f) {
                        agent.retreat_trigger_override_meters = step.hold_retreat_meters;
                    }
                    break;
                }
            }
        }

        // Doors: the step's first wave, then one every every_ticks. None
        // while it casts a quiet weapon (M1: no door on top of a lightning
        // barrage); the wave waits for the cast to end.
        if (boss.portal_step < phases.steps.size()) {
            const BossPhaseStepConfig& step = phases.steps[boss.portal_step];
            if (!boss.portal_wave_due && step.portals.every_ticks > 0u &&
                --boss.portal_every_left == 0u) {
                boss.portal_wave_due = true;
                boss.portal_every_left = step.portals.every_ticks;
            }
            const bool casting_quiet =
                self.action.phase != KernelActionPhase_None &&
                self.action.phase != KernelActionPhase_Recovery &&
                std::find(phases.quiet_weapon_ids.begin(), phases.quiet_weapon_ids.end(),
                          self.weapon_ids[std::min<std::size_t>(
                              self.active_weapon_slot, KERNEL_MAX_WEAPON_SLOTS - 1u)]) !=
                    phases.quiet_weapon_ids.end();
            if (boss.portal_wave_due && !casting_quiet && !players.empty()) {
                boss_open_portals(agent, self, phases, step, players);
                boss.portal_wave_due = false;
                // M1: every warning is a hold, not only the step's first.
                if (step.hold_ticks > 0u && boss.hold_ticks_left == 0u) {
                    (void)Kernel_ServerApplyStatusEffect(
                        kernel_, agent.net_id, phases.hold_status_id, step.hold_ticks);
                    boss.hold_ticks_left = step.hold_ticks;
                    agent.retreat_cooldown_ticks = 0u;
                }
            }
        }
    }
}

// The item a step names, used on itself the way an item skill is (P5).
void AgentRuntimeManager::boss_use_item(AgentRuntimeState* agent,
                                        std::uint32_t item_template_id) {
    BossRuntime& boss = bosses_[agent->net_id];
    if (boss.item_container == 0u &&
        !Kernel_ServerCreateInventoryContainer(kernel_, agent->net_id, 1u,
                                               &boss.item_container)) {
        spdlog::warn("boss phase: no inventory for net_id={}", agent->net_id);
        return;
    }
    KernelItemInstanceId item = 0;
    if (!Kernel_ServerCreateInventoryItem(kernel_, item_template_id, 1u, boss.item_container,
                                          &item)) {
        spdlog::warn("boss phase: could not stock item {} for net_id={}", item_template_id,
                     agent->net_id);
        return;
    }
    KernelGameplayRequest request{};
    request.struct_size = sizeof(request);
    // Apart from the item skills' ids (their low half counts up from 1).
    request.request_id = (static_cast<std::uint64_t>(agent->net_id) << 32u) |
        (0x80000000u | boss.next_item_request++);
    request.instigator_net_id = agent->net_id;
    request.domain_action = KernelDomainAction_Consume;
    request.selected_item_instance_id = item;
    request.requested_quantity = 1u;
    // event.direction: a graph's spawn_projectile drops a zero direction, and
    // what the item lays (frozen ground) stands still, so any way will do.
    request.throw_direction = KernelVec3{0.0f, 0.0f, 1.0f};
    if (!Kernel_ServerSubmitGameplayRequest(kernel_, &request)) {
        spdlog::warn("boss phase: item {} refused for net_id={}", item_template_id,
                     agent->net_id);
    }
}

// One wave of doors (K1 20%, 50%): base + per_player x players, at most max,
// and no more than max_open_portals open over every boss (M3); each by the
// next player in turn, its front to them, its units going after them.
void AgentRuntimeManager::boss_open_portals(
    const AgentRuntimeState& agent,
    const KernelServerEntityState& self,
    const BossPhasesConfig& phases,
    const BossPhaseStepConfig& step,
    const std::vector<const KernelServerEntityState*>& players) {
    BossRuntime& boss = bosses_[agent.net_id];
    const auto wanted = std::min<std::uint32_t>(
        step.portals.max,
        step.portals.base + step.portals.per_player * static_cast<std::uint32_t>(players.size()));
    const auto open = static_cast<std::uint32_t>(boss_doors_.size());
    const std::uint32_t room = open >= phases.max_open_portals ? 0u : phases.max_open_portals - open;
    std::uint32_t count = std::min(wanted, room);
    const PatrolNavigation& navigation = navigation_for_template(agent.actor_template_id);
    std::vector<std::uint32_t> template_ids;
    for (const BossPortalUnitConfig& unit : step.portals.units) {
        template_ids.insert(template_ids.end(), unit.count, unit.entity_template_id);
    }
    if (phases.max_live_units != 0u && !template_ids.empty()) {
        // Out and alive, and still to come out of the doors already open.
        auto live = static_cast<std::uint32_t>(boss_door_units_.size());
        for (const auto& [door, units] : boss_door_counts_) {
            (void)door;
            live += units;
        }
        const auto per_door = static_cast<std::uint32_t>(template_ids.size());
        const std::uint32_t fit =
            live >= phases.max_live_units ? 0u : (phases.max_live_units - live) / per_door;
        if (fit < count) {
            spdlog::info("boss phase: {} of {} doors under max_live_units={} (live {})", fit, count,
                         phases.max_live_units, live);
            count = fit;
        }
    }
    // Nearest the boss first: a one-door wave (50%) opens by whoever is
    // closest to him; a bigger one goes round them all from there.
    std::vector<const KernelServerEntityState*> by_distance = players;
    const auto distance2 = [&self](const KernelServerEntityState* other) {
        const float x = other->position.x - self.position.x;
        const float z = other->position.z - self.position.z;
        return x * x + z * z;
    };
    std::stable_sort(by_distance.begin(), by_distance.end(),
                     [&](const auto* a, const auto* b) { return distance2(a) < distance2(b); });
    for (std::uint32_t door = 0; door < count; ++door) {
        const KernelServerEntityState& target = *by_distance[door % by_distance.size()];
        KernelVec3 origin{};
        if (!place_door(navigation, step.portals, target.position, &boss.random_state,
                        &origin)) {
            spdlog::warn("boss phase: no room for a door by player {}", target.net_id);
            continue;
        }
        const float to_x = target.position.x - origin.x;
        const float to_z = target.position.z - origin.z;
        const float half_yaw = 0.5f * std::atan2(to_z, to_x);
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        info.entity_template_id = phases.portal_template_id;
        info.position = origin;
        // A turn about +y that brings the door's +x onto (to_x, to_z).
        info.rotation = KernelQuat{0.0f, -std::sin(half_yaw), 0.0f, std::cos(half_yaw)};
        std::uint32_t portal = 0;
        AgentControllerSpec controller;
        controller.role = AgentControllerRole::kLockTarget;
        controller.target_net_id = target.net_id;
        if (!Kernel_ServerCreateEntity(kernel_, &info, &portal) || portal == 0u ||
            !spawner_director_.request_wave(
                kernel_, SpawnerWaveRequest{portal, template_ids, controller})) {
            spdlog::error("boss phase: door failed template={}", phases.portal_template_id);
            if (portal != 0u) {
                (void)Kernel_ServerDestroyEntity(kernel_, portal, KernelDespawnReason_Expired);
            }
            continue;
        }
        boss_doors_.push_back(portal);
        boss_door_counts_[portal] = static_cast<std::uint32_t>(template_ids.size());
        spdlog::info("boss phase door net_id={} portal={} player={} units={}", agent.net_id,
                     portal, target.net_id, template_ids.size());
    }
}

}  // namespace network_example::game_server
