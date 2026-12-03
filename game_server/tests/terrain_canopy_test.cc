// Giantwood canopy generation (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K3) on a
// synthetic 648 m map: the prototype's 4-octave noise ground at +-0 / 6 / 20 /
// 30 m and an enclosed forest of share 0.35.
//
// K3a: the parameter block round-trips and module 8 is built in; the smoothed
// surface the layers follow never dips under the forest ground, sigma grows
// with relief until the layer surfaces are within the 20% cap, layer 1 keeps
// 21 m of clearance, layer 2 room respects its height cap and piece size, the
// fallback's dropped pieces and "layer 1 only" take effect, and the same input
// builds the same field.

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_canopy.h"
#include "game_server/src/terrain/terrain_canopy_layout.h"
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
        require(min_clear >= 21000 - 5);    // layer 24 m - undulation 2 m - deck 1 m (bilinear rounding)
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

}  // namespace

int main() {
    params_and_module();
    field();
    drops_and_layer1_only();
    layout();
    generation();
    std::printf("terrain_canopy_test passed\n");
    return 0;
}
