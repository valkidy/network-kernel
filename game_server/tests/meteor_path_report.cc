// How often the Lesser Meteor Storm's one meteor gets to where it was called
// on a forest level, with and without its launch's `clear_path`, and what the
// launch costs (boss demo playtest 2026-12-27, issue 5).
//
// Reported, not asserted. Run it with
//   bazel run -c opt //game_server:meteor_path_report
// Scene 14's own map, then scene 16's rolls (METEOR_PATH_SEEDS, "1,2,...").
// The body is the shipped template 87 as the kernel holds it, launched and
// flown by the server's own code against the level's collision. Props and
// actors are not there.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "physics/public/physics_world.h"
#include "simulation/public/action_graph.h"
#include "simulation/public/simulation.h"
#include "world/public/world.h"

#define private public
#include "kernel/src/kernel.h"
#undef private

namespace {

namespace ne = network_example;
namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kTickSeconds = 1.0f / 30.0f;
constexpr float kTurn = 6.2831853f;
constexpr std::uint32_t kBodyTemplate = 87u;
constexpr std::uint32_t kBlastTemplate = 88u;
constexpr float kStaffRange = 65.0f;  // 32_weapon: max_range
constexpr float kBlastMeters = 7.0f;  // collider of 88
// Blown up this near its landing point, it arrived.
constexpr float kArrivedMeters = 1.5f;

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

struct Tally {
    std::uint32_t calls = 0, before = 0, after = 0, blocked_then_clear = 0, lost = 0, moved = 0;
    std::uint32_t mark_before = 0, mark_after = 0;
    std::vector<double> before_us, after_us;
};

struct Level {
    std::unique_ptr<ne::KernelEngine> engine;  // only for the templates it made of the catalog
    ne::physics::PhysicsWorld physics;
    ne::RuntimeProjectileTemplate body, blast;
    std::uint32_t action = 0;

    // Metres from its landing point to where it blew up, and from the mark.
    struct Miss { float landing = 0.0f, mark = 0.0f; };
    Miss fly(bool clear_path, const glm::vec3& target, ne::ProjectileLaunch* launch, std::vector<double>* cost) {
        ne::RuntimeProjectileTemplate meteor = body;
        meteor.launch_clear_path = clear_path;
        const std::uint64_t seed = ne::projectile_launch_seed(77u, action, kBodyTemplate, 0u);
        const auto start = std::chrono::steady_clock::now();
        *launch = ne::descent_launch(meteor, target, seed, kTickSeconds, &physics);
        cost->push_back(
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        const glm::vec3 landing = launch->origin +
            launch->velocity * (static_cast<float>(meteor.launch_fall_ticks) * kTickSeconds);
        ne::World world(false);
        world.set_collision_world(&physics);
        world.set_projectile_templates({meteor, blast});
        require(ne::spawn_action_graph_projectile(
            world, kBodyTemplate, 1u, 77u, action, target, {0.0f, 0.0f, 1.0f}, 0u, kTickSeconds));
        std::vector<KernelEvent> events;
        for (std::uint32_t tick = 1; tick <= meteor.lifetime_ticks + 1u; ++tick) {
            ne::simulate_projectiles(world, kTickSeconds, tick, &events);
            auto view = world.registry().view<ne::ProjectileState>();
            for (const entt::entity entity : view) {
                const auto& state = view.get<ne::ProjectileState>(entity);
                if (state.projectile_template_id == kBlastTemplate) {
                    return {glm::length(state.spawn_position - landing), glm::length(state.spawn_position - target)};
                }
            }
        }
        require(false);
        return {};
    }

    void call(const glm::vec3& target, Tally* tally) {
        ++action;
        ne::ProjectileLaunch old_launch, new_launch;
        const Miss old_miss = fly(false, target, &old_launch, &tally->before_us);
        const Miss new_miss = fly(true, target, &new_launch, &tally->after_us);
        const bool before = old_miss.landing <= kArrivedMeters;
        const bool after = new_miss.landing <= kArrivedMeters;
        tally->mark_before += old_miss.mark <= kBlastMeters;
        tally->mark_after += new_miss.mark <= kBlastMeters;
        ++tally->calls;
        tally->before += before;
        tally->after += after;
        tally->blocked_then_clear += !before && after;
        tally->lost += before && !after;
        tally->moved += before && old_launch.velocity != new_launch.velocity;
    }
};

void print(const char* name, Tally* tally) {
    if (tally->calls == 0u) return;
    const double calls = tally->calls;
    const auto cost = [](std::vector<double>* us) {
        std::sort(us->begin(), us->end());
        double sum = 0.0;
        for (const double one : *us) sum += one;
        char text[96];
        std::snprintf(text, sizeof(text), "mean %.1f, p99 %.1f, max %.1f us", sum / us->size(),
            (*us)[us->size() * 99 / 100], us->back());
        return std::string(text);
    };
    const std::string before = cost(&tally->before_us);
    const std::string after = cost(&tally->after_us);
    std::printf(
        "  %-26s %5u calls: arrived %5.1f%% -> %5.1f%% (gained %u, lost %u; %u had arrived and changed)\n"
        "  %-26s mark inside the blast %.1f%% -> %.1f%%; launch %s -> %s\n",
        name, tally->calls, 100.0 * tally->before / calls, 100.0 * tally->after / calls,
        tally->blocked_then_clear, tally->lost, tally->moved, "",
        100.0 * tally->mark_before / calls, 100.0 * tally->mark_after / calls, before.c_str(), after.c_str());
}

enum Place { kGround, kAltars, kPlatforms, kRoads, kAimedGround, kAimedCanopy, kPlaces };
constexpr const char* kPlaceNames[kPlaces] = {
    "ground", "ground, 14 m round altars", "canopy platforms", "canopy roads",
    "aimed, standing on ground", "aimed, standing on canopy"};

void run(const std::shared_ptr<const std::vector<std::uint8_t>>& bundle, const std::string& scene,
    std::int32_t seed, Tally (&tallies)[kPlaces]) {
    gs::SceneCatalogSource source;
    source.bundle = bundle;
    source.entry_path = "gameplay_catalog.yaml";
    if (seed != 0) source.seed_override = seed;
    const gs::PreparedScene prepared = gs::prepare_scene(source, scene, 1u);
    if (!prepared.ok) {
        std::printf("%s seed %d: %s\n", scene.c_str(), seed, prepared.error.c_str());
        return;
    }
    const gs::GameServerGameplayConfig& config = prepared.config;

    Level level;
    KernelConfig kernel_config{};
    kernel_config.mode = KernelMode_DedicatedServer;
    kernel_config.tick.server_tick_rate = 30;
    level.engine = std::make_unique<ne::KernelEngine>(kernel_config);
    const gs::KernelGameplayCatalogStorage storage = gs::build_kernel_gameplay_catalog(config);
    require(level.engine->load_gameplay_catalog(storage.definition));
    const auto* body = level.engine->catalog_runtime_.find_projectile_template(kBodyTemplate);
    const auto* blast = level.engine->catalog_runtime_.find_projectile_template(kBlastTemplate);
    require(body != nullptr && blast != nullptr);
    require(body->launch_clear_path && body->has_collision_geometry);
    level.body = *body;
    level.blast = *blast;

    ne::physics::CollisionObjectIdentity identity{};
    identity.collider_id = 5u;
    identity.kind = ne::physics::CollisionObjectKind::kTerrain;
    identity.layer = ne::physics::CollisionLayer::kTerrain;
    const glm::vec3 offset{config.scene_offset.x, config.scene_offset.y, config.scene_offset.z};
    std::string error;
    require(level.physics.load_static_scene(prepared.collision_artifact, identity, &error, offset));

    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has = false;
    require(terrain::recipe_canopy(prepared.terrain_recipe.recipe, &params, &canopy, &has, &error));
    const auto in_a_trunk = [&](float x, float z) {
        for (const terrain::CanopyTrunk& trunk : canopy.trunks) {
            if (std::hypot(x - trunk.x_mm / 1000.0f, z - trunk.z_mm / 1000.0f) <
                trunk.radius_mm / 1000.0f * params.flare_q16 / 65536.0f) {
                return true;
            }
        }
        return false;
    };
    std::mt19937 random(static_cast<std::uint32_t>(seed) * 7919u + 13u);
    const auto roll = [&random]() { return static_cast<float>(random() >> 8) / 16777216.0f; };
    // Map frame in, slot frame out.
    const auto called_at = [&](Place place, const glm::vec3& at) {
        if (in_a_trunk(at.x, at.z)) return;
        level.call(at + offset, &tallies[place]);
        // And from someone standing there, aiming anywhere from 30 degrees
        // down to 5 up: at trunks, under decks and up at them too.
        const float yaw = roll() * kTurn;
        const float pitch = glm::radians(-30.0f + 35.0f * roll());
        const auto strike = ne::resolve_surface_strike_target(&level.physics, 0u,
            at + offset + glm::vec3{0.0f, 1.6f, 0.0f},
            {std::cos(yaw) * std::cos(pitch), std::sin(pitch), std::sin(yaw) * std::cos(pitch)}, kStaffRange);
        if (strike.has_value()) {
            level.call(strike->point,
                &tallies[place == kGround || place == kAltars ? kAimedGround : kAimedCanopy]);
        }
    };
    const auto on_ground = [&](Place place, float x, float z) {
        called_at(place, {x, gs::terrain_ground_height(prepared.terrain_heights, x, z), z});
    };
    for (int index = 0; index < 400; ++index) {
        const float x = 200.0f * roll() - 100.0f;
        on_ground(kGround, x, 200.0f * roll() - 100.0f);
    }
    for (const auto& site : config.level_sites) {
        if (site.on_canopy) continue;
        for (int index = 0; index < 20; ++index) {
            const float reach = 14.0f * std::sqrt(roll());
            const float turn = kTurn * roll();
            on_ground(kAltars, site.position.x + reach * std::cos(turn), site.position.z + reach * std::sin(turn));
        }
    }
    for (const terrain::CanopyNode& node : canopy.nodes) {
        if (node.kind == terrain::CanopyNodeKind::kAnchor) continue;
        const float radius = 0.85f * terrain::canopy_platform_radius_mm(node, params) / 1000.0f;
        for (int index = 0; index < 8; ++index) {
            const float reach = radius * std::sqrt(roll());
            const float turn = kTurn * roll();
            called_at(kPlatforms, {node.x_mm / 1000.0f + reach * std::cos(turn), node.y_mm / 1000.0f,
                node.z_mm / 1000.0f + reach * std::sin(turn)});
        }
    }
    for (const terrain::CanopyRoad& road : canopy.roads) {
        if (road.kind != terrain::CanopyRoadKind::kRoad) continue;
        for (int index = 0; index < 8; ++index) {
            const double along = roll();
            double x = 0.0, z = 0.0;
            terrain::canopy_road_point(road, along, &x, &z);
            called_at(kRoads, {static_cast<float>(x / 1000.0),
                static_cast<float>(terrain::canopy_road_y(road, along) / 1000.0), static_cast<float>(z / 1000.0)});
        }
    }
}

}  // namespace

int main() {
    const auto bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    {
        Tally tallies[kPlaces];
        run(bundle, "level_forest_boss", 0, tallies);
        std::puts("scene 14, its own map");
        for (int place = 0; place < kPlaces; ++place) print(kPlaceNames[place], &tallies[place]);
    }
    const char* seeds = std::getenv("METEOR_PATH_SEEDS");
    std::stringstream list(seeds != nullptr ? seeds : "1,2,3,4,5,6,7,8");
    Tally tallies[kPlaces];
    for (std::string seed; std::getline(list, seed, ',');) {
        run(bundle, "level_forest_boss_random", std::atoi(seed.c_str()), tallies);
    }
    std::printf("scene 16, seeds %s\n", list.str().c_str());
    for (int place = 0; place < kPlaces; ++place) print(kPlaceNames[place], &tallies[place]);
    return 0;
}
