#ifndef GAME_SERVER_SRC_TERMINAL_DIRECTOR_H_
#define GAME_SERVER_SRC_TERMINAL_DIRECTOR_H_

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace network_example::game_server {

// The test level's props (docs/WORK_ITEMS_20270102.md section 2): terminals
// with a menu (`terminal_menu:`, the TERMINAL_* messages), and the targets
// beside them that are never used up (`training_target:`).
//
// A menu is the catalog's and the choice is an index into it, so nothing a
// client sends names what is made. Everything else about a request is checked
// when it arrives, whatever the menu said when it was sent.
class TerminalDirector {
public:
    // The AI of the scene slot at a world x, or null where none runs.
    using ManagerAt = std::function<AgentRuntimeManager*(float x)>;

    TerminalDirector(
        KernelHandle* kernel, const GameServerGameplayConfig& config, ManagerAt manager_at);

    // `terminal` was activated by `peer`'s player.
    void send_menu(std::uint32_t peer, std::uint32_t terminal) const;
    void handle_message(const KernelGameMessage& message);

    // Takes a training target under its care; anything else is left alone.
    void note_spawned(std::uint32_t net_id);
    void tick_targets();

private:
    struct Target {
        std::uint16_t entity_type = 0;
        std::uint32_t entity_template_id = 0;
        KernelVec3 home{};
        KernelQuat home_rotation{0.0f, 0.0f, 0.0f, 1.0f};
        KernelVec3 last_position{};
        // The kernel tick it was first seen worn down, or off its place and
        // still; 0 while it is not.
        std::uint32_t worn_since = 0;
        std::uint32_t still_since = 0;

        KernelServerEntityCreateInfo as_made() const {
            KernelServerEntityCreateInfo info{};
            info.struct_size = sizeof(info);
            info.entity_type = entity_type;
            info.entity_template_id = entity_template_id;
            info.position = home;
            info.rotation = home_rotation;
            return info;
        }
    };

    const ActorTemplateConfig* template_of(const KernelServerEntityState& state) const;
    std::uint8_t carry_out(
        const KernelGameMessage& message,
        std::uint32_t terminal,
        std::uint8_t category,
        std::uint8_t entry,
        std::uint32_t* live,
        std::uint32_t* max_live);
    bool put_item(
        const KernelServerEntityState& terminal,
        const KernelServerEntityState& player,
        std::uint32_t item_template_id);
    bool put_squad(
        const KernelServerEntityState& terminal,
        const TerminalMenuConfig& menu,
        const TerminalEntryConfig& squad);
    // Every living actor in the scene slot x lies in.
    std::vector<KernelServerEntityState> living_in_scene(float x) const;
    bool counts_as_enemy(const KernelServerEntityState& state) const;
    std::uint32_t live_enemies(float x) const;
    void clear_enemies(float x) const;

    KernelHandle* kernel_ = nullptr;
    const GameServerGameplayConfig& config_;
    ManagerAt manager_at_;
    std::map<std::uint32_t, Target> targets_;
    // Turns the next item to another side, so that they do not pile up.
    std::uint32_t items_put_ = 0;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_SRC_TERMINAL_DIRECTOR_H_
