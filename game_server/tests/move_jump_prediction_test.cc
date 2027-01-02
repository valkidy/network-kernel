// InputButton_MoveJump as its owner sees it: a client 200 ms away, and a listen
// host.
//
// The client takes off on its own press rather than a round trip later, is
// drawn on one smooth path the server then agrees with -- steered in the air,
// over the landing and through a second jump on the refilled staff -- and a
// press let go between two ticks is not lost. On a host, whose world is the
// authority, one press costs one charge.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;
constexpr std::uint8_t kJump = 30;
constexpr std::uint8_t kIceLance = 0;
constexpr std::uint16_t kServerPort = 8483;
constexpr std::uint16_t kRelayPort = 8476;
constexpr std::uint16_t kHostPort = 8477;
constexpr int kLagTicks = 3;  // each way

std::vector<std::uint8_t> read_ground_scene() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr && test_workspace != nullptr);
    std::ifstream file(
        std::filesystem::path(test_srcdir) / test_workspace / "game_server" /
            "gameplay_catalog" / "mesh_assets" / "jolt" / "plane_200x200.joltmesh",
        std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// Holds every datagram for kLagTicks server ticks, both ways.
struct Relay {
    struct Held {
        int due = 0;
        bool to_server = false;
        std::vector<char> bytes;
    };
    int front = -1;
    int back = -1;
    sockaddr_in server{};
    sockaddr_in client{};
    std::deque<Held> held;

    static sockaddr_in local(std::uint16_t port) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return address;
    }
    Relay() {
        server = local(kServerPort);
        for (int* fd : {&front, &back}) {
            *fd = socket(AF_INET, SOCK_DGRAM, 0);
            require(*fd >= 0);
            sockaddr_in address = local(fd == &front ? kRelayPort : 0);
            require(bind(*fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
            require(fcntl(*fd, F_SETFL, O_NONBLOCK) == 0);
        }
    }
    ~Relay() {
        close(front);
        close(back);
    }
    void pump(int now) {
        std::array<char, 65536> buffer{};
        for (const int fd : {front, back}) {
            for (;;) {
                sockaddr_in from{};
                socklen_t size = sizeof(from);
                const ssize_t got = recvfrom(fd, buffer.data(), buffer.size(), 0,
                                             reinterpret_cast<sockaddr*>(&from), &size);
                if (got < 0) break;
                if (fd == front) client = from;
                held.push_back({now + kLagTicks, fd == front,
                                std::vector<char>(buffer.begin(), buffer.begin() + got)});
            }
        }
        while (!held.empty() && held.front().due <= now) {
            const Held& packet = held.front();
            const sockaddr_in& to = packet.to_server ? server : client;
            (void)sendto(packet.to_server ? back : front, packet.bytes.data(),
                         packet.bytes.size(), 0,
                         reinterpret_cast<const sockaddr*>(&to), sizeof(to));
            held.pop_front();
        }
    }
};

KernelHandle* make_engine(KernelMode mode, const gs::GameServerGameplayConfig& config) {
    KernelConfig kernel_config{};
    kernel_config.mode = mode;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 1024;
    kernel_config.max_render_states = 256;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    return kernel;
}

void set_ground(KernelHandle* kernel, const gs::GameServerGameplayConfig& config,
                const std::vector<std::uint8_t>& scene) {
    KernelStaticCollisionSceneConfig ground{};
    ground.struct_size = sizeof(ground);
    ground.artifact_bytes = scene.data();
    ground.artifact_size = static_cast<std::uint32_t>(scene.size());
    ground.scene_id = config.static_collision_scene.scene_id;
    ground.collider_id = config.static_collision_scene.collider_id;
    ground.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &ground));
}

KernelServerEntityState state_of(KernelHandle* kernel, std::uint32_t net_id) {
    KernelServerEntityState state{};
    state.struct_size = sizeof(state);
    require(Kernel_ServerGetEntityState(kernel, net_id, &state));
    return state;
}

std::uint16_t jump_ammo(KernelHandle* kernel, std::uint32_t player) {
    const KernelServerEntityState state = state_of(kernel, player);
    for (std::uint8_t slot = 0; slot < state.weapon_slot_count; ++slot) {
        if (state.weapon_ids[slot] == kJump) return state.ammo[slot];
    }
    require(false);
    return 0;
}

std::uint16_t jump_reserve(KernelHandle* kernel, std::uint32_t player) {
    const KernelServerEntityState state = state_of(kernel, player);
    for (std::uint8_t slot = 0; slot < state.weapon_slot_count; ++slot) {
        if (state.weapon_ids[slot] == kJump) return state.reserve_magazines[slot];
    }
    require(false);
    return 0;
}

// The lance and the Jump staff in the player's weapon container, standing at x 20.
void equip(KernelHandle* server, const gs::GameServerGameplayConfig& config,
           std::uint32_t player) {
    KernelInventoryContainerView owned[4]{};
    for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
    const std::uint32_t count = Kernel_CopyOwnedInventoryContainers(server, player, owned, 4u);
    KernelInventoryContainerId weapons = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        if (owned[index].container_kind == KernelInventoryContainerKind_Weapons) {
            weapons = owned[index].inventory_container_id;
        }
    }
    require(weapons != 0u);
    require(Kernel_ServerClearInventoryContainer(server, weapons));
    for (const char* name : {"stateful_weapon_ice_lance", "stateful_weapon_jump"}) {
        std::uint32_t item = 0;
        for (const gs::ItemTemplateConfig& candidate : config.item_templates) {
            if (candidate.name == name) item = candidate.definition.item_template_id;
        }
        require(item != 0u);
        KernelItemInstanceId id = 0;
        require(Kernel_ServerCreateInventoryItem(server, item, 1u, weapons, &id));
    }
    const KernelVec3 start{20.0f, 0.2f, 20.0f};
    const KernelQuat level{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(server, player, &start, &level));
}

KernelPlayerInput sample(KernelVec2 move, std::uint32_t buttons) {
    KernelPlayerInput input{};
    input.aim_dir = {1.0f, 0.0f, 0.0f};
    input.move = move;
    input.buttons = buttons;
    input.selected_weapon = kIceLance;
    return input;
}

RenderEntityState drawn(KernelHandle* kernel, std::uint32_t net_id) {
    std::array<RenderEntityState, 256> states{};
    const std::uint32_t count =
        Kernel_GetRenderStates(kernel, states.data(), static_cast<std::uint32_t>(states.size()));
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].net_id == net_id) return states[index];
    }
    require(false);
    return {};
}

void remote_client(const gs::GameServerGameplayConfig& config,
                   const std::vector<std::uint8_t>& scene) {
    KernelHandle* server = make_engine(KernelMode_DedicatedServer, config);
    set_ground(server, config, scene);
    gs::GameServer game_server(server, config);
    require(Kernel_StartDedicatedServer(server, kServerPort));
    Relay relay;
    KernelHandle* client = make_engine(KernelMode_Client, config);
    require(Kernel_StartClient(client, ("127.0.0.1:" + std::to_string(kRelayPort)).c_str()));
    set_ground(client, config, scene);

    int now = 0;
    std::array<KernelEvent, 1024> events{};
    // One tick, sampled twice, as a 60 fps client does.
    const auto frame = [&](KernelVec2 move, std::uint32_t first, std::uint32_t second,
                           auto&& look) {
        for (const std::uint32_t buttons : {first, second}) {
            const KernelPlayerInput input = sample(move, buttons);
            Kernel_SubmitPlayerInput(client, 0, &input);
            Kernel_Update(client, kTick * 0.5f);
            (void)Kernel_PollEvents(client, events.data(), 1024u);
            std::this_thread::sleep_for(std::chrono::microseconds(700));
            look();
        }
        ++now;
        relay.pump(now);
        std::this_thread::sleep_for(std::chrono::microseconds(700));
        game_server.tick(kTick);
        Kernel_Update(server, kTick);
        const std::uint32_t count = Kernel_PollEvents(server, events.data(), 1024u);
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
    };
    const auto nothing = [] {};
    KernelLocalPlayerInfo info{};
    for (int attempt = 0; attempt < 2000 && info.has_welcome == 0u; ++attempt) {
        frame({0.0f, 0.0f}, 0u, 0u, nothing);
        require(Kernel_GetLocalPlayerInfo(client, &info));
    }
    require(info.has_welcome != 0u);
    const std::uint32_t player = info.player_net_id;
    for (int index = 0; index < 30; ++index) frame({0.0f, 0.0f}, 0u, 0u, nothing);
    equip(server, config, player);
    for (int index = 0; index < 90; ++index) frame({0.0f, 0.0f}, 0u, 0u, nothing);
    require(std::fabs(drawn(client, player).position.x - 20.0f) < 0.1f);

    // The yardstick: what drawing does with an ordinary walk that stops.
    float walk_backwards = 0.0f;
    float walk_last = drawn(client, player).position.z;
    for (int tick = 0; tick < 40; ++tick) {
        frame({0.0f, tick < 20 ? -1.0f : 0.0f}, 0u, 0u, [&] {
            const float z = drawn(client, player).position.z;
            walk_backwards = std::max(walk_backwards, z - walk_last);
            walk_last = z;
        });
    }
    std::fprintf(stderr, "[walk, then stop] backwards %.3f m\n", walk_backwards);

    // `tap`: down for the first of the tick's two samples only.
    const auto fly = [&](const char* what, bool tap) {
        require(jump_ammo(server, player) == 1u);
        const KernelVec3 from = drawn(client, player).position;
        KernelVec3 last = from;
        float largest_step = 0.0f;
        float backwards = 0.0f;
        int backwards_at = -1;
        float highest = from.y;
        int drawn_off = -1;
        int server_off = -1;
        int landings = 0;
        bool was_up = false;
        std::string flags;
        for (int tick = 0; tick < 80; ++tick) {
            // Out, then a turn toward +z in the air; still after the landing.
            const KernelVec2 move = tick < 12 ? KernelVec2{1.0f, 0.0f}
                : tick < 52                   ? KernelVec2{0.0f, 1.0f}
                                              : KernelVec2{0.0f, 0.0f};
            const std::uint32_t press =
                tick == 0 ? static_cast<std::uint32_t>(InputButton_MoveJump) : 0u;
            frame(move, press, tap ? 0u : press, [&] {
                const RenderEntityState me = drawn(client, player);
                const bool up = (me.visual_flags & KERNEL_VISUAL_FLAG_JUMPING) != 0u;
                flags += up ? 'J' : (me.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) ? 'G' : '-';
                require((me.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) == 0u);
                if (up && drawn_off < 0) drawn_off = tick;
                if (was_up && !up) ++landings;
                was_up = up;
                const float step = std::hypot(me.position.x - last.x, me.position.y - last.y,
                                              me.position.z - last.z);
                largest_step = std::max(largest_step, step);
                if (last.z - me.position.z > backwards) {
                    backwards = last.z - me.position.z;
                    backwards_at = tick;
                }
                highest = std::max(highest, me.position.y);
                last = me.position;
            });
            if (server_off < 0 && (state_of(server, player).visual_flags &
                                   KERNEL_VISUAL_FLAG_JUMPING) != 0u) {
                server_off = tick;
            }
        }
        const KernelVec3 at = state_of(server, player).position;
        std::fprintf(stderr,
                     "[%s] drawn off at tick %d, server at %d; up %.2f m; largest step %.3f m; "
                     "backwards %.3f m at tick %d; ends %.3f m apart\n  %s\n",
                     what, drawn_off, server_off, highest - from.y, largest_step, backwards, backwards_at,
                     std::hypot(at.x - last.x, at.z - last.z), flags.c_str());
        require(drawn_off >= 0 && drawn_off <= 1);
        require(server_off >= kLagTicks - 1);
        require(landings == 1);
        require(highest - from.y > 4.0f && highest - from.y < 4.5f);
        // 10.5 m/s, the fastest the flight goes, is 0.175 m in half a tick.
        require(largest_step < 0.26f);
        // No pull-back: no more than stopping from a walk shows, at 5 m/s to its 4.
        require(backwards < walk_backwards * 1.25f + 0.005f);
        require(std::hypot(at.x - last.x, at.z - last.z) < 0.05f);
        require(at.z - from.z > 2.0f);
        require(jump_ammo(server, player) == 0u);
    };
    fly("held", false);
    for (int index = 0; index < 30; ++index) frame({0.0f, 0.0f}, 0u, 0u, nothing);
    fly("tapped", true);

    // Pressed again before the refill: neither side leaves the ground.
    for (int tick = 0; tick < 3; ++tick) {
        frame({0.0f, 0.0f}, InputButton_MoveJump, InputButton_MoveJump, [&] {
            require((drawn(client, player).visual_flags & KERNEL_VISUAL_FLAG_JUMPING) == 0u);
        });
    }
    Kernel_Destroy(client);
    Kernel_Destroy(server);
}

void listen_host(const gs::GameServerGameplayConfig& config,
                 const std::vector<std::uint8_t>& scene) {
    KernelHandle* host = make_engine(KernelMode_ListenServer, config);
    set_ground(host, config, scene);
    require(Kernel_StartListenServer(host, kHostPort));
    gs::GameServer game_server(host, config);
    std::array<KernelEvent, 1024> events{};
    const auto frame = [&](KernelVec2 move, std::uint32_t buttons) {
        const KernelPlayerInput input = sample(move, buttons);
        Kernel_SubmitPlayerInput(host, 1, &input);
        Kernel_Update(host, kTick);
        std::this_thread::sleep_for(std::chrono::microseconds(700));
        const std::uint32_t count = Kernel_PollEvents(host, events.data(), 1024u);
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
        game_server.tick(kTick);
    };
    for (int index = 0; index < 30; ++index) frame({0.0f, 0.0f}, 0u);
    KernelLocalPlayerInfo info{};
    require(Kernel_GetLocalPlayerInfo(host, &info));
    const std::uint32_t player = info.player_net_id;
    equip(host, config, player);
    for (int index = 0; index < 60; ++index) frame({0.0f, 0.0f}, 0u);
    // Four jumps, each charge spent once and never given back before its refill.
    const int reserve = jump_reserve(host, player);
    for (int charge = 0; charge < 4; ++charge) {
        require(jump_ammo(host, player) == 1u);
        int up = 0;
        bool spent = false;
        for (int tick = 0; tick < 85; ++tick) {
            frame({charge % 2 == 0 ? 1.0f : -1.0f, 0.0f},
                  tick < 4 ? static_cast<std::uint32_t>(InputButton_MoveJump) : 0u);
            const bool server_up =
                (state_of(host, player).visual_flags & KERNEL_VISUAL_FLAG_JUMPING) != 0u;
            const bool drawn_up =
                (drawn(host, player).visual_flags & KERNEL_VISUAL_FLAG_JUMPING) != 0u;
            up += server_up ? 1 : 0;
            // The host's own link takes a tick or two.
            require(tick < 6 || tick > 50 || (server_up && drawn_up));
            spent = spent || server_up;
            require(jump_ammo(host, player) == (spent ? 0u : 1u));
        }
        require(up > 50 && up < 60);
        // One magazine out of the reserve for every refill, never two.
        require(jump_reserve(host, player) + charge == reserve);
        for (int index = 0; index < 15; ++index) frame({0.0f, 0.0f}, 0u);
    }
    Kernel_Destroy(host);
}

}  // namespace

int main() {
    gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    config.game_rules.clear();
    const std::vector<std::uint8_t> scene = read_ground_scene();
    remote_client(config, scene);
    listen_host(config, scene);
    std::puts("move_jump_prediction_test passed");
    return 0;
}
