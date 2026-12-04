// What a crowd of agents costs one server tick.
//
// Every CPU claim about agent density so far has been read off the source
// rather than measured. This measures it: N chaser_grunt agents and one player
// inside the same 40 m the relevance sphere uses, driven the way the dedicated
// server drives them, with the tick split into the two halves that can be
// attributed separately.
//
//   ai us      -- the chaser controllers over a plain agent vector
//   kernel us  -- Kernel_Update: movement, vision, actions, snapshot build
//
// The NO AI table drops the controllers, so its kernel column is the cost of
// the agents merely existing. The MANAGER table swaps the bare controllers for
// AgentRuntimeManager, which is the shipping path -- and which stops seeing
// agents past kMaxQueriedAgents.
//
// Two scenarios per table. IDLE parks the player far outside every vision cone,
// so the agents patrol. ENGAGED puts the player at the origin, so whichever
// agents have the player in their cone chase and fire; those agents converge
// over time, so the sample window is kept short enough that the crowd is still
// spread out.
//
// Reported as wall clock on this host, deliberately not asserted against a
// threshold: a timing bound would be flaky in CI and would not survive a
// different machine. Run it with
//   bazel run -c opt //game_server:agent_cpu_bench

#include <DetourNavMesh.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "game_server/src/agent_chaser_controller.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/terrain_catalog.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/terrain/terrain_navmesh.h"
#include "game_server/src/terrain/terrain_physics.h"
#include "physics/public/physics_world.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"
#include "transport/public/loopback_transport.h"
#include "protocol/public/network_packets.h"
#define private public
#include "kernel/src/kernel.h"
#undef private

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
constexpr std::uint32_t kServerTickRate = 30;
// One second of settling, then four seconds of samples. Four seconds is short
// enough that chasers starting 40 m out have not yet piled onto the player.
constexpr std::uint32_t kWarmupTicks = 30;
constexpr std::uint32_t kSampleTicks = 120;
constexpr float kRelevanceRadiusMeters = 40.0f;
constexpr std::size_t kQueryCapacity = 1024;

std::filesystem::path runfiles_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace;
}

std::vector<std::uint8_t> read_binary_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    require(stream.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>());
}

double micros_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::micro>(
               std::chrono::steady_clock::now() - start)
        .count();
}

// The same deterministic spread the snapshot benchmark uses, so the two
// measurements describe the same synthetic crowd.
KernelVec3 agent_position(std::size_t index, std::size_t count) {
    const double golden = 2.399963229728653;
    const double t = static_cast<double>(index) /
        static_cast<double>(count == 0 ? 1 : count);
    const double radius = kRelevanceRadiusMeters * 0.9 * std::sqrt(t);
    const double angle = static_cast<double>(index) * golden;
    return KernelVec3{
        static_cast<float>(radius * std::cos(angle)),
        1.0f,
        static_cast<float>(radius * std::sin(angle))};
}

const network_example::game_server::ActorTemplateConfig* find_template(
    const std::vector<network_example::game_server::ActorTemplateConfig>& templates,
    const std::string& name) {
    for (const network_example::game_server::ActorTemplateConfig& config : templates) {
        if (config.name == name) {
            return &config;
        }
    }
    return nullptr;
}

enum class Drive {
    kNone,
    kController,
    kManager,
};

struct Row {
    std::size_t agent_count = 0;
    double ai_us = 0.0;
    double kernel_us = 0.0;
    std::uint32_t live_entities = 0;
    std::uint32_t agents_driven = 0;
};

struct Catalog {
    network_example::game_server::GameServerGameplayConfig config;
    network_example::game_server::KernelGameplayCatalogStorage storage;
    std::vector<std::uint8_t> scene_bytes;
};

Catalog load_catalog() {
    const std::vector<std::uint8_t> bundle = read_binary_file(
        (runfiles_root() / "game_server" / "gameplay_catalog_bundle" / "bundle.zip")
            .string());
    Catalog catalog;
    catalog.config =
        network_example::game_server::load_gameplay_config_from_bundle_memory(
            bundle.data(),
            static_cast<std::uint32_t>(bundle.size()),
            "gameplay_catalog.yaml");
    catalog.storage =
        network_example::game_server::build_kernel_gameplay_catalog(catalog.config);
    catalog.scene_bytes =
        network_example::game_server::load_gameplay_bundle_entry_bytes(
            bundle.data(),
            static_cast<std::uint32_t>(bundle.size()),
            catalog.config.static_collision_scene.entry_path);
    require(!catalog.scene_bytes.empty());
    return catalog;
}

std::uint32_t spawn_actor(
    KernelHandle* kernel,
    std::uint32_t template_id,
    std::uint16_t actor_type,
    const KernelVec3& position,
    const KernelQuat& rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f}) {
    KernelServerEntityCreateInfo create{};
    create.struct_size = sizeof(create);
    create.entity_type = network_example::game_server::kEntityTypeActor;
    create.actor_type = actor_type;
    create.entity_template_id = template_id;
    create.actor_template_id = template_id;
    create.position = position;
    create.rotation = rotation;
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
    require(net_id != 0);
    require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, template_id));
    return net_id;
}

Row measure(
    const Catalog& catalog,
    std::size_t agent_count,
    Drive drive,
    bool engaged,
    std::uint16_t port) {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = kServerTickRate;
    config.tick.snapshot_rate = 15;
    config.max_events = 4096;
    config.max_render_states = 1024;
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);

    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = catalog.scene_bytes.data();
    scene.artifact_size = static_cast<std::uint32_t>(catalog.scene_bytes.size());
    scene.scene_id = catalog.config.static_collision_scene.scene_id;
    scene.collider_id = catalog.config.static_collision_scene.collider_id;
    scene.collision_layer = catalog.config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene));
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &catalog.storage.definition, nullptr));

    const network_example::game_server::ActorTemplateConfig* chaser =
        find_template(catalog.config.actor_templates, "chaser_grunt");
    require(chaser != nullptr);
    const std::uint32_t player_template_id =
        catalog.config.player.actor_template_id;
    require(player_template_id != 0);

    // Far enough that no cone reaches it, without leaving the ground plane.
    const KernelVec3 player_position = engaged
        ? KernelVec3{0.0f, 1.0f, 0.0f}
        : KernelVec3{90.0f, 1.0f, 90.0f};
    spawn_actor(
        kernel,
        player_template_id,
        network_example::game_server::kActorTypePlayer,
        player_position);

    std::vector<network_example::game_server::AgentRuntimeState> agents;
    agents.reserve(agent_count);
    for (std::size_t index = 0; index < agent_count; ++index) {
        const KernelVec3 position = agent_position(index, agent_count);
        network_example::game_server::AgentRuntimeState agent;
        agent.net_id = spawn_actor(
            kernel,
            chaser->actor_template_id,
            network_example::game_server::kActorTypeAgent,
            position);
        agent.actor_template_id = chaser->actor_template_id;
        agent.position = position;
        agent.sentry_config = chaser->sentry;
        agents.push_back(agent);
    }

    network_example::game_server::AgentChaserConfig chaser_config;
    chaser_config.sentry = chaser->sentry;
    chaser_config.chase = chaser->chaser;
    const network_example::game_server::AgentChaserController controller(
        chaser_config);
    network_example::game_server::AgentRuntimeManager manager(
        kernel,
        catalog.config);
    // The manager takes this once per tick off the actor snapshot it already
    // has; the bare-controller table has no manager, so it takes its own.
    network_example::game_server::PerceptionFrame frame;

    const auto drive_ai = [&]() {
        switch (drive) {
            case Drive::kNone:
                break;
            case Drive::kController:
                frame.refresh(kernel);
                controller.tick(
                    kernel,
                    frame,
                    network_example::game_server::whole_batch(&agents),
                    kTickSeconds);
                break;
            case Drive::kManager:
                manager.tick(kTickSeconds);
                break;
        }
    };

    for (std::uint32_t tick = 0; tick < kWarmupTicks; ++tick) {
        drive_ai();
        Kernel_Update(kernel, kTickSeconds);
    }

    double ai_total_us = 0.0;
    double kernel_total_us = 0.0;
    for (std::uint32_t tick = 0; tick < kSampleTicks; ++tick) {
        const auto ai_start = std::chrono::steady_clock::now();
        drive_ai();
        ai_total_us += micros_since(ai_start);
        const auto kernel_start = std::chrono::steady_clock::now();
        Kernel_Update(kernel, kTickSeconds);
        kernel_total_us += micros_since(kernel_start);
    }

    std::vector<KernelServerEntityState> states(kQueryCapacity);
    for (KernelServerEntityState& state : states) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    Row row;
    row.agent_count = agent_count;
    row.ai_us = ai_total_us / static_cast<double>(kSampleTicks);
    row.kernel_us = kernel_total_us / static_cast<double>(kSampleTicks);
    row.live_entities = Kernel_ServerQueryEntities(
        kernel,
        0u,
        states.data(),
        static_cast<std::uint32_t>(states.size()));
    row.agents_driven = drive == Drive::kManager
        ? static_cast<std::uint32_t>(manager.agent_count())
        : static_cast<std::uint32_t>(agents.size());

    Kernel_Destroy(kernel);
    return row;
}

std::uint16_t next_port = 7920;

void print_table(const Catalog& catalog, const char* title, Drive drive, bool engaged) {
    std::printf("%s\n", title);
    std::printf(
        "%7s %9s %10s %11s %11s %10s\n",
        "agents", "driven", "entities", "ai us", "kernel us", "% of 33ms");
    for (const std::size_t agent_count : {0u, 50u, 100u, 200u, 400u, 800u}) {
        const Row row =
            measure(catalog, agent_count, drive, engaged, next_port++);
        const double total_us = row.ai_us + row.kernel_us;
        std::printf(
            "%7zu %9u %10u %11.1f %11.1f %10.1f\n",
            row.agent_count,
            row.agents_driven,
            row.live_entities,
            row.ai_us,
            row.kernel_us,
            total_us / (1'000'000.0 / kServerTickRate) * 100.0);
    }
    std::printf("\n");
}

// The one cost the tables above cannot see. A dedicated server with no client
// connected never builds a snapshot, so the kernel column excludes the whole
// per-session path -- and that path is the one that walks every entity. Timed
// here against a synthetic session, at the snapshot rate rather than the tick
// rate.
struct SnapshotRow {
    std::size_t agent_count = 0;
    double build_us = 0.0;
    std::size_t sent_entities = 0;
};

SnapshotRow measure_snapshot_build(
    const Catalog& catalog,
    std::size_t agent_count,
    std::size_t session_count,
    std::uint16_t port) {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = kServerTickRate;
    config.tick.snapshot_rate = 15;
    config.max_events = 4096;
    config.max_render_states = 1024;
    network_example::KernelEngine engine(config);

    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = catalog.scene_bytes.data();
    scene.artifact_size = static_cast<std::uint32_t>(catalog.scene_bytes.size());
    scene.scene_id = catalog.config.static_collision_scene.scene_id;
    scene.collider_id = catalog.config.static_collision_scene.collider_id;
    scene.collision_layer = catalog.config.static_collision_scene.collision_layer;
    bool scene_rejected = true;
    require(engine.load_gameplay_catalog_with_static_collision_scene(
        catalog.storage.definition, scene, &scene_rejected));
    require(!scene_rejected);
    require(engine.start_dedicated_server(port));

    const network_example::game_server::ActorTemplateConfig* chaser =
        find_template(catalog.config.actor_templates, "chaser_grunt");
    require(chaser != nullptr);

    const auto spawn = [&](std::uint32_t template_id,
                           std::uint16_t actor_type,
                           const KernelVec3& position) {
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = network_example::game_server::kEntityTypeActor;
        create.actor_type = actor_type;
        create.entity_template_id = template_id;
        create.actor_template_id = template_id;
        create.position = position;
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t net_id = 0;
        require(engine.server_create_entity(create, &net_id));
        return net_id;
    };

    std::vector<std::uint32_t> players;
    for (std::size_t index = 0; index < session_count; ++index) {
        // Kept close together, so every session finds every agent relevant.
        // That is the worst case for per-session work and the one a party
        // fighting the same crowd actually produces.
        players.push_back(spawn(
            catalog.config.player.actor_template_id,
            network_example::game_server::kActorTypePlayer,
            KernelVec3{static_cast<float>(index) * 2.0f, 1.0f, 0.0f}));
    }
    for (std::size_t index = 0; index < agent_count; ++index) {
        spawn(
            chaser->actor_template_id,
            network_example::game_server::kActorTypeAgent,
            agent_position(index, agent_count));
    }
    for (std::uint32_t tick = 0; tick < kWarmupTicks; ++tick) {
        engine.update(kTickSeconds);
    }

    std::vector<network_example::KernelEngine::PeerSession> sessions;
    for (std::size_t index = 0; index < players.size(); ++index) {
        sessions.push_back(network_example::KernelEngine::PeerSession{
            static_cast<std::uint32_t>(index + 1), players[index], 0, true, {}});
    }
    double total_us = 0.0;
    std::size_t sent_entities = 0;
    for (std::uint32_t sample = 0; sample < kSampleTicks; ++sample) {
        const auto start = std::chrono::steady_clock::now();
        // One world snapshot for the round, as publish_snapshot builds it.
        const network_example::WorldSnapshot world_snapshot =
            engine.build_shared_world_snapshot(sample * 66u);
        for (network_example::KernelEngine::PeerSession& session : sessions) {
            const network_example::WorldSnapshot relevant =
                engine.build_relevant_snapshot(session, world_snapshot);
            const network_example::WorldSnapshot send =
                engine.build_snapshot_send_set(session, relevant, 1200u);
            sent_entities = send.entities.size();
        }
        total_us += micros_since(start);
    }

    SnapshotRow row;
    row.agent_count = agent_count;
    row.build_us = total_us / static_cast<double>(kSampleTicks);
    row.sent_entities = sent_entities;
    return row;
}

// KernelHandle is opaque in the public header but is only a unique_ptr to the
// engine (kernel_api.cc). Mirrored here so that one world can be measured on
// both sides of the API at once -- the C API for the shipping AI path, the
// engine for the per-session snapshot path -- rather than running the same
// configuration twice and hoping the two runs matched.
struct KernelHandleLayout {
    std::unique_ptr<network_example::KernelEngine> engine;
};

network_example::KernelEngine& engine_of(KernelHandle* handle) {
    return *reinterpret_cast<KernelHandleLayout*>(handle)->engine;
}

struct ScenarioRow {
    const char* name = "";
    std::size_t world_agents = 0;
    std::size_t world_entities = 0;
    std::size_t relevant_per_session = 0;
    std::size_t relevant_projectiles = 0;
    std::size_t relevant_props = 0;
    std::size_t packed_per_snapshot = 0;
    std::size_t packed_projectiles = 0;
    std::size_t packed_props = 0;
    double ai_us = 0.0;
    double kernel_us = 0.0;
    double snapshot_us = 0.0;
};

// The prop the catalog's temporary_deployable population rule caps at 256.
constexpr std::uint32_t kIceBlockTemplateId = 204;

// Both four-player shapes, with the same thing held constant: each player has
// roughly the same number of agents in view. What differs is how many the world
// holds -- one shared crowd, or one crowd per player.
ScenarioRow measure_scenario(
    const Catalog& catalog,
    const char* name,
    const std::vector<KernelVec3>& cluster_centres,
    const std::vector<std::size_t>& agents_per_cluster,
    std::size_t projectile_count,
    std::size_t prop_count,
    std::uint16_t port) {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = kServerTickRate;
    config.tick.snapshot_rate = 15;
    config.max_events = 8192;
    config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);

    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = catalog.scene_bytes.data();
    scene.artifact_size = static_cast<std::uint32_t>(catalog.scene_bytes.size());
    scene.scene_id = catalog.config.static_collision_scene.scene_id;
    scene.collider_id = catalog.config.static_collision_scene.collider_id;
    scene.collision_layer = catalog.config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene));
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &catalog.storage.definition, nullptr));

    const network_example::game_server::ActorTemplateConfig* chaser =
        find_template(catalog.config.actor_templates, "chaser_grunt");
    require(chaser != nullptr);

    std::vector<std::uint32_t> players;
    std::size_t world_agents = 0;
    for (std::size_t cluster = 0; cluster < cluster_centres.size(); ++cluster) {
        const KernelVec3 centre = cluster_centres[cluster];
        players.push_back(spawn_actor(
            kernel,
            catalog.config.player.actor_template_id,
            network_example::game_server::kActorTypePlayer,
            KernelVec3{centre.x, 1.0f, centre.z}));
        const std::size_t cluster_agents = agents_per_cluster[cluster];
        for (std::size_t index = 0; index < cluster_agents; ++index) {
            // The same spread the other tables use, re-centred on this cluster
            // and kept inside the relevance radius of its own player only.
            const KernelVec3 offset = agent_position(index, cluster_agents);
            spawn_actor(
                kernel,
                chaser->actor_template_id,
                network_example::game_server::kActorTypeAgent,
                KernelVec3{
                    centre.x + offset.x * 0.9f,
                    1.0f,
                    centre.z + offset.z * 0.9f});
            ++world_agents;
        }
    }

    network_example::game_server::AgentRuntimeManager manager(
        kernel, catalog.config);
    network_example::KernelEngine& engine = engine_of(kernel);

    // Both are placed around the first cluster, so they land inside the
    // measured session's relevance sphere rather than padding the world with
    // entities it never has to look at.
    const KernelVec3 focus = cluster_centres.front();
    for (std::size_t index = 0; index < projectile_count; ++index) {
        const KernelVec3 offset = agent_position(index, projectile_count);
        engine.world_.spawn_projectile(
            1,
            glm::vec3{focus.x + offset.x * 0.5f, 1.0f, focus.z + offset.z * 0.5f},
            glm::vec3{1.0f, 0.0f, 0.0f});
    }
    for (std::size_t index = 0; index < prop_count; ++index) {
        const KernelVec3 offset = agent_position(index, prop_count);
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = 2;  // KernelEntityType_Prop
        create.entity_template_id = kIceBlockTemplateId;
        create.position = KernelVec3{
            focus.x + offset.x * 0.7f, 0.0f, focus.z + offset.z * 0.7f};
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
    }

    // Held outside the engine's own session list on purpose, so that
    // Kernel_Update does not also build these snapshots and land the same work
    // in two columns.
    std::vector<network_example::KernelEngine::PeerSession> sessions;
    for (std::size_t index = 0; index < players.size(); ++index) {
        sessions.push_back(network_example::KernelEngine::PeerSession{
            static_cast<std::uint32_t>(index + 1), players[index], 0, true, {}});
    }

    for (std::uint32_t tick = 0; tick < kWarmupTicks; ++tick) {
        manager.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
    }

    double ai_us = 0.0;
    double kernel_us = 0.0;
    double snapshot_us = 0.0;
    std::size_t relevant_per_session = 0;
    std::size_t relevant_projectiles = 0;
    std::size_t relevant_props = 0;
    std::size_t packed_agent_total = 0;
    std::size_t packed_projectile_total = 0;
    std::size_t packed_prop_total = 0;
    for (std::uint32_t tick = 0; tick < kSampleTicks; ++tick) {
        const auto ai_start = std::chrono::steady_clock::now();
        manager.tick(kTickSeconds);
        ai_us += micros_since(ai_start);
        const auto kernel_start = std::chrono::steady_clock::now();
        Kernel_Update(kernel, kTickSeconds);
        kernel_us += micros_since(kernel_start);

        const auto snapshot_start = std::chrono::steady_clock::now();
        std::size_t relevant_agents = 0;
        std::size_t relevant_projectile_records = 0;
        std::size_t relevant_prop_records = 0;
        std::size_t packed_agents = 0;
        std::size_t packed_projectile_records = 0;
        std::size_t packed_prop_records = 0;
        const network_example::WorldSnapshot world_snapshot =
            engine.build_shared_world_snapshot(tick * 66u);
        for (network_example::KernelEngine::PeerSession& session : sessions) {
            const network_example::WorldSnapshot relevant =
                engine.build_relevant_snapshot(session, world_snapshot);
            const network_example::WorldSnapshot send =
                engine.build_snapshot_send_set(session, relevant, 1200u);
            if (&session == &sessions.front()) {
                for (const network_example::EntitySnapshot& entity :
                     relevant.entities) {
                    if (entity.actor_type ==
                        network_example::ActorType::kAgent) {
                        ++relevant_agents;
                    } else if (entity.type ==
                               network_example::EntityType::kProjectile) {
                        ++relevant_projectile_records;
                    } else if (entity.type ==
                               network_example::EntityType::kProp) {
                        ++relevant_prop_records;
                    }
                }
                for (const network_example::EntitySnapshot& entity :
                     send.entities) {
                    if (entity.actor_type ==
                        network_example::ActorType::kAgent) {
                        ++packed_agents;
                    } else if (entity.type ==
                               network_example::EntityType::kProjectile) {
                        ++packed_projectile_records;
                    } else if (entity.type ==
                               network_example::EntityType::kProp) {
                        ++packed_prop_records;
                    }
                }
            }
        }
        snapshot_us += micros_since(snapshot_start);
        relevant_per_session = relevant_agents;
        relevant_projectiles = relevant_projectile_records;
        relevant_props = relevant_prop_records;
        // Summed, not assigned: one snapshot is a single draw from a rotating
        // queue, and reading the last tick's counts as a rate is how the first
        // version of this table came out looking like projectiles had taken
        // ninety per cent of the budget.
        packed_agent_total += packed_agents;
        packed_projectile_total += packed_projectile_records;
        packed_prop_total += packed_prop_records;
    }

    ScenarioRow row;
    row.name = name;
    row.world_agents = world_agents;
    row.relevant_per_session = relevant_per_session;
    row.relevant_projectiles = relevant_projectiles;
    row.relevant_props = relevant_props;
    row.packed_per_snapshot = packed_agent_total / kSampleTicks;
    row.packed_projectiles = packed_projectile_total / kSampleTicks;
    row.packed_props = packed_prop_total / kSampleTicks;
    std::vector<KernelServerEntityState> census(kQueryCapacity);
    for (KernelServerEntityState& state : census) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    row.world_entities = Kernel_ServerQueryEntities(
        kernel, 0u, census.data(),
        static_cast<std::uint32_t>(census.size()));
    row.ai_us = ai_us / static_cast<double>(kSampleTicks);
    row.kernel_us = kernel_us / static_cast<double>(kSampleTicks);
    row.snapshot_us = snapshot_us / static_cast<double>(kSampleTicks);

    Kernel_Destroy(kernel);
    return row;
}

// What the world actually holds once projectiles and deployable props are in it
// alongside the actors. Held at one arrangement -- four players, the capped
// world in front of one of them -- so that the only thing moving between rows is
// what kind of entity was added.
void print_composition_table(const Catalog& catalog) {
    std::printf("G. COMPOSITION: actors, then projectiles, then props\n");
    std::printf(
        "%-30s %8s %8s %8s %8s %9s %8s %9s %10s\n",
        "world", "rel agnt", "rel proj", "rel prop", "pk agent", "pk projec",
        "pk prop", "kernel us", "% of 33ms");
    const std::vector<KernelVec3> apart{
        KernelVec3{-70.0f, 0.0f, -70.0f},
        KernelVec3{70.0f, 0.0f, -70.0f},
        KernelVec3{-70.0f, 0.0f, 70.0f},
        KernelVec3{70.0f, 0.0f, 70.0f}};
    const struct {
        const char* name;
        std::size_t agents;
        std::size_t projectiles;
        std::size_t props;
    } compositions[] = {
        {"196 agents + 4 players", 196, 0, 0},
        {"  + 200 projectiles", 196, 200, 0},
        {"  + 256 props", 196, 200, 256},
        {"196 agents + 256 props", 196, 0, 256},
        // The control. If the two zero columns above are the agent section
        // eating the whole budget before the later sections are reached, then
        // leaving room must let them through; if they stay zero, something else
        // is dropping them.
        {"20 agents, same everything", 20, 200, 256},
    };
    for (const auto& composition : compositions) {
        const ScenarioRow row = measure_scenario(
            catalog,
            composition.name,
            apart,
            {composition.agents, 0, 0, 0},
            composition.projectiles,
            composition.props,
            next_port++);
        const double total_us = row.ai_us + row.kernel_us + row.snapshot_us;
        std::printf(
            "%-30s %8zu %8zu %8zu %8zu %9zu %8zu %9.1f %10.1f\n",
            row.name,
            row.relevant_per_session,
            row.relevant_projectiles,
            row.relevant_props,
            row.packed_per_snapshot,
            row.packed_projectiles,
            row.packed_props,
            row.kernel_us,
            total_us / (1'000'000.0 / kServerTickRate) * 100.0);
    }
    std::printf("\n");
}

// What a legged crowd puts on the wire.
//
// Locomotion steps are their own packet on the snapshot channel, flushed with
// the snapshot and capped by their own budget rather than by the 1,200 B
// snapshot one. This measures the rate directly rather than deriving it from the
// gait. The quadrupeds are guards spawned here with no route (AI plan P1c),
// so it is the player at the origin, which they see and close on, that keeps
// them walking -- before P1c they swept 30 m on their own instead.
struct LocomotionRow {
    std::size_t agent_count = 0;
    double steps_per_second = 0.0;
    double step_bytes_per_second = 0.0;
    double snapshot_bytes_per_second = 0.0;
};

Catalog load_legged_catalog() {
    const std::vector<std::uint8_t> bundle = read_binary_file(
        (runfiles_root() / "game_server" / "gameplay_catalog_bundle" / "bundle.zip")
            .string());
    Catalog catalog;
    catalog.config =
        network_example::game_server::load_gameplay_config_from_bundle_memory(
            bundle.data(),
            static_cast<std::uint32_t>(bundle.size()),
            "legged_locomotion_gameplay_catalog.yaml");
    catalog.storage =
        network_example::game_server::build_kernel_gameplay_catalog(catalog.config);
    catalog.scene_bytes =
        network_example::game_server::load_gameplay_bundle_entry_bytes(
            bundle.data(),
            static_cast<std::uint32_t>(bundle.size()),
            catalog.config.static_collision_scene.entry_path);
    require(!catalog.scene_bytes.empty());
    return catalog;
}

LocomotionRow measure_locomotion(
    const Catalog& catalog,
    std::size_t agent_count,
    std::uint16_t port) {
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = kServerTickRate;
    config.tick.snapshot_rate = 15;
    config.max_events = 8192;
    config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);

    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = catalog.scene_bytes.data();
    scene.artifact_size = static_cast<std::uint32_t>(catalog.scene_bytes.size());
    scene.scene_id = catalog.config.static_collision_scene.scene_id;
    scene.collider_id = catalog.config.static_collision_scene.collider_id;
    scene.collision_layer = catalog.config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene));
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &catalog.storage.definition, nullptr));

    network_example::KernelEngine& engine = engine_of(kernel);
    // Swapped in after the server is running, so the engine keeps `running_`
    // but everything it sends lands somewhere this bench can read.
    auto loopback = std::make_unique<network_example::LoopbackTransport>();
    network_example::LoopbackTransport* link = loopback.get();
    engine.transport_ = std::move(loopback);
    require(link->StartServer(port + 1u));

    const network_example::game_server::ActorTemplateConfig* quadruped =
        find_template(catalog.config.actor_templates, "quadruped_actor");
    require(quadruped != nullptr);

    const std::uint32_t player = spawn_actor(
        kernel,
        catalog.config.player.actor_template_id,
        network_example::game_server::kActorTypePlayer,
        KernelVec3{0.0f, 1.0f, 0.0f});
    for (std::size_t index = 0; index < agent_count; ++index) {
        const KernelVec3 offset = agent_position(index, agent_count);
        spawn_actor(
            kernel,
            quadruped->actor_template_id,
            network_example::game_server::kActorTypeAgent,
            KernelVec3{offset.x * 0.5f, 2.0f, offset.z * 0.5f});
    }

    network_example::game_server::AgentRuntimeManager manager(
        kernel, catalog.config);
    engine.peer_sessions_.push_back(
        network_example::KernelEngine::PeerSession{1, player, 0, true, {}});

    const auto drain = [&](std::size_t* out_steps,
                           std::size_t* out_step_bytes,
                           std::size_t* out_snapshot_bytes) {
        network_example::TransportEvent event;
        while (link->PollClientEvent(event)) {
            if (event.channel != network_example::ChannelId::kSnapshot) {
                continue;
            }
            network_example::LocomotionStepBatchPacket batch;
            if (network_example::decode_locomotion_step_batch_packet(
                    event.payload.data(), event.payload.size(), &batch)) {
                *out_steps += batch.records.size();
                *out_step_bytes += event.payload.size();
                continue;
            }
            *out_snapshot_bytes += event.payload.size();
        }
    };

    // Legs need a few seconds to settle before their gait is representative.
    std::size_t discard = 0;
    for (std::uint32_t tick = 0; tick < 90u; ++tick) {
        manager.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        drain(&discard, &discard, &discard);
    }

    std::size_t steps = 0;
    std::size_t step_bytes = 0;
    std::size_t snapshot_bytes = 0;
    constexpr std::uint32_t kMeasuredTicks = 300;
    for (std::uint32_t tick = 0; tick < kMeasuredTicks; ++tick) {
        manager.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        drain(&steps, &step_bytes, &snapshot_bytes);
    }

    const double seconds =
        static_cast<double>(kMeasuredTicks) / static_cast<double>(kServerTickRate);
    LocomotionRow row;
    row.agent_count = agent_count;
    row.steps_per_second = static_cast<double>(steps) / seconds;
    row.step_bytes_per_second = static_cast<double>(step_bytes) / seconds;
    row.snapshot_bytes_per_second =
        static_cast<double>(snapshot_bytes) / seconds;

    Kernel_Destroy(kernel);
    return row;
}

void print_locomotion_table() {
    const Catalog catalog = load_legged_catalog();
    std::printf("H. LOCOMOTION STEP CHANNEL (quadrupeds)\n");
    std::printf(
        "%8s %11s %13s %13s %14s %13s\n",
        "rigs", "steps/s", "steps/s/rig", "step B/s", "step B/s/rig",
        "snapshot B/s");
    for (const std::size_t agent_count : {1u, 8u, 32u, 64u}) {
        const LocomotionRow row =
            measure_locomotion(catalog, agent_count, next_port++);
        const double per_rig = static_cast<double>(row.agent_count);
        std::printf(
            "%8zu %11.2f %13.2f %13.1f %14.1f %13.1f\n",
            row.agent_count,
            row.steps_per_second,
            row.steps_per_second / per_rig,
            row.step_bytes_per_second,
            row.step_bytes_per_second / per_rig,
            row.snapshot_bytes_per_second);
    }
    std::printf("\n");
}

// Staleness is deliberately not reported here. Slots are weighted, so an
// entity's refresh interval depends on its band rather than on the population
// divided by the packed count; snapshot_bandwidth_benchmark measures it per
// band. What this table is for is the CPU cost of each player arrangement.
void print_scenario_table(const Catalog& catalog) {
    std::printf("F. FOUR PLAYERS: one shared crowd vs one crowd each\n");
    std::printf(
        "%-26s %8s %10s %9s %10s %11s %12s %10s\n",
        "scenario", "world", "relevant", "packed", "ai us", "kernel us",
        "snapshot us", "% of 33ms");
    const std::vector<KernelVec3> together{
        KernelVec3{0.0f, 0.0f, 0.0f},
        KernelVec3{2.0f, 0.0f, 0.0f},
        KernelVec3{0.0f, 0.0f, 2.0f},
        KernelVec3{2.0f, 0.0f, 2.0f}};
    // Far enough apart that no player is inside another cluster's relevance
    // radius, and still on the 200 x 200 ground plane.
    const std::vector<KernelVec3> apart{
        KernelVec3{-70.0f, 0.0f, -70.0f},
        KernelVec3{70.0f, 0.0f, -70.0f},
        KernelVec3{-70.0f, 0.0f, 70.0f},
        KernelVec3{70.0f, 0.0f, 70.0f}};
    const ScenarioRow rows[] = {
        // Four players standing in one crowd of 200: the clusters overlap, so
        // every agent is relevant to every session.
        measure_scenario(
            catalog, "A. party, shared 200",
            together, {50, 50, 50, 50}, 0, 0, next_port++),
        measure_scenario(
            catalog, "B. spread, 200 each",
            apart, {200, 200, 200, 200}, 0, 0, next_port++),
        // A global population cap instead of a per-view one: the world holds
        // 200 however the players are arranged. Split evenly, and then all of
        // it in front of one player, which is the case the cap is written for.
        measure_scenario(
            catalog, "C1. spread, capped, even",
            apart, {50, 50, 50, 50}, 0, 0, next_port++),
        measure_scenario(
            catalog, "C2. spread, capped, all on one",
            apart, {200, 0, 0, 0}, 0, 0, next_port++),
    };
    for (const ScenarioRow& row : rows) {
        const double total_us = row.ai_us + row.kernel_us + row.snapshot_us;
        std::printf(
            "%-26s %8zu %10zu %9zu %10.1f %11.1f %12.1f %10.1f\n",
            row.name,
            row.world_agents,
            row.relevant_per_session,
            row.packed_per_snapshot,
            row.ai_us,
            row.kernel_us,
            row.snapshot_us,
            total_us / (1'000'000.0 / kServerTickRate) * 100.0);
    }
    std::printf("\n");
}

void print_snapshot_table(const Catalog& catalog, std::size_t session_count) {
    std::printf(
        "E. SNAPSHOT BUILD, %zu session(s) (not included in the tables above)\n",
        session_count);
    std::printf(
        "%7s %10s %14s %18s\n",
        "agents", "sent", "per build us", "% of 33ms at 15Hz");
    for (const std::size_t agent_count : {0u, 50u, 100u, 200u, 400u, 800u}) {
        const SnapshotRow row = measure_snapshot_build(
            catalog, agent_count, session_count, next_port++);
        // Two snapshots per three ticks at 15 Hz on a 30 Hz tick, so half a
        // build lands on the average tick.
        const double per_tick_us = row.build_us * 15.0 / kServerTickRate;
        std::printf(
            "%7zu %10zu %14.1f %18.1f\n",
            row.agent_count,
            row.sent_entities,
            row.build_us,
            per_tick_us / (1'000'000.0 / kServerTickRate) * 100.0);
    }
    std::printf("\n");
}

// What the same density costs once the map is an open world.
//
// The tables above all fit the shipping 200 x 200 plane. This one holds the
// shipping density -- the patrol catalog's authored ceiling, 52 agents on that
// plane -- and grows the map to 1 km on a side, which is 25 times the agents,
// with 16 sessions. Agents are spread evenly over the whole map rather than in
// the relevance-radius spiral the other tables use, because an open world is
// mostly agents that no player can see; that is the case the per-session
// snapshot path still walks in full.
//
// Snapshots are built every sampled tick to get a stable mean, then reported at
// the 15 Hz the server actually sends: half a round lands on the average tick.
// measure_scenario adds a whole round per tick instead, so its % column runs
// high by that much; the two are not comparable.
constexpr std::size_t kOpenWorldSessions = 16;
constexpr std::uint32_t kOpenWorldSnapshotRate = 15;
constexpr std::size_t kOpenWorldQueryCapacity = 8192;

struct OpenWorldRow {
    const char* name = "";
    std::size_t world_agents = 0;
    std::uint32_t world_entities = 0;
    std::uint32_t agents_driven = 0;
    double relevant_per_session = 0.0;
    float lowest_actor_y = 0.0f;
    double ai_us = 0.0;
    double kernel_us = 0.0;
    double snapshot_round_us = 0.0;
    // Engaged rows: share of agents moving (horizontal speed over 0.2 m/s,
    // sampled every 10 ticks), and share whose character move actually ran
    // (Kernel_GetBenchmarkStats, idle skips excluded).
    double moving_share = -1.0;
    double stepped_share = -1.0;
    double character_move_us = 0.0;   // per tick, inside kernel_us
    // On a heightfield: share of agents ending the sample more than 3 m over
    // the ground under them (on a canopy deck).
    double elevated_share = -1.0;
    // Table M: agents alive at the end (placed plus whatever the directors
    // added under the budget), Jolt bodies, and the slowest sampled tick.
    std::size_t live_agents = 0;
    std::uint32_t jolt_bodies = 0;
    double kernel_max_us = 0.0;
};

// An even grid over the square, inset so no agent starts on the edge it could
// walk off.
KernelVec3 open_world_agent_position(
    std::size_t index,
    std::size_t count,
    float half_extent) {
    const std::size_t columns = static_cast<std::size_t>(
        std::ceil(std::sqrt(static_cast<double>(count))));
    const float span = half_extent * 2.0f * 0.9f;
    const float step = span / static_cast<float>(columns);
    const float origin = -span * 0.5f + step * 0.5f;
    return KernelVec3{
        origin + step * static_cast<float>(index % columns),
        1.0f,
        origin + step * static_cast<float>(index / columns)};
}

OpenWorldRow measure_open_world(
    const Catalog& catalog,
    const char* name,
    const std::vector<std::uint8_t>& scene_bytes,
    float half_extent,
    std::size_t agent_count,
    const std::vector<KernelVec3>& player_positions,
    std::uint16_t port,
    const network_example::game_server::terrain::HeightGrid* ground = nullptr,
    const std::vector<std::uint8_t>* navmesh = nullptr,
    float engaged_fraction = 0.0f,
    float player_run_speed = 0.0f,
    std::size_t runner_count = 0,
    const std::function<float(float, float)>* surface = nullptr,
    const std::vector<KernelVec3>* agent_spots = nullptr,
    const std::function<KernelVec3(KernelVec3)>* clear = nullptr,
    std::uint32_t budget_scale = 0) {
    const auto ground_y = [&](float x, float z) {
        const float half = static_cast<float>(ground->samples_x - 1) * 0.3f * 0.5f;
        const int i = std::clamp(static_cast<int>((x + half) / 0.3f), 0, ground->samples_x - 1);
        const int j = std::clamp(static_cast<int>((z + half) / 0.3f), 0, ground->samples_z - 1);
        return static_cast<float>(ground->at(i, j)) / 100.0f;
    };
    // On a heightfield, everything spawns 1 m over the ground under it, or
    // over `surface` (the highest deck there) when one is given. `clear`
    // (when given) first moves the spot out of anything solid.
    const auto on_ground = [&](KernelVec3 p) {
        if (clear != nullptr) p = (*clear)(p);
        if (surface != nullptr) {
            p.y = (*surface)(p.x, p.z) + 1.0f;
            return p;
        }
        if (ground == nullptr) return p;
        p.y = ground_y(p.x, p.z) + 1.0f;
        return p;
    };
    KernelConfig config{};
    config.mode = KernelMode_DedicatedServer;
    config.tick.server_tick_rate = kServerTickRate;
    config.tick.snapshot_rate = kOpenWorldSnapshotRate;
    config.max_events = 16384;
    config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&config);
    require(kernel != nullptr);

    // The catalog's ids, not ones of our own: a scene registered under
    // collider_id 1 is accepted and then leaves no ground.
    KernelStaticCollisionSceneConfig scene{};
    scene.struct_size = sizeof(scene);
    scene.artifact_bytes = scene_bytes.data();
    scene.artifact_size = static_cast<std::uint32_t>(scene_bytes.size());
    scene.scene_id = catalog.config.static_collision_scene.scene_id;
    scene.collider_id = catalog.config.static_collision_scene.collider_id;
    scene.collision_layer = catalog.config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene));
    require(Kernel_StartDedicatedServer(kernel, port));
    require(Kernel_LoadGameplayCatalog(kernel, &catalog.storage.definition, nullptr));

    const network_example::game_server::ActorTemplateConfig* chaser =
        find_template(catalog.config.actor_templates, "chaser_grunt");
    require(chaser != nullptr);

    // Targets: the session players, then runner_count session-less player
    // actors spread over the map -- more things to chase than 16 players give,
    // so an engaged crowd splits into small groups instead of one per player.
    std::vector<KernelVec3> targets = player_positions;
    for (std::size_t r = 0; r < runner_count; ++r) {
        KernelVec3 at = open_world_agent_position(r, runner_count, half_extent);
        at.x += 3.0f;   // off the agent grid's points
        targets.push_back(at);
    }
    std::vector<std::uint32_t> players;
    for (const KernelVec3& position : targets) {
        players.push_back(spawn_actor(
            kernel,
            catalog.config.player.actor_template_id,
            network_example::game_server::kActorTypePlayer,
            on_ground(position)));
    }
    // The engaged share starts 4-10 m from a player, facing it: inside the
    // chaser's 12 m vision cone. The rest stand on the even grid.
    const std::size_t engaged = static_cast<std::size_t>(engaged_fraction * static_cast<float>(agent_count) + 0.5f);
    std::vector<std::uint32_t> agents;
    for (std::size_t index = 0; index < agent_count; ++index) {
        if (index < engaged && !player_positions.empty()) {
            const KernelVec3 target = targets[index % targets.size()];
            const std::size_t k = index / targets.size();
            const float radius = 4.0f + static_cast<float>(k % 7);
            const float angle = 2.39996323f * static_cast<float>(k);   // golden angle
            const KernelVec3 at{target.x + radius * std::cos(angle), 0.0f, target.z + radius * std::sin(angle)};
            // Yaw that turns +z toward the player.
            const float yaw = std::atan2(target.x - at.x, target.z - at.z);
            agents.push_back(spawn_actor(kernel, chaser->actor_template_id,
                network_example::game_server::kActorTypeAgent, on_ground(at),
                KernelQuat{0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)}));
            continue;
        }
        // agent_spots (when given) replace the even grid.
        agents.push_back(spawn_actor(
            kernel,
            chaser->actor_template_id,
            network_example::game_server::kActorTypeAgent,
            on_ground(agent_spots != nullptr ? (*agent_spots)[index % agent_spots->size()]
                                             : open_world_agent_position(index, agent_count, half_extent))));
    }
    // Running players circle 15 m around where they started, so a chasing
    // crowd keeps chasing instead of arriving and standing.
    std::uint32_t run_tick = 0;
    const auto move_players = [&]() {
        if (player_run_speed <= 0.0f) return;
        const float omega = player_run_speed / 15.0f;
        const float theta = omega * static_cast<float>(run_tick++) * kTickSeconds;
        for (std::size_t p = 0; p < players.size(); ++p) {
            // Each its own phase, so runners do not all turn at once.
            const float phase = theta + 0.7f * static_cast<float>(p);
            KernelVec3 at{targets[p].x + 15.0f * (std::cos(phase) - std::cos(0.7f * static_cast<float>(p))), 0.0f,
                targets[p].z + 15.0f * (std::sin(phase) - std::sin(0.7f * static_cast<float>(p)))};
            at = on_ground(at);
            const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
            require(Kernel_ServerSetEntityTransform(kernel, players[p], &at, &facing));
        }
    };

    network_example::game_server::GameServerGameplayConfig manager_config = catalog.config;
    if (navmesh != nullptr) {
        manager_config.navigation_mesh.artifact = *navmesh;
        manager_config.navigation_mesh.entry_path = "bench_terrain.nktn";
    }
    // Table M: the catalog's three budgets scaled together, as a catalog
    // edit would ship them.
    if (budget_scale > 0) {
        manager_config.agent_budget.max_live_agents *= budget_scale;
        manager_config.patrol_budget.max_live_agents *= budget_scale;
        manager_config.reinforce_budget.max_live_agents *= budget_scale;
    }
    network_example::game_server::AgentRuntimeManager manager(
        kernel, manager_config);
    network_example::KernelEngine& engine = engine_of(kernel);

    // Outside the engine's own session list, as in measure_scenario, so that
    // Kernel_Update does not build these snapshots too.
    std::vector<network_example::KernelEngine::PeerSession> sessions;
    for (std::size_t index = 0; index < player_positions.size(); ++index) {
        sessions.push_back(network_example::KernelEngine::PeerSession{
            static_cast<std::uint32_t>(index + 1), players[index], 0, true, {}});
    }

    // BENCH_WARMUP_TICKS lengthens the warmup: a chaser needs alert_ticks (90)
    // of sight before it gives chase.
    const std::uint32_t warmup_ticks = std::getenv("BENCH_WARMUP_TICKS") != nullptr
        ? static_cast<std::uint32_t>(std::atoi(std::getenv("BENCH_WARMUP_TICKS"))) : kWarmupTicks;
    for (std::uint32_t tick = 0; tick < warmup_ticks; ++tick) {
        move_players();
        manager.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
    }
    KernelBenchmarkStats bench_before{};
    bench_before.struct_size = sizeof(bench_before);
    require(Kernel_GetBenchmarkStats(kernel, &bench_before));
    std::size_t moving_samples = 0, moving_total = 0;
    std::vector<KernelServerEntityState> moving_census(kOpenWorldQueryCapacity);

    // BENCH_SAMPLE_TICKS lengthens the sample, for profiling one row.
    const std::uint32_t sample_ticks = std::getenv("BENCH_SAMPLE_TICKS") != nullptr
        ? static_cast<std::uint32_t>(std::atoi(std::getenv("BENCH_SAMPLE_TICKS"))) : kSampleTicks;
    double ai_us = 0.0;
    double kernel_us = 0.0;
    double kernel_max_us = 0.0;
    double snapshot_us = 0.0;
    std::size_t relevant_agent_total = 0;
    for (std::uint32_t tick = 0; tick < sample_ticks; ++tick) {
        move_players();
        const auto ai_start = std::chrono::steady_clock::now();
        manager.tick(kTickSeconds);
        ai_us += micros_since(ai_start);
        const auto kernel_start = std::chrono::steady_clock::now();
        Kernel_Update(kernel, kTickSeconds);
        const double this_kernel_us = micros_since(kernel_start);
        kernel_us += this_kernel_us;
        kernel_max_us = std::max(kernel_max_us, this_kernel_us);

        std::size_t relevant_agents = 0;
        const auto snapshot_start = std::chrono::steady_clock::now();
        const network_example::WorldSnapshot world_snapshot =
            engine.build_shared_world_snapshot(tick * 66u);
        for (network_example::KernelEngine::PeerSession& session : sessions) {
            const network_example::WorldSnapshot relevant =
                engine.build_relevant_snapshot(session, world_snapshot);
            const network_example::WorldSnapshot send =
                engine.build_snapshot_send_set(session, relevant, 1200u);
            for (const network_example::EntitySnapshot& entity :
                 relevant.entities) {
                if (entity.actor_type == network_example::ActorType::kAgent) {
                    ++relevant_agents;
                }
            }
        }
        snapshot_us += micros_since(snapshot_start);
        relevant_agent_total += relevant_agents;
        if (tick % 10 == 0) {
            for (KernelServerEntityState& state : moving_census) state.struct_size = sizeof(KernelServerEntityState);
            const std::uint32_t n = Kernel_ServerQueryEntities(kernel, 0u, moving_census.data(),
                static_cast<std::uint32_t>(moving_census.size()));
            for (std::uint32_t e = 0; e < n; ++e) {
                const KernelServerEntityState& st = moving_census[e];
                if (st.actor_type != network_example::game_server::kActorTypeAgent) continue;
                ++moving_samples;
                if (std::sqrt(st.velocity.x * st.velocity.x + st.velocity.z * st.velocity.z) > 0.2f) ++moving_total;
            }
        }
    }
    KernelBenchmarkStats bench_after{};
    bench_after.struct_size = sizeof(bench_after);
    require(Kernel_GetBenchmarkStats(kernel, &bench_after));

    std::vector<KernelServerEntityState> census(kOpenWorldQueryCapacity);
    for (KernelServerEntityState& state : census) {
        state.struct_size = sizeof(KernelServerEntityState);
    }
    OpenWorldRow row;
    row.name = name;
    row.world_agents = agent_count;
    row.world_entities = Kernel_ServerQueryEntities(
        kernel, 0u, census.data(),
        static_cast<std::uint32_t>(census.size()));
    row.lowest_actor_y = 0.0f;
    std::size_t census_agents = 0, elevated = 0;
    for (std::uint32_t index = 0; index < row.world_entities; ++index) {
        if (census[index].actor_type == network_example::game_server::kActorTypeAgent) ++row.live_agents;
        row.lowest_actor_y = std::min(row.lowest_actor_y, census[index].position.y);
        if (ground == nullptr || census[index].actor_type != network_example::game_server::kActorTypeAgent) continue;
        ++census_agents;
        const KernelVec3 at = census[index].position;
        if (at.y > ground_y(at.x, at.z) + 3.0f) ++elevated;
    }
    if (census_agents > 0) row.elevated_share = static_cast<double>(elevated) / static_cast<double>(census_agents);
    row.agents_driven = static_cast<std::uint32_t>(manager.agent_count());
    row.relevant_per_session = static_cast<double>(relevant_agent_total) /
        static_cast<double>(sample_ticks * sessions.size());
    row.ai_us = ai_us / static_cast<double>(sample_ticks);
    row.kernel_us = kernel_us / static_cast<double>(sample_ticks);
    row.kernel_max_us = kernel_max_us;
    row.jolt_bodies = engine.physics_world() != nullptr ? engine.physics_world()->body_count() : 0;
    row.snapshot_round_us = snapshot_us / static_cast<double>(sample_ticks);
    row.moving_share = moving_samples > 0 ? static_cast<double>(moving_total) / static_cast<double>(moving_samples) : 0.0;
    row.stepped_share = static_cast<double>(bench_after.character_move_count - bench_before.character_move_count) /
        (static_cast<double>(sample_ticks) * static_cast<double>(agent_count + players.size()));
    row.character_move_us = static_cast<double>(bench_after.character_move_cost_us - bench_before.character_move_cost_us) /
        static_cast<double>(sample_ticks);

    Kernel_Destroy(kernel);
    return row;
}

// 16 players on a 4 x 4 grid, `spacing` apart, centred on the origin.
std::vector<KernelVec3> spread_players(float spacing) {
    std::vector<KernelVec3> positions;
    for (std::size_t index = 0; index < kOpenWorldSessions; ++index) {
        positions.push_back(KernelVec3{
            (static_cast<float>(index % 4) - 1.5f) * spacing,
            1.0f,
            (static_cast<float>(index / 4) - 1.5f) * spacing});
    }
    return positions;
}

void print_open_world_table(const Catalog& catalog) {
    const std::vector<std::uint8_t> kilometre_scene = read_binary_file(
        (runfiles_root() / "game_server" / "tests" / "test_mesh_assets" /
         "jolt" / "plane_1000x1000.joltmesh")
            .string());
    require(!kilometre_scene.empty());

    std::printf(
        "I. OPEN WORLD: shipping density (52 agents / 200 m square), %zu sessions\n",
        kOpenWorldSessions);
    std::printf(
        "%-28s %6s %7s %7s %8s %8s %9s %10s %12s %11s %9s\n",
        "map", "agents", "driven", "entity", "rel/sess", "lowest y",
        "ai us", "kernel us", "snap rnd us", "snap/tick", "% of 33ms");
    // Clustered players for the party row: inside one another's relevance
    // radius, standing in the middle of the agent grid.
    std::vector<KernelVec3> party;
    for (std::size_t index = 0; index < kOpenWorldSessions; ++index) {
        party.push_back(KernelVec3{
            static_cast<float>(index % 4) * 2.0f,
            1.0f,
            static_cast<float>(index / 4) * 2.0f});
    }
    const OpenWorldRow rows[] = {
        measure_open_world(
            catalog, "200 m, players spread 50 m",
            catalog.scene_bytes, 100.0f, 52, spread_players(50.0f),
            next_port++),
        measure_open_world(
            catalog, "1 km, players spread 250 m",
            kilometre_scene, 500.0f, 1300, spread_players(250.0f),
            next_port++),
        measure_open_world(
            catalog, "1 km, players in one party",
            kilometre_scene, 500.0f, 1300, party, next_port++),
    };
    for (const OpenWorldRow& row : rows) {
        const double snapshot_per_tick_us = row.snapshot_round_us *
            static_cast<double>(kOpenWorldSnapshotRate) /
            static_cast<double>(kServerTickRate);
        const double total_us = row.ai_us + row.kernel_us + snapshot_per_tick_us;
        std::printf(
            "%-28s %6zu %7u %7u %8.1f %8.2f %9.1f %10.1f %12.1f %11.1f %9.1f\n",
            row.name,
            row.world_agents,
            row.agents_driven,
            row.world_entities,
            row.relevant_per_session,
            row.lowest_actor_y,
            row.ai_us,
            row.kernel_us,
            row.snapshot_round_us,
            snapshot_per_tick_us,
            total_us / (1'000'000.0 / kServerTickRate) * 100.0);
    }
    std::printf("\n");
}


// 2880 m open world (2026-11-29): the agent ceiling stays at the 1 km row's
// 1300 instead of growing with the area, on a generated terrain.
//
// Rows: the 1 km plane for reference; a flat 2880 m heightfield (map size and
// the 3600-tile StaticCompound, nothing else); the generated terrain without
// and with its navmesh (route queries now run); players in one party.
//
// The terrain is the random_terrain_test scene's painted ground mirror-tiled to 2880
// m with 237 stamps (648 m density), as random_ground_measure makes it. Its
// collision artifact is ~145 MB, over KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES:
// running the 2880 rows needs that limit raised in a local build (the 1 km
// rows fit). BENCH_ROWS picks rows: k a b c d e (0.3 m), K C D (0.6 m
// collision), S (0.6 m surface error), P (corner precision); default all.
//
//   bazel run -c opt //game_server:agent_cpu_bench -- --open-world-2880
//
// Measured 2026-11-29, idle machine, two runs: kernel tick 1.8 ms on the 1 km
// plane, 7.3-7.7 ms on a 1 km flat heightfield, 7.3-8.4 ms on the 2880 m flat
// field and 7.7-8.0 ms on the 2880 m terrain (navmesh and a one-party session
// change nothing); AI ~0.43 ms, snapshots ~0.15 ms a tick; 24-27% of 33 ms.
// So the tick on any heightfield is ~4x the plane mesh's at 1300 agents, the
// same at 1 km and 2880 m. The profile is CharacterVirtual against heightfield triangles
// (WalkHeightField, GJK, CollideConvexVsTriangles): a per-agent cost of the
// 0.3 m terrain, not of the map's size.
//
// 0.6 m collision samples (sample_stride 2, two idle runs): kernel 4.5-4.6 ms
// on the 1 km flat field and 4.7-5.2 ms on the 2880 m terrain, -37%, still
// ~2.6x the plane; artifact 144.5 -> 39.9 MB. The surface against the 0.3 m
// one over 200k rays: mean 1.0 cm, p99 6.7 cm, p99.9 46 cm, max 3.4 m (cliffs
// and stamp walls); 1.3% of points over 5 cm above, 1.2% below.
namespace terrain = network_example::game_server::terrain;

struct BigMap {
    terrain::HeightGrid terrain_heights;
    std::vector<std::uint8_t> terrain_scene;
    std::vector<std::uint8_t> terrain_navmesh;
    terrain::HeightGrid flat_heights;
    std::vector<std::uint8_t> flat_scene;
    std::vector<std::uint8_t> terrain_scene_06;   // 0.6 m collision samples
};

BigMap build_big_map(float edge_m) {
    network_example::game_server::GameServerGameplayConfig config =
        network_example::game_server::load_scene_template_config_from_catalog_file(
            (runfiles_root() / "game_server" / "gameplay_catalog" / "gameplay_catalog.yaml").string(),
            "random_terrain_test");
    network_example::game_server::TerrainCatalogConfig& t = config.terrain;
    const terrain::GroundMapAsset src = t.library.ground_maps[t.base.ground_map];
    require(src.is_levels());
    t.base.cells_x = t.base.cells_z = static_cast<std::int32_t>(std::lround(edge_m * 10.0 / 3.0));
    terrain::GroundMapAsset g;
    g.name = "mirror";
    g.level_count = src.level_count;
    g.samples_x = g.samples_z = t.base.cells_x + 1;
    const int e0 = src.samples_x - 1;
    auto fold = [&](int k) { k %= 2 * e0; return k > e0 ? 2 * e0 - k : k; };
    g.levels.reserve(static_cast<std::size_t>(g.samples_x) * g.samples_z);
    for (int j = 0; j < g.samples_z; ++j)
        for (int i = 0; i < g.samples_x; ++i)
            g.levels.push_back(src.levels[static_cast<std::size_t>(fold(j)) * src.samples_x + fold(i)]);
    t.library.ground_maps = {g};
    t.base.ground_map = 0;
    const double area_scale = (edge_m / 648.0) * (edge_m / 648.0);
    t.layout.stamp_count = static_cast<int>(12.0 * area_scale + 0.5);
    t.min_stamp_count = static_cast<int>(t.layout.stamp_count * 0.83);
    t.accept.min_placed = t.min_stamp_count;

    terrain::GenerateRequest req;
    req.base = t.base;
    req.seed = 1;
    req.layout = t.layout;
    req.min_stamp_count = t.min_stamp_count;
    req.max_retries = t.max_retries;
    req.accept = t.accept;
    terrain::GenerateResult res;
    std::string error;
    const auto start = std::chrono::steady_clock::now();
    if (!terrain::generate_terrain(req, t.library, &res, &error)) {
        std::fprintf(stderr, "generate_terrain: %s\n", error.c_str());
        require(false);
    }
    BigMap map;
    map.terrain_heights = res.heights;
    map.terrain_navmesh = terrain::write_navmesh_tiles(*res.navmesh);
    dtFreeNavMesh(res.navmesh);
    terrain::TerrainArtifactStats stats;
    require(terrain::build_static_scene_artifact(
        map.terrain_heights, terrain::TerrainArtifactOptions{}, &map.terrain_scene, &stats, &error));
    {
        terrain::TerrainArtifactOptions coarse;
        coarse.sample_stride = 2;
        require(terrain::build_static_scene_artifact(
            map.terrain_heights, coarse, &map.terrain_scene_06, &stats, &error));
    }
    map.flat_heights.samples_x = map.flat_heights.samples_z = map.terrain_heights.samples_x;
    map.flat_heights.cm.assign(map.terrain_heights.cm.size(), 0);
    require(terrain::build_static_scene_artifact(
        map.flat_heights, terrain::TerrainArtifactOptions{}, &map.flat_scene, &stats, &error));
    std::printf("%.0f m map: %d stamps placed, terrain %.1f MB (0.6 m: %.1f MB) / navmesh %.1f MB / flat %.1f MB, built in %.1f s\n",
        edge_m, static_cast<int>(res.recipe.placements.size()), map.terrain_scene.size() / 1048576.0,
        map.terrain_scene_06.size() / 1048576.0,
        map.terrain_navmesh.size() / 1048576.0, map.flat_scene.size() / 1048576.0,
        micros_since(start) / 1e6);
    return map;
}

void print_open_world_row(const OpenWorldRow& row) {
    const double snapshot_per_tick_us = row.snapshot_round_us *
        static_cast<double>(kOpenWorldSnapshotRate) /
        static_cast<double>(kServerTickRate);
    const double total_us = row.ai_us + row.kernel_us + snapshot_per_tick_us;
    std::printf(
        "%-34s %6zu %7u %7u %8.1f %8.2f %9.1f %10.1f %12.1f %11.1f %9.1f\n",
        row.name, row.world_agents, row.agents_driven, row.world_entities,
        row.relevant_per_session, row.lowest_actor_y, row.ai_us, row.kernel_us,
        row.snapshot_round_us, snapshot_per_tick_us,
        total_us / (1'000'000.0 / kServerTickRate) * 100.0);
    std::fflush(stdout);
}

void print_open_world_2880_table(const Catalog& catalog) {
    const std::vector<std::uint8_t> kilometre_scene = read_binary_file(
        (runfiles_root() / "game_server" / "tests" / "test_mesh_assets" /
         "jolt" / "plane_1000x1000.joltmesh")
            .string());
    const BigMap map = build_big_map(2880.0f);
    const float half = 1440.0f;
    std::printf("J. OPEN WORLD 2880 m: 1300 agents (not area-scaled), %zu sessions\n", kOpenWorldSessions);
    std::printf(
        "%-34s %6s %7s %7s %8s %8s %9s %10s %12s %11s %9s\n",
        "map", "agents", "driven", "entity", "rel/sess", "lowest y",
        "ai us", "kernel us", "snap rnd us", "snap/tick", "% of 33ms");
    std::vector<KernelVec3> party;
    for (std::size_t index = 0; index < kOpenWorldSessions; ++index)
        party.push_back(KernelVec3{static_cast<float>(index % 4) * 2.0f, 1.0f, static_cast<float>(index / 4) * 2.0f});
    // A flat 1 km heightfield: heightfield tiles versus the plane mesh, at
    // the 1 km row's size.
    terrain::HeightGrid km_flat;
    km_flat.samples_x = km_flat.samples_z = 3334;
    km_flat.cm.assign(static_cast<std::size_t>(3334) * 3334, 0);
    std::vector<std::uint8_t> km_flat_scene;
    {
        terrain::TerrainArtifactStats stats;
        std::string e;
        require(terrain::build_static_scene_artifact(km_flat, terrain::TerrainArtifactOptions{}, &km_flat_scene, &stats, &e));
    }
    std::vector<std::uint8_t> km_flat_scene_06;
    {
        // 3334 samples = 3333 cells, odd: drop to 3333 samples for stride 2.
        terrain::HeightGrid even = km_flat;
        even.samples_x = even.samples_z = 3333;
        even.cm.assign(static_cast<std::size_t>(3333) * 3333, 0);
        terrain::TerrainArtifactOptions coarse;
        coarse.sample_stride = 2;
        terrain::TerrainArtifactStats stats;
        std::string e;
        require(terrain::build_static_scene_artifact(even, coarse, &km_flat_scene_06, &stats, &e));
    }
    const char* only = std::getenv("BENCH_ROWS");   // e.g. "ab": run rows a and b only; "-" skips all
    const auto want = [&](char row) { return only == nullptr || std::strchr(only, row) != nullptr; };
    if (want('k')) print_open_world_row(measure_open_world(catalog, "1 km flat field, spread 250 m",
        km_flat_scene, 500.0f, 1300, spread_players(250.0f), next_port++, &km_flat));
    if (want('K')) print_open_world_row(measure_open_world(catalog, "1 km flat field 0.6 m, spread 250",
        km_flat_scene_06, 500.0f, 1300, spread_players(250.0f), next_port++, &km_flat));
    if (want('a')) print_open_world_row(measure_open_world(catalog, "1 km plane, spread 250 m",
        kilometre_scene, 500.0f, 1300, spread_players(250.0f), next_port++));
    if (want('b')) print_open_world_row(measure_open_world(catalog, "2880 flat field, spread 720 m",
        map.flat_scene, half, 1300, spread_players(720.0f), next_port++, &map.flat_heights));
    if (want('c')) print_open_world_row(measure_open_world(catalog, "2880 terrain, spread 720 m",
        map.terrain_scene, half, 1300, spread_players(720.0f), next_port++, &map.terrain_heights));
    if (want('d')) print_open_world_row(measure_open_world(catalog, "2880 terrain+navmesh, spread 720",
        map.terrain_scene, half, 1300, spread_players(720.0f), next_port++, &map.terrain_heights, &map.terrain_navmesh));
    if (want('C')) print_open_world_row(measure_open_world(catalog, "2880 terrain 0.6 m, spread 720",
        map.terrain_scene_06, half, 1300, spread_players(720.0f), next_port++, &map.terrain_heights));
    if (want('D')) print_open_world_row(measure_open_world(catalog, "2880 terrain 0.6 m+navmesh, 720",
        map.terrain_scene_06, half, 1300, spread_players(720.0f), next_port++, &map.terrain_heights, &map.terrain_navmesh));
    if (want('e')) print_open_world_row(measure_open_world(catalog, "2880 terrain+navmesh, one party",
        map.terrain_scene, half, 1300, party, next_port++, &map.terrain_heights, &map.terrain_navmesh));
    std::printf("\n");

    // How far the 0.6 m collision surface sits from the 0.3 m one: downward
    // rays at random points against both artifacts.
    if (want('S')) {
        namespace physics = network_example::physics;
        physics::PhysicsWorld fine, coarse;
        physics::CollisionObjectIdentity sid;
        sid.collider_id = 1;
        sid.scene_id = 1;
        sid.kind = physics::CollisionObjectKind::kTerrain;
        sid.layer = physics::CollisionLayer::kTerrain;
        std::string e;
        require(fine.load_static_scene(map.terrain_scene, sid, &e) && coarse.load_static_scene(map.terrain_scene_06, sid, &e));
        std::uint64_t rng = 12345;
        auto frand = [&]() { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return static_cast<float>((rng >> 40) & 0xFFFFFF) / 16777216.0f; };
        std::vector<float> err;
        int above = 0, below = 0;
        const int n = 200000;
        for (int k = 0; k < n; ++k) {
            physics::RayCastRequest rq;
            rq.origin = {(frand() * 2 - 1) * (half - 1), 500.0f, (frand() * 2 - 1) * (half - 1)};
            rq.direction = {0.0f, -1.0f, 0.0f};
            rq.max_distance = 1000.0f;
            physics::CollisionHit a, b;
            if (!fine.ray_cast_closest(rq, &a) || !coarse.ray_cast_closest(rq, &b)) continue;
            const float d = b.position.y - a.position.y;
            err.push_back(std::fabs(d));
            if (d > 0.05f) ++above;
            if (d < -0.05f) ++below;
        }
        std::sort(err.begin(), err.end());
        double mean = 0;
        for (float v : err) mean += v;
        mean /= static_cast<double>(err.size());
        const auto q = [&](double f) { return err[std::min(err.size() - 1, static_cast<std::size_t>(f * err.size()))] * 100.0f; };
        std::printf("0.6 m vs 0.3 m surface over %zu points: mean %.2f cm, p50 %.2f, p90 %.2f, p99 %.2f, p99.9 %.2f, max %.2f cm | >5 cm above %.2f%%, below %.2f%%\n\n",
            err.size(), mean * 100.0, q(0.5), q(0.9), q(0.99), q(0.999), err.back() * 100.0f,
            100.0 * above / err.size(), 100.0 * below / err.size());
    }

    if (!want('P')) return;
    // Corner precision: the same capsule, the same inputs, at the map centre
    // and near each corner of the flat field. Translation should not change the
    // trajectory beyond float rounding at that distance (~0.12 mm at 1440 m).
    namespace physics = network_example::physics;
    physics::PhysicsWorld world;
    physics::CollisionObjectIdentity id;
    id.collider_id = 1;
    id.scene_id = 1;
    id.kind = physics::CollisionObjectKind::kTerrain;
    id.layer = physics::CollisionLayer::kTerrain;
    std::string error;
    require(world.valid() && world.load_static_scene(map.flat_scene, id, &error));
    physics::CharacterDescriptor character;
    character.character_id = 7;
    character.shape.type = physics::CollisionShapeType::kCapsule;
    character.shape.radius = 0.4f;
    character.shape.capsule_half_height = 0.5f;
    require(world.upsert_character(character, &error));
    struct Trace { std::vector<glm::vec3> offset; std::vector<physics::CharacterGroundState> ground; };
    const auto run = [&](glm::vec3 start) {
        Trace trace;
        glm::vec3 position = start, velocity{0.0f};
        for (int tick = 0; tick < 600; ++tick) {
            // Walk a square at 5 m/s, jump every 2 s, crawl at 1 cm/s for the
            // last 5 s (the motion float rounding eats first).
            const float speed = tick < 450 ? 5.0f : 0.01f;
            const int leg = (tick / 60) % 4;
            const glm::vec3 dir = leg == 0 ? glm::vec3{1, 0, 0} : leg == 1 ? glm::vec3{0, 0, 1} : leg == 2 ? glm::vec3{-1, 0, 0} : glm::vec3{0, 0, -1};
            velocity.x = dir.x * speed;
            velocity.z = dir.z * speed;
            // CharacterVirtual leaves gravity to the caller.
            velocity.y -= 9.81f / 30.0f;
            if (tick % 60 == 0 && tick < 450) velocity.y = 5.0f;
            physics::CharacterMoveRequest rq;
            rq.character_id = 7;
            rq.current_position = position;
            rq.linear_velocity = velocity;
            rq.delta_seconds = 1.0f / 30.0f;
            physics::CharacterMoveResult out;
            require(world.move_character(rq, &out, &error));
            position = out.position;
            velocity = out.linear_velocity;
            if (out.ground_state == physics::CharacterGroundState::kGrounded && velocity.y < 0.0f) velocity.y = 0.0f;
            trace.offset.push_back(position - start);
            trace.ground.push_back(out.ground_state);
        }
        return trace;
    };
    // Pairs that separate float magnitude from where a start sits against the
    // 0.3 m samples and 48 m tile seams (its "phase"): a same-phase pair far
    // apart differs only by float rounding; a different-phase pair close to the
    // origin differs only by geometry.
    const auto compare = [&](const char* what, glm::vec3 a, glm::vec3 b) {
        const Trace ta = run(a), tb = run(b);
        float worst = 0.0f;
        int first = -1, ground_mismatch = 0;
        for (std::size_t k = 0; k < ta.offset.size(); ++k) {
            const float d = glm::length(ta.offset[k] - tb.offset[k]);
            if (d > 1e-3f && first < 0) first = static_cast<int>(k);
            worst = std::max(worst, d);
            if (ta.ground[k] != tb.ground[k]) ++ground_mismatch;
        }
        std::printf("%-44s (%7.1f,%7.1f) vs (%7.1f,%7.1f): max %8.3f mm, first >1 mm at tick %d, ground mismatch %d/600, end %.3f vs %.3f m\n",
            what, a.x, a.z, b.x, b.z, worst * 1000.0f, first, ground_mismatch, glm::length(ta.offset.back()), glm::length(tb.offset.back()));
    };
    const auto at = [](float x, float z) { return glm::vec3{x, 1.0f, z}; };
    compare("same phase, both near origin", at(0, 0), at(48, 48));
    compare("same phase, origin vs 1392 m (float only)", at(0, 0), at(1392, 1392));
    compare("same phase, origin vs -1392 m (float only)", at(0, 0), at(-1392, -1392));
    compare("same phase, 38 vs 1430 m (float only)", at(38, 38), at(1430, 1430));
    compare("different phase, near origin (geometry)", at(0, 0), at(38, 38));
    compare("same spot twice (determinism)", at(1430, 1430), at(1430, 1430));
}

// K. How much of the tick an engaged crowd costs (2026-11-29): the 2880 m
// terrain with its navmesh and 1300 agents, a share of them started next to
// one of the 16 players, the players running 15 m circles at 2.2 m/s (just
// under the chaser's 2.5) so the crowd keeps chasing. "moving" is the share
// of agents over 0.2 m/s, "stepped" the share of actors whose character move
// ran (the rest were idle skips). Needs the static scene limit raised
// locally, as table J does.
//
//   bazel run -c opt //game_server:agent_cpu_bench -- --engaged
//
// Measured 2026-11-29 on main b867eda9 (idle skip in), load 5, warmup 200
// (BENCH_WARMUP_TICKS): kernel 2.0 ms at 0% moving (char move 0.87 ms, the
// 1-in-8 refresh), 2.4 / 3.0 / 3.9 / 4.4 ms at 3.5 / 7.9 / 15.5 / 16.7%
// moving; character moves stay 50-60% of the kernel tick. About 13 us of
// kernel per extra stepped actor (8 us of it the character move). The crowd
// saturates near 17% moving -- 16 players, the inner ring stands and swings,
// the rest are blocked -- and decays to ~2% over a 4000-tick sample, so
// higher moving shares need a layout with more targets. Moving players
// (Kernel_ServerSetEntityTransform every tick) cost nothing measurable.
//
// With session-less runner targets (200 / 400 targets, two runs, load 4-6):
// moving agents reach 19 / 26 / 32 / 36% at 50 / 75 / 100% engaged (200
// targets) and 100% engaged (400); faster runners (2.8 m/s) do not raise it
// -- about a third of the placed chasers ever acquire a target. Kernel
// 5.3 / 6.3 / 7.0 / 8.4 ms at 39 / 45 / 49 / 58% of actors stepped (743 and
// 994 stepped actors for the last two). The cost follows stepped actors at
// ~12 us each: 50% of 1300 agents moving is ~750 stepped actors, inside the
// measured range, so ~7 ms kernel, ~23% of the 33 ms tick.
void print_engaged_table(const Catalog& catalog) {
    const BigMap map = build_big_map(2880.0f);
    std::printf("K. ENGAGED SHARE, 2880 m terrain + navmesh, 1300 agents, %zu sessions\n", kOpenWorldSessions);
    std::printf("%-30s %8s %8s %9s %10s %12s %11s %9s\n", "row", "moving", "stepped", "ai us", "kernel us",
        "char move us", "snap/tick", "% of 33ms");
    struct Case { const char* name; float engaged; float run; std::size_t runners = 0; };
    const Case cases[] = {
        {"0% engaged, players stand", 0.0f, 0.0f},
        {"0% engaged, players run", 0.0f, 2.2f},
        {"10% engaged, players run", 0.1f, 2.2f},
        {"25% engaged, players run", 0.25f, 2.2f},
        {"50% engaged, players run", 0.5f, 2.2f},
        {"100% engaged, players run", 1.0f, 2.2f},
        {"50% engaged, players stand", 0.5f, 0.0f},
        // 200 targets (16 players + 184 runners): about 3 chasers each at 50%.
        {"0% engaged, 200 targets run", 0.0f, 2.2f, 184},
        {"25% engaged, 200 targets run", 0.25f, 2.2f, 184},
        {"50% engaged, 200 targets run", 0.5f, 2.2f, 184},
        {"75% engaged, 200 targets run", 0.75f, 2.2f, 184},
        {"100% engaged, 200 targets run", 1.0f, 2.2f, 184},
        {"100% engaged, 400 targets run", 1.0f, 2.2f, 384},
        // Targets faster than the chaser's 2.5 m/s: the chase never closes.
        {"100% engaged, 400 targets 2.8", 1.0f, 2.8f, 384},
        {"100% engaged, 200 targets 2.8", 1.0f, 2.8f, 184},
    };
    const char* only_case = std::getenv("BENCH_CASE");   // index into cases, for profiling one
    for (std::size_t ci = 0; ci < std::size(cases); ++ci) {
        const Case& c = cases[ci];
        if (only_case != nullptr && static_cast<std::size_t>(std::atoi(only_case)) != ci) continue;
        const OpenWorldRow row = measure_open_world(catalog, c.name, map.terrain_scene, 1440.0f, 1300,
            spread_players(720.0f), next_port++, &map.terrain_heights, &map.terrain_navmesh, c.engaged, c.run,
            c.runners);
        const double snapshot_per_tick_us = row.snapshot_round_us * static_cast<double>(kOpenWorldSnapshotRate) /
            static_cast<double>(kServerTickRate);
        const double total_us = row.ai_us + row.kernel_us + snapshot_per_tick_us;
        std::printf("%-30s %7.1f%% %7.1f%% %9.1f %10.1f %12.1f %11.1f %9.1f\n", c.name, row.moving_share * 100.0,
            row.stepped_share * 100.0, row.ai_us, row.kernel_us, row.character_move_us, snapshot_per_tick_us,
            total_us / (1'000'000.0 / kServerTickRate) * 100.0);
        std::fflush(stdout);
    }
}

// L. Giantwood canopy (2026-12-03): level_forest_648 seed 1, 546 agents (the
// 1300 per km2 of table K, scaled to 648 m), 16 players spread 162 m. Rows:
// the bare heightfield with a navmesh baked without the canopy (the
// baseline), then the forest's own collision artifact (heightfield + canopy
// mesh + trunk cylinders) and navmesh, first with agents spawned on the
// ground, then on the canopy (along its roads, players on layer nodes,
// targets lifted onto any deck above them). "on deck" is the share of agents
// more than 3 m over the ground at the end of the sample.
//
//   bazel run -c opt //game_server:agent_cpu_bench -- --canopy
//
// Measured 2026-12-03 on claude/giantwood-k7b-benches (load 3-4), ground
// placements cleared of trunks: kernel 0.85 / 1.66 ms without the canopy
// (stand / 50% engaged), 0.83 / 1.73 ms with it and agents on the ground --
// the canopy costs ground agents nothing -- and 0.66 / 1.48 / 2.04 ms with
// them on the deck (50% / 100% engaged), cheaper than bare ground. Whole tick
// 2.7-7.1% of 33 ms. Engaged deck crowds follow targets down: 63% / 24%
// still on a deck at the end.
void print_canopy_table(const Catalog& catalog) {
    namespace gs = network_example::game_server;
    gs::GameServerGameplayConfig config = gs::load_scene_template_config_from_catalog_file(
        (runfiles_root() / "game_server" / "gameplay_catalog" / "gameplay_catalog.yaml").string(), "level_forest_648");
    config.terrain.seed = 1;
    gs::PreparedTerrain forest;
    std::string error;
    if (!gs::prepare_catalog_terrain(&config, {}, gs::TerrainRole::kServer, &forest, &error)) {
        std::fprintf(stderr, "prepare_catalog_terrain: %s\n", error.c_str());
        require(false);
    }
    terrain::CanopyParams params;
    terrain::CanopyStructures structures;
    bool has = false;
    require(terrain::recipe_canopy(forest.recipe.recipe, &params, &structures, &has, &error) && has);
    const std::vector<std::uint8_t> canopy_navmesh = config.navigation_mesh.artifact;

    std::vector<std::uint8_t> ground_scene;
    terrain::TerrainArtifactStats stats;
    require(terrain::build_static_scene_artifact(forest.heights, terrain::TerrainArtifactOptions{}, &ground_scene, &stats, &error));
    std::vector<std::uint8_t> ground_navmesh;
    {
        terrain::NavBakeStats bake;
        dtNavMesh* nav = terrain::bake_terrain_navmesh(forest.heights, terrain::NavBakeParams{}, &bake, &error);
        require(nav != nullptr);
        ground_navmesh = terrain::write_navmesh_tiles(*nav);
        dtFreeNavMesh(nav);
    }

    // The highest upward-facing canopy triangle over (x, z), else the ground:
    // triangles bucketed into 4 m cells.
    const terrain::HeightGrid& g = forest.heights;
    const float half = static_cast<float>(g.samples_x - 1) * 0.3f * 0.5f;
    constexpr float kCell = 4.0f;
    const int cells = static_cast<int>(std::ceil(2.0f * half / kCell)) + 1;
    struct Tri { float ax, ay, az, bx, by, bz, cx, cy, cz; };
    std::vector<Tri> tris;
    std::vector<std::vector<std::uint32_t>> buckets(static_cast<std::size_t>(cells) * cells);
    const terrain::StaticMesh& mesh = forest.canopy.mesh;
    const auto cell_of = [&](float w) { return std::clamp(static_cast<int>((w + half) / kCell), 0, cells - 1); };
    for (std::size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
        const auto v = [&](int k, int c) { return static_cast<float>(mesh.vertices_mm[mesh.indices[t + k] * 3 + c]) / 1000.0f; };
        const Tri tri{v(0, 0), v(0, 1), v(0, 2), v(1, 0), v(1, 1), v(1, 2), v(2, 0), v(2, 1), v(2, 2)};
        // y of (b - a) x (c - a): positive for a face whose normal points up.
        const float ny = (tri.bz - tri.az) * (tri.cx - tri.ax) - (tri.bx - tri.ax) * (tri.cz - tri.az);
        if (ny <= 0.0f) continue;
        const int i0 = cell_of(std::min({tri.ax, tri.bx, tri.cx})), i1 = cell_of(std::max({tri.ax, tri.bx, tri.cx}));
        const int j0 = cell_of(std::min({tri.az, tri.bz, tri.cz})), j1 = cell_of(std::max({tri.az, tri.bz, tri.cz}));
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i)
                buckets[static_cast<std::size_t>(j) * cells + i].push_back(static_cast<std::uint32_t>(tris.size()));
        tris.push_back(tri);
    }
    const std::function<float(float, float)> deck = [&](float x, float z) {
        const int i = std::clamp(static_cast<int>((x + half) / 0.3f), 0, g.samples_x - 1);
        const int j = std::clamp(static_cast<int>((z + half) / 0.3f), 0, g.samples_z - 1);
        float best = static_cast<float>(g.at(i, j)) / 100.0f;
        for (const std::uint32_t k : buckets[static_cast<std::size_t>(cell_of(z)) * cells + cell_of(x)]) {
            const Tri& t = tris[k];
            const float d = (t.bz - t.cz) * (t.ax - t.cx) + (t.cx - t.bx) * (t.az - t.cz);
            if (std::fabs(d) < 1e-9f) continue;
            const float l0 = ((t.bz - t.cz) * (x - t.cx) + (t.cx - t.bx) * (z - t.cz)) / d;
            const float l1 = ((t.cz - t.az) * (x - t.cx) + (t.ax - t.cx) * (z - t.cz)) / d;
            const float l2 = 1.0f - l0 - l1;
            if (l0 < 0.0f || l1 < 0.0f || l2 < 0.0f) continue;
            best = std::max(best, l0 * t.ay + l1 * t.by + l2 * t.cy);
        }
        return best;
    };

    // Agents along the roads and links (not ground ramps): agent a on road
    // a % roads, at t stepping by the golden ratio.
    std::vector<const terrain::CanopyRoad*> roads;
    for (const terrain::CanopyRoad& r : structures.roads)
        if (r.kind != terrain::CanopyRoadKind::kGroundRamp) roads.push_back(&r);
    require(!roads.empty());
    constexpr std::size_t kAgents = 546;
    std::vector<KernelVec3> spots;
    for (std::size_t a = 0; a < kAgents; ++a) {
        const terrain::CanopyRoad& r = *roads[a % roads.size()];
        const float t = 0.1f + 0.8f * std::fmod(0.618034f * static_cast<float>(a / roads.size()), 1.0f);
        const float u = 1.0f - t;
        const float w[4] = {u * u * u, 3.0f * u * u * t, 3.0f * u * t * t, t * t * t};
        KernelVec3 p{0.0f, 0.0f, 0.0f};
        for (int c = 0; c < 4; ++c) {
            p.x += w[c] * static_cast<float>(r.ctrl_mm[c][0]) / 1000.0f;
            p.z += w[c] * static_cast<float>(r.ctrl_mm[c][1]) / 1000.0f;
        }
        spots.push_back(p);
    }
    // Ground placements (spawns, engaged spawns, runner targets every tick)
    // inside a trunk or its root flare move out radially to 1.5 m past it.
    // Without this ~8% of a standing crowd spawned inside trunks: each guard
    // anchors where it spawned, is pushed out of the cylinder, and walks back
    // into the trunk for the whole sample (7.3% moving, +0.4 ms kernel).
    const std::function<KernelVec3(KernelVec3)> clear_trunks = [&](KernelVec3 p) {
        for (int pass = 0; pass < 4; ++pass) {
            bool moved = false;
            for (const terrain::CanopyTrunk& t : structures.trunks) {
                const float r = static_cast<float>(t.radius_mm) / 1000.0f *
                    (t.kind == terrain::CanopyTrunkKind::kEntrance ? 1.0f : static_cast<float>(params.flare_q16) / 65536.0f) + 1.5f;
                const float dx = p.x - static_cast<float>(t.x_mm) / 1000.0f, dz = p.z - static_cast<float>(t.z_mm) / 1000.0f;
                const float d = std::hypot(dx, dz);
                if (d >= r) continue;
                const float ux = d > 1e-3f ? dx / d : 1.0f, uz = d > 1e-3f ? dz / d : 0.0f;
                p.x = static_cast<float>(t.x_mm) / 1000.0f + ux * r;
                p.z = static_cast<float>(t.z_mm) / 1000.0f + uz * r;
                moved = true;
            }
            if (!moved) break;
        }
        return p;
    };
    // Players on 16 non-anchor nodes, spread through the list.
    std::vector<const terrain::CanopyNode*> nodes;
    for (const terrain::CanopyNode& n : structures.nodes)
        if (n.kind != terrain::CanopyNodeKind::kAnchor) nodes.push_back(&n);
    require(nodes.size() >= kOpenWorldSessions);
    std::vector<KernelVec3> deck_players;
    for (std::size_t p = 0; p < kOpenWorldSessions; ++p) {
        const terrain::CanopyNode& n = *nodes[p * nodes.size() / kOpenWorldSessions];
        deck_players.push_back(KernelVec3{static_cast<float>(n.x_mm) / 1000.0f, 0.0f, static_cast<float>(n.z_mm) / 1000.0f});
    }

    std::printf("L. GIANTWOOD CANOPY, level_forest_648 seed 1 (%zu trunks, %zu nodes, %zu roads, %zu tris), %zu agents, %zu sessions\n",
        structures.trunks.size(), structures.nodes.size(), structures.roads.size(), mesh.indices.size() / 3, kAgents,
        kOpenWorldSessions);
    std::printf("scenes: ground %.1f MB, canopy %.1f MB; navmesh ground %.2f MB, canopy %.2f MB\n",
        ground_scene.size() / 1048576.0, forest.collision_artifact.size() / 1048576.0, ground_navmesh.size() / 1048576.0,
        canopy_navmesh.size() / 1048576.0);
    std::printf("%-40s %8s %8s %8s %9s %10s %12s %11s %9s\n", "row", "moving", "stepped", "on deck", "ai us",
        "kernel us", "char move us", "snap/tick", "% of 33ms");
    enum class Where { kGroundOnly, kCanopyGround, kCanopyDeck };
    struct Case { const char* name; Where where; float engaged; float run; std::size_t runners; };
    // 84 runners + 16 players = 100 targets: table K's 200, scaled by area.
    const Case cases[] = {
        {"no canopy, 0% engaged, stand", Where::kGroundOnly, 0.0f, 0.0f, 0},
        {"no canopy, 50% engaged, 100 run", Where::kGroundOnly, 0.5f, 2.2f, 84},
        {"canopy, on ground, 0% engaged, stand", Where::kCanopyGround, 0.0f, 0.0f, 0},
        {"canopy, on ground, 50% engaged, 100 run", Where::kCanopyGround, 0.5f, 2.2f, 84},
        {"canopy, on deck, 0% engaged, stand", Where::kCanopyDeck, 0.0f, 0.0f, 0},
        {"canopy, on deck, 50% engaged, 100 run", Where::kCanopyDeck, 0.5f, 2.2f, 84},
        {"canopy, on deck, 100% engaged, 100 run", Where::kCanopyDeck, 1.0f, 2.2f, 84},
    };
    const char* only_case = std::getenv("BENCH_CASE");   // index into cases, for profiling one
    for (std::size_t ci = 0; ci < std::size(cases); ++ci) {
        const Case& c = cases[ci];
        if (only_case != nullptr && static_cast<std::size_t>(std::atoi(only_case)) != ci) continue;
        const bool on_deck = c.where == Where::kCanopyDeck;
        const bool canopy = c.where != Where::kGroundOnly;
        const OpenWorldRow row = measure_open_world(catalog, c.name, canopy ? forest.collision_artifact : ground_scene,
            324.0f, kAgents, on_deck ? deck_players : spread_players(162.0f), next_port++, &forest.heights,
            canopy ? &canopy_navmesh : &ground_navmesh, c.engaged, c.run, c.runners, on_deck ? &deck : nullptr,
            on_deck ? &spots : nullptr, on_deck ? nullptr : &clear_trunks);
        const double snapshot_per_tick_us = row.snapshot_round_us * static_cast<double>(kOpenWorldSnapshotRate) /
            static_cast<double>(kServerTickRate);
        const double total_us = row.ai_us + row.kernel_us + snapshot_per_tick_us;
        std::printf("%-40s %7.1f%% %7.1f%% %7.1f%% %9.1f %10.1f %12.1f %11.1f %9.1f\n", c.name, row.moving_share * 100.0,
            row.stepped_share * 100.0, row.elevated_share * 100.0, row.ai_us, row.kernel_us, row.character_move_us,
            snapshot_per_tick_us, total_us / (1'000'000.0 / kServerTickRate) * 100.0);
        std::fflush(stdout);
    }
}

}  // namespace

// M. Agent budget scale (2026-12-04): agent_budget 256 / 512 / 768 / 1024
// with patrol_budget and reinforce_budget scaled by the same factor, each row
// filling its budget with chaser_grunt on the 2880 m terrain + navmesh, 16
// sessions (table K's world). The bench places the agents itself; the
// directors still run under the scaled budgets and may add on top. 1300 and
// past it probe the Jolt body ceiling (PhysicsWorld::kMaxBodies): past it a
// collider's body creation fails and the collider is silently absent.
//
//   bazel run -c opt //game_server:agent_cpu_bench -- --budget-scale
//
// BENCH_BUDGET_COUNTS="256,512" overrides the agent counts; each runs at the
// catalog's budgets scaled by ceil(count / agent_budget).
//
// Measured 2026-12-04 on main eed70dd3, two runs within 5%, load ~5, warmup
// 200: every agent is 2 Jolt bodies (each player too), so the 4096 ceiling is
// ~2030 agents with players standing and ~1850 with 184 runners. Kernel per
// tick, idle / 50% engaged: 256 0.44 / 1.3 ms, 512 0.8 / 2.2, 768 1.1 / 3.2,
// 1024 1.5 / 4.2, 1300 2.1 / 5.3 ms; whole tick 1.7 / 4.4% -> 7.9 / 18% of
// 33 ms. Linear, ~1.5 us idle / ~4 us engaged per agent. At 2048 and 2200 the
// bodies stop at 4096, the extra agents exist with no collider, and every
// tick logs a "Jolt body creation failed" line per missing collider.
void print_budget_scale_table(const Catalog& catalog) {
    const BigMap map = build_big_map(2880.0f);
    std::vector<std::size_t> counts{256, 512, 768, 1024, 1300};
    if (const char* env = std::getenv("BENCH_BUDGET_COUNTS")) {
        counts.clear();
        char* p = const_cast<char*>(env);
        while (*p != '\0') {
            counts.push_back(static_cast<std::size_t>(std::strtoul(p, &p, 10)));
            if (*p == ',') ++p;
        }
    }
    const std::size_t base = catalog.config.agent_budget.max_live_agents;
    std::printf("M. AGENT BUDGET SCALE, 2880 m terrain + navmesh, %zu sessions, catalog agent %zu patrol %u "
        "reinforce %u, Jolt body ceiling %u\n", kOpenWorldSessions, base,
        catalog.config.patrol_budget.max_live_agents, catalog.config.reinforce_budget.max_live_agents,
        network_example::physics::PhysicsWorld::kMaxBodies);
    std::printf("%-26s %6s %6s %7s %8s %8s %10s %11s %10s %9s\n", "row", "placed", "live", "bodies",
        "stepped", "ai us", "kernel us", "kernel max", "snap/tick", "% of 33ms");
    struct Case { const char* name; float engaged; float run; std::size_t runners; };
    const Case cases[] = {
        {"idle, players stand", 0.0f, 0.0f, 0},
        {"50% engaged, 200 run", 0.5f, 2.2f, 184},
    };
    const char* only_case = std::getenv("BENCH_CASE");
    for (std::size_t ci = 0; ci < std::size(cases); ++ci) {
        if (only_case != nullptr && static_cast<std::size_t>(std::atoi(only_case)) != ci) continue;
        const Case& c = cases[ci];
        for (const std::size_t count : counts) {
            const std::uint32_t scale = static_cast<std::uint32_t>((count + base - 1) / base);
            const OpenWorldRow row = measure_open_world(catalog, c.name, map.terrain_scene, 1440.0f, count,
                spread_players(720.0f), next_port++, &map.terrain_heights, &map.terrain_navmesh, c.engaged, c.run,
                c.runners, nullptr, nullptr, nullptr, scale);
            const double snapshot_per_tick_us = row.snapshot_round_us * static_cast<double>(kOpenWorldSnapshotRate) /
                static_cast<double>(kServerTickRate);
            const double total_us = row.ai_us + row.kernel_us + snapshot_per_tick_us;
            std::printf("%-20s x%-4u %6zu %6zu %7u %7.1f%% %8.1f %10.1f %11.1f %10.1f %9.1f\n", c.name, scale, count,
                row.live_agents, row.jolt_bodies, row.stepped_share * 100.0, row.ai_us, row.kernel_us,
                row.kernel_max_us, snapshot_per_tick_us, total_us / (1'000'000.0 / kServerTickRate) * 100.0);
            std::fflush(stdout);
        }
    }
}

int main(int argc, char** argv) {
    const Catalog catalog = load_catalog();
    if (argc > 1 && std::string(argv[1]) == "--budget-scale") {
        print_budget_scale_table(catalog);
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--engaged") {
        print_engaged_table(catalog);
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--canopy") {
        print_canopy_table(catalog);
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--open-world-2880") {
        print_open_world_2880_table(catalog);
        return 0;
    }
    // The open-world table alone, without the minutes the rest take.
    if (argc > 1 && std::string(argv[1]) == "--open-world") {
        print_open_world_table(catalog);
        return 0;
    }
    std::printf(
        "tick_rate=%u Hz  budget=%.1f ms/tick  warmup=%u ticks  sample=%u ticks\n\n",
        kServerTickRate,
        1000.0 / static_cast<double>(kServerTickRate),
        kWarmupTicks,
        kSampleTicks);
    print_table(catalog, "A. NO AI, idle", Drive::kNone, false);
    print_table(catalog, "B. CONTROLLER, idle", Drive::kController, false);
    print_table(catalog, "C. CONTROLLER, engaged", Drive::kController, true);
    print_table(catalog, "D. MANAGER (shipping path), engaged", Drive::kManager, true);
    print_snapshot_table(catalog, 1);
    print_snapshot_table(catalog, 4);
    print_scenario_table(catalog);
    print_composition_table(catalog);
    print_locomotion_table();
    print_open_world_table(catalog);
    return 0;
}
