// The scene table through the paths real servers start on
// (docs/SCENE_TABLE_PLAYABLE_LOOP_PLAN.md L0): GameServer_CreateWith-
// GameplayCatalogFromMemory, which is how a Unity host makes its game server,
// and real clients over real connections following SCENE_STATE.
//
//   listen host: the host owns the room, a client's select and abort are
//     refused; SCENE_STATE keeps arriving with nothing changing; aborting
//     empties the level and brings a player inside back alive.
//   dedicated: the first player owns it; when they leave the next one does;
//     when everyone leaves the level ends; a gate nobody uses closes.
//   --level (GameServer::set_auto_level): the level opens by itself once
//     someone is connected, and again after it ends.

#include <algorithm>
#include <array>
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
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "engine/src/kernel/public/kernel_api.h"
#include "game_server/public/game_server_api.h"
#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "game_server/tests/mission_state_wire.h"
#include "game_server/tests/scene_state_wire.h"
#include "physics/public/physics_world.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "scene_flow_startup_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

// The initial camp lists three levels only (demo.levels); 104 is it with all.
constexpr const char* kEntry = "gameplay_catalog.scene_104.yaml";
constexpr const char* kLevel = "level_composed_mission";
constexpr float kDt = 1.0f / 30.0f;

std::vector<std::uint8_t> read_bundle() {
    std::ifstream in("game_server/gameplay_catalog_bundle/bundle.zip", std::ios::binary);
    require(in.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

KernelConfig config_for(KernelMode mode) {
    KernelConfig config{};
    config.mode = mode;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;
    config.max_events = 1024;
    config.max_render_states = 2048;
    return config;
}

std::uint32_t u32_at(const std::uint8_t* q) {
    return static_cast<std::uint32_t>(q[0]) | (static_cast<std::uint32_t>(q[1]) << 8) |
        (static_cast<std::uint32_t>(q[2]) << 16) | (static_cast<std::uint32_t>(q[3]) << 24);
}

struct SceneState {
    bool received = false;
    std::uint8_t flow = 0;
    std::uint32_t generation = 0;
    std::uint8_t outcome = 0;
    bool gate_open = false;
    KernelVec3 gate{};
    scene_state_wire::Gate level_gate;
    scene_state_wire::Gate return_gate;
    std::uint32_t owner = 0;
    std::uint32_t defeated = 0;
    std::uint32_t target = 0;
    std::map<std::uint32_t, std::pair<std::uint32_t, std::string>> slots;
    std::map<std::uint32_t, std::uint64_t> recipe_hashes;  // of the slots with a random map
};

struct Follower {
    KernelHandle* kernel = nullptr;
    bool registers_collision = true;
    const std::vector<std::uint8_t>* bundle = nullptr;
    SceneState state;
    int states_received = 0;
    std::vector<std::uint8_t> mission;  // the last MISSION_STATE
    std::vector<std::uint8_t> ui_results;          // the level list's answers
    std::vector<std::uint8_t> network_ui_results;  // the network terminal's
    std::map<std::uint32_t, std::uint32_t> loaded;
    std::map<std::uint32_t, std::uint32_t> begun;  // random maps being composed, by generation
    std::chrono::steady_clock::time_point last_pump = std::chrono::steady_clock::now();
    const char* entry = kEntry;

    void decode(const KernelGameMessage& m) {
        const std::uint8_t* p = m.payload;
        scene_state_wire::Header h;
        require(scene_state_wire::read_header(p, m.payload_size, &h));
        SceneState s;
        s.received = true;
        s.flow = h.flow;
        s.generation = h.generation;
        s.outcome = h.outcome;
        s.level_gate = h.level_gate;
        s.return_gate = h.return_gate;
        // Where to stand to go through whichever gate is open.
        const scene_state_wire::Gate* open = scene_state_wire::open_gate(h);
        s.gate_open = open != nullptr;
        if (open != nullptr) s.gate = scene_state_wire::step_in(*open);
        s.owner = h.owner;
        s.defeated = h.defeated;
        s.target = h.target;
        std::uint32_t at = scene_state_wire::kSlotsAt;
        for (std::uint32_t k = 0; k < h.slot_count; ++k) {
            const std::uint32_t name_length = p[at + 16];
            s.slots[p[at]] = {u32_at(p + at + 1), std::string(reinterpret_cast<const char*>(p + at + 17), name_length)};
            if (p[at + 7] == GAME_SERVER_SCENE_SOURCE_RECIPE) {
                s.recipe_hashes[p[at]] = u32_at(p + at + 8) | (static_cast<std::uint64_t>(u32_at(p + at + 12)) << 32);
            }
            at += 17 + name_length;
        }
        require(at == m.payload_size);
        state = s;
        ++states_received;
    }

    void follow() {
        KernelGameMessage messages[8];
        std::uint32_t count = 0;
        while ((count = Kernel_PollGameMessages(kernel, messages, 8u)) != 0u) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (messages[i].message_type == GAME_SERVER_MESSAGE_SCENE_STATE) decode(messages[i]);
                if (messages[i].message_type == GAME_SERVER_MESSAGE_SCENE_RECIPE_CHUNK) {
                    require(GameServer_ClientAcceptSceneMessage(kernel, &messages[i]));
                }
                if (messages[i].message_type == GAME_SERVER_MESSAGE_MISSION_STATE) {
                    mission.assign(messages[i].payload, messages[i].payload + messages[i].payload_size);
                }
                if (messages[i].message_type == GAME_SERVER_MESSAGE_OPEN_UI) {
                    require(messages[i].payload_size == 9u);
                    const std::uint32_t ui = u32_at(messages[i].payload);
                    require(ui == GAME_SERVER_UI_LEVEL_SELECT || ui == GAME_SERVER_UI_NETWORK_TERMINAL);
                    (ui == GAME_SERVER_UI_LEVEL_SELECT ? ui_results : network_ui_results)
                        .push_back(messages[i].payload[8]);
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
            const auto size = static_cast<std::uint32_t>(bundle->size());
            const auto recipe = state.recipe_hashes.find(slot);
            if (recipe == state.recipe_hashes.end()) {
                require(GameServer_ClientLoadSceneSlot(
                    kernel, bundle->data(), size, this->entry, entry.second.c_str(), slot, flags));
            } else {
                // A random map: its recipe from the server, then composed.
                if (begun.count(slot) == 0u || begun[slot] != entry.first) {
                    const auto now = std::chrono::steady_clock::now();
                    const float waited = std::chrono::duration<float>(now - last_pump).count();
                    last_pump = now;
                    const std::uint32_t got = GameServer_ClientPumpSceneRecipe(
                        kernel, slot, entry.first, recipe->second, std::min(waited, 1.0f));
                    if (got == GAME_SERVER_SCENE_LOAD_PENDING) continue;
                    require(got == GAME_SERVER_SCENE_LOAD_READY);
                    require(GameServer_ClientBeginLoadSceneSlot(kernel, bundle->data(), size, this->entry,
                        entry.second.c_str(), slot, entry.first, flags | GAME_SERVER_SCENE_LOAD_FROM_RECIPE));
                    begun[slot] = entry.first;
                }
                const std::uint32_t status = GameServer_ClientPollSceneSlotLoad(kernel, slot, entry.first);
                if (status == GAME_SERVER_SCENE_LOAD_PENDING) continue;
                require(status == GAME_SERVER_SCENE_LOAD_READY);
            }
            loaded[slot] = entry.first;
            const std::uint8_t body[5] = {static_cast<std::uint8_t>(slot),
                static_cast<std::uint8_t>(entry.first), static_cast<std::uint8_t>(entry.first >> 8),
                static_cast<std::uint8_t>(entry.first >> 16), static_cast<std::uint8_t>(entry.first >> 24)};
            require(Kernel_SendGameMessage(kernel, GAME_SERVER_MESSAGE_SCENE_READY, body, 5u));
        }
    }
};

struct World {
    KernelHandle* server_kernel = nullptr;
    std::function<void(const KernelEvent&)> on_event;
    std::function<void()> on_tick;
    std::function<void()> before_frame;  // what a test keeps up while it waits
    bool listen = false;
    std::uint32_t sequence = 1;
    std::vector<KernelHandle*> clients;
    std::vector<Follower*> followers;
    const std::vector<std::uint8_t>* bundle = nullptr;
    std::uint16_t port = 0;
    const char* entry = kEntry;

    void frame(bool sleep = true) {
        if (before_frame) before_frame();
        if (sleep) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (listen) {
            KernelPlayerInput input{};
            input.input_seq = sequence++;
            input.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
            Kernel_SubmitPlayerInput(server_kernel, 1, &input);
        }
        Kernel_Update(server_kernel, kDt);
        KernelEvent events[64];
        std::uint32_t count = 0;
        while ((count = Kernel_PollEvents(server_kernel, events, 64u)) != 0u) {
            for (std::uint32_t i = 0; i < count; ++i) on_event(events[i]);
        }
        on_tick();
        for (KernelHandle* client : clients) {
            Kernel_Update(client, kDt);
            while (Kernel_PollEvents(client, events, 64u) != 0u) {
            }
        }
        for (Follower* follower : followers) follower->follow();
    }

    bool until(const std::function<bool()>& done, double seconds) {
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() < seconds) {
            frame();
            if (done()) return true;
        }
        return false;
    }

    void settle(double seconds) {
        until([] { return false; }, seconds);
    }

    Follower* join() {
        KernelConfig config = config_for(KernelMode_Client);
        KernelHandle* client = Kernel_Create(&config);
        require(client != nullptr);
        clients.push_back(client);
        KernelGameplayCatalogSyncClientConfig sync{};
        sync.struct_size = sizeof(sync);
        sync.max_bundle_size = KERNEL_GAMEPLAY_CATALOG_SYNC_MAX_BUNDLE_SIZE;
        sync.timeout_ms = 3000000u;  // counted in simulated time, which runs fast here
        require(Kernel_StartClientCatalogSync(client, ("127.0.0.1:" + std::to_string(port)).c_str(), &sync));
        require(until([&] {
            KernelGameplayCatalogSyncStatus status{};
            status.struct_size = sizeof(status);
            require(Kernel_GetGameplayCatalogSyncStatus(client, &status));
            return status.state == KernelGameplayCatalogSyncState_ManifestReady;
        }, 15.0));
        KernelGameplayCatalogLoadResult result{};
        require(Kernel_LoadGameplayCatalogFromMemory(
            client, bundle->data(), static_cast<std::uint32_t>(bundle->size()), entry, &result));
        require(Kernel_ContinueClientHandshake(client));
        auto* follower = new Follower{client, true, bundle};
        followers.push_back(follower);
        require(until([&] { return follower->state.received; }, 15.0));
        return follower;
    }

    void leave(Follower* follower) {
        followers.erase(std::find(followers.begin(), followers.end(), follower));
        clients.erase(std::find(clients.begin(), clients.end(), follower->kernel));
        GameServer_ReleaseTerrain(follower->kernel);
        Kernel_Destroy(follower->kernel);
        delete follower;
    }

    KernelServerEntityState state_of(std::uint32_t net_id) const {
        KernelServerEntityState s{};
        s.struct_size = sizeof(s);
        require(Kernel_ServerGetEntityState(server_kernel, net_id, &s));
        return s;
    }
};

std::uint32_t player_of(KernelHandle* kernel) {
    KernelLocalPlayerInfo info{};
    require(Kernel_GetLocalPlayerInfo(kernel, &info));
    return info.player_net_id;
}

void select_level(KernelHandle* from, std::uint16_t index) {
    const std::uint8_t pick[2] = {static_cast<std::uint8_t>(index), static_cast<std::uint8_t>(index >> 8)};
    require(Kernel_SendGameMessage(from, GAME_SERVER_MESSAGE_SCENE_SELECT, pick, 2u));
}

void abort_level(KernelHandle* from) {
    require(Kernel_SendGameMessage(from, GAME_SERVER_MESSAGE_SCENE_ABORT, nullptr, 0u));
}

void activate(KernelHandle* from, std::uint32_t peer, std::uint32_t player, std::uint32_t prop, std::uint64_t id) {
    KernelGameplayRequest request{};
    request.struct_size = sizeof(request);
    request.requester_peer = peer;
    request.request_id = id;
    request.instigator_net_id = player;
    request.domain_action = KernelDomainAction_Activate;
    request.target_net_id = prop;
    request.requested_quantity = 1;
    require(Kernel_SubmitGameplayRequest(from, &request));
}

// A server the way GameServer_CreateWithGameplayCatalogFromMemory makes one.
struct CApiServer {
    KernelHandle* kernel = nullptr;
    GameServerHandle* game = nullptr;
};

CApiServer start_c_api(
    World* world, bool listen, std::uint16_t port, const std::vector<std::uint8_t>& bundle, const char* entry = kEntry) {
    CApiServer server;
    KernelConfig config = config_for(listen ? KernelMode_ListenServer : KernelMode_DedicatedServer);
    server.kernel = Kernel_Create(&config);
    require(server.kernel != nullptr);
    KernelGameplayCatalogLoadResult result{};
    server.game = GameServer_CreateWithGameplayCatalogFromMemory(
        server.kernel, bundle.data(), static_cast<std::uint32_t>(bundle.size()), entry, &result);
    if (server.game == nullptr) std::fprintf(stderr, "load: %s\n", result.diagnostic);
    require(server.game != nullptr);
    KernelGameplayCatalogSyncServerConfig serve{};
    serve.struct_size = sizeof(serve);
    serve.bundle_bytes = bundle.data();
    serve.bundle_size = static_cast<std::uint32_t>(bundle.size());
    serve.entry_path = entry;
    serve.content_namespace = "scene_flow_startup_test";
    KernelGameplayCatalogManifest manifest{};
    manifest.struct_size = sizeof(manifest);
    require(Kernel_SetGameplayCatalogSyncBundle(server.kernel, &serve, &manifest));
    world->entry = entry;
    require(listen ? Kernel_StartListenServer(server.kernel, port) : Kernel_StartDedicatedServer(server.kernel, port));
    world->server_kernel = server.kernel;
    world->listen = listen;
    world->port = port;
    world->bundle = &bundle;
    GameServerHandle* game = server.game;
    world->on_event = [game](const KernelEvent& event) { GameServer_HandleEvent(game, &event); };
    world->on_tick = [game] { GameServer_Tick(game, kDt); };
    return server;
}

void stop(World* world, CApiServer server) {
    while (!world->followers.empty()) {
        Follower* f = world->followers.back();
        if (f->kernel == server.kernel) {
            world->followers.pop_back();
            continue;
        }
        world->leave(f);
    }
    GameServer_Destroy(server.game);
    GameServer_ReleaseTerrain(server.kernel);
    Kernel_Destroy(server.kernel);
}

std::uint16_t level_index(const std::vector<std::uint8_t>& bundle) {
    const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_bundle_memory(
        bundle.data(), static_cast<std::uint32_t>(bundle.size()), kEntry);
    const auto found = std::find_if(config.scene_templates.begin(), config.scene_templates.end(),
        [](const gs::SceneTemplateRef& r) { return r.name == kLevel; });
    require(found != config.scene_templates.end());
    return found->id;
}

void listen_host(const std::vector<std::uint8_t>& bundle, std::uint16_t index) {
    World world;
    const CApiServer server = start_c_api(&world, true, 8232, bundle);
    Follower host{server.kernel, false, &bundle};
    world.followers.push_back(&host);
    Follower* a = world.join();
    const std::uint32_t host_player = player_of(server.kernel);
    const std::uint32_t a_player = player_of(a->kernel);
    require(world.until([&] { return host.state.received && a->state.owner == host_player; }, 5.0));
    require(a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP);

    // A client can list the levels from its own synced catalog.
    require(GameServer_GetSceneTemplateCount(a->kernel) == 13u);  // levels 1-3, 8-14, 16, 17 and 107
    GameServerSceneTemplateInfo info{};
    info.struct_size = sizeof(info);
    require(GameServer_GetSceneTemplate(a->kernel, 1u, &info));
    require(info.template_id == index && std::string(info.name) == kLevel);
    require(std::string(info.display_name) == "Mission test");
    require(!GameServer_GetSceneTemplate(a->kernel, 13u, &info));

    // The camp (0) and the test maps (100, and 103 the retired random level)
    // are scene templates but not levels: none is listed above, and asking
    // for one opens nothing.
    for (const std::uint16_t not_a_level : {std::uint16_t{0}, std::uint16_t{100}, std::uint16_t{103}}) {
        select_level(server.kernel, not_a_level);
        world.settle(0.5);
        require(a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP && a->state.slots.empty());
    }

    // The state is re-sent with nothing changing.
    const int before = a->states_received;
    for (int i = 0; i < 400; ++i) world.frame();
    require(a->states_received > before);

    // A client may not choose; the host may, through the real creation path.
    select_level(a->kernel, index);
    world.settle(0.3);
    require(a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP);
    select_level(server.kernel, index);
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    require(a->loaded.count(1u) == 1u && host.loaded.count(1u) == 1u);
    std::printf("listen: host opened the level through the C API server\n");

    // A client may not abort; the host may.
    abort_level(a->kernel);
    world.settle(0.3);
    require(a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN);
    abort_level(server.kernel);
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP && a->loaded.empty(); }, 10.0));
    require(a->state.outcome == GAME_SERVER_SCENE_OUTCOME_ABORTED);

    // Abort with someone inside: back at the camp, alive, and the next level opens.
    select_level(server.kernel, index);
    require(world.until([&] {
        return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN && a->state.generation == 1u;
    }, 30.0));
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(server.kernel, a_player, &a->state.gate, &facing));
    const gs::SceneBounds level = gs::scene_slot_bounds(1u);
    require(world.until([&] { return level.contains(world.state_of(a_player).position.x); }, 5.0));
    abort_level(server.kernel);
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 10.0));
    world.settle(0.3);
    const KernelServerEntityState back = world.state_of(a_player);
    require(gs::scene_slot_bounds(0u).contains(back.position.x) && back.hp != 0u);
    std::printf("listen: abort brought the player inside back alive\n");
    world.followers.erase(std::find(world.followers.begin(), world.followers.end(), &host));
    stop(&world, server);
}

void dedicated(const std::vector<std::uint8_t>& bundle, std::uint16_t index) {
    World world;
    const CApiServer server = start_c_api(&world, false, 8233, bundle);
    Follower* a = world.join();
    Follower* b = world.join();
    const std::uint32_t a_player = player_of(a->kernel);
    const std::uint32_t b_player = player_of(b->kernel);
    require(world.until([&] { return a->state.owner == a_player && b->state.owner == a_player; }, 5.0));

    select_level(b->kernel, index);
    world.settle(0.3);
    require(a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP);
    select_level(a->kernel, index);
    require(world.until([&] { return b->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    std::printf("dedicated: the first player opened the level; the second was refused\n");

    // The owner leaves mid-level: the next player owns it and can end it.
    world.leave(a);
    require(world.until([&] { return b->state.owner == b_player; }, 15.0));
    require(b->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN);
    abort_level(b->kernel);
    require(world.until([&] { return b->state.flow == GAME_SERVER_SCENE_FLOW_CAMP && b->loaded.empty(); }, 10.0));
    std::printf("dedicated: ownership passed on and the new owner ended the level\n");

    // Everyone leaves mid-level: it ends with nobody there.
    select_level(b->kernel, index);
    require(world.until([&] { return b->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    world.leave(b);
    world.settle(1.0);
    Follower* c = world.join();
    require(world.until([&] { return c->state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 5.0));
    require(c->state.slots.empty() && c->state.outcome == GAME_SERVER_SCENE_OUTCOME_ABORTED);
    require(c->state.generation == 2u);
    require(c->state.owner == player_of(c->kernel));
    std::printf("dedicated: an empty server ended the level\n");

    // A gate nobody uses closes (5 minutes of simulated time).
    select_level(c->kernel, index);
    require(world.until([&] { return c->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    for (int i = 0; i < 9200 && c->state.flow != GAME_SERVER_SCENE_FLOW_CAMP; ++i) world.frame(false);
    require(world.until([&] { return c->state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 5.0));
    require(c->state.outcome == GAME_SERVER_SCENE_OUTCOME_ABORTED);
    std::printf("dedicated: an unused gate closed by itself\n");
    stop(&world, server);
}

// A server built natively, as the app does, for what a test must read or set on
// the GameServer itself; `seed` is what a random map is made from.
std::unique_ptr<gs::GameServer> start_native(
    World* world, std::uint16_t port, const std::vector<std::uint8_t>& bundle_bytes,
    bool listen = false, std::optional<std::int32_t> seed = std::nullopt) {
    auto bundle = std::make_shared<const std::vector<std::uint8_t>>(bundle_bytes);
    const auto size = static_cast<std::uint32_t>(bundle->size());
    gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_bundle_memory(bundle->data(), size, kEntry);
    const std::vector<std::uint8_t> scene =
        gs::load_gameplay_bundle_entry_bytes(bundle->data(), size, config.static_collision_scene.entry_path);
    config.navigation_mesh.artifact =
        gs::load_gameplay_bundle_entry_bytes(bundle->data(), size, config.navigation_mesh.entry_path);
    KernelConfig kernel_config = config_for(listen ? KernelMode_ListenServer : KernelMode_DedicatedServer);
    world->server_kernel = Kernel_Create(&kernel_config);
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
    serve.content_namespace = "scene_flow_startup_test";
    KernelGameplayCatalogManifest manifest{};
    manifest.struct_size = sizeof(manifest);
    require(Kernel_SetGameplayCatalogSyncBundle(world->server_kernel, &serve, &manifest));
    world->port = port;
    world->bundle = &bundle_bytes;
    world->listen = listen;
    require(listen ? Kernel_StartListenServer(world->server_kernel, world->port)
                   : Kernel_StartDedicatedServer(world->server_kernel, world->port));
    auto server = std::make_unique<gs::GameServer>(world->server_kernel, config);
    require(server->preload_directors());
    server->enable_scene_table(gs::SceneCatalogSource{bundle, kEntry, "", seed});
    gs::GameServer* raw = server.get();
    world->on_event = [raw](const KernelEvent& event) { raw->handle_event(event); };
    world->on_tick = [raw] { raw->tick(kDt); };
    return server;
}

void auto_level(const std::vector<std::uint8_t>& bundle_bytes) {
    World world;
    std::unique_ptr<gs::GameServer> server = start_native(&world, 8234, bundle_bytes);
    server->set_auto_level(kLevel);
    world.settle(0.3);
    require(server->scene_flow() == GAME_SERVER_SCENE_FLOW_CAMP);  // nobody here yet
    Follower* a = world.join();
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    abort_level(a->kernel);
    require(world.until([&] {
        return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN && a->state.generation == 1u;
    }, 30.0));
    std::printf("--level: opened with the first player, and again after it ended\n");
    world.leave(a);
    server.reset();
    Kernel_Destroy(world.server_kernel);
}

// Enemy actors now in the level.
std::vector<std::uint32_t> enemies_in(World& world, const gs::SceneBounds& bounds) {
    std::vector<KernelServerEntityState> states(4096);
    for (auto& s : states) s.struct_size = sizeof(s);
    const std::uint32_t n = Kernel_ServerQueryEntities(
        world.server_kernel, KernelEntityType_Actor, states.data(), static_cast<std::uint32_t>(states.size()));
    std::vector<std::uint32_t> out;
    for (std::uint32_t k = 0; k < n; ++k) {
        if (states[k].actor_type == KernelActorType_Agent && states[k].hp != 0u && bounds.contains(states[k].position.x)) {
            out.push_back(states[k].net_id);
        }
    }
    return out;
}

void objective_and_revives(const std::vector<std::uint8_t>& bundle_bytes) {
    World world;
    std::unique_ptr<gs::GameServer> server = start_native(&world, 8236, bundle_bytes);
    const gs::SceneBounds level = gs::scene_slot_bounds(1u);
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const auto walk_in = [&](Follower* who) {
        const std::uint32_t player = player_of(who->kernel);
        require(world.until([&] { return who->loaded.count(1u) == 1u; }, 15.0));
        world.settle(0.3);  // its SCENE_READY reaches the server
        require(Kernel_ServerSetEntityTransform(world.server_kernel, player, &who->state.gate, &facing));
        require(world.until([&] { return level.contains(world.state_of(player).position.x); }, 5.0));
    };

    Follower* a = world.join();
    Follower* b = world.join();
    require(server->request_level("level_composed_patrol"));
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    require(world.until([&] { return b->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 5.0));
    require(a->state.target == 20u && a->state.defeated == 0u);
    walk_in(a);
    walk_in(b);
    require(server->remaining_revives() == 10);  // 2 players x 5

    // Late joiners add 5 each, up to 20 granted in all.
    Follower* c = world.join();
    require(world.until([&] { return server->remaining_revives() == 15; }, 2.0));
    Follower* d = world.join();
    require(world.until([&] { return server->remaining_revives() == 20; }, 2.0));
    Follower* e = world.join();
    world.settle(0.5);
    require(server->remaining_revives() == 20);
    std::printf("revives: 2 players 10, late joiners 15 then 20, a fifth joiner still 20\n");

    // The cap is on what was granted: spending some and re-joining adds nothing.
    const std::uint32_t a_player = player_of(a->kernel);
    const KernelVec3 at = world.state_of(a_player).position;
    const KernelVec3 below{at.x, -30.0f, at.z};
    require(Kernel_ServerSetEntityTransform(world.server_kernel, a_player, &below, &facing));
    require(world.until([&] { return server->remaining_revives() == 19; }, 5.0));
    world.leave(e);
    world.settle(0.5);
    e = world.join();
    world.settle(0.5);
    require(server->remaining_revives() == 19);
    std::printf("revives: spent one, left and re-joined, still 19\n");

    // Retired enemies do not count; deaths do.
    require(world.until([&] { return !enemies_in(world, level).empty(); }, 15.0));
    const std::vector<std::uint32_t> first = enemies_in(world, level);
    require(Kernel_ServerDestroyEntity(world.server_kernel, first[0], KernelDespawnReason_Retired));
    world.settle(0.3);
    require(server->level_defeated() == 0u);
    require(world.until([&] {
        for (const std::uint32_t net : enemies_in(world, level)) {
            const KernelServerEntityState s = world.state_of(net);
            if (s.position.y < -5.0f) continue;
            const KernelVec3 under{s.position.x, -30.0f, s.position.z};
            Kernel_ServerSetEntityTransform(world.server_kernel, net, &under, &facing);
        }
        return server->scene_flow() == GAME_SERVER_SCENE_FLOW_RETURN_OPEN;
    }, 60.0));
    require(server->scene_outcome() == GAME_SERVER_SCENE_OUTCOME_COMPLETED);
    require(server->level_defeated() >= 20u);
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_RETURN_OPEN; }, 5.0));
    require(a->state.defeated >= 20u);
    std::printf("objective: %u enemies defeated, return gate open\n", a->state.defeated);
    (void)c;
    (void)d;
    while (!world.followers.empty()) world.leave(world.followers.back());
    server.reset();
    Kernel_Destroy(world.server_kernel);
}

// A level out of revives says nothing about the camp a newcomer arrives in.
void joiner_with_level_out_of_revives(const std::vector<std::uint8_t>& bundle_bytes) {
    World world;
    std::unique_ptr<gs::GameServer> server = start_native(&world, 8237, bundle_bytes);
    const gs::SceneBounds level = gs::scene_slot_bounds(1u);
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    Follower* a = world.join();
    Follower* b = world.join();
    require(server->request_level(kLevel));  // one fixed revive
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    require(world.until([&] { return b->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 5.0));
    const std::uint32_t a_player = player_of(a->kernel);
    require(Kernel_ServerSetEntityTransform(world.server_kernel, a_player, &a->state.gate, &facing));
    require(world.until([&] { return level.contains(world.state_of(a_player).position.x); }, 5.0));
    require(server->remaining_revives() == 1);
    const KernelVec3 at = world.state_of(a_player).position;
    const KernelVec3 below{at.x, -30.0f, at.z};
    require(Kernel_ServerSetEntityTransform(world.server_kernel, a_player, &below, &facing));
    require(world.until([&] { return server->remaining_revives() == 0; }, 5.0));
    Follower* c = world.join();
    world.settle(0.3);
    require(world.state_of(player_of(c->kernel)).hp != 0u);
    std::printf("revives: a newcomer arrives alive though the level is out of revives\n");
    while (!world.followers.empty()) world.leave(world.followers.back());
    server.reset();
    Kernel_Destroy(world.server_kernel);
}

// The real camp: its level terminal, activated the way a player would.
void camp_level_terminal(const std::vector<std::uint8_t>& bundle, std::uint16_t index) {
    World world;
    const CApiServer server = start_c_api(&world, true, 8244, bundle, kEntry);
    Follower host{server.kernel, false, &bundle};
    world.followers.push_back(&host);
    Follower* a = world.join();
    const std::uint32_t host_player = player_of(server.kernel);
    const std::uint32_t a_player = player_of(a->kernel);
    world.settle(0.5);

    // The terminal is there, standing on the ground; nothing hostile is.
    std::vector<KernelServerEntityState> props(512);
    for (auto& p : props) p.struct_size = sizeof(p);
    props.resize(Kernel_ServerQueryEntities(server.kernel, KernelEntityType_Prop, props.data(), 512u));
    const auto terminal = std::find_if(props.begin(), props.end(),
        [](const KernelServerEntityState& p) { return p.entity_template_id == 231u; });
    require(terminal != props.end());
    // The camp's own ground, whatever its exported name.
    const gs::GameServerGameplayConfig camp = gs::load_gameplay_config_from_bundle_memory(
        bundle.data(), static_cast<std::uint32_t>(bundle.size()), kEntry);
    const std::vector<std::uint8_t> artifact = gs::load_gameplay_bundle_entry_bytes(
        bundle.data(), static_cast<std::uint32_t>(bundle.size()), camp.static_collision_scene.entry_path);
    std::vector<float> positions;
    std::vector<std::uint32_t> indices;
    std::string error;
    require(network_example::physics::static_scene_triangles(artifact, &positions, &indices, &error));
    float ground = -1000.0f;
    const float px = terminal->position.x;
    const float pz = terminal->position.z;
    for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
        const float* a0 = &positions[indices[t] * 3u];
        const float* b0 = &positions[indices[t + 1] * 3u];
        const float* c0 = &positions[indices[t + 2] * 3u];
        const float d = (b0[2] - c0[2]) * (a0[0] - c0[0]) + (c0[0] - b0[0]) * (a0[2] - c0[2]);
        if (std::fabs(d) < 1e-6f) continue;
        const float u = ((b0[2] - c0[2]) * (px - c0[0]) + (c0[0] - b0[0]) * (pz - c0[2])) / d;
        const float v = ((c0[2] - a0[2]) * (px - c0[0]) + (a0[0] - c0[0]) * (pz - c0[2])) / d;
        if (u < 0.0f || v < 0.0f || u + v > 1.0f) continue;
        ground = std::max(ground, u * a0[1] + v * b0[1] + (1.0f - u - v) * c0[1]);
    }
    std::printf("terminal at (%.1f, %.2f, %.1f), ground %.2f\n", px, terminal->position.y, pz, ground);
    require(std::fabs(terminal->position.y - ground) < 0.3f);
    std::vector<KernelServerEntityState> actors(512);
    for (auto& p : actors) p.struct_size = sizeof(p);
    actors.resize(Kernel_ServerQueryEntities(server.kernel, KernelEntityType_Actor, actors.data(), 512u));
    for (const auto& actor : actors) require(actor.actor_type != KernelActorType_Agent);

    const std::uint32_t prop = terminal->net_id;
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    const KernelVec3 beside{px + 1.5f, terminal->position.y + 1.0f, pz};
    require(Kernel_ServerSetEntityTransform(server.kernel, a_player, &beside, &facing));
    require(Kernel_ServerSetEntityTransform(server.kernel, host_player, &beside, &facing));
    world.settle(0.5);

    // A guest asks and is told no; the host asks and may choose. Nobody went inside.
    activate(a->kernel, 0u, a_player, prop, 1u);
    require(world.until([&] { return !a->ui_results.empty(); }, 5.0));
    require(a->ui_results.back() == GAME_SERVER_OPEN_UI_NOT_OWNER);
    require(host.ui_results.empty());
    activate(server.kernel, 1u, host_player, prop, 2u);
    require(world.until([&] { return !host.ui_results.empty(); }, 5.0));
    require(host.ui_results.back() == GAME_SERVER_OPEN_UI_OK);
    world.settle(0.5);  // A shelter request lands a tick after the event.
    KernelLocalShelterState shelter{};
    shelter.struct_size = sizeof(shelter);
    require(Kernel_GetLocalShelterState(server.kernel, &shelter));
    require(shelter.shelter_net_id == 0u);

    // The network terminal beside it (docs/HOST_MODE_PLAN.md N3): on the
    // ground, open to the guest as well as the host, and not a building.
    const auto network = std::find_if(props.begin(), props.end(),
        [](const KernelServerEntityState& p) { return p.entity_template_id == 235u; });
    require(network != props.end());
    {
        float network_ground = -1000.0f;
        const float nx = network->position.x;
        const float nz = network->position.z;
        for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
            const float* a0 = &positions[indices[t] * 3u];
            const float* b0 = &positions[indices[t + 1] * 3u];
            const float* c0 = &positions[indices[t + 2] * 3u];
            const float d = (b0[2] - c0[2]) * (a0[0] - c0[0]) + (c0[0] - b0[0]) * (a0[2] - c0[2]);
            if (std::fabs(d) < 1e-6f) continue;
            const float u = ((b0[2] - c0[2]) * (nx - c0[0]) + (c0[0] - b0[0]) * (nz - c0[2])) / d;
            const float v = ((c0[2] - a0[2]) * (nx - c0[0]) + (a0[0] - c0[0]) * (nz - c0[2])) / d;
            if (u < 0.0f || v < 0.0f || u + v > 1.0f) continue;
            network_ground = std::max(network_ground, u * a0[1] + v * b0[1] + (1.0f - u - v) * c0[1]);
        }
        std::printf("network terminal at (%.1f, %.2f, %.1f), ground %.2f\n",
            nx, network->position.y, nz, network_ground);
        require(std::fabs(network->position.y - network_ground) < 0.3f);
        const KernelVec3 by_network{nx + 1.5f, network->position.y + 1.0f, nz};
        require(Kernel_ServerSetEntityTransform(server.kernel, a_player, &by_network, &facing));
        require(Kernel_ServerSetEntityTransform(server.kernel, host_player, &by_network, &facing));
        world.settle(0.5);
    }
    activate(a->kernel, 0u, a_player, network->net_id, 11u);
    require(world.until([&] { return !a->network_ui_results.empty(); }, 5.0));
    require(a->network_ui_results.back() == GAME_SERVER_OPEN_UI_OK);
    activate(server.kernel, 1u, host_player, network->net_id, 12u);
    require(world.until([&] { return !host.network_ui_results.empty(); }, 5.0));
    require(host.network_ui_results.back() == GAME_SERVER_OPEN_UI_OK);
    world.settle(0.5);  // A shelter request would land a tick after the event.
    require(Kernel_GetLocalShelterState(server.kernel, &shelter));
    require(shelter.shelter_net_id == 0u);
    require(host.ui_results.size() == 1u && a->ui_results.size() == 1u);
    std::printf("camp: the network terminal answered guest and host OK; nobody went inside\n");
    require(Kernel_ServerSetEntityTransform(server.kernel, host_player, &beside, &facing));
    world.settle(0.5);

    // Choosing from it opens the level; while it runs the list is unavailable.
    select_level(server.kernel, index);
    require(world.until([&] { return a->state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    activate(server.kernel, 1u, host_player, prop, 3u);
    require(world.until([&] { return host.ui_results.size() == 2u; }, 5.0));
    require(host.ui_results.back() == GAME_SERVER_OPEN_UI_BUSY);
    std::printf("camp: the terminal answered guest, host and busy; nobody went inside\n");
    world.followers.erase(std::find(world.followers.begin(), world.followers.end(), &host));
    stop(&world, server);
}

// A level template as the start scene (docs/START_SCENE_PLAN.md Q1): its map,
// game_rule and props run, but none of the level flow -- no objective, no
// return gate, nothing to come back to.
void level_as_start_scene(const std::vector<std::uint8_t>& bundle) {
    World world;
    const CApiServer server = start_c_api(&world, true, 8250, bundle, "gameplay_catalog.scene_3.yaml");
    Follower host{server.kernel, false, &bundle};
    world.followers.push_back(&host);
    Follower* a = world.join();
    const auto agents = [&] {
        std::vector<KernelServerEntityState> all(512);
        for (auto& one : all) one.struct_size = sizeof(one);
        all.resize(Kernel_ServerQueryEntities(server.kernel, KernelEntityType_Actor, all.data(), 512u));
        std::vector<KernelServerEntityState> out;
        for (const auto& one : all) {
            if (one.actor_type == KernelActorType_Agent && one.hp != 0u && one.position.y > -5.0f) out.push_back(one);
        }
        return out;
    };
    // Its game_rule puts enemies out, in slot 0.
    require(world.until([&] { return !agents().empty(); }, 60.0));
    for (const auto& one : agents()) require(gs::scene_slot_bounds(0u).contains(one.position.x));
    // Kill well past its objective: the flow stays in the camp state with no target and no gate.
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    int killed = 0;
    world.until([&] {
        for (const auto& one : agents()) {
            const KernelVec3 under{one.position.x, -30.0f, one.position.z};
            if (Kernel_ServerSetEntityTransform(server.kernel, one.net_id, &under, &facing)) ++killed;
        }
        return killed >= 25;
    }, 60.0);
    world.settle(1.0);
    std::printf("level as start scene: %d enemies killed, flow %u, target %u, gate %d\n",
        killed, a->state.flow, a->state.target, a->state.gate_open ? 1 : 0);
    require(killed >= 1);
    require(a->state.flow == GAME_SERVER_SCENE_FLOW_CAMP);
    require(a->state.target == 0u && !a->state.gate_open && a->state.slots.empty());
    world.followers.erase(std::find(world.followers.begin(), world.followers.end(), &host));
    stop(&world, server);
}

}  // namespace

// How boss_demo plays one of the Gingerbread King's levels.
struct BossRun {
    std::uint16_t scene = 14;
    std::uint16_t port = 0;
    // Scene 16's map, which is otherwise random.
    std::optional<std::int32_t> seed;
    bool altars = true;
    bool kill_king = true;
};

// The boss demo start to finish: Defeat the King's optional altars as the seed
// draws them (all but one unlocked: by a hold, by killing the guards or by a wait;
// what each gives one player or four, and its staff taken up), the king's altar
// and the king, and the gate home beside it once charged -- which completes the
// mission with the king dead, and fails it with him alive -- followed by
// MISSION_STATE all the way. Scene 14 from demo_camp's entry (gameplay_catalog.
// scene_15.yaml) with its loadout and level list; scene 16 on a map of its own.
void boss_demo(const std::vector<std::uint8_t>& bundle, const BossRun& run) {
    std::printf("demo: scene %u\n", run.scene);
    World world;
    const char* entry = run.seed.has_value() ? kEntry : "gameplay_catalog.scene_15.yaml";
    CApiServer server;
    std::unique_ptr<gs::GameServer> native;
    if (run.seed.has_value()) {
        native = start_native(&world, run.port, bundle, true, run.seed);
        server.kernel = world.server_kernel;
    } else {
        server = start_c_api(&world, true, run.port, bundle, entry);
    }
    Follower host{server.kernel, false, &bundle};
    host.entry = entry;
    world.followers.push_back(&host);
    require(world.until([&] { return host.state.received; }, 5.0));
    const std::uint32_t player = player_of(server.kernel);
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};

    world.settle(0.2);
    // From demo_camp: Ice Lance in hand, and with it Fire Ball, Lesser Meteor
    // Storm, Jump and Teleport: on joining, on arriving in the level and on coming home.
    const auto demo_loadout = [](const KernelServerEntityState& state) {
        const std::vector<std::uint32_t> held(state.weapon_ids, state.weapon_ids + state.weapon_slot_count);
        return held == std::vector<std::uint32_t>{0u, 25u, 32u, 30u, 31u} && state.active_weapon_slot == 0u &&
            state.ammo[2] == 1u && state.reserve_magazines[2] == 1u;
    };
    const bool from_demo_camp = !run.seed.has_value();
    if (from_demo_camp) {
        require(GameServer_GetSceneTemplateCount(server.kernel) == 1u);
        const KernelServerEntityState armed = world.state_of(player);
        for (std::uint32_t slot = 0; slot < armed.weapon_slot_count; ++slot) {
            std::printf("demo: slot %u weapon %u ammo %u reserve %u\n", slot, armed.weapon_ids[slot],
                armed.ammo[slot], armed.reserve_magazines[slot]);
            // Bottomless, but for the one that breaks.
            require(armed.reserve_magazines[slot] == (armed.weapon_ids[slot] == 32u ? 1u : 65535u));
        }
        require(demo_loadout(armed));
    }

    select_level(server.kernel, run.scene);
    require(world.until([&] { return host.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 60.0));
    require(world.until([&] { return host.loaded.count(1u) == 1u; }, 30.0));
    require(Kernel_ServerSetEntityTransform(server.kernel, player, &host.state.gate, &facing));
    const auto phase = [&] { return host.mission.empty() ? 0u : static_cast<std::uint32_t>(host.mission[1]); };
    // `left`: a hold's tenths of a second; a kill's health.
    struct Objective { std::uint8_t kind, done; std::uint32_t net_id; KernelVec3 at; std::uint32_t left; };
    const auto mission = [&] {
        mission_state_wire::Mission out;
        require(mission_state_wire::read(host.mission, &out));
        return out;
    };
    const auto objectives = [&] {
        std::vector<Objective> out;
        for (const mission_state_wire::Objective& o : mission().objectives) {
            out.push_back({o.kind, o.state, o.net_id, o.at,
                o.kind == GAME_SERVER_MISSION_OBJECTIVE_KILL ? o.hp : o.left});
        }
        return out;
    };
    require(world.until([&] { return phase() == GAME_SERVER_MISSION_PHASE_ALTARS; }, 10.0));
    if (from_demo_camp) require(demo_loadout(world.state_of(player)));
    // Every altar from the start, the king's among them (issue 19).
    using Told = mission_state_wire::Objective;
    const std::vector<Told> told_at_start = mission().objectives;
    std::size_t king_index = told_at_start.size();
    std::vector<std::size_t> altars;
    std::map<std::uint8_t, int> of_function, of_unlock;
    for (std::size_t i = 0; i < told_at_start.size(); ++i) {
        const Told& o = told_at_start[i];
        require(o.kind == GAME_SERVER_MISSION_OBJECTIVE_ALTAR && o.state == GAME_SERVER_MISSION_OBJECTIVE_OPEN);
        require(!o.marked());
        if (o.boss()) {
            require(king_index == told_at_start.size());
            king_index = i;
            require(o.function == GAME_SERVER_ALTAR_FUNCTION_NONE);
            require(o.unlock == GAME_SERVER_ALTAR_UNLOCK_HOLD && o.total == 900u);
            continue;
        }
        altars.push_back(i);
        ++of_function[o.function];
        ++of_unlock[o.unlock];
        if (o.unlock == GAME_SERVER_ALTAR_UNLOCK_HOLD) require(o.total == 450u);
        if (o.unlock == GAME_SERVER_ALTAR_UNLOCK_WAIT) require(o.total == 30u && o.left == 30u);
        // Three warriors, or four mages, one of each kind.
        if (o.unlock == GAME_SERVER_ALTAR_UNLOCK_GUARDS) require(o.total == 3u || o.total == 4u);
        require(o.guard_kind == (o.unlock != GAME_SERVER_ALTAR_UNLOCK_GUARDS ? GAME_SERVER_GUARD_KIND_NONE
                : o.total == 3u ? GAME_SERVER_GUARD_KIND_WARRIOR : GAME_SERVER_GUARD_KIND_MAGE));
        std::printf("demo: altar %zu function %u unlock %u at %.1f %.2f %.1f\n",
            i, o.function, o.unlock, o.at.x, o.at.y, o.at.z);
    }
    require(king_index < told_at_start.size());
    require(altars.size() >= 5u && altars.size() <= 7u);
    require(of_function[GAME_SERVER_ALTAR_FUNCTION_STAFF] >= 2 && of_function[GAME_SERVER_ALTAR_FUNCTION_STAFF] <= 4);
    require(of_function[GAME_SERVER_ALTAR_FUNCTION_SUPPLIES] >= 1 && of_function[GAME_SERVER_ALTAR_FUNCTION_SUPPLIES] <= 3);
    require(of_function[GAME_SERVER_ALTAR_FUNCTION_REVEAL] == 1);
    // Both seeds played show all three ways to unlock one.
    require(of_unlock[GAME_SERVER_ALTAR_UNLOCK_HOLD] >= 1 && of_unlock[GAME_SERVER_ALTAR_UNLOCK_GUARDS] >= 1 &&
            of_unlock[GAME_SERVER_ALTAR_UNLOCK_WAIT] >= 1);
    float lowest = 1000.0f;
    for (const std::size_t i : altars) lowest = std::min(lowest, told_at_start[i].at.y);
    const auto up_there = [&](const Told& o) { return o.at.y > lowest + 15.0f; };

    // Optional: one is left unlit, and nothing waits on it. The last of the
    // potions' that unlocks as another altar does.
    std::size_t left_unlit = told_at_start.size();
    for (const std::size_t i : altars)
        if (told_at_start[i].function == GAME_SERVER_ALTAR_FUNCTION_SUPPLIES && of_unlock[told_at_start[i].unlock] > 1)
            left_unlit = i;
    require(left_unlit < told_at_start.size());
    if (!run.altars) altars.clear();

    // Three friends, who come in for the last half of the altars: what one
    // gives goes by how many are in the level.
    std::vector<Follower*> friends;
    for (int k = 0; k < 3 && run.altars; ++k) friends.push_back(world.join());
    require(world.until([&] {
        return std::all_of(friends.begin(), friends.end(), [](const Follower* f) { return f->loaded.count(1u) == 1u; });
    }, 30.0));
    world.settle(0.3);  // their SCENE_READY reaches the server
    std::vector<std::uint32_t> party{player};
    // Kept alive every tick they are in the level, waits included: one who dies
    // drops the altars' staffs where they fell, as they should.
    world.before_frame = [&] {
        for (const std::uint32_t one : party) require(Kernel_ServerSetEntityHealth(server.kernel, one, 1000u));
    };
    struct Lying { KernelItemInstanceId id; std::uint32_t prop, item_template; KernelVec3 at; std::uint32_t tag, quantity; };
    // Items on the ground by an altar.
    const auto lying_by = [&](const Told& altar) {
        std::vector<Lying> out;
        for (KernelItemInstanceId id = 1; id < 5000u; ++id) {
            KernelItemInstanceView item{};
            item.struct_size = sizeof(item);
            if (!Kernel_GetItemInstance(server.kernel, id, &item) || item.prop_entity_id == 0u) continue;
            const KernelVec3 lies = world.state_of(item.prop_entity_id).position;
            if (std::hypot(lies.x - altar.at.x, lies.z - altar.at.z) > 4.0f || std::abs(lies.y - altar.at.y) > 1.5f) continue;
            out.push_back({id, item.prop_entity_id, item.item_template_id, lies, item.drop_tag, item.quantity});
        }
        return out;
    };
    struct Staff { std::uint32_t item, weapon; std::array<std::uint32_t, 2> for_one_and_four; bool guaranteed; };
    const Staff staffs[] = {{3025u, 14u, {1u, 3u}, true}, {3039u, 26u, {1u, 3u}, true},
                            {3044u, 29u, {1u, 2u}, false}};
    std::map<std::uint32_t, std::size_t> staff_count;  // item -> which party took it
    bool revealed = false, alone_got_staff = false, four_got_staff = false;
    std::uint64_t request = 1;
    int visited = 0;
    for (const std::size_t which : altars) {
        if (which == left_unlit) continue;
        const Told altar = told_at_start[which];
        const auto now = [&] { return mission().objectives[which]; };
        require(phase() == GAME_SERVER_MISSION_PHASE_ALTARS);
        require(now().state == GAME_SERVER_MISSION_OBJECTIVE_OPEN && now().marked() == revealed);
        const KernelVec3 beside{altar.at.x + 1.2f, altar.at.y + 0.5f, altar.at.z};
        if (++visited > static_cast<int>(altars.size()) / 2 && party.size() == 1u) {
            for (Follower* f : friends) party.push_back(player_of(f->kernel));
        }
        const auto stand_by = [&] {
            for (std::size_t k = 0; k < party.size(); ++k) {
                // The others across the altar, out of the way.
                const KernelVec3 at{k == 0u ? beside.x : altar.at.x - 1.2f, beside.y,
                                    altar.at.z + (k == 0u ? 0.0f : static_cast<float>(k) - 2.0f)};
                require(Kernel_ServerSetEntityTransform(server.kernel, party[k], &at, &facing));
            }
        };
        stand_by();
        world.settle(0.3);
        const KernelVec3 stood = world.state_of(player).position;
        std::printf("demo: altar %zu at %.1f %.2f %.1f, player settled at y %.2f, %zu here\n",
            which, altar.at.x, altar.at.y, altar.at.z, stood.y, party.size());
        // On the same ground as the player: not buried, not floating.
        require(std::abs(stood.y - altar.at.y) < 0.6f);
        // Lit within 2 s. Patrols are aimed at the player, and one walking by
        // can shove them out of reach before the request lands, so, as in the
        // hold below, they are kept alive and beside it, and ask again.
        bool lit = false;
        for (int tick = 0; tick < 60 && !lit; ++tick) {
            if (tick % 15 == 0) {
                stand_by();
                activate(server.kernel, 1u, player, altar.net_id, request++);
            }
            world.frame(false);
            lit = now().state != GAME_SERVER_MISSION_OBJECTIVE_OPEN;
        }
        require(lit);
        if (altar.unlock == GAME_SERVER_ALTAR_UNLOCK_WAIT) {
            // Off to the king's altar: the three seconds go on without them.
            require(now().state == GAME_SERVER_MISSION_OBJECTIVE_WAITING && now().hp < 1000u);
            const KernelVec3 away = told_at_start[king_index].at;
            for (const std::uint32_t one : party) {
                const KernelVec3 at{away.x + 1.2f, away.y + 0.5f, away.z};
                require(Kernel_ServerSetEntityTransform(server.kernel, one, &at, &facing));
            }
            int ticks = 0;
            while (now().state != GAME_SERVER_MISSION_OBJECTIVE_DONE && ticks < 150) {
                require(now().state == GAME_SERVER_MISSION_OBJECTIVE_WAITING);
                world.frame(false);
                ++ticks;
            }
            std::printf("demo: altar %zu waited %d ticks more\n", which, ticks);
            // Told twice a second, so up to that late at either end.
            require(ticks > 60 && ticks < 125);
            stand_by();
        } else if (altar.unlock == GAME_SERVER_ALTAR_UNLOCK_GUARDS) {
            require(now().state == GAME_SERVER_MISSION_OBJECTIVE_GUARDS && now().left == altar.total && now().hp == 0u);
            std::set<std::uint32_t> kinds;
            const auto guards = [&] {
                std::vector<std::uint32_t> out;
                for (const mission_state_wire::Guard& g : mission().guards)
                    if (g.objective == which) out.push_back(g.net_id);
                return out;
            };
            // Out of the door once its 7 s warning is over, all of them.
            for (int tick = 0; tick < 450 && guards().size() < altar.total; ++tick) {
                if (tick % 15 == 0) stand_by();
                world.frame(false);
            }
            const std::vector<std::uint32_t> squad = guards();
            require(squad.size() == altar.total);
            for (std::size_t k = 0; k < squad.size(); ++k) {
                const KernelVec3 at = world.state_of(squad[k]).position;
                kinds.insert(world.state_of(squad[k]).entity_template_id);
                std::printf("demo: altar %zu guard %u is entity %u, %.1f m from it\n", which, squad[k],
                    world.state_of(squad[k]).entity_template_id, std::hypot(at.x - altar.at.x, at.z - altar.at.z));
                require(std::hypot(at.x - altar.at.x, at.z - altar.at.z) < 16.0f);
                require(now().state == GAME_SERVER_MISSION_OBJECTIVE_GUARDS && now().left == altar.total - k);
                require(Kernel_ServerSetEntityHealth(server.kernel, squad[k], 0u));
                for (int tick = 0; tick < 30 && now().left == altar.total - k; ++tick) {
                    world.frame(false);
                }
                require(now().left == altar.total - 1u - k);
            }
            // The warriors are all alike; the mages fire, ice, lightning and arcane.
            require(altar.total == 3u ? kinds.size() == 1u : kinds == std::set<std::uint32_t>({31u, 45u, 46u, 47u}));
            require(now().state == GAME_SERVER_MISSION_OBJECTIVE_DONE);
        } else {
            require(now().state == GAME_SERVER_MISSION_OBJECTIVE_HOLDING);
            require(now().left > 400u && now().left <= 450u);
            const auto is = [&](std::uint8_t state) { return [&now, state] { return now().state == state; }; };
            if (up_there(altar)) {
                // Knocked off the canopy's deck to below it: out of the circle
                // (issue 12), though within its radius.
                for (const std::uint32_t one : party) {
                    const KernelVec3 below{altar.at.x + 1.2f, altar.at.y - 6.0f, altar.at.z};
                    require(Kernel_ServerSetEntityTransform(server.kernel, one, &below, &facing));
                }
                require(world.until(is(GAME_SERVER_MISSION_OBJECTIVE_HOLD_PAUSED), 1.0));
            } else {
                // Off to the king's altar: the time stops.
                const KernelVec3 away = told_at_start[king_index].at;
                for (const std::uint32_t one : party) {
                    const KernelVec3 at{away.x + 1.2f, away.y + 0.5f, away.z};
                    require(Kernel_ServerSetEntityTransform(server.kernel, one, &at, &facing));
                }
                require(world.until(is(GAME_SERVER_MISSION_OBJECTIVE_HOLD_PAUSED), 2.0));
                const std::uint32_t left = now().left;
                world.settle(2.0);
                require(now().left == left);
            }
            stand_by();
            require(world.until(is(GAME_SERVER_MISSION_OBJECTIVE_HOLDING), 1.0));
            std::size_t out = 0;
            float nearest = 1000.0f;
            int ticks = 0;
            while (now().state != GAME_SERVER_MISSION_OBJECTIVE_DONE && ticks < 1800) {
                const auto enemies = enemies_in(world, gs::scene_slot_bounds(1u));
                out = std::max(out, enemies.size());
                for (const std::uint32_t net_id : enemies) {
                    const KernelServerEntityState enemy = world.state_of(net_id);
                    // On the altar's own level: not one on the canopy over it.
                    if (std::abs(enemy.position.y - altar.at.y) > 5.0f) continue;
                    nearest = std::min(nearest, std::hypot(
                        enemy.position.x - altar.at.x, enemy.position.z - altar.at.z));
                }
                if (ticks % 15 == 0) stand_by();  // knocked about, but they stay
                world.frame(false);
                ++ticks;
            }
            std::printf("demo: altar %zu held in %d ticks, %zu enemies at most, nearest %.1f m\n",
                which, ticks, out, nearest);
            require(ticks > 1200 && ticks < 1450);
            require(out >= 2u && nearest < 6.0f);
        }

        // What it gives, by who is here.
        world.settle(0.2);
        const std::vector<Lying> given = lying_by(altar);
        const std::size_t alone_or_four = party.size() == 1u ? 0u : 1u;
        const auto potions = std::count_if(given.begin(), given.end(), [](const Lying& l) { return l.item_template == 3043u; });
        if (altar.function == GAME_SERVER_ALTAR_FUNCTION_REVEAL) {
            // Every altar not done is marked, the king's too, for everyone.
            revealed = true;
            require(given.empty());
            for (const Told& o : mission().objectives) require(o.marked() == (o.state != GAME_SERVER_MISSION_OBJECTIVE_DONE));
            continue;
        }
        if (altar.function == GAME_SERVER_ALTAR_FUNCTION_SUPPLIES) {
            std::printf("demo: altar %zu gave %zu potions to %zu\n", which, static_cast<std::size_t>(potions), party.size());
            require(given.size() == static_cast<std::size_t>(potions) && potions == (alone_or_four == 0u ? 4 : 8));
            for (const Lying& l : given) require(l.quantity == 1u);
            continue;
        }
        require(altar.function == GAME_SERVER_ALTAR_FUNCTION_STAFF && potions == 0);
        require(!given.empty());
        const Staff* staff = nullptr;
        for (const Staff& one : staffs) if (one.item == given[0].item_template) staff = &one;
        require(staff != nullptr);
        std::printf("demo: altar %zu gave %zu of staff item %u to %zu\n", which, given.size(), staff->item, party.size());
        require(given.size() == staff->for_one_and_four[alone_or_four]);
        for (const Lying& l : given) require(l.item_template == staff->item && l.tag == KERNEL_DROP_TAG_MAP_WEAPON);
        require(staff_count.emplace(staff->item, alone_or_four).second);  // none twice
        (alone_or_four == 0u ? alone_got_staff : four_got_staff) = true;
        // Into the hand of one who had none: not armed with it before, armed
        // after, and that very item gone from the ground. The hold's last wave
        // may still be about, so, as in the hold, they are kept alive and beside
        // it, and ask again, for up to 2 s.
        const auto armed_with_staff = [&] {
            const KernelServerEntityState state = world.state_of(player);
            for (std::uint32_t slot = 0; slot < state.weapon_slot_count; ++slot) {
                if (state.weapon_ids[slot] == staff->weapon && state.ammo[slot] != 0u) return true;
            }
            return false;
        };
        require(!armed_with_staff());
        bool armed = false;
        for (int tick = 0; tick < 60 && !armed; ++tick) {
            if (tick % 15 == 0) {
                stand_by();
                KernelGameplayRequest take{};
                take.struct_size = sizeof(take);
                take.requester_peer = 1u;
                take.request_id = request++;
                take.instigator_net_id = player;
                take.domain_action = KernelDomainAction_Pickup;
                take.selected_item_instance_id = given[0].id;
                take.target_net_id = given[0].prop;
                take.requested_quantity = 1;
                require(Kernel_SubmitGameplayRequest(server.kernel, &take));
            }
            world.frame(false);
            armed = armed_with_staff();
        }
        require(armed);
        KernelItemInstanceView taken{};
        taken.struct_size = sizeof(taken);
        require(Kernel_GetItemInstance(server.kernel, given[0].id, &taken) && taken.prop_entity_id == 0u);
    }
    require(!run.altars || (alone_got_staff && four_got_staff && revealed && party.size() == 4u));
    for (Follower* f : friends) world.leave(f);
    party.resize(1u);
    require(mission().objectives[left_unlit].state == GAME_SERVER_MISSION_OBJECTIVE_OPEN);
    // Never died: still carrying every staff taken up.
    {
        const KernelServerEntityState carrying = world.state_of(player);
        for (const Staff& staff : staffs) {
            if (staff_count.count(staff.item) == 0u) continue;
            const auto* end = carrying.weapon_ids + carrying.weapon_slot_count;
            require(std::find(carrying.weapon_ids, end, staff.weapon) != end);
        }
    }
    // What there is before the king's altar is lit, wherever it lies.
    std::set<KernelItemInstanceId> items_before_king;
    for (KernelItemInstanceId id = 1; id < 5000u; ++id) {
        KernelItemInstanceView item{};
        item.struct_size = sizeof(item);
        if (Kernel_GetItemInstance(server.kernel, id, &item)) items_before_king.insert(id);
    }
    const Objective king_altar = objectives()[king_index];
    // The king's altar: lit, it brings the king out beside it and starts a
    // 90 s charge; the charge done, the gate opens beside it, king or not.
    require(king_altar.kind == GAME_SERVER_MISSION_OBJECTIVE_ALTAR && king_altar.done == 0u);
    require(phase() == GAME_SERVER_MISSION_PHASE_ALTARS);
    const KernelVec3 at_king{king_altar.at.x - 1.2f, king_altar.at.y + 0.5f, king_altar.at.z};
    const auto king_hold = [&] { return objectives()[king_index]; };
    bool king_lit = false;
    for (int tick = 0; tick < 60 && !king_lit; ++tick) {
        require(Kernel_ServerSetEntityHealth(server.kernel, player, 1000u));
        if (tick % 15 == 0) {
            require(Kernel_ServerSetEntityTransform(server.kernel, player, &at_king, &facing));
            activate(server.kernel, 1u, player, king_altar.net_id, request++);
        }
        world.frame(false);
        king_lit = king_hold().done == GAME_SERVER_MISSION_OBJECTIVE_HOLDING;
    }
    require(king_lit);
    require(king_hold().left > 850u && king_hold().left <= 900u);
    require(world.until([&] { return phase() == GAME_SERVER_MISSION_PHASE_BOSS; }, 2.0));
    Objective king{};
    for (const Objective& o : objectives()) {
        if (o.kind == GAME_SERVER_MISSION_OBJECTIVE_KILL) king = o;
    }
    const float king_from_altar = std::hypot(king.at.x - king_altar.at.x, king.at.z - king_altar.at.z);
    std::printf("demo: king %u at %.1f %.2f %.1f hp %u, %.1f m from its altar\n",
        king.net_id, king.at.x, king.at.y, king.at.z, king.left, king_from_altar);
    require(king.net_id != 0u && king.left == 15000u);
    require(king.done == GAME_SERVER_MISSION_OBJECTIVE_OPEN);
    require(king_from_altar > 8.0f && king_from_altar < 20.0f);
    // In BOSS, countdown_ms is the fight's 6:30 time limit left, and runs down.
    const auto countdown_ms = [&] { return mission().countdown_ms; };
    const std::uint32_t limit_left = countdown_ms();
    std::printf("demo: king fight %u ms left\n", limit_left);
    require(limit_left > 380000u && limit_left <= 390000u);
    require(world.until([&] { return countdown_ms() < limit_left; }, 2.0));
    require(phase() == GAME_SERVER_MISSION_PHASE_BOSS && countdown_ms() + 2000u >= limit_left);
    require(host.state.flow != GAME_SERVER_SCENE_FLOW_RETURN_OPEN);
    const gs::SceneBounds slot = gs::scene_slot_bounds(1u);
    std::size_t most = 0;
    int frames = 0;
    bool killed = false;
    while (host.state.flow != GAME_SERVER_SCENE_FLOW_RETURN_OPEN && frames < 3200) {
        most = std::max(most, enemies_in(world, slot).size());
        require(Kernel_ServerSetEntityHealth(server.kernel, player, 1000u));
        if (frames % 15 == 0) {
            require(Kernel_ServerSetEntityTransform(server.kernel, player, &at_king, &facing));
        }
        if (run.kill_king && frames == 900) {
            // Dead with the charge not done: it is still to finish (issue 3).
            require(Kernel_ServerSetEntityHealth(server.kernel, king.net_id, 0u));
            killed = true;
        } else if (killed && frames == 960) {
            require(mission_state_wire::main_task(mission()) == mission_state_wire::MainTask::kFinishCharging);
        }
        world.frame(false);
        ++frames;
    }
    std::printf("demo: return gate open %d ticks after the lighting, %zu enemies out at most\n", frames, most);
    require(frames > 2500 && frames < 3200);
    // Patrol 8 may have 120 points alive (a point an agent at least), seven holds
    // 6 each, the king and the door after his charge 9: far under agent_budget.
    require(most <= (run.altars ? 171u : 50u));
    require(world.until([&] { return phase() == GAME_SERVER_MISSION_PHASE_EXTRACT; }, 5.0));
    // Alive, he is still out, his time still running.
    for (const Objective& o : objectives()) {
        if (o.kind != GAME_SERVER_MISSION_OBJECTIVE_KILL) continue;
        require((o.done == GAME_SERVER_MISSION_OBJECTIVE_OPEN) == !run.kill_king);
    }
    require(mission_state_wire::main_task(mission()) == (run.kill_king
        ? mission_state_wire::MainTask::kLeave : mission_state_wire::MainTask::kDefeatKingGateOpen));
    // No hold leaves potions any more, the king's among them: the healing
    // altars are what gives them. Only what was made since it was lit counts,
    // not what somebody dropped there.
    for (const Lying& l : lying_by(told_at_start[king_index])) {
        if (items_before_king.count(l.id) != 0u) continue;
        std::fprintf(stderr, "the king's altar left item %u (instance %llu, tag %u)\n", l.item_template,
            static_cast<unsigned long long>(l.id), l.tag);
        require(false);
    }
    // The gate beside the king's altar, no exit stamp (issue 24).
    const float gate_from_king = std::hypot(host.state.gate.x - king_altar.at.x, host.state.gate.z - king_altar.at.z);
    std::printf("demo: return gate %.1f m from the king's altar\n", gate_from_king);
    require(gate_from_king <= 20.0f);
    world.before_frame = nullptr;
    // A camp staff that is gone when the level ends comes back with the party,
    // though its player walks home alive and brings no altar's staff.
    if (from_demo_camp && !run.altars) {
        KernelInventoryContainerView owned[4]{};
        for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
        const std::uint32_t containers = Kernel_CopyOwnedInventoryContainers(server.kernel, player, owned, 4u);
        KernelItemInstanceId lesser = 0;
        for (std::uint32_t c = 0; c < containers && c < 4u; ++c) {
            if (owned[c].container_kind != KernelInventoryContainerKind_Weapons) continue;
            KernelItemInstanceView held[KERNEL_MAX_WEAPON_SLOTS]{};
            for (KernelItemInstanceView& view : held) view.struct_size = sizeof(view);
            const std::uint32_t count = Kernel_CopyInventorySlots(
                server.kernel, owned[c].inventory_container_id, held, KERNEL_MAX_WEAPON_SLOTS);
            for (std::uint32_t slot = 0; slot < count; ++slot) {
                if (held[slot].item_template_id == 3048u) lesser = held[slot].item_instance_id;
            }
        }
        require(lesser != 0u);
        const KernelVec3 feet = world.state_of(player).position;
        std::uint32_t prop = 0;
        require(Kernel_ServerDropInventoryItem(server.kernel, lesser, &feet, &prop));
        world.settle(0.1);
        require(!demo_loadout(world.state_of(player)));
    }
    // Home: Defeat the King is done with him dead, and failed with him alive.
    require(Kernel_ServerSetEntityTransform(server.kernel, player, &host.state.gate, &facing));
    require(world.until([&] { return host.state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 10.0));
    require(host.state.outcome == (run.kill_king ? GAME_SERVER_SCENE_OUTCOME_COMPLETED : GAME_SERVER_SCENE_OUTCOME_FAILED));
    require(world.until([&] { return phase() == GAME_SERVER_MISSION_PHASE_NONE; }, 5.0));
    // The staffs stayed in the level: the demo's own weapons again.
    const KernelServerEntityState home = world.state_of(player);
    for (std::uint32_t slot = 0; slot < home.weapon_slot_count; ++slot) {
        std::printf("demo: home with weapon %u ammo %u reserve %u\n", home.weapon_ids[slot], home.ammo[slot],
            home.reserve_magazines[slot]);
        for (const Staff& staff : staffs) require(home.weapon_ids[slot] != staff.weapon);
    }
    require(home.weapon_slot_count != 0u && home.weapon_ids[0] == 0u);
    if (from_demo_camp) require(demo_loadout(home));
    std::printf("demo: scene %u home, mission %s\n", run.scene, run.kill_king ? "completed" : "failed");
    world.followers.clear();
    if (native != nullptr) {
        native.reset();
        GameServer_ReleaseTerrain(server.kernel);
        Kernel_Destroy(server.kernel);
        return;
    }
    stop(&world, server);
}

// The forest level (17) from the camp's list: the server makes its map, the
// host's client side loads the same one from the recipe, and it is walked into.
void forest_level(const std::vector<std::uint8_t>& bundle) {
    World world;
    const char* entry = "gameplay_catalog.yaml";
    const CApiServer server = start_c_api(&world, true, 8253, bundle, entry);
    Follower host{server.kernel, false, &bundle};
    host.entry = entry;
    world.followers.push_back(&host);
    require(world.until([&] { return host.state.received; }, 5.0));
    GameServerSceneTemplateInfo info{};
    info.struct_size = sizeof(info);
    require(GameServer_GetSceneTemplate(server.kernel, 2u, &info));
    require(info.template_id == 17u && std::string(info.display_name) == "Forest");
    const std::uint32_t player = player_of(server.kernel);
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    select_level(server.kernel, 17);
    require(world.until([&] { return host.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 60.0));
    require(world.until([&] { return host.loaded.count(1u) == 1u; }, 30.0));
    require(Kernel_ServerSetEntityTransform(server.kernel, player, &host.state.gate, &facing));
    // Its altars stand: three of the two optional kinds and the last one.
    const auto altars = [&] {
        std::vector<KernelServerEntityState> all(512);
        for (auto& one : all) one.struct_size = sizeof(one);
        all.resize(Kernel_ServerQueryEntities(server.kernel, KernelEntityType_Prop, all.data(), 512u));
        const gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_bundle_memory(
            bundle.data(), static_cast<std::uint32_t>(bundle.size()), entry);
        std::map<std::string, int> count;
        for (const auto& one : all)
            for (const auto& t : config.entity_templates)
                if (t.actor_template_id == one.entity_template_id && t.name.rfind("mission_altar", 0) == 0) ++count[t.name];
        return count;
    };
    const auto in_level = [&] {
        KernelServerEntityState me{};
        me.struct_size = sizeof(me);
        return Kernel_ServerGetEntityState(server.kernel, player, &me) &&
            std::hypot(me.position.x - host.state.gate.x, me.position.z - host.state.gate.z) > 200.0f;
    };
    require(world.until(in_level, 20.0));
    require(world.until([&] {
        return altars() == std::map<std::string, int>{{"mission_altar", 1}, {"mission_altar_healing", 1}, {"mission_altar_staff", 2}};
    }, 5.0));
    std::printf("scene 17: opened, entered, four altars\n");
    stop(&world, server);
}

// Scene 107 from the initial camp's own list: a gingerbread warrior on
// its mount on the canopy and one on the ground, each about its business where it
// is put, and the way home once both pairs are dead, with more to come.
void mount_forest(const std::vector<std::uint8_t>& bundle) {
    World world;
    const char* entry = "gameplay_catalog.yaml";
    const CApiServer server = start_c_api(&world, true, 8252, bundle, entry);
    Follower host{server.kernel, false, &bundle};
    host.entry = entry;
    world.followers.push_back(&host);
    require(world.until([&] { return host.state.received; }, 5.0));
    require(GameServer_GetSceneTemplateCount(server.kernel) == 4u);
    GameServerSceneTemplateInfo info{};
    info.struct_size = sizeof(info);
    require(GameServer_GetSceneTemplate(server.kernel, 3u, &info));
    require(info.template_id == 107u && std::string(info.display_name) == "Mount test (forest)");
    const std::uint32_t player = player_of(server.kernel);
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    select_level(server.kernel, 107);
    require(world.until([&] { return host.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 60.0));
    require(world.until([&] { return host.loaded.count(1u) == 1u; }, 30.0));
    require(Kernel_ServerSetEntityTransform(server.kernel, player, &host.state.gate, &facing));
    const auto mounts = [&] {
        std::vector<KernelServerEntityState> all(512);
        for (auto& one : all) one.struct_size = sizeof(one);
        all.resize(Kernel_ServerQueryEntities(server.kernel, KernelEntityType_Actor, all.data(), 512u));
        std::vector<KernelServerEntityState> out;
        for (const auto& one : all) {
            if (one.entity_template_id == 48u && one.hp != 0u) out.push_back(one);
        }
        return out;
    };
    require(world.until([&] { return mounts().size() == 2u; }, 20.0));
    const KernelVec3 arrived = world.state_of(player).position;
    std::printf("mount forest: player at %.1f %.2f %.1f\n", arrived.x - 4096.0f, arrived.y, arrived.z);
    require(std::fabs(arrived.y - 39.07f) < 0.5f);
    // Held where it stands, so that no hit throws it off the platform: up
    // there, then on the ground below.
    KernelVec3 stand = arrived;
    int hits = 0;
    world.before_frame = [&] {
        if (world.state_of(player).hp < 1000u) ++hits;
        require(Kernel_ServerSetEntityHealth(server.kernel, player, 1000u));
        require(Kernel_ServerSetEntityTransform(server.kernel, player, &stand, &facing));
    };
    for (const bool up : {true, false}) {
        const auto here = [&] {
            for (const auto& one : mounts()) if ((one.position.y > 30.0f) == up) return one;
            require(false && "no mount on this level");
            return KernelServerEntityState{};
        };
        // Off the middle of the platform; and some way from the one below.
        stand = up ? KernelVec3{4096.0f + 15.6f, arrived.y, 36.0f} : here().position;
        if (!up) stand.x += 13.0f;
        for (int frame = 0; frame < 30; ++frame) world.frame();
        hits = 0;
        float walked = 0.0f;
        KernelVec3 last = here().position;
        const float level = last.y;
        for (int frame = 0; frame < 60 * 30; ++frame) {  // a minute of the game's
            world.frame();
            const KernelVec3 now = here().position;
            walked += std::hypot(now.x - last.x, now.z - last.z);
            require(std::fabs(now.y - level) < 4.0f);
            last = now;
        }
        std::printf("mount forest: %s, from y %.2f, ran %.0f m, hit %d times\n",
            up ? "canopy" : "ground", level, walked, hits);
        require(walked > 60.0f);
        require(hits >= 1);
    }
    require(host.state.flow != GAME_SERVER_SCENE_FLOW_RETURN_OPEN);
    stand = arrived;
    // Until they have gone: a mount's own step in the same tick puts it back.
    std::vector<std::uint32_t> first;
    for (const auto& one : mounts()) first.push_back(one.net_id);
    require(world.until([&] {
        for (const auto& one : mounts()) {
            if (std::find(first.begin(), first.end(), one.net_id) == first.end()) continue;
            const KernelVec3 under{one.position.x, -30.0f, one.position.z};
            require(Kernel_ServerSetEntityTransform(server.kernel, one.net_id, &under, &facing));
        }
        return host.state.flow == GAME_SERVER_SCENE_FLOW_RETURN_OPEN;
    }, 10.0));
    require(world.until([&] { return mounts().size() == 2u; }, 10.0));
    world.before_frame = nullptr;
    require(Kernel_ServerSetEntityHealth(server.kernel, player, 1000u));
    std::printf("mount forest: way home at %.1f %.2f %.1f\n",
        host.state.gate.x - 4096.0f, host.state.gate.y, host.state.gate.z);
    require(std::fabs(host.state.gate.y - 39.07f) < 1.5f);
    require(Kernel_ServerSetEntityTransform(server.kernel, player, &host.state.gate, &facing));
    require(world.until([&] { return host.state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 30.0));
    world.followers.clear();
    stop(&world, server);
}

int main() {
    const std::vector<std::uint8_t> bundle = read_bundle();
    const std::uint16_t index = level_index(bundle);
    listen_host(bundle, index);
    dedicated(bundle, index);
    auto_level(bundle);
    objective_and_revives(bundle);
    joiner_with_level_out_of_revives(bundle);
    camp_level_terminal(bundle, index);
    level_as_start_scene(bundle);
    forest_level(bundle);
    mount_forest(bundle);
    // Scene 14, whose map is fixed (seven altars, all three staffs, two altars on
    // the canopy, one of them a hold), all the way; again with no altar lit and
    // the king left alive; and scene 16 on another seven, with what 14 lacks: the
    // mages as guards, and a staff on the canopy.
    boss_demo(bundle, BossRun{.scene = 14, .port = 8239});
    boss_demo(bundle, BossRun{.scene = 14, .port = 8240, .altars = false, .kill_king = false});
    boss_demo(bundle, BossRun{.scene = 16, .port = 8241, .seed = 1});
    std::printf("scene_flow_startup_test passed\n");
    return 0;
}
