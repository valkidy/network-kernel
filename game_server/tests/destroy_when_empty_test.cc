// WA3 (2026-12-26): what a weapon spends, and the ones that break.
//
// A weapon marked destroy_when_empty -- every group 2 staff -- is destroyed
// once its last round is cast and that cast is over. A demo's
// unlimited_reserve passes it over and an mp potion does nothing to it; every
// other weapon keeps both. Run on a listen host, the shipped catalog and the
// real GameServer: the host is the one kernel that both predicts and decides.

#include <algorithm>
#include <cmath>
#include <set>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/src/game_server.h"
#include "game_server/src/gameplay_config.h"
#include "kernel/public/kernel_api.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) {
        return;
    }
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;

std::filesystem::path catalog_root() {
    const char* test_srcdir = std::getenv("TEST_SRCDIR");
    const char* test_workspace = std::getenv("TEST_WORKSPACE");
    require(test_srcdir != nullptr);
    require(test_workspace != nullptr);
    return std::filesystem::path(test_srcdir) / test_workspace / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_ground_scene() {
    const std::filesystem::path path =
        catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t item_id(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const gs::ItemTemplateConfig& item : config.item_templates) {
        if (item.name == name) return item.definition.item_template_id;
    }
    require(false);
    return 0;
}

constexpr std::uint8_t kIceLance = 0;
constexpr std::uint8_t kMeteor = 14;
constexpr std::uint8_t kFireBall = 25;
constexpr std::uint8_t kLightning = 26;
constexpr std::uint8_t kTornado = 29;
constexpr std::uint8_t kJump = 30;
constexpr std::uint8_t kTeleport = 31;
constexpr std::uint8_t kLesserMeteor = 32;
constexpr std::uint8_t kLesserLightning = 33;
constexpr std::uint16_t kNoPress = 0xffffu;

struct Host {
    KernelHandle* kernel = nullptr;
    gs::GameServer* server = nullptr;
    std::uint32_t player = 0;
    std::uint32_t peer = 0;
    KernelInventoryContainerId weapons = 0;
    KernelInventoryContainerId items = 0;
    std::uint32_t next_seq = 1;
    std::uint32_t next_action = 5000;
    std::uint64_t next_request = 1;
    KernelVec3 aim{1.0f, -0.07f, 0.0f};
    std::uint8_t last_reason = 0;
    std::array<KernelEvent, 4096> events{};

    void step(std::uint8_t weapon, std::uint32_t action = 0, std::uint16_t press = kNoPress,
              bool held = false) {
        KernelPlayerInput input{};
        input.input_seq = next_seq++;
        input.client_action_time_us = static_cast<std::uint64_t>(input.input_seq) * 33333u;
        input.aim_dir = aim;
        input.selected_weapon = weapon;
        if (press != kNoPress) input.action_intent = KernelActionIntent{action, press, 0u, 0u};
        if (action != 0u) {
            input.action_input =
                KernelActionInput{action, static_cast<std::uint8_t>(held ? 1u : 0u), 0u, 0u};
        }
        Kernel_SubmitPlayerInput(kernel, peer, &input);
        Kernel_Update(kernel, kTick);
        const std::uint32_t n = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t i = 0; i < n; ++i) server->handle_event(events[i]);
        server->tick(kTick);
        KernelLocalActionResult results[8]{};
        const std::uint32_t count = Kernel_PollLocalActionResults(kernel, results, 8u);
        for (std::uint32_t i = 0; i < count; ++i) {
            if (results[i].result != KernelLocalActionResultType_Accepted) {
                last_reason = results[i].reason;
            }
        }
    }
    void idle(std::uint8_t weapon, int ticks) {
        for (int index = 0; index < ticks; ++index) step(weapon);
    }

    KernelServerEntityState me() {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, player, &state));
        return state;
    }
    KernelItemInstanceView item(KernelItemInstanceId id) {
        KernelItemInstanceView view{};
        view.struct_size = sizeof(view);
        require(Kernel_GetItemInstance(kernel, id, &view));
        return view;
    }
    std::vector<std::uint32_t> loadout() {
        const KernelServerEntityState state = me();
        return {state.weapon_ids, state.weapon_ids + state.weapon_slot_count};
    }
    bool has(std::uint32_t weapon) {
        const std::vector<std::uint32_t> held = loadout();
        return std::count(held.begin(), held.end(), weapon) != 0;
    }
    // {magazine, reserve} of a weapon in the loadout.
    std::pair<int, int> left(std::uint32_t weapon) {
        const KernelServerEntityState state = me();
        for (std::uint32_t slot = 0; slot < state.weapon_slot_count; ++slot) {
            if (state.weapon_ids[slot] == weapon) {
                return {state.ammo[slot], state.reserve_magazines[slot]};
            }
        }
        return {-1, -1};
    }
    int in_hand() {
        KernelLocalWeaponState state{};
        state.struct_size = sizeof(state);
        return Kernel_GetLocalWeaponState(kernel, &state) ? static_cast<int>(state.weapon_id) : -1;
    }
    int server_hand() {
        const KernelServerEntityState state = me();
        return state.active_weapon_slot < state.weapon_slot_count
            ? static_cast<int>(state.weapon_ids[state.active_weapon_slot]) : -1;
    }
    std::uint8_t drawn_phase() {
        std::vector<RenderEntityState> states(512);
        const std::uint32_t count = Kernel_GetRenderStates(
            kernel, states.data(), static_cast<std::uint32_t>(states.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            if (states[index].net_id == player) return states[index].action.phase;
        }
        require(false);
        return 0;
    }
    std::uint8_t drawn_in_hand() {
        std::vector<RenderEntityState> states(512);
        const std::uint32_t count = Kernel_GetRenderStates(
            kernel, states.data(), static_cast<std::uint32_t>(states.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            if (states[index].net_id == player) return states[index].held_weapon_id;
        }
        require(false);
        return 0;
    }
    std::set<std::uint32_t> of_type(std::uint16_t type, std::uint32_t item_template = 0) {
        std::vector<KernelServerEntityState> states(1024);
        for (KernelServerEntityState& state : states) state.struct_size = sizeof(state);
        const std::uint32_t count = Kernel_ServerQueryEntities(
            kernel, type, states.data(), static_cast<std::uint32_t>(states.size()));
        std::set<std::uint32_t> found;
        for (std::uint32_t index = 0; index < count; ++index) {
            if (type == KernelEntityType_Projectile && states[index].owner_peer != peer) continue;
            if (item_template == 0u || states[index].item_template_id == item_template) {
                found.insert(states[index].net_id);
            }
        }
        return found;
    }

    KernelItemInstanceId give(std::uint32_t item_template, bool weapon = true,
                              std::uint32_t quantity = 1) {
        KernelItemInstanceId id = 0;
        require(Kernel_ServerCreateInventoryItem(
            kernel, item_template, quantity, weapon ? weapons : items, &id));
        return id;
    }
    void arm(const std::vector<std::uint32_t>& item_templates) {
        require(Kernel_ServerClearInventoryContainer(kernel, weapons));
        for (const std::uint32_t item_template : item_templates) give(item_template);
        idle(kIceLance, 12);
    }
    KernelGameplayRequestOutcome request(std::uint8_t action, KernelItemInstanceId id,
                                         std::uint32_t target = 0, KernelVec3 at = {}) {
        KernelGameplayRequest ask{};
        ask.struct_size = sizeof(ask);
        ask.requester_peer = peer;
        ask.request_id = next_request++;
        ask.instigator_net_id = player;
        ask.domain_action = action;
        ask.selected_item_instance_id = id;
        ask.target_net_id = target;
        ask.requested_quantity = 1u;
        ask.placement_position = at;
        require(Kernel_SubmitGameplayRequest(kernel, &ask));
        KernelGameplayRequestOutcome outcome{};
        outcome.struct_size = sizeof(outcome);
        require(Kernel_PollGameplayRequestOutcomes(kernel, &outcome, 1) == 1u);
        if (outcome.status != KernelGameplayRequestStatus_Committed) {
            std::fprintf(stderr, "request action=%u rejected reason=%u\n",
                         action, outcome.rejection_reason);
        }
        return outcome;
    }
    KernelVec3 beside() {
        const KernelVec3 at = me().position;
        return KernelVec3{at.x, at.y + 0.1f, at.z + 1.0f};
    }
    // Back to the middle: a shockwave or a tornado may have moved it.
    void recentre() {
        const KernelVec3 start{0.0f, 0.5f, 0.0f};
        const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
        require(Kernel_ServerSetEntityTransform(kernel, player, &start, &facing));
        require(Kernel_ServerSetEntityHealth(kernel, player, 1000u));
    }

    // Charges and lets go; returns on the tick the round is spent, or fails.
    void cast(std::uint8_t weapon) {
        const int before = left(weapon).first;
        require(before > 0);
        const std::uint32_t action = next_action++;
        // Past the longest charge: Meteor Storm's is 75.
        const int charge = weapon == kMeteor || weapon == kLesserMeteor ? 85 : 50;
        for (int index = 0; index < charge; ++index) {
            step(weapon, action, index == 0 ? KernelActionBinding_PrimaryFire : kNoPress, true);
        }
        require(left(weapon).first == before);
        for (int index = 0; index < 8; ++index) {
            step(weapon, action, kNoPress, false);
            if (left(weapon).first != before) return;
        }
        std::fprintf(stderr, "cast of %u refused: reason %u\n", weapon, last_reason);
        require(false);
    }
    void reload(std::uint8_t weapon) {
        idle(weapon, 20);
        const int reserve = left(weapon).second;
        step(weapon, next_action++, KernelActionBinding_Reload, false);
        for (int index = 0; index < 700 && left(weapon).first == 0; ++index) {
            // The level's agents find it in the minutes this takes.
            require(Kernel_ServerSetEntityHealth(kernel, player, 1000u));
            step(weapon);
        }
        if (left(weapon) != std::make_pair(1, reserve - 1)) {
            std::fprintf(stderr, "reload of %u: %d+%d after %d, reason %u\n", weapon,
                         left(weapon).first, left(weapon).second, reserve, last_reason);
            require(false);
        }
        recentre();
        idle(weapon, 5);
    }
    // Down to the last round, still unfired.
    void to_last_round(std::uint8_t weapon) {
        while (left(weapon).second > 0) {
            cast(weapon);
            reload(weapon);
        }
        require(left(weapon) == std::make_pair(1, 0));
    }
};

void catalog_rules(const gs::GameServerGameplayConfig& plain,
                   const gs::GameServerGameplayConfig& demo) {
    int breaking = 0;
    for (std::size_t id = 0; id < plain.weapons.definitions.size(); ++id) {
        if (!plain.weapons.configured[id] || !plain.weapons.has_category[id]) continue;
        // Group 2 is the one that breaks, all of it and nothing else (D4).
        const bool breaks = plain.weapons.categories[id] == 2u;
        require(plain.weapons.destroy_when_empty[id] == breaks);
        breaking += breaks ? 1 : 0;
        // The demo's bottomless reserve is for the rest.
        require(demo.weapons.definitions[id].reserve_magazines ==
                (breaks ? plain.weapons.definitions[id].reserve_magazines : 65535u));
    }
    require(breaking >= 5);
    // The camp (219) offers the lesser two, two casts each, in place of the full
    // ones; Tornado is the level's to give (WA7).
    for (const std::uint8_t id : {kLesserMeteor, kLesserLightning}) {
        require(plain.weapons.definitions[id].magazine_size == 1u);
        require(plain.weapons.definitions[id].reserve_magazines == 1u);
    }
    const auto camp = std::find_if(
        plain.entity_templates.begin(), plain.entity_templates.end(),
        [](const gs::EntityTemplateConfig& candidate) { return candidate.name == "initial_camp"; });
    require(camp != plain.entity_templates.end());
    std::set<std::uint32_t> offered;
    for (const auto& option : camp->loadout_weapon_options) offered.insert(option.item_template_id);
    for (const char* name : {"meteor_storm", "call_lightning", "tornado"}) {
        require(offered.count(item_id(plain, std::string("stateful_weapon_") + name)) == 0u);
    }
    for (const char* name : {"lesser_meteor_storm", "lesser_call_lightning", "jump", "teleport"}) {
        require(offered.count(item_id(plain, std::string("stateful_weapon_") + name)) == 1u);
    }
    require(offered.size() == 12u);
    for (const gs::GameServerGameplayConfig* config : {&plain, &demo}) {
        for (const gs::ItemTemplateConfig& item : config->item_templates) {
            if (item.definition.is_weapon == 0u) continue;
            const std::uint8_t id = item.definition.weapon_id;
            require((item.definition.use_policy.destroy_when_empty != 0u) ==
                    config->weapons.destroy_when_empty[id]);
        }
    }
}

// A listen host on the test's flat ground, its player standing in the middle.
Host open_host(const gs::GameServerGameplayConfig& config, std::uint16_t port) {
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_ListenServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 4096;
    kernel_config.max_render_states = 512;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartListenServer(kernel, port));
    KernelLocalPlayerInfo local{};
    require(Kernel_GetLocalPlayerInfo(kernel, &local));
    Host host{kernel, new gs::GameServer(kernel, config), local.player_net_id, local.peer_id};
    for (int index = 0; index < 30; ++index) host.step(kIceLance);
    // Onto this test's ground; the level's own spawn is past its edge.
    const KernelVec3 start{0.0f, 0.5f, 0.0f};
    const KernelQuat facing{0.0f, 0.0f, 0.0f, 1.0f};
    require(Kernel_ServerSetEntityTransform(kernel, host.player, &start, &facing));
    for (int index = 0; index < 10; ++index) host.step(kIceLance);

    KernelInventoryContainerView owned[4]{};
    for (KernelInventoryContainerView& view : owned) view.struct_size = sizeof(view);
    const std::uint32_t count =
        Kernel_CopyOwnedInventoryContainers(kernel, host.player, owned, 4u);
    for (std::uint32_t index = 0; index < count; ++index) {
        if (owned[index].container_kind == KernelInventoryContainerKind_Weapons) {
            host.weapons = owned[index].inventory_container_id;
        } else {
            host.items = owned[index].inventory_container_id;
        }
    }
    require(host.weapons != 0u);
    require(host.items != 0u);
    return host;
}

void close_host(Host* host) {
    Kernel_Destroy(host->kernel);
    delete host->server;
}

// Kills the player and waits out the respawn, asking for no weapon, so what
// the respawn put in hand is still there.
void die_and_respawn(const gs::GameServerGameplayConfig& config, Host* host) {
    require(Kernel_ServerSetEntityHealth(host->kernel, host->player, 0u));
    KernelEvent died{};
    died.type = KernelEventType_EntityDied;
    died.net_id = host->player;
    host->server->handle_event(died);
    host->idle(KERNEL_HELD_WEAPON_NONE, static_cast<int>(std::lround(
        config.player.respawn.delay_seconds * 30.0f)) + 5);
    require(host->me().hp != 0u);
}

// The demo camp's (scene 15) own loadout, bottomless reserves and all: its
// Lesser Meteor Storm still has two casts and breaks, sits beside a full
// Meteor Storm, and is back whole after a death, with Ice Lance in hand.
void demo_respawn(const gs::GameServerGameplayConfig& demo) {
    Host host = open_host(demo, 8145);
    const std::vector<std::uint32_t> issued{kIceLance, kFireBall, kLesserMeteor, kJump, kTeleport};
    require(host.loadout() == issued);
    require(host.server_hand() == kIceLance && host.in_hand() == kIceLance);
    require(host.left(kLesserMeteor) == std::make_pair(1, 1));
    require(host.left(kFireBall).second == 65535);

    KernelItemInstanceId full = 0;
    std::uint32_t prop = 0;
    const KernelVec3 at = host.beside();
    require(Kernel_ServerCreateWorldItem(
        host.kernel, item_id(demo, "stateful_weapon_meteor_storm"), 1u, &at, &full, &prop));
    host.idle(kIceLance, 3);
    require(host.request(KernelDomainAction_Pickup, full, prop).status ==
            KernelGameplayRequestStatus_Committed);
    require(host.has(kMeteor) && host.has(kLesserMeteor));
    require(host.left(kMeteor) == std::make_pair(1, 3));

    host.idle(kLesserMeteor, 5);
    host.cast(kLesserMeteor);
    host.reload(kLesserMeteor);
    require(host.left(kLesserMeteor) == std::make_pair(1, 0));
    host.cast(kLesserMeteor);
    host.idle(kLesserMeteor, 25);
    require(!host.has(kLesserMeteor) && host.has(kMeteor));
    // The first weapon left that is no support staff.
    require(host.server_hand() == kIceLance);
    host.idle(kIceLance, 120);

    // As an altar's would be: it stays where its owner died.
    require(Kernel_ServerSetItemDropTag(host.kernel, full, KERNEL_DROP_TAG_MAP_WEAPON));
    die_and_respawn(demo, &host);
    require(host.loadout() == issued);
    require(host.server_hand() == kIceLance);
    require(host.left(kLesserMeteor) == std::make_pair(1, 1));

    // One cast in, a death tops it up to two again.
    host.recentre();
    host.idle(kLesserMeteor, 90);
    host.cast(kLesserMeteor);
    host.idle(kLesserMeteor, 120);
    require(host.left(kLesserMeteor).second <= 1 && host.left(kLesserMeteor).first == 0);
    die_and_respawn(demo, &host);
    require(host.loadout() == issued);
    require(host.server_hand() == kIceLance);
    require(host.left(kLesserMeteor) == std::make_pair(1, 1));
    close_host(&host);
}

}  // namespace

int main() {
    const gs::GameServerGameplayConfig demo = gs::default_game_server_gameplay_config(15);
    gs::GameServerGameplayConfig config = gs::default_game_server_gameplay_config(100);
    catalog_rules(config, demo);
    // The default loadout carries one that breaks, for the respawn below.
    for (gs::EntityTemplateConfig& candidate : config.entity_templates) {
        if (candidate.name != "player") continue;
        candidate.weapon_ids = {};
        candidate.weapon_ids[0] = kJump;
        candidate.weapon_ids[1] = kIceLance;
        candidate.weapon_ids[2] = kLightning;
        candidate.weapon_slot_count = 3u;
    }
    for (gs::ActorTemplateConfig& candidate : config.actor_templates) {
        if (candidate.name != "player") continue;
        candidate.weapon_ids = {};
        candidate.weapon_ids[0] = kJump;
        candidate.weapon_ids[1] = kIceLance;
        candidate.weapon_ids[2] = kLightning;
        candidate.weapon_slot_count = 3u;
    }
    const std::uint32_t lance_item = item_id(config, "stateful_weapon_ice_lance");
    const std::uint32_t fire_ball_item = item_id(config, "stateful_weapon_fire_ball");
    const std::uint32_t lightning_item = item_id(config, "stateful_weapon_call_lightning");
    const std::uint32_t tornado_item = item_id(config, "stateful_weapon_tornado");
    const std::uint32_t mp_potion = item_id(config, "fungible_mp_potion");
    Host host = open_host(config, 8144);
    KernelHandle* kernel = host.kernel;
    require(Kernel_ServerClearInventoryContainer(kernel, host.items));
    require(host.loadout() == (std::vector<std::uint32_t>{kJump, kIceLance, kLightning}));
    host.arm({lance_item, lightning_item});

    // --- Casts that do not happen spend nothing and break nothing ---
    host.to_last_round(kLightning);
    {
        // Let go early.
        const std::uint32_t action = host.next_action++;
        for (int index = 0; index < 20; ++index) {
            host.step(kLightning, action, index == 0 ? KernelActionBinding_PrimaryFire : kNoPress, true);
        }
        for (int index = 0; index < 25; ++index) host.step(kLightning, action, kNoPress, false);
        require(host.last_reason == KernelLocalActionResultReason_Cancelled);
        require(host.left(kLightning) == std::make_pair(1, 0));
        // Charged, but at the sky: refused at the release.
        const std::uint32_t sky = host.next_action++;
        const KernelVec3 aim = host.aim;
        host.aim = KernelVec3{0.0f, 1.0f, 0.0f};
        for (int index = 0; index < 50; ++index) {
            host.step(kLightning, sky, index == 0 ? KernelActionBinding_PrimaryFire : kNoPress, true);
        }
        for (int index = 0; index < 25; ++index) host.step(kLightning, sky, kNoPress, false);
        host.aim = aim;
        require(host.last_reason == KernelLocalActionResultReason_EffectFailed);
        require(host.left(kLightning) == std::make_pair(1, 0));
        // Interrupted while charging: the item takes the hands.
        const KernelItemInstanceId potion = host.give(item_id(config, "fungible_potion"), false);
        require(Kernel_ServerSetEntityHealth(kernel, host.player, 500u));
        const std::uint32_t broken_off = host.next_action++;
        for (int index = 0; index < 20; ++index) {
            host.step(kLightning, broken_off, index == 0 ? KernelActionBinding_PrimaryFire : kNoPress, true);
        }
        require(host.request(KernelDomainAction_Consume, potion, host.player).status ==
                KernelGameplayRequestStatus_Committed);
        host.idle(kLightning, 25);
        require(host.last_reason == KernelLocalActionResultReason_ItemAction);
        require(host.left(kLightning) == std::make_pair(1, 0));
    }

    // --- An mp potion does nothing for it, and is not spent ---
    const KernelItemInstanceId potions = host.give(mp_potion, false, 3u);
    require(host.in_hand() == kLightning);
    {
        const KernelGameplayRequestOutcome refused =
            host.request(KernelDomainAction_Consume, potions);
        require(refused.status == KernelGameplayRequestStatus_Rejected);
        require(refused.rejection_reason == KernelGameplayRequestRejection_GraphRejected);
        host.idle(kLightning, 5);
        require(host.left(kLightning) == std::make_pair(1, 0));
        require(host.item(potions).quantity == 3u);
    }

    // --- The last cast: the staff stays through the recovery, then goes ---
    // A magazine half used on the lance first, then away longer than its
    // reload: it has to come out full, as it does from a switch.
    {
        const std::uint32_t burst = host.next_action++;
        for (int index = 0; index < 12; ++index) {
            host.step(kIceLance, burst, index == 0 ? KernelActionBinding_PrimaryFire : kNoPress, true);
        }
        for (int index = 0; index < 10; ++index) host.step(kIceLance, burst, kNoPress, false);
    }
    const std::pair<int, int> lance_away = host.left(kIceLance);
    const int lance_full = config.weapons.definitions[kIceLance].magazine_size;
    require(lance_away.first < lance_full);
    host.idle(kLightning, 40);
    require(host.left(kIceLance) == lance_away);
    {
        const std::set<std::uint32_t> old_shots = host.of_type(KernelEntityType_Projectile);
        host.cast(kLightning);
        require(host.left(kLightning) == std::make_pair(0, 0));
        require(host.has(kLightning));
        int stayed = 0;
        std::vector<int> hands;
        std::vector<int> drawn;
        std::set<std::uint32_t> shots;
        int gone_at_shots = 0;
        // The client goes on naming the staff for 8 ticks after it is gone,
        // as one a round trip away would, then follows the inventory.
        int since_gone = 0;
        for (int index = 0; index < 150; ++index) {
            host.step(since_gone > 8 ? kIceLance : kLightning);
            const bool has = host.has(kLightning);
            stayed += has ? 1 : 0;
            since_gone += has ? 0 : 1;
            if (hands.empty() || hands.back() != host.in_hand()) hands.push_back(host.in_hand());
            const int now_drawn = host.drawn_in_hand();
            if (drawn.empty() || drawn.back() != now_drawn) drawn.push_back(now_drawn);
            for (const std::uint32_t id : host.of_type(KernelEntityType_Projectile)) {
                if (old_shots.count(id) == 0u) shots.insert(id);
            }
            if (since_gone == 1) gone_at_shots = static_cast<int>(shots.size());
        }
        std::printf("last cast: staff stayed %d ticks, %d projectiles before it went, %zu in all\n",
                    stayed, gone_at_shots, shots.size());
        // call_lightning_cast recovers for 15 ticks.
        require(stayed >= 13 && stayed <= 16);
        // One change of hands, to the first weapon left, and never back.
        require(hands == (std::vector<int>{kLightning, kIceLance}));
        require(drawn == hands);
        // The volley came after: at least its 24 strikes.
        require(gone_at_shots <= 2);
        require(shots.size() >= 24u);
    }
    require(host.loadout() == (std::vector<std::uint32_t>{kIceLance}));
    require(host.left(kIceLance) == std::make_pair(lance_full, lance_away.second - 1));
    require(host.of_type(KernelEntityType_Prop, lightning_item).empty());
    // The control for the potion: the lance takes it.
    require(host.request(KernelDomainAction_Consume, potions).status ==
            KernelGameplayRequestStatus_Committed);
    host.idle(kIceLance, 3);
    require(host.item(potions).quantity == 2u);

    // --- Another of the same kind is taken as new; dropped, it keeps count ---
    host.recentre();
    host.idle(kIceLance, 5);
    KernelItemInstanceId second = 0;
    {
        std::uint32_t prop = 0;
        const KernelVec3 at = host.beside();
        require(Kernel_ServerCreateWorldItem(kernel, lightning_item, 1u, &at, &second, &prop));
        host.idle(kIceLance, 3);
        require(host.request(KernelDomainAction_Pickup, second, prop).status ==
                KernelGameplayRequestStatus_Committed);
        require(host.left(kLightning) == std::make_pair(1, 3));
        host.idle(kLightning, 5);
        host.cast(kLightning);
        host.reload(kLightning);
        host.cast(kLightning);
        host.idle(kLightning, 30);
        require(host.left(kLightning) == std::make_pair(0, 2));
        host.recentre();
        host.idle(kLightning, 5);
        require(host.request(KernelDomainAction_Place, second, 0u, host.beside()).status ==
                KernelGameplayRequestStatus_Committed);
        host.idle(kIceLance, 10);
        require(!host.has(kLightning));
        require(host.request(KernelDomainAction_Pickup, second,
                             host.item(second).prop_entity_id).status ==
                KernelGameplayRequestStatus_Committed);
        require(host.left(kLightning) == std::make_pair(0, 2));
    }

    // --- Dropped during its last cast's recovery: gone, not on the ground ---
    host.idle(kLightning, 5);
    host.reload(kLightning);
    host.to_last_round(kLightning);
    host.cast(kLightning);
    require(host.has(kLightning));
    require(host.request(KernelDomainAction_Place, second, 0u, host.beside()).status ==
            KernelGameplayRequestStatus_Rejected);
    require(!host.has(kLightning));
    require(host.item(second).residency == KernelItemResidency_Terminal);
    host.idle(kIceLance, 120);
    require(host.of_type(KernelEntityType_Prop, lightning_item).empty());

    // --- Picking its like up during that recovery is not refused as a second ---
    host.recentre();
    host.arm({lance_item, lightning_item});
    host.to_last_round(kLightning);
    {
        KernelItemInstanceId third = 0;
        std::uint32_t prop = 0;
        const KernelVec3 at = host.beside();
        require(Kernel_ServerCreateWorldItem(kernel, lightning_item, 1u, &at, &third, &prop));
        host.idle(kLightning, 3);
        host.cast(kLightning);
        require(host.request(KernelDomainAction_Pickup, third, prop).status ==
                KernelGameplayRequestStatus_Committed);
        require(host.left(kLightning) == std::make_pair(1, 3));
        host.idle(kIceLance, 120);
        require(host.left(kLightning) == std::make_pair(1, 3));
    }

    // --- The camp's lesser staffs: beside the full ones, gone after two casts ---
    host.recentre();
    host.arm({lance_item, item_id(config, "stateful_weapon_meteor_storm"), lightning_item,
              item_id(config, "stateful_weapon_lesser_meteor_storm"),
              item_id(config, "stateful_weapon_lesser_call_lightning")});
    require(host.loadout() == (std::vector<std::uint32_t>{
        kIceLance, kMeteor, kLightning, kLesserMeteor, kLesserLightning}));
    for (const std::uint8_t lesser : {kLesserMeteor, kLesserLightning}) {
        host.idle(lesser, 5);
        require(host.left(lesser) == std::make_pair(1, 1));
        host.cast(lesser);
        host.reload(lesser);
        require(host.left(lesser) == std::make_pair(1, 0));
        host.cast(lesser);
        host.idle(lesser, 25);
        require(!host.has(lesser));
        host.idle(kIceLance, 120);
        host.recentre();
    }
    require(host.loadout() == (std::vector<std::uint32_t>{kIceLance, kMeteor, kLightning}));
    require(host.left(kMeteor) == std::make_pair(1, 3));
    require(host.left(kLightning) == std::make_pair(1, 3));

    // --- What comes to hand is never a support staff while another is held ---
    const std::uint32_t jump_item = item_id(config, "stateful_weapon_jump");
    const std::uint32_t teleport_item = item_id(config, "stateful_weapon_teleport");
    const std::uint32_t meteor_item = item_id(config, "stateful_weapon_meteor_storm");
    struct Fallback {
        std::vector<std::uint32_t> items;
        std::uint8_t breaks;
        int next;
    };
    const Fallback fallbacks[] = {
        {{meteor_item, jump_item, lance_item}, kMeteor, kIceLance},
        {{meteor_item, jump_item}, kMeteor, kJump},
        {{jump_item, lightning_item, teleport_item, lance_item}, kLightning, kIceLance},
        // Only support staffs left: the first of them.
        {{jump_item, lightning_item, teleport_item}, kLightning, kJump},
    };
    for (const Fallback& fallback : fallbacks) {
        host.recentre();
        host.arm(fallback.items);
        host.idle(fallback.breaks, 5);
        host.to_last_round(fallback.breaks);
        host.cast(fallback.breaks);
        std::vector<int> hands;
        std::vector<int> drawn;
        int drawn_late = 0;
        for (int index = 0; index < 40; ++index) {
            host.step(fallback.breaks);
            if (hands.empty() || hands.back() != host.server_hand()) {
                hands.push_back(host.server_hand());
            }
            // The host's own weapon is its authority's, every tick; the drawn
            // one comes with the snapshot, 15 a second.
            require(host.in_hand() == host.server_hand());
            const int now_drawn = host.drawn_in_hand();
            if (drawn.empty() || drawn.back() != now_drawn) drawn.push_back(now_drawn);
            drawn_late += now_drawn != host.server_hand() ? 1 : 0;
        }
        require(!host.has(fallback.breaks));
        require(hands == (std::vector<int>{fallback.breaks, fallback.next}));
        require(drawn == hands);
        require(drawn_late <= 2);
        host.recentre();
        host.idle(static_cast<std::uint8_t>(fallback.next), 100);
        if (fallback.next == kIceLance) {
            // Its own prediction is in step too: a shot shows from its press on.
            const std::uint32_t action = host.next_action++;
            const int before = host.left(kIceLance).first;
            for (int index = 0; index < 12; ++index) {
                host.step(kIceLance, action,
                          index == 0 ? KernelActionBinding_PrimaryFire : kNoPress, true);
                require(host.drawn_phase() != KernelActionPhase_None);
                require(host.in_hand() == kIceLance && host.server_hand() == kIceLance);
            }
            require(host.left(kIceLance).first < before);
            host.step(kIceLance, action, kNoPress, false);
            host.idle(kIceLance, 10);
        }
    }
    // A loadout handed out anew starts with its first weapon, whatever it is:
    // nothing left the hand.
    require(Kernel_ServerClearInventoryContainer(kernel, host.weapons));
    host.give(jump_item);
    host.give(lance_item);
    require(host.server_hand() == kJump);
    // Swapped out of a full loadout: the new one is in its slot, and in hand
    // at once, though the client still names the old one.
    host.recentre();
    host.arm({jump_item, lance_item, fire_ball_item, lightning_item, meteor_item, teleport_item,
              item_id(config, "stateful_weapon_water_bubble"),
              item_id(config, "stateful_weapon_ice_spike")});
    host.idle(kFireBall, 5);
    require(host.loadout().size() == KERNEL_MAX_WEAPON_SLOTS);
    {
        KernelItemInstanceId gust = 0;
        std::uint32_t prop = 0;
        const KernelVec3 at = host.beside();
        require(Kernel_ServerCreateWorldItem(kernel, tornado_item, 1u, &at, &gust, &prop));
        host.idle(kFireBall, 3);
        require(host.request(KernelDomainAction_Pickup, gust, prop, host.beside()).status ==
                KernelGameplayRequestStatus_Committed);
        require(!host.has(kFireBall) && host.has(kTornado));
        for (int index = 0; index < 8; ++index) {
            require(host.server_hand() == kTornado);
            require(host.in_hand() == kTornado);
            host.step(kFireBall);
        }
        for (const std::uint32_t left_behind :
             host.of_type(KernelEntityType_Prop, fire_ball_item)) {
            require(Kernel_ServerDestroyEntity(kernel, left_behind,
                                               KernelDespawnReason_Destroyed));
        }
    }
    // The same for one put down: a client cannot tell it from one that broke.
    host.recentre();
    host.arm({jump_item, lance_item});
    const KernelItemInstanceId ball_down = host.give(fire_ball_item);
    host.idle(kFireBall, 5);
    require(host.in_hand() == kFireBall);
    // Behind, clear of the pickups below.
    const KernelVec3 behind{host.beside().x - 1.0f, host.beside().y, host.beside().z - 3.0f};
    require(host.request(KernelDomainAction_Place, ball_down, 0u, behind).status ==
            KernelGameplayRequestStatus_Committed);
    host.idle(kFireBall, 3);
    require(host.in_hand() == kIceLance);

    // --- The only weapon: unarmed after, and armed again by a pickup ---
    // The gust it threw still raises its tornado.
    host.recentre();
    host.arm({tornado_item});
    host.idle(kTornado, 5);
    host.to_last_round(kTornado);
    {
        const KernelVec3 aim = host.aim;
        host.aim = KernelVec3{1.0f, 0.6f, 0.0f};
        host.cast(kTornado);
        // The gust is in the air when the staff goes, and what it turns into
        // comes after.
        const std::set<std::uint32_t> gust = host.of_type(KernelEntityType_Projectile);
        require(gust.size() == 1u);
        bool flying_after = false;
        bool tornado_after = false;
        for (int index = 0; index < 200; ++index) {
            host.step(kTornado);
            if (host.has(kTornado)) continue;
            for (const std::uint32_t id : host.of_type(KernelEntityType_Projectile)) {
                flying_after = flying_after || gust.count(id) != 0u;
                tornado_after = tornado_after || gust.count(id) == 0u;
            }
        }
        host.aim = aim;
        require(flying_after);
        require(tornado_after);
    }
    require(host.loadout().empty());
    require(host.in_hand() == -1);
    require(host.drawn_in_hand() == KERNEL_HELD_WEAPON_NONE);
    host.recentre();
    host.idle(KERNEL_HELD_WEAPON_NONE, 5);
    {
        KernelItemInstanceId ball = 0;
        std::uint32_t prop = 0;
        const KernelVec3 at = host.beside();
        require(Kernel_ServerCreateWorldItem(kernel, fire_ball_item, 1u, &at, &ball, &prop));
        host.idle(KERNEL_HELD_WEAPON_NONE, 3);
        require(host.request(KernelDomainAction_Pickup, ball, prop).status ==
                KernelGameplayRequestStatus_Committed);
        host.idle(kFireBall, 5);
        require(host.in_hand() == kFireBall);
        // Not marked: emptied, it stays.
        require(config.weapons.destroy_when_empty[kFireBall] == false);
    }

    // --- Death (D2): the loadout's comes back whole; an altar's does not ---
    host.arm({lance_item, lightning_item});
    host.to_last_round(kLightning);
    host.cast(kLightning);
    host.idle(kIceLance, 120);
    require(!host.has(kLightning));
    const KernelItemInstanceId altar = host.give(tornado_item);
    require(Kernel_ServerSetItemDropTag(kernel, altar, KERNEL_DROP_TAG_MAP_WEAPON));
    host.recentre();
    host.idle(kTornado, 5);
    host.to_last_round(kTornado);
    host.cast(kTornado);
    // It dies inside the recovery: nothing empty is left on the ground.
    require(host.has(kTornado));
    die_and_respawn(config, &host);
    require(host.loadout() == (std::vector<std::uint32_t>{kJump, kIceLance, kLightning}));
    require(host.server_hand() == kJump);
    require(host.left(kLightning) == std::make_pair(1, 3));
    require(host.item(altar).residency == KernelItemResidency_Terminal);
    require(host.of_type(KernelEntityType_Prop, tornado_item).empty());

    close_host(&host);
    demo_respawn(demo);
    std::puts("destroy_when_empty_test passed");
    return 0;
}
