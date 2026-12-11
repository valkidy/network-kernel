// What combat events cost each client today: P0 of
// docs/COMBAT_EVENT_BATCHING_PLAN.md.
//
// The server sends each FireConfirmed / HitConfirmed / DamageApplied /
// Explosion to each session that may see it as its own reliable packet: a 28 B
// packet header and a 34 B event. This bench drives a shipping-catalog crowd of
// gingerbread units (melee, warrior, mage, archer) at one or four players at
// the player spawn of scene 100 (composed_mesh_test; the initial camp's ground
// ends ~13 m out and the crowd fell off it), each unit locked on a player the
// way an assault wave is, the players healed every tick so the fight goes on.
// It reads every packet the server hands each session off a loopback
// transport. Per session it reports the combat events by type, their bytes
// next to the snapshot channel's, and how many combat events share a tick --
// which is what decides what merging them into one packet per tick (P1) or
// also compacting each record (P2) saves. The players do not fire: their own
// weapons' events come on top (the plan's §1 estimates them).
//
// Bytes are kernel packet bytes (header + payload), before GameNetworkingSockets
// adds its own framing; the transport's own coalescing is not measured here.
// The scene's own directors and patrols run too, so the world holds more
// agents than the row's count; only the locked crowd is near the players.
//
// Reported, not asserted. Run it with
//   bazel run -c opt //game_server:combat_event_traffic_bench
// BENCH_ENTRY=gameplay_catalog.yaml picks another bundle entry; BENCH_DEBUG=1
// prints the crowd's size and spread every second.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "game_server/src/agent_behavior.h"
#include "game_server/src/agent_runtime.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"
#include "protocol/public/network_packets.h"
#include "protocol/public/packet_header.h"
#include "transport/public/loopback_transport.h"

#define private public
#include "kernel/src/kernel.h"
#undef private

namespace gs = network_example::game_server;
namespace ne = network_example;

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "combat_event_traffic_bench: require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(condition) require_impl((condition), __LINE__, #condition)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr std::uint32_t kServerTickRate = 30;
constexpr std::uint32_t kWarmupTicks = 60;
constexpr std::uint32_t kSampleTicks = 300;
constexpr double kSampleSeconds =
    static_cast<double>(kSampleTicks) / static_cast<double>(kServerTickRate);
// One batch packet: the 28 B header, then server_tick u32, count u16,
// reserved u16 (the plan's §3.1).
constexpr double kBatchOverhead = static_cast<double>(ne::kPacketHeaderSize) + 8.0;
constexpr double kEventRecord = 34.0;
constexpr double kCompactRecord = 16.0;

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
        std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

struct Catalog {
    gs::GameServerGameplayConfig config;
    gs::KernelGameplayCatalogStorage storage;
    std::vector<std::uint8_t> scene_bytes;
};

Catalog load_catalog() {
    const std::vector<std::uint8_t> bundle = read_binary_file(
        (runfiles_root() / "game_server" / "gameplay_catalog_bundle" / "bundle.zip").string());
    Catalog catalog;
    catalog.config = gs::load_gameplay_config_from_bundle_memory(
        bundle.data(), static_cast<std::uint32_t>(bundle.size()), std::getenv("BENCH_ENTRY") != nullptr ? std::getenv("BENCH_ENTRY") : "gameplay_catalog.scene_100.yaml");
    catalog.storage = gs::build_kernel_gameplay_catalog(catalog.config);
    catalog.scene_bytes = gs::load_gameplay_bundle_entry_bytes(
        bundle.data(), static_cast<std::uint32_t>(bundle.size()),
        catalog.config.static_collision_scene.entry_path);
    require(!catalog.scene_bytes.empty());
    return catalog;
}

std::uint32_t entity_template_id(const Catalog& catalog, const std::string& name) {
    for (const gs::EntityTemplateConfig& candidate : catalog.config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    std::fprintf(stderr, "no entity template %s\n", name.c_str());
    std::abort();
}

struct KernelHandleLayout {
    std::unique_ptr<ne::KernelEngine> engine;
};

ne::KernelEngine& engine_of(KernelHandle* handle) {
    return *reinterpret_cast<KernelHandleLayout*>(handle)->engine;
}

KernelQuat yaw_towards(const KernelVec3& from, const KernelVec3& to) {
    const float yaw = std::atan2(to.x - from.x, to.z - from.z);
    return KernelQuat{0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
}

struct SessionTraffic {
    std::array<std::uint64_t, 4> combat_count{};  // fire, hit, damage, explosion
    std::uint64_t combat_bytes = 0;
    std::uint64_t other_reliable_event_bytes = 0;
    std::uint64_t snapshot_bytes = 0;
    std::uint64_t other_bytes = 0;
    std::uint64_t combat_ticks = 0;         // ticks with at least one combat event
    std::uint32_t max_per_tick = 0;
    std::map<std::uint32_t, std::uint64_t> per_tick_histogram;
    double p1_bytes = 0.0;
    double p2_bytes = 0.0;
};

int combat_slot(KernelEventType type) {
    switch (type) {
        case KernelEventType_FireConfirmed: return 0;
        case KernelEventType_HitConfirmed: return 1;
        case KernelEventType_DamageApplied: return 2;
        case KernelEventType_Explosion: return 3;
        default: return -1;
    }
}

struct Row {
    std::size_t agents = 0;
    std::size_t sessions = 0;
    std::vector<SessionTraffic> traffic;
    std::size_t agents_alive = 0;
    std::size_t agents_locked = 0;
};

Row measure(const Catalog& catalog, std::size_t agent_count, std::size_t session_count, std::uint16_t port) {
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

    ne::KernelEngine& engine = engine_of(kernel);
    auto loopback = std::make_unique<ne::LoopbackTransport>();
    ne::LoopbackTransport* link = loopback.get();
    engine.transport_ = std::move(loopback);
    require(link->StartServer(static_cast<std::uint16_t>(port + 1u)));

    const KernelVec3 centre = catalog.config.player.has_spawn_position
        ? catalog.config.player.spawn_position
        : KernelVec3{4.0f, 2.0f, -3.0f};

    std::vector<std::uint32_t> players;
    for (std::size_t index = 0; index < session_count; ++index) {
        const float angle = static_cast<float>(index) * 1.5707964f;
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = gs::kEntityTypeActor;
        create.actor_type = gs::kActorTypePlayer;
        create.entity_template_id = catalog.config.player.actor_template_id;
        create.actor_template_id = catalog.config.player.actor_template_id;
        create.position = KernelVec3{
            centre.x + (index == 0 ? 0.0f : 2.0f * std::cos(angle)),
            centre.y,
            centre.z + (index == 0 ? 0.0f : 2.0f * std::sin(angle))};
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
        require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, create.actor_template_id));
        players.push_back(net_id);
        engine.peer_sessions_.push_back(ne::KernelEngine::PeerSession{
            static_cast<ne::PeerId>(index + 1u), net_id, 0, true, {}});
    }

    // An even mix of the four gingerbread units on rings 4-11 m out -- the
    // camp's ground ends around 13 m from the spawn -- each set on a player the
    // way an assault wave is (kLockTarget), so the whole crowd fights.
    std::vector<std::uint32_t> agent_ids;
    const std::array<std::uint32_t, 4> unit_templates{
        entity_template_id(catalog, "gingerbread"),
        entity_template_id(catalog, "gingerbread_warrior"),
        entity_template_id(catalog, "gingerbread_mage"),
        entity_template_id(catalog, "gingerbread_archer")};
    for (std::size_t index = 0; index < agent_count; ++index) {
        const float t = static_cast<float>(index) / static_cast<float>(std::max<std::size_t>(agent_count, 1));
        const float radius = 4.0f + 7.0f * t;
        const float angle = static_cast<float>(index) * 2.3999632f;
        const KernelVec3 at{centre.x + radius * std::cos(angle), centre.y + 0.5f,
                            centre.z + radius * std::sin(angle)};
        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_template_id = unit_templates[index % unit_templates.size()];
        create.position = at;
        create.rotation = yaw_towards(at, centre);
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
        agent_ids.push_back(net_id);
    }

    gs::AgentRuntimeManager manager(kernel, catalog.config);
    manager.tick(kTickSeconds);
    Kernel_Update(kernel, kTickSeconds);
    std::size_t locked = 0;
    for (std::size_t index = 0; index < agent_ids.size(); ++index) {
        gs::AgentControllerSpec spec;
        spec.role = gs::AgentControllerRole::kLockTarget;
        spec.target_net_id = players[index % players.size()];
        if (manager.set_behavior(agent_ids[index], spec) == gs::BehaviorSwitchResult::kAccepted) ++locked;
    }
    std::vector<KernelEvent> polled(8192);

    Row row;
    row.agents = agent_count;
    row.sessions = session_count;
    row.traffic.resize(session_count);
    row.agents_locked = locked;
    std::vector<std::uint32_t> this_tick(session_count, 0u);

    const auto heal = [&]() {
        for (const std::uint32_t player : players) {
            KernelServerEntityState state{};
            state.struct_size = sizeof(state);
            if (Kernel_ServerGetEntityState(kernel, player, &state) && state.max_hp > 0u) {
                Kernel_ServerSetEntityHealth(kernel, player, state.max_hp);
            }
        }
    };

    const auto drain = [&](bool count) {
        std::fill(this_tick.begin(), this_tick.end(), 0u);
        ne::TransportEvent event;
        while (link->PollClientEvent(event)) {
            if (!count || event.peer == 0u || event.peer > session_count) continue;
            SessionTraffic& traffic = row.traffic[event.peer - 1u];
            const std::uint64_t size = event.payload.size();
            if (event.channel == ne::ChannelId::kReliableEvent) {
                KernelEvent decoded{};
                if (ne::decode_reliable_event_packet(event.payload.data(), event.payload.size(), &decoded)) {
                    const int slot = combat_slot(decoded.type);
                    if (slot >= 0) {
                        ++traffic.combat_count[static_cast<std::size_t>(slot)];
                        traffic.combat_bytes += size;
                        ++this_tick[event.peer - 1u];
                        continue;
                    }
                }
                traffic.other_reliable_event_bytes += size;
            } else if (event.channel == ne::ChannelId::kSnapshot) {
                traffic.snapshot_bytes += size;
            } else {
                traffic.other_bytes += size;
            }
        }
        if (!count) return;
        for (std::size_t index = 0; index < session_count; ++index) {
            const std::uint32_t n = this_tick[index];
            SessionTraffic& traffic = row.traffic[index];
            ++traffic.per_tick_histogram[n];
            if (n == 0u) continue;
            ++traffic.combat_ticks;
            traffic.max_per_tick = std::max(traffic.max_per_tick, n);
            traffic.p1_bytes += kBatchOverhead + kEventRecord * n;
            traffic.p2_bytes += kBatchOverhead + kCompactRecord * n;
        }
    };

    for (std::uint32_t tick = 0; tick < kWarmupTicks + kSampleTicks; ++tick) {
        heal();
        manager.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        (void)Kernel_PollEvents(kernel, polled.data(), static_cast<std::uint32_t>(polled.size()));
        drain(tick >= kWarmupTicks);
        if (std::getenv("BENCH_DEBUG") != nullptr && tick % 30u == 0u) {
            std::vector<KernelServerEntityState> probe(4096);
            for (KernelServerEntityState& state : probe) probe[0].struct_size = state.struct_size = sizeof(state);
            const std::uint32_t found = Kernel_ServerQueryEntities(
                kernel, gs::kEntityTypeActor, probe.data(), static_cast<std::uint32_t>(probe.size()));
            std::size_t agents_seen = 0;
            float min_y = 1e9f, max_y = -1e9f, max_r = 0.0f;
            for (std::uint32_t index = 0; index < found; ++index) {
                if (probe[index].actor_type != gs::kActorTypeAgent) continue;
                ++agents_seen;
                min_y = std::min(min_y, probe[index].position.y);
                max_y = std::max(max_y, probe[index].position.y);
                max_r = std::max(max_r, std::hypot(probe[index].position.x - centre.x, probe[index].position.z - centre.z));
            }
            std::printf("  dbg tick %u agents %zu y %.1f..%.1f r<=%.1f\n", tick, agents_seen, min_y, max_y, max_r);
        }
    }

    std::vector<KernelServerEntityState> states(4096);
    for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
    const std::uint32_t live = Kernel_ServerQueryEntities(
        kernel, gs::kEntityTypeActor, states.data(), static_cast<std::uint32_t>(states.size()));
    for (std::uint32_t index = 0; index < live; ++index) {
        if (states[index].actor_type == gs::kActorTypeAgent && states[index].hp > 0u) ++row.agents_alive;
    }

    Kernel_Destroy(kernel);
    return row;
}

void print_row(const Row& row) {
    // Session 1 is the player every unit faces; with four sessions the others
    // stand 2 m from it and see the same fight.
    for (std::size_t index = 0; index < row.traffic.size(); ++index) {
        if (row.sessions > 1 && index > 0 && index < row.traffic.size() - 1) continue;
        const SessionTraffic& t = row.traffic[index];
        const double events = static_cast<double>(
            t.combat_count[0] + t.combat_count[1] + t.combat_count[2] + t.combat_count[3]);
        const double combat = static_cast<double>(t.combat_bytes);
        const double snapshot = static_cast<double>(t.snapshot_bytes);
        const double total = combat + snapshot + static_cast<double>(t.other_reliable_event_bytes) +
            static_cast<double>(t.other_bytes);
        std::printf(
            "%6zu %4zu %4zu %7.1f %6.1f %6.1f %6.1f %5.1f %9.0f %9.0f %6.1f%% %6.1f %4u %8.0f %8.0f\n",
            row.agents, row.sessions, index + 1u,
            events / kSampleSeconds,
            static_cast<double>(t.combat_count[0]) / kSampleSeconds,
            static_cast<double>(t.combat_count[1]) / kSampleSeconds,
            static_cast<double>(t.combat_count[2]) / kSampleSeconds,
            static_cast<double>(t.combat_count[3]) / kSampleSeconds,
            combat / kSampleSeconds,
            snapshot / kSampleSeconds,
            total > 0.0 ? combat / total * 100.0 : 0.0,
            t.combat_ticks > 0 ? events / static_cast<double>(t.combat_ticks) : 0.0,
            t.max_per_tick,
            t.p1_bytes / kSampleSeconds,
            t.p2_bytes / kSampleSeconds);
    }
}

void print_histogram(const Row& row) {
    const SessionTraffic& t = row.traffic[0];
    std::printf("  agents %zu sessions %zu, session 1 combat events per tick:", row.agents, row.sessions);
    for (const auto& [n, ticks] : t.per_tick_histogram) {
        std::printf(" %u:%llu", n, static_cast<unsigned long long>(ticks));
    }
    std::printf("  (locked on a player %zu, alive at end %zu)\n", row.agents_locked, row.agents_alive);
}

}  // namespace

int main() {
    const Catalog catalog = load_catalog();
    std::printf(
        "COMBAT EVENT TRAFFIC per session, %u ticks sampled after %u warm-up, %u Hz; bytes are kernel packet bytes\n",
        kSampleTicks, kWarmupTicks, kServerTickRate);
    std::printf(
        "%6s %4s %4s %7s %6s %6s %6s %5s %9s %9s %7s %6s %4s %8s %8s\n",
        "agents", "sess", "peer", "ev/s", "fire", "hit", "dmg", "expl", "combatB/s", "snapB/s",
        "combat%", "ev/tk", "max", "P1 B/s", "P2 B/s");
    std::vector<Row> rows;
    std::uint16_t port = 31400;
    for (const std::size_t sessions : {1u, 4u}) {
        for (const std::size_t agents : {8u, 24u, 48u}) {
            rows.push_back(measure(catalog, agents, sessions, port));
            port = static_cast<std::uint16_t>(port + 2u);
            print_row(rows.back());
            std::fflush(stdout);
        }
    }
    std::printf("\n");
    for (const Row& row : rows) print_histogram(row);
    return 0;
}
