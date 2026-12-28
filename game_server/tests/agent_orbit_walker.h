// Walks step_orbit's moves over a navmesh, without a kernel: enough to see
// where it goes. Bodies slide along an edge rather than stop on it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "game_server/src/agent_orbit.h"
#include "game_server/src/patrol_navigation.h"

namespace orbit_test {

namespace gs = network_example::game_server;

constexpr float kTick = 1.0f / 30.0f;

inline float across(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

inline void slide(const gs::PatrolNavigation& nav, const KernelVec2& move, float speed,
                  KernelVec3* at) {
    const float step = speed * kTick * std::hypot(move.x, move.y);
    if (step < 1e-5f) return;
    const KernelVec3 to{at->x + move.x * speed * kTick, at->y, at->z + move.y * speed * kTick};
    const auto reach = nav.walkable_reach(*at, to, 0.6f);
    KernelVec3 slid{};
    if ((!reach || reach->fraction < 0.99f) && nav.snap(to, 0.3f, &slid) &&
        std::fabs(slid.y - at->y) < 0.6f && across(*at, slid) <= step * 1.05f) {
        *at = slid;
        return;
    }
    if (!reach) return;
    at->x += (to.x - at->x) * reach->fraction;
    at->z += (to.z - at->z) * reach->fraction;
    at->y = reach->surface_y;
}

struct Walker {
    gs::AgentOrbitTuning tuning;
    gs::AgentOrbitState state;
    const gs::PatrolNavigation* nav = nullptr;
    KernelVec3 mount{};
    KernelVec3 player{};
    float speed = 7.0f;
    std::uint32_t random = 1u;
    KernelVec2 moved{};
    // The most it turned in a tick while on a loop beside the target.
    float sharpest_degrees_per_second = 0.0f;

    void tick(const KernelVec3& player_velocity = {}, bool grounded = true) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        gs::OrbitInput input;
        input.position = mount;
        input.target = 1u;
        input.target_feet = player;
        input.target_velocity = player_velocity;
        input.target_grounded = grounded;
        input.move_speed_meters_per_second = speed;
        input.delta_seconds = kTick;
        input.random = random;
        const bool was_beside = state.phase == gs::AgentOrbitPhase::kLoop && state.beside;
        const KernelVec2 before = moved;
        moved = gs::step_orbit(tuning, nav, input, &state);
        if (was_beside && state.phase == gs::AgentOrbitPhase::kLoop) {
            const float turn = std::fabs(std::atan2(
                before.x * moved.y - before.y * moved.x, before.x * moved.x + before.y * moved.y));
            sharpest_degrees_per_second =
                std::max(sharpest_degrees_per_second, turn * 180.0f / 3.14159265f / kTick);
        }
        slide(*nav, moved, speed, &mount);
    }
    float gap() const { return across(mount, player); }
    bool looping() const { return state.phase == gs::AgentOrbitPhase::kLoop; }
};

inline gs::AgentOrbitTuning mount_tuning() {
    gs::AgentOrbitTuning tuning;
    tuning.enabled = true;
    tuning.body_length_meters = 3.0f;
    tuning.body_width_meters = 1.9f;
    return tuning;
}

}  // namespace orbit_test
