// MISSION_STATE's bytes: what goes in comes out where game_server_types.h says
// it is, the most altars and guards a level can have fit in one message, and
// more than fits is left out whole, never cut.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "game_server/src/mission_state.h"
#include "game_server/tests/mission_state_wire.h"

namespace gs = network_example::game_server;
namespace wire = mission_state_wire;

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

// `altars` altars of `guards` guards each, then the king's altar and the king.
gs::MissionState level(std::size_t altars, std::size_t guards) {
    gs::MissionState mission;
    for (std::size_t k = 0; k < altars; ++k) {
        gs::MissionObjectiveState altar;
        altar.kind = GAME_SERVER_MISSION_OBJECTIVE_ALTAR;
        altar.net_id = static_cast<std::uint32_t>(100u + k);
        mission.objectives.push_back(altar);
        for (std::size_t g = 0; g < guards; ++g) {
            mission.guards.push_back({k, static_cast<std::uint32_t>(1000u + k * 100u + g)});
        }
    }
    gs::MissionObjectiveState king;
    king.flags = GAME_SERVER_MISSION_OBJECTIVE_FLAG_BOSS;
    king.kind = GAME_SERVER_MISSION_OBJECTIVE_ALTAR;
    king.net_id = 900u;
    mission.objectives.push_back(king);
    king.kind = GAME_SERVER_MISSION_OBJECTIVE_KILL;
    king.net_id = 901u;
    mission.objectives.push_back(king);
    return mission;
}

// Sends it through the reader; every guard must still name its own altar.
wire::Mission read_back(const gs::MissionState& mission, std::size_t expected_dropped) {
    std::size_t dropped = 0;
    const std::vector<std::uint8_t> body = gs::encode_mission_state(mission, &dropped);
    std::printf("%zu objectives, %zu guards: %zu bytes, %zu left out\n",
        mission.objectives.size(), mission.guards.size(), body.size(), dropped);
    require(body.size() <= KERNEL_MAX_GAME_MESSAGE_BYTES);
    require(dropped == expected_dropped);
    wire::Mission out;
    require(wire::read(body, &out));
    for (const wire::Guard& guard : out.guards) {
        require(out.objectives[guard.objective].net_id == 100u + (guard.net_id - 1000u) / 100u);
    }
    return out;
}

void every_field_where_it_belongs() {
    gs::MissionState mission;
    mission.phase = GAME_SERVER_MISSION_PHASE_BOSS;
    mission.elapsed_ms = 0x01020304u;
    mission.countdown_ms = 0x05060708u;
    mission.remaining_revives = -1;
    gs::MissionObjectiveState o;
    o.kind = GAME_SERVER_MISSION_OBJECTIVE_ALTAR;
    o.state = GAME_SERVER_MISSION_OBJECTIVE_GUARDS;
    o.function = GAME_SERVER_ALTAR_FUNCTION_REVEAL;
    o.unlock = GAME_SERVER_ALTAR_UNLOCK_GUARDS;
    o.flags = GAME_SERVER_MISSION_OBJECTIVE_FLAG_MARKED;
    o.net_id = 0x11121314u;
    o.position = KernelVec3{1.5f, -2.5f, 3.5f};
    o.hp = 0x2122u;
    o.max_hp = 0x2324u;
    o.left = 0x2526u;
    o.total = 0x2728u;
    o.guard_kind = 0x292a2b2cu;
    mission.objectives.push_back(o);
    mission.guards.push_back({0u, 0x31323334u});
    const std::vector<std::uint8_t> body = gs::encode_mission_state(mission);
    wire::Mission out;
    require(wire::read(body, &out));
    require(out.phase == mission.phase && out.elapsed_ms == mission.elapsed_ms);
    require(out.countdown_ms == mission.countdown_ms && out.remaining_revives == -1);
    require(out.objectives.size() == 1u && out.guards.size() == 1u);
    const wire::Objective& r = out.objectives[0];
    require(r.kind == o.kind && r.state == o.state && r.function == o.function && r.unlock == o.unlock);
    require(r.marked() && !r.boss() && r.net_id == o.net_id);
    require(r.at.x == 1.5f && r.at.y == -2.5f && r.at.z == 3.5f);
    require(r.hp == o.hp && r.max_hp == o.max_hp && r.left == o.left && r.total == o.total);
    require(r.guard_kind == o.guard_kind);
    require(out.guards[0].objective == 0u && out.guards[0].net_id == 0x31323334u);

    // Another version, or a length that is not its own, is refused; and no
    // body of this version has the length a client from before it wanted
    // (14 + 22 for each of byte 13, there the count).
    std::vector<std::uint8_t> other = body;
    other[0] = GAME_SERVER_MISSION_PHASE_BOSS;
    require(!wire::read(other, &out));
    other = body;
    other.pop_back();
    require(!wire::read(other, &out));
    for (const std::int32_t revives : {-1, 0, 12}) {
        mission.remaining_revives = revives;
        const std::vector<std::uint8_t> now = gs::encode_mission_state(mission);
        require(now.size() != 14u + now[13] * 22u);
    }
}

void the_most_a_level_has_fits() {
    // No level: the state that ends a mission.
    require(gs::encode_mission_state(gs::MissionState{}).size() == wire::kHeaderBytes);
    // The plan's most, eight altars, every one of them lit with four guards.
    wire::Mission most = read_back(level(8, 4), 0u);
    require(most.objectives.size() == 10u && most.guards.size() == 32u);
    // Ten objectives and 33 guards, as game_server_types.h promises.
    gs::MissionState full = level(8, 4);
    full.guards.push_back({7u, 1704u});
    require(read_back(full, 0u).guards.size() == 33u);
}

void what_does_not_fit_is_left_out_whole() {
    // Guards go first, the last of them.
    wire::Mission out = read_back(level(8, 5), 7u);
    require(out.objectives.size() == 10u && out.guards.size() == 33u);
    require(out.guards.back().net_id == 1602u);
    // Then altars, the last of them; the king's altar and the king stay.
    out = read_back(level(20, 1), 7u + 20u);
    require(out.objectives.size() == 15u && out.guards.empty());
    require(out.objectives[12].net_id == 112u);
    require(out.objectives[13].net_id == 900u && out.objectives[14].net_id == 901u);
}

}  // namespace

int main() {
    every_field_where_it_belongs();
    the_most_a_level_has_fits();
    what_does_not_fit_is_left_out_whole();
    std::printf("mission_state_test passed\n");
    return 0;
}
