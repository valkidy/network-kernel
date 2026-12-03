// Measurement only (D6c): generation failure rates for the production biome
// roll (terrain_biome_roll.h), comparable to the desert P0 prototype's
// (docs/DESERT_BIOME_PLAN.md §10.8, random_ground_measure on claude/desert-p0):
// the scene template's layout, accept rules, library and per_map_limits, its
// map resized to <map_m> with the scene's terrace (at least 32 levels), the ground rolled per seed.
//
//   bazel run -c opt //game_server:biome_ground_measure -- \
//       <scene> desert|highland <seeds> <map_m> [stamps] [min_stamps]
//   env: GROUNDS=<n>        two-tier retry, n grounds (biome_ground_source)
//        STAMP_RETRIES=<n>  layouts per ground and stage (default 3)
//        DENSITY=<m2>       stamp count by usable area (§8.2; min share 0.83)
//        DENSITY_MIN / DENSITY_MAX  bounds on that count (0 = none)
//        NO_CARVE=1                 stamps work around outcrops (no carving)
//        ROCK_SPACING=<lo>,<hi>     the built-in template with rock.spacing set
//        ROCK_PASSAGE=<lo>,<hi>     ... rock.passage (whole metres)
//        ROCK_RADIUS=<min>,<max>    ... rock.radius_min / radius_max (whole metres)
//        RIDGE_LIFT=<lo>,<hi>       ... ridge.lift (levels); 0,0 = no plateau
//        RIDGE_LEVELS=<lo>,<hi>     ... ridge.levels
//        ROAD_SPACING=<m>           ... roads.spacing (whole metres)
//        ROAD_MINMAX=<min>,<max>    ... roads.min / roads.max
//        CANYON_LENGTH=<lo>,<hi>    ... canyon.length_percent
//        CANYON_CAP=<m>             ... canyon.length_cap (whole metres)
//        CANYON_COUNT=<n>,<large>   ... canyon.count / count_large
//        SEED_FROM=<s>      first seed (default 1)
//        HEIGHTS_DIR=<dir>  per accepted map: <biome>_<edge>m_s<seed>_cm.i16 (every
//                           0.3 m sample, cm, little-endian) and _zone.u8 (its
//                           zone's feature id; 9 = blocked), for previews
//
// Per failed attempt the reason is classified as the prototype did: placed
// (stamps did not fit), reach, unreachable, seam, limits (per_map_limits).

#include <DetourNavMesh.h>

#include <chrono>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_biome_roll.h"
#include "game_server/src/terrain/terrain_zoning.h"
#include "game_server/src/terrain/terrain_generate.h"

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: biome_ground_measure <scene> desert|highland <seeds> <map_m> [stamps] [min_stamps]\n");
        return 2;
    }
    const std::string scene = argv[1], biome_name = argv[2];
    const int seeds = std::atoi(argv[3]);
    const double map_m = std::atof(argv[4]);
    const int stamps = argc > 5 ? std::atoi(argv[5]) : 0;
    const int min_stamps = argc > 6 ? std::atoi(argv[6]) : 0;
    const std::uint16_t biome_id = biome_name == "desert" ? terrain::kBiomeDesert : terrain::kBiomeHighland;
    terrain::BiomeTemplate biome = *terrain::builtin_biome_template(biome_id);
    const auto two = [](const char* v) {
        return terrain::IntRange{std::atoi(v), std::atoi(std::strchr(v, ',') ? std::strchr(v, ',') + 1 : v)};
    };
    if (const char* v = std::getenv("ROCK_SPACING")) biome.rock_spacing_m = two(v);
    if (const char* v = std::getenv("ROCK_PASSAGE")) biome.rock_passage_m = two(v);
    if (const char* v = std::getenv("ROCK_RADIUS")) {   // min,max in whole metres
        const terrain::IntRange r = two(v);
        biome.rock_radius_min_mm = r.lo * 1000;
        biome.rock_radius_max_mm = r.hi * 1000;
    }
    if (const char* v = std::getenv("RIDGE_LIFT")) biome.ridge_lift = two(v);            // levels
    if (const char* v = std::getenv("RIDGE_LEVELS")) biome.ridge_levels = two(v);
    if (const char* v = std::getenv("ROAD_SPACING")) biome.road_spacing_mm = std::atoi(v) * 1000LL;
    if (const char* v = std::getenv("ROAD_MINMAX")) {   // min,max
        const terrain::IntRange c = two(v);
        biome.road_min = static_cast<std::int32_t>(c.lo);
        biome.road_max = static_cast<std::int32_t>(c.hi);
    }
    if (const char* v = std::getenv("CANYON_LENGTH")) biome.canyon_length_pct = two(v);   // percent of the edge
    if (const char* v = std::getenv("CANYON_CAP")) biome.canyon_length_cap_mm = std::atoi(v) * 1000LL;
    if (const char* v = std::getenv("CANYON_COUNT")) {   // count,count_large
        const terrain::IntRange c = two(v);
        biome.canyon_count = static_cast<std::int32_t>(c.lo);
        biome.canyon_count_large = static_cast<std::int32_t>(c.hi);
    }
    const int grounds = std::getenv("GROUNDS") ? std::atoi(std::getenv("GROUNDS")) : 1;
    const int retries = std::getenv("STAMP_RETRIES") ? std::atoi(std::getenv("STAMP_RETRIES")) : 3;
    const double density = std::getenv("DENSITY") ? std::atof(std::getenv("DENSITY")) : 0.0;
    const int seed_from = std::getenv("SEED_FROM") ? std::atoi(std::getenv("SEED_FROM")) : 1;

    gs::GameServerGameplayConfig config =
        gs::load_scene_template_config_from_catalog_file("game_server/gameplay_catalog/gameplay_catalog.yaml", scene);
    gs::TerrainCatalogConfig& t = config.terrain;
    if (stamps > 0) t.layout.stamp_count = stamps;
    if (min_stamps > 0) {
        t.min_stamp_count = min_stamps < t.layout.stamp_count ? min_stamps : 0;
        t.accept.min_placed = min_stamps;
    }
    terrain::TerrainRecipe base = t.base;
    base.placements.clear();
    base.cells_x = base.cells_z = static_cast<std::int32_t>(std::lround(map_m * 10.0 / 3.0));
    base.terrace.levels = std::max(32, base.terrace.levels);   // the scene's, at least 32
    std::printf("scene %s, %s %.0f m, seeds %d..%d, stamps %d (min %d), retries %d, grounds %d x %d, density %.0f m2\n", scene.c_str(),
        biome_name.c_str(), map_m, seed_from, seed_from + seeds - 1, t.layout.stamp_count, t.min_stamp_count, t.max_retries, grounds,
        retries, density);

    int failed = 0, attempts_total = 0, rerolled = 0;
    double time_total = 0, time_max = 0, roll_total = 0;
    std::map<std::string, int> why_count;
    for (int s = seed_from; s < seed_from + seeds; ++s) {
        terrain::GenerateRequest req;
        req.base = base;
        terrain::RollReport rep;
        std::string e;
        const auto r0 = std::chrono::steady_clock::now();
        const bool rolled = terrain::roll_ground_program(biome, s, &req.base, &rep, &e);
        roll_total += std::chrono::duration<double>(std::chrono::steady_clock::now() - r0).count();
        if (!rolled) {
            std::fprintf(stderr, "seed %d: roll: %s\n", s, e.c_str());
            return 1;
        }
        req.seed = s;
        req.layout = t.layout;
        req.min_stamp_count = t.min_stamp_count;
        req.max_retries = t.max_retries;
        req.accept = t.accept;
        req.content_check = [&config](const terrain::TerrainRecipe& r, const terrain::HeightGrid&) {
            return gs::check_stamp_contents(config, r);
        };
        if (grounds > 1) {
            req.max_grounds = grounds;
            req.stamp_retries_per_ground = retries;
            req.next_ground = terrain::biome_ground_source(biome, s);
        }
        req.stamp_density_m2 = density;
        { const char* nc = std::getenv("NO_CARVE"); req.carve_outcrops_for_stamps = nc == nullptr || *nc == 0; }
        if (const char* v = std::getenv("DENSITY_MIN")) req.stamp_count_min = std::atoi(v);
        if (const char* v = std::getenv("DENSITY_MAX")) req.stamp_count_max = std::atoi(v);
        terrain::GenerateResult res;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = terrain::generate_terrain(req, t.library, &res, &e);
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        time_total += sec;
        time_max = std::max(time_max, sec);
        attempts_total += static_cast<int>(res.attempts.size());
        std::string classes;
        for (const terrain::AttemptReport& a : res.attempts) {
            if (a.accepted) continue;
            std::string why;
            if (a.stage == "ground") why += "ground-alone ";
            if (a.reason.find("placed") != std::string::npos) why += "placed ";
            if (a.reason.find("reach") != std::string::npos && a.reason.find("unreachable") == std::string::npos) why += "reach ";
            if (a.reason.find("unreachable") != std::string::npos) why += "unreachable ";
            if (a.reason.find("seam") != std::string::npos) why += "seam ";
            if (a.reason.find("limits") != std::string::npos) why += "limits ";
            if (why.empty()) why = "other(" + a.reason + ") ";
            ++why_count[why];
            classes += why;
        }
        if (!ok || res.outcome == terrain::GenerateOutcome::kFailed) ++failed;
        if (ok && res.ground > 0) ++rerolled;
        const terrain::AttemptReport* last = res.attempts.empty() ? nullptr : &res.attempts.back();
        // Stamps whose centre stands in the rock zone.
        int in_rock = 0;
        if (ok) {
            terrain::BiomeFields zf;
            std::string ze;
            if (terrain::build_biome_fields(res.recipe, terrain::builtin_modules(), &zf, &ze)) {
                for (const terrain::TerrainPlacement& pl : res.recipe.placements) {
                    const std::int32_t half = t.library.stamps[pl.stamp].cells_x / 2;
                    in_rock += zf.zone[zf.at(pl.x_cells + half, pl.z_cells + half)] == terrain::zone_of_module(res.recipe.program, terrain::kModuleRock);
                }
            }
        }
        std::printf("seed %3d %s | %s | carved %d, %d stamps in rock | %zu attempt(s), ground %d, %zu stamps (target %d, usable %.0f m2), %.1f s%s%s\n", s,
            ok && res.outcome != terrain::GenerateOutcome::kFailed ? "ok  " : "FAIL", rep.summary.c_str(), last ? last->outcrops_carved : 0, in_rock,
            res.attempts.size(), res.ground,
            res.recipe.placements.size(), last ? last->stamp_target : 0, last ? last->usable_area_m2 : 0.0, sec,
            classes.empty() ? "" : " | turned down: ", classes.c_str());
        if (!ok) std::printf("    %s\n", e.c_str());
        if (std::getenv("CANYON_PRINT") != nullptr && ok)   // each canyon: centre, length, zigzag
            for (const terrain::ProgramBlock& b : res.recipe.program.structures) {
                terrain::Canyon c;
                if (b.id != terrain::kModuleCanyon || !terrain::decode(b.payload, &c)) continue;
                std::printf("    canyon at (%.0f, %.0f) m, length %.0f m, width %.1f m, zigzag %.2f m every %.1f m\n", c.cx_mm / 1000.0,
                    c.cz_mm / 1000.0, c.length_mm / 1000.0, c.width_mm / 1000.0, c.zig_amp_mm / 1000.0, c.zig_period_mm / 1000.0);
            }
        if (const char* dir = std::getenv("HEIGHTS_DIR"); dir != nullptr && ok) {
            const std::string tag = std::string(dir) + "/" + biome_name + "_" + std::to_string(static_cast<int>(map_m)) + "m_s" + std::to_string(s);
            std::ofstream(tag + "_cm.i16", std::ios::binary)
                .write(reinterpret_cast<const char*>(res.heights.cm.data()), static_cast<std::streamsize>(res.heights.cm.size() * 2));
            terrain::BiomeFields f;
            if (terrain::build_biome_fields(res.recipe, terrain::builtin_modules(), &f, &e)) {
                std::vector<std::uint8_t> zone(f.zone.size());
                for (std::size_t k = 0; k < zone.size(); ++k) zone[k] = f.blocked[k] ? 9 : res.recipe.program.feature_ids[f.zone[k]];
                std::ofstream(tag + "_zone.u8", std::ios::binary).write(reinterpret_cast<const char*>(zone.data()), static_cast<std::streamsize>(zone.size()));
            }
            std::printf("    wrote %s_cm.i16 (%d x %d samples)\n", tag.c_str(), res.heights.samples_x, res.heights.samples_z);
        }
        // Failure picture: the first ground alone, with the reach probes.
        if (const char* dir = std::getenv("HEIGHTS_DIR"); dir != nullptr && (!ok || res.outcome == terrain::GenerateOutcome::kFailed)) {
            const std::string tag = std::string(dir) + "/" + biome_name + "_" + std::to_string(static_cast<int>(map_m)) + "m_s" + std::to_string(s) + "_fail";
            terrain::BiomeFields f;
            terrain::HeightGrid h;
            std::string fe;
            if (terrain::build_biome_fields(req.base, terrain::builtin_modules(), &f, &fe) &&
                terrain::compose(req.base, t.library, &h, &fe, nullptr, &f)) {
                terrain::NavBakeParams np = req.nav;
                np.blocked = &f.blocked;
                terrain::NavBakeStats bs;
                dtNavMesh* nav = terrain::bake_terrain_navmesh(h, np, &bs, &fe);
                terrain::NavCheck nc;
                if (nav != nullptr && terrain::check_terrain_navmesh(*nav, h, req.base, t.library, &nc, &fe)) {
                    std::printf("    fail picture: reach %.4f, unreachable %u cluster(s) %.0f m2, islands %u, probe grid %d\n", nc.reach_fraction(),
                        nc.unreachable_clusters, nc.unreachable_area_m2, nc.islands, nc.probe_nx);
                    std::ofstream(tag + "_probe.u8", std::ios::binary)
                        .write(reinterpret_cast<const char*>(nc.probe_state.data()), static_cast<std::streamsize>(nc.probe_state.size()));
                }
                if (nav != nullptr) dtFreeNavMesh(nav);
                std::ofstream(tag + "_cm.i16", std::ios::binary)
                    .write(reinterpret_cast<const char*>(h.cm.data()), static_cast<std::streamsize>(h.cm.size() * 2));
                std::vector<std::uint8_t> zone(f.zone.size());
                for (std::size_t k = 0; k < zone.size(); ++k) zone[k] = f.blocked[k] ? 9 : req.base.program.feature_ids[f.zone[k]];
                std::ofstream(tag + "_zone.u8", std::ios::binary).write(reinterpret_cast<const char*>(zone.data()), static_cast<std::streamsize>(zone.size()));
                std::printf("    wrote %s_{cm,zone,probe}\n", tag.c_str());
            } else {
                std::printf("    fail picture: %s\n", fe.c_str());
            }
        }
        if (res.navmesh != nullptr) dtFreeNavMesh(res.navmesh);
    }
    std::printf("summary: %d/%d failed, %d accepted on a re-rolled ground, %.1f attempts/seed, %.1f s/seed (max %.1f)\n", failed, seeds,
        rerolled, static_cast<double>(attempts_total) / seeds, time_total / seeds, time_max);
    std::printf("timing: first roll %.1f ms/seed, generate %.0f ms/seed, roll = %.2f%% of the two\n", roll_total * 1000 / seeds,
        time_total * 1000 / seeds, 100.0 * roll_total / (roll_total + time_total));
    for (const auto& [why, n] : why_count) std::printf("  turned down %3d x %s\n", n, why.c_str());
    return 0;
}
