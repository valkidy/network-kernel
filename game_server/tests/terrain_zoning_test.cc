// Zoning and feature weights (docs/BIOME_FRAMEWORK_SPEC.md §3, §4; D3):
// lines zoning equals the prototype's sample for sample, windowed distances
// equal the prototype's whole-map chamfer for every tiling, Voronoi zoning is
// thread-independent and deals every zone, and recipes are turned into
// region maps or refused. Enclosed zoning (kind 2, giantwood canopy K2): the
// roll hits its share and is seed-stable, the line only splits the outside,
// and zone depth stays inside the zone and its map-edge bound.

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_zoning.h"

namespace {

namespace terrain = network_example::game_server::terrain;
constexpr std::int64_t Q = terrain::kQ16;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_zoning_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

// ---- the prototype, verbatim in substance (random_ground_measure on
// claude/desert-p0 d2cd5878: biome::Line::side and zone_by_lines' zone_of;
// biome::distance_to), as the reference.
struct ProtoLine {
    const std::int64_t* dir;
    std::int64_t off, bend_q16, meander, wl;
    std::int32_t seed;
    std::int64_t side(std::int64_t dx, std::int64_t dz, std::int64_t half) const {
        const std::int64_t u = (dx * dir[0] + dz * dir[1]) / Q, v = (-dx * dir[1] + dz * dir[0]) / Q;
        return v - (off + bend_q16 * (u * u / half) / Q + meander * terrain::gradient_noise_q16(u, 0, wl, seed) / Q);
    }
};

template <class In>
std::vector<std::int32_t> proto_distance_to(std::int32_t nx, std::int32_t nz, std::int64_t cap_mm, In in) {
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

// Three line setups on a 648 m map (2161 samples), the kind the prototype
// rolled: bent, meandering, at odd angles, 2 and 3 zones.
struct Case { std::int64_t dir_a[2], dir_b[2]; std::int64_t off_a, off_b, bend_a, bend_b, mea_a, mea_b, wl_a, wl_b; std::int32_t zones; };
const Case kCases[] = {
    {{60547, 25080}, {-25080, 60547}, 52000, -31000, 13107, -9000, 32000, 20000, 210000, 160000, 3},
    {{0, 65536}, {65536, 0}, -80000, 0, -26214, 0, 45000, 0, 300000, 100000, 2},
    {{-46341, 46341}, {60547, -25080}, 40000, -30000, 0, 26214, 19440, 38880, 162000, 243000, 3},
};

void lines_match_prototype() {
    const std::int32_t n = 2161;
    const std::int64_t half = static_cast<std::int64_t>(n - 1) * 300 / 2;
    for (const Case& c : kCases) {
        const std::int32_t seeds[2] = {1301, 1302};
        const terrain::ZoningLine lines[2] = {
            {static_cast<std::int32_t>(c.dir_a[0]), static_cast<std::int32_t>(c.dir_a[1]), static_cast<std::int32_t>(c.off_a),
                static_cast<std::int32_t>(c.bend_a), static_cast<std::int32_t>(c.mea_a), static_cast<std::int32_t>(c.wl_a)},
            {static_cast<std::int32_t>(c.dir_b[0]), static_cast<std::int32_t>(c.dir_b[1]), static_cast<std::int32_t>(c.off_b),
                static_cast<std::int32_t>(c.bend_b), static_cast<std::int32_t>(c.mea_b), static_cast<std::int32_t>(c.wl_b)}};
        std::vector<std::uint8_t> got(static_cast<std::size_t>(n) * n), got1(got.size());
        terrain::zone_lines(n, n, lines, seeds, c.zones, got.data(), 8);
        terrain::zone_lines(n, n, lines, seeds, c.zones, got1.data(), 1);
        require(got == got1);
        const ProtoLine A{c.dir_a, c.off_a, c.bend_a, c.mea_a, c.wl_a, seeds[0]};
        const ProtoLine B{c.dir_b, c.off_b, c.bend_b, c.mea_b, c.wl_b, seeds[1]};
        std::size_t diff = 0, count[3] = {0, 0, 0};
        for (std::int32_t j = 0; j < n; ++j)
            for (std::int32_t i = 0; i < n; ++i) {
                const std::int64_t dx = static_cast<std::int64_t>(i) * 300 - half, dz = static_cast<std::int64_t>(j) * 300 - half;
                const int want = A.side(dx, dz, half) < 0 ? 0 : (c.zones < 3 ? 1 : (B.side(dx, dz, half) < 0 ? 1 : 2));
                const std::uint8_t g = got[static_cast<std::size_t>(j) * n + i];
                diff += g != want;
                ++count[g];
            }
        require(diff == 0);
        for (int z = 0; z < c.zones; ++z) require(count[z] > 0);
        std::printf("lines (%d zones): identical to the prototype on %d x %d samples (zones %zu / %zu / %zu)\n", c.zones, n, n,
            count[0], count[1], count[2]);
    }
}

void distances_match_prototype() {
    const std::int32_t n = 1081;   // 324 m
    const std::int32_t seeds[2] = {7, 8};
    const terrain::ZoningLine lines[2] = {{60547, 25080, 30000, 13107, 25000, 120000}, {-25080, 60547, -20000, -6553, 15000, 90000}};
    std::vector<std::uint8_t> region(static_cast<std::size_t>(n) * n);
    terrain::zone_lines(n, n, lines, seeds, 3, region.data(), 0);
    const std::int32_t cap = 40000;
    for (std::uint8_t zone = 0; zone < 3; ++zone)
        for (bool outside : {false, true}) {
            const auto ref = proto_distance_to(n, n, cap, [&](std::size_t s) { return outside ? region[s] != zone : region[s] == zone; });
            for (std::int32_t tile : {400, 37, 1081}) {
                for (std::int32_t tj = 0; tj < n; tj += tile)
                    for (std::int32_t ti = 0; ti < n; ti += tile) {
                        const terrain::SampleBox core{ti, tj, std::min(n, ti + tile), std::min(n, tj + tile)};
                        const terrain::ZoneDistance d = terrain::zone_distance(region, n, n, core, zone, outside, cap);
                        for (std::int32_t j = core.j0; j < core.j1; ++j)
                            for (std::int32_t i = core.i0; i < core.i1; ++i) require(d.at(i, j) == ref[static_cast<std::size_t>(j) * n + i]);
                    }
            }
        }
    std::printf("distances: windowed = whole-map prototype chamfer for 3 zones x in/out x tiles 400 / 37 / 1081 (cap 40 m)\n");
}

void weights() {
    const std::int64_t half = 20000;
    require(terrain::feature_weight_q16(true, 0, 0, half, -1) == Q / 2);
    require(terrain::feature_weight_q16(false, 0, 0, half, -1) == Q / 2);
    require(terrain::feature_weight_q16(true, half, 0, half, -1) == Q);
    require(terrain::feature_weight_q16(false, 0, half, half, -1) == 0);
    require(terrain::feature_weight_q16(true, half, 0, half, 0) == 0);   // dies at a hard border
    // Monotone across the border: inside rises, outside falls.
    std::int64_t last = -1;
    for (std::int64_t d = 0; d <= half; d += 500) {
        const std::int64_t w = terrain::feature_weight_q16(true, d, 0, half, -1);
        require(w >= last);
        last = w;
    }
    std::printf("weights: 0.5 on the border, 1 / 0 at half the blend, hard borders to 0, monotone\n");
}

terrain::TerrainRecipe recipe_with(terrain::ZoningKind kind, std::uint8_t features) {
    terrain::TerrainRecipe r;
    r.cells_x = r.cells_z = 2160;
    terrain::GroundProgram& p = r.program;
    p.biome = 1;
    p.ground_seed = 99;
    p.base_level = 3;
    p.zoning = kind;
    p.feature_count = features;
    p.feature_ids[0] = 0; p.feature_ids[1] = 1; p.feature_ids[2] = 2;
    p.spawn_feature = 0;
    p.share_q16[0] = 21845; p.share_q16[1] = 21845; p.share_q16[2] = 21846;
    p.lines = {{60547, 25080, 52000, 13107, 32000, 210000}, {-25080, 60547, -31000, -9000, 20000, 160000}};
    p.voronoi = {140000, 49000, 0};
    return r;
}

void region_maps() {
    std::string error;
    std::vector<std::uint8_t> a, b;
    // Lines: the recipe's seeds come from the ground seed.
    terrain::TerrainRecipe lines = recipe_with(terrain::ZoningKind::kLines, 3);
    require(terrain::build_region_map(lines, &a, &error, 8));
    require(terrain::build_region_map(lines, &b, &error, 1));
    require(a == b && a.size() == 2161u * 2161u);
    require(terrain::zoning_line_seed(99, 0) != terrain::zoning_line_seed(99, 1) && terrain::zoning_line_seed(99, 0) != terrain::zoning_line_seed(100, 0));
    // One feature: one zone.
    terrain::TerrainRecipe one = recipe_with(terrain::ZoningKind::kLines, 1);
    require(terrain::build_region_map(one, &a, &error));
    for (std::uint8_t v : a) require(v == 0);
    // Three zones need two lines.
    terrain::TerrainRecipe short_lines = lines;
    short_lines.program.lines.resize(1);
    require(!terrain::build_region_map(short_lines, &a, &error) && error.find("zoning lines") != std::string::npos);
    // Voronoi: thread-independent, every zone dealt, the centre in the spawn zone.
    terrain::TerrainRecipe vor = recipe_with(terrain::ZoningKind::kVoronoi, 3);
    vor.program.spawn_feature = 2;
    require(terrain::build_region_map(vor, &a, &error, 8));
    require(terrain::build_region_map(vor, &b, &error, 1));
    require(a == b);
    std::size_t count[3] = {0, 0, 0};
    for (std::uint8_t v : a) ++count[v];
    require(count[0] > 0 && count[1] > 0 && count[2] > 0);
    require(a[1080u * 2161u + 1080u] == 2);
    terrain::TerrainRecipe tiny = vor;
    tiny.program.voronoi.region_mm = 6000;
    require(!terrain::build_region_map(tiny, &a, &error));
    std::printf("region maps: lines / Voronoi thread-independent, one-zone maps, missing lines refused, centre in the spawn zone (Voronoi %zu / %zu / %zu)\n",
        count[0], count[1], count[2]);
}

void enclosed() {
    std::string error;
    constexpr std::int32_t n = 2161;   // 648 m
    double deepest_035 = 0;
    for (const std::int64_t target : {19661ll, 22938ll, 29491ll}) {   // 0.30, 0.35, 0.45
        for (std::int32_t seed = 1; seed <= 4; ++seed) {
            terrain::TerrainRecipe r = recipe_with(terrain::ZoningKind::kEnclosed, 3);
            r.program.ground_seed = seed;
            r.program.lines.resize(1);
            terrain::EnclosedRoll roll;
            roll.share_q16 = target;
            terrain::ProgramRng rng(terrain::program_rng_seed(seed, 0, 7));
            std::int64_t got = 0;
            require(terrain::roll_enclosed_zoning(rng, seed, n, n, roll, &r.program.enclosed, &got, &error));
            // The same seed rolls the same zone.
            terrain::ProgramRng again(terrain::program_rng_seed(seed, 0, 7));
            terrain::EnclosedZoning same;
            require(terrain::roll_enclosed_zoning(again, seed, n, n, roll, &same, nullptr, &error));
            require(std::memcmp(&same, &r.program.enclosed, sizeof(same)) == 0);
            const terrain::EnclosedZoning& e = r.program.enclosed;
            const double aspect = static_cast<double>(e.semi_u_mm) / e.semi_v_mm;
            require(aspect >= 0.999 && aspect <= 1.801);
            std::vector<std::uint8_t> a, b;
            require(terrain::build_region_map(r, &a, &error, 8));
            require(terrain::build_region_map(r, &b, &error, 1));
            require(a == b);
            std::size_t count[3] = {0, 0, 0};
            for (std::uint8_t v : a) ++count[v];
            const double share = static_cast<double>(count[0]) / a.size();
            require(std::abs(share - static_cast<double>(target) / Q) <= 0.03);
            require(count[1] > 0 && count[2] > 0);
            // The line splits only the outside: zone 0 is the curve alone.
            const std::int32_t es = terrain::zoning_enclosed_seed(seed);
            for (std::int32_t j = 0; j < n; j += 7)
                for (std::int32_t i = 0; i < n; i += 7) {
                    const std::int64_t dx = static_cast<std::int64_t>(i) * 300 - 324000, dz = static_cast<std::int64_t>(j) * 300 - 324000;
                    require((a[static_cast<std::size_t>(j) * n + i] == 0) == (terrain::enclosed_value_q16(e, es, dx, dz) < 0));
                }
            // Depth: 0 outside and on the map edge, never past the map-edge distance.
            const std::vector<std::int32_t> d = terrain::zone_depth(a, n, n, 0, 300000);
            std::int32_t deepest = 0;
            for (std::int32_t j = 0; j < n; ++j)
                for (std::int32_t i = 0; i < n; ++i) {
                    const std::size_t s = static_cast<std::size_t>(j) * n + i;
                    if (a[s] != 0) require(d[s] == 0);
                    const std::int32_t edge = std::min({i, j, n - 1 - i, n - 1 - j}) * 300;
                    require(d[s] <= edge);
                    deepest = std::max(deepest, d[s]);
                }
            require(deepest > 0);
            if (target == 22938) deepest_035 = std::max(deepest_035, deepest / 1000.0);
            std::printf("enclosed share %.2f seed %d: rolled %.3f, map %.3f, semi %.0f x %.0f m, meander %.3f, deepest %.0f m, outside %zu / %zu\n",
                static_cast<double>(target) / Q, seed, static_cast<double>(got) / Q, share, e.semi_u_mm / 1000.0, e.semi_v_mm / 1000.0,
                static_cast<double>(e.meander_q16) / Q, deepest / 1000.0, count[1], count[2]);
        }
    }
    // Layer 2 needs depth >= 75 m (canopy plan §19.2): a 0.35 forest on 648 m has it.
    require(deepest_035 >= 75.0);
    // Two zones need no line; three need one.
    terrain::TerrainRecipe two = recipe_with(terrain::ZoningKind::kEnclosed, 2);
    two.program.lines.clear();
    terrain::ProgramRng rng(terrain::program_rng_seed(5, 0, 7));
    require(terrain::roll_enclosed_zoning(rng, 5, n, n, terrain::EnclosedRoll{}, &two.program.enclosed, nullptr, &error));
    std::vector<std::uint8_t> a;
    require(terrain::build_region_map(two, &a, &error));
    for (std::uint8_t v : a) require(v < 2);
    terrain::TerrainRecipe three = two;
    three.program.feature_count = 3;
    require(!terrain::build_region_map(three, &a, &error) && error.find("split the outside") != std::string::npos);
    terrain::TerrainRecipe empty = two;
    empty.program.enclosed.semi_u_mm = 0;
    require(!terrain::build_region_map(empty, &a, &error));
    std::printf("enclosed: shares within 3%%, seed-stable, thread-independent, line splits only the outside, depth bounded (deepest at 0.35: %.0f m)\n", deepest_035);
}

}  // namespace

int main() {
    lines_match_prototype();
    distances_match_prototype();
    weights();
    region_maps();
    enclosed();
    std::printf("terrain_zoning_test passed\n");
    return 0;
}
