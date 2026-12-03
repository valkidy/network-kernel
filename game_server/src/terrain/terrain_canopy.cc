#include "game_server/src/terrain/terrain_canopy.h"

#include <algorithm>
#include <deque>

#include "game_server/src/terrain/terrain_zoning.h"

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t Q = kQ16;
constexpr std::int64_t C = kCanopyCellMm;

std::int64_t fdiv(std::int64_t a, std::int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
std::int64_t rdiv(std::int64_t a, std::int64_t b) { return fdiv(2 * a + b, 2 * b); }

std::int64_t isqrt(std::int64_t v) {
    if (v <= 0) return 0;
    std::int64_t r = static_cast<std::int64_t>(__builtin_sqrt(static_cast<double>(v)));
    while (r * r > v) --r;
    while ((r + 1) * (r + 1) <= v) ++r;
    return r;
}

using Grid = std::vector<std::int32_t>;

// Along rows (axis 0) or columns (axis 1), each cell the max over +-r cells (clamped).
Grid max_pass(const Grid& a, std::int32_t nx, std::int32_t nz, std::int32_t r, int axis) {
    Grid out(a.size());
    const std::int32_t n = axis == 0 ? nx : nz, m = axis == 0 ? nz : nx;
    auto idx = [&](std::int32_t line, std::int32_t k) {
        return axis == 0 ? static_cast<std::size_t>(line) * nx + k : static_cast<std::size_t>(k) * nx + line;
    };
    std::deque<std::int32_t> q;   // indices along the line, values decreasing
    for (std::int32_t line = 0; line < m; ++line) {
        q.clear();
        std::int32_t next = 0;   // next index to push
        for (std::int32_t k = 0; k < n; ++k) {
            for (; next <= std::min(n - 1, k + r); ++next) {
                while (!q.empty() && a[idx(line, q.back())] <= a[idx(line, next)]) q.pop_back();
                q.push_back(next);
            }
            while (q.front() < k - r) q.pop_front();
            out[idx(line, k)] = a[idx(line, q.front())];
        }
    }
    return out;
}

// One box blur of odd width w along an axis, edges clamped, rounded.
Grid box_pass(const Grid& a, std::int32_t nx, std::int32_t nz, std::int32_t w, int axis) {
    Grid out(a.size());
    const std::int32_t n = axis == 0 ? nx : nz, m = axis == 0 ? nz : nx, h = w / 2;
    auto get = [&](std::int32_t line, std::int32_t k) {
        k = std::clamp(k, 0, n - 1);
        return static_cast<std::int64_t>(a[axis == 0 ? static_cast<std::size_t>(line) * nx + k : static_cast<std::size_t>(k) * nx + line]);
    };
    for (std::int32_t line = 0; line < m; ++line) {
        std::int64_t sum = 0;
        for (std::int32_t d = -h; d <= h; ++d) sum += get(line, d);
        for (std::int32_t k = 0; k < n; ++k) {
            out[axis == 0 ? static_cast<std::size_t>(line) * nx + k : static_cast<std::size_t>(k) * nx + line] =
                static_cast<std::int32_t>(rdiv(sum, w));
            sum += get(line, k + h + 1) - get(line, k - h);
        }
    }
    return out;
}

// The prototype's env smoothing (spec §17.4): max over +-sigma, then a
// Gaussian of sigma -- here three box passes per axis (integer, so every
// server smooths alike).
Grid env_smooth(const Grid& f, std::int32_t nx, std::int32_t nz, std::int64_t sigma_mm) {
    const std::int32_t r = static_cast<std::int32_t>(rdiv(sigma_mm, C));
    Grid g = max_pass(max_pass(f, nx, nz, r, 0), nx, nz, r, 1);
    // Three boxes of width w have variance 3 (w^2 - 1) / 12 = sigma^2.
    std::int32_t w = static_cast<std::int32_t>(isqrt(4 * sigma_mm * sigma_mm / (C * C) + 1));
    if (w % 2 == 0) ++w;
    w = std::max(w, 1);
    for (int k = 0; k < 3; ++k) g = box_pass(g, nx, nz, w, 0);
    for (int k = 0; k < 3; ++k) g = box_pass(g, nx, nz, w, 1);
    return g;
}

std::int64_t undulation(const CanopyParams& p, std::int32_t seed, std::int64_t x, std::int64_t z) {
    if (p.undulation_mm == 0 || p.undulation_wl_mm <= 0) return 0;
    return p.undulation_mm * gradient_noise_q16(x, z, p.undulation_wl_mm, seed) / Q;
}

}  // namespace

std::size_t CanopyField::cell(std::int64_t x_mm, std::int64_t z_mm) const {
    const std::int32_t i = static_cast<std::int32_t>(std::clamp<std::int64_t>(rdiv(x_mm + half_x_mm, C), 0, nx - 1));
    const std::int32_t j = static_cast<std::int32_t>(std::clamp<std::int64_t>(rdiv(z_mm + half_z_mm, C), 0, nz - 1));
    return at(i, j);
}

std::int32_t CanopyField::ground(std::int64_t x_mm, std::int64_t z_mm) const {
    const HeightGrid& g = *heights;
    const std::int64_t hx = static_cast<std::int64_t>(g.samples_x - 1) * kCellMm / 2, hz = static_cast<std::int64_t>(g.samples_z - 1) * kCellMm / 2;
    const std::int64_t fx = std::clamp<std::int64_t>(x_mm + hx, 0, static_cast<std::int64_t>(g.samples_x - 1) * kCellMm - 1);
    const std::int64_t fz = std::clamp<std::int64_t>(z_mm + hz, 0, static_cast<std::int64_t>(g.samples_z - 1) * kCellMm - 1);
    const std::int32_t i = static_cast<std::int32_t>(fx / kCellMm), j = static_cast<std::int32_t>(fz / kCellMm);
    const std::int64_t u = fx - static_cast<std::int64_t>(i) * kCellMm, v = fz - static_cast<std::int64_t>(j) * kCellMm;
    const std::int64_t a = g.at(i, j) * 10, b = g.at(i + 1, j) * 10, c = g.at(i, j + 1) * 10, d = g.at(i + 1, j + 1) * 10;
    const std::int64_t top = a * (kCellMm - u) + b * u, bottom = c * (kCellMm - u) + d * u;
    return static_cast<std::int32_t>(rdiv(top * (kCellMm - v) + bottom * v, static_cast<std::int64_t>(kCellMm) * kCellMm));
}

std::int32_t CanopyField::follow(std::int64_t x_mm, std::int64_t z_mm) const {
    const std::int64_t fx = std::clamp<std::int64_t>(x_mm + half_x_mm, 0, static_cast<std::int64_t>(nx - 1) * C - 1);
    const std::int64_t fz = std::clamp<std::int64_t>(z_mm + half_z_mm, 0, static_cast<std::int64_t>(nz - 1) * C - 1);
    const std::int32_t i = static_cast<std::int32_t>(fx / C), j = static_cast<std::int32_t>(fz / C);
    const std::int64_t u = fx - i * C, v = fz - j * C;
    const std::int64_t a = follow_mm[at(i, j)], b = follow_mm[at(i + 1, j)], c = follow_mm[at(i, j + 1)], d = follow_mm[at(i + 1, j + 1)];
    return static_cast<std::int32_t>(rdiv((a * (C - u) + b * u) * (C - v) + (c * (C - u) + d * u) * v, C * C));
}

std::int32_t CanopyField::layer_y(int layer, std::int64_t x_mm, std::int64_t z_mm, const CanopyParams& p) const {
    return layer_y_over(layer, x_mm, z_mm, follow(x_mm, z_mm), p);
}

std::int32_t CanopyField::layer_y_over(int layer, std::int64_t x_mm, std::int64_t z_mm, std::int64_t follow_at, const CanopyParams& p) const {
    const std::int64_t base = layer == 1 ? p.layer1_mm : p.layer2_mm;
    return static_cast<std::int32_t>(base + follow_at + undulation(p, undulation_seed[layer == 1 ? 0 : 1], x_mm, z_mm));
}

bool CanopyField::room(int layer, std::int64_t x_mm, std::int64_t z_mm, const CanopyParams& p) const {
    const std::size_t s = cell(x_mm, z_mm);
    if (layer == 1) return depth_mm[s] >= p.layer1_depth_mm;
    if (layer1_only) return false;
    return piece[s] >= 0 && piece_kept[static_cast<std::size_t>(piece[s])] != 0;
}

bool build_canopy_field(const TerrainRecipe& recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    const CanopyParams& p, std::span<const std::int32_t> drop_pieces, CanopyField* out, std::string* error) {
    const std::int32_t sx = heights.samples_x, sz = heights.samples_z;
    if (sx < 2 || sz < 2 || heights.cm.size() != static_cast<std::size_t>(sx) * static_cast<std::size_t>(sz)) {
        *error = "canopy: no heights";
        return false;
    }
    if (!region.empty() && region.size() != heights.cm.size()) {
        *error = "canopy: region map and heights differ in size";
        return false;
    }
    if (p.sigma_start_mm <= 0 || p.sigma_step_mm <= 0 || p.road_grade_cap_q16 <= 0) {
        *error = "canopy: smoothing parameters out of range";
        return false;
    }
    CanopyField& f = *out;
    f = CanopyField{};
    f.heights = &heights;
    f.nx = (sx - 1) / kCanopyCellSamples + 1;
    f.nz = (sz - 1) / kCanopyCellSamples + 1;
    f.half_x_mm = static_cast<std::int64_t>(sx - 1) * kCellMm / 2;
    f.half_z_mm = static_cast<std::int64_t>(sz - 1) * kCellMm / 2;
    f.undulation_seed[0] = static_cast<std::int32_t>(program_rng_seed(recipe.program.ground_seed, kModuleCanopy, 11) & 0x7fffffffu);
    f.undulation_seed[1] = static_cast<std::int32_t>(program_rng_seed(recipe.program.ground_seed, kModuleCanopy, 12) & 0x7fffffffu);
    const std::size_t n = static_cast<std::size_t>(f.nx) * static_cast<std::size_t>(f.nz);

    // Depth on the 0.3 m samples (one zone when there is no region map), then at the cells.
    std::vector<std::uint8_t> one_zone;
    if (region.empty()) one_zone.assign(heights.cm.size(), static_cast<std::uint8_t>(p.forest_zone));
    const std::span<const std::uint8_t> zones = region.empty() ? std::span<const std::uint8_t>(one_zone) : region;
    const std::vector<std::int32_t> depth = zone_depth(zones, sx, sz, static_cast<std::uint8_t>(p.forest_zone), 400000);
    f.ground_mm.resize(n);
    f.depth_mm.resize(n);
    for (std::int32_t j = 0; j < f.nz; ++j)
        for (std::int32_t i = 0; i < f.nx; ++i) {
            const std::int32_t a = std::min(i * kCanopyCellSamples, sx - 1), b = std::min(j * kCanopyCellSamples, sz - 1);
            const std::size_t s = static_cast<std::size_t>(b) * static_cast<std::size_t>(sx) + static_cast<std::size_t>(a);
            f.ground_mm[f.at(i, j)] = heights.cm[s] * 10;
            f.depth_mm[f.at(i, j)] = depth[s];
        }

    Grid undulation_grid[2];
    for (int layer = 0; layer < 2; ++layer) {
        undulation_grid[layer].resize(n);
        for (std::int32_t j = 0; j < f.nz; ++j)
            for (std::int32_t i = 0; i < f.nx; ++i)
                undulation_grid[layer][f.at(i, j)] = static_cast<std::int32_t>(
                    undulation(p, f.undulation_seed[layer], i * C - f.half_x_mm, j * C - f.half_z_mm));
    }
    // Sigma from the start until both layer surfaces are no steeper than the cap
    // where they are checked (spec §19.2; prototype §17.5).
    const std::int64_t limit_q16 = p.road_grade_cap_q16;
    for (std::int64_t sigma = p.sigma_start_mm;; sigma += p.sigma_step_mm) {
        const Grid s = env_smooth(f.ground_mm, f.nx, f.nz, sigma);
        std::int64_t margin = 0;
        for (std::size_t k = 0; k < n; ++k)
            if (f.depth_mm[k] > 0) margin = std::max<std::int64_t>(margin, f.ground_mm[k] - s[k]);
        f.follow_mm.resize(n);
        for (std::size_t k = 0; k < n; ++k) f.follow_mm[k] = static_cast<std::int32_t>(s[k] + margin);
        f.sigma_mm = static_cast<std::int32_t>(sigma);
        f.margin_mm = static_cast<std::int32_t>(margin);
        std::int64_t worst = 0;
        for (int layer = 1; layer <= 2; ++layer) {
            const std::int32_t check = layer == 1 ? p.grade_check_depth1_mm : p.grade_check_depth2_mm;
            const std::int64_t base = layer == 1 ? p.layer1_mm : p.layer2_mm;
            const Grid& und = undulation_grid[layer - 1];
            auto y = [&](std::int32_t i, std::int32_t j) { return base + f.follow_mm[f.at(i, j)] + und[f.at(i, j)]; };
            for (std::int32_t j = 1; j + 1 < f.nz; ++j)
                for (std::int32_t i = 1; i + 1 < f.nx; ++i) {
                    const std::size_t k = f.at(i, j);
                    if (f.depth_mm[k] < check) continue;
                    if (layer == 2 && base + f.follow_mm[k] - f.ground_mm[k] > p.layer2_height_cap_mm) continue;
                    const std::int64_t gx = y(i + 1, j) - y(i - 1, j), gz = y(i, j + 1) - y(i, j - 1);
                    worst = std::max(worst, isqrt(gx * gx + gz * gz) * Q / (2 * C));
                }
        }
        f.steepest_q16 = static_cast<std::int32_t>(worst);
        if (worst <= limit_q16 || sigma + p.sigma_step_mm > p.sigma_max_mm) break;
    }

    // Layer 2 room: deep enough, under the height cap; pieces (4-connected),
    // small or dropped ones left out; too little in all: layer 1 only.
    std::vector<std::uint8_t> ok(n, 0);
    const std::int64_t cell_m2_x1e6 = C * C;   // mm^2
    std::int64_t all = 0;
    for (std::size_t k = 0; k < n; ++k) {
        if (f.depth_mm[k] < p.layer2_depth_mm) continue;
        ++all;
        ok[k] = static_cast<std::int64_t>(p.layer2_mm) + f.follow_mm[k] - f.ground_mm[k] <= p.layer2_height_cap_mm ? 1 : 0;
    }
    f.layer2_all_m2 = all * cell_m2_x1e6 / 1000000;
    f.piece.assign(n, -1);
    std::vector<std::size_t> stack;
    for (std::size_t k0 = 0; k0 < n; ++k0) {
        if (!ok[k0] || f.piece[k0] >= 0) continue;
        const std::int32_t id = static_cast<std::int32_t>(f.piece_m2.size());
        std::int64_t cells = 0;
        stack.assign(1, k0);
        f.piece[k0] = id;
        while (!stack.empty()) {
            const std::size_t k = stack.back();
            stack.pop_back();
            ++cells;
            const std::int32_t i = static_cast<std::int32_t>(k % static_cast<std::size_t>(f.nx)), j = static_cast<std::int32_t>(k / static_cast<std::size_t>(f.nx));
            const std::int32_t nb[4][2] = {{i + 1, j}, {i - 1, j}, {i, j + 1}, {i, j - 1}};
            for (const auto& q : nb) {
                if (q[0] < 0 || q[1] < 0 || q[0] >= f.nx || q[1] >= f.nz) continue;
                const std::size_t t = f.at(q[0], q[1]);
                if (ok[t] && f.piece[t] < 0) { f.piece[t] = id; stack.push_back(t); }
            }
        }
        f.piece_m2.push_back(cells * cell_m2_x1e6 / 1000000);
    }
    f.piece_kept.assign(f.piece_m2.size(), 0);
    for (std::size_t id = 0; id < f.piece_m2.size(); ++id) {
        const bool dropped = std::find(drop_pieces.begin(), drop_pieces.end(), static_cast<std::int32_t>(id)) != drop_pieces.end();
        if (f.piece_m2[id] >= p.layer2_piece_min_m2 && !dropped) {
            f.piece_kept[id] = 1;
            f.layer2_kept_m2 += f.piece_m2[id];
        }
    }
    if (f.layer2_kept_m2 < p.layer2_min_total_m2) {
        f.layer1_only = true;
        f.layer2_kept_m2 = 0;
        std::fill(f.piece_kept.begin(), f.piece_kept.end(), 0);
    }
    return true;
}

}  // namespace network_example::game_server::terrain
