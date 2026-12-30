#ifndef GAME_SERVER_MISSION_STATE_H_
#define GAME_SERVER_MISSION_STATE_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/game_rule_director.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace network_example::game_server {

// MISSION_STATE (game_server_types.h) before it is bytes.
struct MissionObjectiveState {
    std::uint8_t kind = 0;
    std::uint8_t state = GAME_SERVER_MISSION_OBJECTIVE_OPEN;
    std::uint8_t function = GAME_SERVER_ALTAR_FUNCTION_NONE;
    std::uint8_t unlock = GAME_SERVER_ALTAR_UNLOCK_INSTANT;
    std::uint8_t flags = 0;
    std::uint32_t net_id = 0;
    KernelVec3 position{0.0f, 0.0f, 0.0f};
    std::uint16_t hp = 0;
    std::uint16_t max_hp = 0;
    std::uint16_t left = 0;
    std::uint16_t total = 0;
    std::uint32_t guard_kind = GAME_SERVER_GUARD_KIND_NONE;
};

struct MissionGuardState {
    // Which of MissionState::objectives it guards.
    std::size_t altar = 0;
    std::uint32_t net_id = 0;
};

struct MissionState {
    std::uint8_t phase = GAME_SERVER_MISSION_PHASE_NONE;
    std::uint32_t elapsed_ms = 0;
    std::uint32_t countdown_ms = 0;
    std::int32_t remaining_revives = 0;
    std::vector<MissionObjectiveState> objectives;
    std::vector<MissionGuardState> guards;
};

inline constexpr std::size_t kMissionStateHeaderBytes = 16u;
inline constexpr std::size_t kMissionObjectiveBytes = 33u;
inline constexpr std::size_t kMissionGuardBytes = 5u;

// Everything the rules say: phase, countdown, objectives and guards. The
// level's clock, the party's revives and EXTRACT are the server's to add.
MissionState describe_mission(KernelHandle* kernel, const GameRuleDirector& director);

// Never over KERNEL_MAX_GAME_MESSAGE_BYTES. What does not fit is left out
// whole: guards first, the last ones; then, with none left, the last
// objectives that are not the boss's. *out_dropped, when given, is how many
// of both.
std::vector<std::uint8_t> encode_mission_state(
    const MissionState& mission, std::size_t* out_dropped = nullptr);

}  // namespace network_example::game_server

#endif  // GAME_SERVER_MISSION_STATE_H_
