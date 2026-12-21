#include "game_server/src/terrain/terrain_canopy_format.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace network_example::game_server::terrain {
namespace {

static_assert(sizeof(CanopyParams) % 4 == 0, "CanopyParams is consecutive i32");
constexpr std::size_t kParamCount = sizeof(CanopyParams) / 4;

enum Record : std::uint8_t { kHeader = 0, kAnchor = 1, kNode = 2, kRoad = 3, kTrunk = 4 };

double bez(double t, double a, double b, double c, double d) {
    const double u = 1 - t;
    return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * d;
}

struct Writer {
    std::vector<std::uint8_t> b;
    void u8(std::uint8_t v) { b.push_back(v); }
    void i32(std::int32_t v) {
        for (int k = 0; k < 4; ++k) b.push_back(static_cast<std::uint8_t>(static_cast<std::uint32_t>(v) >> (8 * k)));
    }
};

struct Reader {
    std::span<const std::uint8_t> b;
    std::size_t at = 0;
    bool ok = true;
    std::uint8_t u8() {
        if (at + 1 > b.size()) { ok = false; return 0; }
        return b[at++];
    }
    std::int32_t i32() {
        if (at + 4 > b.size()) { ok = false; at = b.size(); return 0; }
        std::uint32_t x = 0;
        for (int k = 0; k < 4; ++k) x |= static_cast<std::uint32_t>(b[at++]) << (8 * k);
        return static_cast<std::int32_t>(x);
    }
    bool done() const { return ok && at == b.size(); }
};

class CanopyInst final : public ModuleInstance {
public:
    CanopyInst(std::vector<CanopyTrunk> trunks, std::int32_t flare_q16) : trunks_(std::move(trunks)), flare_q16_(flare_q16) {}
    void apply(const ModuleContext&, const SampleBox& core, const BiomeFields&, BiomeFields* out) const override {
        mark_canopy_blocked(trunks_, flare_q16_, out->nx, out->nz, core, &out->blocked);
    }

private:
    std::vector<CanopyTrunk> trunks_;
    std::int32_t flare_q16_;
};

class CanopyModule final : public Module {
public:
    std::uint8_t id() const override { return kModuleCanopy; }
    std::uint8_t version() const override { return kCanopyVersion; }
    // Last, after sand (the overlay runs by id): the canopy must not change
    // the heights, and sand skips blocked samples -- at the structures
    // stage a client composed the trunk interiors without sand, the server
    // (which composed before generating the canopy) with it (K7).
    ModuleStage stage() const override { return ModuleStage::kOverlay; }
    std::uint32_t writes() const override { return kFieldBlocked; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext&, const ProgramBlock* params,
        std::span<const ProgramBlock* const> structures, std::string* error) const override {
        CanopyParams p;
        if (params != nullptr && !terrain::decode(params->payload, &p)) {
            *error = "canopy module: bad parameter block";
            return nullptr;
        }
        CanopyStructures s;
        if (!structures.empty() && !decode_canopy(structures, &s, error)) return nullptr;
        return std::make_unique<CanopyInst>(std::move(s.trunks), p.flare_q16);
    }
};

}  // namespace

std::vector<std::uint8_t> encode(const CanopyParams& p) {
    std::int32_t v[kParamCount];
    std::memcpy(v, &p, sizeof(v));
    std::vector<std::uint8_t> out;
    out.reserve(sizeof(v));
    for (const std::int32_t x : v)
        for (int k = 0; k < 4; ++k) out.push_back(static_cast<std::uint8_t>(static_cast<std::uint32_t>(x) >> (8 * k)));
    return out;
}

bool decode(std::span<const std::uint8_t> b, CanopyParams* p) {
    if (b.size() != kParamCount * 4) return false;
    std::int32_t v[kParamCount];
    for (std::size_t i = 0; i < kParamCount; ++i) {
        std::uint32_t x = 0;
        for (int k = 0; k < 4; ++k) x |= static_cast<std::uint32_t>(b[4 * i + k]) << (8 * k);
        v[i] = static_cast<std::int32_t>(x);
    }
    std::memcpy(p, v, sizeof(v));
    return true;
}

std::vector<ProgramBlock> encode_canopy(const CanopyStructures& s) {
    std::vector<ProgramBlock> out;
    auto put = [&](Writer& w) { out.push_back({kModuleCanopy, kCanopyVersion, std::move(w.b)}); };
    {
        Writer w;
        w.u8(kHeader);
        w.i32(s.sigma_mm);
        w.i32(s.margin_mm);
        w.u8(s.layer1_only ? 1 : 0);
        w.i32(static_cast<std::int32_t>(s.mesh_hash & 0xffffffffu));
        w.i32(static_cast<std::int32_t>(s.mesh_hash >> 32));
        put(w);
    }
    for (const CanopyAnchor& a : s.anchors) {
        Writer w;
        w.u8(kAnchor);
        w.i32(a.x_mm);
        w.i32(a.z_mm);
        w.u8(a.low);
        w.u8(a.high);
        put(w);
    }
    for (const CanopyNode& n : s.nodes) {
        Writer w;
        w.u8(kNode);
        w.i32(n.x_mm);
        w.i32(n.z_mm);
        w.u8(n.layer);
        w.u8(static_cast<std::uint8_t>(n.kind));
        w.i32(n.anchor);
        w.i32(n.disc_radius_mm);
        w.i32(n.y_mm);
        put(w);
    }
    for (const CanopyRoad& r : s.roads) {
        Writer w;
        w.u8(kRoad);
        w.u8(static_cast<std::uint8_t>(r.kind));
        w.u8(r.layer);
        w.i32(r.from);
        w.i32(r.to);
        for (const auto& c : r.ctrl_mm) { w.i32(c[0]); w.i32(c[1]); }
        for (const std::int32_t y : r.y_mm) w.i32(y);
        put(w);
    }
    for (const CanopyTrunk& t : s.trunks) {
        Writer w;
        w.u8(kTrunk);
        w.i32(t.x_mm);
        w.i32(t.z_mm);
        w.i32(t.radius_mm);
        w.u8(static_cast<std::uint8_t>(t.kind));
        put(w);
    }
    return out;
}

bool decode_canopy(std::span<const ProgramBlock* const> blocks, CanopyStructures* out, std::string* error) {
    *out = CanopyStructures{};
    CanopyStructures& s = *out;
    auto fail = [&](const char* why) {
        *error = std::string("canopy structures: ") + why;
        return false;
    };
    int last = -1;
    for (const ProgramBlock* b : blocks) {
        if (b->id != kModuleCanopy || b->version != kCanopyVersion) return fail("foreign block or version");
        Reader r{b->payload};
        const std::uint8_t kind = r.u8();
        if (!r.ok || kind > kTrunk) return fail("unknown record");
        if (static_cast<int>(kind) < last || (last < 0) != (kind == kHeader) || (kind == kHeader && last >= 0))
            return fail("records out of order");
        last = kind;
        switch (kind) {
        case kHeader:
            s.sigma_mm = r.i32();
            s.margin_mm = r.i32();
            s.layer1_only = r.u8() != 0;
            s.mesh_hash = static_cast<std::uint32_t>(r.i32());
            s.mesh_hash |= static_cast<std::uint64_t>(static_cast<std::uint32_t>(r.i32())) << 32;
            break;
        case kAnchor: {
            CanopyAnchor a;
            a.x_mm = r.i32();
            a.z_mm = r.i32();
            a.low = r.u8();
            a.high = r.u8();
            if (a.low > 1 || a.high != a.low + 1) return fail("anchor layers");
            s.anchors.push_back(a);
            break;
        }
        case kNode: {
            CanopyNode n;
            n.x_mm = r.i32();
            n.z_mm = r.i32();
            n.layer = r.u8();
            const std::uint8_t k = r.u8();
            n.anchor = r.i32();
            n.disc_radius_mm = r.i32();
            n.y_mm = r.i32();
            if (n.layer < 1 || n.layer > 2 || k > static_cast<std::uint8_t>(CanopyNodeKind::kTip)) return fail("node layer or kind");
            n.kind = static_cast<CanopyNodeKind>(k);
            const bool anchored = n.kind == CanopyNodeKind::kAnchor;
            if (anchored != (n.anchor >= 0) || n.anchor >= static_cast<std::int32_t>(s.anchors.size())) return fail("node anchor");
            if ((n.kind == CanopyNodeKind::kDisc) != (n.disc_radius_mm > 0)) return fail("disc radius");
            s.nodes.push_back(n);
            break;
        }
        case kRoad: {
            CanopyRoad rd;
            const std::uint8_t k = r.u8();
            rd.layer = r.u8();
            rd.from = r.i32();
            rd.to = r.i32();
            for (auto& c : rd.ctrl_mm) { c[0] = r.i32(); c[1] = r.i32(); }
            for (std::int32_t& y : rd.y_mm) y = r.i32();
            if (k > static_cast<std::uint8_t>(CanopyRoadKind::kGroundRamp) || rd.layer < 1 || rd.layer > 2) return fail("road kind or layer");
            rd.kind = static_cast<CanopyRoadKind>(k);
            const std::int32_t n = static_cast<std::int32_t>(s.nodes.size());
            const bool ramp = rd.kind == CanopyRoadKind::kGroundRamp;
            if (rd.from < 0 || rd.from >= n || (ramp ? rd.to != -1 : (rd.to < 0 || rd.to >= n))) return fail("road ends");
            s.roads.push_back(rd);
            break;
        }
        case kTrunk: {
            CanopyTrunk t;
            t.x_mm = r.i32();
            t.z_mm = r.i32();
            t.radius_mm = r.i32();
            const std::uint8_t k = r.u8();
            if (t.radius_mm <= 0 || k > static_cast<std::uint8_t>(CanopyTrunkKind::kDensity)) return fail("trunk");
            t.kind = static_cast<CanopyTrunkKind>(k);
            s.trunks.push_back(t);
            break;
        }
        default:
            break;
        }
        if (!r.done()) return fail("record size");
    }
    if (last < 0) return fail("no header");
    return true;
}

bool recipe_canopy(const TerrainRecipe& recipe, CanopyParams* params, CanopyStructures* out, bool* has, std::string* error) {
    *has = false;
    std::vector<const ProgramBlock*> blocks;
    for (const ProgramBlock& b : recipe.program.structures)
        if (b.id == kModuleCanopy) blocks.push_back(&b);
    if (!recipe.program.active() || blocks.empty()) return true;
    const ProgramBlock* pb = nullptr;
    for (const ProgramBlock& b : recipe.program.modules)
        if (b.id == kModuleCanopy) pb = &b;
    *params = CanopyParams{};
    if (pb != nullptr && !decode(pb->payload, params)) {
        *error = "canopy: bad parameter block";
        return false;
    }
    if (!decode_canopy(blocks, out, error)) return false;
    *has = true;
    return true;
}

void mark_canopy_blocked(std::span<const CanopyTrunk> trunks, std::int32_t flare_q16, std::int32_t nx, std::int32_t nz,
    const SampleBox& box, std::vector<std::uint8_t>* blocked) {
    const std::int64_t hx = static_cast<std::int64_t>(nx - 1) * kCellMm / 2, hz = static_cast<std::int64_t>(nz - 1) * kCellMm / 2;
    for (const CanopyTrunk& t : trunks) {
        const std::int64_t r = t.kind == CanopyTrunkKind::kEntrance ? t.radius_mm
                                                                     : static_cast<std::int64_t>(t.radius_mm) * std::max(flare_q16, 65536) / 65536;
        const std::int32_t i0 = std::max<std::int64_t>(box.i0, (t.x_mm - r + hx + kCellMm - 1) / kCellMm);
        const std::int32_t i1 = std::min<std::int64_t>(box.i1 - 1, (t.x_mm + r + hx) / kCellMm);
        const std::int32_t j0 = std::max<std::int64_t>(box.j0, (t.z_mm - r + hz + kCellMm - 1) / kCellMm);
        const std::int32_t j1 = std::min<std::int64_t>(box.j1 - 1, (t.z_mm + r + hz) / kCellMm);
        for (std::int32_t j = j0; j <= j1; ++j)
            for (std::int32_t i = i0; i <= i1; ++i) {
                const std::int64_t dx = static_cast<std::int64_t>(i) * kCellMm - hx - t.x_mm, dz = static_cast<std::int64_t>(j) * kCellMm - hz - t.z_mm;
                if (dx * dx + dz * dz <= r * r) (*blocked)[static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i)] = 1;
            }
    }
}

namespace {
const CanopyParamField kCanopyParamFields[] = {
    {"layer1", &CanopyParams::layer1_mm, CanopyParamUnit::kMetres},
    {"layer2", &CanopyParams::layer2_mm, CanopyParamUnit::kMetres},
    {"undulation", &CanopyParams::undulation_mm, CanopyParamUnit::kMetres},
    {"undulation_wl", &CanopyParams::undulation_wl_mm, CanopyParamUnit::kMetres},
    {"road_width", &CanopyParams::road_width_mm, CanopyParamUnit::kMetres},
    {"deck", &CanopyParams::deck_mm, CanopyParamUnit::kMetres},
    {"layer1_depth", &CanopyParams::layer1_depth_mm, CanopyParamUnit::kMetres},
    {"layer2_depth", &CanopyParams::layer2_depth_mm, CanopyParamUnit::kMetres},
    {"grade_check_depth1", &CanopyParams::grade_check_depth1_mm, CanopyParamUnit::kMetres},
    {"grade_check_depth2", &CanopyParams::grade_check_depth2_mm, CanopyParamUnit::kMetres},
    {"sigma_start", &CanopyParams::sigma_start_mm, CanopyParamUnit::kMetres},
    {"sigma_step", &CanopyParams::sigma_step_mm, CanopyParamUnit::kMetres},
    {"sigma_max", &CanopyParams::sigma_max_mm, CanopyParamUnit::kMetres},
    {"road_grade_cap_percent", &CanopyParams::road_grade_cap_q16, CanopyParamUnit::kPercent},
    {"layer2_height_cap", &CanopyParams::layer2_height_cap_mm, CanopyParamUnit::kMetres},
    {"layer2_piece_min_m2", &CanopyParams::layer2_piece_min_m2, CanopyParamUnit::kWhole},
    {"layer2_min_total_m2", &CanopyParams::layer2_min_total_m2, CanopyParamUnit::kWhole},
    {"spiral_grade_percent", &CanopyParams::spiral_grade_q16, CanopyParamUnit::kPercent},
    {"link_grade_percent", &CanopyParams::link_grade_q16, CanopyParamUnit::kPercent},
    {"ramp_grade_percent", &CanopyParams::ramp_grade_q16, CanopyParamUnit::kPercent},
    {"node_spacing1", &CanopyParams::node_spacing1_mm, CanopyParamUnit::kMetres},
    {"node_spacing2", &CanopyParams::node_spacing2_mm, CanopyParamUnit::kMetres},
    {"max_edge", &CanopyParams::max_edge_mm, CanopyParamUnit::kMetres},
    {"extra_edge_percent", &CanopyParams::extra_edge_q16, CanopyParamUnit::kPercent},
    {"dead_end_percent", &CanopyParams::dead_end_q16, CanopyParamUnit::kPercent},
    {"dead_end_min", &CanopyParams::dead_end_min_mm, CanopyParamUnit::kMetres},
    {"dead_end_max", &CanopyParams::dead_end_max_mm, CanopyParamUnit::kMetres},
    {"disc_gap", &CanopyParams::disc_gap_mm, CanopyParamUnit::kMetres},
    {"disc_min", &CanopyParams::disc_min_mm, CanopyParamUnit::kMetres},
    {"disc_max", &CanopyParams::disc_max_mm, CanopyParamUnit::kMetres},
    {"disc_count_max", &CanopyParams::disc_count_max, CanopyParamUnit::kWhole},
    {"trunk_radius", &CanopyParams::trunk_radius_mm, CanopyParamUnit::kMetres},
    {"ring_band", &CanopyParams::ring_band_mm, CanopyParamUnit::kMetres},
    {"entrance_width", &CanopyParams::entrance_width_mm, CanopyParamUnit::kMetres},
    {"spiral_gap", &CanopyParams::spiral_gap_mm, CanopyParamUnit::kMetres},
    {"spiral_depth", &CanopyParams::spiral_depth_mm, CanopyParamUnit::kMetres},
    {"entrance_depth_min", &CanopyParams::entrance_depth_min_mm, CanopyParamUnit::kMetres},
    {"entrance_depth_max", &CanopyParams::entrance_depth_max_mm, CanopyParamUnit::kMetres},
    {"entrance_min", &CanopyParams::entrance_min, CanopyParamUnit::kWhole},
    {"entrance_cap", &CanopyParams::entrance_cap, CanopyParamUnit::kWhole},
    {"entrance_max_edge", &CanopyParams::entrance_max_edge_mm, CanopyParamUnit::kMetres},
    {"link_count", &CanopyParams::link_count, CanopyParamUnit::kWhole},
    {"ground_ramp_count", &CanopyParams::ground_ramp_count, CanopyParamUnit::kWhole},
    {"support_every", &CanopyParams::support_every_mm, CanopyParamUnit::kMetres},
    {"density_spacing", &CanopyParams::density_spacing_mm, CanopyParamUnit::kMetres},
    {"flare_percent", &CanopyParams::flare_q16, CanopyParamUnit::kPercent},
    {"base_gap", &CanopyParams::base_gap_mm, CanopyParamUnit::kMetres},
    {"crossing_gap", &CanopyParams::crossing_gap_mm, CanopyParamUnit::kMetres},
    {"ramp_crossing_gap", &CanopyParams::ramp_crossing_gap_mm, CanopyParamUnit::kMetres},
};
}  // namespace

std::span<const CanopyParamField> canopy_param_fields() { return kCanopyParamFields; }

std::int64_t canopy_param_value(CanopyParamUnit unit, double v) {
    switch (unit) {
    case CanopyParamUnit::kMetres: return std::llround(v * 1000.0);
    case CanopyParamUnit::kPercent: return std::llround(v / 100.0 * 65536.0);
    default: return std::llround(v);
    }
}

std::int64_t canopy_spiral_rise_per_turn_mm(const CanopyParams& p) {
    constexpr std::int64_t kTwoPiQ32 = 26986075409;   // round(2 pi 2^32)
    const std::int64_t middle = (2 * static_cast<std::int64_t>(p.trunk_radius_mm) + p.ring_band_mm) / 2;
    return std::max<std::int64_t>(1, p.spiral_grade_q16 * ((middle * kTwoPiQ32) >> 32) / 65536);
}

std::int64_t canopy_spiral_mouth_q24(const CanopyParams& p) {
    constexpr std::int64_t kTurn = 1 << 24;
    return std::clamp<std::int64_t>((kCanopyThinMm + kCanopyHeadroomMm) * kTurn / canopy_spiral_rise_per_turn_mm(p), kTurn * 30 / 100, kTurn * 3 / 4);
}

std::int64_t canopy_platform_radius_mm(const CanopyNode& n, const CanopyParams& p) {
    switch (n.kind) {
    case CanopyNodeKind::kAnchor: return static_cast<std::int64_t>(p.trunk_radius_mm) + p.ring_band_mm;
    case CanopyNodeKind::kDisc: return n.disc_radius_mm;
    default: return p.road_width_mm / 2 + kCanopyPadMarginMm;
    }
}

void canopy_road_point(const CanopyRoad& road, double t, double* x_mm, double* z_mm) {
    const auto& c = road.ctrl_mm;
    *x_mm = bez(t, c[0][0], c[1][0], c[2][0], c[3][0]);
    *z_mm = bez(t, c[0][1], c[1][1], c[2][1], c[3][1]);
}

double canopy_road_y(const CanopyRoad& road, double t) {
    const double s = std::clamp(t, 0.0, 1.0) * (kCanopyRoadSamples - 1);
    const int i = std::min(static_cast<int>(s), kCanopyRoadSamples - 2);
    return road.y_mm[i] + (road.y_mm[i + 1] - road.y_mm[i]) * (s - i);
}

std::unique_ptr<Module> make_canopy_module() { return std::make_unique<CanopyModule>(); }

}  // namespace network_example::game_server::terrain
