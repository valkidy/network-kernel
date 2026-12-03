// Zoning and feature weights (docs/BIOME_FRAMEWORK_SPEC.md §3, §4; D3).
//
// Zoning turns a recipe's ground program into a region map: for every 0.3 m
// sample, the index (0 .. feature_count - 1) of the zone it lies in; the
// program's feature_ids name each zone's feature. Lines (the default, §3.2):
// one bent, meandering line splits the map; a second only counts on the
// first's far side, so it ends on it. Voronoi (an option, §3.3): a jittered
// grid of sites dealt by share, borders warped.
//
// Feature weights blend modules across zone borders (§4): chamfer distances
// to and from a zone, computed per tile over a window of core + halo -- exact
// for every value up to the cap, so tiling never changes them.
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"

namespace network_example::game_server::terrain {

// Which side of a zoning line a sample lies on (< 0: the line's zone side),
// dx / dz in mm from the map centre, half = half the longer map edge.
std::int64_t zoning_line_side(const ZoningLine& line, std::int32_t seed, std::int64_t dx, std::int64_t dz, std::int64_t half);

// The noise seed of zoning line k: hashed from the ground seed.
std::int32_t zoning_line_seed(std::int32_t ground_seed, std::size_t k);

// Lines zoning over an nx x nz grid (0.3 m samples, the map centred): zone 0
// where line 0's side < 0; else zone 1, or with `zones` = 3, zone 1 where line
// 1's side < 0 and zone 2 elsewhere. seeds: one noise seed per line.
void zone_lines(std::int32_t nx, std::int32_t nz, std::span<const ZoningLine> lines, std::span<const std::int32_t> seeds,
    std::int32_t zones, std::uint8_t* region, std::int32_t threads = 0);

// Enclosed zoning (kind 2; giantwood canopy plan §19.1, impl plan K2): the
// ellipse equation minus 1 plus meander, Q16; < 0 is inside (zone 0). dx / dz
// in mm from the map centre.
std::int64_t enclosed_value_q16(const EnclosedZoning& zone, std::int32_t seed, std::int64_t dx, std::int64_t dz);

// The meander noise seed of an enclosed zone: hashed from the ground seed.
std::int32_t zoning_enclosed_seed(std::int32_t ground_seed);

// What the server draws for an enclosed zone. Defaults are the prototype's
// (canopy plan §12, §13.2, §19.1): aspect 1-1.8, meander x0.5-2 of 0.10 at
// 57 m, centre within 7.7% of the map edge of the middle.
struct EnclosedRoll {
    std::int64_t share_q16 = 22938;              // the zone's share of the map (0.35)
    std::int64_t aspect_max_q16 = 117965;        // 1.8
    std::int64_t meander_q16 = 6554;             // 0.10
    std::int64_t meander_scale_lo_q16 = 32768;   // x0.5
    std::int64_t meander_scale_hi_q16 = 131072;  // x2
    std::int32_t meander_wl_mm = 57000;
    std::int64_t centre_jitter_q16 = 5046;       // of the longer map edge
};

// Draws a shape (centre, one of 8 directions, aspect, meander) and slides its
// size until zone 0 holds share_q16 of a 64 x 64 sample of the map. Integer
// only, so a seed rolls the same zone on every server. *share_q16 (optional):
// the share on that sample.
bool roll_enclosed_zoning(ProgramRng& rng, std::int32_t ground_seed, std::int32_t nx, std::int32_t nz,
    const EnclosedRoll& roll, EnclosedZoning* out, std::int64_t* share_q16, std::string* error);

// The region map of a recipe's ground program (lines, Voronoi or enclosed).
bool build_region_map(const TerrainRecipe& recipe, std::vector<std::uint8_t>* region, std::string* error,
    std::int32_t threads = 0);

// Chamfer (3-4 on 0.1 m units, the prototype's) distance in mm from each
// sample of `core` to the nearest sample of the map where region[s] == zone
// (inside = false) or != zone (inside = true), capped at cap_mm. Computed over
// core grown by the cap, so equal to the whole-map distance wherever it is
// below the cap. Indexed over `core`.
struct ZoneDistance {
    SampleBox core;
    std::vector<std::int32_t> mm;
    std::int32_t at(std::int32_t i, std::int32_t j) const {
        return mm[static_cast<std::size_t>(j - core.j0) * static_cast<std::size_t>(core.i1 - core.i0) +
            static_cast<std::size_t>(i - core.i0)];
    }
};
ZoneDistance zone_distance(std::span<const std::uint8_t> region, std::int32_t nx, std::int32_t nz, const SampleBox& core,
    std::uint8_t zone, bool to_outside, std::int32_t cap_mm);

// The same over any source set: source(i, j) true for the samples distances
// are measured to (a zone border and the map's edge, say).
ZoneDistance source_distance(std::int32_t nx, std::int32_t nz, const SampleBox& core, std::int32_t cap_mm,
    const std::function<bool(std::int32_t i, std::int32_t j)>& source);

// Depth into a zone (giantwood canopy plan §19.1): for every sample of the
// map, the chamfer distance in mm to the nearest sample outside `zone` or on
// the map's edge, capped at cap_mm; 0 outside the zone. Whole map.
std::vector<std::int32_t> zone_depth(std::span<const std::uint8_t> region, std::int32_t nx, std::int32_t nz,
    std::uint8_t zone, std::int32_t cap_mm);

// The halo, in samples, a module needs for distances capped at cap_mm.
std::int32_t zone_distance_halo(std::int32_t cap_mm);

// Region map + modules: a recipe's ground program into fields, `zone` set.
bool build_biome_fields(const TerrainRecipe& recipe, const ModuleRegistry& registry, BiomeFields* out, std::string* error,
    const BuildOptions& options = {});

// A feature's blend weight in Q16 (§4): inside its zone 0.5 at the border
// rising to 1 at `half`, outside 0.5 falling to 0; d_hard >= 0 (distance to a
// zone the field must die against) scales it to 0 there.
std::int64_t feature_weight_q16(bool inside, std::int64_t d_in, std::int64_t d_out, std::int64_t half, std::int64_t d_hard);

}  // namespace network_example::game_server::terrain
