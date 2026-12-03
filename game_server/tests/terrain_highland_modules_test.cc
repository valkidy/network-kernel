// Highland modules (docs/BIOME_FRAMEWORK_SPEC.md §11; D5c): the ridge (with
// its slope limiter run per tile over a window) and the slot canyon, against
// the desert P0 prototype (claude/desert-p0 d2cd5878, copied here as the
// reference): fields identical on a whole map for any tiling, payloads
// round-trip, and a generated highland map with a canyon composes on a
// client to the same hash.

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
        std::fprintf(stderr, "terrain_highland_modules_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

namespace proto {   // claude/desert-p0 d2cd5878
std::int64_t isqrt(std::int64_t v) {
    if (v <= 0) return 0;
    std::int64_t r = static_cast<std::int64_t>(std::sqrt(static_cast<double>(v)));
    while (r * r > v) --r;
    while ((r + 1) * (r + 1) <= v) ++r;
    return r;
}
std::int64_t smooth_q16(std::int64_t t) {
    t = std::clamp<std::int64_t>(t, 0, Q);
    return t * t / Q * (3 * Q - 2 * t) / Q;
}
std::int64_t fbm_q16(std::int64_t x, std::int64_t z, std::int64_t wl, int octaves, std::int64_t gain_q16, std::int32_t seed, bool ridged) {
    std::int64_t sum = 0, total = 0, w = Q;
    for (int o = 0; o < octaves; ++o) {
        std::int64_t n = terrain::gradient_noise_q16(x, z, wl >> o, seed + 31 * o);
        if (ridged) n = Q - 2 * std::abs(n);
        sum += w * n / Q;
        total += w;
        w = w * gain_q16 / Q;
    }
    return sum * Q / total;
}
// The prototype flattened a pad at the map's centre for the spawn; the
// modules dropped it (E4: a level's arrival is chosen on the finished map),
// so the reference keeps its shape with the pad at full weight everywhere.
std::int64_t pad_q16(std::int64_t, std::int64_t, std::int64_t) { return Q; }
std::int64_t field_weight(bool inside, std::int64_t d_in, std::int64_t d_out, std::int64_t half, std::int64_t d_hard) {
    const std::int64_t h = std::max<std::int64_t>(1, half);
    std::int64_t w = inside ? Q / 2 + smooth_q16(std::min(d_in, h) * Q / h) / 2 : Q / 2 - smooth_q16(std::min(d_out, h) * Q / h) / 2;
    if (d_hard >= 0) w = w * smooth_q16(std::min(d_hard, h) * Q / h) / Q;
    return w;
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
void limit_slope(std::vector<std::uint8_t>* L, int nx, int nz, int run_cells) {
    const std::int64_t S = 3LL * run_cells;
    std::vector<std::int64_t> h(L->size());
    for (std::size_t k = 0; k < h.size(); ++k) h[k] = (*L)[k] * S;
    auto relax = [&](int i, int j, int di, int dj, std::int64_t c) {
        const int a = i + di, b = j + dj;
        if (a < 0 || b < 0 || a >= nx || b >= nz) return;
        auto& p = h[static_cast<std::size_t>(j) * nx + i];
        p = std::min(p, h[static_cast<std::size_t>(b) * nx + a] + c);
    };
    for (int j = 0; j < nz; ++j)
        for (int i = 0; i < nx; ++i) { relax(i, j, -1, 0, 3); relax(i, j, 0, -1, 3); relax(i, j, -1, -1, 4); relax(i, j, 1, -1, 4); }
    for (int j = nz - 1; j >= 0; --j)
        for (int i = nx - 1; i >= 0; --i) { relax(i, j, 1, 0, 3); relax(i, j, 0, 1, 3); relax(i, j, 1, 1, 4); relax(i, j, -1, 1, 4); }
    for (std::size_t k = 0; k < h.size(); ++k) (*L)[k] = static_cast<std::uint8_t>(h[k] / S);
}
}  // namespace proto

const terrain::RidgeParams kRidge{97000, 14, 0, 22937, 3000};   // 35% cliffs, 3 m a level

terrain::TerrainRecipe highland(const terrain::TerrainLibrary& lib, bool ridge, std::vector<terrain::Canyon> canyons, bool sand) {
    terrain::TerrainRecipe r = terrain_test::parity_recipe(lib);
    r.placements.clear();
    r.cells_x = r.cells_z = 1080;   // 324 m
    r.terrace.levels = 32;
    terrain::GroundProgram& g = r.program;
    g.biome = 2;
    g.program_hash = terrain::builtin_modules().hash();
    g.ground_seed = 4711;
    g.base_level = 12;
    g.feature_count = 2;
    g.feature_ids[0] = 0;   // plain (the shipped catalog's ids)
    g.feature_ids[1] = 3;   // ridge
    g.spawn_feature = 0;
    terrain::bind_v2_zone_modules(&g);   // plain steps on zone 0, the ridge module on zone 1
    g.blend_mm = 40000;
    g.lines.push_back({0, -65536, 0, 6553, 15000, 120000});   // zone 0 (plain) west, zone 1 (ridge) east, bent
    if (sand) g.modules.push_back({terrain::kModuleSand, 1, terrain::encode(terrain::SandParams{500, 160000})});
    if (ridge) g.modules.push_back({terrain::kModuleRidge, 1, terrain::encode(kRidge)});
    for (const terrain::Canyon& c : canyons) g.structures.push_back({terrain::kModuleCanyon, 1, terrain::encode(c)});
    return r;
}

// A slot in the plain (west), turned 70 deg, bent, ramps up to the base.
terrain::Canyon slot() {
    terrain::Canyon c;
    c.cx_mm = 80000;
    c.cz_mm = 162000;
    c.cos_q16 = 22415;   // cos 70
    c.sin_q16 = 61584;   // sin 70
    c.length_mm = 110000;
    c.width_mm = 4300;
    c.bend_q16 = 9830;
    c.depth_levels = 6;
    c.top_levels[0] = c.top_levels[1] = 12;
    c.ramp_mm[0] = c.ramp_mm[1] = 6 * 3700;
    return c;
}

void payloads() {
    terrain::RidgeParams p;
    require(terrain::decode(terrain::encode(kRidge), &p) && p.levels == 14 && p.run_mm == 3000 && p.cliff_q16 == 22937);
    terrain::Canyon c;
    const std::vector<std::uint8_t> b = terrain::encode(slot());
    require(b.size() == 40 && terrain::decode(b, &c) && terrain::encode(c) == b && c.ramp_mm[1] == 22200 && c.top_levels[1] == 12);
    // A zigzag canyon carries its own amplitude and period (48 B).
    terrain::Canyon z = c, z2;
    z.zig_amp_mm = 750;
    z.zig_period_mm = 9000;
    const std::vector<std::uint8_t> zb = terrain::encode(z);
    require(zb.size() == 48 && terrain::decode(zb, &z2) && terrain::encode(z2) == zb && z2.zig_amp_mm == 750 && z2.zig_period_mm == 9000);
    std::printf("payloads: ridge parameters and canyons round-trip\n");
}

void ridge_matches_prototype_and_tiling() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::TerrainRecipe r = highland(lib, true, {}, false);
    std::string error;
    terrain::BiomeFields f;
    if (!terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error));
    for (const terrain::BuildOptions o : {terrain::BuildOptions{37, 3}, terrain::BuildOptions{1081, 1}, terrain::BuildOptions{400, 8},
             terrain::BuildOptions{150, 16}}) {
        terrain::BiomeFields g;
        require(terrain::build_biome_fields(r, terrain::builtin_modules(), &g, &error, o));
        require(g.level == f.level && g.cliff_q16 == f.cliff_q16);
    }
    const std::int32_t n = 1081;
    const std::int64_t E = 1080 * 300, half = r.program.blend_mm / 2;
    const std::vector<std::uint8_t>& F = f.zone;
    const auto rin = proto::distance_to(n, n, half, [&](std::size_t s) { return F[s] != 1; });
    const auto rout = proto::distance_to(n, n, half, [&](std::size_t s) { return F[s] == 1; });
    const std::int32_t seed = static_cast<std::int32_t>(terrain::program_rng_seed(4711, terrain::kModuleRidge, 0) & 0x7fffffffu);
    std::vector<std::uint8_t> L(static_cast<std::size_t>(n) * n, 12);
    std::vector<std::uint16_t> cl(L.size(), 0);
    for (std::size_t s = 0; s < L.size(); ++s) {
        const std::int64_t x = static_cast<std::int64_t>(s % n) * 300, z = static_cast<std::int64_t>(s / n) * 300;
        std::int64_t w = proto::field_weight(F[s] == 1, rin[s], rout[s], half, -1);
        w = w * proto::pad_q16(x, z, E) / Q;
        if (w == 0) continue;
        const std::int64_t v = std::clamp<std::int64_t>((proto::fbm_q16(x, z, kRidge.wavelength_mm, 3, Q / 2, seed, true) + Q * 4 / 10) * Q / (Q * 14 / 10), 0, Q);
        L[s] = static_cast<std::uint8_t>(12 + (kRidge.levels * v / Q * v / Q * w + Q / 2) / Q);
        cl[s] = static_cast<std::uint16_t>(kRidge.cliff_q16 * w / Q);
    }
    std::vector<std::uint8_t> raw = L;
    proto::limit_slope(&L, n, n, kRidge.run_mm / 300);
    std::size_t lowered = 0, high = 0;
    for (std::size_t s = 0; s < L.size(); ++s) {
        require(f.level[s] == L[s] && f.cliff_q16[s] == cl[s]);
        lowered += L[s] < raw[s];
        high += L[s] >= 20;
    }
    require(lowered > 1000 && high > 1000);
    std::printf("ridge: levels and cliffs identical to the prototype (whole-map limiter) for tiles 37 / 150 / 400 / 1081; %zu samples lowered by the limiter, %zu at 8+ levels up\n",
        lowered, high);
}

void canyon_matches_prototype() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::Canyon cn = slot();
    const terrain::TerrainRecipe r = highland(lib, false, {cn}, false);
    std::string error;
    terrain::BiomeFields f;
    require(terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error));
    terrain::BiomeFields g;
    require(terrain::build_biome_fields(r, terrain::builtin_modules(), &g, &error, terrain::BuildOptions{41, 5}));
    require(g.level == f.level && g.cliff_q16 == f.cliff_q16 && g.riser_free == f.riser_free);
    const std::int32_t n = 1081;
    const std::int32_t seed = static_cast<std::int32_t>(terrain::program_rng_seed(4711, terrain::kModuleCanyon, 0) & 0x7fffffffu);
    const std::int64_t hl = cn.length_mm / 2, hw0 = cn.width_mm / 2, step = 3700;
    const int floor_level = 12 - cn.depth_levels;
    std::size_t floor = 0, ramp = 0, freed = 0;
    for (std::int32_t j = 0; j < n; ++j)
        for (std::int32_t i = 0; i < n; ++i) {
            const std::size_t s = static_cast<std::size_t>(j) * n + i;
            std::uint8_t lv = 12, rf = 0;
            std::uint16_t cl = 0;
            const std::int64_t dx = static_cast<std::int64_t>(i) * 300 - cn.cx_mm, dz = static_cast<std::int64_t>(j) * 300 - cn.cz_mm;
            const std::int64_t u = (dx * cn.cos_q16 + dz * cn.sin_q16) / Q;
            const int e = u >= 0 ? 1 : 0;
            const std::int64_t past = std::abs(u) - hl;
            if (past <= cn.ramp_mm[e] + 6000) {
                const std::int64_t v = (-dx * cn.sin_q16 + dz * cn.cos_q16) / Q - cn.bend_q16 * (u * u / std::max<std::int64_t>(1, hl)) / Q;
                const std::int64_t hw = hw0 * (Q + 10 * terrain::gradient_noise_q16(u, 0, std::max<std::int64_t>(30000, hl / 2), seed) / 100) / Q;
                const std::int64_t av = std::abs(v);
                if (past > cn.ramp_mm[e]) {
                    if (av < hw + 3000) rf = 1;
                } else if (av < hw + 3000) {
                    if (av >= hw) {
                        cl = static_cast<std::uint16_t>(Q - 1);
                    } else {
                        int l = floor_level;
                        if (past > 0) l = std::min<int>(cn.top_levels[e], floor_level + static_cast<int>(past / step) + 1);
                        lv = static_cast<std::uint8_t>(std::min<int>(lv, l));
                        cl = (past <= 0 || av >= hw - 500) ? static_cast<std::uint16_t>(Q - 1) : 0;
                        if (past > 0 && av < hw - 500) rf = 1;
                        floor += past <= 0;
                        ramp += past > 0;
                    }
                }
            }
            require(f.level[s] == lv && f.cliff_q16[s] == cl && f.riser_free[s] == rf);
            freed += rf;
        }
    require(floor > 1000 && ramp > 100 && freed > ramp);
    std::printf("canyon: levels, cliffs and riser_free identical to the prototype's draw (%zu floor, %zu ramp, %zu riser_free samples); tilings identical\n",
        floor, ramp, freed);
}

void generate_then_client() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = highland(lib, true, {slot()}, true);
    req.seed = 21;
    req.layout.stamp_count = 3;
    req.min_stamp_count = 1;
    terrain::GenerateResult res;
    std::string error;
    if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(res.outcome != terrain::GenerateOutcome::kFailed);
    const terrain::AttemptReport& a = res.attempts.back();
    terrain::StoredRecipe got;
    require(terrain::parse_recipe(terrain::write_recipe({res.recipe, terrain::terrain_library_hash(lib), res.hash}), &got, &error));
    terrain::HeightGrid client;
    require(terrain::compose(got.recipe, lib, &client, &error));
    require(terrain::height_grid_hash(client) == res.hash);
    // The canyon's floor is ~7 m under the plain and still reached (accepted).
    const std::int32_t ci = slot().cx_mm / 300, cj = slot().cz_mm / 300;
    require(client.at(ci, cj) < client.at(ci, cj + 60) - 500);
    dtFreeNavMesh(res.navmesh);
    std::printf("generate: 324 m plain + ridge + slot canyon accepted (reach %u/%u, %.0f m2 unreachable); client compose hashes the same (%016llx)\n",
        a.check.probes_reached, a.check.probes_on_mesh, a.check.unreachable_area_m2, static_cast<unsigned long long>(res.hash));
}

}  // namespace

int main() {
    payloads();
    ridge_matches_prototype_and_tiling();
    canyon_matches_prototype();
    generate_then_client();
    std::printf("terrain_highland_modules_test passed\n");
    return 0;
}
