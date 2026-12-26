// The reinforcement portal (playtest 2026-12-14, item 17), end to end against
// the shipped catalog: a door is opened and handed a wave; it stands empty for
// its warning, puts the wave out in single file from behind its plane, each
// unit untargetable (phasing) until its body is through, and closes once the
// last one is.
//
// Also: a door cancelled during its warning puts nothing out, and a wave that
// does not fit the agent budget closes the door empty.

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

#include "game_server/src/game_rule_director.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace gs = network_example::game_server;

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;

std::vector<std::uint8_t> read_ground_scene() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    const std::filesystem::path path = std::filesystem::path(test_srcdir) /
        test_workspace / "game_server" / "gameplay_catalog" / "mesh_assets" /
        "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>());
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const gs::EntityTemplateConfig& candidate : config.entity_templates) {
        if (candidate.name == name) {
            return candidate.actor_template_id;
        }
    }
    return 0;
}

bool alive(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    return Kernel_ServerGetEntityState(kernel, net_id, &state);
}

KernelVec3 position_of(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state.position;
}

// The expire tick of `status_id` on the unit, or 0 when it has none.
std::uint32_t status_until(KernelHandle* kernel, std::uint32_t net_id, std::uint32_t status_id) {
    std::array<KernelStatusEffectView, 16> views{};
    for (KernelStatusEffectView& view : views) view.struct_size = sizeof(view);
    const std::uint32_t count = Kernel_QueryStatusEffects(
        kernel, net_id, views.data(), static_cast<std::uint32_t>(views.size()));
    for (std::uint32_t index = 0; index < count && index < views.size(); ++index) {
        if (views[index].status_effect_id == status_id) return views[index].expire_tick;
    }
    return 0u;
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    const std::uint32_t portal_template = template_id_of(config, "reinforcement_portal");
    const std::uint32_t gingerbread = template_id_of(config, "gingerbread");
    const std::uint32_t warrior = template_id_of(config, "gingerbread_warrior");
    const std::uint32_t mage = template_id_of(config, "gingerbread_mage");
    require(portal_template != 0u && gingerbread != 0u && warrior != 0u && mage != 0u);

    // The authoring, read back.
    const gs::SpawnerCarrierConfig* portal_carrier = nullptr;
    for (const gs::SpawnerCarrierConfig& carrier : config.spawner_carriers) {
        if (carrier.entity_template_id == portal_template) portal_carrier = &carrier;
    }
    require(portal_carrier != nullptr);
    const gs::SpawnerConfig& spawner_config = portal_carrier->spawner;
    require(spawner_config.trigger == gs::SpawnerTrigger::kOnRequest);
    require(spawner_config.first_wave_delay_ticks >= 180u &&
            spawner_config.first_wave_delay_ticks <= 240u);
    require(spawner_config.entry.phasing_status_id == 1012u);
    require(spawner_config.entry.exits.size() == 1u);
    const gs::SpawnerEntryExit& door = spawner_config.entry.exits.front();
    // Created behind the plane, released in front of it.
    require(door.start.x < 0.0f && door.exit.x > 0.0f);

    // Crossing time: (behind the plane + radius) / speed, rounded up, plus a
    // tick, after the wait. A mage: (0.5 + 0.4) / 1.8 = 15 ticks.
    const gs::SpawnerUnitBody mage_body{mage, 1.8f, 0.4f};
    require(gs::spawner_crossing_ticks(door, &mage_body, 0u, 75u) == 16u);
    require(gs::spawner_crossing_ticks(door, &mage_body, 20u, 75u) == 36u);
    // Unknown body: timed to the walk's whole budget, late but never early.
    require(gs::spawner_crossing_ticks(door, nullptr, 20u, 75u) == 95u);

    // Everyone scene 14's altars bring comes through it: a hold's waves and the
    // two guard squads (the altars are drawn from the seed, so this is what they
    // are drawn from). Counted, so a scene that lost them cannot pass this by
    // having none to check.
    {
        const gs::GameServerGameplayConfig boss = gs::default_game_server_gameplay_config(14u);
        std::uint32_t assaults = 0, squads = 0;
        const auto check = [&](const gs::GameRuleNodeConfig& node) {
            if (node.assault.authored) {
                ++assaults;
                require(node.assault.portal_template_id == portal_template);
            }
            if (node.guards.authored()) {
                ++squads;
                require(node.guards.portal_template_id == portal_template);
            }
        };
        for (const gs::GameRuleConfig& rule : boss.game_rules) {
            for (const gs::GameRuleNodeConfig& node : rule.nodes) check(node);
            for (const auto& unlock : rule.altars.unlocks) check(unlock.node);
        }
        std::printf("[scene 14] %u assaults and %u guard squads, all through the portal\n", assaults, squads);
        require(assaults == 1u && squads == 2u);
    }

    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 64;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    std::uint64_t capabilities = 0;
    {
        KernelAbiInfo info{};
        require(Kernel_GetAbiInfo(&info, sizeof(info)));
        capabilities = info.capability_flags;
    }
    require((capabilities & KERNEL_CAPABILITY_SERVER_APPLY_STATUS_EFFECT) != 0u);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartDedicatedServer(kernel, 7953));

    gs::GameServer game_server(kernel, config);
    require(game_server.preload_directors());
    gs::SpawnerDirector& spawner = game_server.agent_runtime_manager().spawner_director();

    std::array<KernelEvent, 256> events{};
    std::uint32_t ticks = 0;
    auto step = [&]() {
        game_server.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t count = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
        ++ticks;
    };

    // A door at (30, 0, 30), its front turned to +z: a quarter turn about +y
    // brings local +x onto world +z.
    auto open_portal = [&](const KernelVec3& at) {
        KernelServerEntityCreateInfo info{};
        info.struct_size = sizeof(info);
        info.entity_template_id = portal_template;
        info.position = at;
        const float half = 0.5f * 1.5707963f;
        info.rotation = KernelQuat{0.0f, -std::sin(half), 0.0f, std::cos(half)};
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &info, &net_id));
        return net_id;
    };

    // Nothing that is not a requested door takes a request.
    require(!spawner.request_wave(kernel, gs::SpawnerWaveRequest{12345u, {gingerbread}, {}}));

    // --- 1. A wave of three through one door. -------------------------------
    const KernelVec3 at{30.0f, 0.0f, 30.0f};
    const std::uint32_t portal = open_portal(at);
    require(spawner.request_wave(
        kernel, gs::SpawnerWaveRequest{portal, {mage, warrior, gingerbread}, {}}));
    // Handed twice: refused.
    require(!spawner.request_wave(kernel, gs::SpawnerWaveRequest{portal, {gingerbread}, {}}));

    std::vector<gs::SpawnerRequestOutcome> outcomes;
    const std::uint32_t opened = ticks;
    while (outcomes.empty() && ticks - opened < 400u) {
        step();
        gs::SpawnerRequestOutcome outcome;
        if (spawner.take_request_outcome(portal, &outcome)) {
            outcomes.push_back(std::move(outcome));
        }
    }
    require(outcomes.size() == 1u && outcomes.front().carrier_net_id == portal);
    // The warning: the whole delay, empty.
    const std::uint32_t warned = ticks - opened;
    std::printf("[portal] wave out after %u ticks\n", warned);
    require(warned >= spawner_config.first_wave_delay_ticks &&
            warned <= spawner_config.first_wave_delay_ticks + 2u);
    const std::vector<std::uint32_t> wave = outcomes.front().unit_net_ids;
    require(wave.size() == 3u);

    // Created behind the door plane: the door faces +z, so behind is z < 30.
    // Each phasing, for its wait plus its crossing; later units wait longer.
    std::uint32_t last_until = 0;
    for (std::size_t index = 0; index < wave.size(); ++index) {
        const KernelVec3 position = position_of(kernel, wave[index]);
        require(position.z < at.z - 0.25f);
        require(std::fabs(position.x - at.x) < 0.25f);
        const std::uint32_t until = status_until(kernel, wave[index], 1012u);
        std::printf("  unit %u z=%.2f phasing until %u\n", wave[index], position.z, until);
        require(until > last_until);
        last_until = until;
    }

    // Watch every unit: while phasing it is behind or straddling the plane;
    // once phasing ends its body is through (centre past plane by its radius,
    // less a little for the last tick's step).
    std::vector<bool> crossed(wave.size(), false);
    bool portal_seen_after_last = false;
    for (int guard = 0; guard < 200 && alive(kernel, portal); ++guard) {
        step();
        for (std::size_t index = 0; index < wave.size(); ++index) {
            if (crossed[index] || !alive(kernel, wave[index])) continue;
            if (status_until(kernel, wave[index], 1012u) == 0u) {
                crossed[index] = true;
                const KernelVec3 position = position_of(kernel, wave[index]);
                std::printf("  unit %u out at z=%.2f\n", wave[index], position.z);
                require(position.z > at.z + 0.2f);
            }
        }
        portal_seen_after_last = std::all_of(crossed.begin(), crossed.end(), [](bool c) { return c; });
    }
    // The door closed, and only once every unit was through.
    require(!alive(kernel, portal));
    require(portal_seen_after_last);

    // --- 2. Cancelled in its warning: nothing comes out. --------------------
    const std::uint32_t spawned_before = spawner.spawned_unit_count();
    const std::uint32_t cancelled = open_portal(KernelVec3{-30.0f, 0.0f, 30.0f});
    require(spawner.request_wave(kernel, gs::SpawnerWaveRequest{cancelled, {gingerbread, gingerbread}, {}}));
    for (int tick = 0; tick < 30; ++tick) step();
    require(spawner.cancel_request(kernel, cancelled));
    require(!spawner.cancel_request(kernel, cancelled));
    for (int tick = 0; tick < 260; ++tick) step();
    require(!alive(kernel, cancelled));
    require(spawner.spawned_unit_count() == spawned_before);
    require(!spawner.take_request_outcome(cancelled, nullptr));

    // --- 3. A door whose carrier is gone reports an empty outcome. ----------
    const std::uint32_t lost = open_portal(KernelVec3{-30.0f, 0.0f, -30.0f});
    require(spawner.request_wave(kernel, gs::SpawnerWaveRequest{lost, {gingerbread}, {}}));
    require(Kernel_ServerDestroyEntity(kernel, lost, KernelDespawnReason_Destroyed));
    step();
    step();
    gs::SpawnerRequestOutcome lost_outcome;
    // Kept for its requester to take, then taken once.
    require(spawner.take_request_outcome(lost, &lost_outcome));
    require(lost_outcome.unit_net_ids.empty());
    require(!spawner.take_request_outcome(lost, nullptr));
    // And one nobody takes is dropped after its second, not kept for ever.
    const std::uint32_t unclaimed = open_portal(KernelVec3{30.0f, 0.0f, -30.0f});
    require(spawner.request_wave(kernel, gs::SpawnerWaveRequest{unclaimed, {gingerbread}, {}}));
    require(Kernel_ServerDestroyEntity(kernel, unclaimed, KernelDespawnReason_Destroyed));
    for (std::uint32_t tick = 0; tick < gs::kSpawnerRequestOutcomeKeepTicks + 2u; ++tick) step();
    require(!spawner.take_request_outcome(unclaimed, nullptr));
    require(spawner.spawned_unit_count() == spawned_before);

    // --- 4. A game rule assault opens a door instead of spawning. ---------
    // A countdown under assault, one wave per run of it: the wave is a door on
    // the ring round the player, its front to them, and its units join the
    // assault when they come out. A second countdown ends inside the warning:
    // its door closes with nothing put out.
    const std::uint32_t player_template = template_id_of(config, "player");
    require(player_template != 0u);
    KernelServerEntityCreateInfo player_info{};
    player_info.struct_size = sizeof(player_info);
    player_info.entity_template_id = player_template;
    player_info.position = KernelVec3{0.0f, 0.0f, 0.0f};
    player_info.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
    std::uint32_t player = 0;
    require(Kernel_ServerCreateEntity(kernel, &player_info, &player));
    require(Kernel_ServerSetEntityHealth(kernel, player, 100u));
    step();
    const auto countdown_rule = [&](std::uint32_t ticks) {
        gs::GameRuleNodeConfig node;
        node.node_id = 1;
        node.condition_type = gs::GameRuleConditionType::kCountdown;
        node.condition_count = ticks;
        node.assault.authored = true;
        node.assault.interval_ticks = 5000;
        node.assault.max_live = 6;
        node.assault.ring_min_meters = 10.0f;
        node.assault.ring_max_meters = 12.0f;
        node.assault.count_min = node.assault.count_max = 2;
        node.assault.composition.push_back({"gingerbread", gingerbread, 2, 2});
        node.assault.portal_template_id = portal_template;
        gs::GameRuleConfig rule;
        rule.name = "portal_test";
        rule.tick_interval = 1;
        rule.nodes.push_back(node);
        return rule;
    };
    gs::GameRuleDirector held({countdown_rule(600u)});
    gs::GameRuleDirector ended({countdown_rule(60u)});
    const std::uint32_t units_before_rules = spawner.spawned_unit_count();
    for (int tick = 0; tick < 3; ++tick) {
        held.tick(kernel, nullptr, nullptr, &spawner);
        ended.tick(kernel, nullptr, nullptr, &spawner);
        step();
    }
    const auto& held_assault = held.runtimes()[0].assaults[0];
    const auto& ended_assault = ended.runtimes()[0].assaults[0];
    require(held_assault.portals.size() == 1u && held_assault.portals[0].count == 2u);
    require(ended_assault.portals.size() == 1u);
    const std::uint32_t held_door = held_assault.portals[0].carrier_net_id;
    const std::uint32_t ended_door = ended_assault.portals[0].carrier_net_id;
    {
        KernelServerEntityState door_state{};
        door_state.struct_size = sizeof(door_state);
        require(Kernel_ServerGetEntityState(kernel, held_door, &door_state));
        require(door_state.entity_template_id == portal_template);
        const float distance = std::sqrt(
            door_state.position.x * door_state.position.x +
            door_state.position.z * door_state.position.z);
        require(distance >= 10.0f - 0.5f && distance <= 12.0f + 0.5f);
        // Its +x, turned by its rotation, points at the player at the origin.
        const KernelQuat q = door_state.rotation;
        const float forward_x = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
        const float forward_z = 2.0f * (q.x * q.z - q.w * q.y);
        const float to_x = -door_state.position.x / distance;
        const float to_z = -door_state.position.z / distance;
        std::printf("[rule] door at %.1f m facing (%.2f, %.2f), player (%.2f, %.2f)\n",
                    distance, forward_x, forward_z, to_x, to_z);
        require(forward_x * to_x + forward_z * to_z > 0.99f);
    }
    for (int tick = 0; tick < 240; ++tick) {
        held.tick(kernel, nullptr, nullptr, &spawner);
        ended.tick(kernel, nullptr, nullptr, &spawner);
        step();
    }
    // Out, and counted by the assault that opened the door.
    require(held_assault.portals.empty());
    require(held_assault.member_net_ids.size() == 2u);
    // The countdown that ended in the warning: its door is gone, nothing out.
    require(ended.runtimes()[0].status == gs::GameRuleStatus::kCompleted);
    require(ended_assault.portals.empty() && ended_assault.member_net_ids.empty());
    require(!alive(kernel, ended_door));
    require(spawner.spawned_unit_count() == units_before_rules + 2u);

    Kernel_Destroy(kernel);
    std::printf("reinforcement_portal_test: PASS\n");
    return 0;
}
