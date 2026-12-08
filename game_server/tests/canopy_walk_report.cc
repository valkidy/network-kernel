// How long walking takes on a forest level: the canopy's road per layer, its
// ways up, and the walk from the spawn to every ground spot and every layer 1
// platform, over the level's own navmesh at the player's run speed.
//
// Reported, not asserted. Run it with
//   bazel run -c opt //game_server:canopy_walk_report
// CANOPY_WALK_SCENE picks the level (level_forest_216), CANOPY_WALK_SEEDS the
// rolls ("1,2,3"; a level with its own seed ignores it), CANOPY_WALK_SITES=1
// lists places to put things: flat ground clear of trunks, and the platforms.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_navmesh.h"

namespace {

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}

#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

constexpr float kRunMetersPerSecond = 4.0f;  // 1_player.yaml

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

float distance(const KernelVec3& a, const KernelVec3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

// Metres of walking, or below 0 with no way there.
float walk(const gs::PatrolNavigation& navigation, const KernelVec3& from, const KernelVec3& to) {
    gs::PatrolRouteRequest request;
    request.start = from;
    request.end = to;
    request.snap_half_extent_meters = 2.0f;
    std::vector<KernelVec3> corners;
    if (!navigation.find_route(request, &corners)) return -1.0f;
    float total = 0.0f;
    KernelVec3 at = from;
    for (const KernelVec3& corner : corners) {
        total += distance(at, corner);
        at = corner;
    }
    // A route that stops short (another layer) is no route.
    return distance(at, to) > 4.0f ? -1.0f : total;
}

struct Spread {
    std::vector<float> values;
    std::uint32_t unreached = 0;
    void add(float meters) {
        if (meters < 0.0f) ++unreached;
        else values.push_back(meters / kRunMetersPerSecond);
    }
    void print(const char* name) {
        std::sort(values.begin(), values.end());
        if (values.empty()) {
            std::printf("  %-34s none (%u unreached)\n", name, unreached);
            return;
        }
        std::printf("  %-34s median %3.0f s, p90 %3.0f s, max %3.0f s (%zu, %u unreached)\n", name,
            values[values.size() / 2], values[values.size() * 9 / 10], values.back(), values.size(), unreached);
    }
};

void report(const std::shared_ptr<const std::vector<std::uint8_t>>& bundle, const std::string& scene, std::int32_t seed) {
    gs::SceneCatalogSource source;
    source.bundle = bundle;
    source.entry_path = "gameplay_catalog.yaml";
    source.seed_override = seed;
    const gs::PreparedScene prepared = gs::prepare_scene(source, scene, 1u);
    if (!prepared.ok) {
        std::printf("%s seed %d: %s\n", scene.c_str(), seed, prepared.error.c_str());
        return;
    }
    const gs::GameServerGameplayConfig& config = prepared.config;
    std::string error;
    dtNavMesh* mesh = terrain::read_navmesh_tiles(config.navigation_mesh.artifact, &error);
    require(mesh != nullptr);
    gs::PatrolNavigation navigation;
    require(navigation.adopt(mesh, &error));
    // Everything below is in the map's own frame, as a scene file is written.
    const auto local = [&](KernelVec3 p) {
        return KernelVec3{p.x - config.scene_offset.x, p.y - config.scene_offset.y, p.z - config.scene_offset.z};
    };
    const KernelVec3 spawn = local(config.player.spawn_position);

    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has = false;
    require(terrain::recipe_canopy(prepared.terrain_recipe.recipe, &params, &canopy, &has, &error));
    double road[3] = {}, link = 0.0, ramp = 0.0;
    std::uint32_t ramps = 0;
    for (const terrain::CanopyRoad& r : canopy.roads) {
        double length = 0.0, px = 0.0, pz = 0.0, py = 0.0;
        for (int i = 0; i <= 32; ++i) {
            const double t = i / 32.0;
            double x = 0.0, z = 0.0;
            terrain::canopy_road_point(r, t, &x, &z);
            const double y = terrain::canopy_road_y(r, t);
            if (i > 0) length += std::sqrt((x - px) * (x - px) + (y - py) * (y - py) + (z - pz) * (z - pz)) / 1000.0;
            px = x, py = y, pz = z;
        }
        if (r.kind == terrain::CanopyRoadKind::kRoad) road[r.layer] += length;
        else if (r.kind == terrain::CanopyRoadKind::kLink) link += length;
        else ramp += length, ++ramps;
    }
    std::uint32_t entrances = 0, spirals = 0;
    for (const terrain::CanopyAnchor& anchor : canopy.anchors) (anchor.low == 0u ? entrances : spirals) += 1u;
    std::printf("%s seed %d: spawn (%.1f, %.1f, %.1f), trunks %zu\n", scene.c_str(), seed, spawn.x, spawn.y, spawn.z,
        canopy.trunks.size());
    std::printf("  road layer 1 %.0f m, layer 2 %.0f m, links %.0f m; ways up: %u spirals + %u ramps (%.0f m); 1-2 spirals %u\n",
        road[1], road[2], link, entrances, ramps, ramp, spirals);

    const auto clear_of_trunks = [&](float x, float z, float gap) {
        for (const terrain::CanopyTrunk& trunk : canopy.trunks) {
            const float reach = trunk.radius_mm / 1000.0f * params.flare_q16 / 65536.0f + gap;
            if (std::hypot(x - trunk.x_mm / 1000.0f, z - trunk.z_mm / 1000.0f) < reach) return false;
        }
        return true;
    };
    const bool sites = std::getenv("CANOPY_WALK_SITES") != nullptr;
    Spread ground, layer1, layer2;
    for (int gx = -90; gx <= 90; gx += 15) {
        for (int gz = -90; gz <= 90; gz += 15) {
            const float x = static_cast<float>(gx), z = static_cast<float>(gz);
            if (!clear_of_trunks(x, z, 2.0f)) continue;
            const KernelVec3 at{x, gs::terrain_ground_height(prepared.terrain_heights, x, z), z};
            const float meters = walk(navigation, spawn, at);
            ground.add(meters);
            if (!sites || meters < 0.0f) continue;
            // The widest flat, trunk-free circle here.
            float flat = 0.0f;
            for (float radius = 3.0f; radius <= 18.0f; radius += 3.0f) {
                float low = at.y, high = at.y;
                for (int k = 0; k < 24; ++k) {
                    const float a = k * 0.2617994f;
                    const float h = gs::terrain_ground_height(
                        prepared.terrain_heights, x + radius * std::cos(a), z + radius * std::sin(a));
                    low = std::min(low, h), high = std::max(high, h);
                }
                if (high - low > 1.5f || !clear_of_trunks(x, z, radius)) break;
                flat = radius;
            }
            if (flat >= 6.0f) {
                std::printf("  site ground (%.0f, %.2f, %.0f) flat r %.0f, %.0f s\n", x, at.y, z, flat,
                    meters / kRunMetersPerSecond);
            }
        }
    }
    for (const terrain::CanopyNode& node : canopy.nodes) {
        if (node.kind == terrain::CanopyNodeKind::kAnchor) continue;
        const KernelVec3 at{node.x_mm / 1000.0f, node.y_mm / 1000.0f, node.z_mm / 1000.0f};
        const float meters = walk(navigation, spawn, at);
        (node.layer == 1u ? layer1 : layer2).add(meters);
        if (sites) {
            std::printf("  site layer %u %s (%.1f, %.2f, %.1f) r %.1f, %.0f s\n", node.layer,
                node.kind == terrain::CanopyNodeKind::kDisc ? "disc" : node.kind == terrain::CanopyNodeKind::kTip ? "tip" : "node",
                at.x, at.y, at.z, terrain::canopy_platform_radius_mm(node, params) / 1000.0f,
                meters < 0.0f ? -1.0f : meters / kRunMetersPerSecond);
        }
    }
    ground.print("spawn -> ground (15 m grid)");
    layer1.print("spawn -> layer 1 platforms");
    layer2.print("spawn -> layer 2 platforms");
}

}  // namespace

int main() {
    const auto bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    const char* scene = std::getenv("CANOPY_WALK_SCENE");
    const char* seeds = std::getenv("CANOPY_WALK_SEEDS");
    std::stringstream list(seeds != nullptr ? seeds : "1,2,3,4,5,6");
    for (std::string seed; std::getline(list, seed, ',');) {
        report(bundle, scene != nullptr ? scene : "level_forest_216", std::atoi(seed.c_str()));
    }
    return 0;
}
