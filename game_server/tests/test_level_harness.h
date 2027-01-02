// The test level (scene 18) on a dedicated server with real clients: what
// test_level_test and snowguy_throws_test share.

#ifndef GAME_SERVER_TESTS_TEST_LEVEL_HARNESS_H_
#define GAME_SERVER_TESTS_TEST_LEVEL_HARNESS_H_

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "engine/src/kernel/public/kernel_api.h"
#include "game_server/public/game_server_api.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "game_server/tests/scene_state_wire.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

// The real camp, whose level list has to have the test level on it.
constexpr const char* kEntry = "gameplay_catalog.scene_0.yaml";
constexpr std::uint16_t kTestLevel = 18u;
constexpr float kDt = 1.0f / 30.0f;

std::vector<std::uint8_t> read_bundle() {
    std::ifstream in("game_server/gameplay_catalog_bundle/bundle.zip", std::ios::binary);
    require(in.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Snapshots a second, server and clients; the game runs at 15.
std::uint32_t g_snapshot_rate = 30;

KernelConfig config_for(KernelMode mode) {
    KernelConfig config{};
    config.mode = mode;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = g_snapshot_rate;
    config.max_events = 1024;
    config.max_render_states = 2048;
    return config;
}

struct SceneState {
    bool received = false;
    std::uint8_t flow = 0;
    std::uint8_t outcome = 0;
    bool gate_open = false;
    KernelVec3 gate{};
    scene_state_wire::Gate level_gate;
    scene_state_wire::Gate return_gate;
    // slot -> (generation, template name)
    std::map<std::uint32_t, std::pair<std::uint32_t, std::string>> slots;
};

SceneState decode_state(const KernelGameMessage& m) {
    SceneState s;
    const std::uint8_t* p = m.payload;
    const auto u32 = [](const std::uint8_t* q) {
        return static_cast<std::uint32_t>(q[0]) | (static_cast<std::uint32_t>(q[1]) << 8) |
            (static_cast<std::uint32_t>(q[2]) << 16) | (static_cast<std::uint32_t>(q[3]) << 24);
    };
    const auto f32 = [&](const std::uint8_t* q) {
        const std::uint32_t bits = u32(q);
        float v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    };
    scene_state_wire::Header h;
    require(scene_state_wire::read_header(p, m.payload_size, &h));
    (void)f32;
    s.received = true;
    s.flow = h.flow;
    s.outcome = h.outcome;
    s.level_gate = h.level_gate;
    s.return_gate = h.return_gate;
    // Where to stand to go through whichever gate is open.
    const scene_state_wire::Gate* open = scene_state_wire::open_gate(h);
    s.gate_open = open != nullptr;
    if (open != nullptr) s.gate = scene_state_wire::step_in(*open);
    std::uint32_t at = scene_state_wire::kSlotsAt;
    const std::uint32_t count = h.slot_count;
    for (std::uint32_t k = 0; k < count; ++k) {
        const std::uint32_t slot = p[at];
        const std::uint32_t generation = u32(p + at + 1);
        const std::uint32_t name_length = p[at + 16];
        s.slots[slot] = {generation, std::string(reinterpret_cast<const char*>(p + at + 17), name_length)};
        at += 17 + name_length;
    }
    require(at == m.payload_size);
    return s;
}

// TERMINAL_MENU as a client puts it together.
struct Menu {
    struct Entry {
        std::uint8_t kind = 0;
        std::uint32_t template_id = 0;
        std::uint32_t units = 0;
        std::string name;
    };
    std::uint32_t terminal = 0;
    std::uint32_t live = 0;
    std::uint32_t max_live = 0;
    bool whole = false;
    std::uint32_t parts = 0;
    std::vector<std::pair<std::string, std::vector<Entry>>> categories;

    void read(const KernelGameMessage& m) {
        const std::uint8_t* p = m.payload;
        std::uint32_t at = 0;
        const auto u8 = [&] { require(at < m.payload_size); return p[at++]; };
        const auto u16 = [&] { const std::uint32_t low = u8(); return low | (static_cast<std::uint32_t>(u8()) << 8); };
        const auto u32 = [&] { const std::uint32_t low = u16(); return low | (u16() << 16); };
        const auto text = [&] { std::string s; for (std::uint32_t n = u8(); n != 0u; --n) s.push_back(static_cast<char>(u8())); return s; };
        const std::uint32_t from = u32();
        const std::uint32_t part = u8();
        const std::uint32_t count = u8();
        if (part == 0u) *this = Menu{};
        require(part == parts);  // in order
        ++parts;
        terminal = from;
        live = u16();
        max_live = u16();
        const std::uint32_t category = u8();
        categories.resize(u8());
        categories.at(category).first = text();
        std::vector<Entry>& entries = categories[category].second;
        require(u8() == entries.size());
        for (std::uint32_t n = u8(); n != 0u; --n) {
            Entry e;
            e.kind = u8();
            e.template_id = u32();
            e.units = u8();
            e.name = text();
            entries.push_back(e);
        }
        require(at == m.payload_size);
        whole = parts == count;
    }
};

struct Result {
    std::uint32_t terminal = 0;
    std::uint32_t result = 0;
    std::uint32_t category = 0;
    std::uint32_t entry = 0;
    std::uint32_t live = 0;
    std::uint32_t max_live = 0;
};

// A player's side of the protocol: what Unity's client runner will do.
struct Follower {
    const char* name = "";
    KernelHandle* kernel = nullptr;
    bool registers_collision = true;  // false on a listen host's own player
    SceneState state;
    Menu menu;
    std::vector<Result> results;
    std::map<std::uint32_t, std::uint32_t> loaded;  // slot -> generation
    const std::vector<std::uint8_t>* bundle = nullptr;

    void follow() {
        KernelGameMessage messages[8];
        std::uint32_t count = 0;
        while ((count = Kernel_PollGameMessages(kernel, messages, 8u)) != 0u) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (messages[i].message_type == GAME_SERVER_MESSAGE_SCENE_STATE) {
                    state = decode_state(messages[i]);
                } else if (messages[i].message_type == GAME_SERVER_MESSAGE_TERMINAL_MENU) {
                    menu.read(messages[i]);
                } else if (messages[i].message_type == GAME_SERVER_MESSAGE_TERMINAL_RESULT) {
                    const std::uint8_t* p = messages[i].payload;
                    require(messages[i].payload_size == 11u);
                    results.push_back(Result{scene_state_wire::u32_at(p), p[4], p[5], p[6],
                        static_cast<std::uint32_t>(p[7] | (p[8] << 8)),
                        static_cast<std::uint32_t>(p[9] | (p[10] << 8))});
                }
            }
        }
        if (!state.received) return;
        const std::uint32_t flags = registers_collision ? GAME_SERVER_SCENE_LOAD_REGISTER_COLLISION : 0u;
        for (auto it = loaded.begin(); it != loaded.end();) {
            const auto listed = state.slots.find(it->first);
            if (listed == state.slots.end() || listed->second.first != it->second) {
                require(GameServer_ClientUnloadSceneSlot(kernel, it->first, flags));
                it = loaded.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto& [slot, entry] : state.slots) {
            if (loaded.count(slot) != 0u) continue;
            require(GameServer_ClientLoadSceneSlot(kernel, bundle->data(),
                static_cast<std::uint32_t>(bundle->size()), kEntry, entry.second.c_str(), slot, flags));
            loaded[slot] = entry.first;
            std::uint8_t body[5] = {static_cast<std::uint8_t>(slot),
                static_cast<std::uint8_t>(entry.first), static_cast<std::uint8_t>(entry.first >> 8),
                static_cast<std::uint8_t>(entry.first >> 16), static_cast<std::uint8_t>(entry.first >> 24)};
            require(Kernel_SendGameMessage(kernel, GAME_SERVER_MESSAGE_SCENE_READY, body, 5u));
        }
    }
};

struct World {
    std::vector<std::uint8_t> bundle_bytes;
    gs::GameServerGameplayConfig config;
    KernelHandle* server_kernel = nullptr;
    std::unique_ptr<gs::GameServer> server;
    std::vector<KernelHandle*> clients;
    std::vector<Follower*> followers;
    std::uint32_t host_sequence = 1;
    bool listen = false;
    bool game_server_ticks = true;  // false leaves the kernel, and no AI
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();

    void frame() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (listen) {
            KernelPlayerInput input{};
            input.input_seq = host_sequence++;
            input.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
            Kernel_SubmitPlayerInput(server_kernel, 1, &input);
        }
        Kernel_Update(server_kernel, kDt);
        KernelEvent events[64];
        std::uint32_t count = 0;
        while ((count = Kernel_PollEvents(server_kernel, events, 64u)) != 0u) {
            for (std::uint32_t i = 0; i < count; ++i) server->handle_event(events[i]);
        }
        if (game_server_ticks) server->tick(kDt);
        for (KernelHandle* client : clients) {
            Kernel_Update(client, kDt);
            while (Kernel_PollEvents(client, events, 64u) != 0u) {
            }
        }
        for (Follower* follower : followers) follower->follow();
    }

    bool run_until(const std::function<bool()>& done, double seconds) {
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds) {
            frame();
            if (done()) return true;
        }
        return false;
    }

    std::vector<KernelServerEntityState> actors() const {
        std::vector<KernelServerEntityState> states(4096);
        for (auto& s : states) s.struct_size = sizeof(s);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            server_kernel, KernelEntityType_Actor, states.data(), static_cast<std::uint32_t>(states.size()));
        states.resize(count);
        return states;
    }

    std::vector<KernelServerEntityState> players() const {
        std::vector<KernelServerEntityState> out;
        for (const auto& s : actors()) {
            if (s.actor_type == KernelActorType_Player) out.push_back(s);
        }
        return out;
    }

    KernelServerEntityState state_of(std::uint32_t net_id) const {
        KernelServerEntityState s{};
        s.struct_size = sizeof(s);
        require(Kernel_ServerGetEntityState(server_kernel, net_id, &s));
        return s;
    }

    void teleport(std::uint32_t net_id, const KernelVec3& to) const {
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(server_kernel, net_id, &to, &facing));
    }
};

KernelHandle* join(World* world, std::uint16_t port, const std::vector<std::uint8_t>& bundle) {
    KernelConfig config = config_for(KernelMode_Client);
    KernelHandle* client = Kernel_Create(&config);
    require(client != nullptr);
    world->clients.push_back(client);
    KernelGameplayCatalogSyncClientConfig sync{};
    sync.struct_size = sizeof(sync);
    sync.max_bundle_size = KERNEL_GAMEPLAY_CATALOG_SYNC_MAX_BUNDLE_SIZE;
    sync.timeout_ms = 30000u;
    require(Kernel_StartClientCatalogSync(client, ("127.0.0.1:" + std::to_string(port)).c_str(), &sync));
    const auto sync_state = [&] {
        KernelGameplayCatalogSyncStatus status{};
        status.struct_size = sizeof(status);
        require(Kernel_GetGameplayCatalogSyncStatus(client, &status));
        return status.state;
    };
    require(world->run_until([&] { return sync_state() == KernelGameplayCatalogSyncState_ManifestReady; }, 15.0));
    KernelGameplayCatalogLoadResult result{};
    require(Kernel_LoadGameplayCatalogFromMemory(
        client, bundle.data(), static_cast<std::uint32_t>(bundle.size()), kEntry, &result));
    require(Kernel_ContinueClientHandshake(client));
    require(world->run_until([&] {
        KernelLocalPlayerInfo info{};
        return Kernel_GetLocalPlayerInfo(client, &info) && info.has_welcome != 0u;
    }, 15.0));
    return client;
}

std::uint32_t player_of(KernelHandle* kernel) {
    KernelLocalPlayerInfo info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &info));
    return info.player_net_id;
}

// The server, with the real camp up and its level list waiting.
void start_server(World* world, std::uint16_t port) {
    world->bundle_bytes = read_bundle();
    auto bundle = std::make_shared<const std::vector<std::uint8_t>>(world->bundle_bytes);
    const auto size = static_cast<std::uint32_t>(bundle->size());
    gs::GameServerGameplayConfig& config = world->config;
    config = gs::load_gameplay_config_from_bundle_memory(bundle->data(), size, kEntry);
    const std::vector<std::uint8_t> scene =
        gs::load_gameplay_bundle_entry_bytes(bundle->data(), size, config.static_collision_scene.entry_path);
    config.navigation_mesh.artifact =
        gs::load_gameplay_bundle_entry_bytes(bundle->data(), size, config.navigation_mesh.entry_path);
    KernelConfig server_config = config_for(KernelMode_DedicatedServer);
    world->server_kernel = Kernel_Create(&server_config);
    require(gs::load_kernel_gameplay_catalog(world->server_kernel, config));
    KernelStaticCollisionSceneConfig camp{};
    camp.struct_size = sizeof(camp);
    camp.artifact_bytes = scene.data();
    camp.artifact_size = static_cast<std::uint32_t>(scene.size());
    camp.scene_id = config.static_collision_scene.scene_id;
    camp.collider_id = config.static_collision_scene.collider_id;
    camp.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(world->server_kernel, &camp));
    KernelGameplayCatalogSyncServerConfig serve{};
    serve.struct_size = sizeof(serve);
    serve.bundle_bytes = bundle->data();
    serve.bundle_size = size;
    serve.entry_path = kEntry;
    serve.content_namespace = "test_level";
    KernelGameplayCatalogManifest manifest{};
    manifest.struct_size = sizeof(manifest);
    require(Kernel_SetGameplayCatalogSyncBundle(world->server_kernel, &serve, &manifest));
    require(Kernel_StartDedicatedServer(world->server_kernel, port));
    world->server = std::make_unique<gs::GameServer>(world->server_kernel, config);
    require(world->server->preload_directors());
    world->server->enable_scene_table(gs::SceneCatalogSource{bundle, kEntry, ""});
}

}  // namespace

#endif  // GAME_SERVER_TESTS_TEST_LEVEL_HARNESS_H_
