#include "game_server/src/terrain/terrain_biome_roll.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "game_server/src/terrain/terrain_biome_modules.h"
#include "game_server/src/terrain/terrain_zoning.h"

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t Q = kQ16;
constexpr std::int64_t kDir16[16][2] = {{65536, 0}, {60547, 25080}, {46341, 46341}, {25080, 60547}, {0, 65536},
    {-25080, 60547}, {-46341, 46341}, {-60547, 25080}, {-65536, 0}, {-60547, -25080}, {-46341, -46341},
    {-25080, -60547}, {0, -65536}, {25080, -60547}, {46341, -46341}, {60547, -25080}};

std::int64_t q16(ProgramRng& r, double lo, double hi) {
    return r.range(static_cast<std::int64_t>(std::llround(lo * Q)), static_cast<std::int64_t>(std::llround(hi * Q)));
}
std::int64_t tan_q16(double deg) { return static_cast<std::int64_t>(std::llround(std::tan(deg * 3.14159265358979323846 / 180.0) * Q)); }
std::int64_t isqrt(std::int64_t v) { return static_cast<std::int64_t>(isqrt64(static_cast<std::uint64_t>(std::max<std::int64_t>(0, v)))); }
const char* feature_name(int f) { return f == kFeaturePlain ? "plain" : f == kFeatureDunes ? "dunes" : f == kFeatureRock ? "rock" : "ridge"; }

}  // namespace

bool roll_ground_program(std::uint16_t biome, std::int32_t ground_seed, TerrainRecipe* recipe, RollReport* report,
    std::string* error, const ModuleRegistry& registry) {
    *report = RollReport{};
    if (biome != kBiomeDesert && biome != kBiomeHighland) {
        *error = "unknown biome " + std::to_string(biome);
        return false;
    }
    if (recipe->cells_x != recipe->cells_z || recipe->cells_x <= 0) {
        *error = "biome maps are square";
        return false;
    }
    const bool desert = biome == kBiomeDesert;
    const std::int64_t E = static_cast<std::int64_t>(recipe->cells_x) * kCellMm, half = E / 2;
    const std::int32_t nx = recipe->cells_x + 1, nz = recipe->cells_z + 1;
    ProgramRng rng(program_rng_seed(ground_seed, 0, 0xB011u));
    GroundProgram p;
    p.biome = biome;
    p.ground_seed = ground_seed;
    p.base_level = desert ? 3 : 12;

    // Feature set by map size (§10.5): all three only from 1440 m, two from
    // 280 m (outcrops need 14 m: 5% of the edge), one below.
    const std::uint8_t other = desert ? kFeatureDunes : kFeatureRidge;
    struct Set { std::vector<std::uint8_t> f; int w; };
    std::vector<Set> sets;
    if (E >= 1440000) sets = {{{kFeaturePlain, other}, 3}, {{kFeaturePlain, kFeatureRock}, 2}, {{other, kFeatureRock}, 2}, {{kFeaturePlain, other, kFeatureRock}, 3}};
    else if (E * 5 / 100 >= 14000) sets = {{{kFeaturePlain, other}, 3}, {{kFeaturePlain, kFeatureRock}, 2}, {{other, kFeatureRock}, 2}};
    else sets = {{{kFeaturePlain}, 1}, {{other}, 1}};
    int total = 0;
    for (const Set& s : sets) total += s.w;
    int pick = static_cast<int>(rng.range(0, total - 1));
    std::vector<std::uint8_t> features;
    for (const Set& s : sets) {
        if (pick < s.w) { features = s.f; break; }
        pick -= s.w;
    }
    auto has = [&](std::uint8_t f) { return std::find(features.begin(), features.end(), f) != features.end(); };
    // Even shares (§10.4): an equal split +-10%, never under 20%.
    std::vector<std::int64_t> share;
    std::int64_t sum = 0;
    for (std::size_t k = 0; k < features.size(); ++k) {
        share.push_back(std::max<std::int64_t>(Q / 5, Q / static_cast<std::int64_t>(features.size()) + rng.range(-Q / 10, Q / 10)));
        sum += share.back();
    }
    for (auto& v : share) v = std::max<std::int64_t>(v * Q / sum, Q / 5);
    const std::int64_t region = E * rng.range(15, 35) / 100;
    p.blend_mm = static_cast<std::int32_t>(std::min<std::int64_t>(rng.range(20, 80) * 1000, region * 6 / 10));

    // Zoning (§3.2): zone 0 (the spawn feature: plain when rolled) is line 0's
    // negative side; each line slides until its zones hold the shares; every
    // zone keeps 5%. Nothing ties zone 0 to the map's centre any more (E4): a
    // level's arrival is chosen on the finished map (game_server
    // level_arrival.h), so no zone has to give up its share to a spawn margin.
    const std::uint8_t spawn = has(kFeaturePlain) ? kFeaturePlain : features[0];
    std::int64_t spawn_share = 0;
    std::vector<std::uint8_t> others;
    std::vector<std::int64_t> other_share;
    for (std::size_t k = 0; k < features.size(); ++k) {
        if (features[k] == spawn) { spawn_share = share[k]; continue; }
        others.push_back(features[k]);
        other_share.push_back(share[k]);
    }
    const int zones = static_cast<int>(features.size());
    if (zones == 3 && rng.range(0, 1)) { std::swap(others[0], others[1]); std::swap(other_share[0], other_share[1]); }
    p.feature_count = static_cast<std::uint8_t>(zones);
    p.spawn_feature = spawn;
    p.feature_ids[0] = spawn;
    p.share_q16[0] = static_cast<std::uint16_t>(std::min<std::int64_t>(spawn_share, 65535));
    for (std::size_t k = 0; k < others.size(); ++k) {
        p.feature_ids[k + 1] = others[k];
        p.share_q16[k + 1] = static_cast<std::uint16_t>(std::min<std::int64_t>(other_share[k], 65535));
    }
    if (zones > 1) {
        const std::int32_t seeds[2] = {zoning_line_seed(ground_seed, 0), zoning_line_seed(ground_seed, 1)};
        auto make = [&](int d) {
            return ZoningLine{static_cast<std::int32_t>(kDir16[d & 15][0]), static_cast<std::int32_t>(kDir16[d & 15][1]), 0,
                static_cast<std::int32_t>(rng.range(-Q * 4 / 10, Q * 4 / 10)), static_cast<std::int32_t>(E * rng.range(3, 8) / 100),
                static_cast<std::int32_t>(E * rng.range(25, 50) / 100)};
        };
        auto frac = [&](auto in) {
            std::int64_t c = 0;
            for (int j = 0; j < 64; ++j)
                for (int i = 0; i < 64; ++i) c += in((2 * i + 1) * E / 128 - half, (2 * j + 1) * E / 128 - half) ? 1 : 0;
            return c * Q / (64 * 64);
        };
        auto slide = [&](ZoningLine* l, std::int64_t lo, std::int64_t hi, std::int64_t target, auto in) {
            for (int it = 0; it < 24 && lo < hi; ++it) {
                l->off_mm = static_cast<std::int32_t>((lo + hi) / 2);
                if (frac(in) < target) lo = l->off_mm + 1; else hi = l->off_mm;
            }
            l->off_mm = static_cast<std::int32_t>(std::max<std::int64_t>(lo, l->off_mm));
        };
        ZoningLine A{}, B{};
        auto sa = [&](std::int64_t dx, std::int64_t dz) { return zoning_line_side(A, seeds[0], dx, dz, half); };
        auto sb = [&](std::int64_t dx, std::int64_t dz) { return zoning_line_side(B, seeds[1], dx, dz, half); };
        for (int attempt = 0; attempt < 32; ++attempt) {
            const int da = static_cast<int>(rng.range(0, 15));
            A = make(da);
            B = make(da + static_cast<int>(rng.range(0, 1) ? rng.range(3, 5) : rng.range(11, 13)));
            slide(&A, -E, E, spawn_share, [&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) < 0; });
            if (zones == 3) slide(&B, -E, E, other_share[0], [&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) >= 0 && sb(dx, dz) < 0; });
            const std::int64_t z0 = frac([&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) < 0; });
            bool ok = z0 >= Q / 20 && Q - z0 >= Q / 20;
            if (zones == 3) {
                const std::int64_t z1 = frac([&](std::int64_t dx, std::int64_t dz) { return sa(dx, dz) >= 0 && sb(dx, dz) < 0; });
                ok = ok && z1 >= Q / 20 && Q - z0 - z1 >= Q / 20;
            }
            if (ok) break;
        }
        p.lines.push_back(A);
        if (zones == 3) p.lines.push_back(B);
    }

    // Module parameters (§4, §10).
    SandParams sand{static_cast<std::int32_t>(desert ? rng.range(300, 2000) : rng.range(1000, 3000) / 3),
        static_cast<std::int32_t>(rng.range(60, 200) * 1000)};
    p.modules.push_back({kModuleSand, 1, encode(sand)});
    if (has(kFeatureRidge)) {
        RidgeParams rp{static_cast<std::int32_t>(E * rng.range(20, 35) / 100), static_cast<std::uint8_t>(rng.range(10, 16)), 0,
            static_cast<std::uint16_t>(Q * 35 / 100), 3000};
        if (p.base_level + rp.levels >= recipe->terrace.levels) {
            *error = "the terrace has too few levels for the highland's ridges (" + std::to_string(recipe->terrace.levels) + ")";
            return false;
        }
        p.modules.push_back({kModuleRidge, 1, encode(rp)});
    }
    if (has(kFeaturePlain)) {
        PlainStepParams ps{static_cast<std::uint8_t>(rng.range(1, 3)), static_cast<std::int32_t>(rng.range(80, 200) * 1000),
            static_cast<std::uint16_t>(q16(rng, 0.3, 0.6))};
        if (!desert) {   // a flat, broad plain against the ridges
            ps.steps = std::min<std::uint8_t>(ps.steps, 1);
            ps.wavelength_mm *= 2;
        }
        p.modules.push_back({kModulePlainSteps, 1, encode(ps)});
    }
    if (has(kFeatureDunes)) {
        DuneParams d;
        d.spacing_mm = static_cast<std::int32_t>(std::min<std::int64_t>(rng.range(50, 200) * 1000, E / 5));
        std::int64_t height = std::min<std::int64_t>(rng.range(3000, 25000), E * 3 / 100);
        d.var_q16 = static_cast<std::uint16_t>(q16(rng, 0.2, 0.6));
        d.sharp_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(q16(rng, 0.5, 1.0), Q - 1));   // cusp crests
        d.stoss_tan_q16 = static_cast<std::uint16_t>(tan_q16(static_cast<double>(rng.range(8, 15))));
        d.lee_tan_q16 = static_cast<std::uint16_t>(tan_q16(static_cast<double>(rng.range(20, 33))));
        d.wind = static_cast<std::uint8_t>(rng.range(0, 15));
        d.cont_q16 = static_cast<std::uint16_t>(std::min<std::int64_t>(q16(rng, 0.0, 1.0), Q - 1));
        d.warp_mm = static_cast<std::int32_t>(d.spacing_mm * rng.range(10, 50) / 100);
        d.sec_scale_q16 = static_cast<std::uint16_t>(q16(rng, 0.2, 0.4));
        d.sec_height_q16 = static_cast<std::uint16_t>(q16(rng, 0.0, 0.3));
        const std::int64_t flat = q16(rng, 0.2, 0.4);
        // The profile (flat + both flanks) must fit one spacing at full height.
        const std::int64_t run_q16 = Q * Q / d.stoss_tan_q16 + Q * Q / d.lee_tan_q16;
        height = std::min(height, d.spacing_mm * (Q - flat) / (run_q16 * (Q + d.sharp_q16) / Q));
        d.height_mm = static_cast<std::int32_t>(height);
        p.modules.push_back({kModuleDunes, 1, encode(d)});
    }
    RockParams rock{};
    std::int64_t r_min = 0, r_max = 0, h_min = 0, h_max = 0, elong_max = 0;
    if (has(kFeatureRock)) {
        rock.passage_mm = static_cast<std::int32_t>(rng.range(8, 20) * 1000);
        rock.strata = static_cast<std::uint8_t>(rng.range(2, 5));
        rock.top_q16 = static_cast<std::uint16_t>(q16(rng, 0.5, 0.9));
        r_max = std::min<std::int64_t>(60000, E * 8 / 100);
        r_min = std::min<std::int64_t>(15000, r_max);
        h_max = std::min<std::int64_t>(30000, E * 5 / 100);
        h_min = std::min<std::int64_t>(14000, h_max);
        elong_max = q16(rng, 0.0, 0.8);
        p.modules.push_back({kModuleRock, 1, encode(rock)});
    }
    std::sort(p.modules.begin(), p.modules.end(), [](const ProgramBlock& a, const ProgramBlock& b) { return a.id < b.id; });
    p.program_hash = registry.hash();
    recipe->program = p;

    // Structures need the ground the modules built: region, and the levels
    // at a canyon's mouths (ridges and plain steps may stand above the base).
    BiomeFields f;
    if (!build_biome_fields(*recipe, registry, &f, error)) return false;
    const std::size_t n = static_cast<std::size_t>(nx) * static_cast<std::size_t>(nz);
    std::vector<std::uint8_t> canyon_mask(n, 0);
    if (!desert && E >= 280000) {   // canyons; none on the smallest maps (C5)
        const int count = E >= 1440000 ? 2 : 1;
        report->canyons_asked = count;
        const std::int64_t len = std::min<std::int64_t>(600000, E * rng.range(30, 50) / 100);
        const std::int64_t width = rng.range(3500, 5000);
        const int depth = static_cast<int>(rng.range(5, 8));
        const std::int64_t bend = rng.range(-Q * 2 / 10, Q * 2 / 10);
        const std::int64_t hl = len / 2, step = 3700, hw0 = width / 2;
        const int floor_level = std::max(0, p.base_level - depth);
        const std::int64_t reach_v = hw0 * 110 / 100 + 3000 + std::abs(bend) * hl / Q;
        std::vector<Canyon> placed;
        for (int ci = 0; ci < count; ++ci) {
            Canyon c;
            c.length_mm = static_cast<std::int32_t>(len);
            c.width_mm = static_cast<std::int32_t>(width);
            c.bend_q16 = static_cast<std::int32_t>(bend);
            c.depth_levels = static_cast<std::uint8_t>(depth);
            auto to_map = [&](std::int64_t u, std::int64_t v, std::int64_t* x, std::int64_t* z) {
                *x = c.cx_mm + (u * c.cos_q16 - v * c.sin_q16) / Q;
                *z = c.cz_mm + (u * c.sin_q16 + v * c.cos_q16) / Q;
            };
            bool ok = false;
            double ang = 0;
            // The angle is kept over 128 sites so orientations stay uniform.
            for (int attempt = 0; attempt < 8 * 128 && !ok; ++attempt) {
                if (attempt % 128 == 0) ang = static_cast<double>(rng.range(0, 35999)) / 36000.0 * 6.283185307179586;
                c.cx_mm = static_cast<std::int32_t>(rng.range(0, E));
                c.cz_mm = static_cast<std::int32_t>(rng.range(0, E));
                c.cos_q16 = static_cast<std::int32_t>(std::llround(std::cos(ang) * Q));
                c.sin_q16 = static_cast<std::int32_t>(std::llround(std::sin(ang) * Q));
                ok = true;
                for (int e = 0; e < 2 && ok; ++e) {   // the highest ground across each mouth sets its ramp
                    const std::int64_t sign = e ? 1 : -1, probe = hl + depth * step + 6000;
                    int t = floor_level + 1;
                    for (std::int64_t v = -hw0; v <= hw0; v += 3000) {
                        std::int64_t x = 0, z = 0;
                        to_map(sign * probe, v + bend * (probe * probe / hl) / Q, &x, &z);
                        if (x < 0 || z < 0 || x > E || z > E) { ok = false; break; }
                        t = std::max<int>(t, f.level[static_cast<std::size_t>(z / kCellMm) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(x / kCellMm)]);
                    }
                    c.top_levels[e] = static_cast<std::uint8_t>(t);
                    c.ramp_mm[e] = static_cast<std::int32_t>((t - floor_level) * step);
                }
                for (int k = 0; k < 4 && ok; ++k) {   // 20 m inside the map
                    const std::int64_t u = (k & 1) ? hl + c.ramp_mm[1] + 6000 : -(hl + c.ramp_mm[0] + 6000), v = (k & 2) ? reach_v : -reach_v;
                    std::int64_t x = 0, z = 0;
                    to_map(u, v, &x, &z);
                    ok = x > 20000 && z > 20000 && x < E - 20000 && z < E - 20000;
                }
                const std::int64_t reach_u = hl + std::max(c.ramp_mm[0], c.ramp_mm[1]) + 6000;
                const std::int64_t dx = E / 2 - c.cx_mm, dz = E / 2 - c.cz_mm;
                const std::int64_t u0 = (dx * c.cos_q16 + dz * c.sin_q16) / Q, v0 = (-dx * c.sin_q16 + dz * c.cos_q16) / Q;
                // 50 m off the map centre, where a level's arrival is looked for first.
                ok = ok && (std::abs(u0) > reach_u + 50000 || std::abs(v0) > reach_v + 50000);
                for (const Canyon& o : placed)
                    ok = ok && isqrt((static_cast<std::int64_t>(o.cx_mm) - c.cx_mm) * (static_cast<std::int64_t>(o.cx_mm) - c.cx_mm) +
                                         (static_cast<std::int64_t>(o.cz_mm) - c.cz_mm) * (static_cast<std::int64_t>(o.cz_mm) - c.cz_mm)) > 2 * reach_u;
            }
            if (!ok) continue;
            placed.push_back(c);
            recipe->program.structures.push_back({kModuleCanyon, 1, encode(c)});
            // Where outcrops must not go: the slot, its ramps and aprons, grown.
            for (std::int32_t j = 0; j < nz; ++j)
                for (std::int32_t i = 0; i < nx; ++i) {
                    const std::int64_t dx = static_cast<std::int64_t>(i) * kCellMm - c.cx_mm, dz = static_cast<std::int64_t>(j) * kCellMm - c.cz_mm;
                    const std::int64_t u = (dx * c.cos_q16 + dz * c.sin_q16) / Q;
                    if (std::abs(u) - hl > c.ramp_mm[u >= 0 ? 1 : 0] + 6000) continue;
                    const std::int64_t v = (-dx * c.sin_q16 + dz * c.cos_q16) / Q - bend * (u * u / std::max<std::int64_t>(1, hl)) / Q;
                    if (std::abs(v) < hw0 * 110 / 100 + 3000) canyon_mask[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = 1;
                }
        }
        report->canyons = static_cast<std::int32_t>(placed.size());
    }
    if (has(kFeatureRock)) {
        // Outcrops: a jittered grid, each sized to keep passage / 2 off its
        // zone's border, the map edge and the canyons, and a full passage off
        // every outcrop already placed (15% wobble allowed for); one in five
        // skipped; a bare rock zone gets one at its deepest point.
        int zr = 0;
        for (int z = 0; z < zones; ++z)
            if (recipe->program.feature_ids[z] == kFeatureRock) zr = z;
        const std::int64_t span = 2 * r_max + rock.passage_mm;
        const ZoneDistance room = source_distance(nx, nz, SampleBox{0, 0, nx, nz}, static_cast<std::int32_t>(span), [&](std::int32_t i, std::int32_t j) {
            const std::size_t s = static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i);
            if (f.zone[s] != zr || canyon_mask[s]) return true;
            const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
            return std::min({x, z, E - x, E - z}) < 1500;
        });
        struct Placed { std::int64_t x, z, major; };
        std::vector<Placed> done;
        auto try_place = [&](std::int64_t cx, std::int64_t cz, bool skip) {
            std::int64_t rad = rng.range(r_min, r_max);
            const std::int64_t elong = rng.range(0, elong_max);
            const auto& d = kDir16[rng.range(0, 15)];
            const int hl = static_cast<int>(rng.range(h_min, h_max) / 1200);
            if (skip || cx < 0 || cz < 0 || cx > E || cz > E) return;
            const std::int32_t ci = static_cast<std::int32_t>(cx / kCellMm), cj = static_cast<std::int32_t>(cz / kCellMm);
            if (f.zone[static_cast<std::size_t>(cj) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(ci)] != zr) return;
            std::int64_t major = rad * (Q + 4 * elong) / Q;
            std::int64_t space = (room.at(ci, cj) - rock.passage_mm / 2) * 100 / 115;
            for (const Placed& o : done)
                space = std::min(space, (isqrt((o.x - cx) * (o.x - cx) + (o.z - cz) * (o.z - cz)) - o.major * 115 / 100 - rock.passage_mm) * 100 / 115);
            if (space < r_min / 2) return;
            if (major > space) { rad = rad * space / major; major = space; }
            done.push_back({cx, cz, major});
            Outcrop o{static_cast<std::int32_t>(cx), static_cast<std::int32_t>(cz), static_cast<std::int32_t>(d[0]), static_cast<std::int32_t>(d[1]),
                static_cast<std::int32_t>(rad), static_cast<std::int32_t>(major), static_cast<std::uint8_t>(hl)};
            recipe->program.structures.push_back({kModuleRock, 1, encode(o)});
        };
        for (std::int64_t gz = span / 2; gz < E; gz += span)
            for (std::int64_t gx = span / 2; gx < E; gx += span) {
                const std::int64_t cx = gx + rng.range(-span / 4, span / 4), cz = gz + rng.range(-span / 4, span / 4);
                try_place(cx, cz, rng.range(0, 4) == 0);
            }
        if (done.empty()) {
            std::int32_t bi = -1, bj = -1, best = -1;
            for (std::int32_t j = 0; j < nz; ++j)
                for (std::int32_t i = 0; i < nx; ++i)
                    if (f.zone[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] == zr && room.at(i, j) > best) {
                        best = room.at(i, j); bi = i; bj = j;
                    }
            if (bi >= 0) try_place(static_cast<std::int64_t>(bi) * kCellMm, static_cast<std::int64_t>(bj) * kCellMm, false);
        }
        report->outcrops = static_cast<std::int32_t>(done.size());
    }
    char line[256];
    std::string fs;
    for (int z = 0; z < zones; ++z)
        fs += std::string(feature_name(recipe->program.feature_ids[z])) + " " + std::to_string(recipe->program.share_q16[z] * 100 / Q) + "% ";
    std::snprintf(line, sizeof(line), "%s %.0f m: %sblend %d m, %d canyon(s) of %d, %d outcrop(s)", desert ? "desert" : "highland", E / 1000.0,
        fs.c_str(), p.blend_mm / 1000, report->canyons, report->canyons_asked, report->outcrops);
    report->summary = line;
    return true;
}

std::int32_t biome_ground_seed(std::int32_t first, std::int32_t g) {
    if (g == 0) return first;
    return static_cast<std::int32_t>(program_rng_seed(first, 0, 0x67000u + static_cast<std::uint32_t>(g)) & 0x7fffffffu);
}

GroundSource biome_ground_source(std::uint16_t biome, std::int32_t first, const ModuleRegistry& registry) {
    return [biome, first, &registry](std::int32_t g, TerrainRecipe* base, TerrainLibrary*, std::string* error) {
        RollReport report;
        return roll_ground_program(biome, biome_ground_seed(first, g), base, &report, error, registry);
    };
}

}  // namespace network_example::game_server::terrain
