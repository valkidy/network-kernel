#include "game_server/src/agent_chaser_controller.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "ai_intent.h"
#include "game_server/src/actor_intent_executor.h"
#include "game_server/src/agent_behavior.h"
#include "game_server/src/agent_steering.h"
#include "game_server/src/ai_perception_adapter.h"
#include "game_server/src/patrol_navigation.h"
#include "kernel/src/kernel_api_internal.h"

namespace network_example::game_server {
namespace {

bool in_reach(const AgentWeaponSkill& weapon, float distance) {
    return distance >= weapon.range_min_meters &&
        (weapon.range_max_meters <= 0.0f || distance <= weapon.range_max_meters);
}

bool has_ammo(const KernelServerEntityState& self, std::uint16_t weapon_id) {
    for (std::uint8_t slot = 0; slot < self.weapon_slot_count; ++slot) {
        if (self.weapon_ids[slot] == weapon_id) {
            return self.ammo[slot] > 0u || self.reserve_magazines[slot] > 0u;
        }
    }
    return false;
}

// Mid-swing or reloading: the kernel would not take the weapon out of its hand
// (hold_selected_weapon), and a change of weapon cancels a hold.
bool busy(const KernelServerEntityState& self) {
    return self.is_reloading != 0u ||
        self.action.phase == KernelActionPhase_Windup ||
        self.action.phase == KernelActionPhase_Active;
}

std::uint32_t next_random(AgentRuntimeState* agent) {
    std::uint32_t x = agent->skill_random != 0u
        ? agent->skill_random
        : agent->net_id * 2654435761u + 0x9e3779b9u;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    agent->skill_random = x != 0u ? x : 1u;
    return agent->skill_random;
}

// How fast a mount comes round to its rider's target: 300 degrees a
// second, right round inside the shortest wind-up there is (22 ticks of it).
constexpr float kPlantedTurnRadiansPerTick = 300.0f / 180.0f * 3.14159265f / 30.0f;

// `from` about y towards `to` by at most `step` radians.
KernelQuat turned_towards(const KernelQuat& from, const KernelQuat& to, float step) {
    const auto yaw = [](const KernelQuat& q) { return 2.0f * std::atan2(q.y, q.w); };
    const float turn = std::remainder(yaw(to) - yaw(from), 2.0f * 3.14159265f);
    const float half = 0.5f * (yaw(from) + std::clamp(turn, -step, step));
    return KernelQuat{0.0f, std::sin(half), 0.0f, std::cos(half)};
}

// min..max inclusive off the agent's own stream; a max at or below the min
// is just the min, so a fixed cooldown draws nothing and changes no stream.
std::uint32_t draw_ticks(
    std::uint32_t min, std::uint32_t max, AgentRuntimeState* agent) {
    if (max <= min) return min;
    return min + next_random(agent) % (max - min + 1u);
}

// D14: keeps the weapon in hand while it can still be used and the agent has
// not just fired it; otherwise, once the agent is free to switch, draws one by
// weight from the skills that are in reach, off cooldown and loaded. With none
// usable it keeps what it has, and the pursuit closes instead.
void choose_weapon_skill(
    const std::vector<AgentWeaponSkill>& skills,
    const KernelServerEntityState& self,
    float distance,
    std::uint32_t open,
    AgentRuntimeState* agent) {
    const auto usable = [&](std::size_t index) {
        return ((open >> index) & 1u) != 0u && in_reach(skills[index], distance) &&
            agent->skill_cooldown_ticks[index] == 0u &&
            has_ammo(self, skills[index].executor.weapon_id);
    };
    if (agent->weapon_skill >= skills.size()) {
        agent->weapon_skill = 0;
    }
    if ((!agent->choose_weapon && usable(agent->weapon_skill)) || busy(self)) {
        return;
    }
    std::uint32_t total = 0;
    for (std::size_t index = 0; index < skills.size(); ++index) {
        if (usable(index)) total += skills[index].weight;
    }
    if (total == 0u) {
        return;
    }
    std::uint32_t pick = next_random(agent) % total;
    for (std::size_t index = 0; index < skills.size(); ++index) {
        if (!usable(index)) continue;
        if (pick < skills[index].weight) {
            agent->weapon_skill = static_cast<std::uint8_t>(index);
            agent->choose_weapon = false;
            return;
        }
        pick -= skills[index].weight;
    }
}

// How close Search comes to where the target was last seen before it stops
// and looks around. The same allowance a route corner gets.
constexpr float kSearchArrivalMeters = 1.0f;

bool is_zero_move(const KernelVec2& move) {
    return move.x == 0.0f && move.y == 0.0f;
}

// ai.locomotion.pause: counts the ticks the agent walks at its target, and
// every so often holds it still for a while. A tick that is not plain closing
// in -- backing off, a run-up, a leap, a charge, or already standing -- neither
// counts nor pauses, and ends a pause under way, so the pause never fights
// those.
void step_chase_pause(
    const AgentChasePauseTuning& pause, AgentRuntimeState* agent, KernelVec2* move) {
    if (pause.every_min_ticks == 0u) return;
    if (agent->retreating || agent->leap_runup_ticks > 0u ||
        agent->leap_ticks_to_landing > 0u || agent->charge_windup_ticks > 0u ||
        agent->charge_ticks_left > 0u || is_zero_move(*move)) {
        agent->chase_pause_ticks_left = 0u;
        return;
    }
    if (agent->chase_pause_ticks_left > 0u) {
        --agent->chase_pause_ticks_left;
        *move = KernelVec2{0.0f, 0.0f};
        return;
    }
    // Held one over the walking ticks left, so zero is "not drawn yet".
    if (agent->chase_pause_countdown == 0u) {
        agent->chase_pause_countdown =
            draw_ticks(pause.every_min_ticks, pause.every_max_ticks, agent) + 1u;
    }
    if (--agent->chase_pause_countdown == 0u) {
        agent->chase_pause_ticks_left =
            draw_ticks(pause.for_min_ticks, pause.for_max_ticks, agent) - 1u;
        *move = KernelVec2{0.0f, 0.0f};
    }
}

// Distance from where the agent broke off, which is what the leash bounds. A
// leash of zero means no leash.
bool leash_exceeded(float leash_meters, const AgentRuntimeState& agent) {
    return leash_meters > 0.0f &&
        agent_steering::horizontal_distance(
            agent.position, agent.patrol.leash_anchor) > leash_meters;
}

// Mirrors leap_airtime_ticks in simulation/public/simulation.h, which
// game_server does not link: the airtime of a leap that peaks apex_meters over
// the higher of its two ends, stretched to keep under the horizontal speed
// cap. The kernel takes the result as given, so the two only have to agree to
// keep tuning meaningful.
std::uint32_t leap_airtime_ticks(
    const AgentLeapTuning& leap,
    float horizontal_distance,
    float height_difference,
    float gravity_y,
    float fixed_delta_seconds) {
    float seconds = 0.0f;
    if (leap.apex_meters > 0.0f && gravity_y < 0.0f) {
        const float rise =
            leap.apex_meters + std::max(0.0f, height_difference);
        const float fall =
            leap.apex_meters + std::max(0.0f, -height_difference);
        seconds = std::sqrt(2.0f * rise / -gravity_y) +
            std::sqrt(2.0f * fall / -gravity_y);
    }
    if (leap.max_horizontal_speed_meters_per_second > 0.0f) {
        seconds = std::max(
            seconds,
            horizontal_distance / leap.max_horizontal_speed_meters_per_second);
    }
    const float ticks = std::ceil(seconds / fixed_delta_seconds);
    // The kernel refuses a one-step leap.
    return ticks < 2.0f ? 2u : static_cast<std::uint32_t>(ticks);
}

// The last ticks of an airtime that are the leap's fall; zero for one that
// flies gravity's own arc. The kernel wants two ticks of rise at least.
std::uint32_t leap_fall_ticks(
    const AgentLeapTuning& leap, std::uint32_t airtime_ticks) {
    if (leap.fall_share <= 0.0f || airtime_ticks < 3u) {
        return 0u;
    }
    return std::clamp(
        static_cast<std::uint32_t>(
            std::lround(leap.fall_share * static_cast<float>(airtime_ticks))),
        1u, airtime_ticks - 2u);
}

// How far to back straight off from a ledge's riser, standing at its foot, for
// a leap `climb` metres up onto a spot `ahead` metres away to clear the edge:
// the least run-up whose arc is `clearance` over the top where the capsule's
// front reaches the face, plus a margin, or zero if none inside the band does.
//
// The riser is taken to stand where the agent does -- a refusal at the foot
// is what asks -- and the arc is the one the kernel solves: horizontal speed
// constant, so the face is crossed at fraction f = b / (b + ahead) of the
// airtime T, where the height is climb*f + (-g*T^2/2)*f*(1-f) -- or, for a
// leap with a timed fall, where its own rise or fall has it. The kernel's own
// sweep still has the last word.
float ledge_runup_meters(
    const AgentLeapTuning& leap,
    float climb,
    float ahead,
    float gravity_y,
    float fixed_delta_seconds) {
    constexpr float kClearanceMeters = 0.5f;
    constexpr float kMarginMeters = 0.5f;
    constexpr float kStepMeters = 0.25f;
    if (!(climb > 0.0f) || !(gravity_y < 0.0f) || !(fixed_delta_seconds > 0.0f)) {
        return 0.0f;
    }
    for (float back = kStepMeters;
         ahead + back + kMarginMeters <= leap.max_distance_meters;
         back += kStepMeters) {
        const float across = ahead + back;
        const std::uint32_t airtime = leap_airtime_ticks(
            leap, across, climb, gravity_y, fixed_delta_seconds);
        const float seconds = static_cast<float>(airtime) * fixed_delta_seconds;
        const float f = back / across;
        float height =
            climb * f + -gravity_y * seconds * seconds * 0.5f * f * (1.0f - f);
        if (const std::uint32_t fall = leap_fall_ticks(leap, airtime); fall > 0u) {
            const float fall_share =
                static_cast<float>(fall) / static_cast<float>(airtime);
            const float rise_share = 1.0f - fall_share;
            const float off_apex = f < rise_share
                ? 1.0f - f / rise_share
                : (f - rise_share) / fall_share;
            const float peak = climb + leap.apex_meters;
            height = peak -
                (f < rise_share ? peak : leap.apex_meters) * off_apex * off_apex;
        }
        if (height >= climb + kClearanceMeters) {
            return back + kMarginMeters;
        }
    }
    return 0.0f;
}

// Starts a leap at the target if it is in the band and the agent is free to.
// The landing spot is fixed here, at lift-off: a target that moves after the
// agent commits is where the leap misses. Returns whether one was enqueued;
// the kernel may still refuse it, which the next tick's flags show.
//
// target_feet is the target's own position, not perception's target_position:
// that is an aim point at the body's centre, and read as the ground it put a
// level leap 0.9 m uphill and stretched its airtime to match.
//
// A target up a ledge it cannot walk to is leapt at from any distance in the
// band or under it, since under it is where a melee unit ends up: at the foot,
// swinging at air. Not for ground it can walk up, where a leap would only be
// showing off, and not past what a leap can sensibly clear.
bool try_start_leap(
    KernelHandle* kernel,
    const AgentChaserConfig& config,
    AgentRuntimeState* agent,
    const KernelServerEntityState& self,
    const KernelVec3& target_feet,
    const PatrolNavigation* navigation) {
    // A terrace's riser is 1.2 m and the walkable slopes between them are
    // gentle; less than this is rarely a ledge at all.
    constexpr float kLedgeMinMeters = 1.5f;
    constexpr float kLedgeMaxMeters = 10.0f;
    // The last resort, past the target: the arc then comes down through it
    // and lands on its head (issue_20261125_135253, measured y 7.75 on a 6 m
    // ledge). Short of it or beside it first, where that is ledge ground; short
    // of a target at the edge is the air in front of it, which the navmesh
    // turns down.
    constexpr float kLedgeLandingPastMeters = 1.2f;
    // How far off the ledge's height a landing spot may snap and still count
    // as on it.
    constexpr float kLedgeLandingLevelMeters = 1.0f;
    const AgentLeapTuning& leap = config.chase.leap;
    if (leap.max_distance_meters <= 0.0f || agent->leap_ticks_to_landing > 0u ||
        agent->leap_cooldown_ticks > 0u ||
        (self.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) == 0u ||
        (self.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) != 0u) {
        return false;
    }
    const float dx = target_feet.x - agent->position.x;
    const float dz = target_feet.z - agent->position.z;
    const float distance = std::hypot(dx, dz);
    if (distance > leap.max_distance_meters) {
        return false;
    }
    const float climb = target_feet.y - agent->position.y;
    // Higher than it can leap: it keeps chasing on foot instead.
    if (leap.max_rise_meters > 0.0f && climb > leap.max_rise_meters) {
        return false;
    }
    const float ledge_max =
        leap.max_rise_meters > 0.0f ? leap.max_rise_meters : kLedgeMaxMeters;
    const bool up_a_ledge = climb >= kLedgeMinMeters && climb <= ledge_max;
    if (distance < leap.min_distance_meters) {
        if (!up_a_ledge) {
            return false;
        }
        const std::optional<bool> line = navigation != nullptr && navigation->valid()
            ? navigation->walkable_line(agent->position, target_feet, 1.0f)
            : std::nullopt;
        if (line.value_or(false)) {
            return false;
        }
    }
    KernelVec3 destination = target_feet;
    if (up_a_ledge) {
        if (distance > 0.0001f && navigation != nullptr && navigation->valid()) {
            // Unit vectors towards the target and across it.
            const float ux = dx / distance;
            const float uz = dz / distance;
            const float near = leap.landing_distance_meters;
            const std::array<KernelVec3, 4> candidates{{
                {target_feet.x - ux * near, target_feet.y, target_feet.z - uz * near},
                {target_feet.x - uz * near, target_feet.y, target_feet.z + ux * near},
                {target_feet.x + uz * near, target_feet.y, target_feet.z - ux * near},
                {target_feet.x + ux * kLedgeLandingPastMeters, target_feet.y,
                 target_feet.z + uz * kLedgeLandingPastMeters},
            }};
            for (const KernelVec3& candidate : candidates) {
                KernelVec3 ground{};
                if (navigation->snap(candidate, 0.5f, &ground) &&
                    std::fabs(ground.y - target_feet.y) <= kLedgeLandingLevelMeters) {
                    destination = ground;
                    break;
                }
            }
        }
    } else {
        const float short_of = distance - leap.landing_distance_meters;
        destination.x = agent->position.x + dx * (short_of / distance);
        destination.z = agent->position.z + dz * (short_of / distance);
    }
    const float travel = std::hypot(
        destination.x - agent->position.x, destination.z - agent->position.z);
    // The target's feet stand in for the ground under the landing spot,
    // which only the kernel probes.
    const std::uint32_t airtime = leap_airtime_ticks(
        leap,
        travel,
        destination.y - agent->position.y,
        config.gravity_y,
        Kernel_GetFixedDeltaSeconds(kernel));
    if (!Kernel_ServerEnqueueEntityLeap(
            kernel, KernelCommandSource_AI, agent->net_id, &destination, airtime,
            leap_fall_ticks(leap, airtime), leap.apex_meters)) {
        return false;
    }
    agent->leap_ticks_to_landing = airtime;
    agent->leap_cooldown_ticks =
        airtime + draw_ticks(leap.cooldown_ticks, leap.cooldown_max_ticks, agent);
    agent->leap_awaiting_arm = true;
    agent->leap_up_a_ledge = up_a_ledge;
    agent->leap_destination = destination;
    return true;
}

// How often a pursuer that cannot walk straight at its target asks the
// navmesh again; how far the target may move before it asks at once; and the
// longest way round it takes, against the straight line -- past that it is
// as good as unreachable (a squad's own cap measured 18x on a built level).
constexpr std::uint32_t kChaseRouteRecheckTicks = 15u;
constexpr float kChaseRouteGoalMovedMeters = 2.0f;
constexpr float kChaseRouteMaxDetourRatio = 4.0f;
// Close enough to a route corner, or to where it was alerted, to count as
// there.
constexpr float kChaseRouteArrivalMeters = 1.0f;

// Whether the agent can walk to `target_feet`, straight or round, refreshed
// when the last answer is due or stale. A leap is a separate question: a
// target it cannot walk to may still be one it can leap to.
AgentChaseReach update_chase_route(
    const PatrolNavigation* navigation,
    std::uint32_t target,
    const KernelVec3& target_feet,
    AgentRuntimeState* agent) {
    if (navigation == nullptr || !navigation->valid()) {
        agent->chase_reach = AgentChaseReach::kUnknown;
        return agent->chase_reach;
    }
    if (agent->chase_route_recheck_ticks > 0u) {
        --agent->chase_route_recheck_ticks;
    }
    const bool due = agent->chase_route_recheck_ticks == 0u ||
        agent->chase_route_target != target ||
        agent_steering::horizontal_distance(agent->chase_route_goal, target_feet) >
            kChaseRouteGoalMovedMeters;
    if (!due) {
        return agent->chase_reach;
    }
    agent->chase_route_recheck_ticks = kChaseRouteRecheckTicks;
    agent->chase_route_target = target;
    agent->chase_route_goal = target_feet;
    agent->chase_route.clear();
    agent->chase_route_next = 0;
    const std::optional<bool> line =
        navigation->walkable_line(agent->position, target_feet, 1.0f);
    if (!line.has_value()) {
        agent->chase_reach = AgentChaseReach::kUnknown;
    } else if (*line) {
        agent->chase_reach = AgentChaseReach::kStraight;
    } else {
        PatrolRouteRequest request;
        request.start = agent->position;
        request.end = target_feet;
        request.snap_half_extent_meters = 1.0f;
        request.max_detour_ratio = kChaseRouteMaxDetourRatio;
        agent->chase_reach =
            navigation->find_route(request, &agent->chase_route) &&
                    !agent->chase_route.empty()
            ? AgentChaseReach::kRoute
            : AgentChaseReach::kUnreachable;
    }
    return agent->chase_reach;
}

// The move that goes with a reach other than straight: the next corner of the
// route, or back towards where it was alerted when there is no way on foot.
// False leaves the straight chase's move as it is.
bool chase_route_move(
    float input_magnitude,
    AgentRuntimeState* agent,
    KernelVec2* move) {
    if (agent->chase_reach == AgentChaseReach::kRoute) {
        while (agent->chase_route_next < agent->chase_route.size() &&
               agent_steering::horizontal_distance(
                   agent->position, agent->chase_route[agent->chase_route_next]) <=
                   kChaseRouteArrivalMeters) {
            ++agent->chase_route_next;
        }
        if (agent->chase_route_next >= agent->chase_route.size()) {
            // At the route's end and still no straight line: ask again.
            agent->chase_route_recheck_ticks = 0u;
            return false;
        }
        *move = agent_steering::horizontal_move_toward(
            agent->position, agent->chase_route[agent->chase_route_next],
            input_magnitude);
        return true;
    }
    if (agent->chase_reach == AgentChaseReach::kUnreachable) {
        *move = agent_steering::horizontal_distance(
                    agent->position, agent->patrol.leash_anchor) >
                kChaseRouteArrivalMeters
            ? agent_steering::horizontal_move_toward(
                  agent->position, agent->patrol.leash_anchor, input_magnitude)
            : KernelVec2{0.0f, 0.0f};
        return true;
    }
    return false;
}

// What the tick after a leap was asked for says: armed, or refused. A leap up
// a ledge refused for the first time on this approach gets a run-up -- the
// arc from the foot of a riser runs into it -- and the leap is free to go
// again the moment the run-up is done. Any other refusal waits out the
// cooldown it was given.
void read_leap_arming(
    const AgentChaserConfig& config,
    float fixed_delta_seconds,
    bool armed,
    AgentRuntimeState* agent) {
    if (!agent->leap_awaiting_arm) {
        return;
    }
    agent->leap_awaiting_arm = false;
    if (armed) {
        agent->leap_runup_spent = false;
        return;
    }
    if (!agent->leap_up_a_ledge || agent->leap_runup_spent) {
        agent->leap_runup_spent = false;
        return;
    }
    const float back = ledge_runup_meters(
        config.chase.leap,
        agent->leap_destination.y - agent->position.y,
        agent_steering::horizontal_distance(agent->position, agent->leap_destination),
        config.gravity_y,
        fixed_delta_seconds);
    if (back <= 0.0f || config.sentry.move_speed_meters_per_second <= 0.0f) {
        return;
    }
    agent->leap_runup_spent = true;
    agent->leap_runup_start = agent->position;
    agent->leap_runup_meters = back;
    // Twice the walk it should take, and a second besides.
    agent->leap_runup_ticks = static_cast<std::uint32_t>(std::ceil(
        2.0f * back / (config.sentry.move_speed_meters_per_second * fixed_delta_seconds))) +
        static_cast<std::uint32_t>(std::ceil(1.0f / fixed_delta_seconds));
    agent->leap_runup_total_ticks = agent->leap_runup_ticks;
    agent->leap_runup_window_meters = 0.0f;
    agent->leap_cooldown_ticks = 0u;
}

// One tick of a run-up: straight away from the target, until it has backed
// off far enough, its ticks are spent, or it has stopped making ground (a
// wall behind it). Returns whether it is still backing off; on the tick it
// ends, the leap may go at once.
bool step_ledge_runup(
    const KernelVec3& target_position,
    AgentRuntimeState* agent,
    KernelVec2* move) {
    if (agent->leap_runup_ticks == 0u) {
        return false;
    }
    // How often progress is checked, and the least it must have made since
    // the last check, in metres.
    constexpr std::uint32_t kStallWindowTicks = 15u;
    constexpr float kStallMeters = 0.3f;
    const float backed =
        agent_steering::horizontal_distance(agent->position, agent->leap_runup_start);
    const std::uint32_t elapsed = agent->leap_runup_total_ticks - agent->leap_runup_ticks;
    if (elapsed > 0u && elapsed % kStallWindowTicks == 0u) {
        if (backed - agent->leap_runup_window_meters < kStallMeters) {
            agent->leap_runup_ticks = 0u;
            return false;
        }
        agent->leap_runup_window_meters = backed;
    }
    const float dx = agent->position.x - target_position.x;
    const float dz = agent->position.z - target_position.z;
    const float length = std::hypot(dx, dz);
    --agent->leap_runup_ticks;
    if (backed >= agent->leap_runup_meters || length < 0.0001f ||
        agent->leap_runup_ticks == 0u) {
        agent->leap_runup_ticks = 0u;
        return false;
    }
    *move = KernelVec2{dx / length, dz / length};
    return true;
}

// The ground between a charge and its target (AgentChargeTuning). A template
// with no navmesh to ask -- a hover, a test's bare floor -- is not held to one.
bool charge_ground_holds(
    const AgentChargeTuning& charge,
    const PatrolNavigation* navigation,
    const KernelVec3& from,
    const KernelVec3& target_feet) {
    if (charge.max_height_difference_meters > 0.0f &&
        std::fabs(target_feet.y - from.y) > charge.max_height_difference_meters) {
        return false;
    }
    return !charge.needs_walkable_line || navigation == nullptr ||
        !navigation->valid() ||
        navigation->walkable_line(from, target_feet, 1.0f).value_or(false);
}

// Starts winding up a charge if the target is in the band and the agent is
// free to: on the ground, not knocked back or staggered, not leaping, and off
// cooldown. The run itself is released by release_charge once the wind-up is
// spent.
bool try_start_charge(
    KernelHandle* kernel,
    const AgentChaserConfig& config,
    const PatrolNavigation* navigation,
    std::vector<KernelStatusEffectView>* statuses,
    AgentRuntimeState* agent,
    const KernelServerEntityState& self,
    const KernelVec3& target_feet) {
    const AgentChargeTuning& charge = config.chase.charge;
    if (charge.max_distance_meters <= 0.0f || agent->charge_cooldown_ticks > 0u ||
        agent->charge_windup_ticks > 0u || agent->charge_ticks_left > 0u ||
        agent->leap_ticks_to_landing > 0u ||
        (self.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) == 0u ||
        (self.visual_flags & (KERNEL_VISUAL_FLAG_KNOCKED_BACK |
                              KERNEL_VISUAL_FLAG_STAGGERED)) != 0u) {
        return false;
    }
    const float distance = std::hypot(
        target_feet.x - agent->position.x, target_feet.z - agent->position.z);
    if (distance < charge.min_distance_meters ||
        distance > charge.max_distance_meters) {
        return false;
    }
    if (!charge.when.holds(
            agent->sentry.state, self.hp, agent->max_hp,
            [&](std::uint32_t status_id) {
                return agent_has_status(kernel, agent->net_id, status_id, statuses);
            }) ||
        !charge_ground_holds(charge, navigation, agent->position, target_feet)) {
        return false;
    }
    // Plus one: release_charge spends a tick of it before it looks.
    agent->charge_windup_ticks = charge.windup_ticks + 1u;
    return true;
}

// Releases the run at where the target stands now: the line is fixed here, so
// a target that moves after this is where the charge misses. Long enough to
// pass overshoot_meters beyond that spot. Whatever the kernel says, the agent
// goes on cooldown, so a refused charge is not retried every tick.
void release_charge(
    KernelHandle* kernel,
    const AgentChaserConfig& config,
    const PatrolNavigation* navigation,
    AgentRuntimeState* agent,
    const KernelVec3& target_feet) {
    const AgentChargeTuning& charge = config.chase.charge;
    agent->charge_cooldown_ticks =
        draw_ticks(charge.cooldown_ticks, charge.cooldown_max_ticks, agent);
    const float dx = target_feet.x - agent->position.x;
    const float dz = target_feet.z - agent->position.z;
    const float distance = std::hypot(dx, dz);
    if (distance <= 0.0001f ||
        !charge_ground_holds(charge, navigation, agent->position, target_feet)) {
        return;
    }
    const float seconds =
        (distance + charge.overshoot_meters) / charge.speed_meters_per_second;
    const float ticks = std::ceil(seconds / Kernel_GetFixedDeltaSeconds(kernel));
    const std::uint32_t duration = static_cast<std::uint32_t>(std::clamp(
        ticks, 1.0f, static_cast<float>(KERNEL_MAX_IMPULSE_LOCKOUT_TICKS)));
    const KernelVec3 direction{dx / distance, 0.0f, dz / distance};
    if (!Kernel_ServerEnqueueEntityCharge(
            kernel,
            KernelCommandSource_AI,
            agent->net_id,
            &direction,
            charge.speed_meters_per_second,
            duration,
            charge.weapon_id)) {
        return;
    }
    agent->charge_ticks_left = duration;
    agent->charge_direction = direction;
    agent->charge_cooldown_ticks = duration + agent->charge_cooldown_ticks;
}

// Where one agent of a spaced template stands this tick (chase.spacing_meters):
// its spot on the ring round a target it shares, and the push away from the
// others of its template that are too close.
struct ChaseSpacing {
    bool has_slot = false;
    KernelVec3 slot{0.0f, 0.0f, 0.0f};
    KernelVec2 push{0.0f, 0.0f};
};

// A push weaker than this is left out of the move: two agents parked in their
// slots sit a little inside the spacing whenever they stopped short of them,
// and acting on that would walk them on and off the spot every tick.
constexpr float kSpacingPushDeadzone = 0.15f;

// How far off the line to its target a spaced agent may walk. A legged body
// turns to where it walks and its eyes turn with it, so a giant sent round
// the target to its slot looked away (its cone is 140 degrees), lost sight,
// fell back to Search and walked straight in to where it last saw it. Inside
// the giant's half-cone of 70, with room for the body's turn lagging behind.
constexpr float kSpacingMaxOffTargetDegrees = 65.0f;

// The ring's spots and every agent's push, worked out once for the batch
// before any agent moves, from where they all stood at the start of the tick.
// Who is pursuing what is last tick's answer: this tick's is only known once
// each agent has run.
std::vector<ChaseSpacing> plan_chase_spacing(
    const AgentChaseTuning& chase,
    const PerceptionFrame& frame,
    const AgentBatch& agents) {
    std::vector<ChaseSpacing> spacing(agents.size());
    const float spacing_meters = chase.spacing_meters;
    if (spacing_meters <= 0.0f || agents.size() < 2u) {
        return spacing;
    }
    constexpr float kPi = 3.14159265358979f;
    struct Member {
        std::size_t index = 0;
        std::uint32_t net_id = 0;
        KernelVec3 position{0.0f, 0.0f, 0.0f};
        // Zero unless it is engaging something.
        std::uint32_t target = 0;
        float bearing = 0.0f;
        float rank = 0.0f;
    };
    std::vector<Member> members;
    members.reserve(agents.size());
    for (std::size_t index = 0; index < agents.size(); ++index) {
        const AgentRuntimeState& agent = *agents[index];
        const KernelServerEntityState* state = frame.actor_state(agent.net_id);
        if (state == nullptr) {
            continue;
        }
        Member member;
        member.index = index;
        member.net_id = agent.net_id;
        member.position = state->position;
        if (agent.sentry.target != 0u &&
            (agent.sentry.state == AgentSentryState::kAlert ||
             is_pursuing(agent.sentry.state))) {
            member.target = agent.sentry.target;
        }
        members.push_back(member);
    }

    // The push, from every other agent of the template, engaged or not.
    for (const Member& self : members) {
        if (self.target == 0u) {
            continue;
        }
        KernelVec2 push{0.0f, 0.0f};
        for (const Member& other : members) {
            if (other.net_id == self.net_id) {
                continue;
            }
            const float dx = self.position.x - other.position.x;
            const float dz = self.position.z - other.position.z;
            const float distance = std::sqrt(dx * dx + dz * dz);
            if (distance >= spacing_meters) {
                continue;
            }
            const float weight = 1.0f - distance / spacing_meters;
            if (distance > 1e-4f) {
                push.x += dx / distance * weight;
                push.y += dz / distance * weight;
            } else {
                // Standing on the same spot: split them by net id, so each
                // goes its own way and a replay goes the same way.
                push.x += self.net_id < other.net_id ? -weight : weight;
            }
        }
        if (std::sqrt(push.x * push.x + push.y * push.y) >= kSpacingPushDeadzone) {
            spacing[self.index].push = push;
        }
    }

    // The rings, for each target more than one of them is after. The nearest
    // fill the inner ring, between stop and resume so a member in its spot is
    // already holding and in reach; who does not fit waits on the next ring
    // out, a spacing further, and so on. Each ring's spots are a spacing apart
    // and spread round its members' own bearing by at most
    // kSpacingMaxOffTargetDegrees either way: a spot further round than that
    // cannot be walked to while keeping the target in sight.
    const float max_arc = kSpacingMaxOffTargetDegrees * kPi / 180.0f;
    const float inner_radius =
        0.5f * (chase.stop_distance_meters + chase.resume_distance_meters);
    std::vector<Member*> group;
    std::vector<Member*> ring;
    for (std::size_t first = 0; first < members.size(); ++first) {
        const std::uint32_t target = members[first].target;
        const KernelServerEntityState* target_state =
            target != 0u ? frame.actor_state(target) : nullptr;
        if (target_state == nullptr) {
            continue;
        }
        // Each group once: from its first member only.
        bool seen_before = false;
        for (std::size_t earlier = 0; earlier < first; ++earlier) {
            seen_before = seen_before || members[earlier].target == target;
        }
        if (seen_before) {
            continue;
        }
        group.clear();
        for (Member& member : members) {
            if (member.target == target) {
                const float dx = member.position.x - target_state->position.x;
                const float dz = member.position.z - target_state->position.z;
                member.bearing = std::atan2(dz, dx);
                // Who is nearer gets the inner ring. One already parked counts
                // a spacing nearer, so two closing at about the same range do
                // not trade rings every tick.
                member.rank = std::sqrt(dx * dx + dz * dz) -
                    (agents[member.index]->chase_holding ? spacing_meters : 0.0f);
                group.push_back(&member);
            }
        }
        if (group.size() < 2u) {
            continue;
        }
        std::sort(group.begin(), group.end(), [](const Member* lhs, const Member* rhs) {
            return lhs->rank != rhs->rank ? lhs->rank < rhs->rank
                                          : lhs->net_id < rhs->net_id;
        });
        std::size_t placed = 0;
        for (float radius = inner_radius; placed < group.size();
             radius += spacing_meters) {
            const float gap = spacing_meters < 2.0f * radius
                ? 2.0f * std::asin(spacing_meters / (2.0f * radius))
                : 2.0f * kPi;
            const std::size_t capacity = gap > 2.0f * max_arc
                ? 1u
                : static_cast<std::size_t>(2.0f * max_arc / gap) + 1u;
            ring.assign(
                group.begin() + static_cast<std::ptrdiff_t>(placed),
                group.begin() + static_cast<std::ptrdiff_t>(
                    std::min(group.size(), placed + capacity)));
            placed += ring.size();
            // Round the ring in bearing order, about its members' mean bearing:
            // unwrapped from the widest gap between them, so a ring straddling
            // +-180 degrees reads as one run, not two ends.
            std::sort(ring.begin(), ring.end(), [](const Member* lhs, const Member* rhs) {
                return lhs->bearing != rhs->bearing ? lhs->bearing < rhs->bearing
                                                    : lhs->net_id < rhs->net_id;
            });
            const std::size_t count = ring.size();
            std::size_t start = 0;
            float widest = -1.0f;
            for (std::size_t k = 0; k < count; ++k) {
                const float next = k + 1u < count ? ring[k + 1u]->bearing
                                                  : ring[0]->bearing + 2.0f * kPi;
                if (next - ring[k]->bearing > widest) {
                    widest = next - ring[k]->bearing;
                    start = (k + 1u) % count;
                }
            }
            float mean = 0.0f;
            for (std::size_t k = 0; k < count; ++k) {
                mean += ring[(start + k) % count]->bearing +
                    (start + k >= count ? 2.0f * kPi : 0.0f);
            }
            mean /= static_cast<float>(count);
            for (std::size_t k = 0; k < count; ++k) {
                const float angle = mean +
                    (static_cast<float>(k) - 0.5f * static_cast<float>(count - 1u)) * gap;
                ChaseSpacing& entry = spacing[ring[(start + k) % count]->index];
                entry.has_slot = true;
                entry.slot = KernelVec3{
                    target_state->position.x + radius * std::cos(angle),
                    target_state->position.y,
                    target_state->position.z + radius * std::sin(angle),
                };
            }
        }
    }
    return spacing;
}

// While holding, the share of the target's own horizontal velocity that carries
// it away from `from`, as a move input (a fraction of `move_speed`). Zero for a
// target standing still or coming closer: a holding agent never backs off.
//
// Holding used to be a dead stop. A target walking away crosses the band
// between stop and resume (0.3 m for the gingerbread) in a few ticks, so the
// chaser stood still, ran, closed, and stood still again -- a stop of ~50 ms
// every ~60 ms (issue_20261120_210012). Keeping pace with the receding part
// holds the gap instead; the band only has to absorb what that misses.
KernelVec2 follow_receding(
    const KernelVec3& from,
    const KernelVec3& toward,
    const KernelVec3& target_velocity,
    float move_speed,
    float input_magnitude) {
    const float dx = toward.x - from.x;
    const float dz = toward.z - from.z;
    const float length = std::sqrt(dx * dx + dz * dz);
    if (length <= 1e-4f || move_speed <= 0.0f) {
        return KernelVec2{0.0f, 0.0f};
    }
    const float receding =
        (target_velocity.x * dx + target_velocity.z * dz) / length;
    if (receding <= 0.0f) {
        return KernelVec2{0.0f, 0.0f};
    }
    const float input = std::min(receding / move_speed, input_magnitude);
    return KernelVec2{dx / length * input, dz / length * input};
}

// Hysteresis around the stop distance. Without the separate resume threshold an
// agent parked exactly on the boundary would start and stop every tick. Holding
// still keeps pace with a target walking away (follow_receding).
//
// With a ring slot it walks to the slot instead and holds there, on the same
// width of hysteresis measured from the slot; either way the push of
// `spacing` rides on top.
KernelVec2 chase_move(
    const AgentChaseTuning& chase,
    AgentRuntimeState* agent,
    const KernelVec3& target_position,
    const KernelVec3& target_velocity,
    float move_speed,
    const ChaseSpacing& spacing) {
    KernelVec2 move{0.0f, 0.0f};
    if (spacing.has_slot) {
        const float band = chase.resume_distance_meters - chase.stop_distance_meters;
        const float distance =
            agent_steering::horizontal_distance(agent->position, spacing.slot);
        if (agent->chase_holding) {
            if (distance >= band) {
                agent->chase_holding = false;
            }
        } else if (distance <= 0.5f * band) {
            agent->chase_holding = true;
        }
        if (!agent->chase_holding) {
            move = agent_steering::horizontal_move_toward(
                agent->position, spacing.slot, chase.input_magnitude);
        } else {
            move = follow_receding(
                agent->position, spacing.slot, target_velocity, move_speed,
                chase.input_magnitude);
        }
    } else {
        const float distance =
            agent_steering::horizontal_distance(agent->position, target_position);
        if (agent->chase_holding) {
            if (distance >= chase.resume_distance_meters) {
                agent->chase_holding = false;
            }
        } else if (distance <= chase.stop_distance_meters) {
            agent->chase_holding = true;
        }
        if (!agent->chase_holding) {
            move = agent_steering::horizontal_move_toward(
                agent->position, target_position, chase.input_magnitude);
        } else {
            move = follow_receding(
                agent->position, target_position, target_velocity, move_speed,
                chase.input_magnitude);
        }
    }
    if (!spacing.has_slot && is_zero_move(spacing.push)) {
        return move;
    }
    move.x += spacing.push.x * chase.input_magnitude;
    move.y += spacing.push.y * chase.input_magnitude;
    float length = std::sqrt(move.x * move.x + move.y * move.y);
    if (length <= 1e-4f) {
        return KernelVec2{0.0f, 0.0f};
    }
    if (length > chase.input_magnitude) {
        move.x *= chase.input_magnitude / length;
        move.y *= chase.input_magnitude / length;
        length = chase.input_magnitude;
    }
    // Kept within sight of the target (kSpacingMaxOffTargetDegrees). A move
    // turned back to the edge of that closes on the target, so only one
    // heading off to the side, with room left to close, is turned back; one
    // heading away (the push, mostly) or inside the stop distance stands
    // instead. A legged agent cannot back off without turning its back.
    const float to_x = target_position.x - agent->position.x;
    const float to_z = target_position.z - agent->position.z;
    const float to_target = std::atan2(to_z, to_x);
    const float off_target = std::remainder(
        std::atan2(move.y, move.x) - to_target, 2.0f * 3.14159265358979f);
    const float max_off = kSpacingMaxOffTargetDegrees * 3.14159265358979f / 180.0f;
    if (std::abs(off_target) <= max_off) {
        return move;
    }
    if (std::abs(off_target) > 0.5f * 3.14159265358979f ||
        std::sqrt(to_x * to_x + to_z * to_z) <= chase.stop_distance_meters) {
        return KernelVec2{0.0f, 0.0f};
    }
    const float heading = to_target + (off_target > 0.0f ? max_off : -max_off);
    return KernelVec2{length * std::cos(heading), length * std::sin(heading)};
}

// A retreat that is getting somewhere covers this share of what its input
// asks for over each window; one that does not is up against something and
// fights from where it is.
constexpr std::uint32_t kRetreatStallWindowTicks = 15u;
constexpr float kRetreatStallFraction = 0.3f;
// Stops this short of the leash, so backing off is never what breaks it.
constexpr float kRetreatLeashMarginMeters = 0.5f;
// The ways it may back off, tried in order: straight away from the target,
// then 45 and 90 degrees either side. Past 90 it would be closing again.
constexpr std::array<float, 5> kRetreatHeadingDegrees{0.0f, 45.0f, -45.0f, 90.0f, -90.0f};
// How far ahead each heading has to stay on walkable ground.
constexpr float kRetreatProbeMeters = 2.0f;
// How far off the navmesh an agent may stand and still be matched to it.
constexpr float kRetreatNavmeshMatchMeters = 1.0f;

KernelVec2 rotated(const KernelVec2& move, float degrees) {
    const float radians = degrees * 3.14159265358979f / 180.0f;
    const float c = std::cos(radians);
    const float s = std::sin(radians);
    return KernelVec2{move.x * c - move.y * s, move.x * s + move.y * c};
}

// Whether backing off along `move` keeps to walkable ground for the next
// kRetreatProbeMeters; unknown (no navmesh, or the agent off it) counts as
// clear, which is how R1 behaved before it could look.
bool retreat_heading_clear(
    const PatrolNavigation* navigation,
    const KernelVec3& position,
    const KernelVec2& move) {
    if (navigation == nullptr) {
        return true;
    }
    const float length = std::sqrt(move.x * move.x + move.y * move.y);
    if (length <= 1e-4f) {
        return true;
    }
    const KernelVec3 ahead{
        position.x + move.x / length * kRetreatProbeMeters,
        position.y,
        position.z + move.y / length * kRetreatProbeMeters,
    };
    return navigation->walkable_line(position, ahead, kRetreatNavmeshMatchMeters)
        .value_or(true);
}

// How long a turn_and_run may spend turning back before it gives the target
// up as out of sight: a legged giant at 45 degrees a second needs four
// seconds for the half turn.
constexpr std::uint32_t kRetreatTurnLimitTicks = 180u;

void end_retreat(const AgentRetreatTuning& retreat, AgentRuntimeState* agent) {
    agent->retreating = false;
    agent->retreat_turning = false;
    agent->retreat_turn_ticks = 0u;
    agent->retreat_ticks = 0u;
    agent->retreat_window_ticks = 0u;
    agent->retreat_cooldown_ticks = retreat.cooldown_ticks;
    // Hold where it ended: inside the hold band after a retreat that made its
    // distance, and too close to want to close after one that did not.
    agent->chase_holding = true;
}

// The end of the moving-away part of a retreat: a backpedal is over; a
// turn_and_run stops and turns back to face the target, which the caller does.
void finish_moving_away(const AgentRetreatTuning& retreat, AgentRuntimeState* agent) {
    if (retreat.style == AgentRetreatStyle::kTurnAndRun) {
        agent->retreat_turning = true;
        agent->retreat_turn_ticks = 0u;
        return;
    }
    end_retreat(retreat, agent);
}

// Backing off from a target that has come too close (chase.retreat,
// docs/AI_RANGED_RETREAT_PLAN.md). Called while pursuing, after chase_move:
// while moving away it replaces `move` with one away from the target. A
// backpedal keeps facing the target, which the caller does; a turn_and_run
// faces the way it goes, and once run_ticks are up turns back (the caller
// again). Never once a leap or charge is under way. A squad member backs off
// too, held to its squad's leash.
void update_retreat(
    const AgentRetreatTuning& retreat,
    float leash_meters,
    float step_meters,
    const PatrolNavigation* navigation,
    const KernelVec3& target_position,
    const KernelVec2& spacing_push,
    AgentRuntimeState* agent,
    KernelVec2* move) {
    if (retreat.trigger_distance_meters <= 0.0f) {
        return;
    }
    if (agent->leap_ticks_to_landing > 0u ||
        agent->charge_windup_ticks > 0u || agent->charge_ticks_left > 0u) {
        if (agent->retreating) end_retreat(retreat, agent);
        return;
    }
    const float distance =
        agent_steering::horizontal_distance(agent->position, target_position);
    if (!agent->retreating) {
        if (agent->retreat_cooldown_ticks > 0u ||
            distance >= retreat.trigger_distance_meters) {
            return;
        }
        agent->retreating = true;
        agent->retreat_turning = false;
        agent->retreat_turn_ticks = 0u;
        agent->retreat_ticks = 0u;
        agent->retreat_window_start = agent->position;
        agent->retreat_window_ticks = 0u;
        agent->retreat_heading = 0u;
    }
    if (agent->retreat_turning) {
        *move = KernelVec2{0.0f, 0.0f};
        return;
    }
    const bool run = retreat.style == AgentRetreatStyle::kTurnAndRun;
    bool done = (run ? agent->retreat_ticks >= retreat.run_ticks
                     : distance >= retreat.target_distance_meters ||
                           agent->retreat_ticks >= retreat.max_ticks) ||
        (leash_meters > 0.0f &&
         agent_steering::horizontal_distance(agent->position, agent->patrol.leash_anchor) >=
             leash_meters - kRetreatLeashMarginMeters);
    if (!done && agent->retreat_window_ticks >= kRetreatStallWindowTicks) {
        const float made_good = agent_steering::horizontal_distance(
            agent->position, agent->retreat_window_start);
        const float asked = step_meters * retreat.input_magnitude *
            static_cast<float>(agent->retreat_window_ticks);
        done = made_good < kRetreatStallFraction * asked;
        agent->retreat_window_start = agent->position;
        agent->retreat_window_ticks = 0u;
    }
    if (done) {
        finish_moving_away(retreat, agent);
        *move = KernelVec2{0.0f, 0.0f};
        return;
    }
    const KernelVec2 toward = agent_steering::horizontal_move_toward(
        agent->position, target_position, retreat.input_magnitude);
    const KernelVec2 away{-toward.x, -toward.y};
    // The heading it was on, if that is still clear; otherwise the first
    // clear one in order; none clear and it is cornered.
    std::size_t heading = kRetreatHeadingDegrees.size();
    if (agent->retreat_heading < kRetreatHeadingDegrees.size() &&
        retreat_heading_clear(
            navigation, agent->position,
            rotated(away, kRetreatHeadingDegrees[agent->retreat_heading]))) {
        heading = agent->retreat_heading;
    } else {
        for (std::size_t index = 0; index < kRetreatHeadingDegrees.size(); ++index) {
            if (retreat_heading_clear(
                    navigation, agent->position,
                    rotated(away, kRetreatHeadingDegrees[index]))) {
                heading = index;
                break;
            }
        }
    }
    if (heading == kRetreatHeadingDegrees.size()) {
        finish_moving_away(retreat, agent);
        *move = KernelVec2{0.0f, 0.0f};
        return;
    }
    agent->retreat_heading = static_cast<std::uint8_t>(heading);
    ++agent->retreat_ticks;
    ++agent->retreat_window_ticks;
    *move = rotated(away, kRetreatHeadingDegrees[heading]);
    // Others of its template too close (chase.spacing_meters) push it aside
    // as it goes, the way they do while it closes -- unless that would take it
    // somewhere the heading itself was not checked for.
    if (!is_zero_move(spacing_push)) {
        KernelVec2 pushed{
            move->x + spacing_push.x * retreat.input_magnitude,
            move->y + spacing_push.y * retreat.input_magnitude,
        };
        const float length = std::sqrt(pushed.x * pushed.x + pushed.y * pushed.y);
        if (length > retreat.input_magnitude) {
            pushed.x *= retreat.input_magnitude / length;
            pushed.y *= retreat.input_magnitude / length;
        }
        if (length > 1e-4f && retreat_heading_clear(navigation, agent->position, pushed)) {
            *move = pushed;
        }
    }
}

// The players in sight of `agent`, its target first (W5b, M2).
std::vector<std::uint32_t> players_in_sight(
    const PerceptionFrame& frame,
    std::uint32_t agent_net_id,
    std::uint32_t target_id) {
    std::vector<std::uint32_t> players;
    if (target_id != 0u) players.push_back(target_id);
    const KernelVisionStateView* vision = frame.vision_state(agent_net_id);
    if (vision == nullptr || vision->valid == 0u) return players;
    const std::uint32_t count =
        std::min<std::uint32_t>(vision->visible_hostile_count, KERNEL_MAX_VISIBLE_HOSTILES);
    for (std::uint32_t index = 0; index < count; ++index) {
        const std::uint32_t id = vision->visible_hostiles[index];
        const KernelServerEntityState* state = frame.actor_state(id);
        if (id == target_id || state == nullptr || state->valid == 0u ||
            state->actor_type != kActorTypePlayer || state->hp == 0u) {
            continue;
        }
        players.push_back(id);
    }
    return players;
}

// A cast has just begun (M2): who it shares its commits between, and how
// many it makes.
void start_cast(
    const PerceptionFrame& frame,
    const AgentWeaponSkill& skill,
    const KernelServerEntityState& self,
    const SentryPerceptionSnapshot& perception,
    AgentRuntimeState* agent) {
    agent->cast_instance_id = self.action.action_instance_id;
    agent->cast_skill = agent->weapon_skill;
    agent->cast_targets.clear();
    agent->cast_shots = 0;
    if (!skill.spread && skill.shots_max == 0u) return;
    agent->cast_targets = players_in_sight(
        frame, agent->net_id, perception.has_visible_target ? perception.target_id : 0u);
    if (skill.shots_max != 0u) {
        const auto players = static_cast<std::uint32_t>(
            std::max<std::size_t>(1u, agent->cast_targets.size()));
        agent->cast_shots =
            std::min(skill.shots_max, skill.shots_base + skill.shots_per_player * players);
    }
}

// A new, loaded shot of a shared skill: what takes one of its group's places.
// A reload, or input that only keeps an action going, takes none.
bool starts_shared_shot(
    const AgentWeaponSkill& weapon, const KernelServerEntityState& self) {
    if (weapon.when.shared_group.empty() ||
        self.action.phase != KernelActionPhase_None || self.is_reloading != 0u) {
        return false;
    }
    for (std::uint8_t slot = 0; slot < self.weapon_slot_count; ++slot) {
        if (self.weapon_ids[slot] == weapon.executor.weapon_id) {
            return self.ammo[slot] > 0u;
        }
    }
    return false;
}

// W5b: which weapon skills their when / once / shared allow this tick, one
// bit per weapon-skill index. An event arms its skill until it is fired.
std::uint32_t open_weapon_skills(
    KernelHandle* kernel,
    const PerceptionFrame& frame,
    const std::vector<AgentWeaponSkill>& skills,
    const KernelServerEntityState& self,
    const SharedSkillLedger* shared_skills,
    std::vector<KernelStatusEffectView>* statuses,
    AgentRuntimeState* agent) {
    const AgentSentryState state = agent->sentry.state;
    const bool spawned = !agent->weapons_seen_spawn;
    const bool entered = state != agent->weapons_last_state;
    agent->weapons_seen_spawn = true;
    agent->weapons_last_state = state;
    const bool damaged = frame.damage_to(agent->net_id) != nullptr;
    const auto has_status = [&](std::uint32_t status_id) {
        return agent_has_status(kernel, agent->net_id, status_id, statuses);
    };
    std::uint32_t open = 0;
    for (std::size_t index = 0; index < skills.size(); ++index) {
        const AgentSkillCondition& when = skills[index].when;
        const std::uint32_t bit = 1u << index;
        if (skills[index].held_only) continue;
        if (when.once && (agent->weapon_skills_used_once & bit) != 0u) continue;
        if (when.has_event()) {
            if (when.fired(spawned, entered, state, damaged)) {
                agent->weapon_skills_armed |= bit;
            }
            if ((agent->weapon_skills_armed & bit) == 0u) continue;
        }
        if (!when.holds(state, self.hp, agent->max_hp, has_status)) continue;
        if (shared_skills != nullptr &&
            !shared_skills->available(when.shared_group, when.shared_max_active)) {
            continue;
        }
        open |= bit;
    }
    return open;
}

// ai.locomotion.approach (playtest 2026-12-18 item 21).

std::uint32_t mix32(std::uint32_t x) {
    x ^= x >> 16u;
    x *= 0x7feb352du;
    x ^= x >> 15u;
    x *= 0x846ca68bu;
    x ^= x >> 16u;
    return x;
}

// The agent's approach stream: seeded off its net id, apart from the skill
// stream so a template that gains an approach draws its skills as before.
std::uint32_t next_approach_random(AgentRuntimeState* agent) {
    std::uint32_t x = agent->approach_random != 0u
        ? agent->approach_random
        : mix32(agent->net_id ^ 0x5bd1e995u) | 1u;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    agent->approach_random = x != 0u ? x : 1u;
    return agent->approach_random;
}

// [0, 1).
float approach_unit(AgentRuntimeState* agent) {
    return static_cast<float>(next_approach_random(agent) >> 8u) * (1.0f / 16777216.0f);
}

float approach_between(float min, float max, AgentRuntimeState* agent) {
    return max <= min ? min : min + (max - min) * approach_unit(agent);
}

std::uint32_t approach_ticks(
    std::uint32_t min, std::uint32_t max, AgentRuntimeState* agent) {
    if (max <= min) return min;
    return min + next_approach_random(agent) % (max - min + 1u);
}

bool approach_on(const AgentApproachTuning& approach) {
    return approach.weight_direct + approach.weight_sidestep + approach.weight_flank > 0u;
}

// A new approach -- back on its route, idle or seeking -- starts afresh.
bool between_approaches(AgentSentryState state) {
    return state == AgentSentryState::kIdle || state == AgentSentryState::kReturn ||
        state == AgentSentryState::kSeek;
}

// Unit horizontal vector from `from` to `to`, or false when they coincide.
bool horizontal_unit(const KernelVec3& from, const KernelVec3& to, KernelVec3* out) {
    const float dx = to.x - from.x;
    const float dz = to.z - from.z;
    const float length = std::hypot(dx, dz);
    if (length < 0.0001f) return false;
    *out = KernelVec3{dx / length, 0.0f, dz / length};
    return true;
}

KernelVec3 rotated_horizontal(const KernelVec3& v, float degrees) {
    const KernelVec2 r = rotated(KernelVec2{v.x, v.z}, degrees);
    return KernelVec3{r.x, 0.0f, r.y};
}

// A sidestep's leap: up to now an attack leap was the only kind, and its
// airtime is the same arc's.
std::uint32_t sidestep_airtime_ticks(
    const AgentSidestepTuning& sidestep,
    float travel,
    float rise,
    float gravity_y,
    float fixed_delta_seconds) {
    AgentLeapTuning arc;
    arc.apex_meters = sidestep.apex_meters;
    return leap_airtime_ticks(arc, travel, rise, gravity_y, fixed_delta_seconds);
}

// One tick of the sidestep's watch. True when it leapt this tick.
bool step_sidestep(
    KernelHandle* kernel,
    const AgentChaserConfig& config,
    const PerceptionFrame& frame,
    const KernelServerEntityState& self,
    const KernelVec3& target_feet,
    const PatrolNavigation* navigation,
    AgentRuntimeState* agent) {
    const AgentApproachTuning& approach = config.chase.approach;
    const AgentSidestepTuning& sidestep = approach.sidestep;
    const bool free = agent->approach_style ==
            static_cast<std::uint8_t>(AgentApproachStyle::kSidestep) &&
        agent->sidesteps_this_approach < sidestep.max_per_approach &&
        agent->sidestep_cooldown_ticks == 0u && !agent->retreating &&
        agent->leap_ticks_to_landing == 0u && agent->leap_runup_ticks == 0u &&
        agent->charge_windup_ticks == 0u && agent->charge_ticks_left == 0u &&
        (self.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) != 0u &&
        (self.visual_flags & (KERNEL_VISUAL_FLAG_KNOCKED_BACK |
                              KERNEL_VISUAL_FLAG_STAGGERED)) == 0u &&
        agent_steering::horizontal_distance(agent->position, target_feet) >
            approach.direct_within_meters;
    if (!free) {
        agent->sidestep_aimed_ticks = 0u;
        return false;
    }
    const PlayerThreat* aimer = nullptr;
    for (const PlayerThreat& threat : frame.player_threats()) {
        if (threat.ticks_since_firing <= sidestep.firing_grace_ticks &&
            sidestep_aimed_at(sidestep, threat, agent->position)) {
            aimer = &threat;
            break;
        }
    }
    if (aimer == nullptr) {
        agent->sidestep_aimed_ticks = 0u;
        return false;
    }
    if (++agent->sidestep_aimed_ticks < sidestep.reaction_ticks) {
        return false;
    }
    agent->sidestep_aimed_ticks = 0u;
    const std::uint32_t cooldown =
        approach_ticks(sidestep.cooldown_ticks, sidestep.cooldown_max_ticks, agent);
    if (approach_unit(agent) >= sidestep.chance) {
        // Let this one go: the next look waits out the cooldown too, or a
        // chance would only delay a leap that is as good as certain.
        agent->sidestep_cooldown_ticks = cooldown;
        return false;
    }
    // Across the line of fire, either way, the drawn side first.
    KernelVec3 incoming{};
    if (!horizontal_unit(aimer->position, agent->position, &incoming)) {
        agent->sidestep_cooldown_ticks = sidestep.reaction_ticks;
        return false;
    }
    const float first_side = (next_approach_random(agent) & 1u) != 0u ? 1.0f : -1.0f;
    const float distance = approach_between(
        sidestep.distance_min_meters, sidestep.distance_max_meters, agent);
    std::optional<KernelVec3> landing;
    for (const float side : {first_side, -first_side}) {
        const KernelVec3 lateral{-incoming.z * side, 0.0f, incoming.x * side};
        landing = sidestep_landing(
            agent->position, lateral, distance, navigation, frame.actors(), agent->net_id);
        if (landing.has_value()) break;
    }
    if (!landing.has_value()) {
        // Nowhere to go: walk on, and look again shortly.
        agent->sidestep_cooldown_ticks = sidestep.reaction_ticks;
        return false;
    }
    KernelVec3 destination = *landing;
    const std::uint32_t airtime = sidestep_airtime_ticks(
        sidestep,
        agent_steering::horizontal_distance(agent->position, destination),
        destination.y - agent->position.y,
        config.gravity_y,
        Kernel_GetFixedDeltaSeconds(kernel));
    if (!Kernel_ServerEnqueueEntityLeap(
            kernel, KernelCommandSource_AI, agent->net_id, &destination, airtime, 0u,
            0.0f)) {
        agent->sidestep_cooldown_ticks = sidestep.reaction_ticks;
        return false;
    }
    ++agent->sidesteps_this_approach;
    agent->sidestep_cooldown_ticks = airtime + cooldown;
    agent->leap_ticks_to_landing = airtime;
    agent->leap_awaiting_arm = true;
    agent->leap_up_a_ledge = false;
    agent->leap_destination = destination;
    agent->leap_is_sidestep = true;
    return true;
}

// One tick of an orbit (agent_orbit.h).
KernelVec2 orbit_move(
    const AgentOrbitTuning& orbit,
    const PatrolNavigation* navigation,
    const KernelServerEntityState& target,
    float move_speed,
    float input_magnitude,
    float delta_seconds,
    AgentRuntimeState* agent) {
    OrbitInput input;
    input.position = agent->position;
    input.target = target.net_id;
    input.target_feet = target.position;
    input.target_velocity = target.velocity;
    input.target_grounded = (target.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) != 0u;
    input.move_speed_meters_per_second = move_speed * input_magnitude;
    input.delta_seconds = delta_seconds;
    input.random = next_approach_random(agent);
    const KernelVec2 move = step_orbit(orbit, navigation, input, &agent->orbit);
    return KernelVec2{move.x * input_magnitude, move.y * input_magnitude};
}

// Whether an orbit is broken off to use a skill that is ready and does not
// reach from there. For so long at a time: one it could not use by then waits
// out its cooldown again.
bool orbit_closes_in(
    const AgentOrbitTuning& orbit,
    const std::vector<AgentWeaponSkill>& skills,
    std::uint32_t open,
    AgentRuntimeState* agent) {
    std::uint32_t ready = 0;
    for (std::size_t index = 0; index < skills.size(); ++index) {
        if (((open >> index) & 1u) != 0u && agent->skill_cooldown_ticks[index] == 0u &&
            skills[index].range_max_meters > 0.0f &&
            skills[index].range_max_meters < orbit.distance_meters) {
            ready |= 1u << index;
        }
    }
    if (ready == 0u) {
        agent->orbit.closing_in_ticks = 0;
        return false;
    }
    if (++agent->orbit.closing_in_ticks <= orbit.close_in_ticks) return true;
    agent->orbit.closing_in_ticks = 0;
    for (std::size_t index = 0; index < skills.size(); ++index) {
        if (((ready >> index) & 1u) == 0u) continue;
        agent->skill_cooldown_ticks[index] =
            draw_ticks(skills[index].cooldown_ticks, skills[index].cooldown_max_ticks, agent);
    }
    return false;
}

// How long a flank may take before it gives up and goes straight in, how
// often its way is checked, and how far the target may move before it is
// checked at once. How far off its target a flanker may turn its face: its
// eyes are a 90-degree cone, so past 45 it would lose what it flanks.
constexpr std::uint32_t kFlankMaxTicks = 300u;
constexpr std::uint32_t kFlankRecheckTicks = 15u;
constexpr float kFlankTargetMovedMeters = 2.0f;
constexpr float kFlankMaxFaceOffDegrees = 35.0f;

// Both legs walkable: to the flank point, and from it to the target.
bool flank_way_clear(
    const PatrolNavigation& navigation,
    const KernelVec3& from,
    const KernelVec3& target_feet,
    const KernelVec3& point) {
    KernelVec3 ground{};
    return navigation.snap(point, 1.0f, &ground) &&
        navigation.walkable_line(from, ground, 1.0f).value_or(false) &&
        navigation.walkable_line(ground, target_feet, 1.0f).value_or(false);
}

// One tick of a flank: true when it set the move (and where to face).
bool step_flank(
    const AgentApproachTuning& approach,
    AgentChaseReach reach,
    const PatrolNavigation* navigation,
    const KernelVec3& target_feet,
    float input_magnitude,
    AgentRuntimeState* agent,
    KernelVec2* move,
    KernelVec3* face_point) {
    const AgentFlankTuning& flank = approach.flank;
    if (agent->approach_style != static_cast<std::uint8_t>(AgentApproachStyle::kFlank) ||
        agent->flank_phase == 2u || agent->retreating ||
        agent->leap_ticks_to_landing > 0u || agent->leap_runup_ticks > 0u ||
        agent->charge_windup_ticks > 0u || agent->charge_ticks_left > 0u) {
        return false;
    }
    const auto give_up = [&]() {
        agent->flank_phase = 2u;
        return false;
    };
    KernelVec3 away{};
    // A way round the navmesh found for a target it cannot walk straight to
    // is the detour already; a flank on top of it would leave the route.
    if (reach == AgentChaseReach::kRoute || reach == AgentChaseReach::kUnreachable ||
        agent_steering::horizontal_distance(agent->position, target_feet) <=
            std::max(approach.direct_within_meters, flank.radius_meters) ||
        !horizontal_unit(target_feet, agent->position, &away)) {
        return give_up();
    }
    if (agent->flank_phase == 0u) {
        agent->flank_phase = 1u;
        agent->flank_bearing = rotated_horizontal(
            away, static_cast<float>(agent->flank_side) * agent->flank_angle_degrees);
        agent->flank_ticks_left = kFlankMaxTicks;
        agent->flank_recheck_ticks = 0u;
    }
    if (agent->flank_ticks_left == 0u || --agent->flank_ticks_left == 0u) {
        return give_up();
    }
    if (agent->flank_recheck_ticks > 0u) --agent->flank_recheck_ticks;
    const auto point_for = [&](const KernelVec3& bearing) {
        return KernelVec3{
            target_feet.x + bearing.x * flank.radius_meters, target_feet.y,
            target_feet.z + bearing.z * flank.radius_meters};
    };
    if (navigation != nullptr && navigation->valid() &&
        (agent->flank_recheck_ticks == 0u ||
         agent_steering::horizontal_distance(agent->flank_checked_target, target_feet) >
             kFlankTargetMovedMeters)) {
        agent->flank_recheck_ticks = kFlankRecheckTicks;
        agent->flank_checked_target = target_feet;
        if (!flank_way_clear(
                *navigation, agent->position, target_feet, point_for(agent->flank_bearing))) {
            // The other way round: the bearing mirrored across the line in.
            const KernelVec3& b = agent->flank_bearing;
            const float along = b.x * away.x + b.z * away.z;
            const KernelVec3 mirrored{
                2.0f * along * away.x - b.x, 0.0f, 2.0f * along * away.z - b.z};
            if (!flank_way_clear(*navigation, agent->position, target_feet, point_for(mirrored))) {
                return give_up();
            }
            agent->flank_bearing = mirrored;
            agent->flank_side = static_cast<std::int8_t>(-agent->flank_side);
        }
    }
    const KernelVec3 point = point_for(agent->flank_bearing);
    if (agent_steering::horizontal_distance(agent->position, point) <= flank.arrive_meters) {
        return give_up();
    }
    *move = agent_steering::horizontal_move_toward(agent->position, point, input_magnitude);
    // Facing as near the way it walks as keeps the target in its eyes.
    KernelVec3 to_target{};
    (void)horizontal_unit(agent->position, target_feet, &to_target);
    const float cross = to_target.x * move->y - to_target.z * move->x;
    const float dot = to_target.x * move->x + to_target.z * move->y;
    float off = std::atan2(cross, dot) * 180.0f / 3.14159265358979f;
    off = std::clamp(off, -kFlankMaxFaceOffDegrees, kFlankMaxFaceOffDegrees);
    const KernelVec3 face = rotated_horizontal(to_target, off);
    *face_point = KernelVec3{
        agent->position.x + face.x * 5.0f, target_feet.y, agent->position.z + face.z * 5.0f};
    return true;
}

}  // namespace

AgentApproachStyle draw_approach_style(
    const AgentApproachTuning& approach, AgentRuntimeState* agent) {
    const std::uint32_t total =
        approach.weight_direct + approach.weight_sidestep + approach.weight_flank;
    if (total == 0u) return AgentApproachStyle::kDirect;
    const std::uint32_t pick = next_approach_random(agent) % total;
    if (pick < approach.weight_direct) return AgentApproachStyle::kDirect;
    if (pick < approach.weight_direct + approach.weight_sidestep) {
        return AgentApproachStyle::kSidestep;
    }
    return AgentApproachStyle::kFlank;
}

bool sidestep_aimed_at(
    const AgentSidestepTuning& sidestep,
    const PlayerThreat& threat,
    const KernelVec3& agent_feet) {
    // Where a shot leaves, and the middle of a gingerbread-sized body.
    constexpr float kEyeHeightMeters = 1.5f;
    constexpr float kBodyHeightMeters = 0.9f;
    const float tx = agent_feet.x - threat.position.x;
    const float ty = (agent_feet.y + kBodyHeightMeters) -
        (threat.position.y + kEyeHeightMeters);
    const float tz = agent_feet.z - threat.position.z;
    const float distance = std::sqrt(tx * tx + ty * ty + tz * tz);
    const KernelVec3& aim = threat.aim_direction;
    const float aim_length = std::sqrt(aim.x * aim.x + aim.y * aim.y + aim.z * aim.z);
    if (distance < 0.01f || distance > sidestep.within_meters || aim_length < 0.0001f) {
        return false;
    }
    const float cosine = (aim.x * tx + aim.y * ty + aim.z * tz) / (aim_length * distance);
    if (cosine <= 0.0f) return false;
    constexpr float kDegrees = 180.0f / 3.14159265358979f;
    const float angle = std::acos(std::min(1.0f, cosine)) * kDegrees;
    const float limit = std::clamp(
        std::atan2(sidestep.aim_miss_meters, distance) * kDegrees,
        sidestep.aim_min_degrees, sidestep.aim_max_degrees);
    return angle <= limit;
}

std::optional<KernelVec3> sidestep_landing(
    const KernelVec3& from,
    const KernelVec3& lateral,
    float distance,
    const PatrolNavigation* navigation,
    const ActorStateView& actors,
    std::uint32_t self_net_id) {
    // Level with where it stands; as much ground again beyond the landing, at
    // the same height, or it is a ledge's edge; and nobody this near it.
    constexpr float kLevelMeters = 0.6f;
    constexpr float kEdgeMeters = 1.0f;
    constexpr float kClearMeters = 1.2f;
    KernelVec3 ground{
        from.x + lateral.x * distance, from.y, from.z + lateral.z * distance};
    if (navigation != nullptr && navigation->valid()) {
        KernelVec3 snapped{};
        if (!navigation->snap(ground, 0.5f, &snapped) ||
            std::fabs(snapped.y - from.y) > kLevelMeters ||
            !navigation->walkable_line(from, snapped, 0.5f).value_or(false)) {
            return std::nullopt;
        }
        const KernelVec3 beyond{
            snapped.x + lateral.x * kEdgeMeters, snapped.y,
            snapped.z + lateral.z * kEdgeMeters};
        KernelVec3 beyond_ground{};
        if (!navigation->snap(beyond, 0.5f, &beyond_ground) ||
            std::fabs(beyond_ground.y - snapped.y) > kLevelMeters ||
            !navigation->walkable_line(snapped, beyond, 0.5f).value_or(false)) {
            return std::nullopt;
        }
        ground = snapped;
    }
    for (std::uint32_t index = 0; index < actors.count; ++index) {
        const KernelServerEntityState& other = actors.states[index];
        if (other.valid == 0u || other.net_id == self_net_id ||
            other.entity_type != KernelEntityType_Actor) {
            continue;
        }
        if (std::fabs(other.position.y - ground.y) < 2.0f &&
            agent_steering::horizontal_distance(other.position, ground) < kClearMeters) {
            return std::nullopt;
        }
    }
    return ground;
}

bool agent_has_status(
    KernelHandle* kernel,
    std::uint32_t net_id,
    std::uint32_t status_id,
    std::vector<KernelStatusEffectView>* scratch) {
    const std::uint32_t count = Kernel_QueryStatusEffects(kernel, net_id, nullptr, 0u);
    scratch->assign(count, KernelStatusEffectView{});
    for (KernelStatusEffectView& view : *scratch) {
        view.struct_size = sizeof(KernelStatusEffectView);
    }
    (void)Kernel_QueryStatusEffects(kernel, net_id, scratch->data(), count);
    return std::any_of(scratch->begin(), scratch->end(),
                       [&](const KernelStatusEffectView& view) {
                           return view.status_effect_id == status_id;
                       });
}

AgentChaserController::AgentChaserController(AgentChaserConfig config)
    : config_(std::move(config)) {
    if (config_.weapon_skills.empty()) {
        AgentWeaponSkill weapon;
        weapon.executor.weapon_id = config_.sentry.weapon_id;
        weapon.executor.ballistic_aim = config_.sentry.ballistic_aim;
        weapon.executor.charge_ticks = config_.sentry.charge_ticks;
        weapon.range_max_meters = config_.chase.attack_range_meters;
        config_.weapon_skills.push_back(weapon);
    }
    for (std::size_t index = 0; index < config_.weapon_skills.size(); ++index) {
        if (config_.weapon_skills[index].executor.weapon_id ==
            config_.chase.leap.on_landing_weapon_id) {
            leap_weapon_skill_ = static_cast<std::uint8_t>(index);
            break;
        }
    }
}

void AgentChaserController::tick(
    KernelHandle* kernel,
    const PerceptionFrame& frame,
    const AgentBatch& agents,
    float delta_seconds,
    const PatrolNavigation* navigation,
    SharedSkillLedger* shared_skills) const {
    if (kernel == nullptr) {
        return;
    }
    std::vector<KernelStatusEffectView> statuses;

    const AgentSentryConfig& sentry_config = config_.sentry;
    const std::vector<ChaseSpacing> spacing =
        plan_chase_spacing(config_.chase, frame, agents);

    for (std::size_t agent_index = 0; agent_index < agents.size(); ++agent_index) {
        AgentRuntimeState& agent = *agents[agent_index];
        for (std::uint32_t& cooldown : agent.skill_cooldown_ticks) {
            if (cooldown > 0u) --cooldown;
        }
        // Its approach, drawn once and kept (item 21).
        // Not of a rider's making: the mount does the walking (`riding`).
        static const AgentApproachTuning kSeatedApproach{};
        const AgentApproachTuning& approach =
            agent.riding ? kSeatedApproach : config_.chase.approach;
        if (approach_on(approach) && agent.approach_style == 0u) {
            const AgentApproachStyle style = draw_approach_style(approach, &agent);
            agent.approach_style = static_cast<std::uint8_t>(style);
            if (style == AgentApproachStyle::kFlank) {
                agent.flank_side = (next_approach_random(&agent) & 1u) != 0u ? 1 : -1;
                agent.flank_angle_degrees = approach_between(
                    approach.flank.angle_min_degrees, approach.flank.angle_max_degrees,
                    &agent);
            }
        }
        if (agent.sidestep_cooldown_ticks > 0u) --agent.sidestep_cooldown_ticks;
        if (between_approaches(agent.sentry.state)) {
            agent.sidesteps_this_approach = 0u;
            agent.flank_phase = 0u;
        }
        // A boss's phase may move where it stops and when it backs off (K5).
        AgentChaseTuning tuned_chase;
        const bool chase_tuned = agent.chase_stop_override_meters > 0.0f ||
            agent.chase_resume_override_meters > 0.0f ||
            agent.retreat_trigger_override_meters > 0.0f || agent.riding;
        if (chase_tuned) {
            tuned_chase = config_.chase;
            if (agent.chase_stop_override_meters > 0.0f) {
                tuned_chase.stop_distance_meters = agent.chase_stop_override_meters;
            }
            if (agent.chase_resume_override_meters > 0.0f) {
                tuned_chase.resume_distance_meters = agent.chase_resume_override_meters;
            }
            if (agent.retreat_trigger_override_meters > 0.0f) {
                tuned_chase.retreat.trigger_distance_meters =
                    agent.retreat_trigger_override_meters;
            }
            // In the saddle it neither backs off nor turns to run.
            if (agent.riding) tuned_chase.retreat = AgentRetreatTuning{};
        }
        const AgentChaseTuning& chase = chase_tuned ? tuned_chase : config_.chase;
        if (agent.retreat_cooldown_ticks > 0u) {
            --agent.retreat_cooldown_ticks;
        }
        // Set where a pursuit with its target in sight runs the retreat; a
        // retreat that went a tick without one -- the target lost, the pursuit
        // over -- ends.
        bool retreat_ran = false;
        if (agent.weapon_skill >= config_.weapon_skills.size()) {
            agent.weapon_skill = 0;
        }
        SentryPerceptionSnapshot perception =
            AiPerceptionAdapter::build_sentry_snapshot(
                kernel, frame, agent.net_id);
        if (!perception.has_self_state) {
            continue;
        }
        const AgentBehavior& behavior = agent_behavior_for(agent);
        if (agent.riding) {
            AiPerceptionAdapter::see_through(kernel, frame, agent.mount_net_id, &perception);
        }
        if (agent.rider_net_id != 0u) {
            AiPerceptionAdapter::focus_on_target(
                kernel, frame, agent.net_id, agent.rider_target, &perception);
        } else if (const std::uint32_t locked = behavior.locked_target(agent)) {
            AiPerceptionAdapter::focus_on_target(
                kernel, frame, agent.net_id, locked, &perception);
        }
        behavior.after_perception(agent, perception.has_visible_target);
        const KernelServerEntityState& entity_state = perception.self_state;
        const std::uint32_t open = open_weapon_skills(
            kernel, frame, config_.weapon_skills, entity_state, shared_skills,
            &statuses, &agent);
        // The weapon in hand went off (D14): its cooldown runs from here, and
        // the next shot is drawn afresh.
        if (entity_state.action.action_instance_id != 0u &&
            entity_state.action.action_instance_id != agent.seen_action_instance_id) {
            agent.seen_action_instance_id = entity_state.action.action_instance_id;
            if (entity_state.is_reloading == 0u &&
                entity_state.action.phase != KernelActionPhase_None) {
                const AgentWeaponSkill& fired = config_.weapon_skills[agent.weapon_skill];
                agent.skill_cooldown_ticks[agent.weapon_skill] =
                    draw_ticks(fired.cooldown_ticks, fired.cooldown_max_ticks, &agent);
                agent.choose_weapon = true;
                const std::uint32_t bit = 1u << agent.weapon_skill;
                agent.weapon_skills_armed &= ~bit;
                start_cast(frame, fired, entity_state, perception, &agent);
                agent.rooted_instance_id =
                    fired.rooted ? entity_state.action.action_instance_id : 0u;
                agent.rooted_turn_ticks_left = fired.turn_ticks;
                if (fired.when.once) agent.weapon_skills_used_once |= bit;
            }
        }

        // A rooted swing under way: no step until it is over, and no turn
        // either once its direction is locked.
        agent.rooted_now = agent.rooted_instance_id != 0u &&
            entity_state.action.action_instance_id == agent.rooted_instance_id &&
            entity_state.action.phase != KernelActionPhase_None;
        // Or its rider's swing, which it stands still for as well.
        const bool for_rider = !agent.rooted_now && agent.rider_rooted;
        const bool rooted = agent.rooted_now || for_rider;
        const bool turn_locked = for_rider ? agent.rider_turn_locked
                                           : rooted && agent.rooted_turn_ticks_left == 0u;
        if (agent.rooted_now && !turn_locked) --agent.rooted_turn_ticks_left;

        // M2: a cast under way aims each commit at the next player it shares
        // them with, while that player is in sight, and lets go once it has
        // made its shots. Only the aim moves: the pursuit keeps its target.
        SentryPerceptionSnapshot aim_perception = perception;
        bool release_cast = false;
        if (agent.cast_instance_id != 0u &&
            entity_state.action.action_instance_id == agent.cast_instance_id &&
            (entity_state.action.phase == KernelActionPhase_Windup ||
             entity_state.action.phase == KernelActionPhase_Active) &&
            agent.cast_skill < config_.weapon_skills.size()) {
            const AgentWeaponSkill& casting = config_.weapon_skills[agent.cast_skill];
            const std::uint32_t done = entity_state.action.commit_count;
            if (agent.cast_shots != 0u && done >= agent.cast_shots) {
                release_cast = true;
            } else if (casting.spread && agent.cast_targets.size() > 1u) {
                SentryPerceptionSnapshot next = perception;
                AiPerceptionAdapter::focus_on_target(
                    kernel, frame, agent.net_id,
                    agent.cast_targets[done % agent.cast_targets.size()], &next);
                if (next.has_visible_target) aim_perception = next;
            }
        }

        agent.position = entity_state.position;
        agent.hp = entity_state.hp;
        agent.velocity = agent_steering::zero_vec3();
        agent.animation_state = sentry_config.animation_idle;
        agent.sentry.self_id = agent.net_id;
        // A leap counts down to its landing. The kernel arms it on the tick
        // after it is asked, so from then on the flag says it is in the air;
        // without the flag it was refused or something ended it, and there is
        // no landing left to time a swing against.
        if (agent.leap_ticks_to_landing > 0u) {
            --agent.leap_ticks_to_landing;
            if ((entity_state.visual_flags & KERNEL_VISUAL_FLAG_LEAPING) == 0u) {
                agent.leap_ticks_to_landing = 0u;
            }
        }
        read_leap_arming(
            config_, delta_seconds,
            (entity_state.visual_flags & KERNEL_VISUAL_FLAG_LEAPING) != 0u, &agent);
        if (agent.leap_ticks_to_landing == 0u) {
            agent.leap_is_sidestep = false;
        }
        if (agent.leap_cooldown_ticks > 0u) {
            --agent.leap_cooldown_ticks;
        }
        // A charge counts down the same way: armed the tick after it is
        // asked, and over -- a hit, a wall, a stagger -- once the flag is gone.
        if (agent.charge_ticks_left > 0u) {
            --agent.charge_ticks_left;
            if ((entity_state.visual_flags & KERNEL_VISUAL_FLAG_CHARGING) == 0u) {
                agent.charge_ticks_left = 0u;
            }
        }
        if (agent.charge_cooldown_ticks > 0u) {
            --agent.charge_cooldown_ticks;
        }

        AgentBehaviorStep step{config_, perception, entity_state};
        step.desired_rotation = entity_state.rotation;
        KernelQuat& desired_rotation = step.desired_rotation;
        bool& should_update_rotation = step.should_update_rotation;
        KernelVec2& move = step.move;
        bool submitted_input = false;
        // An orbit runs with its body along the way it goes, not at its target.
        const auto face_the_way = [&](const KernelVec2& way) {
            if (is_zero_move(way)) return;
            should_update_rotation =
                agent_steering::facing_rotation_from_vision_toward(
                    agent.position,
                    KernelVec3{agent.position.x + way.x, agent.position.y,
                               agent.position.z + way.y},
                    perception.vision_forward, entity_state.rotation,
                    &desired_rotation) ||
                should_update_rotation;
        };
        // Whether it asks to sprint this tick (docs/SLIP_SPRINT_STAMINA_PLAN.md
        // §5): closing on a far target, or running off in a turn_and_run. The
        // kernel's stamina decides whether it gets one.
        bool sprint = false;
        // The gait it moved at last tick, which the steering below plans its
        // strides and leads with: the sprint's while it is flagged sprinting.
        const float gait_speed =
            (entity_state.visual_flags & KERNEL_VISUAL_FLAG_SPRINTING) != 0u &&
                    sentry_config.sprint_speed_meters_per_second > 0.0f
                ? sentry_config.sprint_speed_meters_per_second
                : sentry_config.move_speed_meters_per_second;

        const bool has_visible_target = perception.has_visible_target;
        // The seen target's velocity, for keeping pace while holding.
        KernelVec3 seen_velocity = agent_steering::zero_vec3();

        if (has_visible_target) {
            if (agent.sentry.target != perception.target_id) {
                agent.sentry.ballistic_retry_ticks = 0;
            }
            agent.sentry.target = perception.target_id;
            agent.sentry.lost_target_ticks = 0;
            // Feet, not the aim point: Search walks to it.
            const KernelServerEntityState* seen =
                frame.actor_state(perception.target_id);
            agent.sentry.attention_point =
                seen != nullptr ? seen->position : perception.target_position;
            agent.sentry.has_attention_point = true;
            if (seen != nullptr) {
                seen_velocity = seen->velocity;
            }
        } else {
            ++agent.sentry.lost_target_ticks;
            // The hold is about a target in sight; Search walks to where it
            // was last seen instead.
            agent.chase_holding = false;
        }

        // A hit (AI plan D8), before the states run. Idle or searching, it
        // alerts -- the short alert -- with its attention on where the hit came
        // from; already alert or pursuing something it cannot see, its
        // attention moves there (a Search then heads for it); something it can
        // see keeps its attention. Returning on a leash it only turns its head:
        // a leash it could be shot back out of would never bring it home.
        bool face_damage_source = false;
        if (perception.damaged) {
            const AgentSentryState state = agent.sentry.state;
            if (state == AgentSentryState::kIdle || state == AgentSentryState::kSearch ||
                state == AgentSentryState::kSeek) {
                if (state != AgentSentryState::kSearch) {
                    agent.patrol.leash_anchor = agent.position;
                }
                agent_steering::transition_to(&agent, AgentSentryState::kAlert);
                agent.sentry.alerted_by_damage = true;
            }
            if (agent.sentry.state == AgentSentryState::kReturn) {
                face_damage_source = true;
            } else if (!has_visible_target) {
                agent.sentry.attention_point = perception.damage_source;
                agent.sentry.has_attention_point = true;
            }
        }

        // Breaking off is a decision about the squad, not about the target, so
        // it is made before the pursuit states get to look at what they can
        // see. Without it the leash could only be enforced on a tick where
        // vision happened to break.
        // Not a rider's to decide: it goes where its mount does.
        if (!agent.riding &&
            leash_exceeded(
                has_visible_target ? behavior.leash_in_sight_meters(config_)
                                   : behavior.leash_meters(config_),
                agent) &&
            is_engaged(agent.sentry.state)) {
            agent.sentry.target = 0;
            agent.sentry.has_attention_point = false;
            agent.chase_holding = false;
            agent_steering::transition_to(&agent, AgentSentryState::kReturn);
        }

        // Ordered ahead of kIdle so that an agent which arrives back on its
        // route resumes walking it on the same tick, the way kIdle -> kAlert
        // already reaches the alert branch in the tick it transitions.
        if (agent.sentry.state == AgentSentryState::kReturn) {
            behavior.on_return(agent, step);
            // A squad member walks back by its own path (update_squad_returns).
            // Anyone else heads straight for where it broke off, which off a
            // canopy road is straight off the edge: round, when the navmesh
            // has a way. With none it keeps the straight line it always had.
            if (agent.sentry.state == AgentSentryState::kReturn &&
                !agent.patrol.has_slot && !config_.hovers && !is_zero_move(step.move) &&
                update_chase_route(navigation, 0u, agent.patrol.leash_anchor, &agent) ==
                    AgentChaseReach::kRoute) {
                (void)chase_route_move(chase.input_magnitude, &agent, &step.move);
            }
        }

        if (agent.sentry.state == AgentSentryState::kIdle) {
            if (has_visible_target) {
                // Recorded before the chase starts, so the leash measures the
                // pursuit rather than the ground the squad has since covered.
                agent.patrol.leash_anchor = agent.position;
                agent.sentry.alerted_by_damage = false;
                agent_steering::transition_to(&agent, AgentSentryState::kAlert);
            } else {
                behavior.on_idle(agent, step);
            }
        }

        // A hunter walking to its target's last broad-phase position, corner by
        // corner of the path the manager found. Seeing anything hostile
        // alerts it the way Idle would, on this same tick.
        if (agent.sentry.state == AgentSentryState::kSeek) {
            if (has_visible_target) {
                agent.patrol.leash_anchor = agent.position;
                agent.sentry.alerted_by_damage = false;
                agent_steering::transition_to(&agent, AgentSentryState::kAlert);
            } else {
                while (agent.seek_next < agent.seek_path.size() &&
                       agent_steering::horizontal_distance(
                           agent.position, agent.seek_path[agent.seek_next]) <=
                           kSearchArrivalMeters) {
                    ++agent.seek_next;
                }
                if (agent.seek_next < agent.seek_path.size()) {
                    const KernelVec3& corner = agent.seek_path[agent.seek_next];
                    move = agent_steering::horizontal_move_toward(
                        agent.position, corner, chase.input_magnitude);
                    should_update_rotation =
                        agent_steering::facing_rotation_from_vision_toward(
                            agent.position,
                            corner,
                            perception.vision_forward,
                            entity_state.rotation,
                            &desired_rotation) ||
                        should_update_rotation;
                } else {
                    // There, or nothing to go to: look around until the next
                    // broad-phase read moves it on.
                    should_update_rotation = agent_steering::update_patrol_facing(
                        sentry_config.patrol_rotation_interval_ticks,
                        sentry_config.patrol_rotation_min_degrees,
                        sentry_config.patrol_rotation_max_degrees,
                        &agent,
                        entity_state.rotation,
                        &desired_rotation);
                }
            }
        }

        if (agent.sentry.state == AgentSentryState::kAlert) {
            if (has_visible_target) {
                should_update_rotation =
                    agent_steering::facing_rotation_from_vision_toward(
                        agent.position,
                        perception.target_position,
                        perception.vision_forward,
                        entity_state.rotation,
                        &desired_rotation) ||
                    should_update_rotation;
                move = chase_move(
                    chase, &agent, perception.target_position,
                    seen_velocity, gait_speed,
                    spacing[agent_index]);
                // The alert walks too, for up to alert_ticks: the same check
                // the pursuit makes, or a squad member on a canopy road walks
                // off it at whoever it saw below.
                AgentChaseReach alert_reach = AgentChaseReach::kUnknown;
                if (const KernelServerEntityState* seen =
                        config_.hovers ? nullptr : frame.actor_state(agent.sentry.target);
                    seen != nullptr &&
                    (alert_reach = update_chase_route(
                         navigation, agent.sentry.target, seen->position, &agent)) !=
                        AgentChaseReach::kStraight) {
                    (void)chase_route_move(chase.input_magnitude, &agent, &move);
                }
                if (const KernelServerEntityState* seen =
                        chase.orbit.enabled ? frame.actor_state(agent.sentry.target) : nullptr;
                    seen != nullptr) {
                    move = orbit_move(
                        chase.orbit, config_.hovers ? nullptr : navigation, *seen, gait_speed,
                        chase.input_magnitude, delta_seconds, &agent);
                    face_the_way(move);
                }
                ++agent.sentry.state_ticks;
                if (agent.sentry.state_ticks >=
                    (agent.sentry.alerted_by_damage ? sentry_config.alert_on_damage_ticks
                                                    : sentry_config.alert_ticks)) {
                    // The pursuit below sorts Chasing from Attack this tick.
                    agent_steering::transition_to(
                        &agent, AgentSentryState::kChasing);
                }
                // Its approach style walks the alert too (item 21) -- unless the
                // alert has just ended, when the pursuit below runs it this tick.
                if (const KernelServerEntityState* seen = frame.actor_state(agent.sentry.target);
                    seen != nullptr && approach_on(approach) &&
                    agent.sentry.state == AgentSentryState::kAlert) {
                    KernelVec3 face{};
                    if (step_flank(
                            approach, alert_reach, config_.hovers ? nullptr : navigation,
                            seen->position, chase.input_magnitude, &agent, &move, &face)) {
                        should_update_rotation =
                            agent_steering::facing_rotation_from_vision_toward(
                                agent.position, face, perception.vision_forward,
                                entity_state.rotation, &desired_rotation) ||
                            should_update_rotation;
                    }
                    if (step_sidestep(
                            kernel, config_, frame, entity_state, seen->position,
                            config_.hovers ? nullptr : navigation, &agent)) {
                        move = KernelVec2{0.0f, 0.0f};
                    }
                }
            } else if (agent.sentry.lost_target_ticks >=
                       sentry_config.forget_ticks) {
                // Lost before the alert ran out: no Search, so a target that
                // ducks in and out of view cannot skip the warning. It waits
                // here, as it always has, and gives up.
                agent.sentry.target = 0;
                agent.sentry.has_attention_point = false;
                agent_steering::transition_to(
                    &agent, behavior.on_target_forgotten(agent));
            } else if (agent.sentry.has_attention_point) {
                // Nothing in sight: stop and face where its attention is --
                // the last place it saw something, or where a hit came from.
                should_update_rotation =
                    agent_steering::facing_rotation_from_vision_toward(
                        agent.position,
                        agent.sentry.attention_point,
                        perception.vision_forward,
                        entity_state.rotation,
                        &desired_rotation) ||
                    should_update_rotation;
            }
        }

        // A wind-up is for this target in this pursuit: losing either drops it.
        // So does being knocked back or staggered out of it.
        if (agent.charge_windup_ticks > 0u &&
            (!is_pursuing(agent.sentry.state) ||
             !has_visible_target ||
             (entity_state.visual_flags & (KERNEL_VISUAL_FLAG_KNOCKED_BACK |
                                           KERNEL_VISUAL_FLAG_STAGGERED)) != 0u)) {
            agent.charge_windup_ticks = 0u;
        }

        const KernelServerEntityState* target_state =
            frame.actor_state(agent.sentry.target);
        if (is_pursuing(agent.sentry.state) &&
            has_visible_target && agent.charge_ticks_left > 0u) {
            // The kernel runs the charge: no steering, no turning, no swing.
            // The tail still sends the one input, with no move in it.
            agent.sentry.lost_target_ticks = 0;
            agent.sentry.state = AgentSentryState::kAttack;
        } else if (is_pursuing(agent.sentry.state) &&
                   has_visible_target && agent.charge_windup_ticks > 0u) {
            // Winding up: rooted, turning to keep the target in front.
            agent.sentry.lost_target_ticks = 0;
            agent.sentry.state = AgentSentryState::kAttack;
            should_update_rotation =
                agent_steering::facing_rotation_from_vision_toward(
                    agent.position,
                    perception.target_position,
                    perception.vision_forward,
                    entity_state.rotation,
                    &desired_rotation) ||
                should_update_rotation;
            if (--agent.charge_windup_ticks == 0u && target_state != nullptr) {
                release_charge(
                    kernel, config_, config_.hovers ? nullptr : navigation, &agent,
                    target_state->position);
            }
        } else if (is_pursuing(agent.sentry.state) && rooted) {
            // Mid-swing with its feet planted: it neither follows a target
            // that walks off nor breaks into a charge or a leap at it, and one
            // out of sight is looked for once the swing is over.
            agent.sentry.state = AgentSentryState::kAttack;
            if (has_visible_target) {
                agent.sentry.lost_target_ticks = 0;
                should_update_rotation =
                    agent_steering::facing_rotation_from_vision_toward(
                        agent.position,
                        perception.target_position,
                        perception.vision_forward,
                        entity_state.rotation,
                        &desired_rotation) ||
                    should_update_rotation;
            }
        } else if (is_pursuing(agent.sentry.state) && agent.retreating &&
                   chase.retreat.style == AgentRetreatStyle::kTurnAndRun) {
            // Running from the target with its back to it, then turning back
            // (§13). Out of sight is expected here, so the target is followed
            // by id rather than dropped into Search; a hit only moves its
            // attention, and it keeps running (§13 decision 1). It holds its
            // fire throughout.
            retreat_ran = true;
            agent.sentry.lost_target_ticks = 0;
            const KernelServerEntityState* fled_from = frame.actor_state(agent.sentry.target);
            if (fled_from == nullptr) {
                end_retreat(chase.retreat, &agent);
                agent_steering::transition_to(&agent, AgentSentryState::kSearch);
            } else {
                const KernelVec3 from = has_visible_target
                    ? perception.target_position
                    : fled_from->position;
                update_retreat(
                    chase.retreat,
                    behavior.leash_meters(config_),
                    gait_speed * delta_seconds,
                    config_.hovers ? nullptr : navigation,
                    from,
                    spacing[agent_index].push,
                    &agent,
                    &move);
                if (agent.retreating && agent.retreat_turning) {
                    move = KernelVec2{0.0f, 0.0f};
                    should_update_rotation =
                        agent_steering::facing_rotation_from_vision_toward(
                            agent.position, from, perception.vision_forward,
                            entity_state.rotation, &desired_rotation) ||
                        should_update_rotation;
                    ++agent.retreat_turn_ticks;
                    // Facing it again: the pursuit takes over from the next
                    // tick. Still not, past the limit: lost, as any target
                    // that is out of sight is.
                    if (has_visible_target ||
                        agent.retreat_turn_ticks >= kRetreatTurnLimitTicks) {
                        end_retreat(chase.retreat, &agent);
                    }
                } else if (agent.retreating && !is_zero_move(move)) {
                    sprint = chase.retreat.sprint;
                    should_update_rotation =
                        agent_steering::facing_rotation_from_vision_toward(
                            agent.position,
                            KernelVec3{agent.position.x + move.x, agent.position.y,
                                       agent.position.z + move.y},
                            perception.vision_forward, entity_state.rotation,
                            &desired_rotation) ||
                        should_update_rotation;
                }
                agent.sentry.state = AgentSentryState::kChasing;
            }
        } else if (is_pursuing(agent.sentry.state)) {
            if (has_visible_target) {
                agent.sentry.lost_target_ticks = 0;
                should_update_rotation =
                    agent_steering::facing_rotation_from_vision_toward(
                        agent.position,
                        perception.target_position,
                        perception.vision_forward,
                        entity_state.rotation,
                        &desired_rotation) ||
                    should_update_rotation;
                move = chase_move(
                    chase, &agent, perception.target_position,
                    seen_velocity, gait_speed,
                    spacing[agent_index]);
                update_retreat(
                    chase.retreat,
                    behavior.leash_meters(config_),
                    gait_speed * delta_seconds,
                    config_.hovers ? nullptr : navigation,
                    perception.target_position,
                    spacing[agent_index].push,
                    &agent,
                    &move);
                retreat_ran = true;
                // Not straight at it when the navmesh says that runs into a
                // wall or off a cliff: round, or home if there is no way. It
                // keeps facing the target either way, so it keeps seeing it,
                // and a leap below can still take it there.
                if (!agent.retreating && !config_.hovers && target_state != nullptr &&
                    agent.leap_runup_ticks == 0u && agent.leap_ticks_to_landing == 0u &&
                    update_chase_route(
                        navigation, agent.sentry.target, target_state->position,
                        &agent) != AgentChaseReach::kStraight) {
                    (void)chase_route_move(chase.input_magnitude, &agent, &move);
                }
                // Circling it instead (ai.locomotion.orbit), body along the
                // way it goes.
                if (chase.orbit.enabled && target_state != nullptr &&
                    !orbit_closes_in(chase.orbit, config_.weapon_skills, open, &agent)) {
                    move = orbit_move(
                        chase.orbit, config_.hovers ? nullptr : navigation, *target_state,
                        gait_speed, chase.input_magnitude, delta_seconds, &agent);
                    face_the_way(move);
                }
                // Its approach style (item 21): round to the side, or a leap
                // off a player's line of fire. A flank under way takes no
                // attack leap, which would carry it straight in.
                bool sidestepped = false;
                if (approach_on(approach) && target_state != nullptr) {
                    KernelVec3 face{};
                    if (step_flank(
                            approach,
                            config_.hovers ? AgentChaseReach::kUnknown : agent.chase_reach,
                            config_.hovers ? nullptr : navigation, target_state->position,
                            chase.input_magnitude, &agent, &move, &face)) {
                        should_update_rotation =
                            agent_steering::facing_rotation_from_vision_toward(
                                agent.position, face, perception.vision_forward,
                                entity_state.rotation, &desired_rotation) ||
                            should_update_rotation;
                    }
                    sidestepped = step_sidestep(
                        kernel, config_, frame, entity_state, target_state->position,
                        config_.hovers ? nullptr : navigation, &agent);
                    if (sidestepped) move = KernelVec2{0.0f, 0.0f};
                }
                // A charge is tried ahead of a leap: winding one up roots the
                // agent from this tick, and a leap must not carry it off.
                // Neither starts while it backs away, nor during a run-up for
                // a ledge leap; the tick the run-up ends, the leap may go.
                if (agent.retreating || sidestepped || agent.riding) {
                } else if (target_state != nullptr &&
                    step_ledge_runup(target_state->position, &agent, &move)) {
                } else if (target_state != nullptr &&
                    try_start_charge(
                        kernel, config_, config_.hovers ? nullptr : navigation,
                        &statuses, &agent, entity_state,
                        target_state->position)) {
                    move = KernelVec2{0.0f, 0.0f};
                } else if (target_state != nullptr && agent.flank_phase != 1u) {
                    (void)try_start_leap(
                        kernel, config_, &agent, entity_state,
                        target_state->position,
                        config_.hovers ? nullptr : navigation);
                }
                // Now and then it stops short and sizes the target up
                // (ai.locomotion.pause) -- only while it walks at it, never
                // backing off, in a run-up, a charge or a leap.
                step_chase_pause(chase.pause, &agent, &move);
                // Far off and closing, it sprints: not backing away, not in a
                // ledge run-up (timed at the run), a charge or a leap.
                sprint = chase.sprint_beyond_meters > 0.0f && !agent.retreating &&
                    agent.leap_runup_ticks == 0u && agent.charge_windup_ticks == 0u &&
                    agent.charge_ticks_left == 0u && agent.leap_ticks_to_landing == 0u &&
                    !is_zero_move(move) &&
                    agent_steering::horizontal_distance(
                        agent.position, perception.target_position) >
                        chase.sprint_beyond_meters;
                // Seeing a target is not the same as being able to hit one.
                // Not attacking leaves submitted_input false, so the tail of
                // the loop still sends exactly one input carrying `move` --
                // the agent keeps closing, it just does not swing yet.
                //
                // In a leap, range is the landing's business: it comes down
                // inside it, so the swing goes by how soon that is instead.
                // Which weapon (D14): the leap's own swing while one is in the
                // air, otherwise whichever skill the agent draws.
                const float distance = agent_steering::horizontal_distance(
                    agent.position, perception.target_position);
                // A sidestep swings nothing: on the way, or on landing.
                if (agent.leap_ticks_to_landing > 0u) {
                    if (!agent.leap_is_sidestep) agent.weapon_skill = leap_weapon_skill_;
                } else {
                    choose_weapon_skill(
                        config_.weapon_skills, entity_state, distance, open, &agent);
                }
                const AgentWeaponSkill& weapon =
                    config_.weapon_skills[agent.weapon_skill];
                // Whether to fire: the weapon in hand reaches and is off its
                // cooldown. Whether it is attacking at all (D4): anything it
                // carries reaches, cooling down or not -- a rocket that has
                // just gone off is still an attack in progress.
                const bool target_within_attack_range =
                    agent.leap_ticks_to_landing > 0u
                    ? !agent.leap_is_sidestep &&
                        agent.leap_ticks_to_landing <= chase.leap.attack_lead_ticks
                    : ((open >> agent.weapon_skill) & 1u) != 0u &&
                        in_reach(weapon, distance) &&
                        agent.skill_cooldown_ticks[agent.weapon_skill] == 0u;
                bool something_reaches = target_within_attack_range;
                for (std::size_t index = 0;
                     !something_reaches && agent.leap_ticks_to_landing == 0u &&
                     index < config_.weapon_skills.size();
                     ++index) {
                    something_reaches = ((open >> index) & 1u) != 0u &&
                        in_reach(config_.weapon_skills[index], distance);
                }
                // Set directly, not through transition_to: flipping between
                // the two must not reset the pursuit's counters. A wind-up
                // started this tick is an attack already.
                agent.sentry.state =
                    something_reaches || agent.charge_windup_ticks > 0u
                    ? AgentSentryState::kAttack
                    : AgentSentryState::kChasing;
                if (agent.sentry.ballistic_retry_ticks > 0) {
                    --agent.sentry.ballistic_retry_ticks;
                } else if (agent.charge_windup_ticks > 0u) {
                    // Wound up this tick: no swing on top of it.
                } else if (target_within_attack_range &&
                           (!agent.retreating ||
                            chase.retreat.fire_while_retreating) &&
                           !(starts_shared_shot(weapon, entity_state) &&
                             shared_skills != nullptr &&
                             !shared_skills->available(
                                 weapon.when.shared_group,
                                 weapon.when.shared_max_active))) {
                    // A shared skill takes its place when the shot is asked
                    // for (M3), not when it is seen going off a tick later:
                    // two agents asking on the same tick would both get one.
                    const bool reserve = starts_shared_shot(weapon, entity_state);
                    ai::ScopedIntent intent;
                    intent.scope = ai::IntentScope::kActor;
                    intent.type = "AttackTarget";
                    intent.subject = agent.net_id;
                    intent.params["target_id"] = agent.sentry.target;
                    // The move rides on the attack input: a separate movement
                    // input in the same tick would carry a higher input_seq and
                    // the movement solver would take that one instead.
                    const ActorIntentExecutionResult execution =
                        ActorIntentExecutor(weapon.executor).execute(
                            kernel,
                            &agent,
                            intent,
                            perception,
                            move);
                    if (execution.ballistic_solution_unavailable) {
                        agent.sentry.ballistic_retry_ticks =
                            sentry_config.ballistic_retry_cooldown_ticks;
                    }
                    submitted_input = execution.submitted_input;
                    if (reserve && submitted_input && shared_skills != nullptr) {
                        shared_skills->use(
                            weapon.when.shared_group, weapon.when.shared_cooldown_ticks);
                    }
                }
            } else {
                agent_steering::transition_to(&agent, AgentSentryState::kSearch);
            }
        }

        // After the pursuit, so an agent that loses sight starts walking to
        // where it last saw the target on that same tick. Seeing it again
        // resumes the pursuit from the next one.
        if (agent.sentry.state == AgentSentryState::kSearch) {
            if (has_visible_target) {
                agent_steering::transition_to(&agent, AgentSentryState::kChasing);
            } else if (agent.sentry.lost_target_ticks >=
                           sentry_config.forget_ticks ||
                       !agent.sentry.has_attention_point) {
                agent.sentry.target = 0;
                agent.sentry.has_attention_point = false;
                agent_steering::transition_to(
                    &agent, behavior.on_target_forgotten(agent));
            } else if (agent_steering::horizontal_distance(
                           agent.position, agent.sentry.attention_point) >
                       kSearchArrivalMeters) {
                move = agent_steering::horizontal_move_toward(
                    agent.position,
                    agent.sentry.attention_point,
                    chase.input_magnitude);
                // Round, as the pursuit goes; with no way on foot, back to
                // where it was alerted.
                if (!config_.hovers &&
                    update_chase_route(
                        navigation, agent.sentry.target, agent.sentry.attention_point, &agent) !=
                        AgentChaseReach::kStraight) {
                    (void)chase_route_move(chase.input_magnitude, &agent, &move);
                }
                should_update_rotation =
                    agent_steering::facing_rotation_from_vision_toward(
                        agent.position,
                        agent.sentry.attention_point,
                        perception.vision_forward,
                        entity_state.rotation,
                        &desired_rotation) ||
                    should_update_rotation;
            } else {
                // Arrived and nothing there: look around until it forgets.
                should_update_rotation = agent_steering::update_patrol_facing(
                    sentry_config.patrol_rotation_interval_ticks,
                    sentry_config.patrol_rotation_min_degrees,
                    sentry_config.patrol_rotation_max_degrees,
                    &agent,
                    entity_state.rotation,
                    &desired_rotation);
            }
        }

        if (face_damage_source) {
            should_update_rotation =
                agent_steering::facing_rotation_from_vision_toward(
                    agent.position,
                    perception.damage_source,
                    perception.vision_forward,
                    entity_state.rotation,
                    &desired_rotation) ||
                should_update_rotation;
        }

        // Whatever it was about -- searching, going home -- waits for the swing.
        if (rooted || agent.riding) {
            move = KernelVec2{0.0f, 0.0f};
            sprint = false;
        }
        // A rider faces the way its mount does; it only aims.
        if (turn_locked || agent.riding) should_update_rotation = false;
        // It ran side-on until now: brought round, not snapped.
        if (for_rider && should_update_rotation) {
            desired_rotation = turned_towards(
                entity_state.rotation, desired_rotation, kPlantedTurnRadiansPerTick);
        }

        if (!is_zero_move(move)) {
            agent.animation_state = sentry_config.animation_attack;
            agent.velocity = KernelVec3{
                move.x * gait_speed,
                entity_state.velocity.y,
                move.y * gait_speed,
            };
        }
        if (agent.charge_windup_ticks > 0u) {
            agent.animation_state = chase.charge.has_windup_animation
                ? chase.charge.windup_animation
                : sentry_config.animation_idle;
        } else if (agent.charge_ticks_left > 0u) {
            agent.animation_state = sentry_config.animation_attack;
        }

        if (agent.retreating && !retreat_ran) {
            end_retreat(chase.retreat, &agent);
        }

        // Exactly one input per tick, always. An agent that submits none keeps
        // the horizontal velocity it already had, because the movement solver
        // only zeroes uncommanded *players*.
        if (!submitted_input) {
            KernelPlayerInput input{};
            input.input_seq = agent.next_input_seq;
            input.move = move;
            if (sprint && !is_zero_move(move)) {
                input.buttons |= InputButton_Sprint;
            }
            // Must match what the executor sends, or an in-flight action reads
            // this as a weapon change and cancels itself.
            const ActorIntentExecutorConfig& in_hand =
                config_.weapon_skills[agent.weapon_skill].executor;
            input.selected_weapon = static_cast<std::uint8_t>(in_hand.weapon_id);
            // And so must the aim. A zero aim_dir is not "no opinion": the
            // kernel reads it as aiming down world +X and replicates that, so
            // every tick the executor declined to fire on -- reloading, waiting
            // out a ballistic retry, closing the last metres into range -- used
            // to turn the agent away from the target it is shooting at.
            input.aim_dir = ActorIntentExecutor(in_hand).input_aim_direction(
                kernel, agent.net_id, aim_perception);
            // A swing lands where the input aims, so a locked one aims where
            // the body is left facing, not at the target.
            // An arcing throw keeps the whole aim it had: level, it would come
            // down wherever its arc happened to.
            if (rooted && !turn_locked) agent.rooted_aim = input.aim_dir;
            if (turn_locked) {
                input.aim_dir = in_hand.ballistic_aim.enabled
                    ? agent.rooted_aim
                    : perception.vision_forward;
            }
            // Shots counted out (M2): let go, which ends a cancel_on_release
            // cast into its recovery.
            if (release_cast) {
                input.action_input = KernelActionInput{
                    entity_state.action.action_instance_id, 0u, 0u, 0u};
            }
            if (Kernel_ServerEnqueueEntityInput(
                    kernel,
                    KernelCommandSource_AI,
                    agent.net_id,
                    &input)) {
                ++agent.next_input_seq;
            }
        }

        agent.target_player_net_id = agent.sentry.target;
        if (should_update_rotation) {
            Kernel_ServerEnqueueEntityTransform(
                kernel,
                KernelCommandSource_AI,
                agent.net_id,
                &entity_state.position,
                &desired_rotation);
        }
        Kernel_ServerEnqueueEntityState(
            kernel,
            KernelCommandSource_AI,
            agent.net_id,
            agent.animation_state,
            0);
    }
}

}  // namespace network_example::game_server
