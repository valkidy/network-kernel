#ifndef NETWORK_EXAMPLE_GAME_SERVER_AGENT_ORBIT_H_
#define NETWORK_EXAMPLE_GAME_SERVER_AGENT_ORBIT_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

class PatrolNavigation;

// ai.locomotion.orbit: a chaser that circles its target instead of walking up
// to it (docs/MOUNTED_WARRIOR_PLAN_20261228.md 6.2, D17-D19). It walks a closed
// loop on ground it can reach: round a target that stands still where there is
// room, beside it where there is not, and keeps its distance behind one that
// moves. Only the way it walks: what it attacks with is its skills' business.
struct AgentOrbitTuning {
    bool enabled = false;
    // How far off it keeps, and the band a loop round the target may use.
    float distance_meters = 11.0f;
    float radius_min_meters = 6.0f;
    float radius_max_meters = 16.0f;
    // A loop is made once the target has stood this long, and one that could
    // not be made is tried again this much later.
    std::uint32_t settle_ticks = 15;
    std::uint32_t retry_ticks = 30;
    // A loop the target comes this close to, or gets this far from, is over.
    // Nor is one entered by a way that passes this close to it.
    float clear_meters = 5.0f;
    float lose_meters = 21.0f;
    // Further above or below its target than this it first walks to its level.
    float max_height_difference_meters = 3.0f;
    // A loop beside the target is tight: walked slower, and no turn faster
    // than this. All of the body, this long and wide, stays on the ground.
    float beside_speed_meters_per_second = 5.0f;
    float turn_degrees_per_second = 120.0f;
    float body_length_meters = 1.0f;
    float body_width_meters = 1.0f;
    // Every so often on a loop round the target it may turn back.
    std::uint32_t turn_back_min_ticks = 90;
    std::uint32_t turn_back_max_ticks = 180;
    float turn_back_chance = 0.3f;
    // A weapon skill that is ready but reaches less far than distance_meters
    // takes it in, for this long at most; then the skill waits out a cooldown.
    std::uint32_t close_in_ticks = 120;
};

enum class AgentOrbitPhase : std::uint8_t {
    kFollow = 0,
    kEnter = 1,
    kLoop = 2,
};

// What the ground round a target is, for one search: half-metre cells, each
// how far it is from walkable ground at the target's level.
struct OrbitGround {
    static constexpr int kSide = 82;
    static constexpr float kCellMeters = 0.5f;
    static constexpr std::uint8_t kFar = 255;
    std::array<std::uint8_t, kSide * kSide> centimeters{};
};

struct AgentOrbitState {
    AgentOrbitPhase phase = AgentOrbitPhase::kFollow;
    // Closed, half a metre between points. Beside: need not go round the target.
    std::vector<KernelVec3> loop;
    bool beside = false;
    std::size_t loop_index = 0;
    std::int8_t direction = 1;
    std::uint32_t turn_back_ticks = 0;
    // The way there: to a loop's entry, to the target's level, or after it.
    std::vector<KernelVec3> path;
    std::size_t path_next = 0;
    KernelVec3 path_goal{};
    std::uint32_t path_recheck_ticks = 0;
    bool path_found = false;
    // The target: how long it has stood, where, and the level it last stood on.
    std::uint32_t target = 0;
    std::uint32_t still_ticks = 0;
    KernelVec3 still_at{};
    float level_y = 0.0f;
    // The search under way: cells read so far.
    std::vector<OrbitGround> ground;  // none or one
    std::size_t ground_cells = 0;
    std::uint32_t retry_ticks = 0;
    // Not getting anywhere.
    KernelVec3 progress_at{};
    std::uint32_t progress_ticks = 0;
    KernelVec2 heading{};
    std::uint32_t closing_in_ticks = 0;
};

struct OrbitInput {
    KernelVec3 position{};
    std::uint32_t target = 0;
    KernelVec3 target_feet{};
    KernelVec3 target_velocity{};
    bool target_grounded = true;
    float move_speed_meters_per_second = 0.0f;
    float delta_seconds = 0.0f;
    // A fresh draw each tick, for the direction it takes.
    std::uint32_t random = 0;
};

// One tick: the move to send, zero to stand. No navmesh reads as open ground.
KernelVec2 step_orbit(
    const AgentOrbitTuning& tuning,
    const PatrolNavigation* navigation,
    const OrbitInput& input,
    AgentOrbitState* state);

// The whole search at once, for tests and the bench: false when there is no
// loop at `target_feet` that `from` can get onto.
bool find_orbit_loop(
    const AgentOrbitTuning& tuning,
    const PatrolNavigation* navigation,
    const KernelVec3& from,
    const KernelVec3& target_feet,
    std::vector<KernelVec3>* loop,
    bool* beside);

}  // namespace network_example::game_server

#endif  // NETWORK_EXAMPLE_GAME_SERVER_AGENT_ORBIT_H_
