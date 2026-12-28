// Riding is data: the shipped catalog with nothing changed but YAML -- a
// `riding:` block on each of the four mages, `mount:` on the mount test map's
// (scene 106) wave -- puts a mage on the gingerbread mount and has it cast from
// there, while the mount circles and charges the same player.
//
//   A  each mage, carried to a player its mount cannot see yet; then, for a minute: seated all along, turned with its mount,
//      casting at the player its mount fights, and hitting it;
//   B  a skill asked for `when: {status: riding}` stops when it is thrown, and
//      the others go on on foot.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;
constexpr std::uint32_t kSlot = 1u;
constexpr std::uint32_t kMount = 48u;
constexpr std::uint32_t kRiding = 1023u;
constexpr std::uint32_t kRidden = 1024u;

void edit(const std::filesystem::path& file, const std::string& from, const std::string& to) {
    std::string text;
    {
        std::ifstream in(file, std::ios::binary);
        require(in.good());
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const std::size_t at = text.find(from);
    require(at != std::string::npos);
    // The file is a link to the shipped one until here.
    std::filesystem::remove(file);
    std::ofstream(file, std::ios::binary) << text.replace(at, from.size(), to);
}

// The shipped catalog, every file a link, in a directory of its own.
std::filesystem::path catalog_copy(const std::string& name) {
    namespace fs = std::filesystem;
    const char* tmp = std::getenv("TEST_TMPDIR");
    require(tmp != nullptr);
    const fs::path dir = fs::path(tmp) / name;
    fs::create_directories(dir);
    for (const fs::directory_entry& e : fs::directory_iterator(fs::absolute("game_server/gameplay_catalog"))) {
        const std::string leaf = e.path().filename().string();
        if (leaf == "entity_templates" || leaf == "scene_templates") {
            fs::create_directories(dir / leaf);
            for (const fs::directory_entry& f : fs::directory_iterator(e.path())) {
                fs::create_symlink(f.path(), dir / leaf / f.path().filename());
            }
        } else {
            fs::create_symlink(e.path(), dir / leaf);
        }
    }
    return dir;
}

float across(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

}  // namespace

struct Mage {
    const char* file;
    const char* name;
    std::uint32_t id;
    // Its weapon only from the saddle.
    bool only_riding;
};

void run(const Mage& mage, std::uint16_t port) {
    const std::filesystem::path dir = catalog_copy(
        std::string(mage.name) + (mage.only_riding ? "_saddle" : ""));
    edit(dir / "entity_templates" / mage.file, "\nweapon_slots:",
        "\nriding: {mount: gingerbread_mount, rider_status: riding, mount_status: ridden, "
        "thrown_ticks: 60}\nweapon_slots:");
    if (mage.only_riding) {
        edit(dir / "entity_templates" / mage.file, "when: {range_meters:",
            "when: {status: riding, range_meters:");
    }
    edit(dir / "scene_templates" / "106_scene_mount_test.yaml",
        "count: 1, entity_template: gingerbread_mount",
        "count: 1, mount: gingerbread_mount, entity_template: " + std::string(mage.name));
    gs::SceneCatalogSource source;
    source.catalog_file = (dir / "gameplay_catalog.yaml").string();
    gs::PreparedScene scene = gs::prepare_scene(source, "mount_test", kSlot);
    if (!scene.ok) std::fprintf(stderr, "%s\n", scene.error.c_str());
    require(scene.ok);
    const gs::GameServerGameplayConfig& config = scene.config;
    const gs::KernelGameplayCatalogStorage storage = gs::build_kernel_gameplay_catalog(config);

    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 16384;
    kernel_config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    KernelSessionRulesConfig rules{};
    rules.struct_size = sizeof(rules);
    rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
    require(Kernel_SetSessionRules(kernel, &rules));
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr));
    KernelStaticSceneSlotConfig ground{};
    ground.struct_size = sizeof(ground);
    ground.slot = kSlot;
    ground.artifact_bytes = scene.collision_artifact.data();
    ground.artifact_size = static_cast<std::uint32_t>(scene.collision_artifact.size());
    ground.scene_id = config.static_collision_scene.scene_id;
    ground.collider_id = config.static_collision_scene.collider_id + kSlot;
    ground.collision_layer = config.static_collision_scene.collision_layer;
    ground.offset = config.scene_offset;
    require(Kernel_AddStaticSceneSlot(kernel, &ground));
    {
        gs::AgentRuntimeManager manager(kernel, config);
        manager.set_scene_bounds(gs::scene_slot_bounds(kSlot));
        require(manager.preload_directors());
        require(manager.patrol_navigation().valid());

        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = gs::kEntityTypeActor;
        create.actor_type = gs::kActorTypePlayer;
        create.entity_template_id = config.player.actor_template_id;
        create.actor_template_id = config.player.actor_template_id;
        create.position = config.player.spawn_position;
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t player = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &player));
        require(Kernel_ServerSetEntityWeaponMechanics(
            kernel, player, &config.weapons.definitions[0]));

        const auto state_of = [&](std::uint32_t net_id) {
            KernelServerEntityState state{};
            state.struct_size = sizeof(state);
            require(Kernel_ServerGetEntityState(kernel, net_id, &state));
            return state;
        };
        const auto alive = [&](std::uint32_t template_id) {
            std::vector<KernelServerEntityState> all(256);
            for (auto& state : all) state.struct_size = sizeof(state);
            all.resize(std::min<std::uint32_t>(256u, Kernel_ServerQueryEntities(
                kernel, gs::kEntityTypeActor, all.data(), 256u)));
            all.erase(std::remove_if(all.begin(), all.end(), [&](const KernelServerEntityState& s) {
                return s.entity_template_id != template_id || s.hp == 0u;
            }), all.end());
            return all;
        };
        const auto has_status = [&](std::uint32_t net_id, std::uint32_t status) {
            std::vector<KernelStatusEffectView> views(32);
            for (auto& view : views) view.struct_size = sizeof(view);
            views.resize(std::min<std::uint32_t>(
                32u, Kernel_QueryStatusEffects(kernel, net_id, views.data(), 32u)));
            return std::any_of(views.begin(), views.end(), [&](const KernelStatusEffectView& v) {
                return v.status_effect_id == status;
            });
        };
        const auto agent_of = [&](std::uint32_t net_id) -> const gs::AgentRuntimeState& {
            for (const gs::AgentRuntimeState& agent : manager.agents()) {
                if (agent.net_id == net_id) return agent;
            }
            require(false);
            std::abort();
        };
        const std::uint16_t full = state_of(player).max_hp;
        const KernelQuat upright{0.0f, 0.0f, 0.0f, 1.0f};
        KernelVec3 stand = config.player.spawn_position;
        bool held = false;
        const auto step = [&] {
            require(Kernel_ServerSetEntityHealth(kernel, player, full));
            if (held) require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &upright));
            manager.tick(kTick);
            Kernel_Update(kernel, kTick);
        };
        const auto stand_near = [&](std::uint32_t net_id, float meters) {
            const KernelVec3 at = state_of(net_id).position;
            const KernelVec3 from = state_of(player).position;
            const float gap = across(from, at);
            stand = {at.x + (from.x - at.x) * meters / gap, at.y, at.z + (from.z - at.z) * meters / gap};
            require(manager.patrol_navigation().snap(stand, 3.0f, &stand));
            stand.y += 0.05f;
            held = true;
        };
        const auto seated = [&](std::uint32_t rider, std::uint32_t mount) {
            return state_of(rider).carrier_entity_id == mount;
        };

        // A.
        for (int tick = 0; tick < 60 && alive(kMount).empty(); ++tick) step();
        require(alive(kMount).size() == 1u && alive(mage.id).size() == 1u);
        for (int tick = 0; tick < 45; ++tick) step();
        const std::uint32_t mount = alive(kMount).front().net_id;
        const std::uint32_t rider = alive(mage.id).front().net_id;
        require(seated(rider, mount) && has_status(rider, kRiding) && has_status(mount, kRidden));
        // 26 m off, in the mage's sight and past its mount's: carried there.
        stand_near(mount, 26.0f);
        for (int tick = 0; tick < 240; ++tick) step();
        const float closed = across(state_of(mount).position, stand);
        std::printf("%s: from 26 m to %.1f m\n", mage.name, closed);
        require(closed < 20.0f);
        stand_near(mount, 15.0f);
        std::uint32_t cast = 0;
        const auto casts_now = [&] {
            const KernelServerEntityState on = state_of(rider);
            if (on.action.phase == KernelActionPhase_None || on.is_reloading != 0u ||
                on.action.action_instance_id == cast) {
                return false;
            }
            cast = on.action.action_instance_id;
            return true;
        };
        int casts = 0;
        int spells = 0;
        int strikes = 0;
        int charges = 0;
        bool was_charging = false;
        for (int tick = 0; tick < 1800; ++tick) {
            step();
            require(seated(rider, mount));
            const KernelQuat a = state_of(rider).rotation;
            const KernelQuat b = state_of(mount).rotation;
            require(std::fabs(a.y * b.y + a.w * b.w) > 0.999f);
            if (casts_now()) {
                ++casts;
                require(agent_of(rider).sentry.target == player);
                // It sees less far than some of them do.
                require(tick < 30 || agent_of(mount).sentry.target == player);
            }
            const int lost = full - state_of(player).hp;
            strikes += lost == 45 || lost == 40;
            spells += lost > 0 && lost != 45 && lost != 40;
            const bool charging =
                (state_of(mount).visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
            charges += charging && !was_charging;
            was_charging = charging;
        }
        std::printf("%s: a minute in the saddle, %d casts and %d ticks hurt by them; "
                    "the mount %d charges, %d hits\n",
            mage.name, casts, spells, charges, strikes);
        require(casts >= 5 && spells >= 3 && charges >= 3 && strikes >= 3);

        // B.
        require(Kernel_ServerSetEntityHealth(kernel, mount, 0u));
        for (int tick = 0; tick < 90; ++tick) step();
        require(!seated(rider, mount) && !has_status(rider, kRiding));
        stand_near(rider, 12.0f);
        int afoot = 0;
        (void)casts_now();
        for (int tick = 0; tick < 900; ++tick) {
            step();
            afoot += casts_now();
        }
        std::printf("%s: on foot, %d casts in 30 s\n", mage.name, afoot);
        require(mage.only_riding ? afoot == 0 : afoot >= 2);
    }
    Kernel_Destroy(kernel);
}

int main() {
    run({"31_gingerbread_mage.yaml", "gingerbread_mage", 31u, false}, 8529);
    run({"31_gingerbread_mage.yaml", "gingerbread_mage", 31u, true}, 8529);
    run({"45_gingerbread_mage_ice.yaml", "gingerbread_mage_ice", 45u, false}, 8529);
    run({"46_gingerbread_mage_lightning.yaml", "gingerbread_mage_lightning", 46u, false}, 8529);
    run({"47_gingerbread_mage_arcane.yaml", "gingerbread_mage_arcane", 47u, false}, 8529);
    std::puts("mounted_mage_test passed");
    return 0;
}
