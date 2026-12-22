// Giantwood canopy generation (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K3) on a
// synthetic 648 m map: the prototype's 4-octave noise ground at +-0 / 6 / 20 /
// 30 m and an enclosed forest of share 0.35.
//
// K3 (layout, generation, blocks) and K4 (geometry) follow below.
//
// K3a: the parameter block round-trips and module 8 is built in; the smoothed
// surface the layers follow never dips under the forest ground, sigma grows
// with relief until the layer surfaces are within the 20% cap, layer 1 keeps
// 18 m of clearance, layer 2 room respects its height cap and piece size, the
// fallback's dropped pieces and "layer 1 only" take effect, and the same input
// builds the same field.

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "game_server/src/terrain/terrain_canopy.h"
#include "game_server/src/terrain/terrain_canopy_geometry.h"
#include "game_server/src/terrain/terrain_canopy_layout.h"
#include "game_server/src/terrain/terrain_navmesh.h"
#include "game_server/src/terrain/terrain_zoning.h"

namespace {

namespace terrain = network_example::game_server::terrain;
constexpr std::int64_t Q = terrain::kQ16;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "terrain_canopy_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

constexpr std::int32_t kN = 2161;   // 648 m
// static_extras_hash of the seed-3, +-20 m canopy (K4). macOS arm64; Linux / Windows: the user's to check.
constexpr std::uint64_t kGeometryGolden = 0x17df38b0a1ea5fcaull;

terrain::HeightGrid noise_ground(std::int32_t relief_m, std::int32_t seed) {
    terrain::HeightGrid g;
    g.samples_x = g.samples_z = kN;
    g.cm.resize(static_cast<std::size_t>(kN) * kN);
    const std::int64_t wl[4] = {180000, 90000, 45000, 22000}, amp[4] = {50, 27, 15, 8};   // percent
    std::vector<std::int64_t> raw(g.cm.size());
    std::int64_t peak = 1;
    for (std::int32_t j = 0; j < kN; ++j)
        for (std::int32_t i = 0; i < kN; ++i) {
            const std::int64_t x = static_cast<std::int64_t>(i) * 300 - 324000, z = static_cast<std::int64_t>(j) * 300 - 324000;
            std::int64_t v = 0;
            for (int o = 0; o < 4; ++o) v += amp[o] * terrain::gradient_noise_q16(x, z, wl[o], seed + o);
            raw[static_cast<std::size_t>(j) * kN + i] = v;
            peak = std::max(peak, std::abs(v));
        }
    for (std::size_t s = 0; s < raw.size(); ++s)
        g.cm[s] = static_cast<std::int16_t>(2000 + raw[s] * relief_m * 100 / peak);   // +20 m base, +-relief
    return g;
}

struct Map {
    terrain::TerrainRecipe recipe;
    terrain::HeightGrid heights;
    std::vector<std::uint8_t> region;
};

Map make_map(std::int32_t relief_m, std::int32_t seed) {
    Map m;
    m.recipe.cells_x = m.recipe.cells_z = kN - 1;
    terrain::GroundProgram& p = m.recipe.program;
    p.biome = 3;
    p.ground_seed = seed;
    p.zoning = terrain::ZoningKind::kEnclosed;
    p.feature_count = 2;
    terrain::ProgramRng rng(terrain::program_rng_seed(seed, 0, 7));
    std::string error;
    require(terrain::roll_enclosed_zoning(rng, seed, kN, kN, terrain::EnclosedRoll{}, &p.enclosed, nullptr, &error));
    require(terrain::build_region_map(m.recipe, &m.region, &error));
    m.heights = noise_ground(relief_m, seed);
    return m;
}

void params_and_module() {
    terrain::CanopyParams p;
    p.layer2_min_total_m2 = 12345;
    p.forest_zone = 2;
    terrain::CanopyParams back;
    require(terrain::decode(terrain::encode(p), &back) && std::memcmp(&p, &back, sizeof(p)) == 0);
    std::vector<std::uint8_t> bad = terrain::encode(p);
    bad.pop_back();
    require(!terrain::decode(bad, &back));
    bool has = false;
    for (const terrain::ModuleVersion& v : terrain::builtin_modules().supported())
        if (v.id == terrain::kModuleCanopy && v.version == terrain::kCanopyVersion) has = true;
    require(has);
    std::printf("params: %zu bytes, round trip identical; module 8 built in\n", terrain::encode(p).size());
}

void field() {
    const terrain::CanopyParams p;
    std::int32_t last_sigma = 0;
    for (const std::int32_t relief : {0, 6, 20, 30}) {
        const Map m = make_map(relief, 3);
        terrain::CanopyField f;
        std::string error;
        require(terrain::build_canopy_field(m.recipe, m.heights, m.region, p, {}, &f, &error));
        std::int64_t below = 0, min_clear = INT64_MAX, l2_cells = 0;
        for (std::int32_t j = 0; j < f.nz; ++j)
            for (std::int32_t i = 0; i < f.nx; ++i) {
                const std::size_t k = f.at(i, j);
                if (f.depth_mm[k] <= 0) continue;
                if (f.follow_mm[k] < f.ground_mm[k]) ++below;
                const std::int64_t x = i * terrain::kCanopyCellMm - f.half_x_mm, z = j * terrain::kCanopyCellMm - f.half_z_mm;
                if (f.depth_mm[k] >= p.layer1_depth_mm)
                    min_clear = std::min<std::int64_t>(min_clear, f.layer_y(1, x, z, p) - p.deck_mm - f.ground_mm[k]);
                if (f.room(2, x, z, p)) {
                    ++l2_cells;
                    require(static_cast<std::int64_t>(p.layer2_mm) + f.follow_mm[k] - f.ground_mm[k] <= p.layer2_height_cap_mm);
                    require(f.depth_mm[k] >= p.layer2_depth_mm);
                }
            }
        require(below == 0);
        require(min_clear >= 18000 - 5);    // layer 24 m - undulation 2 m - a road's underside 4 m (bilinear rounding)
        require(f.sigma_mm >= last_sigma);
        if (relief <= 20) require(f.steepest_q16 <= p.road_grade_cap_q16);
        for (std::size_t id = 0; id < f.piece_m2.size(); ++id)
            if (f.piece_kept[id]) require(f.piece_m2[id] >= p.layer2_piece_min_m2);
        if (f.layer1_only) require(l2_cells == 0);
        // Same input, same field.
        terrain::CanopyField again;
        require(terrain::build_canopy_field(m.recipe, m.heights, m.region, p, {}, &again, &error));
        require(again.follow_mm == f.follow_mm && again.piece == f.piece && again.sigma_mm == f.sigma_mm);
        last_sigma = f.sigma_mm;
        std::printf("relief +-%2d m: sigma %3d m, margin %5.1f m, steepest layer %4.1f%%, clearance >= %.1f m, layer 2 room %5.1f of %5.1f ha in %zu pieces%s\n",
            relief, f.sigma_mm / 1000, f.margin_mm / 1000.0, 100.0 * f.steepest_q16 / Q, min_clear / 1000.0,
            f.layer2_kept_m2 / 1e4, f.layer2_all_m2 / 1e4, f.piece_m2.size(), f.layer1_only ? " (layer 1 only)" : "");
    }
}

void drops_and_layer1_only() {
    const Map m = make_map(6, 5);
    terrain::CanopyParams p;
    terrain::CanopyField f;
    std::string error;
    require(terrain::build_canopy_field(m.recipe, m.heights, m.region, p, {}, &f, &error));
    require(!f.layer1_only && f.layer2_kept_m2 > 0);
    std::int32_t biggest = 0;
    for (std::size_t id = 1; id < f.piece_m2.size(); ++id)
        if (f.piece_m2[id] > f.piece_m2[static_cast<std::size_t>(biggest)]) biggest = static_cast<std::int32_t>(id);
    const std::int32_t drop[] = {biggest};
    terrain::CanopyField d;
    require(terrain::build_canopy_field(m.recipe, m.heights, m.region, p, drop, &d, &error));
    require(d.piece_kept[static_cast<std::size_t>(biggest)] == 0);
    require(d.layer1_only || d.layer2_kept_m2 == f.layer2_kept_m2 - f.piece_m2[static_cast<std::size_t>(biggest)]);
    p.layer2_min_total_m2 = static_cast<std::int32_t>(f.layer2_kept_m2 + 1);
    terrain::CanopyField one;
    require(terrain::build_canopy_field(m.recipe, m.heights, m.region, p, {}, &one, &error));
    require(one.layer1_only && one.layer2_kept_m2 == 0);
    std::printf("drops: biggest piece (%.1f ha) dropped; total under the threshold -> layer 1 only\n", f.piece_m2[static_cast<std::size_t>(biggest)] / 1e4);
}

bool same(const terrain::CanopyLayout& a, const terrain::CanopyLayout& b) {
    if (a.anchors.size() != b.anchors.size() || a.nodes.size() != b.nodes.size() || a.roads.size() != b.roads.size()) return false;
    for (std::size_t k = 0; k < a.anchors.size(); ++k) {
        const auto &x = a.anchors[k], &y = b.anchors[k];
        if (x.x_mm != y.x_mm || x.z_mm != y.z_mm || x.low != y.low || x.high != y.high) return false;
    }
    for (std::size_t k = 0; k < a.nodes.size(); ++k) {
        const auto &x = a.nodes[k], &y = b.nodes[k];
        if (x.x_mm != y.x_mm || x.z_mm != y.z_mm || x.layer != y.layer || x.kind != y.kind || x.anchor != y.anchor ||
            x.disc_radius_mm != y.disc_radius_mm)
            return false;
    }
    for (std::size_t k = 0; k < a.roads.size(); ++k) {
        const auto &x = a.roads[k], &y = b.roads[k];
        if (x.kind != y.kind || x.layer != y.layer || x.from != y.from || x.to != y.to ||
            std::memcmp(x.ctrl_mm, y.ctrl_mm, sizeof(x.ctrl_mm)) != 0 || std::memcmp(x.y_mm, y.y_mm, sizeof(x.y_mm)) != 0)
            return false;
    }
    return a.edge_max_mm == b.edge_max_mm;
}

// K3b: anchors, networks, dead ends, discs, links and ramps on the four reliefs.
void layout() {
    const terrain::CanopyParams p;
    for (const std::int32_t relief : {0, 6, 20, 30}) {
        const Map m = make_map(relief, 3);
        terrain::CanopyField f;
        std::string error;
        require(terrain::build_canopy_field(m.recipe, m.heights, m.region, p, {}, &f, &error));
        terrain::CanopyAsk ask;
        terrain::CanopyLayout l, again;
        require(terrain::lay_out_canopy(f, p, 3, ask, &l, &error));
        require(terrain::lay_out_canopy(f, p, 3, ask, &again, &error));
        require(same(l, again));
        int kinds[4] = {}, roads[3] = {};
        for (const terrain::CanopyNode& n : l.nodes) ++kinds[static_cast<int>(n.kind)];
        for (const terrain::CanopyRoad& r : l.roads) ++roads[static_cast<int>(r.kind)];
        require(l.entrances >= 2);
        require(l.unreachable_layer1 == 0);
        require(l.ground_ramps >= 1);
        for (const terrain::CanopyRoad& r : l.roads) {
            require(r.from >= 0 && static_cast<std::size_t>(r.from) < l.nodes.size());
            if (r.kind == terrain::CanopyRoadKind::kGroundRamp) {
                require(r.to == -1);
                double x, z;
                terrain::canopy_road_point(r, 1.0, &x, &z);
                require(std::abs(r.y_mm[terrain::kCanopyRoadSamples - 1] - f.ground(std::llround(x), std::llround(z))) <= 1);
                require(r.y_mm[0] - r.y_mm[terrain::kCanopyRoadSamples - 1] >= 5000);
            } else {
                require(r.to >= 0 && l.nodes[static_cast<std::size_t>(r.to)].layer == (r.kind == terrain::CanopyRoadKind::kLink ? 1 : r.layer));
            }
        }
        std::printf("layout relief +-%d: spirals %d, entrances %d, nodes %zu (anchor %d node %d disc %d tip %d), roads %d links %d/%d ramps %d/%d; "
                    "edge to a way up median %.0f m max %.0f m; unreachable L2 %d (pieces %zu)\n",
            relief, l.layer_spirals, l.entrances, l.nodes.size(), kinds[0], kinds[1], kinds[2], kinds[3], roads[0], l.links, l.links_wanted,
            l.ground_ramps, l.ramps_wanted, l.edge_median_mm / 1e3, l.edge_max_mm / 1e3, l.unreachable_layer2, l.unreachable_pieces.size());
    }
}

// K3c: the whole generation with the count loop and fallback, its structure
// blocks, and the recipe hook.
void generation() {
    const terrain::CanopyParams p;
    for (const std::int32_t seed : {3, 4, 5}) {
        const Map m = make_map(20, seed);
        terrain::CanopyStructures s, again;
        terrain::CanopyReport rep, rep2;
        std::string error;
        const auto t0 = std::chrono::steady_clock::now();
        require(terrain::generate_canopy(m.recipe, m.heights, m.region, p, &s, &rep, &error));
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        require(terrain::generate_canopy(m.recipe, m.heights, m.region, p, &again, &rep2, &error));
        const std::vector<terrain::ProgramBlock> blocks = terrain::encode_canopy(s), blocks2 = terrain::encode_canopy(again);
        require(blocks.size() == blocks2.size());
        std::size_t bytes = 0;
        for (std::size_t k = 0; k < blocks.size(); ++k) {
            require(blocks[k].payload == blocks2[k].payload);
            bytes += blocks[k].payload.size() + 4;   // + id, version, u16 length
        }
        std::vector<const terrain::ProgramBlock*> ptrs;
        for (const terrain::ProgramBlock& b : blocks) ptrs.push_back(&b);
        terrain::CanopyStructures back;
        require(terrain::decode_canopy(ptrs, &back, &error));
        const std::vector<terrain::ProgramBlock> blocks3 = terrain::encode_canopy(back);
        for (std::size_t k = 0; k < blocks.size(); ++k) require(blocks3[k].payload == blocks[k].payload);

        const terrain::CanopyLayout& l = rep.layout;
        const std::int32_t cap = std::max(2, static_cast<int>(std::lround(p.entrance_cap * l.area_factor_q16 / 65536.0)));
        require(l.entrances <= cap);
        require(l.edge_max_mm <= p.entrance_max_edge_mm || rep.ask.entrances == p.entrance_cap);
        require(rep.counts_met);
        require(l.unreachable_layer1 == 0 && l.unreachable_layer2 == 0);
        int kinds[5] = {};
        for (const terrain::CanopyTrunk& t : s.trunks) ++kinds[static_cast<int>(t.kind)];
        require(kinds[0] == l.layer_spirals && kinds[1] == l.entrances);
        std::printf("generate seed %d (+-20 m): sigma %.0f m; L2 kept %.1f of %.1f ha (dropped %zu); %d layouts, fallback %d; "
                    "entrances %d (asked %d), spirals %d in %d..%d; edge max %.0f m; trunks %zu (support %d disc %d density %d); "
                    "nodes %zu roads %zu; %zu blocks, %zu bytes; %.0f ms\n",
            seed, s.sigma_mm / 1e3, rep.layer2_kept_m2 / 1e4, rep.layer2_all_m2 / 1e4, rep.dropped_pieces.size(), rep.layouts,
            rep.fallback_passes, l.entrances, rep.ask.entrances, l.layer_spirals, rep.spiral_floor, rep.spiral_cap, l.edge_max_mm / 1e3,
            s.trunks.size(), kinds[2], kinds[3], kinds[4], s.nodes.size(), s.roads.size(), blocks.size(), bytes, ms);
    }

    // Malformed blocks are refused.
    {
        terrain::CanopyStructures s;
        s.nodes.push_back({0, 0, 1, terrain::CanopyNodeKind::kNode, -1, 0});
        terrain::CanopyRoad r;
        r.from = 0;
        r.to = 5;   // out of range
        s.roads.push_back(r);
        const std::vector<terrain::ProgramBlock> blocks = terrain::encode_canopy(s);
        std::vector<const terrain::ProgramBlock*> ptrs;
        for (const terrain::ProgramBlock& b : blocks) ptrs.push_back(&b);
        terrain::CanopyStructures back;
        std::string error;
        require(!terrain::decode_canopy(ptrs, &back, &error));
        std::swap(ptrs[0], ptrs[1]);   // node before the header
        require(!terrain::decode_canopy(ptrs, &back, &error));
    }

    // The recipe hook: a program with module 8's parameters gets the blocks once.
    {
        Map m = make_map(6, 4);
        m.recipe.program.modules.push_back({terrain::kModuleCanopy, terrain::kCanopyVersion, terrain::encode(p)});
        std::string error;
        terrain::TerrainRecipe plain = m.recipe;
        plain.program.modules.clear();
        require(terrain::add_canopy_structures(&plain, m.heights, {}, &error) && plain.program.structures.empty());
        require(terrain::add_canopy_structures(&m.recipe, m.heights, {}, &error));
        const std::size_t n = m.recipe.program.structures.size();
        require(n > 100);
        require(terrain::add_canopy_structures(&m.recipe, m.heights, {}, &error));
        require(m.recipe.program.structures.size() == n);
        std::vector<const terrain::ProgramBlock*> ptrs;
        for (const terrain::ProgramBlock& b : m.recipe.program.structures) ptrs.push_back(&b);
        const terrain::ModuleContext ctx{m.recipe, m.recipe.program};
        require(terrain::builtin_modules().find(terrain::kModuleCanopy)->decode(ctx, &m.recipe.program.modules.back(), ptrs, &error) != nullptr);
        std::printf("hook: %zu blocks added once; module 8 decodes them\n", n);
    }
}

// The topmost triangle over (x, z) within +-3 m of y: its normal must point up.
bool top_faces_up(const terrain::StaticMesh& m, double x, double z, double y, double* found_y) {
    double best = -1e18;
    std::int64_t best_ny = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const std::int32_t* a = &m.vertices_mm[3 * m.indices[t]];
        const std::int32_t* b = &m.vertices_mm[3 * m.indices[t + 1]];
        const std::int32_t* c = &m.vertices_mm[3 * m.indices[t + 2]];
        const double d = (double)(b[2] - a[2]) * (c[0] - a[0]) - (double)(b[0] - a[0]) * (c[2] - a[2]);   // 2 x area, signed
        if (d == 0) continue;
        const double w1 = ((x - a[0]) * (c[2] - a[2]) - (z - a[2]) * (c[0] - a[0])) / -d;
        const double w2 = ((z - a[2]) * (b[0] - a[0]) - (x - a[0]) * (b[2] - a[2])) / -d;
        const double w0 = 1 - w1 - w2;
        if (w0 < -1e-9 || w1 < -1e-9 || w2 < -1e-9) continue;
        const double ty = w0 * a[1] + w1 * b[1] + w2 * c[1];
        if (std::abs(ty - y) > 3000 || ty <= best) continue;
        best = ty;
        best_ny = static_cast<std::int64_t>(d);
    }
    *found_y = best;
    return best > -1e17 && best_ny > 0;
}

// K4: geometry from the structure blocks -- integer and hashed, junctions
// without steps, walkable faces up, trunk interiors blocked, and the client
// path refusing geometry that differs from the server's.
void geometry() {
    const terrain::CanopyParams p;
    const Map m = make_map(20, 3);
    terrain::CanopyStructures s;
    std::string error;
    require(terrain::generate_canopy(m.recipe, m.heights, m.region, p, &s, nullptr, &error));
    terrain::StaticExtras g, again;
    terrain::CanopyGeometryStats st;
    require(terrain::build_canopy_geometry(s, p, m.heights, &g, &st, &error));
    require(terrain::build_canopy_geometry(s, p, m.heights, &again, nullptr, &error));
    const std::uint64_t hash = terrain::static_extras_hash(g);
    require(hash == terrain::static_extras_hash(again));
    std::printf("geometry: %lld vertices, %lld triangles, %d cylinders, largest junction step %d mm (%s), steepest road %.1f deg, hash %016llx\n",
        static_cast<long long>(st.vertices), static_cast<long long>(st.triangles), st.cylinders, st.max_junction_step_mm, st.max_junction_at,
        std::atan(st.max_road_grade_q16 / 65536.0) * 57.2957795, static_cast<unsigned long long>(hash));
    if (std::getenv("CANOPY_GOLDEN_PRINT") == nullptr) require(hash == kGeometryGolden);
    require(st.max_junction_step_mm <= 900);
    // Every road walkable as built: within 25 degrees (the grade cap is 20%,
    // 11 degrees; a road's last stretch into a tip pad is the steepest).
    require(st.max_road_grade_q16 <= 30560);

    int checked = 0;
    for (const terrain::CanopyRoad& r : s.roads) {
        double x, z, y;
        terrain::canopy_road_point(r, 0.5, &x, &z);
        require(top_faces_up(g.mesh, x, z, terrain::canopy_road_y(r, 0.5), &y));
        ++checked;
    }
    for (const terrain::CanopyNode& n : s.nodes) {
        if (n.kind == terrain::CanopyNodeKind::kAnchor) {   // on the ring, between the trunk and the rim
            double y;
            const double x = n.x_mm, z = n.z_mm + p.trunk_radius_mm + p.ring_band_mm / 2.0;
            if (top_faces_up(g.mesh, x, z, n.y_mm, &y)) ++checked;
            continue;
        }
        double y;
        require(top_faces_up(g.mesh, n.x_mm + 1.0, n.z_mm + 1.0, n.y_mm, &y));
        require(std::abs(y - n.y_mm) <= 1);
        ++checked;
    }
    std::printf("normals: %d walking surfaces checked, all face up\n", checked);

    // Trunk interiors are blocked samples.
    {
        std::vector<std::uint8_t> blocked(m.heights.cm.size(), 0);
        terrain::mark_canopy_blocked(s.trunks, p.flare_q16, kN, kN, terrain::SampleBox{0, 0, kN, kN}, &blocked);
        double want = 0;
        for (const terrain::CanopyTrunk& t : s.trunks) {
            const double r = t.kind == terrain::CanopyTrunkKind::kEntrance ? t.radius_mm : t.radius_mm * (p.flare_q16 / 65536.0);
            want += 3.14159265 * r * r / (300.0 * 300.0);
        }
        std::size_t got = 0;
        for (const std::uint8_t b : blocked) got += b;
        require(std::abs(static_cast<double>(got) - want) < want * 0.02);
        std::printf("blocked: %zu samples inside %zu trunks (%.0f by area)\n", got, s.trunks.size(), want);
    }

    // Server records the hash; the client path rebuilds and compares.
    {
        Map r = make_map(20, 3);
        r.recipe.program.modules.push_back({terrain::kModuleCanopy, terrain::kCanopyVersion, terrain::encode(p)});
        require(terrain::add_canopy_structures(&r.recipe, r.heights, r.region, &error));
        terrain::StaticExtras client;
        bool has = false;
        require(terrain::canopy_extras_for_recipe(r.recipe, r.heights, &client, &has, &error) && has);
        require(terrain::static_extras_hash(client) == hash);
        for (terrain::ProgramBlock& b : r.recipe.program.structures)
            if (b.id == terrain::kModuleCanopy && b.payload[0] == 2) { b.payload[b.payload.size() - 1] ^= 1; break; }   // a node's height
        error.clear();
        require(!terrain::canopy_extras_for_recipe(r.recipe, r.heights, &client, &has, &error));
        std::printf("client check: same geometry accepted; a changed node height refused (%s)\n", error.c_str());
        terrain::TerrainRecipe none = r.recipe;
        none.program.structures.clear();
        require(terrain::canopy_extras_for_recipe(none, r.heights, &client, &has, &error) && !has && client.empty());
    }
}

// Every road, ring, spiral and platform is a closed body whose faces point
// out: Jolt and Recast both read the winding. (A half tube with its sides wound
// inward left no tree node reachable.) And the section is what was asked for:
// roads 8 m wide with a flat top and a round underside 4 m deep, rings 8 m wide
// from 1 m inside the trunk.
void shape() {
    const terrain::CanopyParams p;
    const Map m = make_map(20, 3);
    terrain::CanopyStructures s;
    std::string error;
    require(terrain::generate_canopy(m.recipe, m.heights, m.region, p, &s, nullptr, &error));
    terrain::StaticExtras g;
    require(terrain::build_canopy_geometry(s, p, m.heights, &g, nullptr, &error));
    const auto& v = g.mesh.vertices_mm;
    const auto& t = g.mesh.indices;

    std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
    std::vector<std::uint32_t> body(v.size() / 3);
    std::iota(body.begin(), body.end(), 0u);
    const auto root = [&](std::uint32_t k) {
        while (body[k] != k) k = body[k] = body[body[k]];
        return k;
    };
    for (std::size_t k = 0; k < t.size(); k += 3)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t a = t[k + e], b = t[k + (e + 1) % 3];
            require(a != b && ++edges[std::pair(a, b)] == 1);
            body[root(a)] = root(b);
        }
    for (const auto& [e, n] : edges) require(edges.count(std::pair(e.second, e.first)) == 1);
    std::map<std::uint32_t, double> volume;   // m3, about a corner of its own body
    for (std::size_t k = 0; k < t.size(); k += 3) {
        const std::uint32_t o = root(t[k]);
        double q[3][3];
        for (int c = 0; c < 3; ++c)
            for (int d = 0; d < 3; ++d) q[c][d] = (v[3 * t[k + c] + d] - v[3 * o + d]) / 1000.0;
        volume[o] += (q[0][0] * (q[1][1] * q[2][2] - q[1][2] * q[2][1]) - q[0][1] * (q[1][0] * q[2][2] - q[1][2] * q[2][0]) +
            q[0][2] * (q[1][0] * q[2][1] - q[1][1] * q[2][0])) / 6.0;
    }
    std::size_t rings = 0, platforms = 0;
    for (const terrain::CanopyAnchor& a : s.anchors) rings += a.low > 0;   // a layer spiral's lower ring is a body of its own
    for (const terrain::CanopyNode& n : s.nodes) platforms += n.kind != terrain::CanopyNodeKind::kAnchor;
    require(volume.size() == s.roads.size() + platforms + s.anchors.size() + rings);
    for (const auto& [o, cubic] : volume) require(cubic > 50.0);

    const double per_turn_mm = static_cast<double>(terrain::canopy_spiral_rise_per_turn_mm(p));
    // Up and down through every link and road at its middle, square to it.
    const auto through = [&](double x, double z, double y, double* top, double* bottom) {   // the first body under y + 1 m
        std::map<std::uint32_t, std::pair<double, double>> hit;
        for (std::size_t k = 0; k < t.size(); k += 3) {
            const std::int32_t *a = &v[3 * t[k]], *b = &v[3 * t[k + 1]], *c = &v[3 * t[k + 2]];
            const double d = static_cast<double>(b[2] - a[2]) * (c[0] - a[0]) - static_cast<double>(b[0] - a[0]) * (c[2] - a[2]);
            if (d == 0) continue;
            const double w1 = ((x - a[0]) * (c[2] - a[2]) - (z - a[2]) * (c[0] - a[0])) / -d;
            const double w2 = ((z - a[2]) * (b[0] - a[0]) - (x - a[0]) * (b[2] - a[2])) / -d;
            if (w1 < 0 || w2 < 0 || w1 + w2 > 1) continue;
            const double at = a[1] + w1 * (b[1] - a[1]) + w2 * (c[1] - a[1]);
            auto [it, fresh] = hit.try_emplace(root(t[k]), at, at);
            if (!fresh) it->second = {std::max(it->second.first, at), std::min(it->second.second, at)};
        }
        for (const auto& [o, span] : hit)
            if (std::abs(span.first - y) < 1000.0) { *top = span.first; *bottom = span.second; return true; }
        return false;
    };
    int roads = 0, ring_sides = 0;
    for (const terrain::CanopyRoad& r : s.roads) {
        double x, z, x0, z0, x1, z1, top, bottom, at_edge, under_edge;
        terrain::canopy_road_point(r, 0.5, &x, &z);
        terrain::canopy_road_point(r, 0.49, &x0, &z0);
        terrain::canopy_road_point(r, 0.51, &x1, &z1);
        const double len = std::hypot(x1 - x0, z1 - z0), nx = -(z1 - z0) / len, nz = (x1 - x0) / len;
        if (!through(x, z, terrain::canopy_road_y(r, 0.5), &top, &bottom)) continue;   // moved more than 1 m by its platforms
        require(std::abs(top - bottom - p.deck_mm) < 60.0);
        for (const double side : {-1.0, 1.0}) {
            require(through(x + side * 3800.0 * nx, z + side * 3800.0 * nz, top, &at_edge, &under_edge));
            require(std::abs(at_edge - top) < 60.0 && at_edge - under_edge > 700.0 && at_edge - under_edge < 1700.0);   // round: 1.25 m there
            require(!through(x + side * 4100.0 * nx, z + side * 4100.0 * nz, top, &at_edge, &under_edge));
        }
        ++roads;
    }
    require(roads > static_cast<int>(s.roads.size()) / 2);
    for (const terrain::CanopyNode& n : s.nodes) {   // opposite the mouth somewhere: flat from trunk to rim
        if (n.kind != terrain::CanopyNodeKind::kAnchor) continue;
        for (int k = 0; k < 24; ++k) {
            const double a = k * 0.2617994, c = std::cos(a), d = std::sin(a);
            double in, out, under;
            if (!through(n.x_mm + 9400 * c, n.z_mm + 9400 * d, n.y_mm, &in, &under) || std::abs(in - n.y_mm) > 1.0) continue;
            if (!through(n.x_mm + 16700 * c, n.z_mm + 16700 * d, n.y_mm, &out, &under) || std::abs(out - n.y_mm) > 1.0) continue;
            ++ring_sides;
        }
    }
    require(ring_sides >= static_cast<int>(s.nodes.size() > 0) * 4);

    // Where a spiral passes under its upper ring, or under a road that joins it,
    // they thin out to leave room to walk (13%: a turn climbs 10.6 m).
    int over = 0, thinned = 0;
    double least = 1e18;
    for (const terrain::CanopyNode& n : s.nodes) {
        if (n.kind != terrain::CanopyNodeKind::kAnchor || n.layer != s.anchors[static_cast<std::size_t>(n.anchor)].high) continue;
        for (int k = 0; k < 72; ++k) {
            const double x = n.x_mm + 13000.0 * std::cos(k * 0.0872665), z = n.z_mm + 13000.0 * std::sin(k * 0.0872665);
            double under = 1e18, below = -1e18;   // the lowest underside at the ring's height, the highest top under it
            std::vector<std::pair<double, bool>> hits;
            for (std::size_t q = 0; q < t.size(); q += 3) {
                const std::int32_t *a = &v[3 * t[q]], *b = &v[3 * t[q + 1]], *c = &v[3 * t[q + 2]];
                const double d = static_cast<double>(b[2] - a[2]) * (c[0] - a[0]) - static_cast<double>(b[0] - a[0]) * (c[2] - a[2]);
                if (d == 0) continue;
                const double w1 = ((x - a[0]) * (c[2] - a[2]) - (z - a[2]) * (c[0] - a[0])) / -d;
                const double w2 = ((z - a[2]) * (b[0] - a[0]) - (x - a[0]) * (b[2] - a[2])) / -d;
                if (w1 < 0 || w2 < 0 || w1 + w2 > 1) continue;
                hits.push_back({a[1] + w1 * (b[1] - a[1]) + w2 * (c[1] - a[1]), d > 0});
            }
            bool ring = false;
            for (const auto& [y, up] : hits) ring = ring || (up && std::abs(y - n.y_mm) < 1.0);
            if (!ring) continue;   // the mouth, or where the spiral arrives
            for (const auto& [y, up] : hits) if (!up && y < n.y_mm && y > n.y_mm - 4200.0) under = std::min(under, y);
            for (const auto& [y, up] : hits) if (up && y < under) below = std::max(below, y);
            if (n.y_mm - below > per_turn_mm + 1000.0) continue;   // nothing of the spiral there
            ++over;
            thinned += n.y_mm - under < p.deck_mm - 100.0;
            least = std::min(least, under - below);
        }
    }
    std::printf("shape: %d places on the rings over their spirals, %d thinned, at least %.2f m between\n", over, thinned, least / 1000.0);
    require(over > 0 && thinned > 0 && thinned < over);
    require(least >= 2500.0);

    // The sheets that make the tubes solid for Recast are no part of the
    // mesh or of its hash.
    require(!g.nav_fill.indices.empty());
    const std::uint64_t hash = terrain::static_extras_hash(g);
    g.nav_fill = {};
    require(terrain::static_extras_hash(g) == hash);

    // The mouth: 4 m of climb (1 m of tube at its thinnest, 3 m to walk in),
    // from 0.3 turn.
    require(std::abs(per_turn_mm - 0.13 * 2.0 * 3.14159265 * 13000.0) < 20.0);
    require(std::abs(terrain::canopy_spiral_mouth_q24(p) / static_cast<double>(1 << 24) - 4000.0 / per_turn_mm) < 1e-3);
    terrain::CanopyParams steep = p;
    steep.spiral_grade_q16 = 19661;   // 30%
    require(std::abs(terrain::canopy_spiral_mouth_q24(steep) / static_cast<double>(1 << 24) - 0.3) < 1e-6);
    std::printf("shape: %zu closed bodies wound outward; %d of %zu roads probed 8 m wide, 4 m deep; ring flat from trunk to rim at %d places\n",
        volume.size(), roads, s.roads.size(), ring_sides);
}

// Short ways up (user 2026-12-22): a steep spiral takes less than a turn (one
// was the least it could), and a ground ramp comes down at one grade (a fade at
// its top was twice as steep as the rest).
void short_ways() {
    terrain::HeightGrid ground = noise_ground(0, 1);
    std::fill(ground.cm.begin(), ground.cm.end(), std::int16_t{0});
    terrain::CanopyParams p;
    p.spiral_grade_q16 = p.ramp_grade_q16 = 32768;   // 50%
    terrain::CanopyStructures s;
    s.anchors.push_back({0, 0, 0, 1});
    terrain::CanopyNode tree, pad;
    tree.kind = terrain::CanopyNodeKind::kAnchor;
    tree.anchor = 0;
    tree.y_mm = pad.y_mm = 24000;
    pad.x_mm = 60000;
    s.nodes = {tree, pad};
    terrain::CanopyRoad ramp;
    ramp.kind = terrain::CanopyRoadKind::kGroundRamp;
    ramp.from = 1;
    for (int i = 0; i < 4; ++i) ramp.ctrl_mm[i][0] = 60000 + 18000 * i;   // 54 m
    for (int i = 0; i < terrain::kCanopyRoadSamples; ++i) ramp.y_mm[i] = 24000 - 3000 * i;
    s.roads.push_back(ramp);
    terrain::StaticExtras g;
    terrain::CanopyGeometryStats stats;
    std::string error;
    require(terrain::build_canopy_geometry(s, p, ground, &g, &stats, &error));
    const double steepest = stats.max_road_grade_q16 / 65536.0;
    require(steepest > 24.0 / 54.0 && steepest < 24.0 / (54.0 - 9.0) * 1.02);   // level on its pad and 3 m past it
    int climbing = 0;
    for (int k = 0; k < 720; ++k) {
        const double x = 13000.0 * std::cos(k * 0.00872665), z = 13000.0 * std::sin(k * 0.00872665);
        bool on = false;
        for (std::size_t t = 0; t < g.mesh.indices.size() && !on; t += 3) {
            const std::int32_t *a = &g.mesh.vertices_mm[3 * g.mesh.indices[t]], *b = &g.mesh.vertices_mm[3 * g.mesh.indices[t + 1]], *c = &g.mesh.vertices_mm[3 * g.mesh.indices[t + 2]];
            const double d = static_cast<double>(b[2] - a[2]) * (c[0] - a[0]) - static_cast<double>(b[0] - a[0]) * (c[2] - a[2]);
            if (d <= 0) continue;   // up faces only
            const double w1 = ((x - a[0]) * (c[2] - a[2]) - (z - a[2]) * (c[0] - a[0])) / -d;
            const double w2 = ((z - a[2]) * (b[0] - a[0]) - (x - a[0]) * (b[2] - a[2])) / -d;
            if (w1 < 0 || w2 < 0 || w1 + w2 > 1) continue;
            const double y = a[1] + w1 * (b[1] - a[1]) + w2 * (c[1] - a[1]);
            on = y > 1000.0 && y < 23000.0;
        }
        climbing += on;
    }
    const double turns = climbing / 720.0 * 24.0 / 22.0;
    std::printf("short ways at 50%%: 24 m up in %.2f turns, %.0f m; a 54 m ramp at most %.1f%% steep\n", turns, turns * 81.68, steepest * 100.0);
    require(std::abs(turns - 24000.0 / static_cast<double>(terrain::canopy_spiral_rise_per_turn_mm(p))) < 0.02);
}

struct NavResult {
    int found[3] = {}, reached[3] = {}, total[3] = {};
    std::uint32_t polys = 0;
    double ms = 0;
    std::size_t bytes = 0;
};

// Bakes (ground + canopy when given) and paths from a ground point outside the
// forest to every tree node on its layer: anchors on their ring (12 tries
// around it, spec §20.1), the rest at their centre.
NavResult bake_and_walk(const Map& m, const terrain::CanopyStructures& s, const terrain::CanopyParams& p,
    const std::vector<std::uint8_t>& blocked, const terrain::StaticExtras* extras, float radius) {
    NavResult r;
    terrain::NavBakeParams np;
    np.agent_radius = radius;
    np.blocked = &blocked;
    np.extras = extras;
    terrain::NavBakeStats st;
    std::string error;
    dtNavMesh* nav = terrain::bake_terrain_navmesh(m.heights, np, &st, &error);
    require(nav != nullptr);
    r.polys = st.polys;
    r.ms = st.bake_ms;
    r.bytes = terrain::write_navmesh_tiles(*nav).size();
    dtNavMeshQuery q;
    require(dtStatusSucceed(q.init(nav, 65535)));
    dtQueryFilter filter;
    const float ext[3] = {1.5f, 1.0f, 1.5f};
    auto nearest = [&](float x, float y, float z, dtPolyRef* ref, float* at) {
        const float c[3] = {x, y, z};
        *ref = 0;
        return dtStatusSucceed(q.findNearestPoly(c, ext, &filter, ref, at)) && *ref != 0 && std::abs(at[1] - y) < 1.0f;
    };
    // Start: on the ground in a map corner (outside the forest).
    dtPolyRef start = 0;
    float sp[3];
    for (int k = 0; k < 20 && start == 0; ++k) {
        const float x = -300.0f + k, z = -300.0f + k;
        const std::int64_t xi = std::llround(x * 1000), zi = std::llround(z * 1000);
        const float y = m.heights.at(static_cast<std::int32_t>((xi + 324000) / 300), static_cast<std::int32_t>((zi + 324000) / 300)) / 100.0f;
        nearest(x, y, z, &start, sp);
    }
    require(start != 0);
    std::vector<dtPolyRef> path(16384);
    for (const terrain::CanopyNode& n : s.nodes) {
        ++r.total[n.layer];
        const float y = n.y_mm / 1000.0f;
        dtPolyRef end = 0;
        float ep[3];
        if (n.kind == terrain::CanopyNodeKind::kAnchor) {
            const double rr = (p.trunk_radius_mm + p.ring_band_mm / 2.0) / 1000.0;
            for (int k = 0; k < 12 && end == 0; ++k)
                nearest(static_cast<float>(n.x_mm / 1000.0 + rr * std::cos(k * 0.5235988)), y,
                    static_cast<float>(n.z_mm / 1000.0 + rr * std::sin(k * 0.5235988)), &end, ep);
        } else {
            nearest(n.x_mm / 1000.0f, y, n.z_mm / 1000.0f, &end, ep);
        }
        if (end == 0) continue;
        ++r.found[n.layer];
        int count = 0;
        if (dtStatusSucceed(q.findPath(start, end, sp, ep, &filter, path.data(), &count, static_cast<int>(path.size()))) && count > 0 &&
            path[static_cast<std::size_t>(count - 1)] == end) {
            ++r.reached[n.layer];
        } else if (std::getenv("CANOPY_NAV_DEBUG") != nullptr && radius < 1.0f) {
            float last[3] = {0, 0, 0};
            if (count > 0) q.closestPointOnPoly(path[static_cast<std::size_t>(count - 1)], ep, last, nullptr);
            int roads = 0;
            for (const terrain::CanopyRoad& rd : s.roads)
                if (s.nodes[static_cast<std::size_t>(rd.from)].x_mm == n.x_mm && s.nodes[static_cast<std::size_t>(rd.from)].z_mm == n.z_mm) ++roads;
                else if (rd.to >= 0 && s.nodes[static_cast<std::size_t>(rd.to)].x_mm == n.x_mm && s.nodes[static_cast<std::size_t>(rd.to)].z_mm == n.z_mm) ++roads;
            std::printf("  unreached: node (%.1f, %.1f, %.1f) layer %d kind %d roads %d; path ends at (%.1f, %.1f, %.1f)\n", n.x_mm / 1e3, y,
                n.z_mm / 1e3, n.layer, static_cast<int>(n.kind), roads, last[0], last[1], last[2]);
        }
    }
    dtFreeNavMesh(nav);
    return r;
}

// K5: the canopy in the navmesh -- every tree node is on the navmesh at its
// layer and a ground agent paths up to it (only by entrance spirals and
// ground ramps: nothing else leaves the ground); wide bodies too (D3).
void navmesh() {
    const terrain::CanopyParams p;
    // relief, seed. +-20 m seeds 6 and 10 failed full reach before
    // 2026-12-04 (a spiral's top cut off from its ring; watershed regions
    // losing ramp): 12 of 30 noise maps failed then. Seed 20 failed after
    // that fix (four layer-2 roads left no room on a ring for its mouth); the
    // layout now keeps that room, and all 30 reach.
    const std::int32_t cases[][2] = {{0, 3}, {20, 3}, {20, 4}, {20, 5}, {20, 6}, {20, 10}, {20, 20}};
    for (const auto& [relief, seed] : cases) {
        Map m = make_map(relief, seed);
        m.recipe.program.modules.push_back({terrain::kModuleCanopy, terrain::kCanopyVersion, terrain::encode(p)});
        std::string error;
        require(terrain::add_canopy_structures(&m.recipe, m.heights, m.region, &error));
        terrain::CanopyParams pp;
        terrain::CanopyStructures s;
        bool has = false;
        require(terrain::recipe_canopy(m.recipe, &pp, &s, &has, &error) && has);
        terrain::StaticExtras extras;
        require(terrain::canopy_extras_for_recipe(m.recipe, m.heights, &extras, &has, &error) && has);
        std::vector<std::uint8_t> blocked(m.heights.cm.size(), 0);
        terrain::mark_canopy_blocked(s.trunks, p.flare_q16, kN, kN, terrain::SampleBox{0, 0, kN, kN}, &blocked);
        const NavResult ground = bake_and_walk(m, s, p, blocked, nullptr, 0.6f);
        require(ground.found[1] == 0 && ground.found[2] == 0);   // without the canopy, nothing up there
        const NavResult with = bake_and_walk(m, s, p, blocked, &extras, 0.6f);
        const NavResult wide = bake_and_walk(m, s, p, blocked, &extras, 3.0f);
        std::printf("navmesh +-%d m seed %d: ground only %u polys %.0f ms %.2f MB; with canopy %u polys %.0f ms %.2f MB; "
                    "nodes found / reached L1 %d/%d of %d, L2 %d/%d of %d; wide (r 3 m) L1 %d/%d, L2 %d/%d\n",
            relief, seed, ground.polys, ground.ms, ground.bytes / 1e6, with.polys, with.ms, with.bytes / 1e6, with.found[1], with.reached[1],
            with.total[1], with.found[2], with.reached[2], with.total[2], wide.found[1], wide.reached[1], wide.found[2], wide.reached[2]);
        require(with.found[1] == with.total[1] && with.reached[1] == with.total[1]);
        require(with.found[2] == with.total[2] && with.reached[2] == with.total[2]);
    }
}

// The root flare is a cone units walk over (user 2026-12-04), not a ring wall
// around the trunk: halfway up its slope the navmesh is there, at the cone's
// height, and it connects to the ground past the rim. As a straight cylinder
// (6 m high) every one of these points was inside a solid.
void flare_walkable() {
    const terrain::CanopyParams p;
    Map m = make_map(0, 3);
    m.recipe.program.modules.push_back({terrain::kModuleCanopy, terrain::kCanopyVersion, terrain::encode(p)});
    std::string error;
    require(terrain::add_canopy_structures(&m.recipe, m.heights, m.region, &error));
    terrain::CanopyParams pp;
    terrain::CanopyStructures s;
    bool has = false;
    require(terrain::recipe_canopy(m.recipe, &pp, &s, &has, &error) && has);
    terrain::StaticExtras extras;
    require(terrain::canopy_extras_for_recipe(m.recipe, m.heights, &extras, &has, &error) && has);
    std::vector<std::uint8_t> blocked(m.heights.cm.size(), 0);
    terrain::mark_canopy_blocked(s.trunks, p.flare_q16, kN, kN, terrain::SampleBox{0, 0, kN, kN}, &blocked);
    terrain::NavBakeParams np;
    np.agent_radius = 0.6f;
    np.blocked = &blocked;
    np.extras = &extras;
    terrain::NavBakeStats st;
    dtNavMesh* nav = terrain::bake_terrain_navmesh(m.heights, np, &st, &error);
    require(nav != nullptr);
    dtNavMeshQuery q;
    require(dtStatusSucceed(q.init(nav, 4096)));
    dtQueryFilter filter;
    std::vector<dtPolyRef> path(4096);
    int flares = 0, on = 0, connected = 0;
    double steepest = 0.0;
    for (const terrain::StaticCylinder& c : extras.cylinders) {
        if (!c.tapered()) continue;
        ++flares;
        const double bottom_r = c.radius_mm / 1000.0, top_r = c.top_radius_mm / 1000.0;
        const double y0 = c.bottom_mm / 1000.0, y1 = c.top_mm / 1000.0;
        steepest = std::max(steepest, std::atan((y1 - y0) / (bottom_r - top_r)) * 57.2957795);
        const double rim = top_r * p.flare_q16 / 65536.0;
        const double mid = (top_r + rim) / 2.0;
        const double cone_y = y0 + (bottom_r - mid) / (bottom_r - top_r) * (y1 - y0);
        for (int k = 0; k < 4; ++k) {
            const double a = k * 1.5707963 + 0.3;
            const float at[3] = {static_cast<float>(c.x_mm / 1000.0 + mid * std::cos(a)), static_cast<float>(cone_y),
                static_cast<float>(c.z_mm / 1000.0 + mid * std::sin(a))};
            const float ext[3] = {0.3f, 0.75f, 0.3f};
            dtPolyRef ref = 0;
            float hit[3];
            // Within the navmesh's height detail of a 16-facet cone (measured
            // up to 0.7 m off the exact cone); the old cylinder had nothing here.
            if (!dtStatusSucceed(q.findNearestPoly(at, ext, &filter, &ref, hit)) || ref == 0 || std::abs(hit[1] - at[1]) > 0.75f) continue;
            ++on;
            const double out = rim + 3.0;
            const float beyond[3] = {static_cast<float>(c.x_mm / 1000.0 + out * std::cos(a)), static_cast<float>(cone_y),
                static_cast<float>(c.z_mm / 1000.0 + out * std::sin(a))};
            const float wide[3] = {1.0f, 6.0f, 1.0f};
            dtPolyRef end = 0;
            float ep[3];
            int count = 0;
            if (dtStatusSucceed(q.findNearestPoly(beyond, wide, &filter, &end, ep)) && end != 0 &&
                dtStatusSucceed(q.findPath(ref, end, hit, ep, &filter, path.data(), &count, static_cast<int>(path.size()))) && count > 0 &&
                path[static_cast<std::size_t>(count - 1)] == end)
                ++connected;
        }
    }
    dtFreeNavMesh(nav);
    std::printf("flare: %d flares at %.1f deg, halfway up the slope on the navmesh %d/%d, connected to the ground past the rim %d\n", flares,
        steepest, on, flares * 4, connected);
    require(flares > 0);
    require(steepest < 40.0);
    // The odd point's height detail is further off than that: up to 4 of 204
    // on the eight maps of seeds 3-10, flat slabs or half tubes (2026-12-21).
    require(on >= flares * 4 - flares * 4 / 50);
    require(connected == on);
}

struct Forest {
    Map m;
    terrain::CanopyParams p;
    terrain::CanopyStructures s;
    terrain::StaticExtras extras;
};

Forest make_forest(std::int32_t relief, std::int32_t seed) {
    Forest f;
    f.m = make_map(relief, seed);
    f.m.recipe.program.modules.push_back({terrain::kModuleCanopy, terrain::kCanopyVersion, terrain::encode(f.p)});
    std::string error;
    require(terrain::add_canopy_structures(&f.m.recipe, f.m.heights, f.m.region, &error));
    bool has = false;
    terrain::CanopyParams pp;
    require(terrain::recipe_canopy(f.m.recipe, &pp, &f.s, &has, &error) && has);
    require(terrain::canopy_extras_for_recipe(f.m.recipe, f.m.heights, &f.extras, &has, &error) && has);
    return f;
}

// Bake with these extras and run the accept check against this recipe.
terrain::NavCheck bake_and_check(const Map& m, const terrain::CanopyStructures& s, const terrain::StaticExtras& extras) {
    std::vector<std::uint8_t> blocked(m.heights.cm.size(), 0);
    terrain::mark_canopy_blocked(s.trunks, terrain::CanopyParams{}.flare_q16, kN, kN, terrain::SampleBox{0, 0, kN, kN}, &blocked);
    terrain::NavBakeParams np;
    np.blocked = &blocked;
    np.extras = &extras;
    terrain::NavBakeStats st;
    std::string error;
    dtNavMesh* nav = terrain::bake_terrain_navmesh(m.heights, np, &st, &error);
    require(nav != nullptr);
    terrain::NavCheck c;
    require(terrain::check_terrain_navmesh(*nav, m.heights, m.recipe, terrain::TerrainLibrary{}, &c, &error));
    dtFreeNavMesh(nav);
    return c;
}

// The recipe's canopy blocks replaced by these structures.
void put_structures(Map* m, const terrain::CanopyStructures& s) {
    auto& st = m->recipe.program.structures;
    st.erase(std::remove_if(st.begin(), st.end(), [](const terrain::ProgramBlock& b) { return b.id == terrain::kModuleCanopy; }), st.end());
    for (terrain::ProgramBlock& b : terrain::encode_canopy(s)) st.push_back(std::move(b));
}

bool has(const std::vector<std::int32_t>& v, std::int32_t k) { return std::find(v.begin(), v.end(), k) != v.end(); }

// K6: the accept check probes every canopy node on its layer; each of the four
// ways the navspike found a canopy breaking (spec §20.3) is caught.
void accept_check() {
    Forest f = make_forest(20, 3);
    const terrain::NavCheck clean = bake_and_check(f.m, f.s, f.extras);
    require(clean.tree_nodes == f.s.nodes.size() && clean.tree_nodes_reached == clean.tree_nodes && clean.tree_unreached.empty());
    std::printf("accept: clean canopy %u/%u nodes reached (ground reach %.4f, islands %u)\n", clean.tree_nodes_reached, clean.tree_nodes,
        clean.reach_fraction(), clean.islands);

    std::int32_t tip = -1;
    for (std::size_t k = 0; k < f.s.nodes.size() && tip < 0; ++k)
        if (f.s.nodes[k].kind == terrain::CanopyNodeKind::kTip) tip = static_cast<std::int32_t>(k);
    require(tip >= 0);
    const terrain::CanopyNode& t = f.s.nodes[static_cast<std::size_t>(tip)];
    const std::int64_t pad = f.p.road_width_mm / 2 + 600 + 10;

    // 1. Inverted winding: every face points down.
    {
        terrain::StaticExtras e = f.extras;
        for (std::size_t k = 0; k + 2 < e.mesh.indices.size(); k += 3) std::swap(e.mesh.indices[k + 1], e.mesh.indices[k + 2]);
        const terrain::NavCheck c = bake_and_check(f.m, f.s, e);
        require(c.tree_nodes_reached == 0);
        std::printf("accept: 1 inverted winding -> %u/%u reached\n", c.tree_nodes_reached, c.tree_nodes);
    }
    // 2. A flat platform at another height than the road end: the tip's pad 1.5 m up.
    {
        terrain::StaticExtras e = f.extras;
        for (std::size_t k = 0; k + 2 < e.mesh.vertices_mm.size(); k += 3) {
            const std::int64_t dx = e.mesh.vertices_mm[k] - t.x_mm, dz = e.mesh.vertices_mm[k + 2] - t.z_mm, y = e.mesh.vertices_mm[k + 1];
            if (dx * dx + dz * dz <= pad * pad && y >= t.y_mm - 3000 && y <= t.y_mm + 1000) e.mesh.vertices_mm[k + 1] += 1500;
        }
        Map m = f.m;
        terrain::CanopyStructures s = f.s;
        s.nodes[static_cast<std::size_t>(tip)].y_mm += 1500;
        put_structures(&m, s);
        const terrain::NavCheck c = bake_and_check(m, s, e);
        require(has(c.tree_unreached, tip) && c.tree_reach_fraction() < 1.0);
        std::printf("accept: 2 platform step -> %u/%u reached, the tip among them: no\n", c.tree_nodes_reached, c.tree_nodes);
    }
    // 3. Feet off the ground: everything within 1 m of the ground lifted 2.5 m.
    {
        terrain::StaticExtras e = f.extras;
        for (std::size_t k = 0; k + 2 < e.mesh.vertices_mm.size(); k += 3) {
            const std::int64_t x = e.mesh.vertices_mm[k], z = e.mesh.vertices_mm[k + 2];
            const std::int32_t i = static_cast<std::int32_t>(std::clamp<std::int64_t>((x + 324000) / 300, 0, kN - 1));
            const std::int32_t j = static_cast<std::int32_t>(std::clamp<std::int64_t>((z + 324000) / 300, 0, kN - 1));
            if (e.mesh.vertices_mm[k + 1] < f.m.heights.at(i, j) * 10 + 1000) e.mesh.vertices_mm[k + 1] += 2500;
        }
        const terrain::NavCheck c = bake_and_check(f.m, f.s, e);
        require(c.tree_nodes_reached == 0);
        std::printf("accept: 3 floating feet -> %u/%u reached\n", c.tree_nodes_reached, c.tree_nodes);
    }
    // Without nav_fill the tubes are hollow to Recast: the ground inside the
    // buried part of a ramp or a spiral's foot becomes rooms nobody reaches.
    {
        terrain::StaticExtras e = f.extras;
        e.nav_fill = {};
        const terrain::NavCheck c = bake_and_check(f.m, f.s, e);
        require(c.unreachable_area_m2 > clean.unreachable_area_m2 + 50.0);
        std::printf("accept: hollow tubes -> %.0f m2 of ground unreachable, %.0f with nav_fill\n", c.unreachable_area_m2, clean.unreachable_area_m2);
    }
    // 4. No headroom: a slab 1.5 m over the tip's pad.
    {
        terrain::StaticExtras e = f.extras;
        const std::uint32_t base = static_cast<std::uint32_t>(e.mesh.vertices_mm.size() / 3);
        const std::int32_t h = 7000, y = t.y_mm + 1500;
        for (const auto& [dx, dz] : {std::pair{-h, -h}, std::pair{h, -h}, std::pair{h, h}, std::pair{-h, h}})
            e.mesh.vertices_mm.insert(e.mesh.vertices_mm.end(), {t.x_mm + dx, y, t.z_mm + dz});
        e.mesh.indices.insert(e.mesh.indices.end(), {base, base + 3, base + 2, base, base + 2, base + 1});
        const terrain::NavCheck c = bake_and_check(f.m, f.s, e);
        require(has(c.tree_unreached, tip));
        std::printf("accept: 4 low headroom -> %u/%u reached, the tip among them: no\n", c.tree_nodes_reached, c.tree_nodes);
    }
}

// K6: the fallback takes the piece of an unreachable layer 2 node out and
// generates again; nothing of that piece remains and the rest is reached.
void fallback() {
    Forest f = make_forest(20, 4);
    std::string error;
    terrain::CanopyField field;
    require(terrain::build_canopy_field(f.m.recipe, f.m.heights, f.m.region, f.p, {}, &field, &error));
    std::int32_t l2 = -1, l1 = -1;
    for (std::size_t k = 0; k < f.s.nodes.size(); ++k) {
        if (f.s.nodes[k].layer == 2 && f.s.nodes[k].kind == terrain::CanopyNodeKind::kNode && l2 < 0) l2 = static_cast<std::int32_t>(k);
        if (f.s.nodes[k].layer == 1 && l1 < 0) l1 = static_cast<std::int32_t>(k);
    }
    require(l2 >= 0 && l1 >= 0);
    const std::int32_t piece = field.piece[field.cell(f.s.nodes[static_cast<std::size_t>(l2)].x_mm, f.s.nodes[static_cast<std::size_t>(l2)].z_mm)];
    std::vector<std::int32_t> dropped;
    bool rebuilt = false;
    const std::int32_t only_l1[] = {l1};
    require(terrain::canopy_fallback(&f.m.recipe, f.m.heights, f.m.region, only_l1, &dropped, &rebuilt, &error) && !rebuilt && dropped.empty());
    const std::int32_t node[] = {l2};
    require(terrain::canopy_fallback(&f.m.recipe, f.m.heights, f.m.region, node, &dropped, &rebuilt, &error) && rebuilt);
    require(dropped.size() == 1 && dropped[0] == piece);
    terrain::CanopyStructures s;
    terrain::CanopyParams pp;
    bool has_it = false;
    require(terrain::recipe_canopy(f.m.recipe, &pp, &s, &has_it, &error) && has_it);
    int l2_after = 0;
    for (const terrain::CanopyNode& n : s.nodes) {
        if (n.layer != 2) continue;
        ++l2_after;
        require(field.piece[field.cell(n.x_mm, n.z_mm)] != piece);
    }
    terrain::StaticExtras e;
    require(terrain::canopy_extras_for_recipe(f.m.recipe, f.m.heights, &e, &has_it, &error) && has_it);
    const terrain::NavCheck c = bake_and_check(f.m, s, e);
    for (const std::int32_t k : c.tree_unreached)
        std::printf("  after the fallback, unreached: node %d layer %d kind %d at (%.1f, %.1f, %.1f)\n", k, s.nodes[static_cast<std::size_t>(k)].layer,
            static_cast<int>(s.nodes[static_cast<std::size_t>(k)].kind), s.nodes[static_cast<std::size_t>(k)].x_mm / 1e3,
            s.nodes[static_cast<std::size_t>(k)].y_mm / 1e3, s.nodes[static_cast<std::size_t>(k)].z_mm / 1e3);
    require(c.tree_unreached.empty());
    std::printf("fallback: piece %d (%.1f ha) dropped; layer 2 nodes %zu -> %d; all %u nodes reached after the rebuild\n", piece,
        field.piece_m2[static_cast<std::size_t>(piece)] / 1e4,
        static_cast<std::size_t>(std::count_if(f.s.nodes.begin(), f.s.nodes.end(), [](const terrain::CanopyNode& n) { return n.layer == 2; })),
        l2_after, c.tree_nodes);
    // Asking again for the same piece changes nothing.
    require(terrain::canopy_fallback(&f.m.recipe, f.m.heights, f.m.region, node, &dropped, &rebuilt, &error) && !rebuilt);
}

// K6 / D2 (CANOPY_D2_MEASURE=1): layer 2 area kept after the accept check's
// fallback, across relief and seeds -- the numbers the layer-1-only threshold
// is set from.
void d2_measure() {
    if (std::getenv("CANOPY_D2_MEASURE") == nullptr) return;
    for (const std::int32_t relief : {10, 20, 30, 40})
        for (const std::int32_t seed : {3, 4, 5, 6}) {
            Forest f = make_forest(relief, seed);
            terrain::CanopyReport rep;
            {
                // The generation's own measure of layer 2 (before the navmesh).
                Map m = make_map(relief, seed);
                m.recipe.program.modules.push_back({terrain::kModuleCanopy, terrain::kCanopyVersion, terrain::encode(f.p)});
                std::string error;
                require(terrain::add_canopy_structures(&m.recipe, m.heights, m.region, &error, &rep));
            }
            std::vector<std::int32_t> dropped;
            int passes = 0;
            terrain::NavCheck c;
            for (;; ++passes) {
                terrain::CanopyStructures s;
                terrain::CanopyParams pp;
                terrain::StaticExtras e;
                bool has = false;
                std::string error;
                require(terrain::recipe_canopy(f.m.recipe, &pp, &s, &has, &error) && has);
                require(terrain::canopy_extras_for_recipe(f.m.recipe, f.m.heights, &e, &has, &error) && has);
                c = bake_and_check(f.m, s, e);
                if (c.tree_unreached.empty() || passes >= 3) break;
                bool rebuilt = false;
                require(terrain::canopy_fallback(&f.m.recipe, f.m.heights, f.m.region, c.tree_unreached, &dropped, &rebuilt, &error));
                if (!rebuilt) break;
            }
            terrain::CanopyField field;
            std::string error;
            require(terrain::build_canopy_field(f.m.recipe, f.m.heights, f.m.region, f.p, {}, &field, &error));
            double lost = 0;
            for (const std::int32_t pc : dropped) lost += field.piece_m2[static_cast<std::size_t>(pc)];
            std::printf("d2: relief +-%d m seed %d: L2 %.1f ha, generation kept %.1f, navmesh dropped %zu pieces (%.1f ha) in %d passes; "
                "nodes %u/%u reached\n",
                relief, seed, rep.layer2_all_m2 / 1e4, rep.layer2_kept_m2 / 1e4, dropped.size(), lost / 1e4, passes, c.tree_nodes_reached, c.tree_nodes);
            if (!c.tree_unreached.empty()) {
                terrain::CanopyStructures s;
                terrain::CanopyParams pp;
                bool has = false;
                require(terrain::recipe_canopy(f.m.recipe, &pp, &s, &has, &error) && has);
                for (const std::int32_t k : c.tree_unreached) {
                    const terrain::CanopyNode& n = s.nodes[static_cast<std::size_t>(k)];
                    std::printf("    unreached node %d: layer %d kind %d at (%.1f, %.1f, %.1f)\n", k, n.layer, static_cast<int>(n.kind), n.x_mm / 1e3,
                        n.y_mm / 1e3, n.z_mm / 1e3);
                }
            }
        }
}

// Entrance spirals climb at most 3 turns (issue_20261204_043043: 3.2-4.2
// turns where hills outside the forest lifted the layers at its edge): the
// layout lowers the layers around such an entrance, unless hills around it
// stop the lowering (counted in entrances_over_turns).
void entrance_turns() {
    const terrain::CanopyParams p;
    const double rm = (2.0 * p.trunk_radius_mm + p.ring_band_mm) / 2.0;
    const double rise_per_turn = p.spiral_grade_q16 / 65536.0 * 2.0 * 3.14159265358979 * rm;   // mm
    int lowered = 0, entrances = 0;
    double most = 0;
    for (const auto& [relief, seed] : {std::pair{0, 3}, std::pair{20, 3}, std::pair{20, 5}, std::pair{30, 3}}) {
        const Map m = make_map(relief, seed);
        terrain::CanopyStructures s;
        terrain::CanopyReport rep;
        std::string error;
        require(terrain::generate_canopy(m.recipe, m.heights, m.region, p, &s, &rep, &error));
        int over = 0;
        for (const terrain::CanopyNode& n : s.nodes) {
            if (n.kind != terrain::CanopyNodeKind::kAnchor || s.anchors[static_cast<std::size_t>(n.anchor)].low != 0) continue;
            double ground = 1e18;
            for (int k = 0; k < 64; ++k) {
                const double x = n.x_mm + rm * std::cos(k * 3.14159265358979 / 32), z = n.z_mm + rm * std::sin(k * 3.14159265358979 / 32);
                const auto i = static_cast<std::int32_t>(std::lround(x / 300.0 + (kN - 1) / 2.0)), j = static_cast<std::int32_t>(std::lround(z / 300.0 + (kN - 1) / 2.0));
                ground = std::min(ground, m.heights.at(i, j) * 10.0);
            }
            const double turns = (n.y_mm - ground) / rise_per_turn;
            most = std::max(most, turns);
            ++entrances;
            if (turns > 3.02) ++over;   // 0.3 m sampled ground vs the layout's bilinear
        }
        std::printf("entrance turns +-%d m seed %d: %d entrances, %d lowered, %d over 3 turns (reported %d)\n", relief, seed,
            rep.layout.entrances, rep.layout.entrances_lowered, over, rep.layout.entrances_over_turns);
        require(over <= rep.layout.entrances_over_turns);
        lowered += rep.layout.entrances_lowered;
    }
    std::printf("entrance turns: %d entrances, %d lowered, most %.2f turns\n", entrances, lowered, most);
    require(lowered > 0);   // the cases do exercise the lowering
}

}  // namespace

int main() {
    params_and_module();
    field();
    drops_and_layer1_only();
    layout();
    generation();
    entrance_turns();
    geometry();
    shape();
    short_ways();
    navmesh();
    flare_walkable();
    accept_check();
    fallback();
    d2_measure();
    std::printf("terrain_canopy_test passed\n");
    return 0;
}
