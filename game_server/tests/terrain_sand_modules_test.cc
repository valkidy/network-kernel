// Sand modules (docs/BIOME_FRAMEWORK_SPEC.md §11; D5a): sand undulation,
// plain steps and dunes, against the desert P0 prototype (random_ground_measure
// on claude/desert-p0 d2cd5878, copied here as the reference): per-sample
// formulas identical, whole-map fields identical (overlay within the 1 mm
// the staged spawn pad rounds differently), any tiling the same, payloads
// round-trip, and a generated desert map composes on a client to the same hash.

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
        std::fprintf(stderr, "terrain_sand_modules_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

// ---- the prototype (claude/desert-p0 d2cd5878), verbatim in substance
namespace proto {
constexpr std::int64_t kDir16[16][2] = {{65536, 0}, {60547, 25080}, {46341, 46341}, {25080, 60547}, {0, 65536},
    {-25080, 60547}, {-46341, 46341}, {-60547, 25080}, {-65536, 0}, {-60547, -25080}, {-46341, -46341},
    {-25080, -60547}, {0, -65536}, {25080, -60547}, {46341, -46341}, {60547, -25080}};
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
std::int64_t floor_mod(std::int64_t a, std::int64_t m) { return ((a % m) + m) % m; }
struct Roll {
    std::int64_t dune_spacing_mm, dune_warp_mm, dune_cont_q16, dune_var_q16, dune_sharp_q16, stoss_tan_q16, lee_tan_q16;
};
std::int64_t dunes_mm(const Roll& r, std::int64_t x, std::int64_t z, std::int64_t spacing, std::int64_t height, int wind, std::int32_t seed) {
    const auto& d = kDir16[wind & 15];
    const std::int64_t along = (x * d[0] + z * d[1]) / Q + r.dune_warp_mm * spacing / r.dune_spacing_mm * terrain::gradient_noise_q16(x, z, 3 * spacing, seed + 31) / Q;
    const std::int64_t across = (-x * d[1] + z * d[0]) / Q;
    const std::int64_t crest_wl = spacing * (Q + 4 * r.dune_cont_q16) / Q;
    const std::int64_t c = terrain::gradient_noise_q16(along * crest_wl / (2 * spacing), across, crest_wl, seed + 33);
    const std::int64_t presence = smooth_q16((c + Q * 45 / 100) * Q / (Q * 6 / 10));
    const std::int64_t var = Q - r.dune_var_q16 * (Q - terrain::gradient_noise_q16(x, z, 3 * spacing, seed + 32)) / (2 * Q);
    const std::int64_t h = height * presence / Q * var / Q;
    if (h <= 0) return 0;
    const std::int64_t a = r.dune_sharp_q16;
    const std::int64_t stoss = height * (Q + a) / r.stoss_tan_q16, lee = height * (Q + a) / r.lee_tan_q16;
    const std::int64_t flat = std::max<std::int64_t>(0, spacing - stoss - lee);
    const std::int64_t ph = floor_mod(along, spacing);
    const std::int64_t f = ph < flat ? 0 : ph < flat + stoss ? (ph - flat) * Q / std::max<std::int64_t>(1, stoss)
                                                          : (spacing - ph) * Q / std::max<std::int64_t>(1, lee);
    const std::int64_t t = (Q - a) * f / Q + a * (f * f / Q) / Q;
    return h * t / Q;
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
}  // namespace proto

terrain::DuneParams dune_params() {
    terrain::DuneParams p;
    p.spacing_mm = 90000;
    p.height_mm = 8300;
    p.var_q16 = 26214;
    p.sharp_q16 = 46000;
    p.stoss_tan_q16 = 13930;   // 12 deg
    p.lee_tan_q16 = 37840;     // 30 deg
    p.cont_q16 = 34000;
    p.warp_mm = 27000;
    p.sec_scale_q16 = 19660;
    p.sec_height_q16 = 13107;
    p.wind = 9;
    return p;
}

void formulas_match_prototype() {
    const terrain::DuneParams p = dune_params();
    const proto::Roll r{p.spacing_mm, p.warp_mm, p.cont_q16, p.var_q16, p.sharp_q16, p.stoss_tan_q16, p.lee_tan_q16};
    const terrain::SandParams sp{1500, 81000};
    const terrain::PlainStepParams pp{2, 140000, 26214};
    std::size_t nonzero = 0;
    for (std::int64_t z = 0; z < 648000; z += 2700)
        for (std::int64_t x = 0; x < 648000; x += 3100) {
            const std::int64_t main = terrain::dune_field_mm(p, x, z, p.spacing_mm, p.height_mm, p.wind, 1100);
            require(main == proto::dunes_mm(r, x, z, p.spacing_mm, p.height_mm, p.wind, 1100));
            require(terrain::dunes_mm(p, x, z, 1100, 1200) ==
                main + proto::dunes_mm(r, x, z, p.spacing_mm * p.sec_scale_q16 / Q, p.height_mm * p.sec_height_q16 / Q, p.wind + 2, 1200));
            require(terrain::sand_mm(sp, x, z, 41) == sp.amp_mm * proto::fbm_q16(x, z, sp.wavelength_mm, 2, Q / 2, 41, false) / Q);
            const std::int64_t v = std::clamp<std::int64_t>((proto::fbm_q16(x, z, pp.wavelength_mm, 2, Q / 2, 81, false) + Q * 6 / 10) * Q / (Q * 12 / 10), 0, Q - 1);
            require(terrain::plain_step_levels(pp, x, z, 81) == (pp.steps + 1) * v / Q);
            nonzero += main > 0;
        }
    require(nonzero > 1000);
    std::printf("formulas: dunes (main + secondary), sand and plain steps identical to the prototype (%zu dune samples > 0)\n", nonzero);
}

void payloads() {
    const terrain::DuneParams p = dune_params();
    terrain::DuneParams q;
    std::vector<std::uint8_t> b = terrain::encode(p);
    require(b.size() == 27 && terrain::decode(b, &q) && terrain::encode(q) == b);
    b.pop_back();
    require(!terrain::decode(b, &q));
    terrain::SandParams s;
    require(terrain::decode(terrain::encode(terrain::SandParams{1500, 81000}), &s) && s.amp_mm == 1500 && s.wavelength_mm == 81000);
    terrain::PlainStepParams ps;
    require(terrain::decode(terrain::encode(terrain::PlainStepParams{3, 140000, 26214}), &ps) && ps.steps == 3 && ps.cliff_q16 == 26214);
    std::vector<std::uint8_t> longer = terrain::encode(terrain::SandParams{1, 2});
    longer.push_back(0);
    require(!terrain::decode(longer, &s));
    std::printf("payloads: round trip; short or long refused\n");
}

// A 216 m desert program: plain (zone 0, the centre) and dunes (zone 1).
terrain::TerrainRecipe desert(const terrain::TerrainLibrary& lib) {
    terrain::TerrainRecipe r = terrain_test::parity_recipe(lib);
    r.placements.clear();
    r.cells_x = r.cells_z = 720;
    r.terrace.levels = 32;
    terrain::GroundProgram& g = r.program;
    g.biome = 1;
    g.program_hash = terrain::builtin_modules().hash();
    g.ground_seed = 2026;
    g.base_level = 3;
    g.feature_count = 2;
    g.feature_ids[0] = 0;   // plain (the shipped catalog's ids)
    g.feature_ids[1] = 1;   // dunes
    g.spawn_feature = 0;
    terrain::bind_v2_zone_modules(&g);   // plain steps on zone 0, the dunes module on zone 1
    g.blend_mm = 40000;
    g.lines.push_back({60547, 25080, 40000, 13107, 6000, 70000});
    g.modules.push_back({terrain::kModuleSand, 1, terrain::encode(terrain::SandParams{1500, 81000})});
    g.modules.push_back({terrain::kModulePlainSteps, 1, terrain::encode(terrain::PlainStepParams{2, 140000, 26214})});
    terrain::DuneParams dp = dune_params();
    dp.spacing_mm = 43000;
    dp.height_mm = 4000;
    g.modules.push_back({terrain::kModuleDunes, 1, terrain::encode(dp)});
    return r;
}

void fields_match_prototype_and_tiling() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::TerrainRecipe r = desert(lib);
    std::string error;
    terrain::BiomeFields f;
    if (!terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(terrain::build_biome_fields(r, terrain::builtin_modules(), &f, &error));
    for (const terrain::BuildOptions o : {terrain::BuildOptions{37, 3}, terrain::BuildOptions{721, 1}, terrain::BuildOptions{400, 8}}) {
        terrain::BiomeFields g;
        require(terrain::build_biome_fields(r, terrain::builtin_modules(), &g, &error, o));
        require(g.level == f.level && g.overlay_mm == f.overlay_mm && g.cliff_q16 == f.cliff_q16 && g.no_stamp == f.no_stamp);
    }
    // The prototype's whole-map computation with the modules' seeds.
    const std::int32_t n = 721;
    const std::int64_t E = 720 * 300, half = r.program.blend_mm / 2;
    auto seed = [&](std::uint8_t id, std::uint32_t salt) { return static_cast<std::int32_t>(terrain::program_rng_seed(r.program.ground_seed, id, salt) & 0x7fffffffu); };
    const std::vector<std::uint8_t>& F = f.zone;
    const auto p_in = proto::distance_to(n, n, half, [&](std::size_t s) { return F[s] != 0; });
    const auto p_out = proto::distance_to(n, n, half, [&](std::size_t s) { return F[s] == 0; });
    const auto d_in = proto::distance_to(n, n, half, [&](std::size_t s) { return F[s] != 1; });
    const auto d_out = proto::distance_to(n, n, half, [&](std::size_t s) { return F[s] == 1; });
    terrain::DuneParams dp;
    terrain::decode(r.program.modules[2].payload, &dp);
    const proto::Roll pr{dp.spacing_mm, dp.warp_mm, dp.cont_q16, dp.var_q16, dp.sharp_q16, dp.stoss_tan_q16, dp.lee_tan_q16};
    std::size_t over_diff = 0, stepped = 0, stamped = 0;
    for (std::int32_t j = 0; j < n; ++j)
        for (std::int32_t i = 0; i < n; ++i) {
            const std::size_t s = static_cast<std::size_t>(j) * n + i;
            const std::int64_t x = static_cast<std::int64_t>(i) * 300, z = static_cast<std::int64_t>(j) * 300;
            // plain steps
            std::int64_t lv = 3, cl = 0;
            std::int64_t w = proto::field_weight(F[s] == 0, p_in[s], p_out[s], half, -1) * proto::pad_q16(x, z, E) / Q;
            if (w > Q / 2) {
                const std::int64_t wi = (w - Q / 2) * 2;
                const std::int64_t v = std::clamp<std::int64_t>((proto::fbm_q16(x, z, 140000, 2, Q / 2, seed(3, 0), false) + Q * 6 / 10) * Q / (Q * 12 / 10), 0, Q - 1);
                lv += (2 + 1) * v / Q * wi / Q;
                cl = 26214 * wi / Q;
            }
            require(f.level[s] == lv && f.cliff_q16[s] == cl);
            stepped += lv > 3;
            // overlay: (sand + dunes * w) * pad, one rounding in the prototype
            std::int64_t o = 1500 * proto::fbm_q16(x, z, 81000, 2, Q / 2, seed(1, 0), false) / Q;
            const std::int64_t wd = proto::field_weight(F[s] == 1, d_in[s], d_out[s], half, -1);
            bool ns = false;
            if (wd > 0) {
                const std::int64_t dune = proto::dunes_mm(pr, x, z, dp.spacing_mm, dp.height_mm, dp.wind, seed(4, 0)) +
                    proto::dunes_mm(pr, x, z, dp.spacing_mm * dp.sec_scale_q16 / Q, dp.height_mm * dp.sec_height_q16 / Q, dp.wind + 2, seed(4, 1));
                o += dune * wd / Q;
                ns = wd > Q / 4 && dune > 500;
            }
            const std::int64_t want = o * proto::pad_q16(x, z, E) / Q;
            require(std::abs(f.overlay_mm[s] - want) <= 1);
            over_diff += f.overlay_mm[s] != want;
            require((f.no_stamp[s] != 0) == ns);
            stamped += ns;
        }
    std::printf("fields: levels, cliff shares and no_stamp identical to the prototype on 721 x 721; overlay within 1 mm (%zu samples off by 1); %zu stepped, %zu no-stamp; tilings identical\n",
        over_diff, stepped, stamped);
}

void generate_then_client() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = desert(lib);
    req.seed = 3;
    req.layout.stamp_count = 2;
    req.min_stamp_count = 1;
    terrain::GenerateResult res;
    std::string error;
    if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    require(res.outcome != terrain::GenerateOutcome::kFailed);
    terrain::StoredRecipe got;
    require(terrain::parse_recipe(terrain::write_recipe({res.recipe, terrain::terrain_library_hash(lib), res.hash}), &got, &error));
    terrain::HeightGrid client;
    require(terrain::compose(got.recipe, lib, &client, &error));   // builtin modules, own fields
    require(terrain::height_grid_hash(client) == res.hash);
    dtFreeNavMesh(res.navmesh);
    std::printf("generate: 216 m desert accepted (%zu stamps, %zu attempts); client compose with the builtin modules hashes the same (%016llx)\n",
        res.recipe.placements.size(), res.attempts.size(), static_cast<unsigned long long>(res.hash));
}

}  // namespace

int main() {
    formulas_match_prototype();
    payloads();
    fields_match_prototype_and_tiling();
    generate_then_client();
    std::printf("terrain_sand_modules_test passed\n");
    return 0;
}
