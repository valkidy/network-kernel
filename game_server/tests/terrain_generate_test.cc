// Server-side terrain generation (implementation plan P2.1-P2.5): layout
// invariants, the navmesh bake and checks on synthetic ground, the prototype's
// seeds 1-3 against Compose Test Map's result (fe57fb3: 1 navmesh island, every
// probe reached, 11-12 of 12 stamps), and the retry / fallback ladder.
// Top-down pictures of seeds 1-3 go to bazel's undeclared outputs with
// --test_env=TERRAIN_TEST_DUMP=1.

#include <DetourNavMesh.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_generate.h"
#include "game_server/src/terrain/terrain_recipe.h"
#include "game_server/tests/terrain_test_data.h"

namespace {

namespace terrain = network_example::game_server::terrain;

// ---------------------------------------------------------------- pictures

void png_rgb(const std::string& path, int w, int h, const std::vector<std::uint8_t>& rgb) {
    // Stored (uncompressed) deflate blocks: no zlib needed.
    std::vector<std::uint8_t> raw;
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + static_cast<std::ptrdiff_t>(y) * w * 3, rgb.begin() + static_cast<std::ptrdiff_t>(y + 1) * w * 3);
    }
    std::vector<std::uint8_t> z{0x78, 0x01};
    for (std::size_t off = 0; off < raw.size() || off == 0;) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - off);
        z.push_back(off + n >= raw.size() ? 1 : 0);
        z.push_back(static_cast<std::uint8_t>(n)); z.push_back(static_cast<std::uint8_t>(n >> 8));
        z.push_back(static_cast<std::uint8_t>(~n)); z.push_back(static_cast<std::uint8_t>((~n) >> 8));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(off), raw.begin() + static_cast<std::ptrdiff_t>(off + n));
        off += n;
        if (n == 0) break;
    }
    std::uint32_t s1 = 1, s2 = 0;
    for (std::uint8_t b : raw) { s1 = (s1 + b) % 65521; s2 = (s2 + s1) % 65521; }
    const std::uint32_t ad = (s2 << 16) | s1;
    for (int k = 3; k >= 0; --k) z.push_back(static_cast<std::uint8_t>(ad >> (8 * k)));
    auto crc = [](const std::vector<std::uint8_t>& d) {
        std::uint32_t c = 0xFFFFFFFFu;
        for (std::uint8_t b : d) { c ^= b; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; }
        return c ^ 0xFFFFFFFFu;
    };
    std::vector<std::uint8_t> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    auto chunk = [&](const char* type, const std::vector<std::uint8_t>& d) {
        for (int k = 3; k >= 0; --k) out.push_back(static_cast<std::uint8_t>(d.size() >> (8 * k)));
        std::vector<std::uint8_t> td(type, type + 4);
        td.insert(td.end(), d.begin(), d.end());
        out.insert(out.end(), td.begin(), td.end());
        const std::uint32_t c = crc(td);
        for (int k = 3; k >= 0; --k) out.push_back(static_cast<std::uint8_t>(c >> (8 * k)));
    };
    std::vector<std::uint8_t> ihdr;
    for (std::uint32_t v : {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h)})
        for (int k = 3; k >= 0; --k) ihdr.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f != nullptr) { std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); }
}

// 2 px per metre, north up: shaded heights; red = probe not reached; magenta =
// seam break; white = stamp edges.
void picture(const std::string& name, const terrain::HeightGrid& g, const terrain::TerrainRecipe& r,
    const terrain::TerrainLibrary& lib, const terrain::NavCheck& c) {
    // Only on request (--test_env=TERRAIN_TEST_DUMP=1): bazel zips undeclared
    // outputs with `zip`, which the Linux builder container does not have.
    const char* dir = std::getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    if (dir == nullptr || std::getenv("TERRAIN_TEST_DUMP") == nullptr) return;
    const int n = c.probe_nx, W = n * 2, H = static_cast<int>(c.probe_state.size() / n) * 2;
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(W) * H * 3);
    const auto [lo, hi] = std::minmax_element(g.cm.begin(), g.cm.end());
    for (int py = 0; py < H; ++py)
        for (int px = 0; px < W; ++px) {
            const double x = (px + 0.5) / 2, z = (H - 1 - py + 0.5) / 2;
            const int i = std::min(g.samples_x - 2, static_cast<int>(x / 0.3)), j = std::min(g.samples_z - 2, static_cast<int>(z / 0.3));
            const double h = g.at(i, j), dx = g.at(i + 1, j) - h, dz = g.at(i, j + 1) - h;
            double v = 50 + 170.0 * (h - *lo) / std::max(1, *hi - *lo) + std::clamp((dz - dx) * 0.6, -45.0, 45.0);
            std::uint8_t cr = 0, cg = 0, cb = 0;
            const std::uint8_t st = c.probe_state[static_cast<std::size_t>(static_cast<int>(z)) * n + static_cast<int>(x)];
            cr = cg = cb = static_cast<std::uint8_t>(std::clamp(v, 0.0, 255.0));
            if (st == 2) { cr = 230; cg = 50; cb = 40; }
            std::uint8_t* o = &rgb[(static_cast<std::size_t>(py) * W + px) * 3];
            o[0] = cr; o[1] = cg; o[2] = cb;
        }
    auto dot = [&](double x, double z, std::uint8_t r0, std::uint8_t g0, std::uint8_t b0, int rad) {
        for (int dy = -rad; dy <= rad; ++dy)
            for (int dx = -rad; dx <= rad; ++dx) {
                const int px = static_cast<int>(x * 2) + dx, py = H - 1 - static_cast<int>(z * 2) + dy;
                if (px < 0 || py < 0 || px >= W || py >= H) continue;
                std::uint8_t* o = &rgb[(static_cast<std::size_t>(py) * W + px) * 3];
                o[0] = r0; o[1] = g0; o[2] = b0;
            }
    };
    for (const terrain::TerrainPlacement& p : r.placements) {
        const double e = lib.stamps[p.stamp].cells_x * 0.3, x0 = p.x_cells * 0.3, z0 = p.z_cells * 0.3;
        for (double t = 0; t <= e; t += 0.5) {
            dot(x0 + t, z0, 255, 255, 255, 0); dot(x0 + t, z0 + e, 255, 255, 255, 0);
            dot(x0, z0 + t, 255, 255, 255, 0); dot(x0 + e, z0 + t, 255, 255, 255, 0);
        }
    }
    for (std::size_t k = 0; k + 1 < c.seam_failures_xz.size(); k += 2) dot(c.seam_failures_xz[k], c.seam_failures_xz[k + 1], 255, 0, 255, 2);
    png_rgb(std::string(dir) + "/" + name, W, H, rgb);
}

// ---------------------------------------------------------------- cases

terrain::TerrainRecipe prototype_base(const terrain::TerrainLibrary& lib) {
    terrain::TerrainRecipe r = terrain_test::parity_recipe(lib);
    r.placements.clear();
    return r;
}

void layout_invariants() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::TerrainRecipe a = prototype_base(lib), b = a;
    terrain::LayoutParams lp;
    terrain::LayoutReport ra, rb;
    std::string error;
    require(terrain::layout_stamps(&a, lib, lp, &ra, &error));
    require(terrain::layout_stamps(&b, lib, lp, &rb, &error));
    require(a.placements.size() == b.placements.size());
    for (std::size_t k = 0; k < a.placements.size(); ++k) {
        const auto& p = a.placements[k];
        const auto& q = b.placements[k];
        require(p.stamp == q.stamp && p.x_cells == q.x_cells && p.z_cells == q.z_cells && p.base_cm == q.base_cm &&
            p.turns == q.turns && p.mirror == q.mirror && p.ring_mm == q.ring_mm);
        const std::int32_t e = lib.stamps[p.stamp].cells_x;
        require(p.x_cells % terrain::kCellsPerGrid == 0 && p.z_cells % terrain::kCellsPerGrid == 0);
        require(p.x_cells >= terrain::kCellsPerGrid && p.x_cells + e <= a.cells_x - terrain::kCellsPerGrid);
        // A terrace level plus edge_raise (0.3 m): the border stands proud of the ground (issue 18).
        require((p.base_cm - a.terrace.black_mm / 10 - 30) % (a.terrace.level_height_mm / 10) == 0);
        require(p.ring_mm >= 4000 && p.ring_mm <= 24000);
        // Claims never overlap.
        for (std::size_t m = 0; m < k; ++m) {
            const auto& o = a.placements[m];
            const double eo = lib.stamps[o.stamp].cells_x * 0.3, ep = e * 0.3;
            const double px0 = p.x_cells * 0.3 - p.ring_mm / 1000.0, px1 = p.x_cells * 0.3 + ep + p.ring_mm / 1000.0;
            const double pz0 = p.z_cells * 0.3 - p.ring_mm / 1000.0, pz1 = p.z_cells * 0.3 + ep + p.ring_mm / 1000.0;
            const double ox0 = o.x_cells * 0.3 - o.ring_mm / 1000.0, ox1 = o.x_cells * 0.3 + eo + o.ring_mm / 1000.0;
            const double oz0 = o.z_cells * 0.3 - o.ring_mm / 1000.0, oz1 = o.z_cells * 0.3 + eo + o.ring_mm / 1000.0;
            require(!(px1 > ox0 && px0 < ox1 && pz1 > oz0 && pz0 < oz1));
        }
    }
    require(terrain::validate_recipe(a, lib, &error));
    terrain::TerrainRecipe c = prototype_base(lib);
    c.seed = 2;
    terrain::LayoutReport rc;
    require(terrain::layout_stamps(&c, lib, lp, &rc, &error));
    bool differs = c.placements.size() != a.placements.size();
    for (std::size_t k = 0; !differs && k < c.placements.size(); ++k) differs = c.placements[k].x_cells != a.placements[k].x_cells || c.placements[k].z_cells != a.placements[k].z_cells;
    require(differs);
    // Openness of the Depression: a round basin, open on every side.
    for (double o : terrain::stamp_openness(lib.stamps[3])) require(o > 0.4);
}

// A 6 m stamp, half the placement grid, lays out like any other: corner on
// the 12 m grid, claims apart, and compose writes its footprint at its base.
void six_metre_stamp_lays_out() {
    terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::HeightGrid six;
    six.samples_x = six.samples_z = 21;
    six.cm.assign(21 * 21, 0);
    terrain::StampAsset s;
    std::string error;
    require(terrain::parse_stamp(terrain::write_nkhf(six, 1), "six", &s, &error));
    const std::uint32_t id = static_cast<std::uint32_t>(lib.stamps.size());
    lib.stamps.push_back(s);
    terrain::TerrainRecipe r = prototype_base(lib);
    terrain::LayoutParams lp;
    lp.stamp_count = 0;
    lp.required.push_back({id, 4, 30.0});
    terrain::LayoutReport report;
    require(terrain::layout_stamps(&r, lib, lp, &report, &error));
    int placed = 0;
    for (const terrain::TerrainPlacement& p : r.placements) {
        if (p.stamp != id) continue;
        ++placed;
        require(p.x_cells % terrain::kCellsPerGrid == 0 && p.z_cells % terrain::kCellsPerGrid == 0);
        require(p.x_cells >= terrain::kCellsPerGrid && p.x_cells + 20 <= r.cells_x - terrain::kCellsPerGrid);
    }
    std::printf("six metre stamp: %d of 4 placed\n", placed);
    require(placed == 4);
    require(terrain::validate_recipe(r, lib, &error));
    terrain::HeightGrid out;
    require(terrain::compose(r, lib, &out, &error));
    for (const terrain::TerrainPlacement& p : r.placements) {
        if (p.stamp != id) continue;
        for (int v = 0; v <= 20; v += 5)
            for (int u = 0; u <= 20; u += 5) require(out.at(p.x_cells + u, p.z_cells + v) == p.base_cm);
    }
}

// `near`: a required stamp measured from another stands within [min, max] of
// it (centre to centre), and the pair's apart gives way (issue 5).
void a_near_stamp_stands_in_its_band() {
    terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::HeightGrid six;
    six.samples_x = six.samples_z = 21;
    six.cm.assign(21 * 21, 0);
    terrain::StampAsset s;
    std::string error;
    require(terrain::parse_stamp(terrain::write_nkhf(six, 1), "anchor", &s, &error));
    const std::uint32_t anchor = static_cast<std::uint32_t>(lib.stamps.size());
    lib.stamps.push_back(s);
    require(terrain::parse_stamp(terrain::write_nkhf(six, 1), "follower", &s, &error));
    const std::uint32_t follower = static_cast<std::uint32_t>(lib.stamps.size());
    lib.stamps.push_back(s);
    const auto centre = [](const terrain::TerrainPlacement& p, double* x, double* z) {
        *x = (p.x_cells + 10) * terrain::kCellMm / 1000.0;
        *z = (p.z_cells + 10) * terrain::kCellMm / 1000.0;
    };
    for (int seed = 1; seed <= 6; ++seed) {
        terrain::TerrainRecipe r = prototype_base(lib);
        r.seed = seed;
        terrain::LayoutParams lp;
        lp.stamp_count = 0;
        // Listed first, placed last; an apart of 60 the near band overrides
        // (one follower: two would also keep 60 m from each other).
        terrain::RequiredStamp near{follower, 1, 60.0};
        near.near_stamp = anchor;
        near.near_min_m = 20.0;
        near.near_max_m = 40.0;
        lp.required.push_back(near);
        lp.required.push_back({anchor, 1, 10.0});
        terrain::LayoutReport report;
        require(terrain::layout_stamps(&r, lib, lp, &report, &error));
        if (report.required_placed != 2) std::fprintf(stderr, "seed %d: placed %d, near refused %d\n", seed, report.required_placed, report.rejected_near);
        require(report.required_placed == 2);
        double ax = 0, az = 0;
        for (const terrain::TerrainPlacement& p : r.placements)
            if (p.stamp == anchor) centre(p, &ax, &az);
        int followers = 0;
        for (const terrain::TerrainPlacement& p : r.placements) {
            if (p.stamp != follower) continue;
            ++followers;
            double x = 0, z = 0;
            centre(p, &x, &z);
            const double d = std::hypot(x - ax, z - az);
            require(d >= 20.0 && d <= 40.0);
        }
        require(followers == 1);
    }
    std::printf("near stamp: in band on 6 seeds\n");
}

// `group`: stamps placed as one figure. Whatever its shape, each stands within
// the tolerance of where the figure, turned and moved as a whole, puts it; in
// the points' order; turned to what it faces; and all of it or none.
void a_group_stands_as_one_figure() {
    terrain::TerrainLibrary lib = terrain_test::load_library();
    std::string error;
    const auto square = [&](int cells) {
        terrain::HeightGrid h;
        h.samples_x = h.samples_z = cells + 1;
        h.cm.assign(static_cast<std::size_t>(cells + 1) * (cells + 1), 0);
        terrain::StampAsset s;
        require(terrain::parse_stamp(terrain::write_nkhf(h, 1), "square", &s, &error));
        lib.stamps.push_back(s);
        return static_cast<std::uint32_t>(lib.stamps.size() - 1);
    };
    const std::uint32_t small = square(20), large = square(80);
    using Points = std::vector<terrain::LayoutGroup::Point>;
    const Points diamond{{"in", small, 0, 0, 4}, {"mid", small, 0, 46}, {"left", small, -42, 46}, {"right", small, 42, 46}, {"out", large, 0, 92}};
    const Points bent{{"far", large, 90, 30}, {"near", small, 0, 0, 0}, {"mid", small, 40, -10}};
    int mirrored = 0, straight = 0;
    for (const Points& points : {diamond, bent}) {
        for (int seed = 1; seed <= 12; ++seed) {
            terrain::TerrainRecipe r = prototype_base(lib);
            r.seed = seed;
            terrain::LayoutParams lp;
            lp.stamp_count = 2;                  // drawn ones still come, after it
            lp.stamp_pool = {small};
            lp.group.emplace();
            lp.group->points = points;
            lp.group->turn_jitter_deg = 20.0;
            lp.group->mirror = true;
            terrain::LayoutReport report;
            require(terrain::layout_stamps(&r, lib, lp, &report, &error));
            const std::size_t n = points.size();
            require(report.required == static_cast<int>(n) && report.required_placed == report.required);
            require(report.group_points.size() == n && r.placements.size() >= n);
            const auto& at = report.group_points;
            for (std::size_t i = 0; i < n; ++i) {
                require(r.placements[i].stamp == points[i].stamp);
                const double half = lib.stamps[points[i].stamp].cells_x * 0.15;
                require(std::fabs(r.placements[i].x_cells * 0.3 + half - r.cells_x * 0.15 - at[i].x) < 0.01);
                require(std::fabs(r.placements[i].z_cells * 0.3 + half - r.cells_z * 0.15 - at[i].z) < 0.01);
                for (std::size_t j = 0; j < i; ++j) {
                    const double want = std::hypot(points[i].x_m - points[j].x_m, points[i].z_m - points[j].z_m);
                    require(std::fabs(std::hypot(at[i].x - at[j].x, at[i].z - at[j].z) - want) <= 10.0);
                }
                if (points[i].facing < 0) continue;
                // Its +z, on the map: local side N is world side (N + turns) & 3 of S, E, N, W.
                const auto& to = at[static_cast<std::size_t>(points[i].facing)];
                const int side = (2 + r.placements[i].turns) & 3;
                const double nx = side == 1 ? 1 : side == 3 ? -1 : 0, nz = side == 2 ? 1 : side == 0 ? -1 : 0;
                const double dx = to.x - at[i].x, dz = to.z - at[i].z;
                require(!r.placements[i].mirror && (nx * dx + nz * dz) / std::hypot(dx, dz) > 0.6);
            }
            // The turn from point 1 round to point 2 flips with the figure.
            const auto cross = [](double ax, double az, double bx, double bz) { return ax * bz - az * bx; };
            const double drawn = cross(at[1].x - at[0].x, at[1].z - at[0].z, at[2].x - at[0].x, at[2].z - at[0].z);
            const double asked = cross(points[1].x_m - points[0].x_m, points[1].z_m - points[0].z_m,
                points[2].x_m - points[0].x_m, points[2].z_m - points[0].z_m);
            ++(drawn * asked < 0 ? mirrored : straight);
        }
    }
    require(mirrored >= 4 && straight >= 4);

    // One more than the map holds: nothing of it is left standing.
    terrain::TerrainRecipe r = prototype_base(lib);
    terrain::LayoutParams lp;
    lp.group.emplace();
    lp.group->points = diamond;
    lp.group->points.push_back({"off", small, 0, 400});
    terrain::LayoutReport report;
    require(terrain::layout_stamps(&r, lib, lp, &report, &error));
    require(r.placements.empty() && report.required == 6 && report.required_placed == 0 && report.unplaced.size() == 1);
    std::printf("group: two shapes on 12 seeds each, %d mirrored; one too long left out whole\n", mirrored);
}

terrain::HeightGrid synthetic(int cells, int (*cm)(int i, int j)) {
    terrain::HeightGrid g;
    g.samples_x = g.samples_z = cells + 1;
    for (int j = 0; j <= cells; ++j)
        for (int i = 0; i <= cells; ++i) g.cm.push_back(static_cast<std::int16_t>(cm(i, j)));
    return g;
}

int flat(int, int) { return 2000; }
int wall(int i, int) { return i < 160 ? 2000 : 2500; }                      // a 5 m cliff at 48 m
int riser(int i, int) {                                                       // 1.2 m over 2.26 m (28 deg)
    const double x = i * 0.3 - 48.0;
    return 2000 + static_cast<int>(std::lround(120.0 * std::clamp(x / 2.26 + 0.5, 0.0, 1.0)));
}

terrain::NavCheck nav_on(const terrain::HeightGrid& g) {
    terrain::NavBakeStats st;
    std::string error;
    dtNavMesh* nav = terrain::bake_terrain_navmesh(g, terrain::NavBakeParams{}, &st, &error);
    if (nav == nullptr) std::fprintf(stderr, "%s\n", error.c_str());
    require(nav != nullptr);
    terrain::TerrainRecipe r;
    r.cells_x = g.samples_x - 1;
    r.cells_z = g.samples_z - 1;
    terrain::NavCheck c;
    require(terrain::check_terrain_navmesh(*nav, g, r, terrain::TerrainLibrary{}, &c, &error));
    dtFreeNavMesh(nav);
    return c;
}

void navmesh_on_synthetic_ground() {
    const terrain::NavCheck f = nav_on(synthetic(320, flat));     // 96 m: four tiles meeting at the centre
    std::printf("flat: islands %u, reach %u/%u\n", f.islands, f.probes_reached, f.probes_on_mesh);
    require(f.islands == 1 && f.probes_reached == f.probes_on_mesh && f.probes_on_mesh > 8000);
    const terrain::NavCheck w = nav_on(synthetic(320, wall));
    std::printf("wall: islands %u, reach %u/%u\n", w.islands, w.probes_reached, w.probes_on_mesh);
    require(w.islands == 2);
    const terrain::NavCheck s = nav_on(synthetic(320, riser));
    std::printf("riser: islands %u, reach %u/%u\n", s.islands, s.probes_reached, s.probes_on_mesh);
    require(s.islands == 1 && s.probes_reached == s.probes_on_mesh);
}

// The prototype's stamps and ground, seeds 1-10, with the real accept rules and
// retries: every seed must end in an accepted map that meets Compose Test Map's
// bar (fe57fb3: 11-12 of 12 stamps, one island, every probe reached, no seam
// break). The layout draws from its own PRNG, so seed N is not Unity's seed N;
// the first-try pass rate is reported.
void prototype_seeds() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    int first_try = 0, attempts = 0, single_island = 0;
    for (std::int32_t seed = 1; seed <= 10; ++seed) {
        terrain::GenerateRequest req;
        req.base = prototype_base(lib);
        req.seed = seed;
        req.accept.min_placed = 11;
        terrain::GenerateResult res;
        std::string error;
        if (!terrain::generate_terrain(req, lib, &res, &error)) std::fprintf(stderr, "seed %d: %s\n", seed, error.c_str());
        for (const auto& a : res.attempts) std::printf("seed %2d: %s\n", seed, terrain::format_attempt(a, lib).c_str());
        require(res.outcome == terrain::GenerateOutcome::kGenerated);
        const terrain::AttemptReport& a = res.attempts.back();
        // The accept rules: >= 99.5% reach and <= 400 m2 unreachable (a stray
        // ledge may be its own little island), no seam break, 11+ stamps.
        require(a.accepted && a.layout.placed >= 11 && a.check.seams_failed == 0);
        require(a.check.reach_fraction() >= 0.995 && a.check.unreachable_area_m2 <= 400.0);
        first_try += res.attempts.size() == 1;
        attempts += static_cast<int>(res.attempts.size());
        single_island += a.check.islands == 1;
        if (seed <= 3) picture("seed" + std::to_string(seed) + ".png", res.heights, res.recipe, lib, a.check);
        dtFreeNavMesh(res.navmesh);
    }
    std::printf("prototype seeds 1-10: all accepted; %d/10 on the first layout, %d layouts in all, %d/10 with a single island\n",
        first_try, attempts, single_island);
}

void retry_then_fallback() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = prototype_base(lib);
    req.max_retries = 2;
    req.layout.stamp_count = 30;                  // far more than fit
    req.min_stamp_count = 20;                     // still too many
    req.fallback = terrain_test::parity_recipe(lib);
    req.fallback_hash = 0x1463eb70b65fa735ull;    // terrain_unity_parity_test's golden hash
    terrain::GenerateResult res;
    std::string error;
    require(terrain::generate_terrain(req, lib, &res, &error));
    for (const auto& a : res.attempts) std::printf("  %s\n", terrain::format_attempt(a, lib).c_str());
    require(res.outcome == terrain::GenerateOutcome::kFallback);
    require(res.attempts.size() == 5);            // 2 retry + 2 relax + fallback
    require(res.attempts[0].seed == 1 && res.attempts[1].seed != 1);
    require(res.hash == 0x1463eb70b65fa735ull);
    dtFreeNavMesh(res.navmesh);
    // A fallback that no longer composes to its recorded hash is refused.
    req.fallback_hash ^= 1;
    terrain::GenerateResult bad;
    require(!terrain::generate_terrain(req, lib, &bad, &error));
    require(bad.outcome == terrain::GenerateOutcome::kFailed);
    require(bad.attempts.back().reason.find("recorded") != std::string::npos);
    std::printf("fallback refused: %s\n", error.c_str());
}

// per_map_limits as a content check: an attempt it turns down is retried like
// any other, and a fallback it turns down is refused.
void content_check_retries() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = prototype_base(lib);
    req.seed = 1;
    req.accept.min_placed = 11;
    int calls = 0;
    req.content_check = [&](const terrain::TerrainRecipe& r, const terrain::HeightGrid&) -> std::string {
        ++calls;
        return r.seed == 1 ? "needs 3 of template 99" : "";
    };
    terrain::GenerateResult res;
    std::string error;
    require(terrain::generate_terrain(req, lib, &res, &error));
    for (const auto& a : res.attempts) std::printf("  %s\n", terrain::format_attempt(a, lib).c_str());
    // Seed 1 passes the terrain checks (prototype_seeds) and is turned down by
    // the content check alone; the next layout is accepted.
    require(res.attempts.size() >= 2 && !res.attempts[0].accepted);
    require(res.attempts[0].reason.rfind("limits: needs 3 of template 99", 0) == 0);
    require(res.recipe.seed != 1 && calls >= 2);
    dtFreeNavMesh(res.navmesh);

    terrain::GenerateRequest all = req;
    all.max_retries = 1;
    all.min_stamp_count = 0;
    all.fallback = terrain_test::parity_recipe(lib);
    all.fallback_hash = 0x1463eb70b65fa735ull;
    all.content_check = [](const terrain::TerrainRecipe&, const terrain::HeightGrid&) { return std::string("never"); };
    terrain::GenerateResult none;
    require(!terrain::generate_terrain(all, lib, &none, &error));
    require(none.attempts.back().stage == "fallback" && none.attempts.back().reason == "limits: never; ");
    std::printf("content check: retried past a turned-down layout; refused the fallback too\n");
}

// The ground tier's control flow, with rules no ground can meet: each ground
// gets one layout, then one check alone, then the next ground.
void ground_tiers_leave_a_failing_ground() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = prototype_base(lib);
    req.accept.min_reach_fraction = 1.01;          // impossible
    req.max_grounds = 3;
    req.stamp_retries_per_ground = 2;
    std::vector<std::int32_t> asked;
    req.next_ground = [&](std::int32_t g, terrain::TerrainRecipe*, terrain::TerrainLibrary*, std::string*) {
        asked.push_back(g);
        return true;
    };
    terrain::GenerateResult res;
    std::string error;
    require(!terrain::generate_terrain(req, lib, &res, &error));
    require(asked == std::vector<std::int32_t>({1, 2}));
    require(res.attempts.size() == 6);
    for (std::size_t i = 0; i < 6; i += 2) {
        require(res.attempts[i].stage == "retry" && res.attempts[i + 1].stage == "ground");
        require(res.attempts[i].ground == static_cast<std::int32_t>(i / 2) && !res.attempts[i + 1].accepted);
    }
    // Stamps that do not fit are not the ground's fault: no check alone, and
    // every layout of both stages is tried on each ground.
    terrain::GenerateRequest crowded = req;
    crowded.accept = terrain::AcceptRules{};
    crowded.layout.stamp_count = 30;
    crowded.min_stamp_count = 20;
    asked.clear();
    terrain::GenerateResult res2;
    require(!terrain::generate_terrain(crowded, lib, &res2, &error));
    require(res2.attempts.size() == 3 * 4);       // 3 grounds x (2 retry + 2 relax)
    for (const auto& a : res2.attempts) require(a.stage != "ground");
    // Without a ground source the single ground keeps max_retries per stage.
    terrain::GenerateRequest single = crowded;
    single.next_ground = nullptr;
    single.max_retries = 3;
    terrain::GenerateResult res3;
    require(!terrain::generate_terrain(single, lib, &res3, &error));
    require(res3.attempts.size() == 6);
    std::printf("ground tiers: failing grounds left after one layout; crowded stamps never blamed on the ground\n");
}

// A ground 0 no stamp fits on (pillars: one 3 m square up 18 levels in every
// 12 m -- still one walkable island once the risers are rebuilt, so this is
// the stamps' tier, not the ground check), and the prototype's own ground as
// ground 1: after its stamp_retries_per_ground layouts ground 0 is left and the
// map is made on ground 1, against ground 1's library.
void ground_tiers_recover_on_the_next_ground() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    terrain::GenerateRequest req;
    req.base = prototype_base(lib);
    req.accept.min_placed = 11;
    req.max_grounds = 2;
    req.stamp_retries_per_ground = 2;
    terrain::TerrainLibrary broken = lib;
    terrain::GroundMapAsset& g = broken.ground_maps[req.base.ground_map];
    const bool levels = g.is_levels();
    const int step = levels ? 40 : 10;           // 12 m in samples (0.3 m or 1.2 m)
    for (int j = 0; j < g.samples_z; ++j)
        for (int i = 0; i < g.samples_x; ++i) {
            const bool pillar = (i % step) < step / 4 && (j % step) < step / 4;
            const std::size_t k = static_cast<std::size_t>(j) * g.samples_x + i;
            if (levels) g.levels[k] = static_cast<std::uint8_t>(pillar ? std::min(18, g.level_count - 1) : 0);
            else g.gray[k] = pillar ? 65535 : 0;
        }
    req.next_ground = [&](std::int32_t, terrain::TerrainRecipe*, terrain::TerrainLibrary* out, std::string*) {
        *out = lib;
        return true;
    };
    terrain::GenerateResult res;
    std::string error;
    if (!terrain::generate_terrain(req, broken, &res, &error)) std::fprintf(stderr, "%s\n", error.c_str());
    for (const auto& a : res.attempts) std::printf("  %s\n", terrain::format_attempt(a, broken).c_str());
    require(res.outcome == terrain::GenerateOutcome::kGenerated && res.ground == 1 && res.library.has_value());
    require(res.attempts.size() == 3);
    for (int i = 0; i < 2; ++i) {
        require(res.attempts[i].ground == 0 && res.attempts[i].stage == "retry" && res.attempts[i].layout.placed == 0);
    }
    require(res.attempts[2].ground == 1 && res.attempts[2].accepted);
    require(terrain::terrain_library_hash(*res.library) == terrain::terrain_library_hash(lib));
    require(terrain::terrain_library_hash(*res.library) != terrain::terrain_library_hash(broken));
    dtFreeNavMesh(res.navmesh);
    std::printf("ground tiers: no-site ground left after 2 layouts, map made on ground 1\n");
}

}  // namespace

int main() {
    layout_invariants();
    six_metre_stamp_lays_out();
    a_near_stamp_stands_in_its_band();
    a_group_stands_as_one_figure();
    navmesh_on_synthetic_ground();
    prototype_seeds();
    retry_then_fallback();
    content_check_retries();
    ground_tiers_leave_a_failing_ground();
    ground_tiers_recover_on_the_next_ground();
    std::printf("terrain_generate_test passed\n");
    return 0;
}
