// The server's ground-program roll (docs/BIOME_FRAMEWORK_SPEC.md §2 S0; D6):
// the size rules (features by map edge, no canyon at 216 m), even shares the
// zoning holds, the spawn feature at the centre, structures inside their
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
    r.terrace.levels = 32;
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
    std::int64_t worst_share = 0;   // the spawn zone over its share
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
                if (edge < 280) require(p.feature_ids[0] != terrain::kFeatureRock);
                for (int k = 0; k < p.feature_count; ++k)
                    require(p.feature_ids[k] == (biome == terrain::kBiomeDesert ? terrain::kFeatureDunes : terrain::kFeatureRidge) ||
                            p.feature_ids[k] == terrain::kFeaturePlain || p.feature_ids[k] == terrain::kFeatureRock);
                // No canyon at 216 m (C5), and only in highland.
                if (biome == terrain::kBiomeDesert || edge < 280) require(rep.canyons_asked == 0);
                else require(rep.canyons_asked == 1);
                canyon_maps += rep.canyons > 0 ? 1 : 0;
                // Same seed, same program bytes.
                terrain::TerrainRecipe again = b;
                terrain::RollReport rep2;
                require(terrain::roll_ground_program(biome, seed, &again, &rep2, &error));
                require(program_bytes_hash(again) == program_bytes_hash(r));
                // Zones hold their shares; the centre is the spawn feature's.
                terrain::BiomeFields f;
                require(terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error));
                std::vector<std::int64_t> count(3, 0);
                for (std::uint8_t z : f.zone) ++count[z];
                for (int k = 0; k < p.feature_count; ++k) {
                    const std::int64_t got = count[k] * Q / static_cast<std::int64_t>(f.zone.size());
                    // Line 0 keeps the centre 45 m inside the spawn zone (the
                    // prototype's margin), so only the spawn zone runs over its
                    // share; the slide holds the others.
                    if (k == 0) worst_share = std::max(worst_share, got - p.share_q16[k]);
                    require(k == 0 ? got >= p.share_q16[k] - Q * 3 / 100 : got <= p.share_q16[k] + Q * 3 / 100);
                    require(got >= Q / 20);
                }
                require(f.zone[f.at(f.nx / 2, f.nz / 2)] == 0 && p.feature_ids[0] == p.spawn_feature);
                // Structures: outcrops stand in the rock zone, canyons keep 50 m off the spawn.
                int rock_zone = -1;
                for (int k = 0; k < p.feature_count; ++k)
                    if (p.feature_ids[k] == terrain::kFeatureRock) rock_zone = k;
                for (const terrain::ProgramBlock& s : p.structures) {
                    if (s.id == terrain::kModuleRock) {
                        terrain::Outcrop o;
                        require(terrain::decode(s.payload, &o));
                        require(rock_zone >= 0 && f.zone[f.at(o.cx_mm / terrain::kCellMm, o.cz_mm / terrain::kCellMm)] == rock_zone);
                        require(o.height_levels * 1200 >= 14000 - 1200 && o.minor_mm > 0 && o.major_mm >= o.minor_mm);
                    } else {
                        require(s.id == terrain::kModuleCanyon);
                        terrain::Canyon c;
                        require(terrain::decode(s.payload, &c));
                        require(c.width_mm >= 3500 && c.width_mm <= 5000);
                        require(c.top_levels[0] > p.base_level - c.depth_levels && c.top_levels[1] > p.base_level - c.depth_levels);
                    }
                }
                if (rock_zone >= 0) require(rep.outcrops > 0);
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
        require(r.program.feature_count >= 2 && rep.canyons_asked == 2);
        three += r.program.feature_count == 3 ? 1 : 0;
    }
    require(three > 0);
    require(canyon_maps > 0);
    std::printf("rolls: %d maps (216/324/648 m, both biomes) follow the size rules, roll the same bytes twice, hold shares (the spawn zone up to %.0f%% over, its 45 m margin), "
                "spawn feature at the centre, structures in their zones; %d highland maps placed a canyon; %d/6 1440 m highland rolls have three features\n",
        maps, worst_share * 100.0 / Q, canyon_maps, three);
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

struct Golden {
    std::uint16_t biome;
    std::int32_t edge_m;
    std::int32_t seed;
    std::uint64_t program;   // FNV-1a of the written recipe (no stamps, hashes 0)
    std::uint64_t heights;   // height_grid_hash of the composed ground
};
// macOS arm64, -c opt, 2026-11-30 (D6): desert 216 one feature, 648 plain +
// dunes, 1440 all three (25 outcrops); highland 216 ridge only, 648 one canyon,
// 1440 two. Linux / Windows: the user's to check.
const Golden kGolden[] = {
    {terrain::kBiomeDesert, 216, 101, 0x214a3149463e99b9ull, 0x442671f921b506eeull},
    {terrain::kBiomeDesert, 648, 102, 0x6c757aeda3bac59dull, 0x348861ccd0e7e61cull},
    {terrain::kBiomeDesert, 1440, 103, 0x313cdbf2781705fdull, 0xf98b0881e2bd586eull},
    {terrain::kBiomeHighland, 216, 201, 0x86af2bec22f71ae2ull, 0xb23c7be994f3ee9cull},
    {terrain::kBiomeHighland, 648, 202, 0x63e43ec495157017ull, 0xe6a8b163abcee3e9ull},
    {terrain::kBiomeHighland, 1440, 203, 0xdd89542637fd7153ull, 0x0b470af8452ca99cull},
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
    golden_hashes();
    std::printf("terrain_biome_roll_test passed\n");
    return 0;
}
