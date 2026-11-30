#include "game_server/src/terrain/terrain_biome_modules.h"

#include <algorithm>
#include <string>

#include "game_server/src/terrain/terrain_zoning.h"

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t Q = kQ16;

// Q16 unit vectors, 16 directions (the prototype's kDir16).
constexpr std::int64_t kDir16[16][2] = {{65536, 0}, {60547, 25080}, {46341, 46341}, {25080, 60547}, {0, 65536},
    {-25080, 60547}, {-46341, 46341}, {-60547, 25080}, {-65536, 0}, {-60547, -25080}, {-46341, -46341},
    {-25080, -60547}, {0, -65536}, {25080, -60547}, {46341, -46341}, {60547, -25080}};

std::int64_t floor_mod(std::int64_t a, std::int64_t m) { return ((a % m) + m) % m; }

class Out {
public:
    std::vector<std::uint8_t> b;
    void u8(std::uint8_t v) { b.push_back(v); }
    void u16(std::uint16_t v) { u8(static_cast<std::uint8_t>(v)); u8(static_cast<std::uint8_t>(v >> 8)); }
    void i32(std::int32_t v) { const auto u = static_cast<std::uint32_t>(v); for (int k = 0; k < 4; ++k) u8(static_cast<std::uint8_t>(u >> (8 * k))); }
};
class In {
public:
    explicit In(std::span<const std::uint8_t> b) : b_(b) {}
    bool ok(std::size_t size) const { return ok_ && p_ == size && b_.size() == size; }
    std::uint8_t u8() { if (p_ >= b_.size()) { ok_ = false; return 0; } return b_[p_++]; }
    std::uint16_t u16() { const std::uint16_t a = u8(); return static_cast<std::uint16_t>(a | u8() << 8); }
    std::int32_t i32() { std::uint32_t v = 0; for (int k = 0; k < 4; ++k) v |= static_cast<std::uint32_t>(u8()) << (8 * k); return static_cast<std::int32_t>(v); }
private:
    std::span<const std::uint8_t> b_;
    std::size_t p_ = 0;
    bool ok_ = true;
};

// The zone index whose feature is f, or -1.
int zone_of(const GroundProgram& p, std::uint8_t f) {
    for (int z = 0; z < p.feature_count; ++z)
        if (p.feature_ids[z] == f) return z;
    return -1;
}

std::size_t at(const ModuleContext& c, std::int32_t i, std::int32_t j) {
    return static_cast<std::size_t>(j) * static_cast<std::size_t>(c.nx) + static_cast<std::size_t>(i);
}

// ---- 1 sand: undulation everywhere but on outcrops, under the spawn pad.
struct SandInst : ModuleInstance {
    SandParams p;
    std::int32_t seed = 0;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        for (std::int32_t j = b.j0; j < b.j1; ++j)
            for (std::int32_t i = b.i0; i < b.i1; ++i) {
                const std::size_t s = at(c, i, j);
                if (out->blocked[s]) continue;
                const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
                out->overlay_mm[s] += static_cast<std::int32_t>(sand_mm(p, x, z, seed) * spawn_pad_q16(x, z, c.edge_x_mm, c.edge_z_mm) / Q);
            }
    }
};
struct SandModule : Module {
    std::uint8_t id() const override { return kModuleSand; }
    std::uint8_t version() const override { return 1; }
    ModuleStage stage() const override { return ModuleStage::kOverlay; }
    std::uint32_t writes() const override { return kFieldOverlay; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext& c, const ProgramBlock* params, std::span<const ProgramBlock* const>,
        std::string* error) const override {
        auto inst = std::make_unique<SandInst>();
        if (params == nullptr || !terrain::decode(params->payload, &inst->p) || inst->p.wavelength_mm <= 0) {
            *error = "sand module: bad parameters";
            return nullptr;
        }
        inst->seed = module_noise_seed(c, kModuleSand, 0);
        return inst;
    }
};

// ---- 3 plain steps: terraces inside the plain, fading at its border and
// under the spawn pad; their edges take the plain's cliff share.
struct PlainInst : ModuleInstance {
    PlainStepParams p;
    std::int32_t seed = 0;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        const int zp = zone_of(c.program, kFeaturePlain);
        if (zp < 0 || p.steps == 0) return;
        const std::int32_t half = c.program.blend_mm / 2;
        const ZoneDistance din = zone_distance(c.region, c.nx, c.nz, b, static_cast<std::uint8_t>(zp), true, half);
        const ZoneDistance dout = zone_distance(c.region, c.nx, c.nz, b, static_cast<std::uint8_t>(zp), false, half);
        for (std::int32_t j = b.j0; j < b.j1; ++j)
            for (std::int32_t i = b.i0; i < b.i1; ++i) {
                const std::size_t s = at(c, i, j);
                const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
                std::int64_t w = feature_weight_q16(c.region[s] == zp, din.at(i, j), dout.at(i, j), half, -1);
                w = w * spawn_pad_q16(x, z, c.edge_x_mm, c.edge_z_mm) / Q;
                if (w <= Q / 2) continue;   // steps stay inside the plain
                const std::int64_t wi = (w - Q / 2) * 2;
                out->level[s] = static_cast<std::uint8_t>(out->level[s] + plain_step_levels(p, x, z, seed) * wi / Q);
                out->cliff_q16[s] = static_cast<std::uint16_t>(p.cliff_q16 * wi / Q);
            }
    }
};
struct PlainModule : Module {
    std::uint8_t id() const override { return kModulePlainSteps; }
    std::uint8_t version() const override { return 1; }
    ModuleStage stage() const override { return ModuleStage::kLevels; }
    std::uint32_t writes() const override { return kFieldLevel | kFieldCliff; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext& c, const ProgramBlock* params, std::span<const ProgramBlock* const>,
        std::string* error) const override {
        auto inst = std::make_unique<PlainInst>();
        if (params == nullptr || !terrain::decode(params->payload, &inst->p) || inst->p.wavelength_mm <= 0 || inst->p.steps > 3) {
            *error = "plain steps module: bad parameters";
            return nullptr;
        }
        inst->seed = module_noise_seed(c, kModulePlainSteps, 0);
        return inst;
    }
};

// ---- 4 dunes: by the dune zone's weight (zero in and against rock), no
// stamps where they stand over 0.5 m, under the spawn pad.
struct DunesInst : ModuleInstance {
    DuneParams p;
    std::int32_t seed_main = 0, seed_secondary = 0;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        const int zd = zone_of(c.program, kFeatureDunes);
        if (zd < 0) return;
        const int zr = zone_of(c.program, kFeatureRock);
        const std::int32_t half = c.program.blend_mm / 2;
        const ZoneDistance din = zone_distance(c.region, c.nx, c.nz, b, static_cast<std::uint8_t>(zd), true, half);
        const ZoneDistance dout = zone_distance(c.region, c.nx, c.nz, b, static_cast<std::uint8_t>(zd), false, half);
        ZoneDistance drock;
        if (zr >= 0) drock = zone_distance(c.region, c.nx, c.nz, b, static_cast<std::uint8_t>(zr), false, half);
        for (std::int32_t j = b.j0; j < b.j1; ++j)
            for (std::int32_t i = b.i0; i < b.i1; ++i) {
                const std::size_t s = at(c, i, j);
                if (out->blocked[s]) continue;   // outcrops carry no sand
                if (zr >= 0 && c.region[s] == zr) continue;
                const std::int64_t w = feature_weight_q16(c.region[s] == zd, din.at(i, j), dout.at(i, j), half, zr >= 0 ? drock.at(i, j) : -1);
                if (w <= 0) continue;
                const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
                const std::int64_t dune = dunes_mm(p, x, z, seed_main, seed_secondary);
                out->overlay_mm[s] += static_cast<std::int32_t>(dune * w / Q * spawn_pad_q16(x, z, c.edge_x_mm, c.edge_z_mm) / Q);
                if (w > Q / 4 && dune > 500) out->no_stamp[s] = 1;
            }
    }
};
struct DunesModule : Module {
    std::uint8_t id() const override { return kModuleDunes; }
    std::uint8_t version() const override { return 1; }
    ModuleStage stage() const override { return ModuleStage::kOverlay; }
    std::uint32_t writes() const override { return kFieldOverlay | kFieldNoStamp; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext& c, const ProgramBlock* params, std::span<const ProgramBlock* const>,
        std::string* error) const override {
        auto inst = std::make_unique<DunesInst>();
        const DuneParams& p = inst->p;
        if (params == nullptr || !terrain::decode(params->payload, &inst->p) || p.spacing_mm <= 0 || p.height_mm < 0 ||
            p.stoss_tan_q16 == 0 || p.lee_tan_q16 == 0 || p.wind > 15) {
            *error = "dunes module: bad parameters";
            return nullptr;
        }
        inst->seed_main = module_noise_seed(c, kModuleDunes, 0);
        inst->seed_secondary = module_noise_seed(c, kModuleDunes, 1);
        return inst;
    }
};

// ---- 6 rock: outcrops (structures) inside the rock zone, passage / 2 clear
// of its border and of the map's edge (the server's roll also keeps them
// off canyons); all-cliff walls, blocked, no stamps.
struct RockInst : ModuleInstance {
    RockParams p;
    std::vector<Outcrop> outcrops;
    std::vector<std::int32_t> seeds;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        const int zr = zone_of(c.program, kFeatureRock);
        if (zr < 0 || outcrops.empty()) return;
        const std::int32_t need = p.passage_mm / 2;
        const ZoneDistance room = source_distance(c.nx, c.nz, b, need + 300, [&](std::int32_t i, std::int32_t j) {
            if (c.region[at(c, i, j)] != zr) return true;
            const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
            return std::min({x, z, c.edge_x_mm - x, c.edge_z_mm - z}) < 1500;
        });
        const int top = c.recipe.terrace.levels - 1;
        for (std::size_t k = 0; k < outcrops.size(); ++k) {
            const Outcrop& o = outcrops[k];
            const std::int64_t reach = static_cast<std::int64_t>(o.major_mm) * 12 / 10 + 2000;
            const std::int32_t i0 = std::max<std::int32_t>(b.i0, static_cast<std::int32_t>(std::max<std::int64_t>(0, (o.cx_mm - reach) / kCellMm)));
            const std::int32_t i1 = std::min<std::int32_t>(b.i1 - 1, static_cast<std::int32_t>(std::min<std::int64_t>(c.nx - 1, (o.cx_mm + reach) / kCellMm)));
            const std::int32_t j0 = std::max<std::int32_t>(b.j0, static_cast<std::int32_t>(std::max<std::int64_t>(0, (o.cz_mm - reach) / kCellMm)));
            const std::int32_t j1 = std::min<std::int32_t>(b.j1 - 1, static_cast<std::int32_t>(std::min<std::int64_t>(c.nz - 1, (o.cz_mm + reach) / kCellMm)));
            for (std::int32_t j = j0; j <= j1; ++j)
                for (std::int32_t i = i0; i <= i1; ++i) {
                    const std::size_t s = at(c, i, j);
                    if (c.region[s] != zr || room.at(i, j) < need) continue;
                    const OutcropSample os = outcrop_sample(o, p, static_cast<std::int64_t>(i) * kCellMm - o.cx_mm,
                        static_cast<std::int64_t>(j) * kCellMm - o.cz_mm, seeds[k]);
                    if (os.cliff) out->cliff_q16[s] = static_cast<std::uint16_t>(Q - 1);
                    if (!os.inside) continue;
                    out->blocked[s] = 1;
                    out->no_stamp[s] = 1;
                    out->level[s] = static_cast<std::uint8_t>(std::max<int>(out->level[s], std::min(top, c.program.base_level + os.levels)));
                }
        }
    }
};
struct RockModule : Module {
    std::uint8_t id() const override { return kModuleRock; }
    std::uint8_t version() const override { return 1; }
    ModuleStage stage() const override { return ModuleStage::kStructures; }
    std::uint32_t writes() const override { return kFieldLevel | kFieldCliff | kFieldBlocked | kFieldNoStamp; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext& c, const ProgramBlock* params, std::span<const ProgramBlock* const> st,
        std::string* error) const override {
        auto inst = std::make_unique<RockInst>();
        if (params == nullptr || !terrain::decode(params->payload, &inst->p) || inst->p.strata < 1 || inst->p.strata > 8 ||
            inst->p.top_q16 >= Q || inst->p.passage_mm < 0) {
            *error = "rock module: bad parameters";
            return nullptr;
        }
        for (std::size_t k = 0; k < st.size(); ++k) {
            Outcrop o;
            if (!terrain::decode(st[k]->payload, &o) || o.minor_mm <= 0 || o.major_mm < o.minor_mm) {
                *error = "rock module: bad outcrop " + std::to_string(k);
                return nullptr;
            }
            inst->outcrops.push_back(o);
            inst->seeds.push_back(module_noise_seed(c, kModuleRock, 1000u + static_cast<std::uint32_t>(k)));
        }
        return inst;
    }
};

}  // namespace

OutcropSample outcrop_sample(const Outcrop& o, const RockParams& p, std::int64_t dx, std::int64_t dz, std::int32_t seed) {
    OutcropSample r;
    const std::int64_t u = (dx * o.cos_q16 + dz * o.sin_q16) / Q, v = (-dx * o.sin_q16 + dz * o.cos_q16) / Q;
    const std::int64_t uu = u * Q / o.major_mm, vv = v * Q / o.minor_mm;
    std::int64_t q = static_cast<std::int64_t>(isqrt64(static_cast<std::uint64_t>(uu * uu + vv * vv)));
    q = q * (Q + 15 * gradient_noise_q16(dx, dz, std::max<std::int64_t>(8000, o.minor_mm), seed) / 100) / Q;
    r.cliff = q < Q * 115 / 100;
    if (q >= Q) return r;
    r.inside = true;
    r.levels = o.height_levels;
    if (q > p.top_q16) {
        const std::int64_t t = (Q - q) * Q / (Q - p.top_q16);
        const std::int64_t step = (t * p.strata + Q - 1) / Q;   // 1..strata
        r.levels = static_cast<int>(o.height_levels * step / p.strata);
    }
    return r;
}

std::vector<std::uint8_t> encode(const RockParams& p) {
    Out o;
    o.i32(p.passage_mm);
    o.u8(p.strata);
    o.u8(0);
    o.u16(p.top_q16);
    return o.b;
}
std::vector<std::uint8_t> encode(const Outcrop& x) {
    Out o;
    o.i32(x.cx_mm); o.i32(x.cz_mm); o.i32(x.cos_q16); o.i32(x.sin_q16); o.i32(x.minor_mm); o.i32(x.major_mm);
    o.u8(x.height_levels); o.u8(0); o.u8(0); o.u8(0);
    return o.b;
}
bool decode(std::span<const std::uint8_t> b, RockParams* p) {
    In in(b);
    p->passage_mm = in.i32();
    p->strata = in.u8();
    in.u8();
    p->top_q16 = in.u16();
    return in.ok(8);
}
bool decode(std::span<const std::uint8_t> b, Outcrop* x) {
    In in(b);
    x->cx_mm = in.i32(); x->cz_mm = in.i32(); x->cos_q16 = in.i32(); x->sin_q16 = in.i32(); x->minor_mm = in.i32(); x->major_mm = in.i32();
    x->height_levels = in.u8();
    in.u8(); in.u8(); in.u8();
    return in.ok(28);
}

std::vector<std::uint8_t> encode(const SandParams& p) {
    Out o;
    o.i32(p.amp_mm);
    o.i32(p.wavelength_mm);
    return o.b;
}
std::vector<std::uint8_t> encode(const PlainStepParams& p) {
    Out o;
    o.u8(p.steps);
    o.u8(0);
    o.u16(p.cliff_q16);
    o.i32(p.wavelength_mm);
    return o.b;
}
std::vector<std::uint8_t> encode(const DuneParams& p) {
    Out o;
    o.i32(p.spacing_mm); o.i32(p.height_mm);
    o.u16(p.var_q16); o.u16(p.sharp_q16); o.u16(p.stoss_tan_q16); o.u16(p.lee_tan_q16); o.u16(p.cont_q16);
    o.i32(p.warp_mm);
    o.u16(p.sec_scale_q16); o.u16(p.sec_height_q16);
    o.u8(p.wind);
    return o.b;
}
bool decode(std::span<const std::uint8_t> b, SandParams* p) {
    In in(b);
    p->amp_mm = in.i32();
    p->wavelength_mm = in.i32();
    return in.ok(8);
}
bool decode(std::span<const std::uint8_t> b, PlainStepParams* p) {
    In in(b);
    p->steps = in.u8();
    in.u8();
    p->cliff_q16 = in.u16();
    p->wavelength_mm = in.i32();
    return in.ok(8);
}
bool decode(std::span<const std::uint8_t> b, DuneParams* p) {
    In in(b);
    p->spacing_mm = in.i32(); p->height_mm = in.i32();
    p->var_q16 = in.u16(); p->sharp_q16 = in.u16(); p->stoss_tan_q16 = in.u16(); p->lee_tan_q16 = in.u16(); p->cont_q16 = in.u16();
    p->warp_mm = in.i32();
    p->sec_scale_q16 = in.u16(); p->sec_height_q16 = in.u16();
    p->wind = in.u8();
    return in.ok(27);
}

std::int64_t biome_fbm_q16(std::int64_t x, std::int64_t z, std::int64_t wl, int octaves, std::int64_t gain_q16, std::int32_t seed, bool ridged) {
    std::int64_t sum = 0, total = 0, w = Q;
    for (int o = 0; o < octaves; ++o) {
        std::int64_t n = gradient_noise_q16(x, z, wl >> o, seed + 31 * o);
        if (ridged) n = Q - 2 * std::abs(n);
        sum += w * n / Q;
        total += w;
        w = w * gain_q16 / Q;
    }
    return sum * Q / total;
}

std::int64_t biome_smooth_q16(std::int64_t t) {
    t = std::clamp<std::int64_t>(t, 0, Q);
    return t * t / Q * (3 * Q - 2 * t) / Q;
}

std::int64_t spawn_pad_q16(std::int64_t x, std::int64_t z, std::int64_t ex, std::int64_t ez) {
    const std::int64_t dx = x - ex / 2, dz = z - ez / 2;
    const std::int64_t dc = static_cast<std::int64_t>(isqrt64(static_cast<std::uint64_t>(dx * dx + dz * dz)));
    return dc <= 12000 ? 0 : dc >= 36000 ? Q : (dc - 12000) * Q / 24000;
}

std::int64_t sand_mm(const SandParams& p, std::int64_t x, std::int64_t z, std::int32_t seed) {
    return p.amp_mm * biome_fbm_q16(x, z, p.wavelength_mm, 2, Q / 2, seed, false) / Q;
}

std::int64_t plain_step_levels(const PlainStepParams& p, std::int64_t x, std::int64_t z, std::int32_t seed) {
    const std::int64_t v = std::clamp<std::int64_t>((biome_fbm_q16(x, z, p.wavelength_mm, 2, Q / 2, seed, false) + Q * 6 / 10) * Q / (Q * 12 / 10), 0, Q - 1);
    return (p.steps + 1) * v / Q;
}

std::int64_t dune_field_mm(const DuneParams& p, std::int64_t x, std::int64_t z, std::int64_t spacing, std::int64_t height, int wind,
    std::int32_t seed) {
    if (spacing <= 0 || height <= 0) return 0;
    const auto& d = kDir16[wind & 15];
    const std::int64_t along = (x * d[0] + z * d[1]) / Q + p.warp_mm * spacing / p.spacing_mm * gradient_noise_q16(x, z, 3 * spacing, seed + 31) / Q;
    const std::int64_t across = (-x * d[1] + z * d[0]) / Q;
    const std::int64_t crest_wl = spacing * (Q + 4 * p.cont_q16) / Q;
    const std::int64_t c = gradient_noise_q16(along * crest_wl / (2 * spacing), across, crest_wl, seed + 33);
    const std::int64_t presence = biome_smooth_q16((c + Q * 45 / 100) * Q / (Q * 6 / 10));
    const std::int64_t var = Q - p.var_q16 * (Q - gradient_noise_q16(x, z, 3 * spacing, seed + 32)) / (2 * Q);
    const std::int64_t h = height * presence / Q * var / Q;
    if (h <= 0) return 0;
    const std::int64_t a = p.sharp_q16;
    const std::int64_t stoss = height * (Q + a) / p.stoss_tan_q16, lee = height * (Q + a) / p.lee_tan_q16;
    const std::int64_t flat = std::max<std::int64_t>(0, spacing - stoss - lee);
    const std::int64_t ph = floor_mod(along, spacing);
    const std::int64_t f = ph < flat ? 0 : ph < flat + stoss ? (ph - flat) * Q / std::max<std::int64_t>(1, stoss)
                                                          : (spacing - ph) * Q / std::max<std::int64_t>(1, lee);
    const std::int64_t t = (Q - a) * f / Q + a * (f * f / Q) / Q;
    return h * t / Q;
}

std::int64_t dunes_mm(const DuneParams& p, std::int64_t x, std::int64_t z, std::int32_t seed_main, std::int32_t seed_secondary) {
    return dune_field_mm(p, x, z, p.spacing_mm, p.height_mm, p.wind, seed_main) +
        dune_field_mm(p, x, z, p.spacing_mm * p.sec_scale_q16 / Q, p.height_mm * p.sec_height_q16 / Q, p.wind + 2, seed_secondary);
}

std::int32_t module_noise_seed(const ModuleContext& ctx, std::uint8_t module_id, std::uint32_t salt) {
    return static_cast<std::int32_t>(ctx.rng_seed(module_id, salt) & 0x7fffffffu);
}

void register_biome_modules(ModuleRegistry* r) {
    r->add(std::make_unique<SandModule>());
    r->add(std::make_unique<PlainModule>());
    r->add(std::make_unique<DunesModule>());
    r->add(std::make_unique<RockModule>());
}

}  // namespace network_example::game_server::terrain
