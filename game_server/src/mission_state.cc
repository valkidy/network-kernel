#include "game_server/src/mission_state.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "kernel/src/kernel_api_internal.h"

namespace network_example::game_server {
namespace {

using AltarStatus = GameRuleDirector::AltarStatus;

constexpr std::uint16_t kFullProgress = 1000u;

void put_u8(std::vector<std::uint8_t>* out, std::uint8_t v) { out->push_back(v); }
void put_u16(std::vector<std::uint8_t>* out, std::uint16_t v) {
    for (int k = 0; k < 2; ++k) out->push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}
void put_u32(std::vector<std::uint8_t>* out, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) out->push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}
void put_f32(std::vector<std::uint8_t>* out, float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    put_u32(out, bits);
}

std::uint16_t to_u16(std::uint32_t v) {
    return static_cast<std::uint16_t>(std::min<std::uint32_t>(v, 65535u));
}

std::uint8_t altar_function_id(GameRuleAltarFunction function) {
    switch (function) {
    case GameRuleAltarFunction::kStaff: return GAME_SERVER_ALTAR_FUNCTION_STAFF;
    case GameRuleAltarFunction::kSupplies: return GAME_SERVER_ALTAR_FUNCTION_SUPPLIES;
    case GameRuleAltarFunction::kReveal: return GAME_SERVER_ALTAR_FUNCTION_REVEAL;
    case GameRuleAltarFunction::kNone: break;
    }
    return GAME_SERVER_ALTAR_FUNCTION_NONE;
}

std::uint8_t altar_state_id(const AltarStatus& altar) {
    switch (altar.state) {
    case AltarStatus::State::kDone: return GAME_SERVER_MISSION_OBJECTIVE_DONE;
    case AltarStatus::State::kPaused: return GAME_SERVER_MISSION_OBJECTIVE_HOLD_PAUSED;
    case AltarStatus::State::kUnlocking:
        return altar.unlock == GameRuleUnlockType::kGuards ? GAME_SERVER_MISSION_OBJECTIVE_GUARDS
            : altar.unlock == GameRuleUnlockType::kWait    ? GAME_SERVER_MISSION_OBJECTIVE_WAITING
                                                           : GAME_SERVER_MISSION_OBJECTIVE_HOLDING;
    case AltarStatus::State::kOpen: break;
    }
    return GAME_SERVER_MISSION_OBJECTIVE_OPEN;
}

std::uint8_t altar_unlock_id(GameRuleUnlockType unlock) {
    switch (unlock) {
    case GameRuleUnlockType::kHold: return GAME_SERVER_ALTAR_UNLOCK_HOLD;
    case GameRuleUnlockType::kGuards: return GAME_SERVER_ALTAR_UNLOCK_GUARDS;
    case GameRuleUnlockType::kWait: return GAME_SERVER_ALTAR_UNLOCK_WAIT;
    case GameRuleUnlockType::kInstant: break;
    }
    return GAME_SERVER_ALTAR_UNLOCK_INSTANT;
}

}  // namespace

MissionState describe_mission(KernelHandle* kernel, const GameRuleDirector& director) {
    MissionState mission;
    const float tick_seconds = Kernel_GetFixedDeltaSeconds(kernel);
    // Rounded up, but not for the tick length's own rounding: 1350 ticks are
    // 45 s, not 45.1.
    const auto tenths = [&](std::uint32_t ticks) {
        return static_cast<std::uint16_t>(
            std::min(65535.0f, std::ceil(static_cast<float>(ticks) * tick_seconds * 10.0f - 0.01f)));
    };
    // Where it stands while it is there; `placed`, and no net id, once gone.
    const auto stand = [&](std::uint32_t net_id, const KernelVec3& placed,
                           MissionObjectiveState* out, KernelServerEntityState* state) {
        *state = KernelServerEntityState{};
        state->struct_size = sizeof(*state);
        const bool there = net_id != 0u &&
            Kernel_ServerGetEntityState(kernel, net_id, state) && state->valid != 0u;
        out->net_id = there ? net_id : 0u;
        out->position = there ? state->position : placed;
        return there;
    };
    const auto raise = [&](std::uint8_t phase) { mission.phase = std::max(mission.phase, phase); };

    std::uint32_t countdown_ticks = 0;
    bool countdown_active = false;
    const std::vector<AltarStatus> altars = director.altars();
    auto next_altar = altars.begin();
    for (std::size_t r = 0; r < director.rules().size(); ++r) {
        const GameRuleConfig& rule = director.rules()[r];
        const GameRuleDirector::RuleRuntime& runtime = director.runtimes()[r];
        for (std::size_t n = 0; n < runtime.node_states.size(); ++n) {
            const GameRuleNodeConfig& node = rule.nodes[n];
            const bool active = runtime.node_states[n] == GameRuleNodeState::kActive;
            if (runtime.node_states[n] == GameRuleNodeState::kInactive) continue;
            if (node.condition_type == GameRuleConditionType::kCountdown) {
                if (active) {
                    raise(GAME_SERVER_MISSION_PHASE_COUNTDOWN);
                    countdown_ticks = runtime.countdown_ticks[n];
                    countdown_active = true;
                }
                continue;
            }
            MissionObjectiveState objective;
            KernelServerEntityState entity{};
            if (node.condition_type == GameRuleConditionType::kGroupActivated) {
                // altars() is these nodes, in this order.
                const AltarStatus& altar = *next_altar++;
                if (!node.has_spawn_effect) continue;
                if (active) raise(GAME_SERVER_MISSION_PHASE_ALTARS);
                objective.kind = GAME_SERVER_MISSION_OBJECTIVE_ALTAR;
                objective.state = altar_state_id(altar);
                objective.function = altar_function_id(altar.function);
                objective.unlock = altar_unlock_id(altar.unlock);
                objective.flags = static_cast<std::uint8_t>(
                    (altar.marked ? GAME_SERVER_MISSION_OBJECTIVE_FLAG_MARKED : 0u) |
                    (altar.is_boss_altar ? GAME_SERVER_MISSION_OBJECTIVE_FLAG_BOSS : 0u));
                (void)stand(altar.net_id, node.spawn.position, &objective, &entity);
                // Full only once it is done.
                const bool done = altar.state == AltarStatus::State::kDone;
                objective.max_hp = kFullProgress;
                objective.hp = done ? kFullProgress
                    : static_cast<std::uint16_t>(std::clamp(
                          altar.progress * static_cast<float>(kFullProgress), 0.0f,
                          static_cast<float>(kFullProgress - 1u)));
                const bool open = altar.state == AltarStatus::State::kOpen;
                if (altar.unlock == GameRuleUnlockType::kHold || altar.unlock == GameRuleUnlockType::kWait) {
                    objective.total = tenths(
                        altar.unlock == GameRuleUnlockType::kWait ? node.wait_ticks : node.hold_ticks);
                    objective.left = open ? objective.total : done ? 0u : tenths(altar.ticks_left);
                } else if (altar.unlock == GameRuleUnlockType::kGuards) {
                    objective.total = to_u16(altar.guards_total);
                    objective.left = to_u16(altar.guards_left);
                    objective.guard_kind = altar.guard_kind;
                }
                for (const std::uint32_t guard : altar.guard_net_ids) {
                    mission.guards.push_back({mission.objectives.size(), guard});
                }
            } else {
                if (!node.has_spawn_effect) continue;
                // One entry a group, its first member.
                std::uint32_t net_id = 0;
                for (const GameRuleDirector::GroupRuntime& group : runtime.groups) {
                    if (group.group_id == node.condition_group_id && !group.member_net_ids.empty()) {
                        net_id = group.member_net_ids.front();
                    }
                }
                if (active) raise(GAME_SERVER_MISSION_PHASE_BOSS);
                objective.kind = GAME_SERVER_MISSION_OBJECTIVE_KILL;
                objective.state = active ? GAME_SERVER_MISSION_OBJECTIVE_OPEN : GAME_SERVER_MISSION_OBJECTIVE_DONE;
                if (stand(net_id, node.spawn.position, &objective, &entity)) {
                    objective.hp = entity.hp;
                    objective.max_hp = entity.max_hp;
                }
            }
            mission.objectives.push_back(objective);
        }
    }
    // A boss node's boss (the king altar, R3): a kill objective of its own
    // once it is out, beside its altar's.
    std::uint32_t boss_ticks_left = 0;
    for (const GameRuleDirector::BossFight& fight : director.boss_fights()) {
        if (fight.state == GameRuleDirector::BossState::kNone) continue;
        if (fight.in_progress()) {
            raise(GAME_SERVER_MISSION_PHASE_BOSS);
            boss_ticks_left = std::max(boss_ticks_left, fight.ticks_left);
        }
        KernelVec3 placed{};
        for (const GameRuleNodeConfig& node : director.rules()[fight.rule].nodes) {
            if (node.node_id == fight.node_id) placed = node.spawn.position;
        }
        MissionObjectiveState objective;
        objective.kind = GAME_SERVER_MISSION_OBJECTIVE_KILL;
        objective.state = GameRuleDirector::mission_objective_state(fight);
        objective.flags = GAME_SERVER_MISSION_OBJECTIVE_FLAG_BOSS;
        KernelServerEntityState entity{};
        if (stand(fight.in_progress() ? fight.net_id : 0u, placed, &objective, &entity)) {
            objective.hp = entity.hp;
            objective.max_hp = entity.max_hp;
        }
        mission.objectives.push_back(objective);
    }
    mission.countdown_ms = static_cast<std::uint32_t>(
        static_cast<float>(countdown_active ? countdown_ticks : boss_ticks_left) * tick_seconds * 1000.0f);
    return mission;
}

std::vector<std::uint8_t> encode_mission_state(const MissionState& mission, std::size_t* out_dropped) {
    constexpr std::size_t kRoom = KERNEL_MAX_GAME_MESSAGE_BYTES - kMissionStateHeaderBytes;
    constexpr std::size_t kMostObjectives = kRoom / kMissionObjectiveBytes;
    std::vector<std::uint8_t> kept(mission.objectives.size(), 1u);
    std::size_t objective_count = kept.size();
    // The boss's own go last of all: from the end, everything else first.
    for (const bool boss_too : {false, true}) {
        for (std::size_t k = kept.size(); k-- > 0u && objective_count > kMostObjectives;) {
            const bool boss = (mission.objectives[k].flags & GAME_SERVER_MISSION_OBJECTIVE_FLAG_BOSS) != 0u;
            if (kept[k] == 0u || boss != boss_too) continue;
            kept[k] = 0u;
            --objective_count;
        }
    }
    const std::size_t most_guards =
        std::min<std::size_t>((kRoom - objective_count * kMissionObjectiveBytes) / kMissionGuardBytes, 255u);

    std::vector<std::uint8_t> guards;
    std::size_t guard_count = 0;
    for (const MissionGuardState& guard : mission.guards) {
        if (guard_count == most_guards) break;
        if (kept[guard.altar] == 0u) continue;
        put_u8(&guards, static_cast<std::uint8_t>(std::count(
            kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(guard.altar), std::uint8_t{1})));
        put_u32(&guards, guard.net_id);
        ++guard_count;
    }

    std::vector<std::uint8_t> out;
    out.reserve(KERNEL_MAX_GAME_MESSAGE_BYTES);
    put_u8(&out, GAME_SERVER_MISSION_STATE_VERSION);
    put_u8(&out, mission.phase);
    put_u32(&out, mission.elapsed_ms);
    put_u32(&out, mission.countdown_ms);
    put_u32(&out, static_cast<std::uint32_t>(mission.remaining_revives));
    put_u8(&out, static_cast<std::uint8_t>(objective_count));
    put_u8(&out, static_cast<std::uint8_t>(guard_count));
    for (std::size_t k = 0; k < kept.size(); ++k) {
        if (kept[k] == 0u) continue;
        const MissionObjectiveState& objective = mission.objectives[k];
        put_u8(&out, objective.kind);
        put_u8(&out, objective.state);
        put_u8(&out, objective.function);
        put_u8(&out, objective.unlock);
        put_u8(&out, objective.flags);
        put_u32(&out, objective.net_id);
        put_f32(&out, objective.position.x);
        put_f32(&out, objective.position.y);
        put_f32(&out, objective.position.z);
        put_u16(&out, objective.hp);
        put_u16(&out, objective.max_hp);
        put_u16(&out, objective.left);
        put_u16(&out, objective.total);
        put_u32(&out, objective.guard_kind);
    }
    out.insert(out.end(), guards.begin(), guards.end());
    if (out_dropped != nullptr) {
        *out_dropped = mission.objectives.size() - objective_count + mission.guards.size() - guard_count;
    }
    return out;
}

}  // namespace network_example::game_server
