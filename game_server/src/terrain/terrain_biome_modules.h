// The built-in biome modules (docs/BIOME_FRAMEWORK_SPEC.md §11; D5), ported
// from the desert P0 prototype (random_ground_measure on claude/desert-p0).
//
// Module ids are ordered so stages run them in the prototype's order:
//   1 sand      overlay     undulation everywhere sand lies (not on outcrops)
//   2 ridge     levels      (D5c)
//   3 plain     levels      1-3 terraces inside the plain, partly cliffs
//   4 dunes     overlay     cusp dunes by the dune zone's weight, no_stamp
//   5 canyon    structures  (D5c)
//   6 rock      structures  (D5b)
//   7 ramp      structures  curved roads up a ridge plateau's escarpment
// Features are catalog data (biome templates' `features:`, ids 0-126): a
// zone-bound module (plain steps, dunes, rock, ridge) finds its zone through
// GroundProgram::zone_modules, never by a feature id. Dunes also keep off the
// zone the rock module is bound to.
//
// Each module's per-sample formula is a free function taking its noise seed,
// so it can be checked against the prototype with the prototype's seeds; the
// module itself seeds through program_rng_seed (hashed, spec §1.4).
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"

namespace network_example::game_server::terrain {

enum BiomeModuleId : std::uint8_t {
    kModuleSand = 1,
    kModuleRidge = 2,
    kModulePlainSteps = 3,
    kModuleDunes = 4,
    kModuleCanyon = 5,
    kModuleRock = 6,
    kModuleRamp = 7,
};
// The modules that look their zone up in GroundProgram::zone_modules: the
// only ones a biome feature's `modules:` may bind to a zone on the wire.
inline constexpr std::uint32_t kZoneBoundModules =
    (1u << kModuleRidge) | (1u << kModulePlainSteps) | (1u << kModuleDunes) | (1u << kModuleRock);

// ---- parameters (payloads, little-endian; version 1 each)

struct SandParams {            // 8 B
    std::int32_t amp_mm = 0;
    std::int32_t wavelength_mm = 0;
};
struct PlainStepParams {       // 8 B
    std::uint8_t steps = 0;    // 1-3 terraces above the base
    std::int32_t wavelength_mm = 0;
    std::uint16_t cliff_q16 = 0;
};
struct DuneParams {            // 27 B
    std::int32_t spacing_mm = 0;
    std::int32_t height_mm = 0;
    std::uint16_t var_q16 = 0;         // height variation
    std::uint16_t sharp_q16 = 0;       // crest sharpness a: flanks (1 - a) x + a x^2
    std::uint16_t stoss_tan_q16 = 0;   // slope at the crest, windward
    std::uint16_t lee_tan_q16 = 0;     // slope at the crest, lee
    std::uint16_t cont_q16 = 0;        // crest continuity
    std::int32_t warp_mm = 0;
    std::uint16_t sec_scale_q16 = 0;   // secondary dunes: spacing ratio
    std::uint16_t sec_height_q16 = 0;  //                  height ratio
    std::uint8_t wind = 0;             // 0-15
};

// Rock (module 6): map-wide parameters in its parameter block, one
// structure block per outcrop (placed by the server's roll, D6).
struct RockParams {            // 8 B
    std::int32_t passage_mm = 0;      // outcrops keep passage / 2 off their zone's border and the map edge
    std::uint8_t strata = 1;          // cliff tiers down the flanks, 1-8
    std::uint16_t top_q16 = 0;        // flat top: inside this share of the footprint radius
};
struct Outcrop {               // 28 B
    std::int32_t cx_mm = 0, cz_mm = 0;        // centre, from the map's corner
    std::int32_t cos_q16 = 65536, sin_q16 = 0; // long axis direction
    std::int32_t minor_mm = 0, major_mm = 0;  // half axes
    std::uint8_t height_levels = 0;           // above the base level
};

// Ridge (module 2): ridged fBm levels by the ridge zone's weight, then a
// slope limiter (each level step at least run_mm apart, lowering only).
// Version 2 adds the curve and the plateau: the whole ridge zone stands
// lift levels up, its border an escarpment -- from the zone's edge a slope
// of (lift - esc_cliff) levels, one every esc_run_mm (riser-free), then a
// cliff of esc_cliff levels -- added after the limiter, so the limiter never
// wears the escarpment down. A 12-byte (version 1) payload decodes as
// curve Q16 (v^2), no lift.
struct RidgeParams {           // 20 B (12 B: version 1)
    std::int32_t wavelength_mm = 0;
    std::uint8_t levels = 0;          // full height, in levels above the base (and the lift)
    std::uint8_t pad = 0;
    std::uint16_t cliff_q16 = 0;      // cliff share on its flanks, scaled by the weight
    std::int32_t run_mm = 0;          // the limiter's horizontal run a level
    std::uint16_t curve_q16 = 65536 - 1;   // height shape (1 - a) v + a v^2; >= 65535 is v^2 (version 1)
    std::uint8_t lift = 0;            // plateau, in levels above the base
    std::uint8_t esc_cliff = 0;       // the escarpment's top levels that are one cliff
    std::int32_t esc_run_mm = 3000;   // its slope's run a level
};
// Canyon (module 5): one structure block each, as the server's roll placed it
// (ramp lengths and tops worked out against the ground at its mouths).
// Version 2: each canyon's walls may zigzag, each side stepping in and out
// by up to zig_amp_mm every zig_period_mm along the slot (phase wandering
// by noise); amplitude 0 -- or a 40 B version 1 block -- is straight walls.
struct Canyon {                // 48 B (40 B: version 1, no zigzag)
    std::int32_t cx_mm = 0, cz_mm = 0;          // centre, from the map's corner
    std::int32_t cos_q16 = 65536, sin_q16 = 0;  // long axis
    std::int32_t length_mm = 0, width_mm = 0;   // floor length; width between the walls
    std::int32_t bend_q16 = 0;
    std::uint8_t depth_levels = 0;              // floor = base - depth
    std::uint8_t top_levels[2] = {0, 0};        // ramp tops (absolute levels), -u end then +u end
    std::uint8_t pad = 0;
    std::int32_t ramp_mm[2] = {0, 0};           // ramp lengths, -u end then +u end
    std::int32_t zig_amp_mm = 0, zig_period_mm = 0;   // this canyon's own zigzag
};

std::vector<std::uint8_t> encode(const SandParams& p);
std::vector<std::uint8_t> encode(const PlainStepParams& p);
std::vector<std::uint8_t> encode(const DuneParams& p);
bool decode(std::span<const std::uint8_t> b, SandParams* p);
bool decode(std::span<const std::uint8_t> b, PlainStepParams* p);
bool decode(std::span<const std::uint8_t> b, DuneParams* p);
std::vector<std::uint8_t> encode(const RockParams& p);
std::vector<std::uint8_t> encode(const Outcrop& o);
bool decode(std::span<const std::uint8_t> b, RockParams* p);
bool decode(std::span<const std::uint8_t> b, Outcrop* o);
// Ramp (module 7): a road up a plateau's escarpment, one structure block
// each, rolled by the server on the ridge zone's border. Its centre line is
// the quadratic Bezier p0 -> p2 bent by the control point p1 (never a
// straight line); across width_mm it stands at levels lo (p0, the low end)
// to hi (p2) by the distance along it, cliff-free and riser-free.
struct Ramp {                  // 32 B
    std::int32_t x0_mm = 0, z0_mm = 0;   // from the map's corner
    std::int32_t x1_mm = 0, z1_mm = 0;   // control point
    std::int32_t x2_mm = 0, z2_mm = 0;
    std::int32_t width_mm = 0;
    std::uint8_t lo = 0, hi = 0;         // absolute levels at p0, p2
    std::uint16_t pad = 0;
};

std::vector<std::uint8_t> encode(const RidgeParams& p);
std::vector<std::uint8_t> encode(const Canyon& c);
std::vector<std::uint8_t> encode(const Ramp& r);
bool decode(std::span<const std::uint8_t> b, RidgeParams* p);
bool decode(std::span<const std::uint8_t> b, Canyon* c);
bool decode(std::span<const std::uint8_t> b, Ramp* r);

// A ramp's centre line as kRampSegments + 1 points (mm), and the nearest
// point of it to (x, z): squared distance and the share along it (Q16).
constexpr int kRampSegments = 24;
void ramp_polyline(const Ramp& r, std::int64_t* xs, std::int64_t* zs);
void ramp_nearest(const std::int64_t* xs, const std::int64_t* zs, std::int64_t x, std::int64_t z, std::int64_t* d2, std::int64_t* t_q16);
// The level ramp r gives the sample nearest along it at share t_q16.
int ramp_level(const Ramp& r, std::int64_t t_q16);
// The escarpment's lift (levels) at distance d_mm inside the ridge zone.
int ridge_lift_levels(const RidgeParams& p, std::int64_t d_mm);

// The ridge's raw height in levels at full weight (before the limiter).
std::int64_t ridge_raw_q16(const RidgeParams& p, std::int64_t x, std::int64_t z, std::int32_t seed);
// The halo, in samples, the ridge's limiter needs: its effect never reaches
// further than levels steps of run.
std::int32_t ridge_halo_cells(const RidgeParams& p);

// ---- per-sample formulas (x, z in mm from the map's corner)

// fBm in Q16 (ridged: 1 - 2|n| per octave), the prototype's.
std::int64_t biome_fbm_q16(std::int64_t x, std::int64_t z, std::int64_t wavelength_mm, int octaves, std::int64_t gain_q16,
    std::int32_t seed, bool ridged);
std::int64_t biome_smooth_q16(std::int64_t t);

std::int64_t sand_mm(const SandParams& p, std::int64_t x, std::int64_t z, std::int32_t seed);
// Levels a plain's terrace adds at full weight (0 .. steps).
std::int64_t plain_step_levels(const PlainStepParams& p, std::int64_t x, std::int64_t z, std::int32_t seed);
// One dune field (the main one: spacing / height as given; the secondary one
// scaled by the caller), the prototype's dunes_mm.
std::int64_t dune_field_mm(const DuneParams& p, std::int64_t x, std::int64_t z, std::int64_t spacing, std::int64_t height,
    int wind, std::int32_t seed);
// Main + secondary fields at a sample.
std::int64_t dunes_mm(const DuneParams& p, std::int64_t x, std::int64_t z, std::int32_t seed_main, std::int32_t seed_secondary);

// One outcrop at a sample, relative to its centre (dx, dz mm): whether its
// cliff ring (the footprint grown 15%) and its footprint cover the sample,
// and the levels it stands there above the base (strata down the flanks,
// flat inside top_q16). seed: its rim's wobble noise.
struct OutcropSample {
    bool cliff = false;
    bool inside = false;
    int levels = 0;
};
OutcropSample outcrop_sample(const Outcrop& o, const RockParams& p, std::int64_t dx, std::int64_t dz, std::int32_t seed);

// The noise seed a module uses for a purpose (salt): hashed from the
// ground seed and the module id.
std::int32_t module_noise_seed(const ModuleContext& ctx, std::uint8_t module_id, std::uint32_t salt);

// Adds the built-in modules to a registry (builtin_modules() is this).
void register_biome_modules(ModuleRegistry* registry);

}  // namespace network_example::game_server::terrain
