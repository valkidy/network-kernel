// King item M6 (playtest 2026-12-14): how long the king's staff slam (weapon
// 144) takes the player's control away. The design doc read its projectile's
// `stagger: 120` as 120 ticks (4 s); it is the stagger meter the hit adds, and
// the player's own stagger (1_player.yaml) is what holds them. The slam also
// knocks the player back (impulse lockout 32 ticks).
//
// Measured end to end on a dedicated server: the king's AI slams a player who
// stands at his side, and from the tick the player is staggered the test
// counts how long the player stays staggered, knocked back and airborne, and
// when a fresh fire press first spends a round. The target is 1-1.5 s.

#include <algorithm>
#include <array>
#include <cmath>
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

namespace fs = std::filesystem;
namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr KernelQuat kIdentityRotation{0.0f, 0.0f, 0.0f, 1.0f};
// Water Bubble: weapon id 0 (Ice Lance) does not select a weapon.
constexpr std::uint8_t kProbeWeapon = 17u;

fs::path catalog_root() {
    return fs::path(std::getenv("TEST_SRCDIR")) / std::getenv("TEST_WORKSPACE") / "game_server" /
        "gameplay_catalog";
}

std::vector<std::uint8_t> read_ground_scene() {
    const fs::path path = catalog_root() / "mesh_assets" / "jolt" / "plane_200x200.joltmesh";
    std::ifstream file(path, std::ios::binary);
    require(file.good());
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::uint32_t template_id_of(const gs::GameServerGameplayConfig& config, const std::string& name) {
    for (const auto& candidate : config.entity_templates) {
        if (candidate.name == name) return candidate.actor_template_id;
    }
    return 0;
}

std::uint32_t create(KernelHandle* kernel, std::uint32_t template_id, const KernelVec3& position,
                     std::uint32_t owner_peer = 0u) {
    require(template_id != 0u);
    KernelServerEntityCreateInfo create_info{};
    create_info.struct_size = sizeof(create_info);
    create_info.entity_template_id = template_id;
    create_info.position = position;
    create_info.owner_peer = owner_peer;
    create_info.rotation = kIdentityRotation;
    std::uint32_t net_id = 0;
    require(Kernel_ServerCreateEntity(kernel, &create_info, &net_id));
    require(net_id != 0u);
    return net_id;
}

std::uint32_t rounds(const KernelServerEntityState& state) {
    std::uint32_t total = 0;
    for (const std::uint16_t ammo : state.ammo) total += ammo;
    return total;
}

}  // namespace

int main() {
    gs::GameServerGameplayConfig config =
        gs::load_gameplay_config_from_catalog_file((catalog_root() / "gameplay_catalog.yaml").string());
    config.game_rules.clear();
    config.world_rule_spawns.clear();
    config.patrols.clear();
    config.preload_director_template_ids.clear();
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 30;
    kernel_config.max_events = 256;
    kernel_config.max_render_states = 128;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    require(gs::load_kernel_gameplay_catalog(kernel, config));
    const std::vector<std::uint8_t> scene = read_ground_scene();
    KernelStaticCollisionSceneConfig scene_config{};
    scene_config.struct_size = sizeof(scene_config);
    scene_config.artifact_bytes = scene.data();
    scene_config.artifact_size = static_cast<std::uint32_t>(scene.size());
    scene_config.scene_id = config.static_collision_scene.scene_id;
    scene_config.collider_id = config.static_collision_scene.collider_id;
    scene_config.collision_layer = config.static_collision_scene.collision_layer;
    require(Kernel_SetStaticCollisionScene(kernel, &scene_config));
    require(Kernel_StartDedicatedServer(kernel, 8464));
    gs::GameServer game_server(kernel, config);

    const std::uint32_t king =
        create(kernel, template_id_of(config, "gingerbread_king"), {40.0f, 0.0f, 0.0f});
    const std::uint32_t player =
        create(kernel, template_id_of(config, "player"), {37.5f, 0.0f, 0.0f}, 7u);
    KernelAgentVisionConfig vision{};
    vision.struct_size = sizeof(vision);
    vision.camp = KernelAgentCamp_PlayerSide;
    require(Kernel_ServerSetEntityVisionConfig(kernel, player, &vision));
    KernelCombatStateDefinition combat = gs::make_player_combat_state(config);
    // Armed with the probe alone, whatever the shipped default loadout is.
    combat.weapon_slot_count = 1;
    combat.active_weapon_slot = 0;
    combat.weapon_ids[0] = kProbeWeapon;
    combat.ammo[0] = config.weapons.definitions[kProbeWeapon].magazine_size;
    combat.reserve_magazines[0] = config.weapons.definitions[kProbeWeapon].reserve_magazines;
    require(Kernel_ServerSetEntityCombatState(kernel, player, &combat));
    {
        KernelWeaponMechanicsDefinition mechanics = config.weapons.definitions[kProbeWeapon];
        require(Kernel_ServerSetEntityWeaponMechanics(kernel, player, &mechanics));
    }

    const auto state_of = [&](std::uint32_t net_id) {
        KernelServerEntityState state{};
        state.struct_size = sizeof(state);
        require(Kernel_ServerGetEntityState(kernel, net_id, &state));
        return state;
    };
    std::uint32_t seq = 1;
    std::uint32_t action = 9001u;
    // Fire away from the king (so his AI is not shot), a fresh press
    // each tick: one that commits spends a round.
    const auto press_fire = [&]() {
        KernelPlayerInput input{};
        input.input_seq = seq++;
        input.aim_dir = {-1.0f, 0.0f, 0.0f};
        input.selected_weapon = kProbeWeapon;
        ++action;
        input.action_intent = KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
        input.action_input = KernelActionInput{action, 1u, 0u, 0u};
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
    };
    const auto stand = [&]() {
        KernelPlayerInput input{};
        input.input_seq = seq++;
        input.aim_dir = {-1.0f, 0.0f, 0.0f};
        input.selected_weapon = kProbeWeapon;
        require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
    };
    std::array<KernelEvent, 256> events{};
    bool staggered_event = false;
    const auto step = [&]() {
        game_server.tick(kTickSeconds);
        Kernel_Update(kernel, kTickSeconds);
        const std::uint32_t count = Kernel_PollEvents(
            kernel, events.data(), static_cast<std::uint32_t>(events.size()));
        for (std::uint32_t index = 0; index < count; ++index) {
            if (events[index].type == KernelEventType_Staggered &&
                events[index].net_id == player) {
                staggered_event = true;
            }
            game_server.handle_event(events[index]);
        }
    };

    // Settle, then prove a press fires before any hit.
    for (int tick = 0; tick < 10; ++tick) {
        stand();
        step();
    }
    const std::uint16_t full_hp = state_of(player).max_hp;
    {
        const KernelServerEntityState start = state_of(player);
        int fired_on = -1;
        for (int tick = 0; tick < 60 && fired_on < 0; ++tick) {
            const std::uint32_t before = rounds(state_of(player));
            press_fire();
            step();
            if (rounds(state_of(player)) < before) fired_on = tick;
        }
        const KernelServerEntityState after = state_of(player);
        std::printf("[slam] precheck: fired on press %d; ammo %u %u %u %u -> %u %u %u %u, "
                    "slot %u\n",
                    fired_on, start.ammo[0], start.ammo[1], start.ammo[2], start.ammo[3],
                    after.ammo[0], after.ammo[1], after.ammo[2], after.ammo[3],
                    static_cast<unsigned>(after.active_weapon_slot));
        require(fired_on >= 0);
        for (int tick = 0; tick < 30; ++tick) {
            stand();
            step();
        }
    }

    // Stand at his side until the slam lands.
    int hit_tick = -1;
    for (int tick = 0; tick < 900 && hit_tick < 0; ++tick) {
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        if (tick % 60 == 0) {
            const KernelVec3 at{state_of(king).position.x - 2.5f, 0.0f, state_of(king).position.z};
            require(Kernel_ServerSetEntityTransform(kernel, player, &at, &kIdentityRotation));
        }
        stand();
        staggered_event = false;
        const std::uint16_t hp_before = state_of(player).hp;
        step();
        const KernelServerEntityState after = state_of(player);
        if (staggered_event && hp_before - after.hp >= 50) hit_tick = tick;
    }
    require(hit_tick >= 0);

    // From the hit: how long each hold lasts, and the first press that fires.
    int staggered_ticks = 0;
    int knocked_back_ticks = 0;
    int airborne_ticks = 0;
    int fires_again = -1;
    bool was_staggered = true;
    bool was_knocked = true;
    bool was_airborne = true;
    for (int tick = 1; tick <= 150 && (fires_again < 0 || was_airborne); ++tick) {
        require(Kernel_ServerSetEntityHealth(kernel, player, full_hp));
        const std::uint32_t before = rounds(state_of(player));
        press_fire();
        step();
        const KernelServerEntityState now = state_of(player);
        was_staggered = was_staggered && (now.visual_flags & KERNEL_VISUAL_FLAG_STAGGERED) != 0u;
        was_knocked = was_knocked && (now.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) != 0u;
        was_airborne = was_airborne && (now.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) == 0u;
        if (was_staggered) staggered_ticks = tick;
        if (was_knocked) knocked_back_ticks = tick;
        if (was_airborne) airborne_ticks = tick;
        if (fires_again < 0 && rounds(now) < before) fires_again = tick;
    }
    std::printf(
        "[slam] after the hit: staggered %d ticks (%.2f s), knocked back %d (%.2f s), "
        "airborne %d (%.2f s), fires again on tick %d (%.2f s)\n",
        staggered_ticks, staggered_ticks * kTickSeconds,
        knocked_back_ticks, knocked_back_ticks * kTickSeconds,
        airborne_ticks, airborne_ticks * kTickSeconds,
        fires_again, fires_again * kTickSeconds);
    require(fires_again > 0);
    // M6: control back within 1.5 s.
    const int control_back = std::max({staggered_ticks, knocked_back_ticks, airborne_ticks, fires_again});
    require(control_back * kTickSeconds <= 1.5f);

    Kernel_Destroy(kernel);
    std::printf("king_staff_slam_stun_test passed\n");
    return 0;
}
