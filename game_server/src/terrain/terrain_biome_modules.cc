#include "game_server/src/terrain/terrain_biome_modules.h"

#include "game_server/src/terrain/terrain_canopy_format.h"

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
                out->overlay_mm[s] += static_cast<std::int32_t>(sand_mm(p, x, z, seed));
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
                out->overlay_mm[s] += static_cast<std::int32_t>(dune * w / Q);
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

// ---- 2 ridge: levels = base + levels * v^2 * w (assigned where w > 0), a
// flank cliff share by the weight, then the slope limiter -- over the tile
// grown by the limiter's reach, so any tiling gives the whole-map result.
struct RidgeInst : ModuleInstance {
    RidgeParams p;
    std::int32_t seed = 0;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        const int zr = zone_of(c.program, kFeatureRidge);
        if (zr < 0) return;
        const std::int32_t halo = ridge_halo_cells(p);
        const SampleBox win{std::max(0, b.i0 - halo), std::max(0, b.j0 - halo), std::min(c.nx, b.i1 + halo), std::min(c.nz, b.j1 + halo)};
        const std::int32_t w = win.i1 - win.i0, h = win.j1 - win.j0;
        const std::int32_t half = c.program.blend_mm / 2;
        const ZoneDistance din = zone_distance(c.region, c.nx, c.nz, win, static_cast<std::uint8_t>(zr), true, half);
        const ZoneDistance dout = zone_distance(c.region, c.nx, c.nz, win, static_cast<std::uint8_t>(zr), false, half);
        const std::int64_t S = 3LL * (p.run_mm / kCellMm);
        const int base = c.program.base_level;
        std::vector<std::int64_t> lv(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
        std::vector<std::uint16_t> cl(lv.size(), 0);
        std::vector<std::uint8_t> touched(lv.size(), 0);
        for (std::int32_t j = win.j0; j < win.j1; ++j)
            for (std::int32_t i = win.i0; i < win.i1; ++i) {
                const std::size_t k = static_cast<std::size_t>(j - win.j0) * static_cast<std::size_t>(w) + static_cast<std::size_t>(i - win.i0);
                const std::int64_t x = static_cast<std::int64_t>(i) * kCellMm, z = static_cast<std::int64_t>(j) * kCellMm;
                std::int64_t wt = feature_weight_q16(c.region[at(c, i, j)] == zr, din.at(i, j), dout.at(i, j), half, -1);
                std::int64_t level = base;
                if (wt != 0) {
                    const std::int64_t v = ridge_raw_q16(p, x, z, seed);
                    if (p.curve_q16 >= Q - 1) {
                        level = base + (p.levels * v / Q * v / Q * wt + Q / 2) / Q;
                    } else {
                        const std::int64_t shape = ((Q - p.curve_q16) * v + p.curve_q16 * (v * v / Q)) / Q;
                        level = base + (p.levels * shape * wt / Q + Q / 2) / Q;
                    }
                    cl[k] = static_cast<std::uint16_t>(p.cliff_q16 * wt / Q);
                    touched[k] = 1;
                }
                lv[k] = level * S;
            }
        auto relax = [&](std::int32_t i, std::int32_t j, std::int32_t di, std::int32_t dj, std::int64_t cost) {
            const std::int32_t a = i + di, bb = j + dj;
            if (a < 0 || bb < 0 || a >= w || bb >= h) return;
            std::int64_t& q = lv[static_cast<std::size_t>(j) * static_cast<std::size_t>(w) + static_cast<std::size_t>(i)];
            q = std::min(q, lv[static_cast<std::size_t>(bb) * static_cast<std::size_t>(w) + static_cast<std::size_t>(a)] + cost);
        };
        for (std::int32_t j = 0; j < h; ++j)
            for (std::int32_t i = 0; i < w; ++i) { relax(i, j, -1, 0, 3); relax(i, j, 0, -1, 3); relax(i, j, -1, -1, 4); relax(i, j, 1, -1, 4); }
        for (std::int32_t j = h - 1; j >= 0; --j)
            for (std::int32_t i = w - 1; i >= 0; --i) { relax(i, j, 1, 0, 3); relax(i, j, 0, 1, 3); relax(i, j, 1, 1, 4); relax(i, j, -1, 1, 4); }
        // The plateau and its escarpment, after the limiter.
        const std::int64_t slope_levels = std::max(0, static_cast<int>(p.lift) - static_cast<int>(p.esc_cliff));
        const std::int64_t cliff_at = slope_levels * p.esc_run_mm;
        ZoneDistance dz;
        if (p.lift > 0) dz = zone_distance(c.region, c.nx, c.nz, b, static_cast<std::uint8_t>(zr), true, static_cast<std::int32_t>(cliff_at + 3000));
        for (std::int32_t j = b.j0; j < b.j1; ++j)
            for (std::int32_t i = b.i0; i < b.i1; ++i) {
                const std::size_t k = static_cast<std::size_t>(j - win.j0) * static_cast<std::size_t>(w) + static_cast<std::size_t>(i - win.i0);
                const std::size_t s = at(c, i, j);
                std::int64_t level = lv[k] / S;
                if (touched[k]) out->cliff_q16[s] = cl[k];
                if (p.lift > 0 && c.region[s] == zr) {
                    const std::int64_t d = dz.at(i, j);
                    // The slope band climbs as the larger of the ridge and the
                    // ramp, never their sum: each is at most a level a run, a
                    // sum is two and walks nowhere. Past the cliff: the full lift.
                    if (d < cliff_at) level = std::max<std::int64_t>(level, base + ridge_lift_levels(p, d));
                    else level += p.lift;
                    if (p.esc_cliff > 0 && std::abs(d - cliff_at) <= 1500) {
                        out->cliff_q16[s] = static_cast<std::uint16_t>(Q - 1);
                        out->riser_free[s] = 0;
                    } else if (d < cliff_at - 1500) {
                        out->cliff_q16[s] = 0;
                        out->riser_free[s] = 1;
                    }
                }
                out->level[s] = static_cast<std::uint8_t>(std::min<std::int64_t>(level, 255));
            }
    }
};
struct RidgeModule : Module {
    std::uint8_t id() const override { return kModuleRidge; }
    std::uint8_t version() const override { return 2; }
    ModuleStage stage() const override { return ModuleStage::kLevels; }
    std::uint32_t writes() const override { return kFieldLevel | kFieldCliff | kFieldRiserFree; }
    std::int32_t halo_cells() const override { return 0; }   // reads no field: it rebuilds its window itself
    std::unique_ptr<ModuleInstance> decode(const ModuleContext& c, const ProgramBlock* params, std::span<const ProgramBlock* const>,
        std::string* error) const override {
        auto inst = std::make_unique<RidgeInst>();
        if (params == nullptr || !terrain::decode(params->payload, &inst->p) || inst->p.wavelength_mm <= 0 || inst->p.run_mm < kCellMm ||
            inst->p.esc_run_mm < kCellMm || inst->p.esc_cliff > inst->p.lift ||
            c.program.base_level + inst->p.lift + inst->p.levels >= c.recipe.terrace.levels) {
            *error = "ridge module: bad parameters";
            return nullptr;
        }
        inst->seed = module_noise_seed(c, kModuleRidge, 0);
        return inst;
    }
};

// ---- 5 canyon: a slot below the ground, one cliff each long side, a ramp
// at each end up to the ground at its mouth (riser_free so its risers stay
// walkable between the close walls), a cliff-free apron past it.
struct CanyonInst : ModuleInstance {
    std::vector<Canyon> canyons;
    std::vector<std::int32_t> seeds;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        const std::int64_t step = 3700;
        for (std::size_t k = 0; k < canyons.size(); ++k) {
            const Canyon& cn = canyons[k];
            const std::int64_t hl = cn.length_mm / 2, hw0 = cn.width_mm / 2;
            const int floor_level = std::max(0, c.program.base_level - cn.depth_levels);
            for (std::int32_t j = b.j0; j < b.j1; ++j)
                for (std::int32_t i = b.i0; i < b.i1; ++i) {
                    const std::size_t s = at(c, i, j);
                    const std::int64_t dx = static_cast<std::int64_t>(i) * kCellMm - cn.cx_mm, dz = static_cast<std::int64_t>(j) * kCellMm - cn.cz_mm;
                    const std::int64_t u = (dx * cn.cos_q16 + dz * cn.sin_q16) / Q;
                    const int e = u >= 0 ? 1 : 0;
                    const std::int64_t past = std::abs(u) - hl;
                    if (past > cn.ramp_mm[e] + 6000) continue;
                    const std::int64_t v = (-dx * cn.sin_q16 + dz * cn.cos_q16) / Q - cn.bend_q16 * (u * u / std::max<std::int64_t>(1, hl)) / Q;
                    std::int64_t hw = hw0 * (Q + 10 * gradient_noise_q16(u, 0, std::max<std::int64_t>(30000, hl / 2), seeds[k]) / 100) / Q;
                    if (cn.zig_amp_mm > 0 && cn.zig_period_mm > 0) {
                        // Each wall steps in and out: a triangle wave along the
                        // slot, the sides half a period apart, its phase wandering.
                        const std::int64_t per = cn.zig_period_mm, side = v >= 0 ? 1 : 0;
                        const std::int64_t wander = gradient_noise_q16(u, side * 7919, 4 * per, seeds[k] ^ 0x5a5a) * per / Q;
                        const std::int64_t t = floor_mod((u + side * per / 2 + wander) * Q / per, Q);
                        const std::int64_t tri = std::abs(2 * t - Q);
                        hw = std::max<std::int64_t>(1200, hw + cn.zig_amp_mm * tri / Q - cn.zig_amp_mm / 2);
                    }
                    const std::int64_t av = std::abs(v);
                    if (past > cn.ramp_mm[e]) {
                        if (av < hw + 3000) { out->cliff_q16[s] = 0; out->riser_free[s] = 1; }
                        continue;
                    }
                    if (av >= hw + 3000) continue;
                    if (av >= hw) { out->cliff_q16[s] = static_cast<std::uint16_t>(Q - 1); continue; }
                    int lv = floor_level;
                    if (past > 0) lv = std::min<int>(cn.top_levels[e], floor_level + static_cast<int>(past / step) + 1);
                    out->level[s] = static_cast<std::uint8_t>(std::min<int>(out->level[s], lv));
                    out->cliff_q16[s] = (past <= 0 || av >= hw - 500) ? static_cast<std::uint16_t>(Q - 1) : 0;
                    if (past > 0 && av < hw - 500) out->riser_free[s] = 1;
                }
        }
    }
};
struct CanyonModule : Module {
    std::uint8_t id() const override { return kModuleCanyon; }
    std::uint8_t version() const override { return 2; }
    ModuleStage stage() const override { return ModuleStage::kStructures; }
    std::uint32_t writes() const override { return kFieldLevel | kFieldCliff | kFieldRiserFree; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext& c, const ProgramBlock* params, std::span<const ProgramBlock* const> st,
        std::string* error) const override {
        auto inst = std::make_unique<CanyonInst>();
        if (params != nullptr) {   // each canyon carries its own zigzag
            *error = "canyon module: takes no parameter block";
            return nullptr;
        }
        for (std::size_t k = 0; k < st.size(); ++k) {
            Canyon cn;
            if (!terrain::decode(st[k]->payload, &cn) || cn.length_mm <= 0 || cn.width_mm <= 0 || cn.ramp_mm[0] < 0 || cn.ramp_mm[1] < 0 ||
                cn.zig_amp_mm < 0 || cn.zig_period_mm < 0 || (cn.zig_amp_mm > 0 && cn.zig_period_mm < kCellMm)) {
                *error = "canyon module: bad canyon " + std::to_string(k);
                return nullptr;
            }
            inst->canyons.push_back(cn);
            inst->seeds.push_back(module_noise_seed(c, kModuleCanyon, static_cast<std::uint32_t>(k)));
        }
        return inst;
    }
};

// ---- 7 ramp: a curved road up a plateau's escarpment -- across its width
// the levels climb lo -> hi along it, cliff-free and riser-free (cut into
// the plateau, filled over the low ground).
struct RampInst : ModuleInstance {
    std::vector<Ramp> ramps;
    struct Line { std::int64_t xs[kRampSegments + 1], zs[kRampSegments + 1]; std::int64_t x0, z0, x1, z1; };
    std::vector<Line> lines;
    void apply(const ModuleContext& c, const SampleBox& b, const BiomeFields&, BiomeFields* out) const override {
        for (std::size_t k = 0; k < ramps.size(); ++k) {
            const Ramp& r = ramps[k];
            const Line& l = lines[k];
            const std::int32_t i0 = std::max<std::int32_t>(b.i0, static_cast<std::int32_t>(l.x0 / kCellMm));
            const std::int32_t i1 = std::min<std::int32_t>(b.i1, static_cast<std::int32_t>(l.x1 / kCellMm) + 2);
            const std::int32_t j0 = std::max<std::int32_t>(b.j0, static_cast<std::int32_t>(l.z0 / kCellMm));
            const std::int32_t j1 = std::min<std::int32_t>(b.j1, static_cast<std::int32_t>(l.z1 / kCellMm) + 2);
            const std::int64_t hw = r.width_mm / 2;
            for (std::int32_t j = j0; j < j1; ++j)
                for (std::int32_t i = i0; i < i1; ++i) {
                    std::int64_t d2 = 0, t = 0;
                    ramp_nearest(l.xs, l.zs, static_cast<std::int64_t>(i) * kCellMm, static_cast<std::int64_t>(j) * kCellMm, &d2, &t);
                    if (d2 > hw * hw) continue;
                    const std::size_t s = at(c, i, j);
                    out->level[s] = static_cast<std::uint8_t>(std::clamp(ramp_level(r, t), 0, 255));
                    out->cliff_q16[s] = 0;
                    out->riser_free[s] = 1;
                }
        }
    }
};
struct RampModule : Module {
    std::uint8_t id() const override { return kModuleRamp; }
    std::uint8_t version() const override { return 1; }
    ModuleStage stage() const override { return ModuleStage::kStructures; }
    std::uint32_t writes() const override { return kFieldLevel | kFieldCliff | kFieldRiserFree; }
    std::int32_t halo_cells() const override { return 0; }
    std::unique_ptr<ModuleInstance> decode(const ModuleContext&, const ProgramBlock*, std::span<const ProgramBlock* const> st,
        std::string* error) const override {
        auto inst = std::make_unique<RampInst>();
        for (std::size_t k = 0; k < st.size(); ++k) {
            Ramp r;
            if (!terrain::decode(st[k]->payload, &r) || r.width_mm <= 0) {
                *error = "ramp module: bad ramp " + std::to_string(k);
                return nullptr;
            }
            RampInst::Line l;
            ramp_polyline(r, l.xs, l.zs);
            const std::int64_t hw = r.width_mm / 2 + kCellMm;
            l.x0 = l.z0 = INT64_MAX;
            l.x1 = l.z1 = INT64_MIN;
            for (int q = 0; q <= kRampSegments; ++q) {
                l.x0 = std::min(l.x0, l.xs[q] - hw); l.x1 = std::max(l.x1, l.xs[q] + hw);
                l.z0 = std::min(l.z0, l.zs[q] - hw); l.z1 = std::max(l.z1, l.zs[q] + hw);
            }
            l.x0 = std::max<std::int64_t>(0, l.x0); l.z0 = std::max<std::int64_t>(0, l.z0);
            inst->ramps.push_back(r);
            inst->lines.push_back(l);
        }
        return inst;
    }
};

}  // namespace

std::int64_t ridge_raw_q16(const RidgeParams& p, std::int64_t x, std::int64_t z, std::int32_t seed) {
    return std::clamp<std::int64_t>((biome_fbm_q16(x, z, p.wavelength_mm, 3, Q / 2, seed, true) + Q * 4 / 10) * Q / (Q * 14 / 10), 0, Q);
}

std::int32_t ridge_halo_cells(const RidgeParams& p) {
    return static_cast<std::int32_t>((static_cast<std::int64_t>(p.levels) + 1) * (p.run_mm / kCellMm)) + 2;
}

std::vector<std::uint8_t> encode(const RidgeParams& p) {
    Out o;
    o.i32(p.wavelength_mm);
    o.u8(p.levels);
    o.u8(0);
    o.u16(p.cliff_q16);
    o.i32(p.run_mm);
    o.u16(p.curve_q16);
    o.u8(p.lift);
    o.u8(p.esc_cliff);
    o.i32(p.esc_run_mm);
    return o.b;
}
std::vector<std::uint8_t> encode(const Ramp& r) {
    Out o;
    o.i32(r.x0_mm); o.i32(r.z0_mm); o.i32(r.x1_mm); o.i32(r.z1_mm); o.i32(r.x2_mm); o.i32(r.z2_mm);
    o.i32(r.width_mm);
    o.u8(r.lo); o.u8(r.hi); o.u16(0);
    return o.b;
}
std::vector<std::uint8_t> encode(const Canyon& x) {
    Out o;
    o.i32(x.cx_mm); o.i32(x.cz_mm); o.i32(x.cos_q16); o.i32(x.sin_q16); o.i32(x.length_mm); o.i32(x.width_mm); o.i32(x.bend_q16);
    o.u8(x.depth_levels); o.u8(x.top_levels[0]); o.u8(x.top_levels[1]); o.u8(0);
    o.i32(x.ramp_mm[0]); o.i32(x.ramp_mm[1]);
    if (x.zig_amp_mm == 0 && x.zig_period_mm == 0) return o.b;   // straight walls: the 40 B version 1 bytes
    o.i32(x.zig_amp_mm); o.i32(x.zig_period_mm);
    return o.b;
}
bool decode(std::span<const std::uint8_t> b, RidgeParams* p) {
    In in(b);
    p->wavelength_mm = in.i32();
    p->levels = in.u8();
    in.u8();
    p->cliff_q16 = in.u16();
    p->run_mm = in.i32();
    if (b.size() == 12) {   // version 1: v^2, no plateau
        p->curve_q16 = static_cast<std::uint16_t>(Q - 1);
        p->lift = 0;
        p->esc_cliff = 0;
        p->esc_run_mm = 3000;
        return in.ok(12);
    }
    p->curve_q16 = in.u16();
    p->lift = in.u8();
    p->esc_cliff = in.u8();
    p->esc_run_mm = in.i32();
    return in.ok(20);
}
bool decode(std::span<const std::uint8_t> b, Ramp* r) {
    In in(b);
    r->x0_mm = in.i32(); r->z0_mm = in.i32(); r->x1_mm = in.i32(); r->z1_mm = in.i32(); r->x2_mm = in.i32(); r->z2_mm = in.i32();
    r->width_mm = in.i32();
    r->lo = in.u8(); r->hi = in.u8(); in.u16();
    return in.ok(32);
}

void ramp_polyline(const Ramp& r, std::int64_t* xs, std::int64_t* zs) {
    for (int k = 0; k <= kRampSegments; ++k) {
        const std::int64_t t = static_cast<std::int64_t>(k) * Q / kRampSegments, u = Q - t;
        // ((1-t)^2 p0 + 2 (1-t) t p1 + t^2 p2), each weight in Q16 first.
        const std::int64_t w0 = u * u / Q, w1 = 2 * u * t / Q, w2 = t * t / Q;
        xs[k] = (w0 * r.x0_mm + w1 * r.x1_mm + w2 * r.x2_mm) / Q;
        zs[k] = (w0 * r.z0_mm + w1 * r.z1_mm + w2 * r.z2_mm) / Q;
    }
}
void ramp_nearest(const std::int64_t* xs, const std::int64_t* zs, std::int64_t x, std::int64_t z, std::int64_t* d2, std::int64_t* t_q16) {
    std::int64_t best = INT64_MAX, bt = 0;
    for (int k = 0; k < kRampSegments; ++k) {
        const std::int64_t ax = xs[k], az = zs[k], dx = xs[k + 1] - ax, dz = zs[k + 1] - az;
        const std::int64_t len2 = dx * dx + dz * dz;
        std::int64_t f = 0;   // Q16 along the segment
        if (len2 > 0) f = std::clamp<std::int64_t>(((x - ax) * dx + (z - az) * dz) / std::max<std::int64_t>(1, len2 / Q), 0, Q);
        const std::int64_t px = ax + dx * f / Q, pz = az + dz * f / Q;
        const std::int64_t e = (x - px) * (x - px) + (z - pz) * (z - pz);
        if (e < best) { best = e; bt = (static_cast<std::int64_t>(k) * Q + f) / kRampSegments; }
    }
    *d2 = best;
    *t_q16 = bt;
}
int ramp_level(const Ramp& r, std::int64_t t_q16) {
    return static_cast<int>(r.lo + ((static_cast<std::int64_t>(r.hi) - r.lo) * t_q16 + Q / 2) / Q);
}
int ridge_lift_levels(const RidgeParams& p, std::int64_t d_mm) {
    if (p.lift == 0) return 0;
    const std::int64_t slope_levels = std::max(0, static_cast<int>(p.lift) - static_cast<int>(p.esc_cliff));
    if (d_mm >= slope_levels * p.esc_run_mm) return p.lift;
    return static_cast<int>(d_mm / p.esc_run_mm);
}
bool decode(std::span<const std::uint8_t> b, Canyon* x) {
    In in(b);
    x->cx_mm = in.i32(); x->cz_mm = in.i32(); x->cos_q16 = in.i32(); x->sin_q16 = in.i32(); x->length_mm = in.i32(); x->width_mm = in.i32();
    x->bend_q16 = in.i32();
    x->depth_levels = in.u8(); x->top_levels[0] = in.u8(); x->top_levels[1] = in.u8(); in.u8();
    x->ramp_mm[0] = in.i32(); x->ramp_mm[1] = in.i32();
    if (b.size() == 40) { x->zig_amp_mm = x->zig_period_mm = 0; return in.ok(40); }
    x->zig_amp_mm = in.i32(); x->zig_period_mm = in.i32();
    return in.ok(48);
}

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
    r->add(std::make_unique<RidgeModule>());
    r->add(std::make_unique<CanyonModule>());
    r->add(std::make_unique<PlainModule>());
    r->add(std::make_unique<DunesModule>());
    r->add(std::make_unique<RockModule>());
    r->add(std::make_unique<RampModule>());
    r->add(make_canopy_module());
}

}  // namespace network_example::game_server::terrain
