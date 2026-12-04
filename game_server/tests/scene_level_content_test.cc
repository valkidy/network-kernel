// What a generated level puts on its map (docs/SCENE_TABLE_PLAYABLE_LOOP_PLAN.md
// L4), over many seeds, because nothing else refuses a spawn in mid-air or
// underground: the spawn at the map's centre with no stamp over it, the return
// gate and the nests on the ground, reachable from the spawn, and stamp sites
// landing where the recipe's turn and mirror really put the stamp.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "game_server/public/game_server_types.h"
#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain_catalog.h"
#include "game_server/src/scene_table.h"

namespace {

namespace gs = network_example::game_server;

// The canopy biomes: the forest (3) and the forest alone on small maps
// (4_biome_forest_solo.yaml, user 2026-12-04).
bool is_forest(std::uint16_t biome) { return biome == gs::terrain::kBiomeForest || biome == 4u; }

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "scene_level_content_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

constexpr const char* kEntry = "gameplay_catalog.yaml";
constexpr std::uint32_t kSlot = 1u;

std::vector<std::uint8_t> read_bundle() {
    std::ifstream in("game_server/gameplay_catalog_bundle/bundle.zip", std::ios::binary);
    require(in.good());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// One random level, generated from `seeds` seeds, which must come out
// `size_meters` a side.
void check_level(const std::shared_ptr<const std::vector<std::uint8_t>>& bundle, const char* level,
    float size_meters, int seeds) {
    std::printf("=== %s (%.0f m)\n", level, size_meters);
    int nests_total = 0;
    int reachable_total = 0;
    int stamps_checked = 0;
    for (int seed = 1; seed <= seeds; ++seed) {
        gs::SceneCatalogSource source;
        source.bundle = bundle;
        source.entry_path = kEntry;
        source.seed_override = seed;
        gs::PreparedScene scene = gs::prepare_scene(source, level, kSlot);
        if (!scene.ok) std::fprintf(stderr, "%s seed %d: %s\n", level, seed, scene.error.c_str());
        require(scene.ok);
        const gs::GameServerGameplayConfig& config = scene.config;
        const gs::terrain::TerrainRecipe& recipe = scene.terrain_recipe.recipe;
        require(std::fabs(static_cast<float>(recipe.cells_x) * 0.3f - size_meters) < 0.01f);
        require(std::fabs(static_cast<float>(recipe.cells_z) * 0.3f - size_meters) < 0.01f);
        const float half = size_meters * 0.5f;
        const float offset = gs::kSceneSlotSpacing;
        const auto ground = [&](float world_x, float z) {
            return gs::terrain_ground_height(scene.terrain_heights, world_x - offset, z);
        };
        require(config.terrain.layout.center_clear_m > 0.0);

        // The spawn: beside the arrival (level_arrival.h) -- the reachable
        // ground nearest the middle of the map -- on the ground, nothing
        // built on it.
        const KernelVec3 spawn = config.player.spawn_position;
        require(config.player.has_spawn_position);
        require(config.level_gate.arrival_kind != gs::SceneArrivalKind::kDefault);
        require(std::hypot(spawn.x - offset, spawn.z) < 24.0f);
        require(std::fabs(spawn.y - (ground(spawn.x, spawn.z) + 1.5f)) < 0.01f);
        const float clear = static_cast<float>(config.terrain.layout.center_clear_m);
        for (const gs::terrain::TerrainPlacement& p : recipe.placements) {
            const float edge = static_cast<float>(config.terrain.library.stamps[p.stamp].cells_x) * 0.3f;
            const float x0 = static_cast<float>(p.x_cells * 0.3 - recipe.cells_x * 0.15);
            const float z0 = static_cast<float>(p.z_cells * 0.3 - recipe.cells_z * 0.15);
            require(x0 >= clear || x0 + edge <= -clear || z0 >= clear || z0 + edge <= -clear);
        }

        // The way back: 3 m along +x, facing +x, on the ground; the way in
        // comes out over the spawn, heading away from it: on the ground, a
        // flat hatch lifted 2.5 m, or a sky hatch hanging 4 m up; both
        // hatches keep their height and drop their arrivals.
        const gs::SceneGatePose& way_back = config.level_gate.entrance;
        const KernelVec3 gate = way_back.position;
        require(gate.x == spawn.x + 3.0f && gate.z == spawn.z);
        require(std::fabs(gate.y - ground(gate.x, gate.z)) < 0.01f);
        require(way_back.forward.x == 1.0f && way_back.forward.z == 0.0f);
        const gs::SceneGatePose& way_in = config.level_gate.arrival;
        require(way_in.position.x == spawn.x && way_in.position.z == spawn.z);
        const bool sky = config.level_gate.arrival_kind == gs::SceneArrivalKind::kSkyHatch;
        const bool flat = config.level_gate.arrival_kind == gs::SceneArrivalKind::kFlatHatch;
        const bool lifted = sky || flat;
        require(way_in.grounded == !lifted && way_in.has_rotation);
        require(std::fabs(way_in.position.y - (ground(spawn.x, spawn.z) + (sky ? 4.0f : flat ? 2.5f : 0.0f))) < 0.05f);
        require(way_in.forward.x < -0.4f && std::fabs(way_in.forward.z) < 0.01f);
        require(lifted ? way_in.forward.y < -0.7f : way_in.forward.x < -0.99f);
        std::printf("    arrival kind %d\n", static_cast<int>(config.level_gate.arrival_kind));

        // Stamp points land where the composed map really has that stamp.
        for (const gs::terrain::TerrainPlacement& p : recipe.placements) {
            const gs::terrain::StampAsset& stamp = config.terrain.library.stamps[p.stamp];
            for (const float share : {0.3f, 0.45f, 0.62f}) {
                const std::int32_t i = static_cast<std::int32_t>(static_cast<float>(stamp.cells_x) * share);
                const std::int32_t j = static_cast<std::int32_t>(static_cast<float>(stamp.cells_x) * (1.0f - share * 0.7f));
                const gs::StampSiteConfig site{static_cast<float>(i) * 0.3f, static_cast<float>(j) * 0.3f};
                const KernelVec3 at = gs::stamp_site_on_map(recipe, p, stamp, site);
                const float want = static_cast<float>(p.base_cm + stamp.at(i, j)) / 100.0f;
                const float got = gs::terrain_ground_height(scene.terrain_heights, at.x, at.z);
                if (std::fabs(want - got) > 0.02f) {
                    std::fprintf(stderr, "seed %d stamp %s turns %d mirror %d: want %.2f got %.2f\n",
                        seed, stamp.name.c_str(), p.turns, p.mirror ? 1 : 0, want, got);
                }
                require(std::fabs(want - got) <= 0.02f);
                ++stamps_checked;
            }
        }

        // Nests: on the ground, inside the map, and the player can walk to them.
        gs::PatrolNavigation navigation;
        std::string error;
        require(navigation.load(config.navigation_mesh.artifact, &error));
        navigation.set_origin(config.scene_offset);
        KernelVec3 snapped{};
        require(navigation.snap(spawn, 4.0f, &snapped));
        require(!config.level_nests.positions.empty());
        require(config.level_nests.positions.size() <= config.level_nests.max_count);
        int reachable = 0;
        for (const KernelVec3& nest : config.level_nests.positions) {
            require(std::fabs(nest.y - ground(nest.x, nest.z)) < 0.01f);
            // Inside the map, which is centred on the slot.
            require(std::fabs(nest.x - offset) < half && std::fabs(nest.z) < half);
            gs::PatrolRouteRequest route;
            route.start = spawn;
            route.end = nest;
            route.snap_half_extent_meters = 3.0f;
            std::vector<KernelVec3> waypoints;
            if (navigation.find_route(route, &waypoints)) ++reachable;
        }
        nests_total += static_cast<int>(config.level_nests.positions.size());
        reachable_total += reachable;
        printf("seed %2d: stamps %2zu, nests %zu (%d reachable), spawn y %.2f\n", seed, recipe.placements.size(),
            config.level_nests.positions.size(), reachable, spawn.y);
        require(reachable >= 1);
    }
    std::printf("%s, %d seeds: %d stamp points matched, %d of %d nests reachable\n", level, seeds, stamps_checked,
        reachable_total, nests_total);
}

// The biome levels (scene templates 8-11, D7): the server rolls `biome` from
// the seed, the stamp count stays within the scene's [lo, hi], and a client
// preparing the same scene from the recipe the server sends composes the same
// ground.
void check_biome_level(const std::shared_ptr<const std::vector<std::uint8_t>>& bundle, const char* level, std::uint16_t biome,
    std::size_t lo, std::size_t hi, int seeds) {
    std::printf("=== %s (biome roll)\n", level);
    std::size_t outcrops_seen = 0, stamps_in_forest = 0;
    for (int seed = 1; seed <= seeds; ++seed) {
        gs::SceneCatalogSource source;
        source.bundle = bundle;
        source.entry_path = kEntry;
        source.seed_override = seed;
        const auto t0 = std::chrono::steady_clock::now();
        gs::PreparedScene server = gs::prepare_scene(source, level, kSlot);
        const double server_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!server.ok) std::fprintf(stderr, "seed %d: %s\n", seed, server.error.c_str());
        require(server.ok);
        const gs::terrain::TerrainRecipe& recipe = server.terrain_recipe.recipe;
        require(recipe.program.active() && recipe.program.biome == biome);
        require(recipe.placements.size() >= lo && recipe.placements.size() <= hi);
        require(!server.recipe_bytes.empty());
        gs::PreparedScene client = gs::prepare_scene(source, level, kSlot, gs::TerrainRole::kClient,
            std::span<const std::uint8_t>(server.recipe_bytes));
        if (!client.ok) std::fprintf(stderr, "client seed %d: %s\n", seed, client.error.c_str());
        require(client.ok);
        require(gs::terrain::height_grid_hash(client.terrain_heights) == server.terrain_recipe.heights_hash);
        // Per-sample features: one per height sample, the same on both ends,
        // and an outcrop body only inside the rock feature's reach.
        require(server.terrain_features.size() == server.terrain_heights.cm.size());
        require(client.terrain_features == server.terrain_features);
        std::size_t rock = 0, outcrop = 0;
        for (const std::uint8_t v : server.terrain_features) {
            rock += (v & 0x7Fu) == GAME_SERVER_TERRAIN_FEATURE_ROCK;
            outcrop += (v & gs::kSampleOutcrop) != 0u;
        }
        // Trunk interiors are blocked too (giantwood K4), so a forest has
        // outcrop samples without rock (the forest alone has no rock at all).
        require(is_forest(biome) ? (rock == 0u || outcrop > 0u) : (outcrop > 0u) == (rock > 0u));
        // The forest's canopy (giantwood K7): generated by the server, in the
        // recipe, rebuilt by the client to the same mesh hash.
        if (is_forest(biome)) {
            gs::terrain::CanopyParams cp;
            gs::terrain::CanopyStructures cs;
            bool has = false;
            std::string error;
            require(gs::terrain::recipe_canopy(recipe, &cp, &cs, &has, &error) && has);
            require(!cs.nodes.empty() && !cs.trunks.empty() && cs.mesh_hash != 0u);
            std::printf("seed %2d: canopy %zu nodes, %zu roads, %zu trunks%s; server prepare %.0f ms (generation, both navmeshes)\n", seed,
                cs.nodes.size(), cs.roads.size(), cs.trunks.size(), cs.layer1_only ? " (layer 1 only)" : "", server_ms);
            // Trees clear stamps (user 2026-12-03): nothing of the canopy on
            // the ground over any stamp's claim (footprint + ring) -- no trunk
            // with its flare, no spiral -- while roads and platforms may pass
            // over it 10 m up or more, so layer 2 keeps its room.
            const std::int64_t half_x = static_cast<std::int64_t>(recipe.cells_x) * 150, half_z = static_cast<std::int64_t>(recipe.cells_z) * 150;
            const auto& stamps = server.config.terrain.library.stamps;
            const std::int32_t sx = server.terrain_heights.samples_x;
            for (const gs::terrain::TerrainPlacement& p : recipe.placements) {
                const std::int64_t e = static_cast<std::int64_t>(std::max(stamps[p.stamp].cells_x, stamps[p.stamp].cells_z)) * 300;
                const std::int64_t x0 = static_cast<std::int64_t>(p.x_cells) * 300 - half_x - p.ring_mm, x1 = x0 + e + 2 * p.ring_mm;
                const std::int64_t z0 = static_cast<std::int64_t>(p.z_cells) * 300 - half_z - p.ring_mm, z1 = z0 + e + 2 * p.ring_mm;
                const auto off = [&](std::int64_t x, std::int64_t z) {
                    const double dx = static_cast<double>(std::max<std::int64_t>({x0 - x, 0, x - x1}));
                    const double dz = static_cast<double>(std::max<std::int64_t>({z0 - z, 0, z - z1}));
                    return std::hypot(dx, dz);
                };
                // In the forest: the stamp's centre sample is forest floor.
                const std::int32_t ci = p.x_cells + static_cast<std::int32_t>(e / 600), cj = p.z_cells + static_cast<std::int32_t>(e / 600);
                if ((server.terrain_features[static_cast<std::size_t>(cj) * static_cast<std::size_t>(sx) + static_cast<std::size_t>(ci)] & 0x7Fu) ==
                    GAME_SERVER_TERRAIN_FEATURE_PLAIN)
                    ++stamps_in_forest;
                for (const gs::terrain::CanopyTrunk& t : cs.trunks) {
                    const bool spiral = t.kind == gs::terrain::CanopyTrunkKind::kEntrance || t.kind == gs::terrain::CanopyTrunkKind::kLayerSpiral;
                    const double r = std::max(t.radius_mm * (cp.flare_q16 / 65536.0),
                        spiral ? static_cast<double>(cp.trunk_radius_mm + cp.ring_band_mm) : 0.0);
                    if (off(t.x_mm, t.z_mm) <= r) std::fprintf(stderr, "seed %d: trunk at (%d, %d) r %d over a stamp\n", seed, t.x_mm, t.z_mm, t.radius_mm);
                    require(off(t.x_mm, t.z_mm) > r);
                }
                for (const gs::terrain::CanopyRoad& r : cs.roads)
                    for (int k = 0; k <= 8; ++k) {
                        const double t = k / 8.0, u = 1.0 - t;
                        const double w[4] = {u * u * u, 3 * u * u * t, 3 * u * t * t, t * t * t};
                        double x = 0, z = 0;
                        for (int c = 0; c < 4; ++c) { x += w[c] * r.ctrl_mm[c][0]; z += w[c] * r.ctrl_mm[c][1]; }
                        // Over a clearing: 10 m of headroom at least.
                        if (off(static_cast<std::int64_t>(x), static_cast<std::int64_t>(z)) > cp.road_width_mm / 2.0) continue;
                        const std::int32_t gi = static_cast<std::int32_t>((x + static_cast<double>(half_x)) / 300.0);
                        const std::int32_t gj = static_cast<std::int32_t>((z + static_cast<double>(half_z)) / 300.0);
                        require(r.y_mm[k] - server.terrain_heights.at(gi, gj) * 10 >= 10000);
                    }
            }
        }
        outcrops_seen += outcrop;
        if (is_forest(biome)) std::printf("seed %2d: %zu stamps in the forest so far, canopy clear of every claim\n", seed, stamps_in_forest);
        std::printf("seed %2d: %zu stamps, %zu bytes of recipe, client hash matches\n", seed, recipe.placements.size(),
            server.recipe_bytes.size());
        // Wide bodies path on the level's large mesh, everything else on the
        // shared one (NavigationMeshConfig::large_artifact).
        if (seed == 1) {
            require(!server.config.navigation_mesh.large_artifact.empty() && client.config.navigation_mesh.large_artifact.empty());
            const auto id_of = [&](const char* name) {
                for (const gs::EntityTemplateConfig& t : server.config.entity_templates)
                    if (t.name == name) return t.actor_template_id;
                require(false);
                return 0u;
            };
            const gs::AgentRuntimeManager manager(nullptr, server.config);
            const gs::PatrolNavigation* shared = &manager.patrol_navigation();
            require(shared->valid());
            for (const char* wide : {"gingerbread_giant", "quadruped_actor"}) {
                const gs::PatrolNavigation& nav = manager.navigation_for_template(id_of(wide));
                require(&nav != shared && nav.valid());
            }
            require(&manager.navigation_for_template(id_of("chaser_grunt")) == shared);
            std::printf("  large-agent mesh: %zu bytes (shared %zu)\n", server.config.navigation_mesh.large_artifact.size(),
                server.config.navigation_mesh.artifact.size());
        }
    }
    std::printf("%s: %zu outcrop samples over the seeds\n", level, outcrops_seen);
    // The forest takes only forest-tagged stamps (stamps: tagged_only) and
    // none is tagged yet: no stamp at all, so no stamp in the forest. The
    // trunk / road clearance above runs again once forest stamps exist.
    if (is_forest(biome)) require(stamps_in_forest == 0u);
}

}  // namespace

int main() {
    auto bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    // The painted ground with a random layout (scene template 103, what the
    // retired random level 4 was): the most seeds, it is the cheapest map.
    check_level(bundle, "random_terrain_test", 216.0f, 30);
    // The biome levels: desert and highland at 648 and 1440 m, forest at 648 m,
    // forest alone at 216 m.
    check_level(bundle, "level_desert_648", 648.0f, 3);
    check_level(bundle, "level_highland_648", 648.0f, 3);
    check_biome_level(bundle, "level_desert_648", 1, 2, 24, 3);
    check_biome_level(bundle, "level_highland_648", 2, 2, 24, 3);
    check_biome_level(bundle, "level_desert_1440", 1, 4, 48, 2);
    check_biome_level(bundle, "level_highland_1440", 2, 4, 48, 2);
    check_biome_level(bundle, "level_forest_648", 3, 0, 0, 3);
    check_biome_level(bundle, "level_forest_216", 4, 0, 0, 3);
    std::printf("scene_level_content_test passed\n");
    return 0;
}
