// The snowguy's two thrown things (docs/WORK_ITEMS_20270102.md section 4) in the
// test level, with a real client: the ice wheel's path, life, health and what it
// runs into, the ice block's hops and its third contact, and both thrown by an
// agent of the mob terminal's. Prints what the client's picture is off by and
// what a tick costs; those are measurements, not requirements.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <tuple>
#include <optional>
#include <string>
#include <vector>

#include "game_server/tests/test_level_harness.h"

namespace {

constexpr std::uint32_t kWheel = 243u;
constexpr std::uint32_t kSnowguy = 50u;
constexpr std::uint32_t kUnicycle = 51u;
constexpr std::uint32_t kWarrior = 29u;
constexpr std::uint32_t kWheelThrow = 103u;
constexpr std::uint32_t kBlock = 104u;
constexpr std::uint32_t kWheelWeapon = 157u;
constexpr std::uint32_t kBlockWeapon = 158u;
constexpr float kPi = 3.14159265f;

float length(const KernelVec3& a, const KernelVec3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}
float flat(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

// How far the client's picture of one thing is from the server's: from where it
// is now, and from the line it has been along lately (the picture is late, so
// only the second is a picture of something that never was).
struct Picture {
    std::vector<KernelVec3> line;
    float worst_now = 0.0f;
    float worst_off_line = 0.0f;
    double sum_off_line = 0.0;
    int seen = 0;

    void take(const KernelVec3& server, const std::optional<KernelVec3>& client) {
        line.push_back(server);
        if (!client.has_value() || line.size() < 3u) return;
        float best = 1e9f;
        for (std::size_t k = line.size() > 20u ? line.size() - 20u : 1u; k < line.size(); ++k) {
            const KernelVec3& a = line[k - 1u];
            const KernelVec3& b = line[k];
            const KernelVec3 d{b.x - a.x, b.y - a.y, b.z - a.z};
            const float dd = d.x * d.x + d.y * d.y + d.z * d.z;
            const float t = dd == 0.0f ? 0.0f
                : std::clamp(((client->x - a.x) * d.x + (client->y - a.y) * d.y + (client->z - a.z) * d.z) / dd, 0.0f, 1.0f);
            best = std::min(best, length(*client, KernelVec3{a.x + d.x * t, a.y + d.y * t, a.z + d.z * t}));
        }
        worst_now = std::max(worst_now, length(server, *client));
        worst_off_line = std::max(worst_off_line, best);
        sum_off_line += best;
        ++seen;
    }
    void print(const char* what) const {
        std::printf("  client, %s: %d frames, off now at most %.2f m, off the path at most %.3f m, mean %.3f m\n",
            what, seen, worst_now, worst_off_line, seen == 0 ? 0.0 : sum_off_line / seen);
    }
};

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
    const auto wheels = [&] {
        auto props = all_of(KernelEntityType_Prop);
        std::erase_if(props, [](const auto& s) { return s.entity_template_id != kWheel; });
        return props;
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
    const auto drawn = [&](std::uint32_t net_id) -> std::optional<KernelVec3> {
        static std::vector<RenderEntityState> states(2048);
        const std::uint32_t count = Kernel_GetRenderStates(a.kernel, states.data(), 2048u);
        for (std::uint32_t k = 0; k < count; ++k) {
            if (states[k].net_id == net_id) return states[k].position;
        }
        return std::nullopt;
    };
    const auto polar = [&](const KernelVec3& p) { return std::atan2(p.z - centre.z, p.x - centre.x); };
    world.teleport(player, at(-4.0f, 0.05f, 0.0f));  // the middle, inside every circle

    // ---- The wheel's path and life: a level circle at 10 m/s, 900 ticks long.
    {
        // Thrown along +z from +x of the middle: round from +x towards +z.
        const std::uint32_t wheel = make(KernelEntityType_Prop, kWheel, at(30.0f, 0.0f, 0.0f), 0.0f);
        const std::uint32_t born = Kernel_GetCurrentTick(server);
        // From where it is made: the client is late enough to draw these ticks
        // after the server has left them.
        Picture picture;
        picture.take(world.state_of(wheel).position, std::nullopt);
        for (int k = 0; k < 2; ++k) {
            world.frame();
            picture.take(world.state_of(wheel).position, drawn(wheel));
        }
        KernelServerEntityState before = world.state_of(wheel);
        std::uint32_t before_tick = Kernel_GetCurrentTick(server);
        double turned = 0.0;
        while (alive(wheel)) {
            world.frame();
            if (!alive(wheel)) break;
            const KernelServerEntityState now = world.state_of(wheel);
            const std::uint32_t tick = Kernel_GetCurrentTick(server);
            require(std::fabs(flat(now.position, centre) - 30.0f) < 0.01f);
            require(std::fabs(now.position.y) < 0.05f);
            if (tick != before_tick) {
                float step = polar(now.position) - polar(before.position);
                if (step < -kPi) step += 2.0f * kPi;
                require(std::fabs(step * 30.0f / (kDt * static_cast<float>(tick - before_tick)) - 10.0f) < 0.1f);
                turned += step;
                // It faces the way it goes.
                const KernelQuat& q = now.rotation;
                const float yaw = 2.0f * std::atan2(q.y, q.w);
                require(std::sin(yaw) * (now.position.x - before.position.x) +
                    std::cos(yaw) * (now.position.z - before.position.z) > 0.3f);
                before = now;
                before_tick = tick;
            }
            picture.take(now.position, drawn(wheel));
        }
        const std::uint32_t lived = Kernel_GetCurrentTick(server) - born;
        std::printf("wheel: %u ticks, %.2f times round, %.1f m\n", lived, turned / (2.0 * kPi), turned * 30.0);
        require(lived >= 899u && lived <= 901u);
        picture.print("wheel");
        require(picture.seen > 800 && picture.worst_off_line < 0.05f);
        ticks(15);
        require(!drawn(wheel).has_value());
    }

    // ---- The other way round when thrown the other way; drawn in from too far
    // out; and nothing but damage ends it.
    {
        const std::uint32_t wheel = make(KernelEntityType_Prop, kWheel, at(0.0f, 0.0f, 50.0f), 0.5f * kPi);
        ticks(2);
        const float from = polar(world.state_of(wheel).position);
        ticks(60);
        const KernelServerEntityState s = world.state_of(wheel);
        require(polar(s.position) < from);
        require(std::fabs(flat(s.position, centre) - 45.0f) < 0.05f);
        const KernelVec3 pushed{0.0f, 20.0f, 0.0f};
        (void)Kernel_ServerSetEntityVelocity(server, wheel, &pushed);
        ticks(30);
        require(std::fabs(flat(world.state_of(wheel).position, centre) - 45.0f) < 0.05f &&
            std::fabs(world.state_of(wheel).position.y) < 0.05f);
        require(s.hp == 600u && s.max_hp == 600u);
        require(Kernel_ServerSetEntityHealth(server, wheel, 0u));
        ticks(3);
        require(!alive(wheel));
        std::printf("wheel: turns either way, comes in to 45 m, holds its path, gone at no health\n");
    }

    // ---- A player's own staff takes it down, rolling as it is.
    {
        world.teleport(player, at(0.0f, 0.05f, 0.0f));
        ticks(10);
        const std::uint32_t wheel = make(KernelEntityType_Prop, kWheel, at(12.0f, 0.0f, 0.0f), 0.0f);
        ticks(10);
        std::uint32_t sequence = 1;
        int hits = 0;
        std::uint16_t hp = world.state_of(wheel).hp;
        require(hp == 600u);
        require(world.run_until([&] {
            const KernelServerEntityState shooter = world.state_of(player);
            const std::optional<KernelVec3> seen = drawn(wheel);
            if (!alive(wheel) || !seen.has_value()) return !alive(wheel);
            const KernelVec3 d{seen->x - shooter.position.x, 1.2f - 1.3f, seen->z - shooter.position.z};
            const float far = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            KernelPlayerInput input{};
            input.input_seq = sequence++;
            input.aim_dir = KernelVec3{d.x / far, d.y / far, d.z / far};
            input.selected_weapon = static_cast<std::uint8_t>(shooter.weapon_ids[shooter.active_weapon_slot]);
            input.buttons = InputButton_Fire;
            input.action_input = KernelActionInput{1u, 1u, 0u, 0u};
            if (sequence < 4u) input.action_intent = KernelActionIntent{1u, KernelActionBinding_PrimaryFire, 0u, 0u};
            Kernel_SubmitPlayerInput(a.kernel, 1, &input);
            const std::uint16_t now = world.state_of(wheel).hp;
            hits += now < hp;
            hp = now;
            return false;
        }, 12.0) || hits > 0);
        std::printf("wheel shot at: %d hits, %u health left\n", hits, alive(wheel) ? world.state_of(wheel).hp : 0u);
        require(hits > 3);
        if (alive(wheel)) require(remove(wheel));
        KernelPlayerInput rest{};
        rest.input_seq = sequence;
        rest.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
        Kernel_SubmitPlayerInput(a.kernel, 1, &rest);
        world.teleport(player, at(-4.0f, 0.05f, 0.0f));
        ticks(10);
    }

    // ---- A fourth ends the first.
    {
        std::vector<std::uint32_t> four;
        for (int k = 0; k < 4; ++k) {
            four.push_back(make(KernelEntityType_Prop, kWheel, at(20.0f + 5.0f * k, 0.0f, 0.0f), 0.0f));
            ticks(2);
        }
        require(wheels().size() == 3u && !alive(four[0]));
        for (const auto& s : wheels()) require(remove(s.net_id));
        ticks(2);
    }

    // ---- What it runs into, a player and its own side alike: hurt once, and
    // thrown clear.
    {
        const auto knocked = [&](const char* who, std::uint32_t victim, std::uint16_t hp) {
            const KernelVec3 stood = world.state_of(victim).position;
            const std::uint32_t wheel = make(
                KernelEntityType_Prop, kWheel, at(25.0f * std::cos(-0.4f), 0.0f, 25.0f * std::sin(-0.4f)), 0.0f);
            float highest = 0.0f;
            for (int k = 0; k < 75; ++k) {
                world.frame();
                highest = std::max(highest, world.state_of(victim).position.y);
            }
            const KernelServerEntityState after = world.state_of(victim);
            std::printf("wheel into a %s: %u -> %u health, thrown %.1f m, %.1f m up\n",
                who, hp, after.hp, flat(after.position, stood), highest);
            require(hp - after.hp == 60);
            require(flat(after.position, stood) > 3.0f && highest > 0.6f);
            require(alive(wheel) && world.state_of(wheel).hp == 600u);
            require(remove(wheel));
            ticks(2);
        };
        world.teleport(player, at(25.0f, 0.05f, 0.0f));
        ticks(10);
        knocked("player", player, world.state_of(player).hp);
        world.teleport(player, at(-4.0f, 0.05f, 0.0f));
        const std::uint32_t mob = make(KernelEntityType_Actor, kWarrior, at(25.0f, 0.05f, 0.0f), 0.0f);
        ticks(10);
        knocked("warrior", mob, world.state_of(mob).hp);
        require(remove(mob));
        ticks(2);
    }

    // ---- The block. The level's AI arms the thrower as it takes it on, and is
    // then held still while the test says where to aim.
    const std::uint32_t thrower = make(KernelEntityType_Actor, kSnowguy, at(-20.0f, 0.05f, 30.0f), 0.0f);
    ticks(10);
    world.game_server_ticks = false;
    std::uint32_t sequence = 1;
    std::uint32_t instance = 100000;  // past any the AI gave
    const auto fire = [&](std::uint32_t who, std::uint32_t weapon, const KernelVec3& aim, bool press) {
        KernelPlayerInput input{};
        input.input_seq = sequence++;
        input.aim_dir = aim;
        input.selected_weapon = static_cast<std::uint8_t>(weapon);
        // Held all through, as an agent's AI holds it.
        const KernelServerEntityState state = world.state_of(who);
        if (const KernelActionRuntimeView& action = state.action; action.phase != KernelActionPhase_None) {
            input.action_input = KernelActionInput{action.action_instance_id, 1u, 0u, 0u};
        } else if (press) {
            input.action_intent = KernelActionIntent{++instance,
                static_cast<std::uint16_t>(state.ammo[state.active_weapon_slot] == 0u
                    ? KernelActionBinding_Reload : KernelActionBinding_PrimaryFire), 0u, 0u};
            input.action_input = KernelActionInput{instance, 1u, 0u, 0u};
        }
        require(Kernel_ServerEnqueueEntityInput(server, KernelCommandSource_AI, who, &input));
    };
    const auto throw_from = [&](const KernelVec3& where, std::uint32_t weapon, const KernelVec3& aim) {
        world.teleport(thrower, where);
        for (int k = 0; k < 5; ++k) {
            fire(thrower, weapon, aim, false);
            world.frame();
        }
        for (int k = 0; k < 200; ++k) {
            fire(thrower, weapon, aim, true);
            world.frame();
            for (const auto& s : all_of(KernelEntityType_Projectile)) {
                if (level.contains(s.position.x)) return s;
            }
        }
        require(false && "nothing thrown");
        return KernelServerEntityState{};
    };
    struct Flight {
        std::vector<KernelVec3> contacts;
        KernelVec3 last{};
        float highest_between = 0.0f;
        std::uint32_t ticks = 0;
    };
    // An actor stops for its own input, and with the AI held still `struck` has none.
    const auto follow = [&](const KernelServerEntityState& thrown, Picture* picture, std::uint32_t struck = 0u) {
        Flight flight;
        KernelServerEntityState before = thrown;
        const std::uint32_t from = Kernel_GetCurrentTick(server);
        while (alive(thrown.net_id)) {
            const KernelServerEntityState now = world.state_of(thrown.net_id);
            const bool up = before.velocity.y < 0.0f && now.velocity.y > before.velocity.y + 1.0f;
            const bool turned = now.velocity.x * before.velocity.x + now.velocity.z * before.velocity.z < 0.0f;
            if (up || turned) flight.contacts.push_back(now.position);
            if (flight.contacts.size() == 1u) {
                flight.highest_between = std::max(flight.highest_between, now.position.y);
            }
            picture->take(now.position, drawn(thrown.net_id));
            if (struck != 0u) fire(struck, 0u, KernelVec3{1.0f, 0.0f, 0.0f}, false);
            flight.last = now.position;
            before = now;
            world.frame();
            require(Kernel_GetCurrentTick(server) - from < 300u);
        }
        flight.ticks = Kernel_GetCurrentTick(server) - from;
        return flight;
    };
    {
        Picture picture;
        const Flight flight = follow(throw_from(at(-20.0f, 0.05f, 30.0f), kBlockWeapon, KernelVec3{0.97f, 0.24f, 0.0f}), &picture);
        std::printf("block: %u ticks, contacts at", flight.ticks);
        for (const KernelVec3& c : flight.contacts) std::printf(" %.2f", c.x - centre.x);
        std::printf(" and gone at %.2f, y %.2f; %.2f m up between\n",
            flight.last.x - centre.x, flight.last.y, flight.highest_between);
        require(flight.contacts.size() == 2u);  // the third is the end of it
        require(std::fabs(flight.contacts[1].x - flight.contacts[0].x - 9.0f) < 0.8f);
        require(std::fabs(flight.last.x - flight.contacts[1].x - 9.0f) < 0.8f);
        require(std::fabs(flight.last.z - centre.z - 30.0f) < 0.2f);
        require(flight.last.y < 1.5f && flight.highest_between > 2.6f);
        picture.print("block");
    }
    // A pillar (34, 2), 4 m tall and 1.2 m square, is a contact and turns it back.
    {
        Picture picture;
        const Flight flight = follow(throw_from(at(24.0f, 0.05f, 2.0f), kBlockWeapon, KernelVec3{3.7f, -4.0f, 0.0f}), &picture);
        std::printf("block at a pillar: contacts at");
        for (const KernelVec3& c : flight.contacts) std::printf(" %.2f", c.x - centre.x);
        std::printf(" and gone at %.2f\n", flight.last.x - centre.x);
        require(flight.contacts.size() == 2u && flight.last.x < at(30.0f, 0.0f, 0.0f).x);
        picture.print("block at a pillar");
    }
    // Who it goes through is hurt once and thrown on, and it goes on.
    {
        const auto struck = [&](const char* who, std::uint32_t victim) {
            world.teleport(victim, at(-8.0f, 0.05f, 30.0f));
            ticks(10);
            const KernelServerEntityState was = world.state_of(victim);
            Picture picture;
            const Flight flight = follow(throw_from(at(-20.0f, 0.05f, 30.0f), kBlockWeapon, KernelVec3{1.0f, -0.05f, 0.0f}), &picture, victim == player ? 0u : victim);
            const KernelServerEntityState after = world.state_of(victim);
            std::printf("block into a %s: %u -> %u health, thrown %.1f m; %zu contacts before the last\n",
                who, was.hp, after.hp, after.position.x - was.position.x, flight.contacts.size());
            require(was.hp - after.hp == 80);
            require(after.position.x - was.position.x > 3.0f);
            require(flight.contacts.size() == 2u);
        };
        struck("player", player);
        world.teleport(player, at(-4.0f, 0.05f, 0.0f));
        const std::uint32_t mob = make(KernelEntityType_Actor, kWarrior, at(-8.0f, 0.05f, 30.0f), 0.0f);
        ticks(3);
        struck("warrior", mob);
        require(remove(mob));
    }
    // The wheel's own throw: a wheel where it comes down, and its thrower's.
    {
        const KernelServerEntityState thrown = throw_from(at(-20.0f, 0.05f, 30.0f), kWheelWeapon, KernelVec3{1.0f, 0.0f, 0.0f});
        world.game_server_ticks = true;
        KernelVec3 last = thrown.position;
        require(world.run_until([&] {
            if (alive(thrown.net_id)) last = world.state_of(thrown.net_id).position;
            return !wheels().empty();
        }, 10.0));
        const KernelServerEntityState wheel = wheels().front();
        std::printf("wheel thrown: came down at %.1f, %.1f; made %.1f m away\n",
            last.x - centre.x, last.z - centre.z, flat(wheel.position, last));
        require(flat(wheel.position, last) < 2.0f);
        // Thrown along +x and come down at +z of the middle: on along +x.
        ticks(30);
        require(world.state_of(wheel.net_id).position.x > wheel.position.x + 5.0f);
        require(remove(wheel.net_id));
    }
    require(remove(thrower));
    ticks(5);

    // ---- The mob terminal's: an agent that throws both at a player in sight.
    {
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
        world.teleport(player, KernelVec3{terminal->position.x, 0.05f, terminal->position.z + 20.0f});
        const KernelVec3 stood = world.state_of(player).position;
        int wheel_throws = 0;
        int blocks = 0;
        float first_landing = -1.0f;
        std::map<std::uint32_t, KernelServerEntityState> flying;
        world.run_until([&] {
            require(Kernel_ServerSetEntityHealth(server, player, world.state_of(player).max_hp));
            for (const auto& s : all_of(KernelEntityType_Projectile)) {
                const auto known = flying.find(s.net_id);
                if (known == flying.end()) {
                    wheel_throws += s.actor_template_id == kWheelThrow || s.entity_template_id == kWheelThrow;
                    blocks += s.velocity.y > -100.0f;
                } else if (first_landing < 0.0f && known->second.velocity.y < 0.0f &&
                           s.velocity.y > known->second.velocity.y + 1.0f) {
                    first_landing = flat(s.position, stood);
                }
                flying[s.net_id] = s;
            }
            return !wheels().empty() && first_landing >= 0.0f;
        }, 30.0);
        std::printf("the terminal's: %zu projectiles, %zu wheels, a block's first landing %.1f m from its target\n",
            flying.size(), wheels().size(), first_landing);
        require(!wheels().empty() && first_landing >= 0.0f && first_landing < 4.0f);
        // Each throw's wind-up, with its target walking round it at 5 m/s: 75
        // ticks for the block and 30 for the wheel, on the spot, turning after the target until the last 8, and it
        // leaves from over the head.
        std::uint32_t boss = 0;
        for (const auto& s : all_of(KernelEntityType_Actor)) {
            if (s.entity_template_id == kSnowguy) boss = s.net_id;
        }
        // On foot: snowguy_boss_test has him on his unicycle.
        const auto heal = [&] {
            require(Kernel_ServerSetEntityHealth(server, player, world.state_of(player).max_hp));
            for (const auto& s : all_of(KernelEntityType_Actor)) {
                if (s.entity_template_id == kUnicycle && s.hp != 0u) {
                    require(Kernel_ServerSetEntityHealth(server, s.net_id, 0u));
                }
            }
        };
        heal();
        ticks(120);
        for (const auto& [action_id, name, height, windup] : {
                 std::tuple{4180u, "block", 5.8f, 75u}, std::tuple{4179u, "wheel", 6.0f, 30u}}) {
            const auto casting = [&] {
                const KernelActionRuntimeView action = world.state_of(boss).action;
                return action.phase != KernelActionPhase_None && action.action_template_id == action_id;
            };
            require(world.run_until([&] { heal(); return !casting(); }, 10.0));
            require(world.run_until([&] { heal(); return casting(); }, 30.0));
            const KernelVec3 foot = world.state_of(boss).position;
            const KernelVec3 from = world.state_of(player).position;
            const double reach = flat(from, foot);
            const double start = std::atan2(from.x - foot.x, from.z - foot.z);
            const auto yaw = [&] {
                const KernelQuat q = world.state_of(boss).rotation;
                return std::atan2(2.0 * (q.w * q.y + q.x * q.z), 1.0 - 2.0 * (q.y * q.y + q.x * q.x));
            };
            const auto apart = [](double a, double b) { return std::fabs(std::remainder(a - b, 2.0 * kPi)) * 180.0 / kPi; };
            std::map<std::uint32_t, bool> before;
            for (const auto& s : all_of(KernelEntityType_Projectile)) before[s.net_id] = true;
            const double ahead = yaw() - start;  // the model's own front
            const std::uint32_t began = Kernel_GetCurrentTick(server);
            std::uint32_t took = 0;
            double behind = 0.0;
            double last_yaw = 0.0;
            double locked = 0.0;
            double round = start;
            KernelServerEntityState thing{};
            while (thing.net_id == 0u) {
                took = Kernel_GetCurrentTick(server) - began;
                require(took < 90u);
                if (took > 5u && took + 11u < windup) behind = std::max(behind, apart(yaw() - ahead, round));
                if (took + 6u == windup) locked = yaw();
                last_yaw = yaw();
                round = start + 5.0 * took / 30.0 / reach;
                heal();
                world.teleport(player, KernelVec3{
                    static_cast<float>(foot.x + reach * std::sin(round)), 0.05f,
                    static_cast<float>(foot.z + reach * std::cos(round))});
                world.frame();
                for (const auto& s : all_of(KernelEntityType_Projectile)) {
                    if (!before.contains(s.net_id)) thing = s;
                }
            }
            const double went = std::atan2(thing.velocity.x, thing.velocity.z);
            std::printf("%s's wind-up: %u ticks, target %.0f m away went %.0f deg round, body at most %.1f deg behind, "
                        "thrown %.1f deg off its front from %.2f m up, moved %.2f m\n",
                name, took, reach, (round - start) * 180.0 / kPi, behind, apart(went, last_yaw - ahead),
                thing.position.y - foot.y, flat(world.state_of(boss).position, foot));
            require(took + 1u >= windup && took <= windup + 2u);
            require(behind < 6.0 && apart(locked, last_yaw) < 0.1);
            require(apart(went, last_yaw - ahead) < 4.0);
            require(std::fabs(thing.position.y - foot.y - height) < 0.6f);
            require(flat(world.state_of(boss).position, foot) < 0.05f);
        }
        (void)kBlock;
        for (const auto& s : all_of(KernelEntityType_Actor)) {
            if (s.entity_template_id == kSnowguy) require(remove(s.net_id));
        }
        for (const auto& s : wheels()) require(remove(s.net_id));
        ticks(60);
    }

    // ---- What a tick costs: the server alone, with and without them.
    {
        world.teleport(player, at(-4.0f, 0.05f, 0.0f));
        ticks(10);
        const auto cost = [&](const char* what, int count) {
            std::vector<double> each;
            for (int k = 0; k < count; ++k) {
                const auto from = std::chrono::steady_clock::now();
                Kernel_Update(server, kDt);
                world.server->tick(kDt);
                each.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - from).count());
                Kernel_Update(a.kernel, kDt);
            }
            std::sort(each.begin(), each.end());
            std::printf("  a tick, %s: median %.0f us, 95%% %.0f us\n",
                what, each[each.size() / 2u], each[each.size() * 95u / 100u]);
        };
        cost("neither", 300);
        for (int k = 0; k < 3; ++k) make(KernelEntityType_Prop, kWheel, at(20.0f + 10.0f * k, 0.0f, 0.0f), 0.0f);
        KernelEvent events[64];
        std::uint32_t count = 0;
        Kernel_Update(server, kDt);
        while ((count = Kernel_PollEvents(server, events, 64u)) != 0u) {
            for (std::uint32_t k = 0; k < count; ++k) world.server->handle_event(events[k]);
        }
        cost("3 wheels", 300);
        for (const auto& s : wheels()) require(remove(s.net_id));
        ticks(3);
        std::vector<std::uint32_t> throwers;
        for (int k = 0; k < 10; ++k) {
            throwers.push_back(make(KernelEntityType_Actor, kSnowguy, at(-40.0f, 0.05f, -20.0f + 5.0f * k), 0.0f));
        }
        ticks(5);
        cost("10 idle throwers", 100);
        world.game_server_ticks = false;
        for (int k = 0; k < 90; ++k) {
            for (const std::uint32_t t : throwers) {
                fire(t, kBlockWeapon, KernelVec3{0.97f, 0.24f, 0.0f}, k > 4);
            }
            world.frame();
            if (all_of(KernelEntityType_Projectile).size() >= 10u) break;
        }
        std::printf("  %zu blocks in the air\n", all_of(KernelEntityType_Projectile).size());
        cost("10 throwers and their blocks", 50);
    }

    Kernel_Destroy(a.kernel);
    world.server.reset();
    GameServer_ReleaseTerrain(server);
    Kernel_Destroy(server);
}

}  // namespace

int main() {
    run(8256);
    std::printf("snowguy_throws_test passed\n");
    return 0;
}
