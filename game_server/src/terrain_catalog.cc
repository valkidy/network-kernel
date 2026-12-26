#include "game_server/src/terrain_catalog.h"

#include "game_server/src/altar_layout.h"

#include <DetourNavMesh.h>
#include <zip.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>

#include <spdlog/spdlog.h>

#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_biome_roll.h"
#include "game_server/src/terrain/terrain_canopy_geometry.h"
#include "game_server/src/terrain/terrain_stamp_mesh.h"
#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/terrain/terrain_zoning.h"
#include "game_server/src/terrain/terrain_navmesh.h"
#include "game_server/src/terrain/terrain_physics.h"

namespace network_example::game_server {
namespace {

std::string hex(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string normalized(std::string path) {
    while (path.rfind("./", 0) == 0) path.erase(0, 2);
    return path;
}

}  // namespace

std::vector<std::uint8_t> read_cooked_terrain_recipe(
    const std::uint8_t* bundle_bytes, std::uint32_t bundle_size, const TerrainCatalogConfig& terrain) {
    std::vector<std::uint8_t> out;
    if (bundle_bytes == nullptr || bundle_size == 0 || terrain.recipe_entry_path.empty()) return out;
    struct Closer { void operator()(zip_t* z) const { zip_stream_close(z); } };
    std::unique_ptr<zip_t, Closer> z(zip_stream_open(reinterpret_cast<const char*>(bundle_bytes), bundle_size, 0, 'r'));
    if (!z) return out;
    const std::string want = normalized(terrain.recipe_entry_path);
    const ssize_t n = zip_entries_total(z.get());
    for (ssize_t k = 0; k < n; ++k) {
        if (zip_entry_openbyindex(z.get(), static_cast<std::size_t>(k)) != 0) continue;
        const char* name = zip_entry_name(z.get());
        if (name != nullptr && normalized(name) == want) {
            void* buf = nullptr;
            size_t size = 0;
            if (zip_entry_read(z.get(), &buf, &size) >= 0 && buf != nullptr) {
                out.assign(static_cast<std::uint8_t*>(buf), static_cast<std::uint8_t*>(buf) + size);
            }
            std::free(buf);
            zip_entry_close(z.get());
            break;
        }
        zip_entry_close(z.get());
    }
    return out;
}

std::int32_t canopy_share(
    const TerrainCatalogConfig& t, const TerrainCatalogConfig::RequiredOnCanopy& up, std::int32_t seed) {
    if (up.drawn >= 0) return up.drawn;
    return up.min + static_cast<std::int32_t>(
        terrain::program_rng_seed(seed, 0, 0xCA200000u + t.stamp_template_ids[up.stamp]) % static_cast<std::uint64_t>(up.max - up.min + 1));
}

bool generate_catalog_terrain(const TerrainCatalogConfig& t, PreparedTerrain* out, dtNavMesh** navmesh, std::string* error,
    const terrain::ContentCheck& content_check) {
    out->report.clear();
    terrain::GenerateRequest req;
    req.content_check = content_check;
    req.base = t.base;
    req.seed = t.seed;
    req.layout = t.layout;
    for (const auto& up : t.required_on_canopy) {
        const std::int32_t high = canopy_share(t, up, t.seed);
        for (terrain::RequiredStamp& q : req.layout.required)
            if (q.stamp == up.stamp) q.count = up.count - high;
        out->report.push_back("stamp " + t.library.stamps[up.stamp].name + ": " + std::to_string(high) + " of " +
            std::to_string(up.count) + " on the canopy");
    }
    req.min_stamp_count = t.min_stamp_count;
    req.max_retries = t.max_retries;
    req.accept = t.accept;
    req.fixed = t.fixed_placements;
    req.stamp_density_m2 = t.stamp_density_m2;
    req.stamp_min_share = t.stamp_min_share;
    req.stamp_count_min = t.stamp_count_min;
    req.stamp_count_max = t.stamp_count_max;
    if (!t.biome_pick.empty()) {
        // The biome and the first ground seed, both from the layout seed, so a
        // cooked or random map is the same for the same seed (D7).
        std::uint64_t total = 0;
        for (const auto& p : t.biome_pick) total += p.weight;
        std::uint64_t roll = terrain::program_rng_seed(t.seed, 0, 0xB10Eu) % total;
        const terrain::BiomeTemplate* biome = &t.biome_pick.front().biome_template;
        for (const auto& p : t.biome_pick) {
            if (roll < p.weight) { biome = &p.biome_template; break; }
            roll -= p.weight;
        }
        const std::int32_t ground_seed = static_cast<std::int32_t>(terrain::program_rng_seed(t.seed, 0, 0x6E0Du) & 0x7fffffffu);
        terrain::RollReport rolled;
        if (!terrain::roll_ground_program(*biome, ground_seed, &req.base, &rolled, error)) {
            *error = "terrain biome roll: " + *error;
            return false;
        }
        out->report.push_back(rolled.summary);
        // Stamp tags (D7c): a tagged stamp only where its biome's features
        // allow; on a `stamps: tagged_only` biome, no untagged stamp at all.
        const bool tagged_only = biome->stamps_tagged_only;
        const bool tagged = tagged_only ||
            std::any_of(t.stamp_contents.begin(), t.stamp_contents.end(), [](const StampContentConfig& c) { return c.has_biomes; });
        if (tagged) {
            req.stamp_feature_allowed = [&t, tagged_only, name = biome->name](std::uint32_t stamp, std::uint8_t feature) {
                if (stamp >= t.stamp_contents.size()) return false;
                const StampContentConfig& c = t.stamp_contents[stamp];
                return (c.has_biomes || !tagged_only) && c.allows(name, feature);
            };
        }
        // A tagged-only biome draws its layout from the stamps tagged for it
        // (within the scene's pool, if any): drawing the others would only
        // leave their slots empty. None yet (its own stamps still to be
        // authored): a map with no stamps -- and so no stamp nests -- when the
        // scene allows none, else refused.
        std::vector<std::uint32_t> biome_pool;
        if (tagged_only) {
            const auto names_biome = [&](const StampContentConfig& c) {
                return c.has_biomes && std::any_of(c.biomes.begin(), c.biomes.end(),
                    [&](const StampContentConfig::BiomeFeatures& b) { return b.biome == biome->name && !b.features.empty(); });
            };
            for (std::uint32_t k = 0; k < t.stamp_contents.size(); ++k) {
                const auto& pool = req.layout.stamp_pool;
                if (names_biome(t.stamp_contents[k]) && (pool.empty() || std::find(pool.begin(), pool.end(), k) != pool.end()))
                    biome_pool.push_back(k);
            }
            if (!biome_pool.empty()) req.layout.stamp_pool = biome_pool;
            for (const terrain::RequiredStamp& q : t.layout.required)
                if (!names_biome(t.stamp_contents[q.stamp])) {
                    *error = "terrain biome " + biome->name + " takes only stamps tagged for it, and the scene requires stamp " +
                        t.library.stamps[q.stamp].name + ", which is not";
                    return false;
                }
        }
        if (tagged_only && biome_pool.empty()) {
            const bool by_area = t.stamp_density_m2 > 0.0;
            if (by_area ? t.stamp_count_min > 0 : t.min_stamp_count > 0) {
                *error = "terrain biome " + biome->name + " takes only stamps tagged for it and no stamp (in the pool) is; its scene needs stamps min 0";
                return false;
            }
            out->report.push_back("biome " + biome->name + ": no stamp is tagged for it, none drawn");
            req.stamp_density_m2 = 0.0;
            req.layout.stamp_count = 0;
            req.min_stamp_count = 0;
        }
        if (t.max_grounds > 1) {
            req.max_grounds = t.max_grounds;
            req.stamp_retries_per_ground = t.stamp_retries_per_ground;
            req.next_ground = terrain::biome_ground_source(*biome, ground_seed);
        }
    }
    const std::uint64_t library_hash = terrain::terrain_library_hash(t.library);
    if (!t.fallback_recipe.empty()) {
        terrain::StoredRecipe fb;
        if (!terrain::parse_recipe(t.fallback_recipe, &fb, error)) {
            *error = "terrain fallback_recipe: " + *error;
            return false;
        }
        if (fb.library_hash != library_hash) {
            *error = "terrain fallback_recipe was made from a different stamp / ground library (" +
                hex(fb.library_hash) + ", this build " + hex(library_hash) + "): regenerate it";
            return false;
        }
        req.fallback = fb.recipe;
        req.fallback_hash = fb.heights_hash;
    }
    terrain::GenerateResult res;
    const bool ok = terrain::generate_terrain(req, t.library, &res, error);
    for (const terrain::AttemptReport& a : res.attempts) out->report.push_back(terrain::format_attempt(a, t.library));
    if (!ok) return false;
    out->recipe.recipe = std::move(res.recipe);
    out->recipe.library_hash = library_hash;
    out->recipe.heights_hash = res.hash;
    out->heights = std::move(res.heights);
    out->generated = true;
    if (navmesh != nullptr) {
        *navmesh = res.navmesh;
    } else {
        dtFreeNavMesh(res.navmesh);
    }
    return true;
}

bool prepare_catalog_terrain(GameServerGameplayConfig* config, std::span<const std::uint8_t> cooked,
    TerrainRole role, PreparedTerrain* out, std::string* error) {
    const TerrainCatalogConfig& t = config->terrain;
    *out = PreparedTerrain{};
    if (!t.enabled) {
        *error = "catalog has no terrain";
        return false;
    }
    // How many altars there are decides what the map must hold.
    if (!roll_altars(config, error)) return false;
    dtNavMesh* nav = nullptr;
    // A recipe with a ground program: its fields, built once here for the
    // compose and (on a server) the navmesh bake's blocked samples.
    terrain::BiomeFields fields;
    bool have_fields = false;
    if (!cooked.empty()) {
        if (!terrain::parse_recipe(cooked, &out->recipe, error)) {
            *error = t.recipe_entry_path + ": " + *error;
            return false;
        }
        const std::uint64_t library_hash = terrain::terrain_library_hash(t.library);
        if (out->recipe.library_hash != library_hash) {
            *error = t.recipe_entry_path + " was cooked from a different stamp / ground library (" +
                hex(out->recipe.library_hash) + ", this build " + hex(library_hash) + ")";
            return false;
        }
        if (out->recipe.recipe.program.active()) {
            if (!terrain::build_biome_fields(out->recipe.recipe, terrain::builtin_modules(), &fields, error)) {
                *error = t.recipe_entry_path + ": " + *error;
                return false;
            }
            have_fields = true;
        }
        if (!terrain::compose(out->recipe.recipe, t.library, &out->heights, error, nullptr, have_fields ? &fields : nullptr)) {
            *error = t.recipe_entry_path + ": " + *error;
            return false;
        }
        const std::uint64_t hash = terrain::height_grid_hash(out->heights);
        if (hash != out->recipe.heights_hash) {
            *error = t.recipe_entry_path + " composes to " + hex(hash) + ", recorded " + hex(out->recipe.heights_hash) +
                ": this build composes the map differently";
            return false;
        }
    } else if (role == TerrainRole::kClient) {
        *error = "the bundle has no cooked terrain recipe at " + t.recipe_entry_path;
        return false;
    } else if (!generate_catalog_terrain(t, out, &nav, error,
                   [config](const terrain::TerrainRecipe& r, const terrain::HeightGrid& h) {
                       std::string why = check_stamp_contents(*config, r);
                       if (why.empty()) place_on_canopy(config->terrain, h, r, &why);
                       return why;
                   })) {
        return false;
    } else if (out->recipe.recipe.program.active()) {
        // The accepted map's fields: its features, and the large navmesh's
        // blocked samples (the shared mesh had them inside generate_terrain).
        if (!terrain::build_biome_fields(out->recipe.recipe, terrain::builtin_modules(), &fields, error)) {
            dtFreeNavMesh(nav);
            return false;
        }
        have_fields = true;
    }
    if (have_fields && fields.zone.size() == out->heights.cm.size()) {
        const auto& program = out->recipe.recipe.program;
        out->features.resize(fields.zone.size());
        for (std::size_t s = 0; s < fields.zone.size(); ++s) {
            const std::uint8_t zone = fields.zone[s];
            const std::uint8_t feature = zone < std::size(program.feature_ids) ? program.feature_ids[zone] : 0u;
            out->features[s] = static_cast<std::uint8_t>(feature | (fields.blocked[s] != 0 ? kSampleOutcrop : 0u));
        }
    }

    // The canopy's collision, rebuilt from the recipe on both sides; a client
    // whose build makes other geometry than the server's is refused here.
    bool has_canopy = false;
    if (!terrain::canopy_extras_for_recipe(out->recipe.recipe, out->heights, &out->canopy, &has_canopy, error)) {
        *error = t.recipe_entry_path + ": " + *error;
        dtFreeNavMesh(nav);
        return false;
    }
    // Stamp meshes (NKSM) join the canopy in the static scene: collision and
    // navmesh both. out->canopy stays canopy-only (clients draw it).
    terrain::StaticExtras world = out->canopy;
    const bool has_stamp_meshes = terrain::append_stamp_meshes(out->recipe.recipe, t.library, &world) > 0;
    const bool has_extras = has_canopy || has_stamp_meshes;
    terrain::TerrainArtifactOptions artifact_options;
    if (has_extras) artifact_options.extras = &world;
    terrain::TerrainArtifactStats stats;
    if (!terrain::build_static_scene_artifact(out->heights, artifact_options, &out->collision_artifact, &stats, error)) {
        dtFreeNavMesh(nav);
        return false;
    }
    if (role == TerrainRole::kServer) {
        if (nav == nullptr) {
            terrain::NavBakeStats bake;
            terrain::NavBakeParams np;
            if (have_fields) np.blocked = &fields.blocked;
            if (has_extras) np.extras = &world;
            nav = terrain::bake_terrain_navmesh(out->heights, np, &bake, error);
            if (nav == nullptr) return false;
        }
        config->navigation_mesh.artifact = terrain::write_navmesh_tiles(*nav);
        // Wide bodies get their own mesh (NavigationMeshConfig::large_artifact).
        terrain::NavBakeStats large_bake;
        terrain::NavBakeParams large;
        large.agent_radius = kLargeAgentNavRadiusMeters;
        if (have_fields) large.blocked = &fields.blocked;
        if (has_extras) large.extras = &world;   // wide bodies may climb too (impl plan D3)
        dtNavMesh* wide = terrain::bake_terrain_navmesh(out->heights, large, &large_bake, error);
        if (wide == nullptr) {
            dtFreeNavMesh(nav);
            return false;
        }
        config->navigation_mesh.large_artifact = terrain::write_navmesh_tiles(*wide);
        dtFreeNavMesh(wide);
        spdlog::info("large-agent navmesh: radius {} m, {} tiles, {} polys, {:.0f} ms", kLargeAgentNavRadiusMeters,
            large_bake.tiles, large_bake.polys, large_bake.bake_ms);
    }
    dtFreeNavMesh(nav);
    return true;
}

}  // namespace network_example::game_server
