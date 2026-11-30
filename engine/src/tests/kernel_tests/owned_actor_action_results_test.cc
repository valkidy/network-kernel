// An actor a peer owns that is not its player -- a summoned ally is spawned
// with the summoner's owner_peer -- acts on its own action-instance counter.
// Its results are not the player's local action results:
//
//   - the player's client is never handed them, so an id the ally used is not
//     taken for one of the player's own when the player gets to it, and the
//     player's intent under that id still reaches the server and commits;
//   - the ally's commits still happen, spend its ammunition and go out as
//     remote presentation like any other actor's.
//
// Found in the Game scene with Chain Lightning and sully: once sully's ids ran
// past the player's, every new press was dropped on the client as a resend of
// a result it already had, and the lightning drawn locally never committed.

// Every standard and third-party header goes in before the `private` define
// below, or it rewrites access specifiers inside libc++ instead of inside the
// kernel.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "protocol/public/network_packets.h"
#include "transport/public/loopback_transport.h"
#include "world/public/components.h"

#define private public
#include "kernel/src/kernel.h"
#undef private

namespace ne = network_example;

namespace {

void require_impl(bool condition, const char* expression, int line) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, expression);
    std::abort();
}

#define require(condition) require_impl((condition), #condition, __LINE__)

constexpr ne::PeerId kPlayerPeer = 1;
constexpr std::uint8_t kWeaponId = 9;
constexpr std::uint32_t kFireActionId = 4611;
constexpr std::uint32_t kCommitInterval = 3;
constexpr std::uint16_t kMagazine = 30;
// The id both counters reach: the ally's first action and, later, the
// player's.
constexpr std::uint32_t kSharedInstance = 1;

ne::LoopbackTransport* attach_loopback(
    ne::KernelEngine* engine,
    KernelMode mode,
    std::uint16_t port) {
    auto transport = std::make_unique<ne::LoopbackTransport>();
    ne::LoopbackTransport* loopback = transport.get();
    engine->transport_ = std::move(transport);
    engine->reset_runtime_state(mode);
    require(loopback->StartServer(port));
    return loopback;
}

ne::RuntimeActionTemplate fire_action() {
    return ne::RuntimeActionTemplate{
        kFireActionId,
        KernelActionTriggerMode_Hold,
        KernelActionTemplateFlag_CancelOnRelease |
            KernelActionTemplateFlag_CancelOnDeath |
            KernelActionTemplateFlag_CancelOnWeaponChange,
        1,
        0,
        kCommitInterval,
        0,
        2,
        6,
    };
}

ne::WeaponMechanicsDefinition hitscan_weapon() {
    ne::WeaponMechanicsDefinition weapon;
    weapon.id = kWeaponId;
    weapon.mode = ne::WeaponFireMode::kHitscan;
    weapon.magazine_size = kMagazine;
    weapon.damage = 10;
    weapon.max_range = 20.0f;
    weapon.collision_mask = KERNEL_COLLISION_MASK_DAMAGEABLE;
    weapon.fire_action_template_id = kFireActionId;
    weapon.pellet_count = 1;
    return weapon;
}

void arm(ne::KernelEngine& server, ne::NetId net_id) {
    const entt::entity entity = *server.world_.find_entity(net_id);
    ne::WeaponTuning& tuning =
        server.world_.registry().get_or_emplace<ne::WeaponTuning>(entity);
    tuning.configured[kWeaponId] = true;
    tuning.definitions[kWeaponId] = hitscan_weapon();
    ne::WeaponState& weapon =
        server.world_.registry().get_or_emplace<ne::WeaponState>(entity);
    weapon.weapon_slot_count = ne::kWeaponSlotCount;
    weapon.active_weapon_slot = 0;
    weapon.weapon_ids[0] = kWeaponId;
    weapon.ammo[0] = kMagazine;
    weapon.reserve_magazines[0] = 3;
    server.world_.registry().get_or_emplace<ne::Health>(entity) =
        ne::Health{100, 100};
}

std::uint16_t ammo(ne::KernelEngine& server, ne::NetId net_id) {
    return server.world_.registry()
        .get<ne::WeaponState>(*server.world_.find_entity(net_id))
        .ammo[0];
}

KernelPlayerInput fire_input(std::uint32_t instance, bool held, bool press) {
    KernelPlayerInput input{};
    input.selected_weapon = kWeaponId;
    input.aim_dir = KernelVec3{1.0f, 0.0f, 0.0f};
    if (press) {
        input.action_intent = KernelActionIntent{
            instance, KernelActionBinding_PrimaryFire, 0u, 0u};
    }
    input.action_input = KernelActionInput{
        instance, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
    return input;
}

struct Arena {
    ne::KernelEngine server{config(KernelMode_DedicatedServer)};
    ne::LoopbackTransport* server_link = nullptr;
    std::unique_ptr<ne::KernelEngine> client;
    ne::LoopbackTransport* client_link = nullptr;
    ne::NetId player = 0;
    ne::NetId ally = 0;
    std::uint32_t input_seq = 1;
    std::uint64_t tick_us = 0;

    explicit Arena(std::uint16_t port) {
        server_link = attach_loopback(&server, KernelMode_DedicatedServer, port);
        client = std::make_unique<ne::KernelEngine>(config(KernelMode_Client));
        client_link = attach_loopback(
            client.get(), KernelMode_Client, static_cast<std::uint16_t>(port + 1u));
        server.catalog_runtime_.action_templates.push_back(fire_action());
        client->catalog_runtime_.action_templates.push_back(fire_action());
        client->catalog_weapons_.configured[kWeaponId] = true;
        client->catalog_weapons_.definitions[kWeaponId] = hitscan_weapon();

        player = server.world_.spawn_player(kPlayerPeer, glm::vec3{0.0f});
        arm(server, player);
        server.peer_sessions_.push_back(
            ne::KernelEngine::PeerSession{kPlayerPeer, player, 0, true, {}});
        client->local_client_peer_id_ = kPlayerPeer;
        client->local_player_net_id_ = player;

        // The summon: an actor of the server's, owned by the player's peer.
        ally = server.world_.spawn_enemy(glm::vec3{0.0f, 0.0f, 6.0f});
        server.world_.registry()
            .get<ne::NetworkIdentity>(*server.world_.find_entity(ally))
            .owner_peer = kPlayerPeer;
        arm(server, ally);

        // server_submit_entity_input is the game server's door, open only
        // while the engine runs.
        server.running_ = true;
        tick_us = static_cast<std::uint64_t>(
            server.tick_loop_.fixed_delta_seconds() * 1000000.0f);
    }

    static KernelConfig config(KernelMode mode) {
        KernelConfig config{};
        config.mode = mode;
        config.tick.server_tick_rate = 30;
        config.tick.snapshot_rate = 15;
        config.max_events = 1024;
        config.max_render_states = 256;
        return config;
    }

    // One server tick: the player's input (if any) over the wire, the ally's
    // through the game server's entity input, the output delivered to the
    // client and the client drawn one tick on.
    void tick(const KernelPlayerInput* player_input,
              const KernelPlayerInput* ally_input) {
        if (player_input != nullptr) {
            KernelPlayerInput input = *player_input;
            input.input_seq = input_seq++;
            const std::vector<std::uint8_t> packet =
                ne::encode_player_input_packet(kPlayerPeer, input, input.input_seq);
            require(server_link->SendClient(
                kPlayerPeer, packet.data(), static_cast<std::uint32_t>(packet.size()),
                ne::SendMode::kUnreliable, ne::ChannelId::kInput));
        }
        if (ally_input != nullptr) {
            require(server.server_submit_entity_input(ally, *ally_input));
        }
        server.poll_transport();
        server.simulate_tick();
        ne::TransportEvent event;
        while (server_link->PollClientEvent(event)) {
            if (event.peer != kPlayerPeer) continue;
            require(client_link->SendClient(
                event.peer,
                event.payload.data(),
                static_cast<std::uint32_t>(event.payload.size()),
                event.mode,
                event.channel));
        }
        client->client_local_time_us_ += tick_us;
        client->poll_transport();
        std::array<RenderEntityState, 64> states{};
        client->get_render_states_at_time(
            client->client_local_time_us_,
            states.data(),
            static_cast<std::uint32_t>(states.size()));
        while (client_link->PollClientEvent(event)) {
            require(server_link->SendClient(
                kPlayerPeer,
                event.payload.data(),
                static_cast<std::uint32_t>(event.payload.size()),
                event.mode,
                event.channel));
        }
    }

    bool client_has_result(std::uint32_t instance) const {
        return client->applied_local_action_results_.find(instance) !=
            client->applied_local_action_results_.end();
    }
};

void an_owned_actors_results_are_not_the_players() {
    Arena arena(7871);
    for (int index = 0; index < 10; ++index) {
        arena.tick(nullptr, nullptr);
    }

    // The ally holds fire under instance 1 for two commits, then lets go.
    const KernelPlayerInput press = fire_input(kSharedInstance, true, true);
    const KernelPlayerInput hold = fire_input(kSharedInstance, true, false);
    const KernelPlayerInput release = fire_input(kSharedInstance, false, false);
    arena.tick(nullptr, &press);
    for (std::uint32_t index = 0; index < kCommitInterval; ++index) {
        arena.tick(nullptr, &hold);
    }
    arena.tick(nullptr, &release);
    for (int index = 0; index < 8; ++index) {
        arena.tick(nullptr, nullptr);
    }
    // It fired: the commits happened and spent its own ammunition.
    require(ammo(arena.server, arena.ally) == kMagazine - 2u);
    require(ammo(arena.server, arena.player) == kMagazine);
    // And none of it reached the player's client as a local action result.
    require(!arena.client_has_result(kSharedInstance));
    require(arena.client->local_action_results_.empty());

    // The player's own press under the same id is not taken for a resend: the
    // client queues it to send.
    arena.client->has_welcome_ = true;
    arena.client->submit_player_input(
        kPlayerPeer, fire_input(kSharedInstance, true, true));
    require(arena.client->pending_client_action_intents_.size() == 1u);
    require(arena.client->pending_client_action_intents_.front()
                .action_intent.action_instance_id == kSharedInstance);
    arena.client->pending_client_action_intents_.clear();

    // On the server it commits for the player, whose result comes back.
    arena.tick(&press, nullptr);
    for (std::uint32_t index = 0; index < kCommitInterval; ++index) {
        arena.tick(&hold, nullptr);
    }
    arena.tick(&release, nullptr);
    for (int index = 0; index < 8; ++index) {
        arena.tick(nullptr, nullptr);
    }
    require(ammo(arena.server, arena.player) == kMagazine - 2u);
    require(arena.client_has_result(kSharedInstance));
    // The newest is the release ending the hold, carrying both commits.
    require(arena.client->applied_local_action_results_.at(kSharedInstance)
                .confirmed_commit_count == 2u);
}

}  // namespace

int main() {
    an_owned_actors_results_are_not_the_players();
    std::printf("owned_actor_action_results_test: PASS\n");
    return 0;
}
