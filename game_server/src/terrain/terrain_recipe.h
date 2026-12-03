// A terrain recipe as bytes (implementation plan P3): what the bundle carries
// so that every client composes the same map (plan §3.2, T1 / T2).
//
// NKTR v1, little-endian:
//   char[4] "NKTR", u16 version = 1, u16 reserved = 0
//   u64 library_hash      (terrain_library_hash: stamps + ground maps, in order)
//   u64 heights_hash      (height_grid_hash of the composed map)
//   i32 seed, i32 cells_x, i32 cells_z, u32 ground_map, u8 ground_orientation, u8[3] 0
//   terrace: i32 levels, i32 level_height_mm, i32 black_mm, i32 riser_run_mm,
//            i32 cliff_width_mm, i64 cliff_share_q16, i32 cliff_wavelength_mm
//   detail:  i32 amplitude_mm, i32 wavelength_mm
//   i64 ring_tan_q16
//   u32 placement count, then per placement:
//            u32 stamp, i32 x_cells, i32 z_cells, i32 base_cm, i32 ring_mm, u8 turns, u8 mirror, u8[2] 0
//
// NKTR v2 (docs/BIOME_FRAMEWORK_SPEC.md §6): written only when the recipe has a
// ground program (program.biome != 0); a recipe without one is still written
// as v1, byte for byte. v2 = v1 with version 2 and, between ring_tan_q16 and
// the placement count, the ground program:
//   u16 biome, u16 framework_version, u64 program_hash, i32 ground_seed,
//   u8 base_level, u8 zoning_kind, u8 feature_count, u8 0,
//   u8 feature_ids[3], u8 spawn_feature, u16 share_q16[3], u16 0, i32 blend_mm,
//   zoning lines:   u8 count, u8[3] 0, per line i32 cos_q16, sin_q16, off_mm,
//                   bend_q16, meander_mm, meander_wl_mm
//   zoning Voronoi: i32 region_mm, i32 warp_mm, u16 sites, u16 0
//   zoning enclosed (kind 2, giantwood canopy impl plan K2): i32 centre_x_mm,
//                   centre_z_mm, cos_q16, sin_q16, semi_u_mm, semi_v_mm,
//                   meander_q16, meander_wl_mm, then the lines block (0-1
//                   lines, splitting the outside). An older parser refuses it
//                   as an unknown zoning kind.
//   u8 module count, u8[3] 0, per module:    u8 id, u8 version, u16 length, payload
//   u16 structure count, u16 0, per structure: u8 id, u8 version, u16 length, payload
//
// NKTR v3 (biome T2, catalog features): v2 with version 3 and, right after
// blend_mm, u32 zone_modules[3] -- each zone's zone-bound modules, bit
// (1 << module id). Written only when the program's binding is not v2's
// fixed one (GroundProgram::zone_modules, v2_zone_modules); every program
// the shipped biomes roll is still v2, byte for byte. A v2 recipe reads
// back with the fixed binding.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_compose.h"

namespace network_example::game_server::terrain {

// FNV-1a over every stamp's and ground map's name, size and samples, in
// library order. A recipe only means something against the library it was made
// from; a client with a different library refuses it instead of composing a
// different map.
std::uint64_t terrain_library_hash(const TerrainLibrary& library);

struct StoredRecipe {
    TerrainRecipe recipe;
    std::uint64_t library_hash = 0;
    std::uint64_t heights_hash = 0;
};

std::vector<std::uint8_t> write_recipe(const StoredRecipe& stored);
bool parse_recipe(std::span<const std::uint8_t> bytes, StoredRecipe* out, std::string* error);

}  // namespace network_example::game_server::terrain
