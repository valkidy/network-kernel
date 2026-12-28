// The cavalry card of gingerbread_demo_squad (patrol 8), bought at once on the
// mount's test map (scene 106): three gingerbread warriors on mounts, walking a
// patrol's route, fighting, and coming apart.
//
//   A  three pairs, six agents, 21 points; seated and spaced from the start,
//      they keep up with the route without running into each other;
//   B  a minute against a player who stands there: all three on it;
//   C  a rider thrown stays in the squad, its mount leaves the formation and
//      hunts, and each is worth half a pair to the budget until it dies.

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
    // Nothing but the shipped cavalry card, for sale from the start to a wallet
    // that fills in five seconds, and room for one squad of it.
    scene.config.game_rules.clear();
    const gs::GameServerGameplayConfig boss = gs::load_scene_template_config_from_bundle_memory(
        source.bundle->data(), static_cast<std::uint32_t>(source.bundle->size()),
        source.entry_path, "level_forest_boss");
    scene.config.patrols = boss.patrols;
    require(scene.config.patrols.size() == 1u && scene.config.patrols[0].id == 8u);
    gs::PatrolPointBudgetConfig& points = scene.config.patrols[0].point_budget;
    std::erase_if(points.cards, [](const gs::PatrolSquadCard& card) { return card.name != "cavalry"; });
    require(points.cards.size() == 1u);
    points.cards[0].from_ticks = 0u;
    points.income = {gs::PatrolIncomeKeypoint{0u, 5.0f, 26.0f}};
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
    require(Kernel_StartDedicatedServer(kernel, 8528));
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

        const auto squad = [&]() -> const gs::PatrolGroup* {
            const auto& groups = manager.patrol_groups().groups();
            return groups.empty() ? nullptr : &groups.front();
        };
        const auto live_points = [&] { return manager.patrol_director().budget_totals(8u).live; };
        const auto closest = [&] {
            const auto all = alive(kMount);
            float least = 99.0f;
            for (std::size_t i = 0; i < all.size(); ++i) {
                for (std::size_t j = i + 1; j < all.size(); ++j) {
                    least = std::min(least, across(all[i].position, all[j].position));
                }
            }
            return least;
        };

        // A.
        for (int tick = 0; tick < 900 && squad() == nullptr; ++tick) step();
        require(squad() != nullptr && squad()->member_net_ids.size() == 6u);
        step();
        const auto riders_now = alive(kWarrior);
        require(riders_now.size() == 3u && alive(kMount).size() == 3u);
        require(std::fabs(live_points() - 21.0) < 0.01);
        std::printf("bought: %.2f m between the nearest two, %.0f m from the player\n",
            closest(), across(squad()->cursor, state_of(player).position));
        require(closest() > 3.5f);
        // Out of its way, to watch it march.
        const KernelVec3 out_of_sight{stand.x, stand.y, stand.z};
        held = true;
        float nearest_marching = 99.0f;
        int marched = 0;
        float behind = 0.0f;
        const KernelVec3 set_off = squad()->cursor;
        for (int tick = 0; tick < 1200 && squad() != nullptr && !squad()->holding; ++tick) {
            stand = out_of_sight;
            step();
            if (squad() == nullptr || squad()->holding) break;
            ++marched;
            for (const KernelServerEntityState& rider : alive(kWarrior)) {
                require(rider.carrier_entity_id != 0u);
            }
            if (tick < 60) continue;
            nearest_marching = std::min(nearest_marching, closest());
            for (const gs::AgentRuntimeState& agent : manager.agents()) {
                if (agent.actor_template_id == kMount) {
                    behind = std::max(behind, across(agent.position, agent.patrol.slot));
                }
            }
        }
        require(squad() != nullptr);
        std::printf("marched %d ticks, %.0f m: never nearer than %.2f m, at most %.2f m off the slot\n",
            marched, across(squad()->cursor, set_off), nearest_marching, behind);
        require(marched > 200 && nearest_marching > 1.62f && behind < 5.0f);

        // B. In among them.
        KernelVec3 middle = squad()->cursor;
        require(manager.patrol_navigation().snap(middle, 5.0f, &middle));
        KernelVec3 toward = state_of(player).position;
        const float gap = across(middle, toward);
        stand = {middle.x + (toward.x - middle.x) * 14.0f / gap, middle.y,
                 middle.z + (toward.z - middle.z) * 14.0f / gap};
        require(manager.patrol_navigation().snap(stand, 5.0f, &stand));
        stand.y += 0.05f;
        int charges = 0;
        int hits = 0;
        int helpless = 0;
        int longest = 0;
        int run = 0;
        std::vector<std::uint32_t> charging;
        std::vector<std::uint32_t> charged;
        for (int tick = 0; tick < 1800; ++tick) {
            // Placed again only once it is back on its feet.
            const std::uint32_t flags = state_of(player).visual_flags;
            const bool down = (flags & (KERNEL_VISUAL_FLAG_KNOCKED_BACK |
                                        KERNEL_VISUAL_FLAG_STAGGERED)) != 0u;
            helpless += down;
            run = down ? run + 1 : 0;
            longest = std::max(longest, run);
            held = !down;
            step();
            hits += state_of(player).hp < full;
            std::vector<std::uint32_t> now;
            for (const KernelServerEntityState& mount : alive(kMount)) {
                if ((mount.visual_flags & KERNEL_VISUAL_FLAG_CHARGING) == 0u) continue;
                now.push_back(mount.net_id);
                if (std::find(charging.begin(), charging.end(), mount.net_id) == charging.end()) {
                    ++charges;
                    if (std::find(charged.begin(), charged.end(), mount.net_id) == charged.end()) {
                        charged.push_back(mount.net_id);
                    }
                }
            }
            charging = now;
        }
        held = true;
        std::printf("a minute: %d charges by %zu of them, %d hits; the player down or thrown "
                    "%d%% of it, %.1f s at the longest\n",
            charges, charged.size(), hits, helpless / 18, longest / 30.0f);
        require(charged.size() == 3u && charges >= 9);
        require(squad() != nullptr && squad()->member_net_ids.size() == 6u);

        // C.
        const std::uint32_t man = alive(kWarrior).front().net_id;
        const std::uint32_t horse = state_of(man).carrier_entity_id;
        for (int tick = 0; tick < 300 && state_of(man).carrier_entity_id != 0u; ++tick) {
            if (tick % 90 == 0) (void)Kernel_ServerApplyStatusEffect(kernel, horse, kSlip, 90u);
            step();
        }
        require(state_of(man).carrier_entity_id == 0u);
        for (int tick = 0; tick < 300; ++tick) step();
        require(agent_of(man).patrol.has_slot && !agent_of(horse).patrol.has_slot);
        require(agent_of(horse).controller_role == gs::AgentControllerRole::kHunter);
        require(agent_of(horse).sentry.target == player || agent_of(horse).hunt_target == player);
        require(std::fabs(live_points() - 21.0) < 0.01);
        require(Kernel_ServerSetEntityHealth(kernel, horse, 0u));
        for (int tick = 0; tick < 3; ++tick) step();
        require(std::fabs(live_points() - 17.5) < 0.01);
        // The rest, riders first: three mounts' worth less one, on their own,
        // and the squad lasts until the last is gone.
        for (const KernelServerEntityState& rider : alive(kWarrior)) {
            require(Kernel_ServerSetEntityHealth(kernel, rider.net_id, 0u));
        }
        for (int tick = 0; tick < 5; ++tick) step();
        require(squad() != nullptr && squad()->member_net_ids.size() == 2u);
        require(squad()->released.size() >= 2u && !squad()->holding);
        require(std::fabs(live_points() - 7.0) < 0.01);
        const std::uint32_t id = squad()->group_id;
        for (int tick = 0; tick < 900; ++tick) step();
        // Still at it, so not retired, though nobody walks the route.
        require(manager.patrol_groups().find_group(id) != nullptr);
        for (const KernelServerEntityState& mount : alive(kMount)) {
            require(Kernel_ServerSetEntityHealth(kernel, mount.net_id, 0u));
        }
        for (int tick = 0; tick < 5; ++tick) step();
        require(manager.patrol_groups().find_group(id) == nullptr);
    }
    Kernel_Destroy(kernel);
    std::puts("cavalry_patrol_test passed");
    return 0;
}
