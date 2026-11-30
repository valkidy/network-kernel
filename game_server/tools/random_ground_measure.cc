// Measurement only: how often terrain generation fails when the ground itself
// is random (round 1) instead of the scene's painted NKGL, with the stamp
// layout (round 2) and the accept rules exactly as the catalog sets them.
//
//   bazel run -c opt //game_server:random_ground_measure -- <scene> <mode> <seeds> [wavelength_m]
//       [stamps] [min_stamps] [map_m]
//
// stamps / min_stamps override the layout count and its relax floor (also the
// accept min_placed); map_m mirror-tiles the scene's NKGL to that edge.
//
// Environment switches (big-map measurements, 2026-11-29):
//   BIG_MAP_STATS=1       per-stage times, peak RSS, navmesh tile/poly budget,
//                         collision artifact size vs the kernel limit, Jolt
//                         load and downward rays at the corners and centre
//   RECIPE_OUT=<prefix>   write each accepted recipe to <prefix>_seed<N>.nktr
//   CLIENT_RECIPE=<file>  client path only: rebuild the ground, compose, check
//                         both hashes, artifact, Jolt load, heights copy
//   PATH_SAMPLES=<n>      route queries as PatrolNavigation makes them, n pairs
//                         per distance, across several A* node pool sizes
//
// mode: painted  the scene's own ground (baseline)
//       raw      3-octave integer gradient noise, rescaled to the painted
//                ground's level range
//       shaped   raw + a flat pad at the map centre + small level blobs
//                removed (majority filter on the 1.2 m level grid)
//
// Per seed: (1) the ground alone, no stamps: compose, bake, check; (2) the
// whole server generation (retry / relax, no fallback); (3) on success, the
// level content placement (per_map_limits) and the spawn spot's flatness.

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include <sys/resource.h>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/terrain/terrain_physics.h"
#include "game_server/src/terrain/terrain_recipe.h"
#include <fstream>
#include <iterator>
#include "kernel/public/kernel_types.h"
#include "physics/public/physics_world.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_generate.h"

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

namespace {

double secs_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// Level of a gray value, as gray_to_levels rounds it.
[[maybe_unused]] int level_of(std::uint16_t g, int levels) {
    const std::int64_t full = 65535;
    return static_cast<int>((static_cast<std::int64_t>(g) * levels * 2 + full) / (2 * full));
}
std::uint16_t gray_of_level(int l, int levels) {
    return static_cast<std::uint16_t>(std::min<std::int64_t>(65535, static_cast<std::int64_t>(l) * 65535 / levels));
}

terrain::GroundMapAsset random_ground(int samples_x, int samples_z, int seed, double wavelength_m, int lo_level,
    int hi_level, int levels, bool shaped) {
    terrain::GroundMapAsset g;
    g.name = "random";
    g.samples_x = samples_x;
    g.samples_z = samples_z;
    const std::size_t n = static_cast<std::size_t>(samples_x) * samples_z;
    std::vector<std::int64_t> v(n);
    const std::int64_t w = static_cast<std::int64_t>(wavelength_m * 1000.0);
    std::int64_t mn = INT64_MAX, mx = INT64_MIN;
    for (int j = 0; j < samples_z; ++j)
        for (int i = 0; i < samples_x; ++i) {
            const std::int64_t x = static_cast<std::int64_t>(i) * 1200, z = static_cast<std::int64_t>(j) * 1200;
            const std::int64_t s = 4 * terrain::gradient_noise_q16(x, z, w, seed * 7 + 11) +
                2 * terrain::gradient_noise_q16(x, z, w / 2, seed * 7 + 12) +
                terrain::gradient_noise_q16(x, z, w / 4, seed * 7 + 13);
            v[static_cast<std::size_t>(j) * samples_x + i] = s;
            mn = std::min(mn, s);
            mx = std::max(mx, s);
        }
    const std::int64_t glo = gray_of_level(lo_level, levels), ghi = gray_of_level(hi_level, levels);
    g.gray.resize(n);
    for (std::size_t k = 0; k < n; ++k)
        g.gray[k] = static_cast<std::uint16_t>(glo + (v[k] - mn) * (ghi - glo) / std::max<std::int64_t>(1, mx - mn));
    if (!shaped) return g;

    // Centre pad on the continuous gray: flat out to 12 m, blended back to
    // the noise by 36 m (a ramp, never a step).
    const double cx = (samples_x - 1) / 2.0, cz = (samples_z - 1) / 2.0;
    const std::int64_t centre_gray = g.gray[static_cast<std::size_t>(std::lround(cz)) * samples_x + std::lround(cx)];
    for (int j = 0; j < samples_z; ++j)
        for (int i = 0; i < samples_x; ++i) {
            const double d = std::hypot(i - cx, j - cz) * 1.2;
            const double w = d <= 12.0 ? 1.0 : d >= 36.0 ? 0.0 : (36.0 - d) / 24.0;
            auto& v = g.gray[static_cast<std::size_t>(j) * samples_x + i];
            v = static_cast<std::uint16_t>(std::lround(v + (centre_gray - v) * w));
        }
    // Levels on the 0.3 m grid, then a 5x5 majority filter twice: removes
    // level blobs and slivers under ~1 m.
    terrain::GroundMapAsset L = terrain::ground_levels_from_gray(g, levels);
    const int nx = L.samples_x, nz = L.samples_z;
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<std::uint8_t> out = L.levels;
        for (int j = 2; j + 2 < nz; ++j)
            for (int i = 2; i + 2 < nx; ++i) {
                int c[256] = {0};
                int best = L.levels[static_cast<std::size_t>(j) * nx + i], bc = 0;
                for (int dj = -2; dj <= 2; ++dj)
                    for (int di = -2; di <= 2; ++di) {
                        const int l = L.levels[static_cast<std::size_t>(j + dj) * nx + i + di];
                        if (++c[l] > bc) { bc = c[l]; best = l; }
                    }
                if (bc >= 13) out[static_cast<std::size_t>(j) * nx + i] = static_cast<std::uint8_t>(best);
            }
        L.levels = out;
    }
    L.name = "random";
    return L;
}

struct GroundCheck {
    bool pass = false;
    terrain::NavCheck check;
};

GroundCheck ground_alone(const terrain::TerrainRecipe& base, const terrain::TerrainLibrary& lib, int seed,
    const terrain::AcceptRules& rules) {
    GroundCheck out;
    terrain::TerrainRecipe r = base;
    r.seed = seed;
    r.placements.clear();
    terrain::HeightGrid h;
    std::string e;
    if (!terrain::compose(r, lib, &h, &e)) { std::fprintf(stderr, "compose: %s\n", e.c_str()); std::exit(1); }
    terrain::NavBakeStats st;
    dtNavMesh* mesh = terrain::bake_terrain_navmesh(h, terrain::NavBakeParams{}, &st, &e);
    if (mesh == nullptr) { std::fprintf(stderr, "bake: %s\n", e.c_str()); std::exit(1); }
    if (!terrain::check_terrain_navmesh(*mesh, h, r, lib, &out.check, &e)) { std::fprintf(stderr, "check: %s\n", e.c_str()); std::exit(1); }
    dtFreeNavMesh(mesh);
    const auto& c = out.check;
    out.pass = c.reach_fraction() >= rules.min_reach_fraction && c.unreachable_area_m2 <= rules.max_unreachable_m2 &&
        c.seams_failed <= rules.max_seam_failures;
    return out;
}

// Height range (m) within 4 m of the map centre: the player spawns at (0, 0).
double centre_range_m(const terrain::HeightGrid& h) {
    const int ci = (h.samples_x - 1) / 2, cj = (h.samples_z - 1) / 2;
    int lo = 1 << 20, hi = -(1 << 20);
    for (int dj = -13; dj <= 13; ++dj)
        for (int di = -13; di <= 13; ++di) {
            if (di * di + dj * dj > 13 * 13) continue;
            const int v = h.at(ci + di, cj + dj);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    return (hi - lo) / 100.0;
}

// Peak resident set so far, MB (macOS ru_maxrss is bytes).
double peak_rss_mb() {
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
#ifdef __APPLE__
    return u.ru_maxrss / 1048576.0;
#else
    return u.ru_maxrss / 1024.0;
#endif
}

// Phase 1 smoke for big maps: navmesh tile/poly budget, the collision
// artifact's size against the kernel limit, loading it into Jolt, and
// downward rays at the four corners and the centre against the grid.
void big_map_stats(const terrain::HeightGrid& h, const dtNavMesh& nav) {
    const dtNavMeshParams* np = nav.getParams();
    int used = 0, max_polys = 0, at_cap = 0;
    for (int i = 0; i < nav.getMaxTiles(); ++i) {
        const dtMeshTile* t = nav.getTile(i);
        if (t == nullptr || t->header == nullptr) continue;
        ++used;
        max_polys = std::max(max_polys, t->header->polyCount);
        if (t->header->polyCount >= np->maxPolys) ++at_cap;
    }
    std::printf("    navmesh: %d tiles used of maxTiles %d, polys per tile max %d of cap %d (%.0f%%), tiles at cap %d\n",
        used, np->maxTiles, max_polys, np->maxPolys, 100.0 * max_polys / np->maxPolys, at_cap);
    std::vector<std::uint8_t> artifact;
    terrain::TerrainArtifactStats st;
    std::string e;
    auto t0 = std::chrono::steady_clock::now();
    if (!terrain::build_static_scene_artifact(h, terrain::TerrainArtifactOptions{}, &artifact, &st, &e)) {
        std::printf("    artifact: BUILD FAILED %s\n", e.c_str());
        return;
    }
    const double build_s = secs_since(t0);
    std::printf("    artifact: %.1f MB, %u tiles, %.1f s, %s kernel limit %u MB | peak RSS %.0f MB\n",
        artifact.size() / 1048576.0, st.tiles, build_s,
        artifact.size() <= KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES ? "within" : "OVER",
        KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES >> 20, peak_rss_mb());
    network_example::physics::PhysicsWorld world;
    network_example::physics::CollisionObjectIdentity id;
    id.collider_id = 1;
    id.scene_id = 1;
    id.kind = network_example::physics::CollisionObjectKind::kTerrain;
    id.layer = network_example::physics::CollisionLayer::kTerrain;
    t0 = std::chrono::steady_clock::now();
    const bool loaded = world.valid() && world.load_static_scene(artifact, id, &e);
    std::printf("    jolt load: %s in %.1f s | peak RSS %.0f MB\n", loaded ? "ok" : e.c_str(), secs_since(t0), peak_rss_mb());
    if (!loaded) return;
    const float ox = terrain::terrain_world_origin_x(h), oz = terrain::terrain_world_origin_z(h);
    const int last_i = h.samples_x - 1, last_j = h.samples_z - 1;
    struct P { int i, j; const char* name; };
    for (const P p : {P{4, 4, "corner --"}, P{last_i - 4, 4, "corner +-"}, P{4, last_j - 4, "corner -+"},
             P{last_i - 4, last_j - 4, "corner ++"}, P{last_i / 2, last_j / 2, "centre"}}) {
        network_example::physics::RayCastRequest rq;
        rq.origin = {ox + p.i * 0.3f, 500.0f, oz + p.j * 0.3f};
        rq.direction = {0.0f, -1.0f, 0.0f};
        rq.max_distance = 1000.0f;
        network_example::physics::CollisionHit hit;
        const bool ok = world.ray_cast_closest(rq, &hit);
        const float want = h.at(p.i, p.j) / 100.0f;
        std::printf("    ray %-9s (%8.1f, %8.1f): %s y %.3f grid %.3f diff %.3f m subshape %08x\n", p.name, rq.origin.x,
            rq.origin.z, ok ? "hit " : "MISS", ok ? hit.position.y : 0.0f, want, ok ? hit.position.y - want : 0.0f,
            ok ? hit.subshape_id : 0u);
    }
}

// Phase 3: route queries the way PatrolNavigation::find_route_local makes
// them (node pool == path buffer == kMaxPathPolys, straight path 512), for
// start/end pairs at fixed straight-line distances. A route counts only if
// the corridor reaches the end polygon; failures are split by Detour's
// detail flags. 65535 nodes (the dtNodeIndex max) stands in for "no limit".
void path_stats(const dtNavMesh& nav, const terrain::HeightGrid& h, int samples) {
    const float half = (h.samples_x - 1) * 0.3f / 2.0f;
    const dtNavMeshParams* np = nav.getParams();
    std::uint64_t rng = 0x9E3779B97F4A7C15ull;
    auto frand = [&]() { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return static_cast<float>((rng >> 40) & 0xFFFFFF) / 16777216.0f; };
    dtNavMeshQuery* probe = dtAllocNavMeshQuery();
    probe->init(&nav, 2048);
    const dtQueryFilter filter;
    const float ext[3] = {2.0f, 1000.0f, 2.0f};
    struct Pair { dtPolyRef a, b; float pa[3], pb[3]; };
    for (const float d : {50.0f, 100.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 3000.0f}) {
        if (d > half * 2.0f * 1.2f) continue;
        std::vector<Pair> pairs;
        int tries = 0;
        while (static_cast<int>(pairs.size()) < samples && tries++ < samples * 50) {
            const float ax = (frand() * 2 - 1) * half, az = (frand() * 2 - 1) * half, ang = frand() * 6.2831853f;
            const float bx = ax + d * std::cos(ang), bz = az + d * std::sin(ang);
            if (std::fabs(bx) > half - 1 || std::fabs(bz) > half - 1) continue;
            Pair q{};
            const float ca[3] = {ax, 0.0f, az}, cb[3] = {bx, 0.0f, bz};
            if (dtStatusFailed(probe->findNearestPoly(ca, ext, &filter, &q.a, q.pa)) || q.a == 0) continue;
            if (dtStatusFailed(probe->findNearestPoly(cb, ext, &filter, &q.b, q.pb)) || q.b == 0) continue;
            pairs.push_back(q);
        }
        std::printf("    paths d=%4.0f m (%zu pairs):", d, pairs.size());
        for (const int pool : {1024, 4096, 8192, 16384, 32768, 65535}) {
            dtNavMeshQuery* q = dtAllocNavMeshQuery();
            q->init(&nav, pool);
            std::vector<dtPolyRef> path(static_cast<std::size_t>(pool));
            std::vector<float> corners(512 * 3);
            int ok = 0, out_of_nodes = 0, buffer_full = 0, no_reach = 0, straight_full = 0, max_polys = 0;
            std::vector<double> us;
            for (const Pair& pr : pairs) {
                const auto t0 = std::chrono::steady_clock::now();
                int n = 0;
                const dtStatus st = q->findPath(pr.a, pr.b, pr.pa, pr.pb, &filter, path.data(), &n, pool);
                bool good = dtStatusSucceed(st) && n > 0 && path[static_cast<std::size_t>(n - 1)] == pr.b;
                if (good) {
                    int cc = 0;
                    const dtStatus ss = q->findStraightPath(pr.pa, pr.pb, path.data(), n, corners.data(), nullptr, nullptr, &cc, 512);
                    if (dtStatusFailed(ss) || cc < 2) good = false;
                    else if (dtStatusDetail(ss, DT_BUFFER_TOO_SMALL)) ++straight_full;   // find_route_local keeps it, cut at 512
                }
                us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
                max_polys = std::max(max_polys, n);
                if (good) { ++ok; continue; }
                if (dtStatusDetail(st, DT_OUT_OF_NODES)) ++out_of_nodes;
                else if (dtStatusDetail(st, DT_BUFFER_TOO_SMALL)) ++buffer_full;
                else ++no_reach;
            }
            std::sort(us.begin(), us.end());
            double mean = 0;
            for (double v : us) mean += v;
            mean /= std::max<std::size_t>(1, us.size());
            std::printf(" | pool %5d: fail %3zu (nodes %d, buf %d, other %d), straight>512 %d, polys max %d, %.0f us mean %.0f p99",
                pool, pairs.size() - ok, out_of_nodes, buffer_full, no_reach, straight_full, max_polys, mean,
                us.empty() ? 0.0 : us[std::min(us.size() - 1, us.size() * 99 / 100)]);
            dtFreeNavMeshQuery(q);
        }
        std::printf("\n");
        std::fflush(stdout);
    }
    dtFreeNavMeshQuery(probe);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <scene> painted|raw|shaped <seeds> [wavelength_m]\n", argv[0]);
        return 2;
    }
    const std::string scene = argv[1], mode = argv[2];
    const int seeds = std::atoi(argv[3]);
    const double wavelength = argc > 4 ? std::atof(argv[4]) : 96.0;
    // Optional overrides: stamp count, its relax floor (also the accept
    // min_placed), and the map edge in metres (painted ground mirror-tiled).
    const int stamps_override = argc > 5 ? std::atoi(argv[5]) : 0;
    const int min_override = argc > 6 ? std::atoi(argv[6]) : 0;
    const double map_m = argc > 7 ? std::atof(argv[7]) : 0.0;
    gs::GameServerGameplayConfig config =
        gs::load_scene_template_config_from_catalog_file("game_server/gameplay_catalog/gameplay_catalog.yaml", scene);
    gs::TerrainCatalogConfig& tm = config.terrain;

    // The painted ground's level range, as compose sees it (before any resize).
    std::vector<std::int32_t> painted_mm;
    std::string e;
    {
        terrain::TerrainRecipe r = tm.base;
        r.placements.clear();
        if (!terrain::build_terrace_mm(r, tm.library, &painted_mm, &e)) { std::fprintf(stderr, "%s\n", e.c_str()); return 1; }
    }
    if (stamps_override > 0) tm.layout.stamp_count = stamps_override;
    if (min_override > 0) {
        tm.min_stamp_count = min_override < tm.layout.stamp_count ? min_override : 0;
        tm.accept.min_placed = min_override;
    }
    if (map_m > 0) {
        const terrain::GroundMapAsset src = tm.library.ground_maps[tm.base.ground_map];
        if (!src.is_levels()) { std::fprintf(stderr, "resize needs an NKGL ground\n"); return 1; }
        tm.base.cells_x = tm.base.cells_z = static_cast<std::int32_t>(std::lround(map_m * 10.0 / 3.0));
        terrain::GroundMapAsset g;
        g.name = "mirror";
        g.level_count = src.level_count;
        g.samples_x = g.samples_z = tm.base.cells_x + 1;
        const int e0 = src.samples_x - 1;
        auto fold = [&](int k) { k %= 2 * e0; return k > e0 ? 2 * e0 - k : k; };
        for (int j = 0; j < g.samples_z; ++j)
            for (int i = 0; i < g.samples_x; ++i)
                g.levels.push_back(src.levels[static_cast<std::size_t>(fold(j)) * src.samples_x + fold(i)]);
        tm.library.ground_maps = {g};
        tm.base.ground_map = 0;
    }
    const gs::TerrainCatalogConfig& t = config.terrain;
    const terrain::TerrainRecipe& base = t.base;
    const int levels = base.terrace.levels;
    const auto [pmn, pmx] = std::minmax_element(painted_mm.begin(), painted_mm.end());
    const int lo_level = std::max(0, static_cast<int>((*pmn - base.terrace.black_mm) / base.terrace.level_height_mm));
    const int hi_level = std::min(levels, static_cast<int>((*pmx - base.terrace.black_mm) / base.terrace.level_height_mm));
    const int gx = base.cells_x / terrain::kCellsPerGroundSample + 1, gz = base.cells_z / terrain::kCellsPerGroundSample + 1;
    std::printf("scene %s mode %s seeds %d wavelength %.0f m | map %dx%d cells, painted levels %d..%d, stamps %d (min %d), retries %d\n",
        scene.c_str(), mode.c_str(), seeds, wavelength, base.cells_x, base.cells_z, lo_level, hi_level,
        t.layout.stamp_count, t.min_stamp_count, t.max_retries);

    // Client path (G3/G4): one process per run, so peak RSS is the client's.
    // CLIENT_RECIPE=<file> reads a recipe the server run wrote (RECIPE_OUT),
    // rebuilds the random ground from the seed, composes, checks both hashes,
    // builds the collision artifact, loads it into Jolt and copies the heights
    // the way GameServer_CopyTerrainHeights hands them to Unity.
    if (const char* path = std::getenv("CLIENT_RECIPE")) {
        const double rss0 = peak_rss_mb();
        std::ifstream f(path, std::ios::binary);
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        terrain::StoredRecipe stored;
        if (!terrain::parse_recipe(bytes, &stored, &e)) { std::fprintf(stderr, "parse: %s\n", e.c_str()); return 1; }
        auto t0 = std::chrono::steady_clock::now();
        terrain::TerrainLibrary lib = t.library;
        if (mode != "painted") lib.ground_maps = {random_ground(gx, gz, stored.recipe.seed, wavelength, lo_level, hi_level, levels, mode == "shaped")};
        const double ground_s = secs_since(t0);
        const double rss_ground = peak_rss_mb();
        const bool lib_ok = terrain::terrain_library_hash(lib) == stored.library_hash;
        t0 = std::chrono::steady_clock::now();
        std::vector<std::int32_t> mm;
        if (!terrain::build_terrace_mm(stored.recipe, lib, &mm, &e)) { std::fprintf(stderr, "%s\n", e.c_str()); return 1; }
        const double terrace_s = secs_since(t0);
        const double rss_terrace = peak_rss_mb();
        t0 = std::chrono::steady_clock::now();
        terrain::apply_detail_and_cones(stored.recipe, lib, &mm);
        terrain::HeightGrid h = terrain::mm_to_cm_grid(stored.recipe, mm);
        if (!terrain::write_stamps(stored.recipe, lib, &h, &e)) { std::fprintf(stderr, "%s\n", e.c_str()); return 1; }
        std::vector<std::int32_t>().swap(mm);   // compose() frees it on return
        const double rest_s = secs_since(t0);
        const double rss_compose = peak_rss_mb();
        const bool heights_ok = terrain::height_grid_hash(h) == stored.heights_hash;
        t0 = std::chrono::steady_clock::now();
        std::vector<std::uint8_t> artifact;
        terrain::TerrainArtifactStats st;
        if (!terrain::build_static_scene_artifact(h, terrain::TerrainArtifactOptions{}, &artifact, &st, &e)) { std::fprintf(stderr, "%s\n", e.c_str()); return 1; }
        const double artifact_s = secs_since(t0);
        const double rss_artifact = peak_rss_mb();
        network_example::physics::PhysicsWorld world;
        network_example::physics::CollisionObjectIdentity id;
        id.collider_id = 1;
        id.scene_id = 1;
        id.kind = network_example::physics::CollisionObjectKind::kTerrain;
        id.layer = network_example::physics::CollisionLayer::kTerrain;
        t0 = std::chrono::steady_clock::now();
        const bool loaded = world.valid() && world.load_static_scene(artifact, id, &e);
        const double load_s = secs_since(t0);
        const double rss_load = peak_rss_mb();
        t0 = std::chrono::steady_clock::now();
        std::vector<std::int16_t> unity_copy(h.cm.begin(), h.cm.end());
        const double copy_s = secs_since(t0);
        const double rss_copy = peak_rss_mb();
        std::printf("CLIENT %s seed %d: library hash %s, heights hash %s %016llx | %d placements, recipe %zu B\n",
            path, stored.recipe.seed, lib_ok ? "ok" : "MISMATCH", heights_ok ? "ok" : "MISMATCH",
            static_cast<unsigned long long>(stored.heights_hash), static_cast<int>(stored.recipe.placements.size()), bytes.size());
        std::printf("  time: ground %.2f s, terrace %.2f s, detail+cones+stamps %.2f s, artifact %.2f s (%.1f MB), jolt load %.2f s %s, heights copy %.2f s (%.0f MB) | total %.2f s\n",
            ground_s, terrace_s, rest_s, artifact_s, artifact.size() / 1048576.0, load_s, loaded ? "ok" : e.c_str(), copy_s,
            unity_copy.size() * 2 / 1048576.0, ground_s + terrace_s + rest_s + artifact_s + load_s + copy_s);
        std::printf("  peak RSS MB: after catalog %.0f | +ground %.0f | +terrace %.0f | +compose %.0f | +artifact %.0f | +jolt %.0f | +copy %.0f  => client peak over catalog %.0f MB\n",
            rss0, rss_ground, rss_terrace, rss_compose, rss_artifact, rss_load, rss_copy, rss_copy - rss0);
        return 0;
    }

    int later_ground = 0;
    int ground_fail = 0, gen_first = 0, gen_retry = 0, relaxed = 0, failed = 0, limits_fail = 0, steep_spawn = 0;
    int attempts_total = 0, attempts_max = 0;
    double time_total = 0, time_max = 0;
    std::map<std::string, int> reasons;
    for (int s = 1; s <= seeds; ++s) {
        terrain::TerrainLibrary lib = t.library;
        terrain::TerrainRecipe b = base;
        if (mode != "painted") {
            lib.ground_maps = {random_ground(gx, gz, s, wavelength, lo_level, hi_level, levels, mode == "shaped")};
            b.ground_map = 0;
            b.ground_orientation = 0;
        }
        const auto tg = std::chrono::steady_clock::now();
        const GroundCheck gc = ground_alone(b, lib, s, t.accept);
        if (std::getenv("BIG_MAP_STATS") != nullptr)
            std::printf("    ground alone: %.1f s, peak RSS %.0f MB\n", secs_since(tg), peak_rss_mb());
        if (!gc.pass) ++ground_fail;

        terrain::GenerateRequest req;
        req.base = b;
        req.seed = s;
        req.layout = t.layout;
        req.min_stamp_count = t.min_stamp_count;
        req.max_retries = t.max_retries;
        req.accept = t.accept;
        // per_map_limits as generation runs them (check_stamp_contents).
        req.content_check = [&config](const terrain::TerrainRecipe& r, const terrain::HeightGrid&) {
            return gs::check_stamp_contents(config, r);
        };
        // GROUNDS=<n>: the two-tier retry with up to n random grounds (seed
        // s*1000+g for ground g), STAMP_RETRIES layouts each (default 3).
        // A recipe accepted on ground g > 0 does not replay with CLIENT_RECIPE
        // (that path rebuilds the ground from the recipe seed).
        if (const char* gn = std::getenv("GROUNDS"); gn != nullptr && mode != "painted") {
            req.max_grounds = std::atoi(gn);
            if (const char* sr = std::getenv("STAMP_RETRIES")) req.stamp_retries_per_ground = std::atoi(sr);
            req.next_ground = [&, s](std::int32_t g, terrain::TerrainRecipe*, terrain::TerrainLibrary* out, std::string*) {
                out->ground_maps = {random_ground(gx, gz, s * 1000 + g, wavelength, lo_level, hi_level, levels, mode == "shaped")};
                return true;
            };
        }
        terrain::GenerateResult res;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = terrain::generate_terrain(req, lib, &res, &e);
        const double sec = secs_since(t0);
        time_total += sec;
        time_max = std::max(time_max, sec);
        const int n = static_cast<int>(res.attempts.size());
        attempts_total += n;
        attempts_max = std::max(attempts_max, n);
        for (const auto& a : res.attempts) {
            if (a.accepted) continue;
            std::string why;
            if (a.reason.find("placed") != std::string::npos) why += "placed ";
            if (a.reason.find("reach") != std::string::npos) why += "reach ";
            if (a.reason.find("unreachable") != std::string::npos) why += "unreachable ";
            if (a.reason.find("seam") != std::string::npos) why += "seam ";
            if (a.reason.find("limits") != std::string::npos) why += "limits ";
            if (a.stage == "ground") why = "ground-alone check: " + why;
            ++reasons[why];
        }
        std::string outcome;
        std::string limits = "-";
        double centre = 0;
        if (!ok) {
            ++failed;
            outcome = "FAILED";
        } else {
            if (res.outcome == terrain::GenerateOutcome::kRelaxed) { ++relaxed; outcome = "relaxed"; }
            else if (n == 1) { ++gen_first; outcome = "first"; }
            else if (res.ground > 0) { ++gen_retry; ++later_ground; outcome = "ground" + std::to_string(res.ground); }
            else { ++gen_retry; outcome = "retry"; }
            gs::GameServerGameplayConfig c = config;
            c.terrain.library = lib;
            try {
                gs::place_level_content(&c, res.heights, res.recipe);
                limits = "ok";
            } catch (const std::exception& ex) {
                ++limits_fail;
                limits = std::string("THROW ") + ex.what();
            }
            centre = centre_range_m(res.heights);
            if (centre > 1.0) ++steep_spawn;
            if (std::getenv("BIG_MAP_STATS") != nullptr) {
                std::printf("    after generate: peak RSS %.0f MB\n", peak_rss_mb());
                big_map_stats(res.heights, *res.navmesh);
            }
            if (const char* ps = std::getenv("PATH_SAMPLES")) path_stats(*res.navmesh, res.heights, std::atoi(ps));
            dtFreeNavMesh(res.navmesh);
        }
        const auto& gcc = gc.check;
        std::printf("seed %2d ground %s (islands %u, reach %u/%u, unreachable %.0f m2, seams cut %u) | gen %-7s %2d attempts %5.1f s | limits %s | spawn range %.2f m\n",
            s, gc.pass ? "ok  " : "FAIL", gcc.islands, gcc.probes_reached, gcc.probes_on_mesh, gcc.unreachable_area_m2,
            gcc.seams_failed, outcome.c_str(), n, sec, limits.c_str(), centre);
        if (ok && std::getenv("RECIPE_OUT") != nullptr) {
            const std::string out = std::string(std::getenv("RECIPE_OUT")) + "_seed" + std::to_string(s) + ".nktr";
            terrain::StoredRecipe stored{res.recipe, terrain::terrain_library_hash(lib), 0};
            stored.heights_hash = terrain::height_grid_hash(res.heights);
            const std::vector<std::uint8_t> bytes = terrain::write_recipe(stored);
            std::ofstream(out, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            std::printf("    recipe %s (%zu B), heights hash %016llx\n", out.c_str(), bytes.size(),
                static_cast<unsigned long long>(stored.heights_hash));
        }
        if (!ok || n > 1 || std::getenv("BIG_MAP_STATS") != nullptr)
            for (const auto& a : res.attempts) std::printf("    %s\n", terrain::format_attempt(a, lib).c_str());
        std::fflush(stdout);
    }
    std::printf("\nSUMMARY %s %s (%d seeds): ground-alone fail %d | first try %d, after retry %d, relaxed %d, FAILED %d | per_map_limits throw %d | spawn range >1 m %d | attempts mean %.1f max %d | time mean %.1f s max %.1f s\n",
        scene.c_str(), mode.c_str(), seeds, ground_fail, gen_first, gen_retry, relaxed, failed, limits_fail, steep_spawn,
        static_cast<double>(attempts_total) / seeds, attempts_max, time_total / seeds, time_max);
    std::printf("  accepted on a later ground (GROUNDS): %d\n", later_ground);
    for (const auto& [why, k] : reasons) std::printf("  turned down for [%s]: %d attempts\n", why.c_str(), k);
    return 0;
}
