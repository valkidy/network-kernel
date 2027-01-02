#ifndef GAME_SERVER_SRC_ROLLING_DIRECTOR_H_
#define GAME_SERVER_SRC_ROLLING_DIRECTOR_H_

#include <cstdint>
#include <functional>
#include <map>

#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

// Props that roll round the middle of their scene (`rolling:`; the ice wheel,
// docs/WORK_ITEMS_20270102.md section 4). The path is a formula, not physics:
// a circle at a set speed, over the navmesh's ground, through whatever stands
// on it. Which way round is whichever is nearer the way it was thrown.
class RollingDirector {
public:
    // The AI of the scene slot at a world x, or null where none runs.
    using ManagerAt = std::function<AgentRuntimeManager*(float x)>;

    RollingDirector(
        KernelHandle* kernel, const GameServerGameplayConfig& config, ManagerAt manager_at);

    // Takes a rolling prop under its care; anything else is left alone.
    void note_spawned(std::uint32_t net_id);
    void tick();

private:
    struct Roller {
        std::uint32_t entity_template_id = 0;
        RollingConfig rule;
        KernelVec3 centre{};
        float angle = 0.0f;   // radians, from +x towards +z
        float radius = 0.0f;
        float turn = 1.0f;    // the sign angle grows by
        float y = 0.0f;
    };

    KernelHandle* kernel_ = nullptr;
    const GameServerGameplayConfig& config_;
    ManagerAt manager_at_;
    std::map<std::uint32_t, Roller> rollers_;
    std::uint32_t last_tick_ = 0;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_SRC_ROLLING_DIRECTOR_H_
