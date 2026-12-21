// The server's ground-program roll (docs/BIOME_FRAMEWORK_SPEC.md §2 S0; D6):
// the size rules (features by map edge, no canyon at 216 m), even shares the
// zoning holds (no spawn margin since E4), structures inside their
// zones, determinism, a rolled map through generate and a client compose,
// and golden heights hashes for both biomes at 216 / 648 / 1440 m.
//
// Golden hashes: the roll runs on the server only and may use floating point
// (canyon angles, dune slope tangents), so a golden mismatch is reported as
// "roll" (the program bytes moved) or "compose" (same program, other
// heights). Only "compose" breaks the client contract; rerun with
// BIOME_GOLDEN_PRINT=1 to print new values after an intended change.

#include <DetourNavMesh.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_biome_roll.h"
#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/terrain/terrain_recipe.h"
#include "game_server/src/terrain/terrain_zoning.h"
#include "game_server/tests/terrain_test_data.h"

namespace {

namespace terrain = network_example::game_server::terrain;
constexpr std::int64_t Q = terrain::kQ16;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_biome_roll_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

terrain::TerrainRecipe base(const terrain::TerrainLibrary& lib, std::int32_t edge_m) {
    terrain::TerrainRecipe r = terrain_test::parity_recipe(lib);
    r.placements.clear();
    r.cells_x = r.cells_z = edge_m * 1000 / terrain::kCellMm;
    r.terrace.levels = 44;   // the highland scenes' (plateau lift on top of the ridge)
    return r;
}

std::uint64_t fnv(const std::vector<std::uint8_t>& b) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::uint8_t c : b) h = (h ^ c) * 1099511628211ull;
    return h;
}
std::uint64_t program_bytes_hash(const terrain::TerrainRecipe& r) { return fnv(terrain::write_recipe({r, 0, 0})); }

void size_rules_shares_and_structures() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    int maps = 0, canyon_maps = 0, three = 0;
    std::int64_t worst_share = 0;
    int centre_off_spawn = 0;   // maps whose centre lies outside zone 0 (allowed since E4)
    int maps_mixed_amp = 0;     // maps whose canyons zigzag by different amounts
    int maps_mixed_width = 0;   // maps whose canyons differ in width
    int off_percent = 0;        // canyon lengths that are no whole percent of the edge
    for (std::uint16_t biome : {terrain::kBiomeDesert, terrain::kBiomeHighland})
        for (std::int32_t edge : {216, 324, 648}) {
            const terrain::TerrainRecipe b = base(lib, edge);
            for (std::int32_t seed = 1; seed <= 12; ++seed) {
                terrain::TerrainRecipe r = b;
                terrain::RollReport rep;
                std::string error;
                if (!terrain::roll_ground_program(biome, seed, &r, &rep, &error)) std::fprintf(stderr, "%s\n", error.c_str());
                require(error.empty());
                const terrain::GroundProgram& p = r.program;
                require(terrain::validate_program(p, &error));
                require(p.biome == biome && p.ground_seed == seed && p.program_hash == terrain::builtin_modules().hash());
                // Features by size: one below 280 m, two below 1440 m.
                require(p.feature_count == (edge < 280 ? 1 : 2));
                require(p.lines.size() == static_cast<std::size_t>(p.feature_count - 1));
                for (int k = 0; k < p.feature_count; ++k) require(p.share_q16[k] >= Q / 5);
                // Feature ids from the template (biome T2): plain 0, dunes 1 / ridge 3, rock 2.
                const terrain::BiomeTemplate* bt = terrain::builtin_biome_template(biome);
                const int rock_id = terrain::biome_feature_id(*bt, "rock");
                if (edge < 280) require(p.feature_ids[0] != rock_id);
                for (int k = 0; k < p.feature_count; ++k)
                    require(p.feature_ids[k] == terrain::biome_feature_id(*bt, biome == terrain::kBiomeDesert ? "dunes" : "ridge") ||
                            p.feature_ids[k] == terrain::biome_feature_id(*bt, "plain") || p.feature_ids[k] == rock_id);
                // The shipped binding is v2's fixed one: the recipe stays NKTR v2.
                require(terrain::zone_modules_are_v2(p));
                // No canyon at 216 m (C5), and only in highland.
                if (biome == terrain::kBiomeDesert || edge < 280) require(rep.canyons_asked == 0);
                else require(rep.canyons_asked == terrain::builtin_biome_template(terrain::kBiomeHighland)->canyon_count);
                canyon_maps += rep.canyons > 0 ? 1 : 0;
                // Same seed, same program bytes.
                terrain::TerrainRecipe again = b;
                terrain::RollReport rep2;
                require(terrain::roll_ground_program(biome, seed, &again, &rep2, &error));
                require(program_bytes_hash(again) == program_bytes_hash(r));
                // Zones hold their shares.
                terrain::BiomeFields f;
                require(terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error));
                std::vector<std::int64_t> count(3, 0);
                for (std::uint8_t z : f.zone) ++count[z];
                for (int k = 0; k < p.feature_count; ++k) {
                    const std::int64_t got = count[k] * Q / static_cast<std::int64_t>(f.zone.size());
                    // Every zone holds its share (E4: no spawn margin).
                    worst_share = std::max(worst_share, std::abs(got - p.share_q16[k]));
                    require(got >= Q / 20);
                }
                require(p.feature_ids[0] == p.spawn_feature);
                centre_off_spawn += p.feature_count > 1 && f.zone[f.at(f.nx / 2, f.nz / 2)] != 0 ? 1 : 0;
                // Structures: outcrops stand in the rock zone, canyons keep 50 m off the spawn.
                const int rock_zone = terrain::zone_of_module(p, terrain::kModuleRock);
                std::int32_t first_amp = -1;
                bool mixed_amp = false;
                std::int32_t first_width = -1;
                bool mixed_width = false;
                for (const terrain::ProgramBlock& s : p.structures) {
                    if (s.id == terrain::kModuleRock) {
                        terrain::Outcrop o;
                        require(terrain::decode(s.payload, &o));
                        require(rock_zone >= 0 && f.zone[f.at(o.cx_mm / terrain::kCellMm, o.cz_mm / terrain::kCellMm)] == rock_zone);
                        require(o.height_levels * 1200 >= 14000 - 1200 && o.minor_mm > 0 && o.major_mm >= o.minor_mm);
                    } else if (s.id == terrain::kModuleRamp) {
                        // A road: climbs, inside the map, as wide as the template asks.
                        terrain::Ramp rp;
                        require(terrain::decode(s.payload, &rp));
                        const terrain::BiomeTemplate* hl = terrain::builtin_biome_template(terrain::kBiomeHighland);
                        require(biome == terrain::kBiomeHighland && rp.lo < rp.hi);
                        require(rp.width_mm >= hl->road_width_mm.lo && rp.width_mm <= hl->road_width_mm.hi);
                        const std::int64_t edge_mm = static_cast<std::int64_t>(edge) * 1000;
                        for (std::int32_t v : {rp.x0_mm, rp.z0_mm, rp.x2_mm, rp.z2_mm}) require(v > 0 && v < edge_mm);
                    } else {
                        require(s.id == terrain::kModuleCanyon);
                        terrain::Canyon c;
                        require(terrain::decode(s.payload, &c));
                        const terrain::IntRange cw = terrain::builtin_biome_template(terrain::kBiomeHighland)->canyon_width_mm;
                        require(c.width_mm >= cw.lo && c.width_mm <= cw.hi);
                        require(c.top_levels[0] > p.base_level - c.depth_levels && c.top_levels[1] > p.base_level - c.depth_levels);
                        // Each canyon draws its own zigzag inside the template's ranges.
                        const terrain::BiomeTemplate* ht = terrain::builtin_biome_template(terrain::kBiomeHighland);
                        require(c.zig_amp_mm >= ht->canyon_zig_amp_mm.lo && c.zig_amp_mm <= ht->canyon_zig_amp_mm.hi);
                        require(c.zig_period_mm >= ht->canyon_zig_period_mm.lo && c.zig_period_mm <= ht->canyon_zig_period_mm.hi);
                        if (first_amp < 0) first_amp = c.zig_amp_mm;
                        else if (c.zig_amp_mm != first_amp) mixed_amp = true;
                        // ... and its own size.
                        // Length: continuous inside the edge's percentages, the cap on the range's top.
                        const std::int64_t em = static_cast<std::int64_t>(edge) * 1000;
                        const std::int64_t len_hi = std::min<std::int64_t>(ht->canyon_length_cap_mm, em * ht->canyon_length_pct.hi / 100);
                        require(c.length_mm >= std::min<std::int64_t>(len_hi, em * ht->canyon_length_pct.lo / 100) && c.length_mm <= len_hi);
                        off_percent += (c.length_mm * 100) % em != 0 ? 1 : 0;
                        if (first_width < 0) first_width = c.width_mm;
                        else if (c.width_mm != first_width) mixed_width = true;
                    }
                }
                if (rock_zone >= 0) require(rep.outcrops > 0);
                maps_mixed_amp += mixed_amp ? 1 : 0;
                maps_mixed_width += mixed_width ? 1 : 0;
                ++maps;
            }
        }
    // Three features only from 1440 m (one roll each; the fields alone, cheap).
    const terrain::TerrainRecipe big = base(lib, 1440);
    for (std::int32_t seed = 1; seed <= 6; ++seed) {
        terrain::TerrainRecipe r = big;
        terrain::RollReport rep;
        std::string error;
        require(terrain::roll_ground_program(terrain::kBiomeHighland, seed, &r, &rep, &error));
        require(r.program.feature_count >= 2 && rep.canyons_asked == terrain::builtin_biome_template(terrain::kBiomeHighland)->canyon_count_large);
        three += r.program.feature_count == 3 ? 1 : 0;
    }
    require(three > 0);
    require(canyon_maps > 0);
    require(maps_mixed_amp > 0 && maps_mixed_width > 0 && off_percent > 0);
    require(worst_share <= Q * 3 / 100);
    std::printf("rolls: %d maps (216/324/648 m, both biomes) follow the size rules, roll the same bytes twice, hold every share "
                "within %.1f%% (%d maps with the centre outside zone 0), structures in their zones; %d highland maps placed a canyon; "
                "%d/6 1440 m highland rolls have three features\n",
        maps, worst_share * 100.0 / Q, centre_off_spawn, canyon_maps, three);
}

void generate_then_client() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    for (std::uint16_t biome : {terrain::kBiomeDesert, terrain::kBiomeHighland}) {
        terrain::GenerateRequest req;
        req.base = base(lib, 648);
        terrain::RollReport rep;
        std::string error;
        require(terrain::roll_ground_program(biome, 5, &req.base, &rep, &error));
        req.seed = 21;
        req.layout.stamp_count = 6;
        req.min_stamp_count = 2;
        terrain::GenerateResult res;
        if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
        require(res.outcome != terrain::GenerateOutcome::kFailed);
        terrain::StoredRecipe got;
        require(terrain::parse_recipe(terrain::write_recipe({res.recipe, terrain::terrain_library_hash(lib), res.hash}), &got, &error));
        terrain::HeightGrid client;
        require(terrain::compose(got.recipe, lib, &client, &error));
        require(terrain::height_grid_hash(client) == res.hash);
        const terrain::AttemptReport& a = res.attempts.back();
        dtFreeNavMesh(res.navmesh);
        std::printf("generate: %s -> %zu stamps, %zu attempt(s), reach %u/%u; client compose hashes the same (%016llx)\n", rep.summary.c_str(),
            res.recipe.placements.size(), res.attempts.size(), a.check.probes_reached, a.check.probes_on_mesh,
            static_cast<unsigned long long>(res.hash));
    }
}

// D6b: stamp counts by usable area and the two-tier retry on a biome --
// later grounds re-roll the program -- through generate and a client compose.
void tiers_and_density() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    struct Case { std::uint16_t biome; std::int32_t edge, seed; };
    for (const Case c : {Case{terrain::kBiomeDesert, 216, 7}, Case{terrain::kBiomeHighland, 648, 9}}) {
        terrain::GenerateRequest req;
        req.base = base(lib, c.edge);
        terrain::RollReport rep;
        std::string error;
        require(terrain::roll_ground_program(c.biome, c.seed, &req.base, &rep, &error));
        // The source's later grounds are other programs; ground 0 is the base's.
        terrain::TerrainRecipe other = base(lib, c.edge);
        require(terrain::biome_ground_seed(c.seed, 0) == c.seed && terrain::biome_ground_seed(c.seed, 1) != c.seed);
        require(terrain::biome_ground_source(c.biome, c.seed)(1, &other, nullptr, &error));
        require(other.program.ground_seed == terrain::biome_ground_seed(c.seed, 1));
        require(program_bytes_hash(other) != program_bytes_hash(req.base));
        req.seed = 31;
        req.layout.center_clear_m = 16.0;
        req.stamp_density_m2 = 35000.0;
        req.stamp_min_share = 0.83;
        req.max_grounds = 4;
        req.stamp_retries_per_ground = 3;
        req.next_ground = terrain::biome_ground_source(c.biome, c.seed);
        terrain::GenerateResult res;
        if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
        require(res.outcome != terrain::GenerateOutcome::kFailed);
        const terrain::AttemptReport& a = res.attempts.back();
        require(a.usable_area_m2 > 0.0 && a.usable_area_m2 < c.edge * c.edge);
        const std::int32_t count = std::max<std::int32_t>(1, static_cast<std::int32_t>(a.usable_area_m2 / 35000.0));
        require(a.stamp_target == count || a.stamp_target == std::max<std::int32_t>(1, static_cast<std::int32_t>(count * 0.83)));
        require(static_cast<std::int32_t>(res.recipe.placements.size()) >= std::max<std::int32_t>(1, static_cast<std::int32_t>(count * 0.83)));
        require(res.recipe.program.ground_seed == terrain::biome_ground_seed(c.seed, res.ground));
        terrain::StoredRecipe got;
        require(terrain::parse_recipe(terrain::write_recipe({res.recipe, terrain::terrain_library_hash(lib), res.hash}), &got, &error));
        terrain::HeightGrid client;
        require(terrain::compose(got.recipe, lib, &client, &error));
        require(terrain::height_grid_hash(client) == res.hash);
        dtFreeNavMesh(res.navmesh);
        std::printf("tiers + density: %s -> usable %.0f m2 = %d stamps (min %d), %zu placed on ground %d after %zu attempt(s); client hash matches\n",
            rep.summary.c_str(), a.usable_area_m2, count, std::max<std::int32_t>(1, static_cast<std::int32_t>(count * 0.83)),
            res.recipe.placements.size(), res.ground, res.attempts.size());
    }
}

// The bounds on a count from the area (option 2): a 216 m map held up to 2,
// a 648 m one held down to 6; an unbounded side stays the area's.
void density_bounds() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    struct Case { std::uint16_t biome; std::int32_t edge, seed, lo, hi, want; };
    for (const Case c : {Case{terrain::kBiomeDesert, 216, 3, 2, 0, 2}, Case{terrain::kBiomeHighland, 648, 2, 0, 6, 6}}) {
        terrain::GenerateRequest req;
        req.base = base(lib, c.edge);
        terrain::RollReport rep;
        std::string error;
        require(terrain::roll_ground_program(c.biome, c.seed, &req.base, &rep, &error));
        req.seed = 31;
        req.layout.center_clear_m = 16.0;
        req.stamp_density_m2 = 35000.0;
        req.stamp_count_min = c.lo;
        req.stamp_count_max = c.hi;
        terrain::GenerateResult res;
        if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
        require(res.outcome != terrain::GenerateOutcome::kFailed);
        require(res.attempts.front().stamp_target == c.want);
        dtFreeNavMesh(res.navmesh);
        std::printf("density bounds [%d, %d]: %s -> usable %.0f m2, target %d, %zu placed\n", c.lo, c.hi, rep.summary.c_str(),
            res.attempts.front().usable_area_m2, res.attempts.front().stamp_target, res.recipe.placements.size());
    }
}

// rock.spacing: the desert's dense outcrops (spacing 20-30 m, radius 7-18 m,
// passage 6-12 m) against the common rule (no spacing, radius 15-60 m,
// passage 8-20 m) on the same seeds: many times the outcrops, all in the
// rock zone.
void rock_spacing() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::BiomeTemplate dense = *terrain::builtin_biome_template(terrain::kBiomeDesert);
    terrain::BiomeTemplate sparse = dense;
    sparse.rock_spacing_m = {0, 0};
    sparse.rock_radius_min_mm = 15000;
    sparse.rock_radius_max_mm = 60000;
    sparse.rock_passage_m = {8, 20};
    int before = 0, after = 0, maps = 0;
    for (std::int32_t seed = 1; seed <= 12; ++seed) {
        terrain::TerrainRecipe a = base(lib, 648), b = base(lib, 648);
        terrain::RollReport ra, rb;
        std::string error;
        require(terrain::roll_ground_program(sparse, seed, &a, &ra, &error));
        require(terrain::roll_ground_program(dense, seed, &b, &rb, &error));
        if (ra.outcrops == 0) {
            require(rb.outcrops == 0);   // no rock zone: nothing changes
            require(program_bytes_hash(a) == program_bytes_hash(b));
            continue;
        }
        ++maps;
        before += ra.outcrops;
        after += rb.outcrops;
        terrain::BiomeFields f;
        require(terrain::build_biome_fields(b, terrain::builtin_modules(), &f, &error));
        const int rock_zone = terrain::zone_of_module(b.program, terrain::kModuleRock);
        for (const terrain::ProgramBlock& blk : b.program.structures) {
            if (blk.id != terrain::kModuleRock) continue;
            terrain::Outcrop o;
            require(terrain::decode(blk.payload, &o));
            require(f.zone[f.at(o.cx_mm / terrain::kCellMm, o.cz_mm / terrain::kCellMm)] == rock_zone);
        }
    }
    require(maps > 0 && after >= 8 * before);
    std::printf("dense desert rock: %d outcrops on %d rock maps (common rule %d); maps without rock unchanged\n", after, maps, before);
}

// Stamps before outcrops (carve_outcrops_for_stamps): on a densely rocked
// desert the layout sees the bare ground, the outcrops under stamp claims
// leave the program, none is left touching a claim, the client composes the
// carved recipe to the same hash; with carving off, stamps stay out of rock.
void carve_outcrops() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::BiomeTemplate dense = *terrain::builtin_biome_template(terrain::kBiomeDesert);
    dense.rock_spacing_m = {20, 30};
    dense.rock_radius_min_mm = 7000;
    dense.rock_radius_max_mm = 18000;
    dense.rock_passage_m = {6, 12};
    int in_rock[2] = {0, 0}, carved = 0, maps = 0;
    for (std::int32_t seed = 1; seed <= 8 && maps < 2; ++seed) {
        terrain::TerrainRecipe probe = base(lib, 648);
        terrain::RollReport rep;
        std::string error;
        require(terrain::roll_ground_program(dense, seed, &probe, &rep, &error));
        if (rep.outcrops == 0) continue;
        ++maps;
        for (int on = 1; on >= 0; --on) {
            terrain::GenerateRequest req;
            req.base = probe;
            req.seed = 31;
            req.layout.center_clear_m = 16.0;
            req.stamp_density_m2 = 35000.0;
            req.stamp_count_min = 2;
            req.carve_outcrops_for_stamps = on == 1;
            terrain::GenerateResult res;
            if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
            require(res.outcome != terrain::GenerateOutcome::kFailed);
            const terrain::AttemptReport& a = res.attempts.back();
            terrain::BiomeFields f;
            require(terrain::build_biome_fields(res.recipe, terrain::builtin_modules(), &f, &error));
            for (const terrain::TerrainPlacement& pl : res.recipe.placements) {
                const std::int32_t half = lib.stamps[pl.stamp].cells_x / 2;
                in_rock[on] += f.zone[f.at(pl.x_cells + half, pl.z_cells + half)] == terrain::zone_of_module(res.recipe.program, terrain::kModuleRock);
            }
            if (on == 1) {
                carved += a.outcrops_carved;
                int left = 0;
                for (const terrain::ProgramBlock& b : res.recipe.program.structures) left += b.id == terrain::kModuleRock;
                require(left + a.outcrops_carved == rep.outcrops);
                // No outcrop left touches a claim (its cliff ring + 3 m).
                for (const terrain::ProgramBlock& b : res.recipe.program.structures) {
                    if (b.id != terrain::kModuleRock) continue;
                    terrain::Outcrop o;
                    require(terrain::decode(b.payload, &o));
                    const std::int64_t reach = static_cast<std::int64_t>(o.major_mm) * 115 / 100 + 3000;
                    for (const terrain::TerrainPlacement& pl : res.recipe.placements) {
                        const std::int64_t e = static_cast<std::int64_t>(lib.stamps[pl.stamp].cells_x) * terrain::kCellMm;
                        const std::int64_t x0 = static_cast<std::int64_t>(pl.x_cells) * terrain::kCellMm - pl.ring_mm, x1 = x0 + e + 2 * pl.ring_mm;
                        const std::int64_t z0 = static_cast<std::int64_t>(pl.z_cells) * terrain::kCellMm - pl.ring_mm, z1 = z0 + e + 2 * pl.ring_mm;
                        const std::int64_t dx = std::max<std::int64_t>({x0 - o.cx_mm, 0, o.cx_mm - x1});
                        const std::int64_t dz = std::max<std::int64_t>({z0 - o.cz_mm, 0, o.cz_mm - z1});
                        require(dx * dx + dz * dz > reach * reach);
                    }
                }
                terrain::StoredRecipe got;
                require(terrain::parse_recipe(terrain::write_recipe({res.recipe, terrain::terrain_library_hash(lib), res.hash}), &got, &error));
                terrain::HeightGrid client;
                require(terrain::compose(got.recipe, lib, &client, &error));
                require(terrain::height_grid_hash(client) == res.hash);
            } else {
                require(a.outcrops_carved == 0);
            }
            dtFreeNavMesh(res.navmesh);
        }
    }
    require(maps == 2 && carved > 0 && in_rock[1] > in_rock[0]);
    std::printf("carving: 2 dense rock maps, %d outcrops carved, stamps in rock %d (carving off: %d); client hash matches\n", carved,
        in_rock[1], in_rock[0]);
}

struct Golden {
    std::uint16_t biome;
    std::int32_t edge_m;
    std::int32_t seed;
    std::uint64_t program;   // FNV-1a of the written recipe (no stamps, hashes 0)
    std::uint64_t heights;   // height_grid_hash of the composed ground
};
// macOS arm64, -c opt, 2026-11-30 (E4: no spawn margin, no centre pad): desert 216 one feature, 648 plain +
// dunes, 1440 all three (504 dense outcrops, 2026-11-30); highland (strong relief, 2026-12-03) 216 ridge
// only, 648 two canyons, 1440 three of four. Linux / Windows: the user's to check.
// 2026-12-03 (giantwood K3): program hashes only -- the build's module set
// gained the canopy (8), which renames program_hash; every heights hash held.
// 2026-12-04 (issue_20261204_090515): highland 216 rolls only {ridge} now (no
// {plain} set), so its pick draws differently; still ridge only. 648 and 1440 held.
// 2026-12-22: program hashes only -- the canopy module is version 2 (its
// ramp_grade), which renames program_hash; every heights hash held.
const Golden kGolden[] = {
    {terrain::kBiomeDesert, 216, 101, 0x7eebf295bd07ef4cull, 0xf16d72a7004cbd7full},
    {terrain::kBiomeDesert, 648, 102, 0x0acd9d623559569full, 0x7c032824a6489f4bull},
    {terrain::kBiomeDesert, 1440, 103, 0x07483414d810e258ull, 0xdaa8ab099623e234ull},
    {terrain::kBiomeHighland, 216, 201, 0xfa1a961ca51b5f19ull, 0x2d570f3d29c34a1aull},
    {terrain::kBiomeHighland, 648, 202, 0x163daa28981aa8b1ull, 0x37eb1d7cca8ee6a6ull},
    {terrain::kBiomeHighland, 1440, 203, 0x97cd9f6a616e7caaull, 0x1c9a8f06a5bfc717ull},
};

void golden_hashes() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const bool print = std::getenv("BIOME_GOLDEN_PRINT") != nullptr;
    int roll_moved = 0, compose_moved = 0;
    for (const Golden& g : kGolden) {
        terrain::TerrainRecipe r = base(lib, g.edge_m);
        terrain::RollReport rep;
        std::string error;
        require(terrain::roll_ground_program(g.biome, g.seed, &r, &rep, &error));
        const auto t0 = std::chrono::steady_clock::now();
        terrain::HeightGrid grid;
        require(terrain::compose(r, lib, &grid, &error));
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const std::uint64_t prog = program_bytes_hash(r), heights = terrain::height_grid_hash(grid);
        std::printf("golden: %s | program %016llx heights %016llx (%.0f ms)\n", rep.summary.c_str(), static_cast<unsigned long long>(prog),
            static_cast<unsigned long long>(heights), ms);
        if (print) {
            std::printf("    {terrain::%s, %d, %d, 0x%016llxull, 0x%016llxull},\n", g.biome == terrain::kBiomeDesert ? "kBiomeDesert" : "kBiomeHighland",
                g.edge_m, g.seed, static_cast<unsigned long long>(prog), static_cast<unsigned long long>(heights));
            continue;
        }
        if (prog != g.program) {
            std::fprintf(stderr, "golden %d m seed %d: roll moved (program %016llx, expected %016llx)\n", g.edge_m, g.seed,
                static_cast<unsigned long long>(prog), static_cast<unsigned long long>(g.program));
            ++roll_moved;
        } else if (heights != g.heights) {
            std::fprintf(stderr, "golden %d m seed %d: compose moved (heights %016llx, expected %016llx)\n", g.edge_m, g.seed,
                static_cast<unsigned long long>(heights), static_cast<unsigned long long>(g.heights));
            ++compose_moved;
        }
    }
    require(print || (roll_moved == 0 && compose_moved == 0));
}

}  // namespace

int main() {
    size_rules_shares_and_structures();
    generate_then_client();
    tiers_and_density();
    density_bounds();
    rock_spacing();
    carve_outcrops();
    golden_hashes();
    std::printf("terrain_biome_roll_test passed\n");
    return 0;
}
