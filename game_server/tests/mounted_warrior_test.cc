// gingerbread_warrior (29) arriving on gingerbread_mount (48): the mount's test
// map (scene 106) with its waves given riders, the real AgentRuntimeManager and
// the shipped catalog.
//
//   A  the pair arrives seated and stays so; the mount fights whom the rider
//      picks and charges, the rider does nothing;
//   B  staggered, the mount throws it, and is after the same player the moment
//      it is over, unwarned; the rider is down 60 ticks, then fights on foot;
//   C  so does one that slips or dies; a rider shot out of the saddle leaves a
//      mount that fights on; the group is cleared by killing both;
//   D  thrown all over the map, nobody is stuck in a wall.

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
constexpr std::uint32_t kWarrior = 29u;
constexpr std::uint32_t kRiding = 1023u;
constexpr std::uint32_t kRidden = 1024u;
constexpr std::uint32_t kSlip = 1009u;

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

}  // namespace

int main() {
    gs::SceneCatalogSource source;
    source.bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    source.entry_path = "gameplay_catalog.yaml";
    gs::PreparedScene scene = gs::prepare_scene(source, "mount_test", kSlot);
    if (!scene.ok) std::fprintf(stderr, "%s\n", scene.error.c_str());
    require(scene.ok);
    // The map's own waves, on horseback.
    int riders = 0;
    for (gs::GameRuleConfig& rule : scene.config.game_rules) {
        for (gs::GameRuleNodeConfig& node : rule.nodes) {
            if (!node.has_spawn_effect || node.spawn.entity_template_id != kMount) continue;
            node.spawn.entity_template_id = kWarrior;
            node.spawn.mount_template_id = kMount;
            ++riders;
        }
    }
    require(riders == 2);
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
    require(Kernel_StartDedicatedServer(kernel, 8527));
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
        const auto alive = [&](std::uint32_t template_id) {
            std::vector<KernelServerEntityState> all(256);
            for (auto& state : all) state.struct_size = sizeof(state);
            all.resize(std::min<std::uint32_t>(256u, Kernel_ServerQueryEntities(
                kernel, gs::kEntityTypeActor, all.data(), 256u)));
            all.erase(std::remove_if(all.begin(), all.end(), [&](const KernelServerEntityState& s) {
                return s.entity_template_id != template_id || s.hp == 0u;
            }), all.end());
            return all;
        };
        const auto has_status = [&](std::uint32_t net_id, std::uint32_t status) {
            std::vector<KernelStatusEffectView> views(32);
            for (auto& view : views) view.struct_size = sizeof(view);
            views.resize(std::min<std::uint32_t>(
                32u, Kernel_QueryStatusEffects(kernel, net_id, views.data(), 32u)));
            return std::any_of(views.begin(), views.end(), [&](const KernelStatusEffectView& v) {
                return v.status_effect_id == status;
            });
        };
        const auto agent_of = [&](std::uint32_t net_id) -> const gs::AgentRuntimeState& {
            for (const gs::AgentRuntimeState& agent : manager.agents()) {
                if (agent.net_id == net_id) return agent;
            }
            require(false);
            std::abort();
        };
        const std::uint16_t full = state_of(player).max_hp;
        const KernelQuat upright{0.0f, 0.0f, 0.0f, 1.0f};
        KernelVec3 stand = config.player.spawn_position;
        bool held = false;
        const auto step = [&] {
            require(Kernel_ServerSetEntityHealth(kernel, player, full));
            if (held) require(Kernel_ServerSetEntityTransform(kernel, player, &stand, &upright));
            manager.tick(kTick);
            Kernel_Update(kernel, kTick);
        };
        const auto stand_near = [&](std::uint32_t net_id, float meters) {
            const KernelVec3 at = state_of(net_id).position;
            const KernelVec3 from = state_of(player).position;
            const float gap = across(from, at);
            stand = {at.x + (from.x - at.x) * meters / gap, at.y, at.z + (from.z - at.z) * meters / gap};
            require(manager.patrol_navigation().snap(stand, 3.0f, &stand));
            stand.y += 0.05f;
            held = true;
        };
        const auto seated = [&](std::uint32_t rider, std::uint32_t mount) {
            return state_of(rider).carrier_entity_id == mount;
        };

        // A.
        for (int tick = 0; tick < 60 && alive(kMount).empty(); ++tick) step();
        require(alive(kMount).size() == 1u && alive(kWarrior).size() == 1u);
        for (int tick = 0; tick < 45; ++tick) step();
        std::uint32_t mount = alive(kMount).front().net_id;
        std::uint32_t rider = alive(kWarrior).front().net_id;
        require(seated(rider, mount));
        require(has_status(rider, kRiding) && has_status(mount, kRidden));
        stand_near(mount, 15.0f);
        int charges = 0;
        int hits = 0;
        int fighting = 0;
        int butts = 0;
        int butted = 0;
        int planted = -1;
        KernelVec3 planted_at{};
        std::uint32_t butt = 0;
        bool was_charging = false;
        for (int tick = 0; tick < 1800; ++tick) {
            step();
            if (!seated(rider, mount)) {
                std::fprintf(stderr, "thrown at tick %d flags %x\n", tick, state_of(mount).visual_flags);
                require(false);
            }
            const KernelServerEntityState on = state_of(rider);
            const KernelServerEntityState under = state_of(mount);
            require(on.action.phase == KernelActionPhase_None);
            require((on.visual_flags & (KERNEL_VISUAL_FLAG_CHARGING | KERNEL_VISUAL_FLAG_LEAPING)) == 0u);
            const std::uint32_t whom = agent_of(rider).sentry.target;
            require(agent_of(mount).sentry.target == 0u || agent_of(mount).sentry.target == player);
            fighting += whom == player && agent_of(mount).sentry.target == player;
            const bool charging = (under.visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
            charges += charging && !was_charging;
            was_charging = charging;
            const int lost = full - state_of(player).hp;
            require(lost == 0 || lost == 45 || lost == 40);
            hits += lost == 45;
            // The headbutt: its feet planted, the hit on the 60th tick of it (the
            // hp lands a few behind).
            if (under.action.phase == KernelActionPhase_None || under.is_reloading != 0u) {
                butt = 0u;
            } else if (butt != under.action.action_instance_id) {
                butt = under.action.action_instance_id;
                ++butts;
                planted = tick;
                planted_at = under.position;
            }
            if (lost == 40) {
                ++butted;
                require(butt != 0u && tick - planted >= 59 && tick - planted <= 64);
                require(across(under.position, planted_at) < 0.6f);
            }
        }
        std::printf("a minute in the saddle: %d charges, %d hits; %d headbutts, %d hits; "
                    "both on the player %d%% of it\n",
            charges, hits, butts, butted, fighting / 18);
        require(charges >= 3 && hits >= 3 && fighting > 1600);
        require(butts >= 2 && butted >= butts - 1);

        // B. The rifle, at the mount's side, until it staggers.
        std::uint32_t input_seq = 100000u;
        std::uint32_t action = 1u;
        const auto shoot = [&](std::uint32_t at, float height, int tick) {
            const KernelServerEntityState target = state_of(at);
            KernelPlayerInput input{};
            input.input_seq = ++input_seq;
            const KernelVec3 to{target.position.x - stand.x,
                target.position.y + height - (stand.y + 1.0f), target.position.z - stand.z};
            const float length = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
            input.aim_dir = {to.x / length, to.y / length, to.z / length};
            if (tick % 60 == 0) ++action;
            input.action_intent = KernelActionIntent{action, KernelActionBinding_PrimaryFire, 0u, 0u};
            input.action_input = KernelActionInput{
                action, static_cast<std::uint8_t>(tick % 60 < 58 ? 1u : 0u), 0u, 0u};
            require(Kernel_ServerSubmitEntityInput(kernel, player, &input));
        };
        int thrown_at = -1;
        for (int tick = 0; tick < 900 && thrown_at < 0; ++tick) {
            shoot(mount, 0.5f, tick);
            step();
            if (!seated(rider, mount)) thrown_at = tick;
        }
        require(thrown_at >= 0 && state_of(mount).hp > 0u && state_of(rider).hp > 0u);
        require((state_of(mount).visual_flags & KERNEL_VISUAL_FLAG_STAGGERED) != 0u);
        const KernelVec3 landed = state_of(rider).position;
        std::printf("thrown %.2f m from the mount\n", across(landed, state_of(mount).position));
        int walked_after = -1;
        int moved_after = -1;
        int swung_after = -1;
        bool alone_charged = false;
        const KernelVec3 mount_stood = state_of(mount).position;
        for (int tick = 0; tick < 1200; ++tick) {
            step();
            const KernelServerEntityState on = state_of(rider);
            require(!seated(rider, mount));
            if (tick < 2) continue;  // its AI hears of it on the next tick
            require(!has_status(rider, kRiding) && !has_status(mount, kRidden));
            require(agent_of(mount).controller_role == gs::AgentControllerRole::kHunter);
            // Never warned again.
            require(agent_of(mount).sentry.state != gs::AgentSentryState::kAlert);
            require(agent_of(mount).sentry.target == player || agent_of(mount).hunt_target == player);
            // No headbutt without a rider.
            require(state_of(mount).action.phase == KernelActionPhase_None ||
                state_of(mount).is_reloading != 0u);
            if (walked_after < 0 && across(on.position, landed) > 0.3f) walked_after = tick;
            if (moved_after < 0 && across(state_of(mount).position, mount_stood) > 0.3f) moved_after = tick;
            if (swung_after < 0 && on.action.phase != KernelActionPhase_None) swung_after = tick;
            alone_charged = alone_charged ||
                (state_of(mount).visual_flags & KERNEL_VISUAL_FLAG_CHARGING) != 0u;
        }
        std::printf("on foot: walks after %d ticks, swings after %d; the mount moves after %d%s\n",
            walked_after, swung_after, moved_after, alone_charged ? ", and charges" : "");
        require(walked_after >= 55 && walked_after < 120);
        require(moved_after >= 40 && moved_after < 80);
        require(swung_after > 0 && alone_charged);
        // Both have to go for the wave to be over.
        require(Kernel_ServerSetEntityHealth(kernel, rider, 0u));
        for (int tick = 0; tick < 90; ++tick) step();
        require(alive(kMount).size() == 1u && alive(kWarrior).empty());
        require(Kernel_ServerSetEntityHealth(kernel, mount, 0u));

        // C. Two pairs. One slips; the other's rider is killed in the saddle,
        // then the first, remounted, dies under its own.
        for (int tick = 0; tick < 90; ++tick) step();
        auto pair_mounts = alive(kMount);
        auto pair_riders = alive(kWarrior);
        require(pair_mounts.size() == 2u && pair_riders.size() == 2u);
        const std::uint32_t first = pair_riders[0].net_id;
        const std::uint32_t second = pair_riders[1].net_id;
        const std::uint32_t first_mount = pair_riders[0].carrier_entity_id;
        const std::uint32_t second_mount = pair_riders[1].carrier_entity_id;
        require(first_mount != 0u && second_mount != 0u && first_mount != second_mount);
        for (int tick = 0; tick < 300; ++tick) step();
        require(seated(first, first_mount) && seated(second, second_mount));
        require(Kernel_ServerSetEntityHealth(kernel, second, 0u));
        for (int tick = 0; tick < 5; ++tick) step();
        require(state_of(second_mount).hp > 0u && !has_status(second_mount, kRidden));
        require(agent_of(second_mount).controller_role == gs::AgentControllerRole::kHunter);
        int slipped = -1;
        for (int tick = 0; tick < 300 && slipped < 0; ++tick) {
            if (tick % 90 == 0) (void)Kernel_ServerApplyStatusEffect(kernel, first_mount, kSlip, 90u);
            step();
            if (!seated(first, first_mount)) slipped = tick;
        }
        std::printf("slipped and threw it after %d ticks\n", slipped);
        require(slipped >= 0 && state_of(first).hp > 0u);
        for (int tick = 0; tick < 300; ++tick) step();
        // Refused while either is charging or down: asked until it is not.
        bool again = false;
        for (int tick = 0; tick < 300 && !again; ++tick) {
            again = manager.mount_agent(first, first_mount);
            if (!again) step();
        }
        require(again);
        for (int tick = 0; tick < 30; ++tick) step();
        require(seated(first, first_mount) && has_status(first, kRiding) && has_status(first_mount, kRidden));
        require(Kernel_ServerSetEntityHealth(kernel, first_mount, 0u));
        for (int tick = 0; tick < 5; ++tick) step();
        require(state_of(first).hp > 0u && state_of(first).carrier_entity_id == 0u);
        require(!has_status(first, kRiding) && !agent_of(first).riding);

        // D. Pairs put about the map in turn, each mount destroyed under its
        // rider somewhere near a wall or not as it falls.
        int thrown = 0;
        int stuck = 0;
        float furthest = 0.0f;
        const KernelVec3 centre = config.player.spawn_position;
        for (int index = 0; index < 60; ++index) {
            const float angle = static_cast<float>(index) * 2.3999632f;
            const float radius = 8.0f + 1.2f * static_cast<float>(index);
            KernelVec3 at{centre.x + std::cos(angle) * radius, centre.y, centre.z + std::sin(angle) * radius};
            if (!manager.patrol_navigation().snap(at, 12.0f, &at)) continue;
            KernelServerEntityCreateInfo info{};
            info.struct_size = sizeof(info);
            info.entity_template_id = kMount;
            info.position = {at.x, at.y + 0.05f, at.z};
            const float half = 0.5f * angle;
            info.rotation = KernelQuat{0.0f, std::sin(half), 0.0f, std::cos(half)};
            std::uint32_t horse = 0;
            std::uint32_t man = 0;
            require(Kernel_ServerCreateEntity(kernel, &info, &horse));
            info.entity_template_id = kWarrior;
            require(Kernel_ServerCreateEntity(kernel, &info, &man));
            step();
            require(manager.mount_agent(man, horse));
            for (int tick = 0; tick < 20; ++tick) step();
            require(seated(man, horse));
            require(Kernel_ServerSetEntityHealth(kernel, horse, 0u));
            for (int tick = 0; tick < 75; ++tick) step();
            const KernelServerEntityState down = state_of(man);
            require(down.carrier_entity_id == 0u && down.hp > 0u);
            // Where there is ground to walk on, and off it on its own feet.
            KernelVec3 near = down.position;
            const bool on_ground = (down.visual_flags & KERNEL_VISUAL_FLAG_GROUNDED) != 0u;
            const bool walkable = manager.patrol_navigation().snap(down.position, 1.5f, &near);
            furthest = std::max(furthest, across(near, down.position));
            KernelVec3 start = down.position;
            float went = 0.0f;
            require(manager.set_behavior(man, [&] {
                gs::AgentControllerSpec hunt;
                hunt.role = gs::AgentControllerRole::kHunter;
                return hunt;
            }()) == gs::BehaviorSwitchResult::kAccepted);
            for (int tick = 0; tick < 90; ++tick) {
                step();
                went = std::max(went, across(state_of(man).position, start));
            }
            ++thrown;
            const bool ok = walkable &&
                (went > 1.0f || across(start, stand) < 5.0f);
            if (!ok) {
                std::printf("  %d at %.1f %.1f %.1f: ground %d walkable %d went %.2f\n", index,
                    start.x, start.y, start.z, on_ground, walkable, went);
                ++stuck;
            }
            require(Kernel_ServerSetEntityHealth(kernel, man, 0u));
            step();
        }
        std::printf("thrown at %d places, %d stuck; at most %.2f m off the navmesh\n",
            thrown, stuck, furthest);
        require(thrown >= 40 && stuck == 0);
    }
    Kernel_Destroy(kernel);
    std::puts("mounted_warrior_test passed");
    return 0;
}
