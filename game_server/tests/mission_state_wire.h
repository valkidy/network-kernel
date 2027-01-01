// MISSION_STATE as the tests read it (game_server_types.h,
// GAME_SERVER_MISSION_STATE_VERSION 17): the header, the objectives, then the
// guards. Written from the comment there, not from the encoder.
#ifndef GAME_SERVER_TESTS_MISSION_STATE_WIRE_H_
#define GAME_SERVER_TESTS_MISSION_STATE_WIRE_H_

#include <cstdint>
#include <cstring>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "kernel/public/kernel_types.h"

namespace mission_state_wire {

constexpr std::size_t kHeaderBytes = 16u;
constexpr std::size_t kObjectiveBytes = 33u;
constexpr std::size_t kGuardBytes = 5u;

struct Objective {
    std::uint8_t kind = 0;
    std::uint8_t state = 0;
    std::uint8_t function = 0;
    std::uint8_t unlock = 0;
    std::uint8_t flags = 0;
    std::uint32_t net_id = 0;
    KernelVec3 at{};
    std::uint32_t hp = 0;
    std::uint32_t max_hp = 0;
    std::uint32_t left = 0;
    std::uint32_t total = 0;
    std::uint32_t guard_kind = 0;

    bool marked() const { return (flags & GAME_SERVER_MISSION_OBJECTIVE_FLAG_MARKED) != 0u; }
    bool boss() const { return (flags & GAME_SERVER_MISSION_OBJECTIVE_FLAG_BOSS) != 0u; }
};

struct Guard {
    std::uint32_t objective = 0;
    std::uint32_t net_id = 0;
};

struct Mission {
    std::uint8_t phase = 0;
    std::uint32_t elapsed_ms = 0;
    std::uint32_t countdown_ms = 0;
    std::int32_t remaining_revives = 0;
    std::vector<Objective> objectives;
    std::vector<Guard> guards;
};

// False for a body of another version, or of any length but its own.
inline bool read(const std::vector<std::uint8_t>& body, Mission* out) {
    const auto u16 = [&](std::size_t at) {
        return static_cast<std::uint32_t>(body[at] | (body[at + 1u] << 8));
    };
    const auto u32 = [&](std::size_t at) { return u16(at) | (u16(at + 2u) << 16); };
    const auto f32 = [&](std::size_t at) {
        const std::uint32_t bits = u32(at);
        float v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    };
    if (body.size() < kHeaderBytes || body[0] != GAME_SERVER_MISSION_STATE_VERSION ||
        body.size() != kHeaderBytes + body[14] * kObjectiveBytes + body[15] * kGuardBytes) {
        return false;
    }
    *out = Mission{};
    out->phase = body[1];
    out->elapsed_ms = u32(2);
    out->countdown_ms = u32(6);
    out->remaining_revives = static_cast<std::int32_t>(u32(10));
    std::size_t at = kHeaderBytes;
    for (std::uint32_t k = 0; k < body[14]; ++k, at += kObjectiveBytes) {
        Objective o;
        o.kind = body[at];
        o.state = body[at + 1];
        o.function = body[at + 2];
        o.unlock = body[at + 3];
        o.flags = body[at + 4];
        o.net_id = u32(at + 5);
        o.at = KernelVec3{f32(at + 9), f32(at + 13), f32(at + 17)};
        o.hp = u16(at + 21);
        o.max_hp = u16(at + 23);
        o.left = u16(at + 25);
        o.total = u16(at + 27);
        o.guard_kind = u32(at + 29);
        out->objectives.push_back(o);
    }
    for (std::uint32_t k = 0; k < body[15]; ++k, at += kGuardBytes) {
        if (body[at] >= body[14]) return false;
        out->guards.push_back({body[at], u32(at + 1)});
    }
    return true;
}

// The HUD's first line (ALTAR_ADJUSTMENT_PLAN 6), told from the message alone.
enum class MainTask { kFindAltar, kDefeatKing, kFinishCharging, kDefeatKingGateOpen, kLeave };

inline MainTask main_task(const Mission& mission) {
    const Objective* altar = nullptr;
    const Objective* king = nullptr;
    for (const Objective& o : mission.objectives) {
        if (!o.boss()) continue;
        (o.kind == GAME_SERVER_MISSION_OBJECTIVE_ALTAR ? altar : king) = &o;
    }
    // Lit with no king yet: he is on his way.
    const bool king_out = king == nullptr || king->state == GAME_SERVER_MISSION_OBJECTIVE_OPEN;
    if (altar == nullptr || altar->state == GAME_SERVER_MISSION_OBJECTIVE_OPEN) return MainTask::kFindAltar;
    if (altar->state != GAME_SERVER_MISSION_OBJECTIVE_DONE) {
        return king_out ? MainTask::kDefeatKing : MainTask::kFinishCharging;
    }
    return king_out ? MainTask::kDefeatKingGateOpen : MainTask::kLeave;
}

}  // namespace mission_state_wire

#endif  // GAME_SERVER_TESTS_MISSION_STATE_WIRE_H_
