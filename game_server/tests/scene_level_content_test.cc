// What a generated level puts on its map (docs/SCENE_TABLE_PLAYABLE_LOOP_PLAN.md
// L4), over many seeds, because nothing else refuses a spawn in mid-air or
// underground: the spawn at the map's centre with no stamp over it, the return
// gate and the nests on the ground, reachable from the spawn, and stamp sites
// landing where the recipe's turn and mirror really put the stamp.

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

#include "game_server/src/agent_runtime_manager.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain_catalog.h"
#include "game_server/src/scene_table.h"

namespace {

namespace gs = network_example::game_server;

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
        // comes out over the spawn, heading away from it: on the ground, or
        // a sky hatch hanging 4 m up, pointing down.
        const gs::SceneGatePose& way_back = config.level_gate.entrance;
        const KernelVec3 gate = way_back.position;
        require(gate.x == spawn.x + 3.0f && gate.z == spawn.z);
        require(std::fabs(gate.y - ground(gate.x, gate.z)) < 0.01f);
        require(way_back.forward.x == 1.0f && way_back.forward.z == 0.0f);
        const gs::SceneGatePose& way_in = config.level_gate.arrival;
        require(way_in.position.x == spawn.x && way_in.position.z == spawn.z);
        const bool sky = config.level_gate.arrival_kind == gs::SceneArrivalKind::kSkyHatch;
        require(way_in.grounded == !sky && way_in.has_rotation);
        require(std::fabs(way_in.position.y - (ground(spawn.x, spawn.z) + (sky ? 4.0f : 0.0f))) < 0.05f);
        require(way_in.forward.x < -0.4f && std::fabs(way_in.forward.z) < 0.01f);
        require(sky ? way_in.forward.y < -0.7f : way_in.forward.x < -0.99f);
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
    std::size_t outcrops_seen = 0;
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
            rock += (v & 0x7Fu) == gs::terrain::kFeatureRock;
            outcrop += (v & gs::kSampleOutcrop) != 0u;
        }
        require((outcrop > 0u) == (rock > 0u));
        // The forest's canopy (giantwood K7): generated by the server, in the
        // recipe, rebuilt by the client to the same mesh hash.
        if (biome == gs::terrain::kBiomeForest) {
            gs::terrain::CanopyParams cp;
            gs::terrain::CanopyStructures cs;
            bool has = false;
            std::string error;
            require(gs::terrain::recipe_canopy(recipe, &cp, &cs, &has, &error) && has);
            require(!cs.nodes.empty() && !cs.trunks.empty() && cs.mesh_hash != 0u);
            std::printf("seed %2d: canopy %zu nodes, %zu roads, %zu trunks%s; server prepare %.0f ms (generation, both navmeshes)\n", seed,
                cs.nodes.size(), cs.roads.size(), cs.trunks.size(), cs.layer1_only ? " (layer 1 only)" : "", server_ms);
        }
        outcrops_seen += outcrop;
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
}

}  // namespace

int main() {
    auto bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    // Every size of the random level (scene templates 4-7). The 216 m one gets
    // the most seeds; a big map costs up to ~1.6 s a seed, so the others get a
    // few each.
    check_level(bundle, "level_random", 216.0f, 30);
    check_level(bundle, "level_random_432", 432.0f, 5);
    check_level(bundle, "level_random_648", 648.0f, 5);
    check_level(bundle, "level_random_864", 864.0f, 5);
    // The biome levels: desert and highland at 648 and 1440 m, forest at 648 m.
    check_level(bundle, "level_desert_648", 648.0f, 3);
    check_level(bundle, "level_highland_648", 648.0f, 3);
    check_biome_level(bundle, "level_desert_648", 1, 2, 24, 3);
    check_biome_level(bundle, "level_highland_648", 2, 2, 24, 3);
    check_biome_level(bundle, "level_desert_1440", 1, 4, 48, 2);
    check_biome_level(bundle, "level_highland_1440", 2, 4, 48, 2);
    check_biome_level(bundle, "level_forest_648", 3, 2, 24, 3);
    std::printf("scene_level_content_test passed\n");
    return 0;
}
