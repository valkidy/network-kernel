// A MoveJump as another player's client draws it, 100 ms away each way.
//
// The jump sends no flight record, since its player steers it, so a remote
// client has only the snapshots. Drawn from them it follows the server's path as
// the staff's own cast does -- which sends a record -- turns included, with the
// flag up for the whole flight once and no step longer than the flight's own. A
// link cut mid-flight is where the two differ: the jump is then drawn on from its
// last sample and bent back after it, by a bounded amount.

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
constexpr std::uint16_t kServerPort = 8478;
constexpr std::uint16_t kRelayPort = 8479;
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
    // Every n-th datagram to the client is lost; 0 loses none.
    int lose_every = 0;
    // Nothing at all gets to the client while this is set.
    bool cut = false;
    int to_client = 0;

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
                if (fd == back && cut) continue;
                if (fd == back && lose_every > 0 && ++to_client % lose_every == 0) continue;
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

KernelHandle* make_engine(KernelMode mode, const gs::GameServerGameplayConfig& config,
                          std::uint32_t snapshot_rate) {
    KernelConfig kernel_config{};
    kernel_config.mode = mode;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = snapshot_rate;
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

// As Unity's GameRunner reads them: at an accumulated render time.
RenderEntityState drawn(KernelHandle* kernel, std::uint32_t net_id, std::uint64_t at_us) {
    std::array<RenderEntityState, 256> states{};
    const std::uint32_t count =
        Kernel_GetRenderStatesAtTime(kernel, at_us, states.data(),
                                     static_cast<std::uint32_t>(states.size()));
    for (std::uint32_t index = 0; index < count; ++index) {
        if (states[index].net_id == net_id) return states[index];
    }
    require(false);
    return {};
}

struct Seen {
    KernelVec3 position{};
    std::uint32_t flags = 0;
};

enum class Flight { kCast, kButton, kButtonTurned };

struct Result {
    float delay_ticks = 0.0f;
    float worst = 0.0f;
    float worst_up = 0.0f;
    float largest_step = 0.0f;
    float peak_lost = 0.0f;
    float below_ground = 0.0f;
    int flag_edges = 0;
};

float distance(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

// One flight by one player, as another player's client draws it 100 ms (each
// way) from the server, against where the server had it.
Result watch(const gs::GameServerGameplayConfig& config, const std::vector<std::uint8_t>& scene,
             Flight kind, std::uint32_t snapshot_rate, int lose_every, int cut_ticks, const char* what) {
    KernelHandle* server = make_engine(KernelMode_DedicatedServer, config, snapshot_rate);
    set_ground(server, config, scene);
    gs::GameServer game_server(server, config);
    require(Kernel_StartDedicatedServer(server, kServerPort));
    Relay relay;
    KernelHandle* jumper = make_engine(KernelMode_Client, config, snapshot_rate);
    KernelHandle* watcher = make_engine(KernelMode_Client, config, snapshot_rate);
    require(Kernel_StartClient(jumper, ("127.0.0.1:" + std::to_string(kServerPort)).c_str()));
    require(Kernel_StartClient(watcher, ("127.0.0.1:" + std::to_string(kRelayPort)).c_str()));
    set_ground(jumper, config, scene);
    set_ground(watcher, config, scene);

    int now = 0;
    std::uint64_t render_us = 0;
    std::array<KernelEvent, 1024> events{};
    const auto frame = [&](const KernelPlayerInput& input, auto&& look) {
        for (int half = 0; half < 2; ++half) {
            const KernelPlayerInput idle = sample({0.0f, 0.0f}, 0u);
            Kernel_SubmitPlayerInput(jumper, 0, &input);
            Kernel_SubmitPlayerInput(watcher, 0, &idle);
            for (KernelHandle* client : {jumper, watcher}) {
                Kernel_Update(client, kTick * 0.5f);
                (void)Kernel_PollEvents(client, events.data(), 1024u);
            }
            render_us += static_cast<std::uint64_t>(kTick * 0.5f * 1000000.0f);
            std::this_thread::sleep_for(std::chrono::microseconds(700));
            look();
        }
        relay.pump(++now);
        std::this_thread::sleep_for(std::chrono::microseconds(700));
        game_server.tick(kTick);
        Kernel_Update(server, kTick);
        const std::uint32_t count = Kernel_PollEvents(server, events.data(), 1024u);
        for (std::uint32_t index = 0; index < count; ++index) {
            game_server.handle_event(events[index]);
        }
    };
    const auto nothing = [] {};
    KernelPlayerInput idle = sample({0.0f, 0.0f}, 0u);
    KernelLocalPlayerInfo own{};
    KernelLocalPlayerInfo other{};
    for (int attempt = 0;
         attempt < 2000 && (own.has_welcome == 0u || other.has_welcome == 0u); ++attempt) {
        frame(idle, nothing);
        require(Kernel_GetLocalPlayerInfo(jumper, &own));
        require(Kernel_GetLocalPlayerInfo(watcher, &other));
    }
    require(own.has_welcome != 0u && other.has_welcome != 0u);
    const std::uint32_t player = own.player_net_id;
    for (int index = 0; index < 30; ++index) frame(idle, nothing);
    equip(server, config, player);
    const KernelVec3 aside{20.0f, 0.2f, 32.0f};
    const KernelQuat level{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(server, other.player_net_id, &aside, &level));
    if (kind == Flight::kCast) idle.selected_weapon = kJump;
    for (int index = 0; index < 90; ++index) frame(idle, nothing);
    relay.lose_every = lose_every;

    std::vector<KernelVec3> truth;  // per tick
    std::vector<Seen> seen;         // per half tick
    for (int tick = 0; tick < 110; ++tick) {
        // Cut at the top of the flight, where its vertical speed turns.
        relay.cut = tick >= 32 && tick < 32 + cut_ticks;
        KernelPlayerInput input = idle;
        if (kind == Flight::kCast) {
            if (tick == 10) {
                input.action_intent = KernelActionIntent{900u, KernelActionBinding_PrimaryFire, 0u, 0u};
                input.action_input = KernelActionInput{900u, 1u, 0u, 0u};
            }
        } else {
            if (tick == 10 || tick == 11) input.buttons = InputButton_MoveJump;
            if (kind == Flight::kButtonTurned) {
                // Out, hard back, then aside: turns no start could tell.
                if (tick >= 10 && tick < 20) input.move = {1.0f, 0.0f};
                if (tick >= 20 && tick < 42) input.move = {-1.0f, 0.0f};
                if (tick >= 42 && tick < 60) input.move = {0.0f, 1.0f};
            }
        }
        frame(input, [&] {
            const RenderEntityState state = drawn(watcher, player, render_us);
            seen.push_back({state.position, state.visual_flags});
        });
        truth.push_back(state_of(server, player).position);
    }
    Kernel_Destroy(watcher);
    Kernel_Destroy(jumper);
    Kernel_Destroy(server);

    const auto truth_at = [&](float tick) {
        const float held = std::clamp(tick, 0.0f, static_cast<float>(truth.size() - 1));
        const std::size_t low = static_cast<std::size_t>(held);
        const std::size_t high = std::min(low + 1, truth.size() - 1);
        const float part = held - static_cast<float>(low);
        return KernelVec3{truth[low].x + (truth[high].x - truth[low].x) * part,
                          truth[low].y + (truth[high].y - truth[low].y) * part,
                          truth[low].z + (truth[high].z - truth[low].z) * part};
    };
    // The view is late by the link and the interpolation delay; judge the path
    // at the one delay that fits it best.
    Result result;
    float best = 1e9f;
    for (float delay = 2.0f; delay < 20.0f; delay += 0.125f) {
        float total = 0.0f;
        for (std::size_t index = 0; index < seen.size(); ++index) {
            total += distance(seen[index].position,
                              truth_at(static_cast<float>(index) * 0.5f - delay));
        }
        if (total < best) {
            best = total;
            result.delay_ticks = delay;
        }
    }
    float highest = 0.0f;
    float top = 0.0f;
    for (const KernelVec3& at : truth) top = std::max(top, at.y);
    const std::uint32_t flying =
        kind == Flight::kCast ? KERNEL_VISUAL_FLAG_KNOCKED_BACK : KERNEL_VISUAL_FLAG_JUMPING;
    std::string flags;
    for (std::size_t index = 0; index < seen.size(); ++index) {
        const KernelVec3 at = seen[index].position;
        const KernelVec3 real = truth_at(static_cast<float>(index) * 0.5f - result.delay_ticks);
        result.worst = std::max(result.worst, distance(at, real));
        result.worst_up = std::max(result.worst_up, std::fabs(at.y - real.y));
        highest = std::max(highest, at.y);
        result.below_ground = std::max(result.below_ground, truth.front().y - at.y);
        flags += (seen[index].flags & flying) != 0u                          ? 'J'
            : (seen[index].flags & KERNEL_VISUAL_FLAG_GROUNDED) != 0u ? 'G'
                                                                            : '-';
        if (index > 0) {
            result.largest_step = std::max(result.largest_step, distance(at, seen[index - 1].position));
            if (flags[index] != flags[index - 1]) ++result.flag_edges;
        }
    }
    result.peak_lost = top - highest;
    std::fprintf(stderr,
                 "%-16s %2u Hz, loses 1/%-2d, cut %2d: late %5.2f ticks, off %.3f m (%.3f up), "
                 "largest step %.3f m, peak short %.3f m, under ground %.3f m\n  %s\n",
                 what, snapshot_rate, lose_every, cut_ticks, result.delay_ticks, result.worst, result.worst_up,
                 result.largest_step, result.peak_lost, result.below_ground, flags.c_str());
    return result;
}

}  // namespace

int main() {
    gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config();
    config.game_rules.clear();
    const std::vector<std::uint8_t> scene = read_ground_scene();
    for (const std::uint32_t rate : {30u, 15u}) {
        // Two snapshots apart, a take-off or a landing is drawn across its corner.
        const float corner = rate == 30u ? 0.03f : 0.16f;
        for (const int lose : {0, 10}) {
            const Result cast = watch(config, scene, Flight::kCast, rate, lose, 0, "cast");
            for (const Flight kind : {Flight::kButton, Flight::kButtonTurned}) {
                const Result jump = watch(config, scene, kind, rate, lose, 0,
                                          kind == Flight::kButton ? "button" : "button, turned");
                require(jump.worst < corner);
                require(jump.worst < cast.worst + 0.03f);
                require(std::fabs(jump.delay_ticks - cast.delay_ticks) < 0.3f);
                // 10.5 m/s in half a tick.
                require(jump.largest_step < 0.19f);
                require(jump.peak_lost < 0.05f);
                require(jump.below_ground < 0.02f);
                require(jump.flag_edges == 2);
            }
        }
        // A third of the packets lost, and the link cut for 8 ticks (0.27 s).
        const Result lossy =
            watch(config, scene, Flight::kButtonTurned, rate, 3, 0, "button, turned");
        require(lossy.largest_step < 0.25f);
        require(lossy.flag_edges == 2);
        const Result cut =
            watch(config, scene, Flight::kButtonTurned, rate, 0, 8, "button, turned");
        require(cut.worst < 0.8f);
        require(cut.below_ground < 0.02f);
        require(cut.flag_edges == 2);
    }
    std::puts("move_jump_remote_view_test passed");
    return 0;
}
