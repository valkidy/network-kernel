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
// also compacting each record (P2) saves. The AI rows have the players stand
// still; the fire rows have every player fire one weapon at the nearest unit,
// the crowd healed too so the target never runs out.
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

constexpr std::uint8_t kNoWeapon = 255;

// A player weapon the players fire at the crowd: held down (hold) or pressed
// and released every other tick (press).
struct PlayerFire {
    const char* name = "-";
    std::uint8_t weapon = kNoWeapon;
    bool press = false;
};

struct Row {
    const char* weapon = "-";
    std::size_t agents = 0;
    std::size_t sessions = 0;
    std::vector<SessionTraffic> traffic;
    std::size_t agents_alive = 0;
    std::size_t agents_locked = 0;
};

Row measure(
    const Catalog& catalog,
    std::size_t agent_count,
    std::size_t session_count,
    const PlayerFire& fire,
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
        create.owner_peer = static_cast<std::uint32_t>(index + 1u);
        std::uint32_t net_id = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &net_id));
        require(Kernel_ServerSetEntityActorTemplate(kernel, net_id, create.actor_template_id));
        if (fire.weapon != kNoWeapon) {
            require(catalog.config.weapons.configured[fire.weapon]);
            KernelWeaponMechanicsDefinition mechanics = catalog.config.weapons.definitions[fire.weapon];
            KernelCombatStateDefinition combat = gs::make_player_combat_state(catalog.config);
            combat.weapon_slot_count = 1;
            combat.active_weapon_slot = 0;
            combat.weapon_ids[0] = fire.weapon;
            combat.ammo[0] = mechanics.magazine_size;
            combat.reserve_magazines[0] = 65535;
            require(Kernel_ServerSetEntityWeaponMechanics(kernel, net_id, &mechanics));
            require(Kernel_ServerSetEntityCombatState(kernel, net_id, &combat));
        }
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
    row.weapon = fire.name;
    row.agents = agent_count;
    row.sessions = session_count;
    row.traffic.resize(session_count);
    row.agents_locked = locked;
    std::vector<std::uint32_t> this_tick(session_count, 0u);

    // Everyone is healed every tick: the players so the crowd keeps
    // attacking, the crowd so the players keep a target.
    const auto heal = [&]() {
        for (const std::uint32_t agent : agent_ids) {
            KernelServerEntityState state{};
            state.struct_size = sizeof(state);
            if (Kernel_ServerGetEntityState(kernel, agent, &state) && state.max_hp > 0u && state.hp > 0u) {
                Kernel_ServerSetEntityHealth(kernel, agent, state.max_hp);
            }
        }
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

    // Each player aims at the nearest crowd member, chest to chest.
    std::vector<KernelServerEntityState> scan(4096);
    for (KernelServerEntityState& state : scan) state.struct_size = sizeof(state);
    std::uint32_t next_seq = 1;
    std::uint64_t debug_player_fires = 0, debug_player_hits = 0, debug_all_fires = 0;
    std::uint32_t next_instance = 1;
    std::vector<std::uint32_t> instance(players.size(), 0u);
    std::vector<std::uint32_t> started(players.size(), 0u);
    const auto fire_inputs = [&](std::uint32_t tick) {
        if (fire.weapon == kNoWeapon) return;
        const std::uint32_t found = Kernel_ServerQueryEntities(
            kernel, gs::kEntityTypeActor, scan.data(), static_cast<std::uint32_t>(scan.size()));
        for (std::size_t index = 0; index < players.size(); ++index) {
            KernelServerEntityState self{};
            self.struct_size = sizeof(self);
            self.action.struct_size = sizeof(self.action);
            if (!Kernel_ServerGetEntityState(kernel, players[index], &self)) continue;
            float best = 1e9f;
            KernelVec3 aim{0.0f, 0.0f, 1.0f};
            for (std::uint32_t at = 0; at < found; ++at) {
                if (scan[at].actor_type != gs::kActorTypeAgent || scan[at].hp == 0u) continue;
                const float dx = scan[at].position.x - self.position.x;
                const float dy = scan[at].position.y - self.position.y;
                const float dz = scan[at].position.z - self.position.z;
                const float d = dx * dx + dy * dy + dz * dz;
                if (d < best && d > 0.01f) {
                    best = d;
                    const float length = std::sqrt(d);
                    aim = KernelVec3{dx / length, dy / length, dz / length};
                }
            }
            KernelPlayerInput input{};
            input.input_seq = next_seq++;
            input.aim_dir = aim;
            input.selected_weapon = fire.weapon;
            const bool down = !fire.press || (tick % 2u) == 0u;
            const bool idle = self.action.action_template_id == 0u && tick >= started[index] + 2u;
            if (self.ammo[self.active_weapon_slot] == 0u) {
                // Out: reload as a player does (the reserve never runs out).
                if (idle) {
                    started[index] = tick;
                    instance[index] = next_instance++;
                    input.action_intent = KernelActionIntent{
                        instance[index], KernelActionBinding_Reload, 0u, 0u};
                    input.action_input = KernelActionInput{instance[index], 1u, 0u, 0u};
                }
            } else if (down) {
                // A hold ends on its own (a hold limit, a reload): press
                // again once the action is gone.
                if (instance[index] == 0u || fire.press || idle) {
                    started[index] = tick;
                    instance[index] = next_instance++;
                    input.action_intent = KernelActionIntent{
                        instance[index], KernelActionBinding_PrimaryFire, 0u, 0u};
                }
                input.action_input = KernelActionInput{instance[index], 1u, 0u, 0u};
            } else if (instance[index] != 0u) {
                input.action_input = KernelActionInput{instance[index], 0u, 0u, 0u};
            }
            const bool accepted = Kernel_ServerSubmitEntityInput(kernel, players[index], &input);
            if (std::getenv("BENCH_DEBUG") != nullptr && index == 0 && tick % 30u == 0u) {
                std::printf("  fire dbg tick %u accepted %d aim %.2f %.2f %.2f dist %.1f slots %u weapon %u ammo %u action tpl %u phase %u\n",
                    tick, accepted ? 1 : 0, aim.x, aim.y, aim.z, std::sqrt(best), self.weapon_slot_count,
                    self.weapon_ids[self.active_weapon_slot], self.ammo[self.active_weapon_slot],
                    self.action.action_template_id, static_cast<unsigned>(self.action.phase));
            }
        }
    };

    for (std::uint32_t tick = 0; tick < kWarmupTicks + kSampleTicks; ++tick) {
        heal();
        fire_inputs(tick);
        manager.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t polled_count =
            Kernel_PollEvents(kernel, polled.data(), static_cast<std::uint32_t>(polled.size()));
        for (std::uint32_t at = 0; at < polled_count; ++at) {
            const bool by_player = std::find(players.begin(), players.end(), polled[at].net_id) != players.end();
            if (polled[at].type == KernelEventType_FireConfirmed && by_player) ++debug_player_fires;
            if (polled[at].type == KernelEventType_HitConfirmed && polled[at].peer_id != 0u) ++debug_player_hits;
            if (polled[at].type == KernelEventType_FireConfirmed) ++debug_all_fires;
        }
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

    if (std::getenv("BENCH_DEBUG") != nullptr) {
        std::printf("  server events: fires %llu, by players %llu, hits with a peer %llu\n",
            static_cast<unsigned long long>(debug_all_fires), static_cast<unsigned long long>(debug_player_fires),
            static_cast<unsigned long long>(debug_player_hits));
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
            "%-15s %6zu %4zu %4zu %7.1f %6.1f %6.1f %6.1f %5.1f %9.0f %9.0f %6.1f%% %6.1f %4u %8.0f %8.0f\n",
            row.weapon, row.agents, row.sessions, index + 1u,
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
    std::printf("  %s agents %zu sessions %zu, session 1 combat events per tick:", row.weapon, row.agents, row.sessions);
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
        "%-15s %6s %4s %4s %7s %6s %6s %6s %5s %9s %9s %7s %6s %4s %8s %8s\n",
        "player weapon", "agents", "sess", "peer", "ev/s", "fire", "hit", "dmg", "expl", "combatB/s", "snapB/s",
        "combat%", "ev/tk", "max", "P1 B/s", "P2 B/s");
    std::vector<Row> rows;
    std::uint16_t port = 31400;
    const auto run = [&](std::size_t agents, std::size_t sessions, const PlayerFire& fire) {
        rows.push_back(measure(catalog, agents, sessions, fire, port));
        port = static_cast<std::uint16_t>(port + 2u);
        print_row(rows.back());
        std::fflush(stdout);
    };
    const char* only = std::getenv("BENCH_ONLY");  // "ai" or "fire"
    if (only == nullptr || std::string(only) == "ai") {
        for (const std::size_t sessions : {1u, 4u}) {
            for (const std::size_t agents : {8u, 24u, 48u}) run(agents, sessions, PlayerFire{});
        }
    }
    // Four players firing one weapon at a 24-unit crowd: ice_lance is the
    // plan's rifle (rifle_fire), shotgunning sends pellets, chain_lightning
    // and magic_missile are the lock-on pair §1 compared.
    if (only == nullptr || std::string(only) == "fire") {
        for (const PlayerFire& fire : {PlayerFire{"ice_lance", 0, false}, PlayerFire{"shotgunning", 1, true},
                                       PlayerFire{"chain_lightning", 18, false},
                                       PlayerFire{"magic_missile", 19, false}}) {
            run(24, 4, fire);
        }
        run(24, 1, PlayerFire{"ice_lance", 0, false});
    }
    std::printf("\n");
    for (const Row& row : rows) print_histogram(row);
    return 0;
}
