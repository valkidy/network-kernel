// The snowguy on his unicycle (docs/WORK_ITEMS_20270102.md section 4) in the test
// level: he comes out of the mob terminal seated, rides round the player and
// throws from the saddle with the unicycle stood still and turned to them; only
// the unicycle's health throws him; he lies there, fights on foot, and makes
// himself another; his own throws leave the two of them alone; and it does not
// outlive him.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "game_server/tests/test_level_harness.h"

namespace {

constexpr std::uint32_t kWheel = 243u;
constexpr std::uint32_t kSnowguy = 50u;
constexpr std::uint32_t kUnicycle = 51u;
constexpr std::uint32_t kWarrior = 29u;
constexpr std::uint32_t kWheelAction = 4179u;
constexpr std::uint32_t kBlockAction = 4180u;
constexpr std::uint32_t kUnicycleAction = 4181u;
constexpr float kSeat = 1.20f;
constexpr float kPi = 3.14159265f;

float flat(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

void run(std::uint16_t port) {
    g_snapshot_rate = 15u;
    World world;
    start_server(&world, port);
    Follower a{"client A", join(&world, port, world.bundle_bytes), true};
    a.bundle = &world.bundle_bytes;
    world.followers.push_back(&a);
    const std::uint32_t player = player_of(a.kernel);
    const gs::SceneBounds level = gs::scene_slot_bounds(1u);
    const KernelVec3 centre = gs::scene_slot_offset(1u);
    KernelHandle* const server = world.server_kernel;
    const auto ticks = [&](int count) { for (int k = 0; k < count; ++k) world.frame(); };
    const auto at = [&](float x, float y, float z) { return KernelVec3{centre.x + x, y, centre.z + z}; };

    const std::uint8_t pick[2] = {static_cast<std::uint8_t>(kTestLevel), 0u};
    require(world.run_until([&] { return a.state.received; }, 5.0));
    require(Kernel_SendGameMessage(a.kernel, GAME_SERVER_MESSAGE_SCENE_SELECT, pick, 2u));
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    world.teleport(player, a.state.gate);
    require(world.run_until([&] { return level.contains(world.state_of(player).position.x); }, 5.0));
    ticks(30);

    const auto all_of = [&](std::uint16_t type) {
        std::vector<KernelServerEntityState> states(1024);
        for (auto& s : states) s.struct_size = sizeof(s);
        states.resize(Kernel_ServerQueryEntities(server, type, states.data(), 1024u));
        return states;
    };
    const auto make = [&](std::uint16_t type, std::uint32_t template_id, const KernelVec3& where, float yaw) {
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        info.entity_type = type;
        info.entity_template_id = template_id;
        info.position = where;
        info.rotation = KernelQuat{0.0f, std::sin(0.5f * yaw), 0.0f, std::cos(0.5f * yaw)};
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(server, &info, &net_id));
        return net_id;
    };
    const auto remove = [&](std::uint32_t net_id) {
        return Kernel_ServerDestroyEntity(server, net_id, KernelDespawnReason_Destroyed);
    };
    const auto alive = [&](std::uint32_t net_id) {
        KernelServerEntityState s{};
        s.struct_size = sizeof(s);
        return Kernel_ServerGetEntityState(server, net_id, &s);
    };

    const auto one = [&](std::uint32_t template_id) -> std::uint32_t {
        for (const auto& s : all_of(KernelEntityType_Actor)) {
            if (s.entity_template_id == template_id && s.hp != 0u) return s.net_id;
        }
        return 0u;
    };
    const auto heal = [&] {
        require(Kernel_ServerSetEntityHealth(server, player, world.state_of(player).max_hp));
    };
    const auto casting = [&](std::uint32_t who) -> std::uint32_t {
        const KernelActionRuntimeView action = world.state_of(who).action;
        return action.phase == KernelActionPhase_None ? 0u : action.action_template_id;
    };
    // An agent without a rig faces -x: how far off `to` it looks.
    const auto off_target = [&](std::uint32_t who, const KernelVec3& to) {
        const KernelServerEntityState s = world.state_of(who);
        const double yaw = 2.0 * std::atan2(s.rotation.y, s.rotation.w);
        const double want = std::atan2(to.z - s.position.z, -(to.x - s.position.x));
        return std::fabs(std::remainder(yaw - want, 2.0 * kPi)) * 180.0 / kPi;
    };

    // ---- Out of the terminal, seated.
    auto props = all_of(KernelEntityType_Prop);
    const auto terminal = std::find_if(props.begin(), props.end(), [&](const auto& s) {
        return s.entity_template_id == 245u && level.contains(s.position.x);
    });
    require(terminal != props.end());
    world.teleport(player, KernelVec3{terminal->position.x, 0.05f, terminal->position.z - 2.0f});
    ticks(6);
    const std::uint32_t id = terminal->net_id;
    const std::uint8_t body[6] = {static_cast<std::uint8_t>(id), static_cast<std::uint8_t>(id >> 8),
        static_cast<std::uint8_t>(id >> 16), static_cast<std::uint8_t>(id >> 24), 1u, 3u};
    require(Kernel_SendGameMessage(a.kernel, GAME_SERVER_MESSAGE_TERMINAL_SELECT, body, 6u));
    require(world.run_until([&] { return !a.results.empty(); }, 5.0));
    require(a.results.back().result == GAME_SERVER_TERMINAL_RESULT_OK);
    ticks(5);
    const std::uint32_t boss = one(kSnowguy);
    std::uint32_t unicycle = one(kUnicycle);
    require(boss != 0u && unicycle != 0u);
    const auto seated = [&] {
        const KernelServerEntityState rider = world.state_of(boss);
        if (rider.carrier_entity_id == 0u) return false;
        const KernelServerEntityState mount = world.state_of(rider.carrier_entity_id);
        return flat(rider.position, mount.position) < 0.01f &&
            std::fabs(rider.position.y - mount.position.y - kSeat) < 0.01f;
    };
    require(seated() && world.state_of(boss).carrier_entity_id == unicycle);
    require(world.state_of(unicycle).hp == 1800u && world.state_of(boss).hp == 6000u);

    // ---- He rides round the player and throws both from the saddle: the
    // unicycle stands for the wind-up, and looks at them when it leaves.
    world.teleport(player, at(0.0f, 0.05f, 0.0f));
    {
        float ridden = 0.0f;
        KernelVec3 was = world.state_of(unicycle).position;
        int blocks = 0;
        int wheels = 0;
        std::uint32_t last = 0;
        std::uint32_t since = 0;
        KernelVec3 stood{};
        double worst_off = 0.0;
        float worst_step = 0.0f;
        require(world.run_until([&] {
            heal();
            require(seated());
            const KernelVec3 now = world.state_of(unicycle).position;
            ridden += flat(now, was);
            was = now;
            const std::uint32_t cast = casting(boss);
            require(cast != kUnicycleAction);
            if (cast != 0u && last == 0u) {
                since = Kernel_GetCurrentTick(server);
            } else if (cast != 0u) {
                const std::uint32_t age = Kernel_GetCurrentTick(server) - since;
                if (age == 4u) stood = now;
                if (age > 4u) worst_step = std::max(worst_step, flat(now, stood));
                const std::uint32_t windup = cast == kWheelAction ? 30u : 75u;
                if (age == windup) worst_off = std::max(worst_off, off_target(unicycle, world.state_of(player).position));
            } else if (last != 0u) {
                (last == kWheelAction ? wheels : blocks) += 1;
            }
            last = cast;
            return blocks >= 3 && wheels >= 2;
        }, 60.0));
        std::printf("in the saddle: %.0f m ridden, %d blocks, %d wheels; stood still to %.2f m, "
                    "at most %.1f deg off its target as they left\n", ridden, blocks, wheels, worst_step, worst_off);
        require(ridden > 40.0f);
        require(worst_step < 0.3f && worst_off < 8.0);
        require(world.state_of(boss).hp == 6000u && world.state_of(unicycle).hp == 1800u);
    }
    for (const auto& s : all_of(KernelEntityType_Prop)) {
        if (s.entity_template_id == kWheel) require(remove(s.net_id));
    }

    // ---- A wheel through the two of them does nothing; through a warrior, 60.
    {
        world.game_server_ticks = false;
        const std::uint32_t warrior = make(KernelEntityType_Actor, kWarrior, at(-30.0f, 0.05f, -30.0f), 0.0f);
        ticks(3);
        const std::uint16_t hp = world.state_of(warrior).hp;
        for (const std::uint32_t target : {unicycle, warrior}) {
            const std::uint32_t wheel = make(KernelEntityType_Prop, kWheel, world.state_of(target).position, 0.0f);
            ticks(5);
            require(remove(wheel));
        }
        std::printf("its own wheel: boss %u, unicycle %u, a warrior %u -> %u\n", world.state_of(boss).hp,
            world.state_of(unicycle).hp, hp, world.state_of(warrior).hp);
        require(hp - world.state_of(warrior).hp == 60);
        require(world.state_of(boss).hp == 6000u && world.state_of(unicycle).hp == 1800u && seated());
        require(remove(warrior));
    }

    // ---- Nothing but its last health throws him.
    {
        world.game_server_ticks = true;
        for (const std::uint32_t status : {1007u, 1008u, 1009u}) {
            (void)Kernel_ServerApplyStatusEffect(server, unicycle, status, 0u);
            (void)Kernel_ServerApplyStatusEffect(server, boss, status, 0u);
            ticks(10);
            require(seated());
        }
        require(Kernel_ServerSetEntityHealth(server, unicycle, 1u));
        for (int k = 0; k < 60; ++k) {
            heal();
            world.frame();
            require(seated());
        }
    }

    // ---- Then it is gone, he lies there for 90 ticks, fights on foot, and is on
    // another one 20 to 30 s after (and the 1.5 s it takes him).
    for (int round = 0; round < 2; ++round) {
        // The second time with a block over his head: it is not thrown.
        if (round == 1) {
            require(world.run_until([&] { heal(); return casting(boss) == 0u; }, 10.0));
            require(world.run_until([&] { heal(); return casting(boss) == kBlockAction; }, 20.0));
            ticks(70);
        }
        std::size_t flying = 0;
        for (const auto& s : all_of(KernelEntityType_Projectile)) flying += s.net_id != 0u;
        require(Kernel_ServerSetEntityHealth(server, unicycle, 0u));
        const std::uint32_t thrown = Kernel_GetCurrentTick(server);
        ticks(3);
        for (int k = 0; k < 20; ++k) {
            world.frame();
            require(all_of(KernelEntityType_Projectile).size() <= flying && casting(boss) == 0u);
        }
        const KernelServerEntityState down = world.state_of(boss);
        require(down.carrier_entity_id == 0u && down.position.y < 0.3f);
        require(!alive(unicycle) || world.state_of(unicycle).hp == 0u);
        std::uint32_t acted = 0;
        int throws = 0;
        std::uint32_t last = 0;
        std::uint32_t began = 0;
        KernelVec3 from{};
        require(world.run_until([&] {
            heal();
            const std::uint32_t cast = casting(boss);
            if (cast != 0u && acted == 0u) acted = Kernel_GetCurrentTick(server) - thrown;
            throws += cast != last && (cast == kWheelAction || cast == kBlockAction);
            if (cast == kUnicycleAction && last != cast) {
                began = Kernel_GetCurrentTick(server);
                from = world.state_of(boss).position;
            }
            last = cast;
            return world.state_of(boss).carrier_entity_id != 0u;
        }, 45.0));
        const std::uint32_t mounted = Kernel_GetCurrentTick(server);
        std::printf("thrown %u: down to tick %u, %d throws on foot, began another after %u ticks, on it %u later, %.2f m from where he stood\n",
            round + 1, acted, throws, began - thrown, mounted - began, flat(world.state_of(boss).position, from));
        require(acted >= 90u && throws >= 2);
        require(began - thrown >= 600u && began - thrown <= 1050u);
        require(mounted - began >= 45u && mounted - began <= 49u);
        require(flat(world.state_of(boss).position, from) < 0.3f);
        unicycle = one(kUnicycle);
        require(unicycle != 0u && seated() && world.state_of(unicycle).hp == 1800u);
        ticks(30);
        require(seated());
    }

    // ---- His own block, back off a pillar (34, 2) and through the unicycle.
    {
        world.game_server_ticks = false;  // and his AI's inputs stay behind these
        std::uint32_t sequence = 1000000;
        // An agent rolls on until it is told otherwise, and off the floor in the end.
        const auto hold = [&](std::uint32_t at) {
            KernelPlayerInput still{};
            still.input_seq = at;
            still.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
            require(Kernel_ServerEnqueueEntityInput(server, KernelCommandSource_AI, unicycle, &still));
        };
        // What he threw before is gone, and he is between two throws.
        require(world.run_until([&] {
            hold(++sequence);
            return all_of(KernelEntityType_Projectile).empty() && casting(boss) == 0u;
        }, 15.0));
        world.teleport(unicycle, at(29.0f, 0.05f, 2.0f));
        KernelServerEntityState block{};
        for (int k = 0; k < 200 && block.net_id == 0u; ++k) {
            KernelPlayerInput input{};
            input.input_seq = sequence++;
            input.aim_dir = KernelVec3{0.707f, -0.707f, 0.0f};
            input.selected_weapon = 158u;
            const KernelServerEntityState state = world.state_of(boss);
            if (state.action.phase != KernelActionPhase_None) {
                input.action_input = KernelActionInput{state.action.action_instance_id, 1u, 0u, 0u};
            } else if (k > 5) {
                input.action_intent = KernelActionIntent{900000u, KernelActionBinding_PrimaryFire, 0u, 0u};
                input.action_input = KernelActionInput{900000u, 1u, 0u, 0u};
            }
            require(Kernel_ServerEnqueueEntityInput(server, KernelCommandSource_AI, boss, &input));
            hold(sequence);
            world.frame();
            for (const auto& s : all_of(KernelEntityType_Projectile)) {
                if (level.contains(s.position.x)) block = s;
            }
        }
        require(block.net_id != 0u);
        float nearest = 1e9f;
        bool back = false;
        while (alive(block.net_id)) {
            const KernelServerEntityState s = world.state_of(block.net_id);
            back = back || s.velocity.x < -1.0f;
            if (back && s.position.y < 3.0f) {
                nearest = std::min(nearest, flat(s.position, world.state_of(unicycle).position));
            }
            hold(++sequence);
            world.frame();
        }
        std::printf("his own block came back within %.2f m of the unicycle: %u health\n",
            nearest, world.state_of(unicycle).hp);
        require(nearest < 1.0f);
        require(world.state_of(unicycle).hp == 1800u && world.state_of(boss).hp == 6000u && seated());
        world.game_server_ticks = true;
    }

    // ---- It does not outlive him.
    require(Kernel_ServerSetEntityHealth(server, boss, 0u));
    ticks(4);
    require(one(kUnicycle) == 0u && one(kSnowguy) == 0u);
    std::printf("gone with him\n");

    Kernel_Destroy(a.kernel);
    world.server.reset();
    GameServer_ReleaseTerrain(server);
    Kernel_Destroy(server);
}

}  // namespace

int main() {
    run(8257);
    std::printf("snowguy_boss_test passed\n");
    return 0;
}
