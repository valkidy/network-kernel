// gingerbread_king (entity 44) against a player 15 m off, on flat ground:
//   - he casts the fire ball, the ice cone and the lightning (single
//     spells: no boss phase here), and his spells hurt the player and never
//     himself; his minions they may (K6, W5b);
//   - his marker expires into king_ice_cone (a projectile's on_expired
//     spawn_entity), which stands 150 ticks (W5b);
//   - a cone that grows on a player does not hold it;
//   - at full health he calls no reinforcements (boss_phases doors open at
//     20%: king_boss_phases_test);
//   - crowded, he swings his staff or runs;
//   - a warrior's charge ends at a cone in its way and staggers it.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};

fs::path catalog_root() {
    return fs::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_ground_scene() {
    const fs::path path = catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& candidate : config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    return 0;
}

std::uint32_t create(KernelHandle* kernel, std::uint32_t template_id, const KernelVec3& position,
                     std::uint32_t owner_peer = 0u) {
    require(template_id != 0u);
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_template_id = template_id;
    create_info.position = position;
    create_info.owner_peer = owner_peer;
    create_info.rotation = kIdentityRotation;
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
    require(net_id != 0u);
    return net_id;
}

std::vector<KernelDamageRecord> query(KernelHandle* kernel) {
    const std::uint32_t count = Kernel_ServerQueryDamageRecords(kernel, nullptr, 0u);
    std::vector<KernelDamageRecord> records(count);
    for (KernelDamageRecord& record : records) record.struct_size = sizeof(record);
    require(Kernel_ServerQueryDamageRecords(kernel, records.data(), count) == count);
    return records;
}

float flat_distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.z - b.z);
}

}  // namespace

int main() {
    gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file((catalog_root() / "gameplay_catalog.yaml").string());
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    config.preload_director_template_ids.clear();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 128;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartDedicatedServer(kernel, 8050));
    gs::GameServer game_server(kernel, config);
    std::array<KernelEvent, 256> events{};
    const auto step = [&]() {
        game_server.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t count = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
    };
    const auto state_of = [&](std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, net_id, &state));
        return state;
    };

    const auto all_of = [&](std::uint32_t template_id) {
        std::array<KernelServerEntityState, 128> states{};
        for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, 0u, states.data(), static_cast<std::uint32_t>(states.size()));
        std::vector<KernelServerEntityState> found;
        for (std::uint32_t i = 0; i < std::min<std::uint32_t>(count, 128u); ++i) {
            if (states[i].entity_template_id == template_id) found.push_back(states[i]);
        }
        return found;
    };
    const auto place = [&](std::uint32_t net_id, const KernelVec3& at) {
        require(Kernel_ServerSetEntityTransform(kernel, net_id, &at, &kIdentityRotation));
    };
    std::uint32_t seq = 1;
    const auto drive = [&](std::uint32_t net_id, KernelVec2 move) {
        KernelPlayerInput input{};
        input.input_seq = seq++;
        input.move = move;
        input.aim_dir = {1.0f, 0.0f, 0.0f};
        require(Kernel_ServerSubmitEntityInput(kernel, net_id, &input));
    };
    const std::uint32_t cone_id = template_id_of(config, "king_ice_cone");
    const std::uint32_t gingerbread_id = template_id_of(config, "gingerbread");
    const std::uint32_t warrior_id = template_id_of(config, "gingerbread_warrior");
    const std::uint32_t king =
        create(kernel, template_id_of(config, "gingerbread_king"), {40.0f, 0.0f, 0.0f});
    const std::uint32_t player =
        create(kernel, template_id_of(config, "player"), {25.0f, 0.0f, 0.0f}, 7u);
    KernelAgentVisionConfig vision{};
    vision.struct_size = sizeof(vision);
    vision.camp = KernelAgentCamp_PlayerSide;
    require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
    const std::uint16_t full_hp = state_of(player).max_hp;

    // Fight 1: the player stands; every reinforcement is removed once counted
    // for a while, so what hits is the king.
    std::array<int, 4> casts{};
    KernelServerEntityState before = state_of(king);
    std::uint32_t cone = 0;
    // Pillars overlap now that each stands 150 ticks: time only ones first
    // seen growing, never one already standing when the last one went.
    std::vector<std::uint32_t> seen_cones;
    int cones = 0, cone_age = 0, cone_min = 1000, cone_max = 0;
    std::size_t most_live = 0;
    std::uint32_t king_side_hits = 0, player_hits = 0;
    float walked = -1.0f;
    KernelVec3 walk_from{};
    for (int tick = 0; tick < 3600; ++tick) {
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        // Back to their marks now and then: no navmesh here, so his retreats
        // would walk him off the plane. After the first minute the
        // reinforcements go too, so nothing but the king moves the player.
        if (tick % 300 == 0) {
            place(king, {40.0f, 0.0f, 0.0f});
            if (cone == 0u) place(player, {25.0f, 0.0f, 0.0f});
        }
        if (tick >= 1800) {
            for (const std::uint32_t id : {gingerbread_id, warrior_id}) {
                for (const auto& state : all_of(id)) {
                    require(Kernel_ServerDestroyEntity(
                        kernel, state.net_id, KernelDespawnReason_Destroyed));
                }
            }
        }
        const auto standing = all_of(cone_id);
        const auto fresh = std::find_if(standing.begin(), standing.end(), [&](const auto& s) {
            return std::find(seen_cones.begin(), seen_cones.end(), s.net_id) == seen_cones.end();
        });
        for (const auto& s : standing) {
            if (std::find(seen_cones.begin(), seen_cones.end(), s.net_id) == seen_cones.end() &&
                (tick <= 1800 || cone != 0u)) {
                seen_cones.push_back(s.net_id);
            }
        }
        if (tick > 1800 && cone == 0u && fresh != standing.end()) {
            cone = fresh->net_id;
            seen_cones.push_back(cone);
            ++cones;
            cone_age = 0;
            walk_from = state_of(player).position;
            std::printf("[king] tick %d cone %.2f m from the player, hp %u\n", tick,
                        flat_distance(walk_from, fresh->position), fresh->hp);
        } else if (cone != 0u) {
            const bool alive = std::any_of(standing.begin(), standing.end(),
                [&](const auto& s) { return s.net_id == cone; });
            ++cone_age;
            // Walk away from the first one.
            // 90 ticks: it throws whoever it grows under up first (W5b).
            if (alive && cones == 1 && cone_age <= 90) {
                drive(player, {0.0f, 1.0f});
                walked = flat_distance(walk_from, state_of(player).position);
            }
            if (!alive) {
                cone_min = std::min(cone_min, cone_age);
                cone_max = std::max(cone_max, cone_age);
                cone = 0;
            }
        }
        step();
        const KernelServerEntityState after = state_of(king);
        for (std::size_t slot = 0; slot < 4; ++slot) {
            if (after.ammo[slot] < before.ammo[slot]) ++casts[slot];
        }
        before = after;
        for (const KernelDamageRecord& record : query(kernel)) {
            if (record.victim_net_id == player) ++player_hits;
            else if (record.attacker_net_id == king && record.victim_net_id == king) ++king_side_hits;
        }
        most_live = std::max(most_live, all_of(gingerbread_id).size() + all_of(warrior_id).size());
    }
    std::printf("[king] casts fire %d ice %d lightning %d slam %d; cones %d, stood %d-%d ticks; "
                "walked %.2f m; hits on player %u, on himself %u; most reinforcements %zu\n",
                casts[0], casts[1], casts[2], casts[3], cones, cone_min, cone_max, walked,
                player_hits, king_side_hits, most_live);
    require(casts[0] > 0 && casts[1] > 0 && casts[2] > 0);
    require(cones >= 3);
    require(cone_min >= 149 && cone_max <= 152);
    require(walked > 2.0f);
    require(player_hits > 0u && king_side_hits == 0u);
    require(most_live == 0u);

    // Fight 2: the player stays at his side.
    int slams = 0;
    float furthest = 0.0f;
    for (int tick = 0; tick < 900; ++tick) {
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        before = state_of(king);
        if (tick % 150 == 0) {
            place(king, {40.0f, 0.0f, 0.0f});
            before.position = {40.0f, 0.0f, 0.0f};
            place(player, {before.position.x - 2.5f, before.position.y, before.position.z});
        }
        step();
        const KernelServerEntityState after = state_of(king);
        if (after.ammo[3] < before.ammo[3]) ++slams;
        furthest = std::max(furthest, flat_distance(after.position, state_of(player).position));
    }
    std::printf("[king] crowded: %d slams, got %.1f m away\n", slams, furthest);
    require(slams > 0);
    require(furthest > 8.0f);

    // Fight 3 (W5b): with king_advanced (1020) he casts the advanced spells
    // only (slots 4-6: 145-147), a commit per round; with king_hold (1022)
    // as well, the single fire ball alone (slot 0).
    for (const std::uint32_t id : {gingerbread_id, warrior_id}) {
        for (const auto& state : all_of(id)) {
            require(Kernel_ServerDestroyEntity(kernel, state.net_id, KernelDespawnReason_Destroyed));
        }
    }
    require(Kernel_ServerApplyStatusEffect(kernel, king, 1020u, 0u));
    std::array<int, 7> rounds{};
    const auto fight = [&](int ticks, bool hold) {
        // A cast under way when a status lands finishes: count from 150 on.
        const int settle = 150;
        rounds.fill(0);
        for (int tick = 0; tick < ticks; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
            if (hold && tick % 300 == 0) {
                require(Kernel_ServerApplyStatusEffect(kernel, king, 1022u, 301u));
            }
            if (tick % 300 == 0) {
                place(king, {40.0f, 0.0f, 0.0f});
                place(player, {25.0f, 0.0f, 0.0f});
            }
            before = state_of(king);
            step();
            const KernelServerEntityState after = state_of(king);
            for (std::size_t slot = 0; slot < rounds.size() && tick >= settle; ++slot) {
                if (after.ammo[slot] < before.ammo[slot]) {
                    rounds[slot] += before.ammo[slot] - after.ammo[slot];
                }
            }
        }
    };
    fight(2400, false);
    std::printf("[king] advanced: commits fire %d ice %d lightning %d | triple %d barrage %d "
                "bolts %d\n", rounds[0], rounds[1], rounds[2], rounds[4], rounds[5], rounds[6]);
    require(rounds[0] == 0 && rounds[1] == 0 && rounds[2] == 0);
    require(rounds[4] >= 3 && rounds[5] >= 2 && rounds[6] >= 6);
    fight(900, true);
    std::printf("[king] holding: commits fire %d ice %d lightning %d | triple %d barrage %d "
                "bolts %d\n", rounds[0], rounds[1], rounds[2], rounds[4], rounds[5], rounds[6]);
    require(rounds[0] > 0);
    require(rounds[1] == 0 && rounds[2] == 0 && rounds[3] == 0);
    require(rounds[4] == 0 && rounds[5] == 0 && rounds[6] == 0);

    // The advanced ice cone at a player running straight across: three cones a
    // cast, round where the player has got to when they grow, not where it was
    // when he cast.
    {
        require(Kernel_ServerApplyStatusEffect(kernel, king, 1020u, 0u));
        std::vector<std::uint32_t> known;
        for (const auto& s : all_of(cone_id)) known.push_back(s.net_id);
        std::vector<KernelVec3> path;
        int volleys = 0, ahead = 0;
        float furthest_cone = 0.0f, furthest_from_cast = 0.0f, fastest_up = 0.0f;
        std::uint32_t most_ice_damage = 0;
        for (int tick = 0; tick < 4500; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
            if (tick % 300 == 0) {
                place(king, {40.0f, 0.0f, 0.0f});
                place(player, {27.0f, 0.0f, -20.0f});
                path.clear();
            }
            drive(player, {0.0f, 1.0f});
            step();
            const KernelServerEntityState runner = state_of(player);
            path.push_back(runner.position);
            fastest_up = std::max(fastest_up, runner.velocity.y);
            std::uint32_t damage = 0;
            for (const KernelDamageRecord& record : query(kernel)) {
                if (record.victim_net_id == player) damage += record.damage;
            }
            most_ice_damage = std::max(most_ice_damage, damage);
            int fresh = 0;
            float far_now = 0.0f, far_cast = 0.0f;
            // 46 ticks from the commit; steady from a little before it.
            const bool steady = path.size() > 60u &&
                std::fabs(path.back().z - path[path.size() - 57u].z - 4.0f * 56.0f / 30.0f) < 0.3f;
            for (const auto& s : all_of(cone_id)) {
                if (std::find(known.begin(), known.end(), s.net_id) != known.end()) continue;
                known.push_back(s.net_id);
                ++fresh;
                far_now = std::max(far_now, flat_distance(s.position, runner.position));
                if (steady) {
                    far_cast = std::max(
                        far_cast, flat_distance(s.position, path[path.size() - 47u]));
                }
            }
            if (fresh == 0) continue;
            require(fresh == 3);
            ++volleys;
            if (!steady) continue;
            ++ahead;
            furthest_cone = std::max(furthest_cone, far_now);
            furthest_from_cast = std::max(furthest_from_cast, far_cast);
        }
        std::printf("[king] running: %d volleys, %d at a steady run, cones within %.2f m of the "
                    "runner (%.2f m of where it was); most damage a tick %u, thrown up %.1f m/s\n",
                    volleys, ahead, furthest_cone, furthest_from_cast, most_ice_damage, fastest_up);
        require(ahead >= 2);
        // Three on one tick add up: 4 m/s each.
        require(fastest_up <= 12.5f);
        require(furthest_cone < 4.8f && furthest_from_cast > 5.0f);
    }

    // The advanced lightning at the same runner: each bolt comes down round
    // where the runner is by then, and no two of a cast on one spot. A warning
    // is told by what it is: a projectile still on the ground, held 51 ticks for
    // the chain under it; its bolt lands 45 after it appears.
    {
        struct Seen { KernelVec3 at; int first; int last; };
        std::map<std::uint32_t, Seen> seen;
        std::vector<KernelVec3> path;
        for (int tick = 0; tick < 3600; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
            if (tick % 300 == 0) {
                place(king, {40.0f, 0.0f, 0.0f});
                place(player, {27.0f, 0.0f, -20.0f});
            }
            drive(player, {0.0f, 1.0f});
            step();
            path.push_back(state_of(player).position);
            std::array<KernelServerEntityState, 256> states{};
            for (auto& s : states) s.struct_size = sizeof(s);
            const std::uint32_t count = Kernel_ServerQueryEntities(kernel, 0u, states.data(), 256u);
            for (std::uint32_t i = 0; i < std::min(count, 256u); ++i) {
                if (states[i].entity_type != KernelEntityType_Projectile ||
                    std::fabs(states[i].position.y) > 0.2f) {
                    continue;
                }
                const auto added = seen.emplace(states[i].net_id, Seen{states[i].position, tick, tick});
                if (!added.second) added.first->second.last = tick;
            }
        }
        int landed = 0, on_target = 0, same_spot = 0;
        float furthest_bolt = 0.0f;
        const Seen* previous = nullptr;
        KernelVec3 previous_offset{};
        for (const auto& [id, warning] : seen) {
            const int life = warning.last - warning.first + 1;
            if (life < 50 || life > 52) continue;
            const int lands = warning.first + 45;
            if (lands >= static_cast<int>(path.size()) || lands < 60) continue;
            const KernelVec3 runner = path[lands];
            // Running straight from before the commit to the landing.
            if (std::fabs(runner.z - path[lands - 56].z - 4.0f * 56.0f / 30.0f) > 0.3f) continue;
            ++landed;
            const KernelVec3 offset{warning.at.x - runner.x, 0.0f, warning.at.z - runner.z};
            const float miss = std::hypot(offset.x, offset.z);
            furthest_bolt = std::max(furthest_bolt, miss);
            if (miss < 1.25f) ++on_target;
            if (previous != nullptr && warning.first - previous->first < 15 &&
                flat_distance(offset, previous_offset) < 0.05f) {
                ++same_spot;
            }
            previous = &warning;
            previous_offset = offset;
        }
        std::printf("[king] lightning at a runner: %d bolts at a steady run, within %.2f m of it, "
                    "%d with it inside the blast, %d on the last one's spot\n",
                    landed, furthest_bolt, on_target, same_spot);
        require(landed >= 12);
        require(furthest_bolt < 3.8f);
        require(on_target > 0);
        require(same_spot == 0);
    }

    // A warrior charging at a cone that grew in its way.
    require(Kernel_ServerDestroyEntity(kernel, king, KernelDespawnReason_Destroyed));
    for (const std::uint32_t id : {gingerbread_id, warrior_id}) {
        for (const auto& state : all_of(id)) {
            require(Kernel_ServerDestroyEntity(kernel, state.net_id, KernelDespawnReason_Destroyed));
        }
    }
    place(player, {25.0f, 0.0f, 40.0f});
    const std::uint32_t warrior = create(kernel, warrior_id, {37.0f, 0.0f, 40.0f});
    bool charged = false;
    bool staggered = false;
    for (int tick = 0; tick < 600; ++tick) {
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        step();
        const KernelServerEntityState state = state_of(warrior);
        if (!charged && state.animation_state == 2u) {
            charged = true;
            create(kernel, cone_id, {state.position.x - 4.0f, 0.0f, 40.0f});
            tick = 540;
        }
        staggered = staggered || (charged && (state.visual_flags & KERNEL_VISUAL_FLAG_STAGGERED) != 0u);
    }
    std::printf("[king] warrior charged %d, staggered on the cone %d\n", charged, staggered);
    require(charged && staggered);

    Kernel_Destroy(kernel);
    std::printf("gingerbread_king_test passed\n");
    return 0;
}
