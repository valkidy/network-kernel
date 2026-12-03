// Rock module (docs/BIOME_FRAMEWORK_SPEC.md §5.3, §11; D5b): outcrops as
// structures, against the desert P0 prototype (claude/desert-p0 d2cd5878,
// copied here as the reference): the per-sample footprint identical, the
// fields identical on a whole map (trimmed passage / 2 off the zone border and
// the map edge), any tiling the same, payloads round-trip, and a generated
// map with outcrops composes on a client to the same hash with no stamp on rock.

#include <DetourNavMesh.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/terrain/terrain_recipe.h"
#include "game_server/src/terrain/terrain_zoning.h"
#include "game_server/tests/terrain_test_data.h"

namespace {

namespace terrain = network_example::game_server::terrain;
constexpr std::int64_t Q = terrain::kQ16;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_rock_module_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

namespace proto {   // claude/desert-p0 d2cd5878: biome::isqrt, distance_to, the outcrop loop
std::int64_t isqrt(std::int64_t v) {
    if (v <= 0) return 0;
    std::int64_t r = static_cast<std::int64_t>(std::sqrt(static_cast<double>(v)));
    while (r * r > v) --r;
    while ((r + 1) * (r + 1) <= v) ++r;
    return r;
}
template <class In>
std::vector<std::int32_t> distance_to(std::int32_t nx, std::int32_t nz, std::int64_t cap_mm, In in) {
    const std::int32_t cap = static_cast<std::int32_t>(cap_mm / 100);
    std::vector<std::int32_t> d(static_cast<std::size_t>(nx) * nz);
    for (std::size_t s = 0; s < d.size(); ++s) d[s] = in(s) ? 0 : cap;
    auto relax = [&](std::int32_t i, std::int32_t j, std::int32_t di, std::int32_t dj, std::int32_t c) {
        const std::int32_t a = i + di, b = j + dj;
        if (a < 0 || b < 0 || a >= nx || b >= nz) return;
        auto& p = d[static_cast<std::size_t>(j) * nx + i];
        p = std::min(p, d[static_cast<std::size_t>(b) * nx + a] + c);
    };
    for (std::int32_t j = 0; j < nz; ++j)
        for (std::int32_t i = 0; i < nx; ++i) { relax(i, j, -1, 0, 3); relax(i, j, 0, -1, 3); relax(i, j, -1, -1, 4); relax(i, j, 1, -1, 4); }
    for (std::int32_t j = nz - 1; j >= 0; --j)
        for (std::int32_t i = nx - 1; i >= 0; --i) { relax(i, j, 1, 0, 3); relax(i, j, 0, 1, 3); relax(i, j, 1, 1, 4); relax(i, j, -1, 1, 4); }
    for (auto& v : d) v = std::min(v, cap) * 100;
    return d;
}
struct Sample { bool cliff, inside; int lv; };
Sample outcrop(std::int64_t dx, std::int64_t dz, const std::int64_t d[2], std::int64_t rad, std::int64_t major, int hl,
    std::int64_t top_q16, int strata, std::int32_t seed) {
    const std::int64_t u = (dx * d[0] + dz * d[1]) / Q, v = (-dx * d[1] + dz * d[0]) / Q;
    const std::int64_t uu = u * Q / major, vv = v * Q / rad;
    std::int64_t q = isqrt(uu * uu + vv * vv);
    q = q * (Q + 15 * terrain::gradient_noise_q16(dx, dz, std::max<std::int64_t>(8000, rad), seed) / 100) / Q;
    Sample s{q < Q * 115 / 100, q < Q, hl};
    if (s.inside && q > top_q16) {
        const std::int64_t t = (Q - q) * Q / (Q - top_q16);
        const std::int64_t step = (t * strata + Q - 1) / Q;
        s.lv = static_cast<int>(hl * step / strata);
    }
    return s;
}
}  // namespace proto

const terrain::RockParams kRock{19000, 3, 45000};

// Four outcrops on a 324 m map whose east half (x > 162 m) is the rock zone:
// one deep inside, one long and turned, one against the zone border (x ~ 168
// m: trimmed), one against the map edge (x ~ 318 m: trimmed).
std::vector<terrain::Outcrop> outcrops() {
    return {{240000, 160000, 65536, 0, 22000, 30000, 15},
        {250000, 60000, 46341, 46341, 12000, 40000, 20},
        {172000, 250000, 0, 65536, 15000, 18000, 12},
        {310000, 280000, 60547, 25080, 14000, 20000, 25}};
}

terrain::TerrainRecipe rock_map(const terrain::TerrainLibrary& lib, bool sand) {
    terrain::TerrainRecipe r = terrain_test::parity_recipe(lib);
    r.placements.clear();
    r.cells_x = r.cells_z = 1080;
    r.terrace.levels = 32;
    terrain::GroundProgram& g = r.program;
    g.biome = 1;
    g.program_hash = terrain::builtin_modules().hash();
    g.ground_seed = 77;
    g.base_level = 3;
    g.feature_count = 2;
    g.feature_ids[0] = 0;   // plain (the shipped catalog's ids)
    g.feature_ids[1] = 2;   // rock
    g.spawn_feature = 0;
    terrain::bind_v2_zone_modules(&g);   // plain steps on zone 0, the rock module on zone 1
    g.blend_mm = 40000;
    // A straight north-south line through the centre: dir (0, -1) gives
    // u = -z, v = x, side = x, so zone 0 (plain) is the west half (x < 162 m)
    // and zone 1 (rock) the east half.
    g.lines.push_back({0, -65536, 0, 0, 0, 100000});
    if (sand) g.modules.push_back({terrain::kModuleSand, 1, terrain::encode(terrain::SandParams{1500, 81000})});
    g.modules.push_back({terrain::kModuleRock, 1, terrain::encode(kRock)});
    for (const terrain::Outcrop& o : outcrops()) g.structures.push_back({terrain::kModuleRock, 1, terrain::encode(o)});
    return r;
}

void payloads() {
    terrain::RockParams p;
    require(terrain::decode(terrain::encode(kRock), &p) && p.passage_mm == 19000 && p.strata == 3 && p.top_q16 == 45000);
    for (const terrain::Outcrop& o : outcrops()) {
        terrain::Outcrop q;
        const std::vector<std::uint8_t> b = terrain::encode(o);
        require(b.size() == 28 && terrain::decode(b, &q) && terrain::encode(q) == b);
    }
    std::vector<std::uint8_t> bad = terrain::encode(kRock);
    bad.push_back(0);
    require(!terrain::decode(bad, &p));
    std::printf("payloads: rock parameters and outcrops round-trip; wrong sizes refused\n");
}

void footprint_matches_prototype() {
    std::size_t inside = 0, cliff = 0;
    for (const terrain::Outcrop& o : outcrops()) {
        const std::int64_t d[2] = {o.cos_q16, o.sin_q16};
        for (std::int64_t dz = -60000; dz <= 60000; dz += 700)
            for (std::int64_t dx = -60000; dx <= 60000; dx += 700) {
                const terrain::OutcropSample a = terrain::outcrop_sample(o, kRock, dx, dz, 4242);
                const proto::Sample b = proto::outcrop(dx, dz, d, o.minor_mm, o.major_mm, o.height_levels, kRock.top_q16, kRock.strata, 4242);
                require(a.cliff == b.cliff && a.inside == b.inside && (!a.inside || a.levels == b.lv));
                inside += a.inside;
                cliff += a.cliff;
            }
    }
    require(inside > 1000 && cliff > inside);
    std::printf("footprint: identical to the prototype's (%zu samples inside, %zu under the cliff ring)\n", inside, cliff);
}

void fields_match_prototype_and_tiling() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::TerrainRecipe r = rock_map(lib, false);
    std::string error;
    terrain::BiomeFields f;
    if (!terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error));
    for (const terrain::BuildOptions o : {terrain::BuildOptions{37, 3}, terrain::BuildOptions{1081, 1}, terrain::BuildOptions{400, 8}}) {
        terrain::BiomeFields g;
        require(terrain::build_biome_fields(r, terrain::builtin_modules(), &g, &error, o));
        require(g.level == f.level && g.cliff_q16 == f.cliff_q16 && g.blocked == f.blocked && g.no_stamp == f.no_stamp);
    }
    // The prototype's whole map: room to the zone border and a 1.5 m edge band.
    const std::int32_t n = 1081;
    const std::int64_t E = 1080 * 300;
    const std::vector<std::uint8_t>& F = f.zone;
    require(F[static_cast<std::size_t>(540) * n + 900] == 1 && F[static_cast<std::size_t>(540) * n + 100] == 0);   // rock east
    const std::int64_t rmax = 40000;
    const auto room = proto::distance_to(n, n, 2 * rmax + kRock.passage_mm, [&](std::size_t s) {
        if (F[s] != 1) return true;
        const std::int64_t x = static_cast<std::int64_t>(s % n) * 300, z = static_cast<std::int64_t>(s / n) * 300;
        return std::min({x, z, E - x, E - z}) < 1500;
    });
    std::vector<std::uint8_t> lv(static_cast<std::size_t>(n) * n, 3), bl(lv.size(), 0);
    std::vector<std::uint16_t> cl(lv.size(), 0);
    const std::vector<terrain::Outcrop> os = outcrops();
    for (std::size_t k = 0; k < os.size(); ++k) {
        const terrain::Outcrop& o = os[k];
        const std::int64_t d[2] = {o.cos_q16, o.sin_q16};
        const std::int32_t seed = static_cast<std::int32_t>(terrain::program_rng_seed(77, terrain::kModuleRock, 1000u + static_cast<std::uint32_t>(k)) & 0x7fffffffu);
        const std::int64_t reach = static_cast<std::int64_t>(o.major_mm) * 12 / 10 + 2000;
        const std::int32_t i0 = static_cast<std::int32_t>(std::max<std::int64_t>(0, (o.cx_mm - reach) / 300));
        const std::int32_t i1 = static_cast<std::int32_t>(std::min<std::int64_t>(n - 1, (o.cx_mm + reach) / 300));
        const std::int32_t j0 = static_cast<std::int32_t>(std::max<std::int64_t>(0, (o.cz_mm - reach) / 300));
        const std::int32_t j1 = static_cast<std::int32_t>(std::min<std::int64_t>(n - 1, (o.cz_mm + reach) / 300));
        for (std::int32_t j = j0; j <= j1; ++j)
            for (std::int32_t i = i0; i <= i1; ++i) {
                const std::size_t s = static_cast<std::size_t>(j) * n + i;
                if (F[s] != 1 || room[s] < kRock.passage_mm / 2) continue;
                const proto::Sample ps = proto::outcrop(static_cast<std::int64_t>(i) * 300 - o.cx_mm, static_cast<std::int64_t>(j) * 300 - o.cz_mm, d,
                    o.minor_mm, o.major_mm, o.height_levels, kRock.top_q16, kRock.strata, seed);
                if (ps.cliff) cl[s] = static_cast<std::uint16_t>(Q - 1);
                if (!ps.inside) continue;
                bl[s] = 1;
                lv[s] = static_cast<std::uint8_t>(std::max<int>(lv[s], std::min(31, 3 + ps.lv)));
            }
    }
    std::size_t blocked = 0;
    for (std::size_t s = 0; s < lv.size(); ++s) {
        require(f.level[s] == lv[s] && f.cliff_q16[s] == cl[s] && f.blocked[s] == bl[s] && f.no_stamp[s] == bl[s]);
        blocked += bl[s];
    }
    require(blocked > 1000);
    std::printf("fields: levels, cliffs, blocked and no_stamp identical to the prototype on 1081 x 1081 (%zu samples of rock); tilings identical\n", blocked);
}

void generate_then_client() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = rock_map(lib, true);
    req.seed = 9;
    req.layout.stamp_count = 3;
    req.min_stamp_count = 1;
    terrain::GenerateResult res;
    std::string error;
    if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(res.outcome != terrain::GenerateOutcome::kFailed);
    terrain::BiomeFields f;
    require(terrain::build_biome_fields(res.recipe, terrain::builtin_modules(), &f, &error));
    for (const terrain::TerrainPlacement& p : res.recipe.placements) {   // no stamp footprint on rock
        const std::int32_t e = lib.stamps[p.stamp].cells_x;
        for (std::int32_t j = p.z_cells; j <= p.z_cells + e; ++j)
            for (std::int32_t i = p.x_cells; i <= p.x_cells + e; ++i) require(f.blocked[f.at(i, j)] == 0);
    }
    terrain::StoredRecipe got;
    require(terrain::parse_recipe(terrain::write_recipe({res.recipe, terrain::terrain_library_hash(lib), res.hash}), &got, &error));
    terrain::HeightGrid client;
    require(terrain::compose(got.recipe, lib, &client, &error));
    require(terrain::height_grid_hash(client) == res.hash);
    dtFreeNavMesh(res.navmesh);
    std::printf("generate: 324 m plain + rock accepted (%zu stamps, none on rock, %zu attempts); client compose hashes the same (%016llx)\n",
        res.recipe.placements.size(), res.attempts.size(), static_cast<unsigned long long>(res.hash));
}

}  // namespace

int main() {
    payloads();
    footprint_matches_prototype();
    fields_match_prototype_and_tiling();
    generate_then_client();
    std::printf("terrain_rock_module_test passed\n");
    return 0;
}
