// The test level (docs/WORK_ITEMS_20270102.md section 2), by two real clients of
// a dedicated server: in from the camp's list, both terminals' menus and every
// line on them, the requests the server refuses, the targets that are never
// used up, and home by the exit.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "game_server/tests/test_level_harness.h"

namespace {

void run(std::uint16_t port) {
    World world;
    start_server(&world, port);
    const std::vector<std::uint8_t>& bundle_bytes = world.bundle_bytes;
    const gs::GameServerGameplayConfig& config = world.config;
    gs::GameServer& server = *world.server;


    Follower a{"client A", join(&world, port, bundle_bytes), true};
    a.bundle = &bundle_bytes;
    world.followers.push_back(&a);
    Follower b{"client B", join(&world, port, bundle_bytes), true};
    b.bundle = &bundle_bytes;
    world.followers.push_back(&b);
    const std::uint32_t player_a = player_of(a.kernel);
    const std::uint32_t player_b = player_of(b.kernel);
    const gs::SceneBounds level = gs::scene_slot_bounds(1u);
    const auto ticks = [&](int count) {
        for (int k = 0; k < count; ++k) world.frame();
    };
    const auto both_in_level = [&](bool in) {
        return level.contains(world.state_of(player_a).position.x) == in &&
            level.contains(world.state_of(player_b).position.x) == in;
    };

    // ---- In, from the camp.
    const std::uint8_t pick[2] = {static_cast<std::uint8_t>(kTestLevel), 0u};
    require(world.run_until([&] { return a.state.received && b.state.received; }, 5.0));
    require(Kernel_SendGameMessage(a.kernel, GAME_SERVER_MESSAGE_SCENE_SELECT, pick, 2u));
    require(world.run_until([&] {
        return a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN && b.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN;
    }, 30.0));
    for (const std::uint32_t player : {player_a, player_b}) world.teleport(player, a.state.gate);
    require(world.run_until([&] { return both_in_level(true); }, 5.0));
    ticks(30);
    require(std::fabs(world.state_of(player_a).position.y) < 0.2f);
    std::printf("both in the test level\n");

    const auto of_template = [&](std::uint16_t type, std::uint32_t template_id) {
        std::vector<KernelServerEntityState> states(1024);
        for (auto& s : states) s.struct_size = sizeof(s);
        states.resize(Kernel_ServerQueryEntities(world.server_kernel, type, states.data(), 1024u));
        std::erase_if(states, [&](const KernelServerEntityState& s) {
            return s.entity_template_id != template_id || !level.contains(s.position.x);
        });
        return states;
    };
    const auto one_prop = [&](std::uint32_t template_id) {
        const auto found = of_template(KernelEntityType_Prop, template_id);
        require(found.size() == 1u);
        return found.front();
    };
    const KernelServerEntityState weapons = one_prop(244u);
    const KernelServerEntityState mobs = one_prop(245u);
    const KernelServerEntityState exit = one_prop(247u);
    const auto stand_at = [&](std::uint32_t player, const KernelVec3& at, float back) {
        world.teleport(player, KernelVec3{at.x, at.y + 0.05f, at.z - back});
        ticks(6);
    };
    std::uint64_t next_request = 1;
    const auto activate = [&](Follower& who, std::uint32_t target) {
        KernelGameplayRequest request{};
        request.struct_size = sizeof(request);
        request.request_id = next_request++;
        request.requester_peer = 1u;  // a client fills in its own
        request.instigator_net_id = player_of(who.kernel);
        request.domain_action = KernelDomainAction_Activate;
        request.target_net_id = target;
        request.requested_quantity = 1u;
        require(Kernel_SubmitGameplayRequest(who.kernel, &request));
        KernelGameplayRequestOutcome outcome{};
        outcome.struct_size = sizeof(outcome);
        require(world.run_until([&] { return Kernel_PollGameplayRequestOutcomes(who.kernel, &outcome, 1u) == 1u; }, 5.0));
        if (outcome.status != KernelGameplayRequestStatus_Committed) {
            std::fprintf(stderr, "activation refused, reason %u\n", outcome.rejection_reason);
        }
        require(outcome.status == KernelGameplayRequestStatus_Committed);
    };
    const auto select_raw = [&](Follower& who, const std::vector<std::uint8_t>& body) {
        const std::size_t before = who.results.size();
        require(Kernel_SendGameMessage(who.kernel, GAME_SERVER_MESSAGE_TERMINAL_SELECT, body.data(),
            static_cast<std::uint32_t>(body.size())));
        require(world.run_until([&] { return who.results.size() > before; }, 5.0));
        return who.results.back();
    };
    const auto select = [&](Follower& who, std::uint32_t terminal, std::uint8_t category, std::uint8_t entry) {
        const Result result = select_raw(who, {static_cast<std::uint8_t>(terminal),
            static_cast<std::uint8_t>(terminal >> 8), static_cast<std::uint8_t>(terminal >> 16),
            static_cast<std::uint8_t>(terminal >> 24), category, entry});
        require(result.terminal == terminal && result.category == category && result.entry == entry);
        return result;
    };

    // ---- The weapon terminal: every player staff, each onto the ground by it.
    stand_at(player_a, weapons.position, 2.0f);
    activate(a, weapons.net_id);
    require(world.run_until([&] { return a.menu.whole; }, 5.0));
    require(a.menu.terminal == weapons.net_id && a.menu.max_live == 0u && a.menu.categories.size() == 1u);
    require(!b.menu.whole);  // only who asked
    const auto staffs = a.menu.categories[0].second;
    std::size_t player_staffs = 0;
    for (const gs::ItemTemplateConfig& item : config.item_templates) player_staffs += item.definition.is_weapon != 0u;
    std::printf("%zu staffs offered of %zu weapon items\n", staffs.size(), player_staffs);
    require(staffs.size() == player_staffs);
    for (std::size_t k = 0; k < staffs.size(); ++k) {
        require(staffs[k].kind == GAME_SERVER_TERMINAL_ENTRY_ITEM && staffs[k].units == 0u && staffs[k].name.empty());
        require(select(a, weapons.net_id, 0u, static_cast<std::uint8_t>(k)).result == GAME_SERVER_TERMINAL_RESULT_OK);
        ticks(1);
        const auto lying = of_template(KernelEntityType_Prop, 220u);
        // Sixteen at most lie in one scene (kMaxGroundWeaponsPerScene).
        require(lying.size() == std::min<std::size_t>(k + 1u, 16u));
        require(std::any_of(lying.begin(), lying.end(), [&](const KernelServerEntityState& s) {
            return s.item_template_id == staffs[k].template_id &&
                std::hypot(s.position.x - weapons.position.x, s.position.z - weapons.position.z) < 2.5f;
        }));
    }

    // ---- Refused.
    require(select_raw(a, {1u, 2u, 3u}).result == GAME_SERVER_TERMINAL_RESULT_MALFORMED);
    require(select(a, weapons.net_id, 0u, static_cast<std::uint8_t>(staffs.size())).result ==
        GAME_SERVER_TERMINAL_RESULT_BAD_OPTION);
    require(select(a, weapons.net_id, 1u, 0u).result == GAME_SERVER_TERMINAL_RESULT_BAD_OPTION);
    require(select(a, weapons.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).result == GAME_SERVER_TERMINAL_RESULT_BAD_OPTION);
    require(select(a, exit.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_NOT_A_TERMINAL);
    require(select(a, 0u, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_NOT_A_TERMINAL);
    require(select(a, mobs.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_OUT_OF_RANGE);
    world.teleport(player_b, config.player.spawn_position);  // in the camp
    ticks(6);
    require(select(b, mobs.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_OUT_OF_RANGE);
    stand_at(player_b, mobs.position, 2.0f);
    require(Kernel_ServerSetEntityHealth(world.server_kernel, player_b, 0u));
    ticks(2);
    require(select(b, mobs.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_DEAD);
    require(of_template(KernelEntityType_Actor, 28u).empty());
    KernelServerReviveInfo revive{};
    revive.struct_size = sizeof(revive);
    revive.net_id = player_b;
    require(Kernel_ServerReviveEntity(world.server_kernel, &revive));
    require(server.remaining_revives() == -1);
    std::printf("refusals hold\n");

    // ---- The mob terminal, by the player who does not own the party: every
    // line of both lists.
    stand_at(player_a, KernelVec3{level.min_x + (level.max_x - level.min_x) * 0.5f - 45.0f, 0.0f, 45.0f}, 0.0f);
    const auto at_mobs = [&] { stand_at(player_b, mobs.position, 2.0f); };
    at_mobs();
    activate(b, mobs.net_id);
    require(world.run_until([&] { return b.menu.whole; }, 5.0));
    require(b.menu.max_live == 24u && b.menu.live == 0u && b.menu.categories.size() == 2u && b.menu.parts >= 2u);
    require(b.menu.categories[0].first == "Patrols" && b.menu.categories[1].first == "Bosses");
    const auto agents = [&] {
        std::vector<KernelServerEntityState> out;
        for (const auto& s : world.actors()) {
            if (s.actor_type == KernelActorType_Agent && level.contains(s.position.x) && s.entity_template_id != 52u) out.push_back(s);
        }
        return out;
    };
    for (std::uint8_t c = 0; c < 2u; ++c) {
        for (std::size_t e = 0; e < b.menu.categories[c].second.size(); ++e) {
            const Menu::Entry& entry = b.menu.categories[c].second[e];
            require(entry.kind == GAME_SERVER_TERMINAL_ENTRY_SQUAD && !entry.name.empty());
            const Result result = select(b, mobs.net_id, c, static_cast<std::uint8_t>(e));
            require(result.result == GAME_SERVER_TERMINAL_RESULT_OK);
            require(result.live == entry.units && result.max_live == 24u);
            ticks(5);
            const auto out = agents();
            require(out.size() == entry.units);
            std::size_t riders = 0;
            for (const auto& s : out) {
                riders += s.carrier_entity_id != 0u;
                require(std::hypot(s.position.x - mobs.position.x, s.position.z - (mobs.position.z + 36.0f)) < 12.0f);
            }
            // The snowguy comes on his unicycle.
            require(riders == (entry.name.find("Mounted") == std::string::npos &&
                                       entry.name.find("Snowguy") == std::string::npos ? 0u : entry.units / 2u));
            require(select(b, mobs.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).live == 0u);
            ticks(2);
            require(agents().empty());
            std::printf("  %s: %u\n", entry.name.c_str(), entry.units);
        }
    }
    require(of_template(KernelEntityType_Actor, 52u).size() == 1u);  // the dummy is not an enemy to clear

    // ---- The cap, with requests arriving together.
    const auto six = std::find_if(b.menu.categories[0].second.begin(), b.menu.categories[0].second.end(),
        [](const Menu::Entry& e) { return e.name == "Gingerbread x6"; });
    require(six != b.menu.categories[0].second.end());
    const auto six_at = static_cast<std::uint8_t>(six - b.menu.categories[0].second.begin());
    b.results.clear();
    for (int k = 0; k < 5; ++k) {
        const std::uint8_t body[6] = {static_cast<std::uint8_t>(mobs.net_id), static_cast<std::uint8_t>(mobs.net_id >> 8),
            static_cast<std::uint8_t>(mobs.net_id >> 16), static_cast<std::uint8_t>(mobs.net_id >> 24), 0u, six_at};
        require(Kernel_SendGameMessage(b.kernel, GAME_SERVER_MESSAGE_TERMINAL_SELECT, body, 6u));
    }
    require(world.run_until([&] { return b.results.size() == 5u; }, 5.0));
    for (int k = 0; k < 4; ++k) require(b.results[k].result == GAME_SERVER_TERMINAL_RESULT_OK);
    require(b.results[4].result == GAME_SERVER_TERMINAL_RESULT_TOO_MANY_ENEMIES && b.results[4].live == 24u);
    auto crowd = agents();
    require(crowd.size() == 24u);
    for (std::size_t i = 0; i < crowd.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            require(std::hypot(crowd[i].position.x - crowd[j].position.x, crowd[i].position.z - crowd[j].position.z) > 1.5f);
        }
    }
    require(select(b, mobs.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).live == 0u);
    std::printf("the cap holds at 24\n");

    // ---- They wait where they are put, and fight who comes near.
    require(select(b, mobs.net_id, 0u, 1u).result == GAME_SERVER_TERMINAL_RESULT_OK);
    ticks(60);
    const KernelServerEntityState warrior = agents().at(0);
    require(std::hypot(warrior.position.x - mobs.position.x, warrior.position.z - mobs.position.z - 36.0f) < 1.0f);
    world.teleport(player_b, KernelVec3{warrior.position.x, 0.05f, warrior.position.z - 8.0f});
    const std::uint16_t whole_hp = world.state_of(player_b).hp;
    require(world.run_until([&] { return world.state_of(player_b).hp < whole_hp; }, 20.0));
    at_mobs();
    require(select(b, mobs.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).live == 0u);
    std::printf("a warrior waited, then fought\n");

    // ---- The targets: statuses take, nothing finishes them, and they refill.
    const auto boards = of_template(KernelEntityType_Prop, 246u);
    require(boards.size() == 3u);
    const KernelServerEntityState dummy = of_template(KernelEntityType_Actor, 52u).at(0);
    for (const std::uint32_t target : {boards[0].net_id, dummy.net_id}) {
        require(Kernel_ServerSetEntityHealth(world.server_kernel, target, 23u));
        require(Kernel_ServerApplyStatusEffect(world.server_kernel, target, 1001u, 0u));  // burn, 5 every 15 ticks
        ticks(18);
        require(world.state_of(target).hp == 20u);  // 5 off would be 18: the last 1% is held
        ticks(10);
        require(world.state_of(target).hp == 20u);
        ticks(30);
        const std::uint16_t refilled = world.state_of(target).hp;
        require(refilled > 1900u && refilled <= 2000u);
        ticks(120);
    }
    world.teleport(dummy.net_id, KernelVec3{dummy.position.x + 5.0f, 0.05f, dummy.position.z});
    ticks(60);
    require(world.state_of(dummy.net_id).position.x > dummy.position.x + 4.0f);
    ticks(60);
    const auto off_home = [&] {
        const KernelServerEntityState now = world.state_of(dummy.net_id);
        return std::hypot(now.position.x - dummy.position.x, now.position.z - dummy.position.z);
    };
    require(off_home() < 0.1f);
    // Thrown out of the map, another stands in its place.
    world.teleport(dummy.net_id, KernelVec3{dummy.position.x, -30.0f, dummy.position.z});
    require(world.run_until([&] {
        const auto standing = of_template(KernelEntityType_Actor, 52u);
        return standing.size() == 1u && standing[0].net_id != dummy.net_id && standing[0].hp == 2000u &&
            std::hypot(standing[0].position.x - dummy.position.x, standing[0].position.z - dummy.position.z) < 0.1f;
    }, 10.0));
    std::printf("the targets hold, refill and come back\n");

    // ---- No wall stands at the edge, but a player walks no further.
    const float middle = dummy.position.x + 40.0f;
    world.teleport(player_b, KernelVec3{middle - 50.0f, 0.05f, 0.0f});
    std::uint32_t sequence = 100000;
    const float from = world.state_of(player_b).position.x;
    world.run_until([&] {
        KernelPlayerInput input{};
        input.input_seq = sequence++;
        input.move = KernelVec2{-1.0f, 0.0f};
        input.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
        Kernel_SubmitPlayerInput(b.kernel, 1, &input);
        return false;
    }, 4.0);
    const KernelVec3 edge = world.state_of(player_b).position;
    std::printf("walked from %.2f to %.2f, y %.2f\n", from - middle, edge.x - middle, edge.y);
    require(edge.x < from - 2.5f && edge.x > middle - 54.0f && edge.y > -0.2f);

    // ---- Home by the exit, which anyone may open.
    require(a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN);
    stand_at(player_b, exit.position, -2.0f);
    activate(b, exit.net_id);
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_RETURN_OPEN; }, 5.0));
    for (const std::uint32_t player : {player_a, player_b}) world.teleport(player, a.state.gate);
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 10.0));
    require(both_in_level(false) && a.state.outcome == GAME_SERVER_SCENE_OUTCOME_COMPLETED);

    // And in again: the exit asks afresh.
    require(Kernel_SendGameMessage(a.kernel, GAME_SERVER_MESSAGE_SCENE_SELECT, pick, 2u));
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    for (const std::uint32_t player : {player_a, player_b}) world.teleport(player, a.state.gate);
    require(world.run_until([&] { return both_in_level(true); }, 5.0));
    ticks(60);
    require(server.scene_flow() == GAME_SERVER_SCENE_FLOW_GATE_OPEN);
    require(of_template(KernelEntityType_Prop, 246u).size() == 3u);
    require(of_template(KernelEntityType_Actor, 52u).size() == 1u);

    for (KernelHandle* client : world.clients) {
        GameServer_ReleaseTerrain(client);
        Kernel_Destroy(client);
    }
    world.server.reset();
    GameServer_ReleaseTerrain(world.server_kernel);
    Kernel_Destroy(world.server_kernel);
}

}  // namespace

int main() {
    // A port of its own (test-port-collisions).
    run(8254);
    std::printf("test_level_test passed\n");
    return 0;
}
