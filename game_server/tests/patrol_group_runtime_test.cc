#include "game_server/src/patrol_group_runtime.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

// AgentRuntimeManager keeps this index beside its agent list and rebuilds it
// wherever that list changes; a test ticking the runtime directly builds one
// here. The list does not change across any of these loops, so once is enough.
void tick_groups(
    network_example::game_server::PatrolGroupRuntime* groups,
    std::vector<network_example::game_server::AgentRuntimeState>* agents,
    float delta_seconds) {
    network_example::game_server::AgentIndex index;
    index.rebuild(*agents);
    groups->tick(agents, index, delta_seconds);
}


constexpr float kFixedDelta = 1.0f / 30.0f;

bool almost_equal(float lhs, float rhs, float tolerance = 0.01f) {
    return std::fabs(lhs - rhs) <= tolerance;
}

float distance(const KernelVec3& lhs, const KernelVec3& rhs) {
    const float delta_x = lhs.x - rhs.x;
    const float delta_z = lhs.z - rhs.z;
    return std::sqrt(delta_x * delta_x + delta_z * delta_z);
}

network_example::game_server::AgentRuntimeState agent(std::uint32_t net_id) {
    network_example::game_server::AgentRuntimeState state;
    state.net_id = net_id;
    return state;
}

// The wedge the cases below use: a leader on the cursor and two behind it, one
// to each side. Asymmetric across Z on purpose, so a rotation that is applied
// backwards is visible rather than symmetric-looking.
std::vector<KernelVec3> wedge_offsets() {
    return {
        KernelVec3{0.0f, 0.0f, 0.0f},
        KernelVec3{-1.0f, 0.0f, -1.5f},
        KernelVec3{-1.0f, 0.0f, 1.5f},
    };
}

}  // namespace

int main() {
    using network_example::game_server::AgentRuntimeState;
    using network_example::game_server::AgentSentryState;
    using network_example::game_server::PatrolGroup;
    using network_example::game_server::PatrolGroupRuntime;
    using network_example::game_server::PatrolGroupTuning;

    PatrolGroupTuning tuning;
    tuning.advance_speed_meters_per_second = 3.0f;
    tuning.waypoint_radius_meters = 0.5f;
    PatrolGroupRuntime runtime;

    std::vector<AgentRuntimeState> agents{agent(1), agent(2), agent(3)};

    // An L-shaped route, because a straight one cannot show whether the
    // formation turns with it.
    constexpr std::uint32_t kDefinitionId = 9;
    const std::uint32_t group_id = runtime.create_group(
        kDefinitionId,
        {KernelVec3{10.0f, 0.0f, 0.0f}, KernelVec3{10.0f, 0.0f, 10.0f}},
        KernelVec3{0.0f, 0.0f, 0.0f},
        {1u, 2u, 3u},
        wedge_offsets(),
        tuning);
    require(group_id != 0);

    // A route with no waypoints, or a member list that does not line up with
    // the offsets, is not a squad.
    require(runtime.create_group(kDefinitionId, {}, {}, {1u}, {KernelVec3{}}) == 0);
    require(
        runtime.create_group(
            kDefinitionId,
            {KernelVec3{1.0f, 0.0f, 0.0f}},
            {},
            {1u, 2u},
            {KernelVec3{}}) == 0);

    // One second of walking, along +X.
    for (int tick = 0; tick < 30; ++tick) {
        tick_groups(&runtime, &agents, kFixedDelta);
    }
    const PatrolGroup* group = runtime.find_group(group_id);
    require(group != nullptr);
    require(group->definition_id == kDefinitionId);
    require(almost_equal(group->cursor.x, 3.0f, 0.05f));
    require(almost_equal(group->cursor.z, 0.0f));
    require(!group->holding);
    require(!group->route_complete);

    // Every member is told where to stand, and the leader stands on the cursor.
    for (const AgentRuntimeState& member : agents) {
        require(member.patrol.has_slot);
        require(member.patrol.group_id == group_id);
        require(almost_equal(member.patrol.travel_velocity.x, 3.0f));
        require(almost_equal(member.patrol.travel_velocity.z, 0.0f));
    }
    require(almost_equal(agents[0].patrol.slot.x, group->cursor.x));
    require(almost_equal(agents[0].patrol.slot.z, group->cursor.z));
    // Heading is +X here, so the offsets are unrotated.
    require(almost_equal(agents[1].patrol.slot.x, group->cursor.x - 1.0f));
    require(almost_equal(agents[1].patrol.slot.z, group->cursor.z - 1.5f));
    require(almost_equal(agents[2].patrol.slot.z, group->cursor.z + 1.5f));

    // One member in a fight stops the squad where it stands.
    agents[1].sentry.state = AgentSentryState::kAlert;
    const KernelVec3 held_at = group->cursor;
    for (int tick = 0; tick < 30; ++tick) {
        tick_groups(&runtime, &agents, kFixedDelta);
    }
    require(group->holding);
    require(almost_equal(agents[0].patrol.travel_velocity.x, 0.0f));
    require(almost_equal(agents[0].patrol.travel_velocity.z, 0.0f));
    require(almost_equal(group->cursor.x, held_at.x));
    require(almost_equal(group->cursor.z, held_at.z));

    // A member walking back is not a member fighting, so the squad moves on
    // while it returns -- which is the whole reason a slot has to be a moving
    // target rather than the spot the member left.
    agents[1].sentry.state = AgentSentryState::kReturn;
    for (int tick = 0; tick < 15; ++tick) {
        tick_groups(&runtime, &agents, kFixedDelta);
    }
    require(!group->holding);
    require(group->cursor.x > held_at.x + 1.0f);
    require(almost_equal(agents[0].patrol.travel_velocity.x, 3.0f));
    agents[1].sentry.state = AgentSentryState::kIdle;

    // Round the corner. The formation has to turn with the route: after the
    // heading swings to +Z the member authored behind-and-left must be behind
    // and left of the new heading, not still sitting at a world-axis offset.
    for (int tick = 0; tick < 120; ++tick) {
        tick_groups(&runtime, &agents, kFixedDelta);
        require(almost_equal(
            std::hypot(agents[0].patrol.travel_velocity.x,
                       agents[0].patrol.travel_velocity.z), 3.0f));
    }
    require(group->next_waypoint == 1);
    require(almost_equal(group->cursor.x, 10.0f, 0.6f));
    require(group->cursor.z > 1.0f);
    // Stated as the shape rather than as coordinates. The cursor turns the
    // corner up to waypoint_radius short of the waypoint, so the new heading is
    // a couple of degrees off +Z and every exact figure here would be a figure
    // about that shortfall rather than about the rotation.
    //
    // Behind-and-left of a +Z heading is +X and behind is -Z, so the member
    // authored behind-left has swung to the far side of the cursor, its partner
    // to the near side, and both are still behind.
    require(agents[1].patrol.slot.x > group->cursor.x + 1.0f);
    require(agents[1].patrol.slot.z < group->cursor.z);
    require(agents[2].patrol.slot.x < group->cursor.x - 1.0f);
    require(agents[2].patrol.slot.z < group->cursor.z);
    // Rotation is rigid: whatever the heading, a member stands exactly as far
    // from the cursor as its offset is long.
    require(almost_equal(
        distance(agents[1].patrol.slot, group->cursor), 1.8028f, 0.02f));
    require(almost_equal(
        distance(agents[2].patrol.slot, group->cursor), 1.8028f, 0.02f));

    // Walking the route out finishes it, once, and stops the cursor.
    for (int tick = 0; tick < 200; ++tick) {
        tick_groups(&runtime, &agents, kFixedDelta);
    }
    require(group->route_complete);
    require(almost_equal(agents[0].patrol.travel_velocity.x, 0.0f));
    require(almost_equal(agents[0].patrol.travel_velocity.z, 0.0f));
    const KernelVec3 finished_at = group->cursor;
    for (int tick = 0; tick < 30; ++tick) {
        tick_groups(&runtime, &agents, kFixedDelta);
    }
    require(almost_equal(group->cursor.x, finished_at.x));
    require(almost_equal(group->cursor.z, finished_at.z));

    // A casualty leaves the squad. Without this a dead member's slot would be
    // kept, and worse, a dead member stuck in kAlert would hold the squad in
    // place for good.
    agents.erase(agents.begin() + 1);
    tick_groups(&runtime, &agents, kFixedDelta);
    require(group->member_net_ids.size() == 2u);
    require(group->member_net_ids[0] == 1u);
    require(group->member_net_ids[1] == 3u);
    // The survivors keep the offsets they were authored with, rather than
    // sliding up the list into someone else's place in the formation.
    require(group->member_offsets[1].z > 0.0f);

    runtime.remove_group(group_id);
    require(runtime.find_group(group_id) == nullptr);
    require(runtime.groups().empty());

    // The squad turns as one (AI plan D7): a member engaged with somewhere to
    // look alerts its idle squad-mates, facing the same way, on its own kind
    // of alert. One that is busy -- walking back to its slot -- is left alone.
    {
        PatrolGroupRuntime squad_runtime;
        std::vector<AgentRuntimeState> squad{agent(11), agent(12), agent(13)};
        const std::uint32_t squad_id = squad_runtime.create_group(
            kDefinitionId,
            {KernelVec3{10.0f, 0.0f, 0.0f}},
            KernelVec3{0.0f, 0.0f, 0.0f},
            {11u, 12u, 13u},
            wedge_offsets(),
            tuning);
        require(squad_id != 0);
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        const KernelVec3 shot_from{-6.0f, 0.0f, 4.0f};
        squad[0].sentry.state = AgentSentryState::kAlert;
        squad[0].sentry.alerted_by_damage = true;
        squad[0].sentry.attention_point = shot_from;
        squad[0].sentry.has_attention_point = true;
        squad[2].sentry.state = AgentSentryState::kReturn;
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        require(squad[1].sentry.state == AgentSentryState::kAlert);
        require(squad[1].sentry.has_attention_point);
        require(almost_equal(squad[1].sentry.attention_point.x, shot_from.x));
        require(almost_equal(squad[1].sentry.attention_point.z, shot_from.z));
        require(squad[1].sentry.alerted_by_damage);
        require(squad[2].sentry.state == AgentSentryState::kReturn);

        // Control: an engaged member with nowhere to look alerts nobody.
        std::vector<AgentRuntimeState> quiet{agent(21), agent(22), agent(23)};
        const std::uint32_t quiet_id = squad_runtime.create_group(
            kDefinitionId,
            {KernelVec3{10.0f, 0.0f, 0.0f}},
            KernelVec3{0.0f, 0.0f, 0.0f},
            {21u, 22u, 23u},
            wedge_offsets(),
            tuning);
        require(quiet_id != 0);
        quiet[0].sentry.state = AgentSentryState::kAlert;
        tick_groups(&squad_runtime, &quiet, kFixedDelta);
        require(quiet[1].sentry.state == AgentSentryState::kIdle);
    }

    // An alert passed on stops there. With two members forgetting a little apart,
    // each would re-alert the other for good, with nobody in sight
    // (issue_20261106_150830: the squad never moved).
    {
        PatrolGroupRuntime squad_runtime;
        std::vector<AgentRuntimeState> squad{agent(31), agent(32), agent(33)};
        const std::uint32_t squad_id = squad_runtime.create_group(
            kDefinitionId,
            {KernelVec3{10.0f, 0.0f, 0.0f}},
            KernelVec3{0.0f, 0.0f, 0.0f},
            {31u, 32u, 33u},
            wedge_offsets(),
            tuning);
        require(squad_id != 0);
        tick_groups(&squad_runtime, &squad, kFixedDelta);

        // A real fight: 31 sees something, and tells the others.
        squad[0].sentry.state = AgentSentryState::kChasing;
        squad[0].sentry.target = 2u;
        squad[0].sentry.attention_point = KernelVec3{-6.0f, 0.0f, 4.0f};
        squad[0].sentry.has_attention_point = true;
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        require(squad[1].sentry.state == AgentSentryState::kAlert);
        require(squad[1].sentry.alerted_by_squad);
        require(squad[2].sentry.state == AgentSentryState::kAlert);

        // The fight ends; 33 has already forgotten, and 32 is only hearsay.
        squad[0].sentry.state = AgentSentryState::kIdle;
        squad[0].sentry.target = 0u;
        squad[0].sentry.has_attention_point = false;
        squad[2].sentry.state = AgentSentryState::kIdle;
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        require(squad_runtime.find_group(squad_id)->holding);
        require(squad[0].sentry.state == AgentSentryState::kIdle);
        require(squad[2].sentry.state == AgentSentryState::kIdle);

        // It saw something for itself: no longer hearsay, so it does pass it on.
        squad[1].sentry.target = 2u;
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        require(squad[0].sentry.state == AgentSentryState::kAlert);
    }

    // Only a member in formation stops to look. One still walking back carries on,
    // or it would never get there.
    {
        PatrolGroupRuntime squad_runtime;
        std::vector<AgentRuntimeState> squad{agent(41), agent(42), agent(43)};
        const std::uint32_t squad_id = squad_runtime.create_group(
            kDefinitionId,
            {KernelVec3{10.0f, 0.0f, 0.0f}},
            KernelVec3{0.0f, 0.0f, 0.0f},
            {41u, 42u, 43u},
            wedge_offsets(),
            tuning);
        require(squad_id != 0);
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        squad[2].position = KernelVec3{-30.0f, 0.0f, 20.0f};
        squad[0].sentry.state = AgentSentryState::kChasing;
        squad[0].sentry.target = 2u;
        squad[0].sentry.attention_point = KernelVec3{-6.0f, 0.0f, 4.0f};
        squad[0].sentry.has_attention_point = true;
        tick_groups(&squad_runtime, &squad, kFixedDelta);
        require(squad[1].sentry.state == AgentSentryState::kAlert);
        require(squad[2].sentry.state == AgentSentryState::kIdle);
    }
    // At the end of its route a squad keeps facing the way it walked the last
    // leg. It used to fall back to +X, and the whole formation swung round at
    // once (issue_20261204_085516: off an 8 m canopy road). And the cursor's
    // height follows the leg rather than jumping to the far end's.
    {
        PatrolGroupRuntime squad_runtime;
        std::vector<AgentRuntimeState> squad{agent(51), agent(52), agent(53)};
        // Walking -Z, up 6 m over 6 m.
        const std::uint32_t squad_id = squad_runtime.create_group(
            kDefinitionId,
            {KernelVec3{0.0f, 6.0f, -6.0f}},
            KernelVec3{0.0f, 0.0f, 0.0f},
            {51u, 52u, 53u},
            wedge_offsets(),
            tuning);
        require(squad_id != 0);
        tick_groups(&squad_runtime, &squad, 1.0f);
        const PatrolGroup* walking = squad_runtime.find_group(squad_id);
        require(!walking->route_complete);
        require(almost_equal(walking->cursor.z, -3.0f));
        require(almost_equal(walking->cursor.y, 3.0f));
        const KernelVec3 slot_walking = squad[1].patrol.slot;
        const KernelVec3 cursor_walking = walking->cursor;
        for (int tick = 0; tick < 4; ++tick) {
            tick_groups(&squad_runtime, &squad, 1.0f);
        }
        const PatrolGroup* done = squad_runtime.find_group(squad_id);
        require(done->route_complete);
        require(almost_equal(done->cursor.y, 6.0f));
        // The member behind and to the left is still behind (+Z) and to the
        // left, as it was while walking.
        require(almost_equal(squad[1].patrol.slot.x - done->cursor.x,
                             slot_walking.x - cursor_walking.x));
        require(squad[1].patrol.slot.z > done->cursor.z);
    }
    return 0;
}
