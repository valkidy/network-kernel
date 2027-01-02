// gingerbread_mount (48), riderless, on its own test map (scene 106): its game
// rule, its navmesh, the real AgentRuntimeManager and the shipped catalog.
//
//   A  one comes for the first player, circles a player who stands there, and
//      charges from the loop: 45 hp a hit, never from nearer than 10 m;
//   B  its body boxes point the way it runs, head first;
//   C  shot, it staggers at 200, stands still for it, and is not pushed;
//   D  killed, two more come, and they get about without passing through
//      each other.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "kernel/public/kernel_api.h"
#include "kernel/public/kernel_types.h"

namespace {

namespace gs = network_example::game_server;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTick = 1.0f / 30.0f;
constexpr std::uint32_t kSlot = 1u;
constexpr std::uint32_t kMount = 48u;

std::vector<std::uint8_t> read_bundle() {
    const char* srcdir = std::getenv("TEST_SRCDIR");
    const char* workspace = std::getenv("TEST_WORKSPACE");
    require(srcdir != nullptr);
    std::ifstream stream(std::filesystem::path(srcdir) / (workspace != nullptr ? workspace : "_main") /
            "game_server/gameplay_catalog_bundle/bundle.zip",
        std::ios::binary);
    require(stream.good());
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

float across(const KernelVec3& a, const KernelVec3& b) { return std::hypot(a.x - b.x, a.z - b.z); }

// Where the body's own -x, its head, points on the ground.
KernelVec2 ahead(const KernelQuat& q) {
    return {-(1.0f - 2.0f * (q.y * q.y + q.z * q.z)), -(2.0f * (q.x * q.z - q.w * q.y))};
}

}  // namespace

int main() {
    gs::SceneCatalogSource source;
    source.bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    source.entry_path = "gameplay_catalog.yaml";
    gs::PreparedScene scene = gs::prepare_scene(source, "mount_test", kSlot);
    if (!scene.ok) std::fprintf(stderr, "%s\n", scene.error.c_str());
    require(scene.ok);
    const gs::GameServerGameplayConfig& config = scene.config;
    const gs::KernelGameplayCatalogStorage storage = gs::build_kernel_gameplay_catalog(config);

    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    kernel_config.tick.snapshot_rate = 15;
    kernel_config.max_events = 16384;
    kernel_config.max_render_states = 4096;
    KernelHandle* kernel = Kernel_Create(&kernel_config);
    require(kernel != nullptr);
    KernelSessionRulesConfig rules{};
    rules.struct_size = sizeof(rules);
    rules.actor_blocking_mode = KernelActorBlockingMode_Predicted;
    require(Kernel_SetSessionRules(kernel, &rules));
    require(Kernel_StartDedicatedServer(kernel, 8506));
    require(Kernel_LoadGameplayCatalog(kernel, &storage.definition, nullptr));
    KernelStaticSceneSlotConfig ground{};
    ground.struct_size = sizeof(ground);
    ground.slot = kSlot;
    ground.artifact_bytes = scene.collision_artifact.data();
    ground.artifact_size = static_cast<std::uint32_t>(scene.collision_artifact.size());
    ground.scene_id = config.static_collision_scene.scene_id;
    ground.collider_id = config.static_collision_scene.collider_id + kSlot;
    ground.collision_layer = config.static_collision_scene.collision_layer;
    ground.offset = config.scene_offset;
    require(Kernel_AddStaticSceneSlot(kernel, &ground));
    {
        gs::AgentRuntimeManager manager(kernel, config);
        manager.set_scene_bounds(gs::scene_slot_bounds(kSlot));
        require(manager.preload_directors());
        require(manager.patrol_navigation().valid());

        KernelServerEntityCreateInfo create{};
        create.struct_size = sizeof(create);
        create.entity_type = gs::kEntityTypeActor;
        create.actor_type = gs::kActorTypePlayer;
        create.entity_template_id = config.player.actor_template_id;
        create.actor_template_id = config.player.actor_template_id;
        create.position = config.player.spawn_position;
        create.rotation = KernelQuat{0.0f, 0.0f, 0.0f, 1.0f};
        std::uint32_t player = 0;
        require(Kernel_ServerCreateEntity(kernel, &create, &player));
        require(Kernel_ServerSetEntityWeaponMechanics(
            kernel, player, &config.weapons.definitions[0]));

        const auto state_of = [&](std::uint32_t net_id) {
            KernelServerEntityState state{};
            state.struct_size = sizeof(state);
            require(Kernel_ServerGetEntityState(kernel, net_id, &state));
            return state;
        };
        const auto mounts = [&] {
            std::vector<KernelServerEntityState> all(256);
            for (auto& state : all) state.struct_size = sizeof(state);
            all.resize(std::min<std::uint32_t>(256u, Kernel_ServerQueryEntities(
                kernel, gs::kEntityTypeActor, all.data(), 256u)));
            all.erase(std::remove_if(all.begin(), all.end(), [](const KernelServerEntityState& s) {
                return s.entity_template_id != kMount || s.hp == 0u;
            }), all.end());
            return all;
        };
        const auto step = [&] {
            manager.tick(kTick);
            Kernel_Update(kernel, kTick);
        };

        std::uint32_t mount = 0;
        for (int tick = 0; tick < 60; ++tick) {
            step();
            if (mount == 0u && !mounts().empty()) mount = mounts().front().net_id;
        }
        require(mount != 0u && mounts().size() == 1u);
        KernelVec3 player_at = state_of(player).position;
        std::printf("spawned %.1f m off, %.1f m lower than it was put\n",
            across(state_of(mount).position, player_at),
            config.scene_offset.y + 22.0f - state_of(mount).position.y);
        require((state_of(mount).visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) != 0u);

        // A and B.
        const std::uint16_t full = state_of(player).max_hp;
        const KernelQuat upright{0.0f, 0.0f, 0.0f, 1.0f};
        // Stood where the mount can see it: 15 m off, on the ground.
        KernelVec3 stand = state_of(mount).position;
        stand.x += (player_at.x - stand.x) * 15.0f / across(player_at, stand);
        stand.z += (player_at.z - stand.z) * 15.0f / across(player_at, stand);
        require(manager.patrol_navigation().snap(stand, 3.0f, &stand));
        stand.y += 0.05f;
        int hits = 0;
        int charges = 0;
        int circling = 0;
        int seen = 0;
        float nearest_charge = 99.0f;
        bool was_charging = false;
        float turned = 0.0f;
        float facing_error = 0.0f;
        KernelServerEntityState before = state_of(mount);
        for (int tick = 0; tick < 1800; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full));
            require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &upright));
            step();
            const KernelServerEntityState now = state_of(mount);
            const int lost = full - state_of(player).hp;
            if (lost > 0) {
                require(lost == 45);
                ++hits;
            }
            const bool charging = (now.visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
            if (charging && !was_charging) {
                ++charges;
                nearest_charge = std::min(nearest_charge, across(before.position, stand));
            }
            was_charging = charging;
            const float gap = across(now.position, stand);
            if (tick > 300) {
                ++seen;
                circling += gap > 5.0f && gap < 21.0f;
            }
            const float dx = now.position.x - before.position.x;
            const float dz = now.position.z - before.position.z;
            const float moved = std::hypot(dx, dz);
            if (moved > 6.0f * kTick) {
                const KernelVec2 h = ahead(now.rotation);
                facing_error = std::max(facing_error,
                    std::acos(std::clamp((h.x * dx + h.y * dz) / moved, -1.0f, 1.0f)));
                turned += 1.0f;
            }
            before = now;
        }
        std::printf("a minute: %d charges, %d hits, nearest start %.1f m; 5-21 m off %d%% of it; "
                    "on the run %.0f ticks, at most %.0f deg off its head\n",
            charges, hits, nearest_charge, 100 * circling / seen, turned,
            facing_error * 180.0f / 3.14159265f);
        require(charges >= 5 && hits >= 5);
        require(nearest_charge >= 9.5f);
        require(circling * 10 > seen * 7);
        require(turned > 600.0f);
        require(facing_error < 0.6f);
        // The boxes are fixed to that frame, the taller one -- the head -- on
        // its -x side.
        const auto definition = std::find_if(
            storage.entity_templates.begin(), storage.entity_templates.end(),
            [](const KernelEntityTemplateDefinition& t) { return t.entity_template_id == kMount; });
        require(definition != storage.entity_templates.end());
        require(definition->body_box_count == 2u);
        require(definition->body_boxes[0].center.x < 0.0f &&
                definition->body_boxes[0].half_extents.y > definition->body_boxes[1].half_extents.y);
        require(definition->immune_effects ==
                (KERNEL_IMMUNE_EFFECT_ALL & ~KERNEL_IMMUNE_EFFECT_TRIGGER_VOLUME));

        // C. The rifle, at the middle of it, until it staggers.
        std::uint32_t input_seq = 100000u;
        std::uint32_t action = 1u;
        int staggered_ticks = 0;
        float staggered_moved = 0.0f;
        int first_stagger = -1;
        int damage_before = 0;
        for (int tick = 0; tick < 900 && (first_stagger < 0 || tick < first_stagger + 60); ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full));
            const KernelServerEntityState target = state_of(mount);
            require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &upright));
            if (first_stagger < 0) {
                KernelPlayerInput input{};
                input.input_seq = ++input_seq;
                input.selected_weapon = 0u;
                const KernelVec3 to{target.position.x - stand.x,
                    target.position.y + 0.7f - (stand.y + 1.0f), target.position.z - stand.z};
                const float length = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
                input.aim_dir = {to.x / length, to.y / length, to.z / length};
                if (tick % 60 == 0) ++action;
                input.action_intent = KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
                input.action_input = KernelActionInput{
                    action, static_cast<std::uint8_t>(tick % 60 < 58 ? 1u : 0u), 0u, 0u};
                require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
            }
            step();
            const KernelServerEntityState now = state_of(mount);
            if ((now.visual_flags & KERNEL_VISUAL_FLAG_STAGGERED) != 0u) {
                if (first_stagger < 0) {
                    first_stagger = tick;
                    damage_before = 800 - now.hp;
                }
                if (staggered_ticks++ > 0) staggered_moved += across(now.position, target.position);
            }
            require((now.visual_flags & KERNEL_VISUAL_FLAG_KNOCKED_BACK) == 0u);
            require(now.hp > 0u);
        }
        std::printf("staggered after %d damage, for %d ticks, moving %.2f m\n",
            damage_before, staggered_ticks, staggered_moved);
        require(damage_before >= 200 && damage_before < 320);
        require(staggered_ticks >= 43 && staggered_ticks <= 47);
        require(staggered_moved < 0.3f);

        // D.
        require(Kernel_ServerSetEntityHealth(kernel, mount, 0u));
        for (int tick = 0; tick < 90; ++tick) step();
        require(mounts().size() == 2u);
        float closest = 99.0f;
        KernelVec3 travelled[2]{};
        float distance[2]{};
        for (int tick = 0; tick < 900; ++tick) {
            require(Kernel_ServerSetEntityHealth(kernel, player, full));
            require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &upright));
            step();
            const auto both = mounts();
            require(both.size() == 2u);
            closest = std::min(closest, across(both[0].position, both[1].position));
            for (int i = 0; i < 2; ++i) {
                if (tick > 0) distance[i] += across(both[i].position, travelled[i]);
                travelled[i] = both[i].position;
            }
        }
        std::printf("two: never nearer than %.2f m, walked %.0f m and %.0f m in 30 s\n",
            closest, distance[0], distance[1]);
        // Capsules 1.62 m apart when they touch; each moves against where the
        // other was, so two charging in run a tick's worth into each other.
        require(closest > 1.2f);
        require(distance[0] > 60.0f && distance[1] > 60.0f);
    }
    Kernel_Destroy(kernel);
    std::puts("gingerbread_mount_test passed");
    return 0;
}
