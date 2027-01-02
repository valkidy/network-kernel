// The test level (docs/WORK_ITEMS_20270102.md section 2), by two real clients of
// a dedicated server: in from the camp's list, both terminals' menus and every
// line on them, the requests the server refuses, the targets that are never
// used up, and home by the exit.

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
        std::fprintf(stderr, "test_level_test failed at line %d: %s\n", line, text);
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

KernelConfig config_for(KernelMode mode) {
    KernelConfig config{};
    config.mode = mode;
    config.tick.server_tick_rate = 30;
    config.tick.snapshot_rate = 30;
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
    KernelHandle* server_kernel = nullptr;
    std::unique_ptr<gs::GameServer> server;
    std::vector<KernelHandle*> clients;
    std::vector<Follower*> followers;
    std::uint32_t host_sequence = 1;
    bool listen = false;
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
        server->tick(kDt);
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

void run(std::uint16_t port) {
    const std::vector<std::uint8_t> bundle_bytes = read_bundle();
    auto bundle = std::make_shared<const std::vector<std::uint8_t>>(bundle_bytes);
    const auto size = static_cast<std::uint32_t>(bundle->size());
    gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_bundle_memory(bundle->data(), size, kEntry);
    const std::vector<std::uint8_t> scene =
        gs::load_gameplay_bundle_entry_bytes(bundle->data(), size, config.static_collision_scene.entry_path);
    config.navigation_mesh.artifact =
        gs::load_gameplay_bundle_entry_bytes(bundle->data(), size, config.navigation_mesh.entry_path);
    World world;
    KernelConfig server_config = config_for(KernelMode_DedicatedServer);
    world.server_kernel = Kernel_Create(&server_config);
    require(gs::load_kernel_gameplay_catalog(world.server_kernel, config));
    KernelStaticCollisionSceneConfig camp{};
    camp.struct_size = sizeof(camp);
    camp.artifact_bytes = scene.data();
    camp.artifact_size = static_cast<std::uint32_t>(scene.size());
    camp.scene_id = config.static_collision_scene.scene_id;
    camp.collider_id = config.static_collision_scene.collider_id;
    camp.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(world.server_kernel, &camp));
    KernelGameplayCatalogSyncServerConfig serve{};
    serve.struct_size = sizeof(serve);
    serve.bundle_bytes = bundle->data();
    serve.bundle_size = size;
    serve.entry_path = kEntry;
    serve.content_namespace = "test_level_test";
    KernelGameplayCatalogManifest manifest{};
    manifest.struct_size = sizeof(manifest);
    require(Kernel_SetGameplayCatalogSyncBundle(world.server_kernel, &serve, &manifest));
    require(Kernel_StartDedicatedServer(world.server_kernel, port));
    world.server = std::make_unique<gs::GameServer>(world.server_kernel, config);
    require(world.server->preload_directors());
    world.server->enable_scene_table(gs::SceneCatalogSource{bundle, kEntry, ""});
    gs::GameServer& server = *world.server;


    Follower a{"client A", join(&world, port, bundle_bytes), true};
    a.bundle = &bundle_bytes;
    world.followers.push_back(&a);
    Follower b{"client B", join(&world, port, bundle_bytes), true};
    b.bundle = &bundle_bytes;
    world.followers.push_back(&b);
    const std::uint32_t player_a = player_of(a.kernel);
    const std::uint32_t player_b = player_of(b.kernel);
    const gs::SceneBounds level = gs::scene_slot_bounds(1u);
    const auto ticks = [&](int count) {
        for (int k = 0; k < count; ++k) world.frame();
    };
    const auto both_in_level = [&](bool in) {
        return level.contains(world.state_of(player_a).position.x) == in &&
            level.contains(world.state_of(player_b).position.x) == in;
    };

    // ---- In, from the camp.
    const std::uint8_t pick[2] = {static_cast<std::uint8_t>(kTestLevel), 0u};
    require(world.run_until([&] { return a.state.received && b.state.received; }, 5.0));
    require(Kernel_SendGameMessage(a.kernel, GAME_SERVER_MESSAGE_SCENE_SELECT, pick, 2u));
    require(world.run_until([&] {
        return a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN && b.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN;
    }, 30.0));
    for (const std::uint32_t player : {player_a, player_b}) world.teleport(player, a.state.gate);
    require(world.run_until([&] { return both_in_level(true); }, 5.0));
    ticks(30);
    require(std::fabs(world.state_of(player_a).position.y) < 0.2f);
    std::printf("both in the test level\n");

    const auto of_template = [&](std::uint16_t type, std::uint32_t template_id) {
        std::vector<KernelServerEntityState> states(1024);
        for (auto& s : states) s.struct_size = sizeof(s);
        states.resize(Kernel_ServerQueryEntities(world.server_kernel, type, states.data(), 1024u));
        std::erase_if(states, [&](const KernelServerEntityState& s) {
            return s.entity_template_id != template_id || !level.contains(s.position.x);
        });
        return states;
    };
    const auto one_prop = [&](std::uint32_t template_id) {
        const auto found = of_template(KernelEntityType_Prop, template_id);
        require(found.size() == 1u);
        return found.front();
    };
    const KernelServerEntityState weapons = one_prop(244u);
    const KernelServerEntityState mobs = one_prop(245u);
    const KernelServerEntityState exit = one_prop(247u);
    const auto stand_at = [&](std::uint32_t player, const KernelVec3& at, float back) {
        world.teleport(player, KernelVec3{at.x, at.y + 0.05f, at.z - back});
        ticks(6);
    };
    std::uint64_t next_request = 1;
    const auto activate = [&](Follower& who, std::uint32_t target) {
        KernelGameplayRequest request{};
        request.struct_size = sizeof(request);
        request.request_id = next_request++;
        request.requester_peer = 1u;  // a client fills in its own
        request.instigator_net_id = player_of(who.kernel);
        request.domain_action = KernelDomainAction_Activate;
        request.target_net_id = target;
        request.requested_quantity = 1u;
        require(Kernel_SubmitGameplayRequest(who.kernel, &request));
        KernelGameplayRequestOutcome outcome{};
        outcome.struct_size = sizeof(outcome);
        require(world.run_until([&] { return Kernel_PollGameplayRequestOutcomes(who.kernel, &outcome, 1u) == 1u; }, 5.0));
        if (outcome.status != KernelGameplayRequestStatus_Committed) {
            std::fprintf(stderr, "activation refused, reason %u\n", outcome.rejection_reason);
        }
        require(outcome.status == KernelGameplayRequestStatus_Committed);
    };
    const auto select_raw = [&](Follower& who, const std::vector<std::uint8_t>& body) {
        const std::size_t before = who.results.size();
        require(Kernel_SendGameMessage(who.kernel, GAME_SERVER_MESSAGE_TERMINAL_SELECT, body.data(),
            static_cast<std::uint32_t>(body.size())));
        require(world.run_until([&] { return who.results.size() > before; }, 5.0));
        return who.results.back();
    };
    const auto select = [&](Follower& who, std::uint32_t terminal, std::uint8_t category, std::uint8_t entry) {
        const Result result = select_raw(who, {static_cast<std::uint8_t>(terminal),
            static_cast<std::uint8_t>(terminal >> 8), static_cast<std::uint8_t>(terminal >> 16),
            static_cast<std::uint8_t>(terminal >> 24), category, entry});
        require(result.terminal == terminal && result.category == category && result.entry == entry);
        return result;
    };

    // ---- The weapon terminal: every player staff, each onto the ground by it.
    stand_at(player_a, weapons.position, 2.0f);
    activate(a, weapons.net_id);
    require(world.run_until([&] { return a.menu.whole; }, 5.0));
    require(a.menu.terminal == weapons.net_id && a.menu.max_live == 0u && a.menu.categories.size() == 1u);
    require(!b.menu.whole);  // only who asked
    const auto staffs = a.menu.categories[0].second;
    std::size_t player_staffs = 0;
    for (const gs::ItemTemplateConfig& item : config.item_templates) player_staffs += item.definition.is_weapon != 0u;
    std::printf("%zu staffs offered of %zu weapon items\n", staffs.size(), player_staffs);
    require(staffs.size() == player_staffs);
    for (std::size_t k = 0; k < staffs.size(); ++k) {
        require(staffs[k].kind == GAME_SERVER_TERMINAL_ENTRY_ITEM && staffs[k].units == 0u && staffs[k].name.empty());
        require(select(a, weapons.net_id, 0u, static_cast<std::uint8_t>(k)).result == GAME_SERVER_TERMINAL_RESULT_OK);
        ticks(1);
        const auto lying = of_template(KernelEntityType_Prop, 220u);
        // Sixteen at most lie in one scene (kMaxGroundWeaponsPerScene).
        require(lying.size() == std::min<std::size_t>(k + 1u, 16u));
        require(std::any_of(lying.begin(), lying.end(), [&](const KernelServerEntityState& s) {
            return s.item_template_id == staffs[k].template_id &&
                std::hypot(s.position.x - weapons.position.x, s.position.z - weapons.position.z) < 2.5f;
        }));
    }

    // ---- Refused.
    require(select_raw(a, {1u, 2u, 3u}).result == GAME_SERVER_TERMINAL_RESULT_MALFORMED);
    require(select(a, weapons.net_id, 0u, static_cast<std::uint8_t>(staffs.size())).result ==
        GAME_SERVER_TERMINAL_RESULT_BAD_OPTION);
    require(select(a, weapons.net_id, 1u, 0u).result == GAME_SERVER_TERMINAL_RESULT_BAD_OPTION);
    require(select(a, weapons.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).result == GAME_SERVER_TERMINAL_RESULT_BAD_OPTION);
    require(select(a, exit.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_NOT_A_TERMINAL);
    require(select(a, 0u, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_NOT_A_TERMINAL);
    require(select(a, mobs.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_OUT_OF_RANGE);
    world.teleport(player_b, config.player.spawn_position);  // in the camp
    ticks(6);
    require(select(b, mobs.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_OUT_OF_RANGE);
    stand_at(player_b, mobs.position, 2.0f);
    require(Kernel_ServerSetEntityHealth(world.server_kernel, player_b, 0u));
    ticks(2);
    require(select(b, mobs.net_id, 0u, 0u).result == GAME_SERVER_TERMINAL_RESULT_DEAD);
    require(of_template(KernelEntityType_Actor, 28u).empty());
    KernelServerReviveInfo revive{};
    revive.struct_size = sizeof(revive);
    revive.net_id = player_b;
    require(Kernel_ServerReviveEntity(world.server_kernel, &revive));
    require(server.remaining_revives() == -1);
    std::printf("refusals hold\n");

    // ---- The mob terminal, by the player who does not own the party: every
    // line of both lists.
    stand_at(player_a, KernelVec3{level.min_x + (level.max_x - level.min_x) * 0.5f - 45.0f, 0.0f, 45.0f}, 0.0f);
    const auto at_mobs = [&] { stand_at(player_b, mobs.position, 2.0f); };
    at_mobs();
    activate(b, mobs.net_id);
    require(world.run_until([&] { return b.menu.whole; }, 5.0));
    require(b.menu.max_live == 24u && b.menu.live == 0u && b.menu.categories.size() == 2u && b.menu.parts >= 2u);
    require(b.menu.categories[0].first == "Patrols" && b.menu.categories[1].first == "Bosses");
    const auto agents = [&] {
        std::vector<KernelServerEntityState> out;
        for (const auto& s : world.actors()) {
            if (s.actor_type == KernelActorType_Agent && level.contains(s.position.x) && s.entity_template_id != 52u) out.push_back(s);
        }
        return out;
    };
    for (std::uint8_t c = 0; c < 2u; ++c) {
        for (std::size_t e = 0; e < b.menu.categories[c].second.size(); ++e) {
            const Menu::Entry& entry = b.menu.categories[c].second[e];
            require(entry.kind == GAME_SERVER_TERMINAL_ENTRY_SQUAD && !entry.name.empty());
            const Result result = select(b, mobs.net_id, c, static_cast<std::uint8_t>(e));
            require(result.result == GAME_SERVER_TERMINAL_RESULT_OK);
            require(result.live == entry.units && result.max_live == 24u);
            ticks(5);
            const auto out = agents();
            require(out.size() == entry.units);
            std::size_t riders = 0;
            for (const auto& s : out) {
                riders += s.carrier_entity_id != 0u;
                require(std::hypot(s.position.x - mobs.position.x, s.position.z - (mobs.position.z + 36.0f)) < 12.0f);
            }
            require(riders == (entry.name.find("Mounted") == std::string::npos ? 0u : entry.units / 2u));
            require(select(b, mobs.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).live == 0u);
            ticks(2);
            require(agents().empty());
            std::printf("  %s: %u\n", entry.name.c_str(), entry.units);
        }
    }
    require(of_template(KernelEntityType_Actor, 52u).size() == 1u);  // the dummy is not an enemy to clear

    // ---- The cap, with requests arriving together.
    const auto six = std::find_if(b.menu.categories[0].second.begin(), b.menu.categories[0].second.end(),
        [](const Menu::Entry& e) { return e.name == "Gingerbread x6"; });
    require(six != b.menu.categories[0].second.end());
    const auto six_at = static_cast<std::uint8_t>(six - b.menu.categories[0].second.begin());
    b.results.clear();
    for (int k = 0; k < 5; ++k) {
        const std::uint8_t body[6] = {static_cast<std::uint8_t>(mobs.net_id), static_cast<std::uint8_t>(mobs.net_id >> 8),
            static_cast<std::uint8_t>(mobs.net_id >> 16), static_cast<std::uint8_t>(mobs.net_id >> 24), 0u, six_at};
        require(Kernel_SendGameMessage(b.kernel, GAME_SERVER_MESSAGE_TERMINAL_SELECT, body, 6u));
    }
    require(world.run_until([&] { return b.results.size() == 5u; }, 5.0));
    for (int k = 0; k < 4; ++k) require(b.results[k].result == GAME_SERVER_TERMINAL_RESULT_OK);
    require(b.results[4].result == GAME_SERVER_TERMINAL_RESULT_TOO_MANY_ENEMIES && b.results[4].live == 24u);
    auto crowd = agents();
    require(crowd.size() == 24u);
    for (std::size_t i = 0; i < crowd.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            require(std::hypot(crowd[i].position.x - crowd[j].position.x, crowd[i].position.z - crowd[j].position.z) > 1.5f);
        }
    }
    require(select(b, mobs.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).live == 0u);
    std::printf("the cap holds at 24\n");

    // ---- They wait where they are put, and fight who comes near.
    require(select(b, mobs.net_id, 0u, 1u).result == GAME_SERVER_TERMINAL_RESULT_OK);
    ticks(60);
    const KernelServerEntityState warrior = agents().at(0);
    require(std::hypot(warrior.position.x - mobs.position.x, warrior.position.z - mobs.position.z - 36.0f) < 1.0f);
    world.teleport(player_b, KernelVec3{warrior.position.x, 0.05f, warrior.position.z - 8.0f});
    const std::uint16_t whole_hp = world.state_of(player_b).hp;
    require(world.run_until([&] { return world.state_of(player_b).hp < whole_hp; }, 20.0));
    at_mobs();
    require(select(b, mobs.net_id, GAME_SERVER_TERMINAL_CLEAR, 0u).live == 0u);
    std::printf("a warrior waited, then fought\n");

    // ---- The targets: statuses take, nothing finishes them, and they refill.
    const auto boards = of_template(KernelEntityType_Prop, 246u);
    require(boards.size() == 3u);
    const KernelServerEntityState dummy = of_template(KernelEntityType_Actor, 52u).at(0);
    for (const std::uint32_t target : {boards[0].net_id, dummy.net_id}) {
        require(Kernel_ServerSetEntityHealth(world.server_kernel, target, 23u));
        require(Kernel_ServerApplyStatusEffect(world.server_kernel, target, 1001u, 0u));  // burn, 5 every 15 ticks
        ticks(18);
        require(world.state_of(target).hp == 20u);  // 5 off would be 18: the last 1% is held
        ticks(10);
        require(world.state_of(target).hp == 20u);
        ticks(30);
        const std::uint16_t refilled = world.state_of(target).hp;
        require(refilled > 1900u && refilled <= 2000u);
        ticks(120);
    }
    world.teleport(dummy.net_id, KernelVec3{dummy.position.x + 5.0f, 0.05f, dummy.position.z});
    ticks(60);
    require(world.state_of(dummy.net_id).position.x > dummy.position.x + 4.0f);
    ticks(60);
    const auto off_home = [&] {
        const KernelServerEntityState now = world.state_of(dummy.net_id);
        return std::hypot(now.position.x - dummy.position.x, now.position.z - dummy.position.z);
    };
    require(off_home() < 0.1f);
    // Thrown out of the map, another stands in its place.
    world.teleport(dummy.net_id, KernelVec3{dummy.position.x, -30.0f, dummy.position.z});
    require(world.run_until([&] {
        const auto standing = of_template(KernelEntityType_Actor, 52u);
        return standing.size() == 1u && standing[0].net_id != dummy.net_id && standing[0].hp == 2000u &&
            std::hypot(standing[0].position.x - dummy.position.x, standing[0].position.z - dummy.position.z) < 0.1f;
    }, 10.0));
    std::printf("the targets hold, refill and come back\n");

    // ---- No wall stands at the edge, but a player walks no further.
    const float middle = dummy.position.x + 40.0f;
    world.teleport(player_b, KernelVec3{middle - 50.0f, 0.05f, 0.0f});
    std::uint32_t sequence = 100000;
    const float from = world.state_of(player_b).position.x;
    world.run_until([&] {
        KernelPlayerInput input{};
        input.input_seq = sequence++;
        input.move = KernelVec2{-1.0f, 0.0f};
        input.aim_dir = KernelVec3{0.0f, 0.0f, 1.0f};
        Kernel_SubmitPlayerInput(b.kernel, 1, &input);
        return false;
    }, 4.0);
    const KernelVec3 edge = world.state_of(player_b).position;
    std::printf("walked from %.2f to %.2f, y %.2f\n", from - middle, edge.x - middle, edge.y);
    require(edge.x < from - 2.5f && edge.x > middle - 54.0f && edge.y > -0.2f);

    // ---- Home by the exit, which anyone may open.
    require(a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN);
    stand_at(player_b, exit.position, -2.0f);
    activate(b, exit.net_id);
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_RETURN_OPEN; }, 5.0));
    for (const std::uint32_t player : {player_a, player_b}) world.teleport(player, a.state.gate);
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_CAMP; }, 10.0));
    require(both_in_level(false) && a.state.outcome == GAME_SERVER_SCENE_OUTCOME_COMPLETED);

    // And in again: the exit asks afresh.
    require(Kernel_SendGameMessage(a.kernel, GAME_SERVER_MESSAGE_SCENE_SELECT, pick, 2u));
    require(world.run_until([&] { return a.state.flow == GAME_SERVER_SCENE_FLOW_GATE_OPEN; }, 30.0));
    for (const std::uint32_t player : {player_a, player_b}) world.teleport(player, a.state.gate);
    require(world.run_until([&] { return both_in_level(true); }, 5.0));
    ticks(60);
    require(server.scene_flow() == GAME_SERVER_SCENE_FLOW_GATE_OPEN);
    require(of_template(KernelEntityType_Prop, 246u).size() == 3u);
    require(of_template(KernelEntityType_Actor, 52u).size() == 1u);

    for (KernelHandle* client : world.clients) {
        GameServer_ReleaseTerrain(client);
        Kernel_Destroy(client);
    }
    world.server.reset();
    GameServer_ReleaseTerrain(world.server_kernel);
    Kernel_Destroy(world.server_kernel);
}

}  // namespace

int main() {
    // A port of its own (test-port-collisions).
    run(8254);
    std::printf("test_level_test passed\n");
    return 0;
}
