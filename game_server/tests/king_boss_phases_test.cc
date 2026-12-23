// W5b: the gingerbread king's boss phases (44_gingerbread_king.yaml
// boss_phases) against two players, on flat ground:
//   - full health: single spells, no phase status;
//   - 50%: frozen ground, one door by the nearest player, fire balls only;
//   - 20%: three doors round the two players, another wave 900 ticks on;
//   - damage past 80% stops on 80% (M5, W5a's phase_gate_80) and starts
//     P2: king_advanced and a hold (king_hold), after which the gate lifts;
//   - an advanced spell's recovery makes him vulnerable (M4, W5a);
//   - P2's advanced casts share their commits between the players in sight
//     and count them by players (ice cone 2 + n, lightning 4 + n) (M2);
//   - 20%: king_phase_low, a hold, and he keeps more than 18 m away (K5).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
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
    // His doors' live ceiling (issue 24) under the catalog's 16, so that the
    // second P3 wave meets it here: 9 come out of the first, and what is
    // still alive of them leaves room for fewer than 3 doors of 3.
    constexpr std::uint32_t kMaxLiveUnits = 12;
    for (auto& actor_template : config.actor_templates) {
        if (actor_template.boss_phases.any()) {
            require(actor_template.boss_phases.max_live_units == 16u);
            actor_template.boss_phases.max_live_units = kMaxLiveUnits;
        }
    }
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
    require(Kernel_StartDedicatedServer(kernel, 7964));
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
    const std::uint32_t king_template = template_id_of(config, "gingerbread_king");
    const std::uint32_t player_template = template_id_of(config, "player");
    const std::uint32_t king = create(kernel, king_template, {40.0f, 0.0f, 0.0f});
    // Two players in his cone, 15 m and 18 m off, 10 m apart.
    const std::uint32_t near_player = create(kernel, player_template, {25.0f, 0.0f, -5.0f}, 7u);
    const std::uint32_t far_player = create(kernel, player_template, {23.0f, 0.0f, 5.0f}, 8u);
    KernelAgentVisionConfig vision{};
    vision.struct_size = sizeof(vision);
    vision.camp = KernelAgentCamp_PlayerSide;
    for (const std::uint32_t player : {near_player, far_player}) {
        require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
    }
    const std::uint16_t full_hp = state_of(near_player).max_hp;
    const auto has_status = [&](std::uint32_t net_id, std::uint32_t status_id) {
        std::array<KernelStatusEffectView, 16> views{};
        for (KernelStatusEffectView& view : views) view.struct_size = sizeof(view);
        const std::uint32_t count = Kernel_QueryStatusEffects(
            kernel, net_id, views.data(), static_cast<std::uint32_t>(views.size()));
        for (std::uint32_t i = 0; i < std::min<std::uint32_t>(count, 16u); ++i) {
            if (views[i].status_effect_id == status_id) return true;
        }
        return false;
    };
    const auto keep_players = [&]() {
        for (const std::uint32_t player : {near_player, far_player}) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        }
    };
    const std::uint16_t king_max = state_of(king).max_hp;
    require(king_max == 15000u);

    // P1: single spells, none of the phase statuses.
    for (int tick = 0; tick < 60; ++tick) { keep_players(); step(); }
    require(!has_status(king, 1020u) && !has_status(king, 1021u) && !has_status(king, 1022u));
    // Both gates (W5a) from the start.
    require(has_status(king, 1014u) && has_status(king, 1015u));

    // Burn (5 every 15 ticks, 120 ticks) from 3 over 80%: it stops on 80%
    // (M5) and starts P2: king_advanced and a 60-tick hold; through the hold
    // the burn takes nothing, after it the 80% gate is gone and it bites.
    require(Kernel_ServerSetEntityHealth(kernel, king, 12003u));
    require(Kernel_ServerApplyStatusEffect(kernel, king, 1001u, 0u));
    int gate_tick = -1;
    for (int tick = 0; tick < 30 && gate_tick < 0; ++tick) {
        keep_players();
        step();
        if (has_status(king, 1020u)) gate_tick = tick;
    }
    std::printf("[phases] 80%% gate at tick %d: hp %u\n", gate_tick, state_of(king).hp);
    require(gate_tick >= 0 && state_of(king).hp == 12000u && has_status(king, 1022u));
    for (int tick = 0; tick < 55; ++tick) { keep_players(); step(); }
    require(state_of(king).hp == 12000u && has_status(king, 1014u));
    for (int tick = 0; tick < 60; ++tick) { keep_players(); step(); }
    std::printf("[phases] after the hold: hp %u\n", state_of(king).hp);
    require(!has_status(king, 1022u) && !has_status(king, 1014u) && has_status(king, 1015u));
    require(state_of(king).hp < 12000u);
    require(Kernel_ServerSetEntityHealth(kernel, king, 11000u));

    // P2 with two players in sight (M2): each advanced cast shares its
    // commits between them, ice cone 0 + 2 and lightning 5 + 2, and the far
    // one is shot at too.
    std::array<std::uint32_t, KERNEL_MAX_WEAPON_SLOTS> most_commits{};
    // A cast already under way is not counted: its slot is no longer known.
    std::uint32_t instance = state_of(king).action.action_instance_id;
    std::uint32_t instance_slot = 0, instance_commits = 0;
    std::uint32_t hits_near = 0, hits_far = 0;
    std::vector<std::uint32_t> lightning_casts, ice_casts, fire_casts;
    int vulnerable_ticks = 0, vulnerable_out_of_recovery = 0;
    for (int tick = 0; tick < 3000; ++tick) {
        keep_players();
        if (tick % 300 == 0) {
            place(king, {40.0f, 0.0f, 0.0f});
            place(near_player, {25.0f, 0.0f, -5.0f});
            place(far_player, {23.0f, 0.0f, 5.0f});
        }
        step();
        const KernelServerEntityState self = state_of(king);
        if (self.action.action_instance_id != instance) {
            if (instance != 0u && instance_slot == 4u) fire_casts.push_back(instance_commits);
            if (instance != 0u && instance_slot == 5u) ice_casts.push_back(instance_commits);
            if (instance != 0u && instance_slot == 6u) lightning_casts.push_back(instance_commits);
            instance = self.action.action_instance_id;
            instance_slot = self.active_weapon_slot;
            instance_commits = 0;
        }
        instance_commits = std::max(instance_commits, self.action.commit_count);
        // M4: vulnerable from an advanced spell's recovery, 75 ticks.
        if (has_status(king, 1013u)) {
            ++vulnerable_ticks;
            if (self.action.phase != KernelActionPhase_Recovery) ++vulnerable_out_of_recovery;
        }
        most_commits[self.active_weapon_slot] =
            std::max(most_commits[self.active_weapon_slot], self.action.commit_count);
        for (const KernelDamageRecord& record : query(kernel)) {
            if (record.attacker_net_id != king) continue;
            if (record.victim_net_id == near_player) ++hits_near;
            if (record.victim_net_id == far_player) ++hits_far;
        }
    }
    std::printf("[phases] P2: most commits fire %u triple %u ice %u lightning %u; hits near %u "
                "far %u\n", most_commits[0], most_commits[4], most_commits[5], most_commits[6],
                hits_near, hits_far);
    for (const std::uint32_t commits : ice_casts) std::printf("[phases] ice cast %u\n", commits);
    for (const std::uint32_t commits : lightning_casts) {
        std::printf("[phases] lightning cast %u\n", commits);
    }
    require(most_commits[0] == 0u && most_commits[1] == 0u && most_commits[2] == 0u);
    for (const std::uint32_t commits : fire_casts) std::printf("[phases] fire cast %u\n", commits);
    // Two players, or one when a pillar hides the other at the cast.
    require(!fire_casts.empty() && !ice_casts.empty() && !lightning_casts.empty());
    for (const std::uint32_t commits : fire_casts) require(commits == 3u);
    for (const std::uint32_t commits : ice_casts) require(commits == 1u || commits == 2u);
    for (const std::uint32_t commits : lightning_casts) require(commits == 6u || commits == 7u);
    require(std::count(ice_casts.begin(), ice_casts.end(), 2u) > 0);
    require(std::count(lightning_casts.begin(), lightning_casts.end(), 7u) > 0);
    require(hits_near > 0u && hits_far > 0u);
    std::printf("[phases] P2: vulnerable %d ticks, %d of them out of recovery\n",
                vulnerable_ticks, vulnerable_out_of_recovery);
    require(vulnerable_ticks >= 75 && vulnerable_out_of_recovery < vulnerable_ticks / 4);

    // 50%: frozen ground about him (slip on everyone in 22 m but him, his
    // gingerbread too), one door of three gingerbread 8-12 m from the player
    // nearest him, and a 420-tick hold of single fire balls.
    const std::uint32_t portal_template = template_id_of(config, "reinforcement_portal");
    const std::uint32_t gingerbread_template = template_id_of(config, "gingerbread");
    require(all_of(portal_template).empty() && all_of(gingerbread_template).empty());
    place(king, {40.0f, 0.0f, 0.0f});
    place(near_player, {25.0f, 0.0f, -5.0f});
    place(far_player, {23.0f, 0.0f, 5.0f});
    require(Kernel_ServerSetEntityHealth(kernel, king, 7000u));
    keep_players();
    step();
    require(has_status(king, 1022u) && !has_status(king, 1021u));
    const std::vector<KernelServerEntityState> doors = all_of(portal_template);
    require(doors.size() == 1u);
    const float door_near = flat_distance(doors[0].position, state_of(near_player).position);
    std::printf("[phases] 50%%: door %.1f m from the nearest player\n", door_near);
    require(door_near >= 7.5f && door_near <= 12.5f);
    bool near_slipped = false, far_slipped = false, king_slipped = false, unit_slipped = false;
    std::uint32_t units = 0;
    std::array<std::uint32_t, KERNEL_MAX_WEAPON_SLOTS> hold_commits{};
    for (int tick = 0; tick < 400; ++tick) {
        keep_players();
        step();
        near_slipped = near_slipped || has_status(near_player, 1009u);
        far_slipped = far_slipped || has_status(far_player, 1009u);
        king_slipped = king_slipped || has_status(king, 1009u);
        const std::vector<KernelServerEntityState> gingerbread = all_of(gingerbread_template);
        units = std::max(units, static_cast<std::uint32_t>(gingerbread.size()));
        for (const KernelServerEntityState& unit : gingerbread) {
            if (flat_distance(unit.position, state_of(king).position) < 20.0f &&
                has_status(unit.net_id, 1009u)) {
                unit_slipped = true;
            }
        }
        const KernelServerEntityState self = state_of(king);
        hold_commits[self.active_weapon_slot] =
            std::max(hold_commits[self.active_weapon_slot], self.action.commit_count);
    }
    std::printf("[phases] 50%%: slip near %d far %d king %d unit %d; units %u; hold commits "
                "fire %u ice %u lightning %u slam %u triple %u cone %u bolts %u\n",
                near_slipped, far_slipped, king_slipped, unit_slipped, units, hold_commits[0],
                hold_commits[1], hold_commits[2], hold_commits[3], hold_commits[4],
                hold_commits[5], hold_commits[6]);
    require(near_slipped && far_slipped && !king_slipped && unit_slipped);
    require(units == 3u);
    require(has_status(king, 1022u));
    for (std::size_t slot = 1; slot < hold_commits.size(); ++slot) require(hold_commits[slot] == 0u);
    for (int tick = 0; tick < 60; ++tick) { keep_players(); step(); }
    require(!has_status(king, 1022u));
    require(!has_status(near_player, 1009u) && !has_status(far_player, 1009u));
    // Clear the floor for P3.
    for (const KernelServerEntityState& unit : all_of(gingerbread_template)) {
        (void)Kernel_ServerDestroyEntity(kernel, unit.net_id, KernelDespawnReason_Expired);
    }
    place(king, {40.0f, 0.0f, 0.0f});
    place(near_player, {25.0f, 0.0f, -5.0f});
    place(far_player, {23.0f, 0.0f, 5.0f});

    // P3 (20%): king_phase_low, a hold, and he backs off past 20 m.
    // Burn from 4 over 20%: it stops on 20% (M5, the last gate).
    require(Kernel_ServerSetEntityHealth(kernel, king, 3004u));
    require(Kernel_ServerApplyStatusEffect(kernel, king, 1001u, 0u));
    for (int tick = 0; tick < 30 && !has_status(king, 1021u); ++tick) {
        keep_players();
        step();
    }
    require(state_of(king).hp == 3000u && has_status(king, 1015u));
    require(has_status(king, 1021u) && has_status(king, 1022u) && has_status(king, 1020u));
    // Doors: 1 + 2 players, the nearest player's first, then the other's.
    std::vector<std::uint32_t> door_ids;
    const auto count_doors = [&]() {
        std::uint32_t fresh = 0;
        for (const KernelServerEntityState& door : all_of(portal_template)) {
            if (std::find(door_ids.begin(), door_ids.end(), door.net_id) != door_ids.end()) continue;
            door_ids.push_back(door.net_id);
            ++fresh;
        }
        return fresh;
    };
    {
        const std::vector<KernelServerEntityState> low_doors = all_of(portal_template);
        require(low_doors.size() == 3u);
        std::uint32_t by_near = 0, by_far = 0;
        for (const KernelServerEntityState& door : low_doors) {
            const float to_near = flat_distance(door.position, state_of(near_player).position);
            const float to_far = flat_distance(door.position, state_of(far_player).position);
            std::printf("[phases] 20%%: door %.1f m from near, %.1f m from far\n", to_near, to_far);
            by_near += to_near >= 7.5f && to_near <= 12.5f ? 1u : 0u;
            by_far += to_far >= 7.5f && to_far <= 12.5f ? 1u : 0u;
        }
        require(by_near >= 1u && by_far >= 1u);
        (void)count_doors();
    }
    float nearest = 0.0f;
    for (int tick = 0; tick < 200; ++tick) {
        keep_players();
        step();
        const KernelServerEntityState self = state_of(king);
        nearest = std::min(flat_distance(self.position, state_of(near_player).position),
                           flat_distance(self.position, state_of(far_player).position));
    }
    std::printf("[phases] P3: nearest player %.1f m after the hold, hp %u\n", nearest,
                state_of(king).hp);
    require(nearest > 18.0f);
    require(state_of(king).hp == 3000u);
    // P3 waves: another every 900 ticks (lightning casts may put one off),
    // each holding him again.
    std::uint32_t waves = 0, wave_doors = 0, most_live = 0;
    bool held_at_wave = false;
    std::size_t live_at_wave = 0;
    const std::uint32_t warrior_template = template_id_of(config, "gingerbread_warrior");
    for (int tick = 200; tick < 1500; ++tick) {
        const std::size_t live =
            all_of(gingerbread_template).size() + all_of(warrior_template).size();
        keep_players();
        step();
        most_live = std::max(most_live, static_cast<std::uint32_t>(
            all_of(gingerbread_template).size() + all_of(warrior_template).size()));
        const std::uint32_t fresh = count_doors();
        if (fresh > 0u) {
            ++waves;
            wave_doors += fresh;
            held_at_wave = has_status(king, 1022u);
            live_at_wave = live;
            std::printf("[phases] P3 wave at tick %d: %u doors, %zu live\n", tick, fresh, live);
        }
    }
    std::printf("[phases] P3: %u live at most under max_live_units %u\n", most_live, kMaxLiveUnits);
    // 1 + 2 doors, or as many whole doors of three as fit under the ceiling.
    const std::uint32_t fit =
        (kMaxLiveUnits - std::min<std::uint32_t>(kMaxLiveUnits, live_at_wave)) / 3u;
    require(waves == 1u && wave_doors == std::min(3u, fit) && wave_doors >= 1u && held_at_wave);
    require(most_live <= kMaxLiveUnits);

    Kernel_Destroy(kernel);
    std::printf("king_boss_phases_test passed\n");
    return 0;
}
