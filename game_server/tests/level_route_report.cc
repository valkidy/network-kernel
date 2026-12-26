// Whether a level's generation rules hold up over many seeds, and how far its
// mission makes a player walk: one line per seed with the layouts it took (and
// why the others were turned down), the spirals' turns, and the walk from the
// arrival over every altar (in the shortest order) to the king and the way back.
// An altar reads (x,y,z)@<walk from the arrival>~<relief within 13 m>^<metres to
// the nearest trunk>; "on canopy" counts those on a canopy platform.
//
// Reported, not asserted: what a level's stamps.require, its canopy grade and
// its seed are picked from. Run it with
//   bazel run -c opt //game_server:level_route_report
// ROUTE_SCENE picks the level (level_forest_boss); ROUTE_SEEDS "1-60" the
// rolls, which only a level with `seed: -1` takes; ROUTE_CATALOG reads that
// gameplay_catalog.yaml on disk instead of the bundle, to try a change without
// a build; ROUTE_FITS "8,10,12,14" how many canopy altars each map has room for
// at those platform radii.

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

#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_navmesh.h"

namespace {

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

constexpr float kRunMetersPerSecond = 4.0f;  // 1_player.yaml

float distance(const KernelVec3& a, const KernelVec3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

// Metres of walking; 1e9 with no way there.
float walk(const gs::PatrolNavigation& navigation, const KernelVec3& from, const KernelVec3& to) {
    gs::PatrolRouteRequest request;
    request.start = from;
    request.end = to;
    request.snap_half_extent_meters = 3.0f;
    std::vector<KernelVec3> corners;
    if (!navigation.find_route(request, &corners)) return 1e9f;
    float total = 0.0f;
    KernelVec3 at = from;
    for (const KernelVec3& corner : corners) {
        total += distance(at, corner);
        at = corner;
    }
    return distance(at, to) > 5.0f ? 1e9f : total;
}

const char* env(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return v != nullptr ? v : fallback;
}

void report(gs::SceneCatalogSource source, const std::string& scene, std::int32_t seed) {
    source.seed_override = seed;
    const gs::PreparedScene s = gs::prepare_scene(source, scene, 1u);
    int tried = 0;
    std::string turned_down;
    for (const std::string& line : s.terrain_report) {
        if (line.find(" seed=") == std::string::npos) continue;
        ++tried;
        const auto why = line.rfind(" -- ");
        if (why != std::string::npos) turned_down += " [" + line.substr(why + 4) + "]";
    }
    if (!s.ok) {
        std::printf("seed %d FAIL after %d:%s %s\n", seed, tried, turned_down.c_str(), s.error.c_str());
        return;
    }
    const gs::GameServerGameplayConfig& config = s.config;
    std::string error;
    dtNavMesh* mesh = terrain::read_navmesh_tiles(config.navigation_mesh.artifact, &error);
    gs::PatrolNavigation navigation;
    if (mesh == nullptr || !navigation.adopt(mesh, &error)) {
        std::printf("seed %d: no navmesh: %s\n", seed, error.c_str());
        return;
    }
    const auto local = [&](KernelVec3 p) {
        return KernelVec3{p.x - config.scene_offset.x, p.y - config.scene_offset.y, p.z - config.scene_offset.z};
    };
    const KernelVec3 start = local(config.player.spawn_position);
    const KernelVec3 gate = local(config.level_gate.entrance.position);
    std::vector<KernelVec3> altars;
    KernelVec3 king = start;
    int on_canopy = 0;
    for (const gs::GameRuleConfig& rule : config.game_rules) {
        // The level's own, not the catalog's others.
        const auto& played = config.preload_director_template_ids;
        if (std::find(played.begin(), played.end(), rule.director_template_id) == played.end()) continue;
        for (const gs::GameRuleNodeConfig& node : rule.nodes) {
            // Written with a place to find, or drawn from the seed (`altars:`).
            if (node.condition_type != gs::GameRuleConditionType::kGroupActivated) continue;
            // The king's altar (a boss node) is where the king fight is.
            (node.boss.entity_template_id == 0u ? altars.emplace_back() : king) = local(node.spawn.position);
            on_canopy += node.hold_on_canopy ? 1 : 0;
        }
    }

    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has = false;
    terrain::recipe_canopy(s.terrain_recipe.recipe, &params, &canopy, &has, &error);
    std::string turns;
    float most_turns = 0.0f;
    const float rise_per_turn = params.spiral_grade_q16 / 65536.0f * 6.2831853f *
        (params.trunk_radius_mm + params.ring_band_mm / 2) / 1000.0f;
    for (const terrain::CanopyNode& n : canopy.nodes) {
        if (n.kind != terrain::CanopyNodeKind::kAnchor || canopy.anchors[static_cast<std::size_t>(n.anchor)].high != n.layer) continue;
        const float foot = gs::terrain_ground_height(s.terrain_heights, n.x_mm / 1000.0f, n.z_mm / 1000.0f);
        const float t = std::max(1.0f, (n.y_mm / 1000.0f - foot) / rise_per_turn);   // Builder::spiral
        most_turns = std::max(most_turns, t);
        char text[16];
        std::snprintf(text, sizeof(text), " %.2f", t);
        turns += text;
    }

    // Every altar in the shortest order, then the king, then the gate.
    const auto tour = [&](std::vector<KernelVec3> stops) {
        std::vector<std::size_t> order(stops.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        // Each leg walked once: from the start (the last row) or a stop, to a
        // stop or the king (the last column).
        const std::size_t n = stops.size();
        std::vector<std::vector<float>> leg(n + 1u, std::vector<float>(n + 1u));
        for (std::size_t from = 0; from <= n; ++from)
            for (std::size_t to = 0; to <= n; ++to)
                leg[from][to] = walk(navigation, from == n ? start : stops[from], to == n ? king : stops[to]);
        float best = 1e9f;
        do {
            float total = 0.0f;
            std::size_t at = n;
            for (const std::size_t i : order) total += leg[at][i], at = i;
            best = std::min(best, total + leg[at][n]);
        } while (std::next_permutation(order.begin(), order.end()));
        return best + walk(navigation, king, gate);
    };
    std::string legs;
    for (const KernelVec3& a : altars) {
        char text[96];
        // How much the ground rises and falls, and the nearest trunk, round it.
        float low = a.y, high = a.y, trunk = 1e9f;
        for (int k = 0; k < 24 * 4; ++k) {
            const float r = 3.25f * (1 + k / 24), t = k * 0.2617994f;
            const float h = gs::terrain_ground_height(s.terrain_heights, a.x + r * std::cos(t), a.z + r * std::sin(t));
            low = std::min(low, h), high = std::max(high, h);
        }
        for (const terrain::CanopyTrunk& t : canopy.trunks)
            trunk = std::min(trunk, std::hypot(a.x - t.x_mm / 1000.0f, a.z - t.z_mm / 1000.0f) - t.radius_mm / 1000.0f * params.flare_q16 / 65536.0f);
        std::snprintf(text, sizeof(text), " (%.0f,%.0f,%.0f)@%.0f~%.1f^%.0f", a.x, a.y, a.z, walk(navigation, start, a), high - low, trunk);
        legs += text;
    }
    // ROUTE_TOUR=0 leaves it out.
    const float route = std::string(env("ROUTE_TOUR", "1")) == "0" ? 0.0f : tour(altars);
    // Drawn altars: how many, how many of them up, whether the first layout
    // took them, and whether the marks (reveal) stand on the shortest walk.
    for (const gs::GameRuleConfig& rule : config.game_rules) {
        if (!rule.altars.authored()) continue;
        float marks = 1e9f, nearest = 1e9f;
        for (const gs::GameRuleNodeConfig& node : rule.nodes) {
            if (node.condition_type != gs::GameRuleConditionType::kGroupActivated || node.boss.entity_template_id != 0u) continue;
            const float w = walk(navigation, start, local(node.spawn.position));
            nearest = std::min(nearest, w);
            if (node.reward.type == gs::GameRuleRewardType::kReveal) marks = std::min(marks, w);
        }
        std::printf("seed %d altars %zu canopy %d layouts %d marks %.0f nearest %.0f\n", seed, altars.size(), on_canopy, tried, marks, nearest);
    }
    std::printf("seed %d map %016llx\n", seed, static_cast<unsigned long long>(terrain::height_grid_hash(s.terrain_heights)));
    std::printf("seed %d ok after %d:%s turns%s max %.2f | start (%.0f,%.0f) altars%s king (%.0f,%.0f) gate (%.0f,%.0f) | king-gate %.0f m walk %.0f | on canopy %d | route %.0f m %.0f s",
        seed, tried, turned_down.c_str(), turns.c_str(), most_turns, start.x, start.z, legs.c_str(), king.x, king.z, gate.x, gate.z,
        std::hypot(king.x - gate.x, king.z - gate.z), walk(navigation, king, gate), on_canopy, route, route / kRunMetersPerSecond);
    if (const char* fits = std::getenv("ROUTE_FITS"); fits != nullptr) {
        // Whether this map has room for one and for two more of each canopy
        // stamp on platforms at least this wide ("8,10,12,14", metres): the
        // most it holds at each, by the scene's own rule otherwise.
        std::printf(" | fits");
        for (const char* at = fits; *at != '\0';) {
            char* end = nullptr;
            const float radius = std::strtof(at, &end);
            if (end == at) break;
            int most = 0;
            for (int more = 1; more <= 2; ++more) {
                gs::TerrainCatalogConfig terrain = config.terrain;
                bool ok = !terrain.required_on_canopy.empty();
                for (gs::TerrainCatalogConfig::RequiredOnCanopy& up : terrain.required_on_canopy) {
                    const auto ground = std::count_if(
                        s.terrain_recipe.recipe.placements.begin(), s.terrain_recipe.recipe.placements.end(),
                        [&](const terrain::TerrainPlacement& p) { return p.stamp == up.stamp; });
                    up.count = static_cast<std::int32_t>(ground) + more;
                    up.min_radius = radius;
                }
                std::string why;
                gs::place_on_canopy(terrain, s.terrain_heights, s.terrain_recipe.recipe, &why);
                if (ok && why.empty()) most = more;
            }
            std::printf(" %g:%d", radius, most);
            at = *end == ',' ? end + 1 : end;
        }
    }
    if (std::getenv("ROUTE_CANOPY") != nullptr && !altars.empty()) {
        // The same with altars moved up: the last one on any canopy platform,
        // or the last two on any pair of them (shortest / median / longest).
        std::vector<KernelVec3> decks;
        for (const terrain::CanopyNode& n : canopy.nodes)
            if (n.kind != terrain::CanopyNodeKind::kAnchor) decks.push_back({n.x_mm / 1000.0f, n.y_mm / 1000.0f, n.z_mm / 1000.0f});
        std::vector<float> one, two;
        for (std::size_t i = 0; i < decks.size(); ++i) {
            std::vector<KernelVec3> stops(altars.begin(), altars.end() - 1);
            stops.push_back(decks[i]);
            one.push_back(tour(stops));
            for (std::size_t j = i + 1; j < decks.size(); ++j)
                if (distance(decks[i], decks[j]) > 40.0f) two.push_back(tour({altars[0], decks[i], decks[j]}));
        }
        std::printf(" | decks %zu", decks.size());
        for (auto* routes : {&one, &two}) {
            std::sort(routes->begin(), routes->end());
            if (!routes->empty())
                std::printf(", %s on them: %.0f / %.0f / %.0f m", routes == &one ? "one" : "two", routes->front(), (*routes)[routes->size() / 2], routes->back());
        }
    }
    std::printf("\n");
}

}  // namespace

int main() {
    gs::SceneCatalogSource source;
    const std::string on_disk = env("ROUTE_CATALOG", "");
    if (!on_disk.empty()) {
        source.catalog_file = on_disk;
    } else {
        const std::filesystem::path root = std::filesystem::path(env("TEST_SRCDIR", ".")) / env("TEST_WORKSPACE", "_main");
        std::ifstream stream(root / "game_server/gameplay_catalog_bundle/bundle.zip", std::ios::binary);
        source.bundle = std::make_shared<const std::vector<std::uint8_t>>(
            std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        source.entry_path = "gameplay_catalog.yaml";
    }
    int from = 1, to = 12;
    if (std::sscanf(env("ROUTE_SEEDS", "1-12"), "%d-%d", &from, &to) == 1) to = from;
    for (int seed = from; seed <= to; ++seed) {
        report(source, env("ROUTE_SCENE", "level_forest_boss"), seed);
        std::fflush(stdout);
    }
    return 0;
}
