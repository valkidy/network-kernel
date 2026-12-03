#include "game_server/src/terrain/terrain_zoning.h"

#include <algorithm>
#include <atomic>
#include <thread>

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t Q = kQ16;

template <class Fn>
void parallel_rows(std::int32_t n, std::int32_t threads, Fn fn) {
    std::int32_t t = threads > 0 ? threads : static_cast<std::int32_t>(std::min(16u, std::max(1u, std::thread::hardware_concurrency())));
    t = std::max(1, std::min(t, n));
    if (t == 1) {
        for (std::int32_t k = 0; k < n; ++k) fn(k);
        return;
    }
    std::atomic<std::int32_t> next{0};
    auto work = [&]() {
        for (std::int32_t k = next++; k < n; k = next++) fn(k);
    };
    std::vector<std::thread> pool;
    for (std::int32_t k = 1; k < t; ++k) pool.emplace_back(work);
    work();
    for (std::thread& th : pool) th.join();
}

// The prototype's smoothstep (random_ground_measure, claude/desert-p0), kept
// so weights match it sample for sample.
std::int64_t smooth_q16(std::int64_t t) {
    t = std::clamp<std::int64_t>(t, 0, Q);
    return t * t / Q * (3 * Q - 2 * t) / Q;
}

std::int64_t fbm_q16(std::int64_t x, std::int64_t z, std::int64_t wl, int octaves, std::int32_t seed) {
    std::int64_t sum = 0, total = 0, w = Q;
    for (int o = 0; o < octaves; ++o) {
        sum += w * gradient_noise_q16(x, z, wl >> o, seed + 31 * o) / Q;
        total += w;
        w = w / 2;
    }
    return sum * Q / total;
}

std::int64_t line_side(const ZoningLine& l, std::int32_t seed, std::int64_t dx, std::int64_t dz, std::int64_t half) {
    const std::int64_t u = (dx * l.cos_q16 + dz * l.sin_q16) / Q, v = (-dx * l.sin_q16 + dz * l.cos_q16) / Q;
    return v - (l.off_mm + l.bend_q16 * (u * u / half) / Q + l.meander_mm * gradient_noise_q16(u, 0, l.meander_wl_mm, seed) / Q);
}

std::int32_t salted(std::int32_t ground_seed, std::uint32_t salt) {
    return static_cast<std::int32_t>(program_rng_seed(ground_seed, 0, salt) & 0x7fffffffu);
}

// Q16 unit vectors, the first half of the prototype's kDir16: an ellipse
// pointing one way is the same as pointing the other.
constexpr std::int64_t kDir8[8][2] = {{65536, 0}, {60547, 25080}, {46341, 46341}, {25080, 60547}, {0, 65536},
    {-25080, 60547}, {-46341, 46341}, {-60547, 25080}};

std::int64_t isqrt(std::int64_t v) {
    if (v <= 0) return 0;
    std::int64_t r = static_cast<std::int64_t>(__builtin_sqrt(static_cast<double>(v)));
    while (r * r > v) --r;
    while ((r + 1) * (r + 1) <= v) ++r;
    return r;
}

void zone_enclosed(const GroundProgram& p, std::int32_t nx, std::int32_t nz, std::uint8_t* region, std::int32_t threads) {
    const std::int64_t hx = static_cast<std::int64_t>(nx - 1) * kCellMm / 2, hz = static_cast<std::int64_t>(nz - 1) * kCellMm / 2;
    const std::int64_t half = std::max<std::int64_t>(1, std::max(hx, hz));
    const std::int32_t seed = zoning_enclosed_seed(p.ground_seed);
    const bool split = p.feature_count == 3 && !p.lines.empty();
    const std::int32_t line_seed = zoning_line_seed(p.ground_seed, 0);
    parallel_rows(nz, threads, [&](std::int32_t j) {
        for (std::int32_t i = 0; i < nx; ++i) {
            const std::int64_t dx = static_cast<std::int64_t>(i) * kCellMm - hx, dz = static_cast<std::int64_t>(j) * kCellMm - hz;
            std::uint8_t z = 0;
            if (enclosed_value_q16(p.enclosed, seed, dx, dz) >= 0)
                z = split && line_side(p.lines[0], line_seed, dx, dz, half) >= 0 ? 2 : 1;
            region[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = z;
        }
    });
}

bool zone_voronoi(const GroundProgram& p, std::int32_t nx, std::int32_t nz, std::uint8_t* region, std::string* error,
    std::int32_t threads) {
    const std::int64_t ex = static_cast<std::int64_t>(nx - 1) * kCellMm, ez = static_cast<std::int64_t>(nz - 1) * kCellMm;
    const std::int64_t R = p.voronoi.region_mm;
    if (R < 12000) {
        *error = "terrain Voronoi zoning region is under 12 m";
        return false;
    }
    ProgramRng rng(program_rng_seed(p.ground_seed, 0, 1));
    const int gx = static_cast<int>((ex + R - 1) / R), gz = static_cast<int>((ez + R - 1) / R);
    struct Site { std::int64_t x, z; std::uint8_t zone; };
    std::vector<Site> sites;
    for (int b = 0; b < gz; ++b)
        for (int a = 0; a < gx; ++a)
            sites.push_back({a * R + R / 2 + rng.range(-R * 35 / 100, R * 35 / 100), b * R + R / 2 + rng.range(-R * 35 / 100, R * 35 / 100), 0});
    const int m = static_cast<int>(sites.size());
    const int zones = p.feature_count;
    // Shares by largest remainder, dealt in a shuffled order.
    std::vector<int> count(static_cast<std::size_t>(zones));
    std::vector<std::pair<std::int64_t, int>> rem;
    int dealt = 0;
    for (int k = 0; k < zones; ++k) {
        count[static_cast<std::size_t>(k)] = static_cast<int>(p.share_q16[k] * m / Q);
        dealt += count[static_cast<std::size_t>(k)];
        rem.push_back({p.share_q16[k] * m % Q, k});
    }
    std::sort(rem.rbegin(), rem.rend());
    for (int k = 0; dealt < m; ++k, ++dealt) ++count[static_cast<std::size_t>(rem[static_cast<std::size_t>(k) % rem.size()].second)];
    std::vector<int> order(static_cast<std::size_t>(m));
    for (int k = 0; k < m; ++k) order[static_cast<std::size_t>(k)] = k;
    for (int k = m - 1; k > 0; --k) std::swap(order[static_cast<std::size_t>(k)], order[static_cast<std::size_t>(rng.range(0, k))]);
    int at = 0;
    for (int z = 0; z < zones; ++z)
        for (int c = 0; c < count[static_cast<std::size_t>(z)]; ++c) sites[static_cast<std::size_t>(order[static_cast<std::size_t>(at++)])].zone = static_cast<std::uint8_t>(z);
    // The spawn feature's zone holds the site nearest the centre.
    int spawn_zone = 0;
    for (int z = 0; z < zones; ++z)
        if (p.feature_ids[z] == p.spawn_feature) spawn_zone = z;
    int centre = 0;
    std::int64_t best = INT64_MAX;
    for (int k = 0; k < m; ++k) {
        const std::int64_t dx = sites[static_cast<std::size_t>(k)].x - ex / 2, dz = sites[static_cast<std::size_t>(k)].z - ez / 2;
        if (dx * dx + dz * dz < best) { best = dx * dx + dz * dz; centre = k; }
    }
    if (sites[static_cast<std::size_t>(centre)].zone != spawn_zone)
        for (Site& s : sites)
            if (s.zone == spawn_zone) { std::swap(s.zone, sites[static_cast<std::size_t>(centre)].zone); break; }
    const std::int32_t wseed_x = salted(p.ground_seed, 2), wseed_z = salted(p.ground_seed, 3);
    parallel_rows(nz, threads, [&](std::int32_t j) {
        for (std::int32_t i = 0; i < nx; ++i) {
            const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
            const std::int64_t wx = x + p.voronoi.warp_mm * fbm_q16(x, z, R, 3, wseed_x) / Q;
            const std::int64_t wz = z + p.voronoi.warp_mm * fbm_q16(x, z, R, 3, wseed_z) / Q;
            const int ca = static_cast<int>(std::clamp<std::int64_t>(wx / R, 0, gx - 1)), cb = static_cast<int>(std::clamp<std::int64_t>(wz / R, 0, gz - 1));
            std::int64_t d1 = INT64_MAX;
            std::uint8_t z1 = 0;
            for (int b = std::max(0, cb - 2); b <= std::min(gz - 1, cb + 2); ++b)
                for (int a = std::max(0, ca - 2); a <= std::min(gx - 1, ca + 2); ++a) {
                    const Site& s = sites[static_cast<std::size_t>(b * gx + a)];
                    const std::int64_t dd = (s.x - wx) * (s.x - wx) + (s.z - wz) * (s.z - wz);
                    if (dd < d1) { d1 = dd; z1 = s.zone; }
                }
            region[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = z1;
        }
    });
    return true;
}

}  // namespace

std::int64_t zoning_line_side(const ZoningLine& line, std::int32_t seed, std::int64_t dx, std::int64_t dz, std::int64_t half) {
    return line_side(line, seed, dx, dz, half);
}

std::int32_t zoning_line_seed(std::int32_t ground_seed, std::size_t k) {
    return salted(ground_seed, 301u + static_cast<std::uint32_t>(k));
}

std::int32_t zoning_enclosed_seed(std::int32_t ground_seed) { return salted(ground_seed, 401u); }

std::int64_t enclosed_value_q16(const EnclosedZoning& e, std::int32_t seed, std::int64_t dx, std::int64_t dz) {
    const std::int64_t rx = dx - e.centre_x_mm, rz = dz - e.centre_z_mm;
    const std::int64_t u = (rx * e.cos_q16 + rz * e.sin_q16) / Q, v = (-rx * e.sin_q16 + rz * e.cos_q16) / Q;
    const std::int64_t a = std::max<std::int32_t>(1, e.semi_u_mm), b = std::max<std::int32_t>(1, e.semi_v_mm);
    // u, v under 2^31 mm; (u * Q / a) stays well inside 64 bits, squared too
    // for any u / a under 2^15.
    const std::int64_t uq = std::clamp<std::int64_t>(u * Q / a, -(Q << 12), Q << 12);
    const std::int64_t vq = std::clamp<std::int64_t>(v * Q / b, -(Q << 12), Q << 12);
    std::int64_t f = uq * uq / Q + vq * vq / Q - Q;
    if (e.meander_q16 != 0 && e.meander_wl_mm > 0) {
        f += static_cast<std::int64_t>(e.meander_q16) * gradient_noise_q16(dx, dz, e.meander_wl_mm, seed) / Q;
        f += static_cast<std::int64_t>(e.meander_q16) * 3 / 5 *
            gradient_noise_q16(dx, dz, std::max<std::int64_t>(1, static_cast<std::int64_t>(e.meander_wl_mm) * 3 / 7), seed + 1) / Q;
    }
    return f;
}

bool roll_enclosed_zoning(ProgramRng& rng, std::int32_t ground_seed, std::int32_t nx, std::int32_t nz,
    const EnclosedRoll& roll, EnclosedZoning* out, std::int64_t* share_q16, std::string* error) {
    if (nx < 2 || nz < 2 || roll.share_q16 <= 0 || roll.share_q16 >= Q || roll.aspect_max_q16 < Q ||
        roll.meander_scale_lo_q16 > roll.meander_scale_hi_q16) {
        *error = "terrain enclosed zoning roll parameters out of range";
        return false;
    }
    const std::int64_t ex = static_cast<std::int64_t>(nx - 1) * kCellMm, ez = static_cast<std::int64_t>(nz - 1) * kCellMm;
    const std::int64_t edge = std::max(ex, ez);
    EnclosedZoning e;
    const std::int64_t jitter = edge * roll.centre_jitter_q16 / Q;
    e.centre_x_mm = static_cast<std::int32_t>(rng.range(-jitter, jitter));
    e.centre_z_mm = static_cast<std::int32_t>(rng.range(-jitter, jitter));
    const auto& d = kDir8[rng.range(0, 7)];
    e.cos_q16 = static_cast<std::int32_t>(d[0]);
    e.sin_q16 = static_cast<std::int32_t>(d[1]);
    const std::int64_t aspect = rng.range(Q, roll.aspect_max_q16);
    const std::int64_t root = isqrt(aspect * Q);    // sqrt(aspect) in Q16
    e.meander_q16 = static_cast<std::int32_t>(roll.meander_q16 * rng.range(roll.meander_scale_lo_q16, roll.meander_scale_hi_q16) / Q);
    e.meander_wl_mm = roll.meander_wl_mm;
    const std::int32_t seed = zoning_enclosed_seed(ground_seed);
    auto set_size = [&](std::int64_t s) {
        e.semi_u_mm = static_cast<std::int32_t>(std::max<std::int64_t>(1, s * root / Q));
        e.semi_v_mm = static_cast<std::int32_t>(std::max<std::int64_t>(1, s * Q / root));
    };
    auto frac = [&]() {
        std::int64_t c = 0;
        for (int j = 0; j < 64; ++j)
            for (int i = 0; i < 64; ++i)
                c += enclosed_value_q16(e, seed, (2 * i + 1) * ex / 128 - ex / 2, (2 * j + 1) * ez / 128 - ez / 2) < 0 ? 1 : 0;
        return c * Q / (64 * 64);
    };
    std::int64_t lo = edge / 64, hi = edge;
    for (int it = 0; it < 24 && lo < hi; ++it) {
        const std::int64_t mid = (lo + hi) / 2;
        set_size(mid);
        if (frac() < roll.share_q16) lo = mid + 1; else hi = mid;
    }
    set_size(lo);
    if (share_q16 != nullptr) *share_q16 = frac();
    *out = e;
    return true;
}

void zone_lines(std::int32_t nx, std::int32_t nz, std::span<const ZoningLine> lines, std::span<const std::int32_t> seeds,
    std::int32_t zones, std::uint8_t* region, std::int32_t threads) {
    const std::int64_t hx = static_cast<std::int64_t>(nx - 1) * kCellMm / 2, hz = static_cast<std::int64_t>(nz - 1) * kCellMm / 2;
    const std::int64_t half = std::max<std::int64_t>(1, std::max(hx, hz));
    parallel_rows(nz, threads, [&](std::int32_t j) {
        for (std::int32_t i = 0; i < nx; ++i) {
            const std::int64_t dx = static_cast<std::int64_t>(i) * kCellMm - hx, dz = static_cast<std::int64_t>(j) * kCellMm - hz;
            std::uint8_t z = 0;
            if (zones > 1 && line_side(lines[0], seeds[0], dx, dz, half) >= 0)
                z = zones < 3 || line_side(lines[1], seeds[1], dx, dz, half) < 0 ? 1 : 2;
            region[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = z;
        }
    });
}

bool build_region_map(const TerrainRecipe& recipe, std::vector<std::uint8_t>* region, std::string* error, std::int32_t threads) {
    const GroundProgram& p = recipe.program;
    if (!p.active() || !validate_program(p, error)) {
        if (!p.active()) *error = "terrain recipe has no ground program";
        return false;
    }
    const std::int32_t nx = recipe.cells_x + 1, nz = recipe.cells_z + 1;
    region->assign(static_cast<std::size_t>(nx) * static_cast<std::size_t>(nz), 0);
    if (p.feature_count == 1) return true;
    if (p.zoning == ZoningKind::kVoronoi) return zone_voronoi(p, nx, nz, region->data(), error, threads);
    if (p.zoning == ZoningKind::kEnclosed) {
        if (p.feature_count == 3 && p.lines.empty()) {
            *error = "terrain ground program has an enclosed zone and 3 zones but no line to split the outside";
            return false;
        }
        zone_enclosed(p, nx, nz, region->data(), threads);
        return true;
    }
    if (p.lines.size() + 1 < p.feature_count) {
        *error = "terrain ground program has " + std::to_string(p.feature_count) + " zones but " +
            std::to_string(p.lines.size()) + " zoning lines";
        return false;
    }
    std::vector<std::int32_t> seeds;
    for (std::size_t k = 0; k < p.lines.size(); ++k) seeds.push_back(zoning_line_seed(p.ground_seed, k));
    zone_lines(nx, nz, p.lines, seeds, p.feature_count, region->data(), threads);
    return true;
}

bool build_biome_fields(const TerrainRecipe& recipe, const ModuleRegistry& registry, BiomeFields* out, std::string* error,
    const BuildOptions& options) {
    std::vector<std::uint8_t> region;
    if (!build_region_map(recipe, &region, error, options.threads)) return false;
    if (!build_ground(recipe, registry, region, out, error, options)) return false;
    out->zone = std::move(region);
    return true;
}

std::int32_t zone_distance_halo(std::int32_t cap_mm) { return cap_mm / kCellMm + 2; }

std::vector<std::int32_t> zone_depth(std::span<const std::uint8_t> region, std::int32_t nx, std::int32_t nz,
    std::uint8_t zone, std::int32_t cap_mm) {
    const SampleBox all{0, 0, nx, nz};
    ZoneDistance d = source_distance(nx, nz, all, cap_mm, [&](std::int32_t i, std::int32_t j) {
        return i == 0 || j == 0 || i == nx - 1 || j == nz - 1 ||
            region[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] != zone;
    });
    return std::move(d.mm);
}

ZoneDistance source_distance(std::int32_t nx, std::int32_t nz, const SampleBox& core, std::int32_t cap_mm,
    const std::function<bool(std::int32_t i, std::int32_t j)>& source) {
    const std::int32_t halo = zone_distance_halo(cap_mm);
    const std::int32_t i0 = std::max(0, core.i0 - halo), j0 = std::max(0, core.j0 - halo);
    const std::int32_t i1 = std::min(nx, core.i1 + halo), j1 = std::min(nz, core.j1 + halo);
    const std::int32_t w = i1 - i0, h = j1 - j0;
    const std::int32_t cap = cap_mm / 100;   // 0.1 m units: an axis step is 3, a diagonal 4
    std::vector<std::int32_t> d(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    for (std::int32_t j = 0; j < h; ++j)
        for (std::int32_t i = 0; i < w; ++i)
            d[static_cast<std::size_t>(j) * static_cast<std::size_t>(w) + static_cast<std::size_t>(i)] = source(i0 + i, j0 + j) ? 0 : cap;
    auto relax = [&](std::int32_t i, std::int32_t j, std::int32_t di, std::int32_t dj, std::int32_t c) {
        const std::int32_t a = i + di, b = j + dj;
        if (a < 0 || b < 0 || a >= w || b >= h) return;
        std::int32_t& p = d[static_cast<std::size_t>(j) * static_cast<std::size_t>(w) + static_cast<std::size_t>(i)];
        p = std::min(p, d[static_cast<std::size_t>(b) * static_cast<std::size_t>(w) + static_cast<std::size_t>(a)] + c);
    };
    for (std::int32_t j = 0; j < h; ++j)
        for (std::int32_t i = 0; i < w; ++i) { relax(i, j, -1, 0, 3); relax(i, j, 0, -1, 3); relax(i, j, -1, -1, 4); relax(i, j, 1, -1, 4); }
    for (std::int32_t j = h - 1; j >= 0; --j)
        for (std::int32_t i = w - 1; i >= 0; --i) { relax(i, j, 1, 0, 3); relax(i, j, 0, 1, 3); relax(i, j, 1, 1, 4); relax(i, j, -1, 1, 4); }
    ZoneDistance out;
    out.core = core;
    out.mm.resize(static_cast<std::size_t>(core.i1 - core.i0) * static_cast<std::size_t>(core.j1 - core.j0));
    for (std::int32_t j = core.j0; j < core.j1; ++j)
        for (std::int32_t i = core.i0; i < core.i1; ++i)
            out.mm[static_cast<std::size_t>(j - core.j0) * static_cast<std::size_t>(core.i1 - core.i0) + static_cast<std::size_t>(i - core.i0)] =
                std::min(d[static_cast<std::size_t>(j - j0) * static_cast<std::size_t>(w) + static_cast<std::size_t>(i - i0)], cap) * 100;
    return out;
}

ZoneDistance zone_distance(std::span<const std::uint8_t> region, std::int32_t nx, std::int32_t nz, const SampleBox& core,
    std::uint8_t zone, bool to_outside, std::int32_t cap_mm) {
    return source_distance(nx, nz, core, cap_mm, [&](std::int32_t i, std::int32_t j) {
        const bool same = region[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] == zone;
        return to_outside ? !same : same;
    });
}

std::int64_t feature_weight_q16(bool inside, std::int64_t d_in, std::int64_t d_out, std::int64_t half, std::int64_t d_hard) {
    const std::int64_t h = std::max<std::int64_t>(1, half);
    std::int64_t w = inside ? Q / 2 + smooth_q16(std::min(d_in, h) * Q / h) / 2 : Q / 2 - smooth_q16(std::min(d_out, h) * Q / h) / 2;
    if (d_hard >= 0) w = w * smooth_q16(std::min(d_hard, h) * Q / h) / Q;
    return w;
}

}  // namespace network_example::game_server::terrain
