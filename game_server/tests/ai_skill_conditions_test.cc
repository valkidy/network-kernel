// W5b (M3, AI `when` for every skill type): a weapon skill obeys its
// `when`, `once` and `shared` like an item skill does. The shipped mage gets
// the Grenade Launcher ("rocket" below) as a second weapon, usable only with speed_up on.
//   - without the status it never fires the rocket;
//   - with it, once: exactly one rocket however long the status lasts;
//   - two mages sharing a group of one place: one rocket between them.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include <yaml-cpp/yaml.h>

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

// Grenade Launcher (the player Rocket this used was removed 2026-12-26).
constexpr std::uint32_t kLauncher = 129u;
constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};

std::vector<std::uint8_t> read_ground_scene() {
    const fs::path path = fs::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") /
        "game_server" / "gameplay_catalog" / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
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

std::uint32_t create(KernelHandle* kernel, std::uint32_t template_id, const KernelVec3& position) {
    require(template_id != 0u);
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_template_id = template_id;
    create_info.position = position;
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



fs::path catalog_root() {
    return fs::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") / "game_server" /
        "gameplay_catalog";
}

std::size_t slot_of(const KernelServerEntityState& state, std::uint32_t weapon_id) {
    for (std::size_t slot = 0; slot < state.weapon_slot_count; ++slot) {
        if (state.weapon_ids[slot] == weapon_id) return slot;
    }
    return KERNEL_MAX_WEAPON_SLOTS;
}


struct Scenario {
    const char* label;
    int mages = 1;
    bool once = false;
    bool shared = false;
    std::uint16_t port = 0;
};

// Rockets fired by all the mages: `quiet` ticks without the status, then
// `boosted` ticks with it.
std::uint32_t rockets_fired(const Scenario& scenario, int quiet, int boosted,
                            std::uint32_t* rockets_while_quiet) {
    const fs::path root = fs::path(std::getenv("TEST_TMPDIR")) / scenario.label;
    fs::remove_all(root);
    fs::copy(catalog_root(), root, fs::copy_options::recursive);
    const fs::path mage_file = root / "entity_templates" / "31_gingerbread_mage.yaml";
    YAML::Node mage = YAML::LoadFile(mage_file.string());
    mage["weapon_slots"].push_back(static_cast<int>(kLauncher));
    YAML::Node rocket;
    rocket["use"]["type"] = "weapon";
    rocket["use"]["value"] = static_cast<int>(kLauncher);
    rocket["when"]["range_meters"]["min"] = 4.0;
    rocket["when"]["range_meters"]["max"] = 25.0;
    rocket["when"]["status"] = "speed_up";
    rocket["cooldown_ticks"] = 60;
    rocket["weight"] = 50;
    if (scenario.once) rocket["once"] = true;
    if (scenario.shared) {
        rocket["shared"]["group"] = "test_rocket";
        rocket["shared"]["max_active"] = 1;
        rocket["shared"]["cooldown_ticks"] = 100000;
    }
    mage["ai"]["skills"].push_back(rocket);
    YAML::Emitter out;
    out << mage;
    std::ofstream(mage_file) << out.c_str() << "\n";

    gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file((root / "gameplay_catalog.yaml").string());
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    config.preload_director_template_ids.clear();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 64;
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
    require(Kernel_StartDedicatedServer(kernel, scenario.port));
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

    // Agents face -x: the player 12 m that way from each, inside both reaches.
    std::vector<std::uint32_t> mages;
    for (int index = 0; index < scenario.mages; ++index) {
        mages.push_back(create(kernel, template_id_of(config, "gingerbread_mage"),
                               {0.0f, 0.0f, 3.0f * static_cast<float>(index)}));
    }
    const std::uint32_t player =
        create(kernel, template_id_of(config, "player"), {-12.0f, 0.0f, 0.0f});
    KernelAgentVisionConfig vision{};
    vision.struct_size = sizeof(vision);
    vision.camp = KernelAgentCamp_PlayerSide;
    require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
    const std::uint16_t full_hp = state_of(player).max_hp;

    step();
    std::vector<KernelServerEntityState> before;
    for (std::uint32_t id : mages) before.push_back(state_of(id));
    const std::size_t rocket_slot = slot_of(before.front(), kLauncher);
    require(rocket_slot < KERNEL_MAX_WEAPON_SLOTS);
    std::uint32_t rockets = 0;
    for (int tick = 0; tick < quiet + boosted; ++tick) {
        if (tick == quiet) {
            *rockets_while_quiet = rockets;
            for (std::uint32_t id : mages) {
                require(Kernel_ServerApplyStatusEffect(
                    kernel, id, 1003u, static_cast<std::uint32_t>(boosted + 30)));
            }
        }
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        step();
        for (std::size_t index = 0; index < mages.size(); ++index) {
            const KernelServerEntityState after = state_of(mages[index]);
            if (after.ammo[rocket_slot] < before[index].ammo[rocket_slot]) {
                rockets += before[index].ammo[rocket_slot] - after.ammo[rocket_slot];
            }
            before[index] = after;
        }
    }
    Kernel_Destroy(kernel);
    std::printf("[%s] rockets %u (quiet %u)\n", scenario.label, rockets,
                *rockets_while_quiet);
    return rockets;
}

}  // namespace

int main() {
    std::uint32_t quiet = 0;
    // Control: gated by the status alone, it fires the rocket again and again.
    const std::uint32_t gated =
        rockets_fired({"gated", 1, false, false, 7961}, 300, 600, &quiet);
    require(quiet == 0u);
    require(gated >= 3u);
    const std::uint32_t once =
        rockets_fired({"once", 1, true, false, 7962}, 300, 600, &quiet);
    require(quiet == 0u);
    require(once == 1u);
    const std::uint32_t shared =
        rockets_fired({"shared", 2, false, true, 7963}, 300, 600, &quiet);
    require(quiet == 0u);
    require(shared == 1u);
    std::printf("ai_skill_conditions_test passed\n");
    return 0;
}
