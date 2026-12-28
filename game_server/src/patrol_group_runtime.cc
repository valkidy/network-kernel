#include "game_server/src/patrol_group_runtime.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "game_server/src/agent_steering.h"

namespace network_example::game_server {
namespace {

constexpr float kEpsilon = 0.0001f;

// The squad's frame: +X along the direction of travel, +Z to its right. Applied
// to an authored offset so a formation keeps its shape through a turn.
KernelVec3 rotate_into_heading(
    const KernelVec3& offset,
    float heading_x,
    float heading_z) {
    const float length =
        std::sqrt(heading_x * heading_x + heading_z * heading_z);
    if (length <= kEpsilon) {
        return offset;
    }
    const float forward_x = heading_x / length;
    const float forward_z = heading_z / length;
    return KernelVec3{
        offset.x * forward_x - offset.z * forward_z,
        offset.y,
        offset.x * forward_z + offset.z * forward_x,
    };
}

AgentRuntimeState* find_agent(
    std::vector<AgentRuntimeState>* agents,
    const AgentIndex& index,
    std::uint32_t net_id) {
    const std::size_t position = index.find(net_id);
    return position == AgentIndex::kNotFound ? nullptr : &(*agents)[position];
}

}  // namespace

std::uint32_t PatrolGroupRuntime::create_group(
    std::uint32_t definition_id,
    std::vector<KernelVec3> waypoints,
    const KernelVec3& origin,
    const std::vector<std::uint32_t>& member_net_ids,
    const std::vector<KernelVec3>& member_offsets,
    PatrolGroupTuning tuning) {
    if (waypoints.empty() || member_net_ids.empty() ||
        member_net_ids.size() != member_offsets.size()) {
        return 0;
    }
    PatrolGroup group;
    group.group_id = next_group_id_++;
    group.definition_id = definition_id;
    group.waypoints = std::move(waypoints);
    group.cursor = origin;
    {
        const KernelVec3& first = group.waypoints.front();
        const float x = first.x - origin.x;
        const float z = first.z - origin.z;
        if (std::sqrt(x * x + z * z) > kEpsilon) {
            group.heading_x = x;
            group.heading_z = z;
        }
    }
    group.member_net_ids = member_net_ids;
    group.member_offsets = member_offsets;
    group.tuning = tuning;
    groups_.push_back(std::move(group));
    return groups_.back().group_id;
}

void PatrolGroupRuntime::tick(
    std::vector<AgentRuntimeState>* agents,
    const AgentIndex& index,
    float delta_seconds) {
    if (agents == nullptr || delta_seconds <= 0.0f) {
        return;
    }

    // A squad that has lost everyone is not a squad, and leaving it in the list
    // would hold a slot against its definition's live ceiling for good.
    groups_.erase(
        std::remove_if(
            groups_.begin(),
            groups_.end(),
            [&agents, &index](const PatrolGroup& group) {
                return std::none_of(
                    group.member_net_ids.begin(),
                    group.member_net_ids.end(),
                    [&agents, &index](std::uint32_t net_id) {
                        return find_agent(agents, index, net_id) != nullptr;
                    });
            }),
        groups_.end());

    for (PatrolGroup& group : groups_) {
        // Casualties first, so a dead member neither holds the squad in place
        // nor keeps a slot nobody is standing in.
        for (std::size_t remaining = group.member_net_ids.size(); remaining > 0;
             --remaining) {
            const std::size_t member = remaining - 1;
            if (find_agent(agents, index, group.member_net_ids[member]) !=
                nullptr) {
                continue;
            }
            group.member_net_ids.erase(group.member_net_ids.begin() + member);
            group.member_offsets.erase(group.member_offsets.begin() + member);
        }

        // One member in a fight stops the squad. The alternative -- walking on
        // and leaving them to catch up -- reads as a squad abandoning its own,
        // and it makes the leash useless, because the slot being chased would
        // run away as fast as the pursuit dragged the member off it.
        group.holding = false;
        group.released_fighting = false;
        const auto released = [&group](std::uint32_t net_id) {
            return std::find(group.released.begin(), group.released.end(), net_id) !=
                group.released.end();
        };
        const AgentRuntimeState* alerting = nullptr;
        for (const std::uint32_t net_id : group.member_net_ids) {
            const AgentRuntimeState* member = find_agent(agents, index, net_id);
            if (released(net_id)) {
                group.released_fighting = group.released_fighting ||
                    (member != nullptr && is_engaged(member->sentry.state));
                continue;
            }
            if (member != nullptr && is_engaged(member->sentry.state)) {
                group.holding = true;
                // Hearsay is not passed on. Two members alerting each other as
                // each forgets would hold the squad for good with nobody there.
                const bool hearsay =
                    member->sentry.alerted_by_squad && member->sentry.target == 0;
                if (alerting == nullptr && member->sentry.has_attention_point && !hearsay) {
                    alerting = member;
                }
            }
        }
        // And the squad turns as one (AI plan D7): whoever is still idle
        // alerts, facing where the engaged member's attention is. A member
        // shot at alerts the rest on the short alert too. Each one's own
        // perception takes over from there; one that sees nothing forgets and
        // is alerted again for as long as the fight goes on, so it keeps
        // watching that way.
        //
        // Only one in formation. Stopping a member still on its way back would
        // pin it wherever it had got to: it forgets, takes a step and is stopped
        // again. It finishes the walk first, and its own eyes still engage
        // whatever it passes.
        if (alerting != nullptr) {
            const AgentSentryRuntimeState source = alerting->sentry;
            for (const std::uint32_t net_id : group.member_net_ids) {
                AgentRuntimeState* member = find_agent(agents, index, net_id);
                if (member == nullptr || released(net_id) ||
                    member->sentry.state != AgentSentryState::kIdle) {
                    continue;
                }
                // No slot yet is a squad on its first tick, placing it comes below.
                if (!member->patrol.has_slot ||
                    agent_steering::squad_away_from_slot(*member)) {
                    continue;
                }
                member->patrol.leash_anchor = member->position;
                agent_steering::transition_to(member, AgentSentryState::kAlert);
                member->sentry.alerted_by_squad = true;
                member->sentry.alerted_by_damage = source.alerted_by_damage;
                member->sentry.attention_point = source.attention_point;
                member->sentry.has_attention_point = true;
            }
        }

        // Only a heading that points somewhere replaces the one it has.
        const auto face = [&group](float x, float z) {
            if (std::sqrt(x * x + z * z) > kEpsilon) {
                group.heading_x = x;
                group.heading_z = z;
            }
        };
        if (group.next_waypoint < group.waypoints.size()) {
            const KernelVec3& waypoint = group.waypoints[group.next_waypoint];
            face(waypoint.x - group.cursor.x, waypoint.z - group.cursor.z);
        }

        const KernelVec3 previous_cursor = group.cursor;
        if (!group.holding && !group.route_complete) {
            float remaining = group.tuning.advance_speed_meters_per_second * delta_seconds;
            // A loop rather than one step, so a tick long enough to cross a
            // whole leg does not leave the cursor stalled on a waypoint it has
            // already passed.
            while (remaining > 0.0f &&
                   group.next_waypoint < group.waypoints.size()) {
                const KernelVec3& waypoint = group.waypoints[group.next_waypoint];
                const float distance =
                    agent_steering::horizontal_distance(group.cursor, waypoint);
                if (distance <= group.tuning.waypoint_radius_meters) {
                    ++group.next_waypoint;
                    continue;
                }
                const float step = std::min(remaining, distance);
                face(waypoint.x - group.cursor.x, waypoint.z - group.cursor.z);
                // Height along the leg, not the far end's: a slot is matched
                // to the navmesh within a few metres of the cursor's height
                // (AgentRuntimeManager::fit_squad_slots), and a leg up a
                // spiral or a slope rises more than that.
                group.cursor.x += (waypoint.x - group.cursor.x) / distance * step;
                group.cursor.y += (waypoint.y - group.cursor.y) / distance * step;
                group.cursor.z += (waypoint.z - group.cursor.z) / distance * step;
                remaining -= step;
            }
            if (group.next_waypoint >= group.waypoints.size()) {
                group.route_complete = true;
            }
        }
        if (group.route_complete && !group.holding) {
            ++group.ticks_since_route_complete;
        }

        for (std::size_t member = 0; member < group.member_net_ids.size();
             ++member) {
            AgentRuntimeState* agent =
                find_agent(agents, index, group.member_net_ids[member]);
            if (agent == nullptr || released(agent->net_id)) {
                continue;
            }
            const KernelVec3 offset = rotate_into_heading(
                group.member_offsets[member], group.heading_x, group.heading_z);
            agent->patrol.group_id = group.group_id;
            agent->patrol.slot = KernelVec3{
                group.cursor.x + offset.x,
                group.cursor.y + offset.y,
                group.cursor.z + offset.z,
            };
            agent->patrol.squad_point = group.cursor;
            agent->patrol.slot_on_navmesh = false;
            agent->patrol.has_slot = true;
            agent->patrol.travel_velocity = {};
            if (!group.holding && !group.route_complete) {
                agent->patrol.travel_velocity = KernelVec3{
                    (group.cursor.x - previous_cursor.x) / delta_seconds,
                    0.0f,
                    (group.cursor.z - previous_cursor.z) / delta_seconds,
                };
            }
        }
    }
}

const std::vector<PatrolGroup>& PatrolGroupRuntime::groups() const {
    return groups_;
}

const PatrolGroup* PatrolGroupRuntime::find_group(std::uint32_t group_id) const {
    const auto found = std::find_if(
        groups_.begin(),
        groups_.end(),
        [group_id](const PatrolGroup& group) {
            return group.group_id == group_id;
        });
    return found == groups_.end() ? nullptr : &*found;
}

void PatrolGroupRuntime::release_member(std::uint32_t net_id) {
    for (PatrolGroup& group : groups_) {
        if (std::find(group.member_net_ids.begin(), group.member_net_ids.end(), net_id) !=
                group.member_net_ids.end() &&
            std::find(group.released.begin(), group.released.end(), net_id) ==
                group.released.end()) {
            group.released.push_back(net_id);
        }
    }
}

void PatrolGroupRuntime::remove_group(std::uint32_t group_id) {
    groups_.erase(
        std::remove_if(
            groups_.begin(),
            groups_.end(),
            [group_id](const PatrolGroup& group) {
                return group.group_id == group_id;
            }),
        groups_.end());
}

}  // namespace network_example::game_server
