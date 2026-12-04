// What the patrols do on level_forest_216, and what they cost a tick.
//
// The level the way GameServer::commit_scene loads it: prepare_scene into
// slot 1 (a seeded forest roll, its collision artifact and navmesh), the
// kernel's static scene slot, and the real AgentRuntimeManager with the
// level's own config -- its patrols (scene 13 lists them) and the catalog's
// budgets. Four players stand still in opposite corners, ~150 m apart: a trio
// and a loner, so neither counts the other's squads as near. Players are healed every second so a death does not end
// the measurement.
//
// Reported, not asserted. Run it with
//   bazel run -c opt //game_server:forest_patrol_soak
// FOREST_SOAK_SEEDS="1,2,3" picks the rolls, FOREST_SOAK_SECONDS the length.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_director.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_placement.h"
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

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint32_t kSlot = 1u;
// ring.max_meters: a squad whose point is this close is "near you".
constexpr float kThreatMeters = 60.0f;
// The mage's vision: a squad MEMBER this close is engaging. The squad's
// point stops (holds) when its members break off to fight, and archers fight
// from ~34 m, so the point alone never came this close to the loner.
constexpr float kContactMeters = 30.0f;

std::filesystem::path runfiles_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    return std::filesystem::path(test_srcdir) /
        (test_workspace != nullptr ? test_workspace : "_main");
}

std::vector<std::uint8_t> read_binary_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    require(stream.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

float horizontal_distance(const KernelVec3& from, const KernelVec3& to) {
    return std::hypot(to.x - from.x, to.z - from.z);
}

double micros_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
}

struct Target {
    const char* name;
    std::vector<KernelVec3> members;
    std::uint32_t threatened_ticks = 0;
    std::uint32_t contact_ticks = 0;
    std::int64_t first_contact_tick = -1;
    std::uint32_t max_squads_near = 0;
    // Seconds in which a member lost hp (read just before the heal).
    std::uint32_t hurt_seconds = 0;

    float nearest(const KernelVec3& point) const {
        float best = std::numeric_limits<float>::max();
        for (const KernelVec3& member : members) best = std::min(best, horizontal_distance(member, point));
        return best;
    }
};

void run_seed(const std::shared_ptr<const std::vector<std::uint8_t>>& bundle, std::int32_t seed,
    std::uint32_t ticks, std::uint16_t port) {
    gs::SceneCatalogSource source;
    source.bundle = bundle;
    source.entry_path = "gameplay_catalog.yaml";
    source.seed_override = seed;
    gs::PreparedScene prepared = gs::prepare_scene(source, "level_forest_216", kSlot);
    if (!prepared.ok) std::fprintf(stderr, "seed %d: %s\n", seed, prepared.error.c_str());
    require(prepared.ok);
    // FOREST_SOAK_NO_PATROLS: the level with nothing spawned, to tell the
    // map's own faults from what the patrols do.
    if (std::getenv("FOREST_SOAK_NO_PATROLS") != nullptr) prepared.config.patrols.clear();
    const gs::GameServerGameplayConfig& config = prepared.config;
    const gs::KernelGameplayCatalogStorage storage = gs::build_kernel_gameplay_catalog(config);

    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 16384;
    kernel_config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr));
    KernelStaticSceneSlotConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.slot = kSlot;
    scene.artifact_bytes = prepared.collision_artifact.data();
    scene.artifact_size = static_cast<std::uint32_t>(prepared.collision_artifact.size());
    scene.scene_id = config.static_collision_scene.scene_id;
    scene.collider_id = config.static_collision_scene.collider_id + kSlot;
    scene.collision_layer = config.static_collision_scene.collision_layer;
    scene.offset = config.scene_offset;
    require(Kernel_AddStaticSceneSlot(kernel, &scene));
    // The map-edge walls and any stamp barriers, as commit_scene registers them.
    require(gs::register_player_barriers(kernel, kSlot, config));

    gs::AgentRuntimeManager manager(kernel, config);
    manager.set_scene_bounds(gs::scene_slot_bounds(kSlot));
    require(manager.preload_directors());
    const gs::PatrolNavigation& navigation = manager.patrol_navigation();
    require(navigation.valid());

    // The map is centred on the slot's offset.
    const KernelVec3 origin = config.scene_offset;
    // On the height map, not the navmesh: a navmesh snap can land on a
    // canopy deck, and a player put there fell out of the world.
    const auto ground = [&](float dx, float dz) {
        return KernelVec3{origin.x + dx, origin.y + gs::terrain_ground_height(prepared.terrain_heights, dx, dz) + 1.0f,
            origin.z + dz};
    };
    std::vector<Target> targets = {
        {"trio", {ground(-50.0f, -50.0f), ground(-46.0f, -50.0f), ground(-50.0f, -46.0f)}},
        {"loner", {ground(55.0f, 55.0f)}},
    };
    std::vector<std::uint32_t> players;
    for (const Target& target : targets) {
        for (const KernelVec3& position : target.members) {
            KernelServerEntityCreateInfo create{};
            create.struct_size = sizeof(create);
            create.entity_type = gs::kEntityTypeActor;
            create.actor_type = gs::kActorTypePlayer;
            create.entity_template_id = config.player.actor_template_id;
            create.actor_template_id = config.player.actor_template_id;
            create.position = position;
            create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
            std::uint32_t net_id = 0;
            require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
            players.push_back(net_id);
        }
    }

    std::uint32_t max_live_squads = 0, max_patrol_agents = 0, max_agents = 0;
    double patrol_agent_sum = 0.0, agent_sum = 0.0, ai_us = 0.0, kernel_us = 0.0, kernel_max_us = 0.0;
    std::vector<double> spawn_seconds;
    std::uint32_t spawned_before = 0;
    for (std::uint32_t tick = 0; tick < ticks; ++tick) {
        const auto ai_start = std::chrono::steady_clock::now();
        manager.tick(kTickSeconds);
        ai_us += micros_since(ai_start);
        const auto kernel_start = std::chrono::steady_clock::now();
        Kernel_Update(kernel, kTickSeconds);
        const double this_kernel = micros_since(kernel_start);
        kernel_us += this_kernel;
        kernel_max_us = std::max(kernel_max_us, this_kernel);
        // Every actor where it is now, for member distances and player hp.
        static std::vector<KernelServerEntityState> actors(4096);
        for (KernelServerEntityState& state : actors) state.struct_size = sizeof(state);
        const std::uint32_t actor_count = Kernel_ServerQueryEntities(
            kernel, gs::kEntityTypeActor, actors.data(), static_cast<std::uint32_t>(actors.size()));
        const auto position_of = [&](std::uint32_t net_id) -> const KernelServerEntityState* {
            for (std::uint32_t i = 0; i < actor_count; ++i) {
                if (actors[i].net_id == net_id) return &actors[i];
            }
            return nullptr;
        };
        if (tick % 30 == 0) {
            std::size_t player_index = 0;
            for (Target& target : targets) {
                bool hurt = false;
                for (std::size_t m = 0; m < target.members.size(); ++m) {
                    const KernelServerEntityState* state = position_of(players[player_index++]);
                    hurt = hurt || (state != nullptr && state->hp < state->max_hp);
                }
                target.hurt_seconds += hurt ? 1u : 0u;
            }
            // Back to full, the template's max_hp (not 100: a heal to 100
            // left every player below max and "hurt" in every second).
            for (const std::uint32_t player : players) {
                const KernelServerEntityState* state = position_of(player);
                if (state != nullptr) (void)Kernel_ServerSetEntityHealth(kernel, player, state->max_hp);
            }
        }

        const auto& groups = manager.patrol_groups().groups();
        std::uint32_t patrol_agents = 0;
        for (const gs::PatrolGroup& group : groups) {
            patrol_agents += static_cast<std::uint32_t>(group.member_net_ids.size());
        }
        const std::uint32_t agents = static_cast<std::uint32_t>(manager.agent_count());
        max_live_squads = std::max(max_live_squads, static_cast<std::uint32_t>(groups.size()));
        max_patrol_agents = std::max(max_patrol_agents, patrol_agents);
        max_agents = std::max(max_agents, agents);
        patrol_agent_sum += patrol_agents;
        agent_sum += agents;
        for (Target& target : targets) {
            std::uint32_t near = 0;
            bool contact = false;
            for (const gs::PatrolGroup& group : groups) {
                near += target.nearest(group.cursor) <= kThreatMeters ? 1u : 0u;
                for (const std::uint32_t member : group.member_net_ids) {
                    if (contact) break;
                    const KernelServerEntityState* state = position_of(member);
                    contact = state != nullptr && target.nearest(state->position) <= kContactMeters;
                }
            }
            target.max_squads_near = std::max(target.max_squads_near, near);
            target.threatened_ticks += near > 0 ? 1u : 0u;
            if (contact) {
                ++target.contact_ticks;
                if (target.first_contact_tick < 0) target.first_contact_tick = tick;
            }
        }
        const std::uint32_t spawned = manager.patrol_director().spawned_group_count();
        for (; spawned_before < spawned; ++spawned_before) spawn_seconds.push_back(tick * kTickSeconds);
    }

    // Every player still on the map: one knocked off its edge and fallen
    // makes its row meaningless (the map_edge_barrier walls stop that).
    {
        std::vector<KernelServerEntityState> actors(4096);
        for (KernelServerEntityState& state : actors) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, gs::kEntityTypeActor, actors.data(), static_cast<std::uint32_t>(actors.size()));
        std::size_t player_index = 0;
        for (const Target& target : targets) {
            for (const KernelVec3& start : target.members) {
                const std::uint32_t net_id = players[player_index++];
                for (std::uint32_t i = 0; i < count; ++i) {
                    if (actors[i].net_id != net_id) continue;
                    // Knockback moves players about the map; only a drop
                    // means one left it.
                    if (actors[i].position.y < start.y - 3.0f) {
                        std::printf("  WARNING %s player %u fell (y %.1f -> %.1f, %.1f m from its start)\n",
                            target.name, net_id, start.y, actors[i].position.y,
                            horizontal_distance(start, actors[i].position));
                    }
                }
            }
        }
    }
    const gs::PatrolDirector& director = manager.patrol_director();
    double gap_sum = 0.0;
    for (std::size_t i = 1; i < spawn_seconds.size(); ++i) gap_sum += spawn_seconds[i] - spawn_seconds[i - 1];
    const double mean_gap = spawn_seconds.size() > 1 ? gap_sum / static_cast<double>(spawn_seconds.size() - 1) : -1.0;
    std::printf("seed %d (%u s): budgets agent %u patrol %u reinforce %u\n", seed, ticks / 30,
        config.agent_budget.max_live_agents, config.patrol_budget.max_live_agents,
        config.reinforce_budget.max_live_agents);
    std::printf("  squads spawned %u (first %.1f s, mean gap %.1f s), retired %u, route failures %u\n",
        director.spawned_group_count(), spawn_seconds.empty() ? -1.0 : spawn_seconds.front(), mean_gap,
        director.retired_group_count(), director.route_failure_count());
    std::printf("  live squads max %u; patrol agents mean %.1f max %u; all agents mean %.1f max %u\n",
        max_live_squads, patrol_agent_sum / ticks, max_patrol_agents, agent_sum / ticks, max_agents);
    std::printf("  tick: ai %.1f us, kernel %.1f us (max %.1f us), %.1f%% of 33 ms\n", ai_us / ticks,
        kernel_us / ticks, kernel_max_us, (ai_us + kernel_us) / ticks / 333.33);
    for (const Target& target : targets) {
        std::printf("  %-5s threatened %5.1f%%  contact %5.1f%%  first contact %6.1f s  hurt %5.1f%% of seconds  "
            "max squads near %u\n",
            target.name, 100.0 * target.threatened_ticks / ticks, 100.0 * target.contact_ticks / ticks,
            target.first_contact_tick < 0 ? -1.0 : target.first_contact_tick * kTickSeconds,
            100.0 * target.hurt_seconds / (ticks / 30u), target.max_squads_near);
    }
    std::fflush(stdout);
    Kernel_Destroy(kernel);
}

}  // namespace

int main() {
    const auto bundle = std::make_shared<const std::vector<std::uint8_t>>(
        read_binary_file(runfiles_root() / "game_server" / "gameplay_catalog_bundle" / "bundle.zip"));
    std::vector<std::int32_t> seeds{1, 2, 3};
    if (const char* env = std::getenv("FOREST_SOAK_SEEDS")) {
        seeds.clear();
        char* p = const_cast<char*>(env);
        while (*p != '\0') {
            seeds.push_back(static_cast<std::int32_t>(std::strtol(p, &p, 10)));
            if (*p == ',') ++p;
        }
    }
    const std::uint32_t seconds = std::getenv("FOREST_SOAK_SECONDS") != nullptr
        ? static_cast<std::uint32_t>(std::atoi(std::getenv("FOREST_SOAK_SECONDS"))) : 300u;
    std::uint16_t port = 8531;
    for (const std::int32_t seed : seeds) run_seed(bundle, seed, seconds * 30u, port++);
    return 0;
}
