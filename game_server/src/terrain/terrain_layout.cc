#include "game_server/src/terrain/terrain_layout.h"

#include "game_server/src/terrain/terrain_biome.h"
#include "game_server/src/terrain/terrain_zoning.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace network_example::game_server::terrain {
namespace {

constexpr double kCellM = kCellMm / 1000.0;

// Bilinear height (m) on a mm grid at map metres, clamped to the map.
struct GroundSampler {
    const std::vector<std::int32_t>* mm = nullptr;
    std::int32_t nx = 0, nz = 0;

    double at(double x, double z) const {
        const double fx = std::clamp(x / kCellM, 0.0, static_cast<double>(nx - 1));
        const double fz = std::clamp(z / kCellM, 0.0, static_cast<double>(nz - 1));
        const std::int32_t x0 = std::min(static_cast<std::int32_t>(fx), nx - 2);
        const std::int32_t z0 = std::min(static_cast<std::int32_t>(fz), nz - 2);
        const double tx = fx - x0, tz = fz - z0;
        auto h = [&](std::int32_t i, std::int32_t j) {
            return (*mm)[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] / 1000.0;
        };
        const double a = h(x0, z0) + (h(x0 + 1, z0) - h(x0, z0)) * tx;
        const double b = h(x0, z0 + 1) + (h(x0 + 1, z0 + 1) - h(x0, z0 + 1)) * tx;
        return a + (b - a) * tz;
    }
};

struct Rect {
    double x0, z0, x1, z1;
    bool overlaps(const Rect& o) const { return x1 > o.x0 && x0 < o.x1 && z1 > o.z0 && z0 < o.z1; }
};

double stamp_height_m(const StampAsset& s, double lx, double lz) {
    const double e = s.cells_x * kCellM;
    const double fx = std::clamp(lx / e, 0.0, 1.0) * s.cells_x, fz = std::clamp(lz / e, 0.0, 1.0) * s.cells_z;
    const std::int32_t x0 = std::min(static_cast<std::int32_t>(fx), s.cells_x - 1);
    const std::int32_t z0 = std::min(static_cast<std::int32_t>(fz), s.cells_z - 1);
    const double tx = fx - x0, tz = fz - z0;
    const double a = s.at(x0, z0) + (s.at(x0 + 1, z0) - s.at(x0, z0)) * tx;
    const double b = s.at(x0, z0 + 1) + (s.at(x0 + 1, z0 + 1) - s.at(x0, z0 + 1)) * tx;
    return (a + (b - a) * tz) / 100.0;
}

// TerrainMapLayers.CrossesCliff, painted-map branch: a claim crosses a cliff
// if, anywhere in it, the ground rises more than cliff_rise over one
// cliff_probe step along x or z. Unity probed from each claim's own corner;
// here the probes sit on one map-wide lattice, so whether each lattice point
// starts a cliff is worked out once and a claim is a prefix-sum lookup (the
// per-claim scan was ~90% of a 1 km layout). Same rule, probe points shifted by
// less than one step.
struct CliffLattice {
    double step = 1.5, apron = 0;
    std::int32_t nx = 0, nz = 0;
    std::vector<std::int32_t> sum;   // (nx + 1) x (nz + 1) prefix sums of cliff flags

    void build(const GroundSampler& g, double size_x, double size_z, const LayoutParams& p,
        const BiomeFields* fields = nullptr) {
        // A ground program's no_stamp samples count as cliffs (D4).
        const bool masked = fields != nullptr && fields->no_stamp.size() == static_cast<std::size_t>(g.nx) * static_cast<std::size_t>(g.nz);
        auto no_stamp = [&](double a, double b) {
            const std::int32_t i = static_cast<std::int32_t>(std::lround(a / kCellM)), j = static_cast<std::int32_t>(std::lround(b / kCellM));
            if (i < 0 || j < 0 || i >= g.nx || j >= g.nz) return false;
            return fields->no_stamp[static_cast<std::size_t>(j) * static_cast<std::size_t>(g.nx) + static_cast<std::size_t>(i)] != 0;
        };
        step = p.cliff_probe_m;
        apron = p.max_ring_m + step;   // claims reach max_ring past a footprint that is >= 6 m in
        nx = static_cast<std::int32_t>(std::ceil((size_x + 2 * apron) / step)) + 1;
        nz = static_cast<std::int32_t>(std::ceil((size_z + 2 * apron) / step)) + 1;
        sum.assign(static_cast<std::size_t>(nx + 1) * static_cast<std::size_t>(nz + 1), 0);
        for (std::int32_t j = 0; j < nz; ++j) {
            for (std::int32_t i = 0; i < nx; ++i) {
                const double a = i * step - apron, b = j * step - apron;
                const double h0 = g.at(a, b);
                const bool cliff = std::fabs(g.at(a + step, b) - h0) > p.cliff_rise_m || std::fabs(g.at(a, b + step) - h0) > p.cliff_rise_m ||
                    (masked && no_stamp(a, b));
                sum[idx(i + 1, j + 1)] = (cliff ? 1 : 0) + sum[idx(i, j + 1)] + sum[idx(i + 1, j)] - sum[idx(i, j)];
            }
        }
    }
    std::size_t idx(std::int32_t i, std::int32_t j) const {
        return static_cast<std::size_t>(j) * static_cast<std::size_t>(nx + 1) + static_cast<std::size_t>(i);
    }
    bool crosses(const Rect& r) const {
        const std::int32_t i0 = std::clamp(static_cast<std::int32_t>(std::ceil((r.x0 + apron) / step)), 0, nx);
        const std::int32_t i1 = std::clamp(static_cast<std::int32_t>(std::floor((r.x1 + apron) / step)) + 1, 0, nx);
        const std::int32_t j0 = std::clamp(static_cast<std::int32_t>(std::ceil((r.z0 + apron) / step)), 0, nz);
        const std::int32_t j1 = std::clamp(static_cast<std::int32_t>(std::floor((r.z1 + apron) / step)) + 1, 0, nz);
        if (i0 >= i1 || j0 >= j1) return false;
        return sum[idx(i1, j1)] - sum[idx(i0, j1)] - sum[idx(i1, j0)] + sum[idx(i0, j0)] > 0;
    }
};

// The ground at every 2 m lattice point of the map plus an 8 m apron: the
// base / ring probes of a site on the 12 m grid always land on it (x - 8 + 2k,
// z + e + 8 with e a multiple of 6, so even), so they are lookups of the very values
// GroundSampler would compute.
struct LatticeCache {
    double step = 2.0, apron = 8.0;
    std::int32_t nx = 0, nz = 0;
    std::vector<double> h;
    void build(const GroundSampler& g, double size_x, double size_z) {
        nx = static_cast<std::int32_t>(std::llround((size_x + 2 * apron) / step)) + 1;
        nz = static_cast<std::int32_t>(std::llround((size_z + 2 * apron) / step)) + 1;
        h.resize(static_cast<std::size_t>(nx) * static_cast<std::size_t>(nz));
        for (std::int32_t j = 0; j < nz; ++j)
            for (std::int32_t i = 0; i < nx; ++i)
                h[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] =
                    g.at(i * step - apron, j * step - apron);
    }
    double at(double x, double z) const {
        const std::int64_t i = std::llround((x + apron) / step), j = std::llround((z + apron) / step);
        return h[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)];
    }
};

// Reserved claims bucketed by 12 m cell, so an overlap test looks at the few
// claims near a site instead of all of them.
struct ClaimGrid {
    double cell = 12.0;
    std::int32_t nx = 0, nz = 0;
    std::vector<std::vector<std::uint32_t>> buckets;
    std::vector<Rect> rects;
    void init(double size_x, double size_z) {
        nx = static_cast<std::int32_t>(std::ceil(size_x / cell)) + 1;
        nz = static_cast<std::int32_t>(std::ceil(size_z / cell)) + 1;
        buckets.assign(static_cast<std::size_t>(nx) * static_cast<std::size_t>(nz), {});
    }
    template <typename Fn>
    void cells(const Rect& r, Fn fn) const {
        const std::int32_t i0 = std::clamp(static_cast<std::int32_t>(std::floor(r.x0 / cell)), 0, nx - 1);
        const std::int32_t i1 = std::clamp(static_cast<std::int32_t>(std::floor(r.x1 / cell)), 0, nx - 1);
        const std::int32_t j0 = std::clamp(static_cast<std::int32_t>(std::floor(r.z0 / cell)), 0, nz - 1);
        const std::int32_t j1 = std::clamp(static_cast<std::int32_t>(std::floor(r.z1 / cell)), 0, nz - 1);
        for (std::int32_t j = j0; j <= j1; ++j)
            for (std::int32_t i = i0; i <= i1; ++i) fn(static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i));
    }
    void add(const Rect& r) {
        const std::uint32_t id = static_cast<std::uint32_t>(rects.size());
        rects.push_back(r);
        cells(r, [&](std::size_t b) { buckets[b].push_back(id); });
    }
    bool overlaps(const Rect& r) const {
        bool hit = false;
        cells(r, [&](std::size_t b) {
            for (const std::uint32_t id : buckets[b]) hit = hit || rects[id].overlaps(r);
        });
        return hit;
    }
};

// C#'s Mathf.Round rounds half to even.
double round_half_even(double v) { return std::nearbyint(v); }

// A stamp's base: the terrace level nearest the midway ground, edge_raise
// above it (issue 18 of the 2026-12-18 playtest). The terrace's flat ground
// sits on black + n * level_height; snapping to base_step (1.5 m against
// 1.2 m levels) left every stamp up to 0.75 m off it, and below it the cone
// cut a dent round the edge. On a level, the edge now stands edge_raise
// proud, a ridge the cone slopes down from; never below min_base.
double stamp_base_m(const TerraceParams& t, const LayoutParams& p, double mid, double min_base) {
    const double black = t.black_mm / 1000.0, step = t.level_height_mm / 1000.0;
    double base = black + round_half_even((mid - black) / step) * step + p.edge_raise_m;
    if (base < min_base) base = black + std::ceil((min_base - p.edge_raise_m - black) / step) * step + p.edge_raise_m;
    return base;
}

// The quarter turn that points a stamp's +z most nearly along (dx, dz): world
// side w (S, E, N, W) gets stamp side (w - turns) & 3, and +z is N.
int turns_facing(double dx, double dz) {
    const double along[4] = {-dz, dx, dz, -dx};
    const int w = static_cast<int>(std::max_element(along, along + 4) - along);
    return (w - 2 + 4) & 3;
}

// Tries turns and moves of the whole figure until every point has a site;
// place(stamp, x, z, turns) sites one stamp near a target. On failure nothing
// of the group is left standing. The wide stamps go first, as they are the
// hard ones, but the recipe lists them in the group's own order.
template <typename Place>
bool place_group(const LayoutGroup& group, const TerrainLibrary& lib, double size_x, double size_z, double grid, LayoutRng* rng,
    ClaimGrid* reserved, TerrainRecipe* r, LayoutReport* report, const Place& place) {
    constexpr double kPi = 3.14159265358979323846;
    const std::size_t n = group.points.size();
    std::vector<std::size_t> order(n);
    double mid_x = 0, mid_z = 0;
    for (std::size_t i = 0; i < n; ++i) {
        order[i] = i;
        mid_x += group.points[i].x_m / n;
        mid_z += group.points[i].z_m / n;
    }
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return lib.stamps[group.points[a].stamp].cells_x > lib.stamps[group.points[b].stamp].cells_x;
    });
    const ClaimGrid before = *reserved;
    const bool flip = group.mirror && rng->next_below(2) == 1u;
    for (std::int32_t k = 0; k < group.tries; ++k) {
        ++report->group_tries;
        const double turn = (rng->next_below(4) * 90.0 + (rng->next_double() * 2.0 - 1.0) * group.turn_jitter_deg) * kPi / 180.0;
        const double c = std::cos(turn), s = std::sin(turn);
        std::vector<CanopyTreePlan::At> at(n);
        // Where its middle can go with every footprint one grid cell in, give
        // or take the tolerance.
        double low_x = -1e9, high_x = 1e9, low_z = -1e9, high_z = 1e9;
        for (std::size_t i = 0; i < n; ++i) {
            const double x = (group.points[i].x_m - mid_x) * (flip ? -1.0 : 1.0), z = group.points[i].z_m - mid_z;
            at[i] = {x * c - z * s, x * s + z * c};
            const double half = lib.stamps[group.points[i].stamp].cells_x * kCellM / 2.0 + grid - group.tolerance_m;
            low_x = std::max(low_x, half - at[i].x);
            high_x = std::min(high_x, size_x - half - at[i].x);
            low_z = std::max(low_z, half - at[i].z);
            high_z = std::min(high_z, size_z - half - at[i].z);
        }
        const double cx = low_x + (high_x - low_x) * rng->next_double(), cz = low_z + (high_z - low_z) * rng->next_double();
        if (low_x > high_x || low_z > high_z) continue;   // too long for the map this way round
        for (CanopyTreePlan::At& p : at) p.x += cx, p.z += cz;
        bool all = true;
        for (const std::size_t i : order) {
            const std::int32_t f = group.points[i].facing;
            const int turns = f < 0 ? -1
                : turns_facing(at[static_cast<std::size_t>(f)].x - at[i].x, at[static_cast<std::size_t>(f)].z - at[i].z);
            all = place(group.points[i].stamp, at[i].x, at[i].z, turns);
            if (!all) break;
        }
        if (all) {
            std::vector<TerrainPlacement> placed(n);
            for (std::size_t j = 0; j < n; ++j) placed[order[j]] = r->placements[j];
            r->placements = placed;
            for (const TerrainPlacement& tp : placed) {
                const double half = lib.stamps[tp.stamp].cells_x * kCellM / 2.0;
                report->group_points.push_back({tp.x_cells * kCellM + half - size_x / 2.0, tp.z_cells * kCellM + half - size_z / 2.0});
            }
            report->unplaced.clear();
            return true;
        }
        *reserved = before;
        r->placements.clear();
        report->required_placed = 0;
    }
    if (report->unplaced.size() > 1) report->unplaced.resize(1);
    if (report->unplaced.empty()) report->unplaced.push_back("the group");
    return false;
}

}  // namespace

CanopyTreePlan group_tree_plan(const LayoutGroup& group, const std::vector<CanopyTreePlan::At>& points) {
    CanopyTreePlan plan;
    const auto at = [&](std::int32_t i) { return points[static_cast<std::size_t>(i)]; };
    for (const LayoutGroup::Line& l : group.paths) plan.paths.push_back({at(l.first), at(l.second)});
    plan.path_half_width_m = group.path_width_m / 2.0;
    for (const LayoutGroup::Line& l : group.between)
        plan.set.push_back({(at(l.first).x + at(l.second).x) / 2.0, (at(l.first).z + at(l.second).z) / 2.0});
    plan.set_radius_min_m = group.between_radius_min_m;
    plan.set_radius_max_m = group.between_radius_max_m;
    plan.drift_m = group.tolerance_m;
    for (const std::int32_t i : group.outline) plan.outline.push_back(at(i));
    plan.inside = group.inside;
    plan.outside = group.outside;
    return plan;
}

std::uint64_t LayoutRng::next() {
    std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

double LayoutRng::next_double() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }

std::uint32_t LayoutRng::next_below(std::uint32_t n) { return static_cast<std::uint32_t>(next() % n); }

std::vector<double> stamp_openness(const StampAsset& s) {
    const double e = s.cells_x * kCellM;
    std::vector<double> open(4, 0.0);
    for (int side = 0; side < 4; ++side) {
        int n = 0, ok = 0;
        for (double t = 2.5; t <= e - 2.5 + 1e-9; t += 0.5) {
            double lx = 0, lz = 0;
            switch (side) {
            case 0: lx = t; lz = 3; break;
            case 1: lx = e - 3; lz = t; break;
            case 2: lx = t; lz = e - 3; break;
            default: lx = 3; lz = t; break;
            }
            ++n;
            if (std::fabs(stamp_height_m(s, lx, lz)) < 0.6) ++ok;
        }
        open[side] = n > 0 ? static_cast<double>(ok) / n : 0.0;
    }
    return open;
}

bool usable_stamp_area_m2(const TerrainRecipe& recipe, const TerrainLibrary& lib, const LayoutParams& p, double* out_m2,
    std::string* error, const BiomeFields* fields) {
    BiomeFields own;
    if (recipe.program.active() && fields == nullptr) {
        if (!build_biome_fields(recipe, builtin_modules(), &own, error)) return false;
        fields = &own;
    }
    if (!recipe.program.active()) fields = nullptr;
    std::vector<std::int32_t> terrace;
    if (!build_terrace_mm(recipe, lib, &terrace, error, fields)) return false;
    const GroundSampler g{&terrace, recipe.cells_x + 1, recipe.cells_z + 1};
    const double size_x = recipe.cells_x * kCellM, size_z = recipe.cells_z * kCellM;
    CliffLattice cliffs;
    cliffs.build(g, size_x, size_z, p, fields);
    const double cx = size_x / 2.0, cz = size_z / 2.0, c = p.center_clear_m;
    std::int64_t free = 0;
    for (std::int32_t j = 0; j < cliffs.nz; ++j)
        for (std::int32_t i = 0; i < cliffs.nx; ++i) {
            const double a = i * cliffs.step - cliffs.apron, b = j * cliffs.step - cliffs.apron;
            if (a < 0 || b < 0 || a >= size_x || b >= size_z) continue;
            if (c > 0.0 && std::fabs(a - cx) < c && std::fabs(b - cz) < c) continue;
            const std::int32_t flag = cliffs.sum[cliffs.idx(i + 1, j + 1)] - cliffs.sum[cliffs.idx(i, j + 1)] -
                cliffs.sum[cliffs.idx(i + 1, j)] + cliffs.sum[cliffs.idx(i, j)];
            free += flag == 0 ? 1 : 0;
        }
    *out_m2 = static_cast<double>(free) * cliffs.step * cliffs.step;
    return true;
}

double required_apart_m(const RequiredStamp& a, const RequiredStamp& b) {
    double named = -1.0;
    for (const auto& [from, to] : {std::pair{&a, &b}, std::pair{&b, &a}})
        for (const RequiredStamp::Avoid& v : from->avoid)
            if (v.stamp == to->stamp) named = std::max(named, v.distance_m);
    return named >= 0.0 ? named : std::max(a.apart_m, b.apart_m);
}

bool layout_stamps(TerrainRecipe* r, const TerrainLibrary& lib, const LayoutParams& p, LayoutReport* report, std::string* error,
    const BiomeFields* fields) {
    *report = LayoutReport{};
    r->placements.clear();
    const double tan_ring = std::tan(p.ring_slope_deg * 3.14159265358979323846 / 180.0);
    r->ring_tan_q16 = static_cast<std::int64_t>(std::llround(tan_ring * 65536.0));
    BiomeFields own;
    if (r->program.active() && fields == nullptr) {
        if (!build_biome_fields(*r, builtin_modules(), &own, error)) return false;
        fields = &own;
    }
    if (!r->program.active()) fields = nullptr;
    std::vector<std::int32_t> terrace;
    if (!build_terrace_mm(*r, lib, &terrace, error, fields)) {
        return false;
    }
    const GroundSampler g{&terrace, r->cells_x + 1, r->cells_z + 1};
    const double size_x = r->cells_x * kCellM, size_z = r->cells_z * kCellM;
    const double grid = kGridMm / 1000.0;
    // A stamp's zone: the zone under its footprint's centre.
    auto zone_allows = [&](std::uint32_t stamp, double x, double z, double e) {
        if (fields == nullptr || !p.stamp_allowed || fields->zone.empty()) return true;
        const std::int32_t i = std::clamp(static_cast<std::int32_t>(std::lround((x + e / 2.0) / kCellM)), 0, g.nx - 1);
        const std::int32_t j = std::clamp(static_cast<std::int32_t>(std::lround((z + e / 2.0) / kCellM)), 0, g.nz - 1);
        return p.stamp_allowed(stamp, fields->zone[static_cast<std::size_t>(j) * static_cast<std::size_t>(g.nx) + static_cast<std::size_t>(i)]);
    };

    std::vector<std::uint32_t> pool = p.stamp_pool;
    if (pool.empty()) {
        for (std::uint32_t k = 0; k < lib.stamps.size(); ++k) pool.push_back(k);
    }
    for (std::uint32_t k : pool) {
        if (k >= lib.stamps.size() || lib.stamps[k].cells_x != lib.stamps[k].cells_z) {
            *error = "layout stamp pool names a missing or non-square stamp";
            return false;
        }
    }
    for (const RequiredStamp& q : p.required) {
        if (q.stamp >= lib.stamps.size() || lib.stamps[q.stamp].cells_x != lib.stamps[q.stamp].cells_z) {
            *error = "layout requires a missing or non-square stamp";
            return false;
        }
    }
    if (p.group.has_value()) {
        for (const LayoutGroup::Point& q : p.group->points) {
            if (q.stamp >= lib.stamps.size() || lib.stamps[q.stamp].cells_x != lib.stamps[q.stamp].cells_z) {
                *error = "layout group names a missing or non-square stamp";
                return false;
            }
        }
    }
    if (pool.empty()) {
        return true;
    }
    LayoutRng rng(static_cast<std::uint64_t>(static_cast<std::uint32_t>(r->seed)) * 0x100000001b3ull + 0x5eedull);
    struct Pick { std::uint32_t stamp; const RequiredStamp* rule; bool required; const RequiredStamp* near = nullptr; };
    std::vector<Pick> picks;
    for (const RequiredStamp& q : p.required)
        for (std::int32_t k = 0; k < q.count; ++k)
            picks.push_back({q.stamp, &q, true, q.near_stamp >= 0 ? &q : nullptr});
    report->required = static_cast<std::int32_t>(picks.size());
    const std::int32_t grouped = p.group.has_value() ? static_cast<std::int32_t>(p.group->points.size()) : 0;
    report->required += grouped;
    for (std::int32_t k = 0; k < p.stamp_count; ++k)
        picks.push_back({pool[rng.next_below(static_cast<std::uint32_t>(pool.size()))], nullptr, false});
    std::stable_sort(picks.begin(), picks.end(), [&](const Pick& a, const Pick& b) {
        if (a.required != b.required) return a.required;
        // One measured from another goes after every one it could be.
        if ((a.near != nullptr) != (b.near != nullptr)) return b.near != nullptr;
        if (lib.stamps[a.stamp].cells_x != lib.stamps[b.stamp].cells_x) return lib.stamps[a.stamp].cells_x > lib.stamps[b.stamp].cells_x;
        return lib.stamps[a.stamp].name < lib.stamps[b.stamp].name;
    });
    report->picked = static_cast<std::int32_t>(picks.size()) + grouped;
    struct Standing { double x, z; const RequiredStamp* rule; std::uint32_t stamp; };
    std::vector<Standing> standing;          // the required ones placed so far, by centre

    ClaimGrid reserved;
    reserved.init(size_x, size_z);
    if (p.center_clear_m > 0.0) {
        // The players' arrival; nothing is built over it.
        reserved.add(Rect{size_x / 2.0 - p.center_clear_m, size_z / 2.0 - p.center_clear_m,
            size_x / 2.0 + p.center_clear_m, size_z / 2.0 + p.center_clear_m});
    }
    LatticeCache lattice;
    lattice.build(g, size_x, size_z);
    CliffLattice cliffs;
    cliffs.build(g, size_x, size_z, p, fields);
    // Where a group's point goes: only sites this near the target, and the turn
    // its stamp takes (-1: as any stamp).
    struct Target { double x, z, within; int turns; };
    // One stamp: the best site for it (near `target`, if given), its turn, and
    // its claim. False when it has none.
    const auto place = [&](const Pick& pick, const Target* target) {
        const std::uint32_t m = pick.stamp;
        const StampAsset& s = lib.stamps[m];
        const double e = s.cells_x * kCellM;
        double lowest = 0;
        for (const std::int16_t v : s.cm) lowest = std::min(lowest, v / 100.0);
        const std::vector<double> open = stamp_openness(s);
        bool found = false;
        double best_score = std::numeric_limits<double>::max();
        double bx = 0, bz = 0, bbase = 0, bring = 0;
        for (double x = grid; x + e <= size_x - grid + 1e-9; x += grid) {
            for (double z = grid; z + e <= size_z - grid + 1e-9; z += grid) {
                if (target != nullptr) {
                    if (std::hypot(x + e / 2.0 - target->x, z + e / 2.0 - target->z) > target->within) continue;
                } else if (!zone_allows(m, x, z, e)) { ++report->rejected_zone; continue; }
                const auto measured = [&](const Standing& o) {
                    return pick.near != nullptr && o.stamp == static_cast<std::uint32_t>(pick.near->near_stamp);
                };
                if (pick.rule != nullptr && std::any_of(standing.begin(), standing.end(), [&](const Standing& o) {
                        return !measured(o) &&
                            std::hypot(x + e / 2.0 - o.x, z + e / 2.0 - o.z) < required_apart_m(*o.rule, *pick.rule);
                    })) {
                    ++report->rejected_apart;
                    continue;
                }
                if (pick.near != nullptr) {
                    bool within = false;
                    bool too_near = false;
                    for (const Standing& o : standing) {
                        if (!measured(o)) continue;
                        const double d = std::hypot(x + e / 2.0 - o.x, z + e / 2.0 - o.z);
                        too_near = too_near || d < pick.near->near_min_m;
                        within = within || d <= pick.near->near_max_m;
                    }
                    if (too_near || !within) {
                        ++report->rejected_near;
                        continue;
                    }
                }
                // A claim is at least footprint + min_ring: if that already
                // overlaps an earlier one, no ring this site could need is free.
                // (Same choice as testing after the ring; it just skips the probes.)
                if (reserved.overlaps(Rect{x - p.min_ring_m, z - p.min_ring_m, x + e + p.min_ring_m, z + e + p.min_ring_m})) {
                    ++report->rejected_overlap;
                    continue;
                }
                const double a = p.around_m;
                double lo = std::numeric_limits<double>::max(), hi = -lo;
                const bool on_lattice = a == lattice.apron;
                auto probe = [&](double px, double pz) { return on_lattice ? lattice.at(px, pz) : g.at(px, pz); };
                for (double t = -a; t <= e + a + 1e-9; t += 2.0) {
                    for (const double h : {probe(x + t, z - a), probe(x + t, z + e + a), probe(x - a, z + t), probe(x + e + a, z + t)}) {
                        lo = std::min(lo, h);
                        hi = std::max(hi, h);
                    }
                }
                const double base = stamp_base_m(r->terrace, p, (lo + hi) / 2.0, p.min_floor_m - lowest);
                const double delta = std::max(hi - base, base - lo);
                const double ring = std::max(p.min_ring_m, delta / tan_ring + 1.0);
                if (ring > p.max_ring_m) { ++report->rejected_ring; continue; }
                const Rect claim{x - ring, z - ring, x + e + ring, z + e + ring};
                if (reserved.overlaps(claim)) { ++report->rejected_overlap; continue; }
                if (cliffs.crosses(claim)) { ++report->rejected_cliff; continue; }
                const double score = ring + rng.next_double() * p.ring_noise_m;
                if (score < best_score) {
                    best_score = score;
                    found = true;
                    bx = x; bz = z; bbase = base; bring = ring;
                }
            }
        }
        if (!found) {
            report->unplaced.push_back(s.name);
            return false;
        }
        // Turn: world side w (S, E, N, W) gets stamp side (w - turns) & 3, E and W swapped when mirrored.
        double access[4];
        for (int w = 0; w < 4; ++w) {
            double sum = 0;
            int n = 0;
            for (double t = 0; t <= e + 1e-9; t += 2.0) {
                double px = 0, pz = 0;
                switch (w) {
                case 0: px = bx + t; pz = bz - bring; break;
                case 1: px = bx + e + bring; pz = bz + t; break;
                case 2: px = bx + t; pz = bz + e + bring; break;
                default: px = bx - bring; pz = bz + t; break;
                }
                sum += std::fabs(g.at(px, pz) - bbase);
                ++n;
            }
            access[w] = std::exp(-sum / n / 2.0);
        }
        double best_fit = -std::numeric_limits<double>::max();
        std::uint8_t turns = 0;
        bool mirror = false;
        for (int mi = 0; mi < 2; ++mi) {
            for (int t = 0; t < 4; ++t) {
                double fit = rng.next_double() * 0.01;
                for (int w = 0; w < 4; ++w) {
                    int side = (w - t + 4) & 3;
                    if (mi == 1 && (side & 1) == 1) side ^= 2;
                    fit += open[static_cast<std::size_t>(side)] * access[w];
                }
                if (fit > best_fit) { best_fit = fit; turns = static_cast<std::uint8_t>(t); mirror = mi == 1; }
            }
        }
        if (target != nullptr && target->turns >= 0) {
            turns = static_cast<std::uint8_t>(target->turns);
            mirror = false;
        }
        TerrainPlacement tp;
        tp.stamp = m;
        tp.x_cells = static_cast<std::int32_t>(std::llround(bx / kCellM));
        tp.z_cells = static_cast<std::int32_t>(std::llround(bz / kCellM));
        tp.base_cm = static_cast<std::int32_t>(std::llround(bbase * 100.0));
        tp.ring_mm = static_cast<std::int32_t>(std::llround(bring * 1000.0));
        tp.turns = turns;
        tp.mirror = mirror;
        r->placements.push_back(tp);
        reserved.add(Rect{bx - bring, bz - bring, bx + e + bring, bz + e + bring});
        if (pick.required) {
            if (pick.rule != nullptr) standing.push_back({bx + e / 2.0, bz + e / 2.0, pick.rule, m});
            ++report->required_placed;
        }
        return true;
    };
    if (p.group.has_value() && !place_group(*p.group, lib, size_x, size_z, grid, &rng, &reserved, r, report,
            [&](std::uint32_t stamp, double x, double z, int turns) {
                const Target target{x, z, p.group->tolerance_m, turns};
                return place(Pick{stamp, nullptr, true}, &target);
            })) {
        // No room for it on this ground: the attempt is turned down as short of
        // its required stamps, so the rest is not worth placing.
        report->placed = static_cast<std::int32_t>(r->placements.size());
        return true;
    }
    for (const Pick& pick : picks) place(pick, nullptr);
    report->placed = static_cast<std::int32_t>(r->placements.size());
    return true;
}

bool place_fixed_stamps(TerrainRecipe* r, const TerrainLibrary& lib, const LayoutParams& p,
    const std::vector<FixedPlacement>& fixed, LayoutReport* report, std::string* error, const BiomeFields* fields) {
    *report = LayoutReport{};
    r->placements.clear();
    const double tan_ring = std::tan(p.ring_slope_deg * 3.14159265358979323846 / 180.0);
    r->ring_tan_q16 = static_cast<std::int64_t>(std::llround(tan_ring * 65536.0));
    BiomeFields own;
    if (r->program.active() && fields == nullptr) {
        if (!build_biome_fields(*r, builtin_modules(), &own, error)) return false;
        fields = &own;
    }
    if (!r->program.active()) fields = nullptr;
    std::vector<std::int32_t> terrace;
    if (!build_terrace_mm(*r, lib, &terrace, error, fields)) {
        return false;
    }
    const GroundSampler g{&terrace, r->cells_x + 1, r->cells_z + 1};
    const double size_x = r->cells_x * kCellM, size_z = r->cells_z * kCellM;
    CliffLattice cliffs;
    cliffs.build(g, size_x, size_z, p, fields);
    std::vector<Rect> claims;
    if (p.center_clear_m > 0.0) {
        claims.push_back(Rect{size_x / 2.0 - p.center_clear_m, size_z / 2.0 - p.center_clear_m,
            size_x / 2.0 + p.center_clear_m, size_z / 2.0 + p.center_clear_m});
    }
    report->picked = static_cast<std::int32_t>(fixed.size());
    for (std::size_t k = 0; k < fixed.size(); ++k) {
        const FixedPlacement& f = fixed[k];
        const auto refuse = [&](const std::string& why) {
            *error = "placement " + std::to_string(k) + " (" +
                (f.stamp < lib.stamps.size() ? lib.stamps[f.stamp].name : std::string("?")) + "): " + why;
            return false;
        };
        if (f.stamp >= lib.stamps.size() || lib.stamps[f.stamp].cells_x != lib.stamps[f.stamp].cells_z) {
            return refuse("names a missing or non-square stamp");
        }
        if (f.turns > 3u) return refuse("turns must be 0..3");
        const StampAsset& s = lib.stamps[f.stamp];
        const double e = s.cells_x * kCellM;
        const double x = f.x_cells * kCellM, z = f.z_cells * kCellM;
        if (f.x_cells < 0 || f.z_cells < 0 || f.x_cells + s.cells_x > r->cells_x || f.z_cells + s.cells_z > r->cells_z) {
            return refuse("its footprint leaves the map");
        }
        double lowest = 0;
        for (const std::int16_t v : s.cm) lowest = std::min(lowest, v / 100.0);
        const double a = p.around_m;
        double lo = std::numeric_limits<double>::max(), hi = -lo;
        for (double t = -a; t <= e + a + 1e-9; t += 2.0) {
            for (const double h : {g.at(x + t, z - a), g.at(x + t, z + e + a), g.at(x - a, z + t), g.at(x + e + a, z + t)}) {
                lo = std::min(lo, h);
                hi = std::max(hi, h);
            }
        }
        const double min_base = p.min_floor_m - lowest;
        const double base = f.has_base ? f.base_cm / 100.0 : stamp_base_m(r->terrace, p, (lo + hi) / 2.0, min_base);
        if (base < min_base) return refuse("its base leaves the stamp's lowest point under the floor");
        const double delta = std::max(hi - base, base - lo);
        const double ring = std::max(p.min_ring_m, delta / tan_ring + 1.0);
        if (ring > p.max_ring_m) {
            return refuse("needs a " + std::to_string(ring) + " m ring to meet the ground; max_ring is " +
                std::to_string(p.max_ring_m) + " m (move it, or give it a base)");
        }
        const Rect claim{x - ring, z - ring, x + e + ring, z + e + ring};
        for (const Rect& other : claims) {
            if (claim.overlaps(other)) return refuse("its ring overlaps another placement or the centre clearance");
        }
        if (cliffs.crosses(claim)) return refuse("its ring crosses a cliff");
        claims.push_back(claim);
        TerrainPlacement tp;
        tp.stamp = f.stamp;
        tp.x_cells = f.x_cells;
        tp.z_cells = f.z_cells;
        tp.base_cm = static_cast<std::int32_t>(std::llround(base * 100.0));
        tp.ring_mm = static_cast<std::int32_t>(std::llround(ring * 1000.0));
        tp.turns = f.turns;
        tp.mirror = f.mirror;
        r->placements.push_back(tp);
    }
    report->placed = static_cast<std::int32_t>(r->placements.size());
    return true;
}

}  // namespace network_example::game_server::terrain
