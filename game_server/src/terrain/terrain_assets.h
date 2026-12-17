// Terrain asset formats (implementation plan P1.2). Both are written by the
// Unity authoring tools in unity-terrain-example (claude/stamp-export) or cooked
// from their output; the runtime never decodes PNG.
//
// NKHF v1 / v2 -- a heightfield on the 0.3 m grid (StampExporter.cs),
// little-endian:
//   0  char[4] "NKHF"
//   4  u16     version = 1, or 2 when flags bit 1 is set
//   6  u16     flags: bit 0 = border on the water line (a stamp)
//                     bit 1 = a hole mask follows the heights (a stamp only;
//                             version 2)
//   8  u32     cells_x        (samples_x = cells_x + 1)
//   12 u32     cells_z
//   16 u32     spacing_mm = 300
//   20 u32     reserved = 0
//   24 i16[samples_z][samples_x]  cm; row j is z = j * 0.3 m, column i is x.
//   then, with flags bit 1: ceil(samples_x * samples_z / 8) bytes, one bit per
//      sample in the same order as the heights (sample k = j * samples_x + i
//      is bit k % 8 of byte k / 8); 1 = a hole. Padding bits are 0.
// A stamp (flags bit 0) stores heights relative to its own border (border = 0)
// and must have every border sample at 0. A map dump (flags 0) stores
// absolute heights.
// The hole mask (Unity terrain Paint Holes, docs/BOSS_DEMO W7): compose
// writes no hole sample -- the ground around the stamp stays there -- and
// the blend ring and detail fade are measured to the nearest solid sample
// instead of to the footprint's square. At least one sample is solid; every
// solid sample on the border or next to a hole (8 neighbours) must be at 0,
// like the border of a stamp without holes. A hole's own height is ignored
// (write 0). A v1 stamp is a stamp with no holes and composes exactly as
// before.
//
// NKSM v1 -- a stamp's collision mesh (catalog `mesh:`), the solid parts the
// heightfield cannot hold (a round pedestal, pillars). It joins the static
// scene beside the canopy (collision and navmesh), turned and mirrored with
// its stamp. Little-endian:
//   0  char[4] "NKSM"
//   4  u16     version = 1
//   6  u16     flags = 0
//   8  u32     vertex_count    (1 .. 262144)
//   12 u32     triangle_count  (1 .. 524288)
//   16 u32     reserved = 0
//   20 u32     reserved = 0
//   24 i32[vertex_count][3]    x, y, z mm in the stamp's own frame: x, z from
//                              its low corner (0 .. edge), y above its border
//                              (the stamp's height 0), |y| <= 100 m
//   .. u32[triangle_count][3]  vertex indices; the front face is the one
//                              cross(b - a, c - a) points out of (a
//                              walkable face's normal points up). That is
//                              Unity's own front face in the same axes, so
//                              an exporter writes Unity's index order as it
//                              is -- no swap (checked on U5's altar export:
//                              swapped, rays pass through the tops). No
//                              index repeats inside a triangle.
//
// NKGM v1 -- a painted ground height map on the 1.2 m grid, cooked from
// GroundMapExporter.cs's 16-bit PNG (tools/terrain/ground_png_to_nkgm.py):
//   0  char[4] "NKGM"
//   4  u16     version = 1
//   6  u16     flags = 0
//   8  u32     samples_x
//   12 u32     samples_z
//   16 u32     spacing_mm = 1200
//   20 u32     reserved = 0
//   24 u16[samples_z][samples_x]  gray (0 black .. 65535 white); row j is
//                                 z = j * 1.2 m (south first, unlike the PNG).
//
// NKGL v1 -- the same ground already turned into terrace levels on the 0.3 m
// grid (ground_levels_from_gray; tools/terrain_ground_levels.cc), which is all
// compose reads from a ground map. Exact: compose gives the same heights from
// either. Much smaller once zipped (ground_0001: 14.6 KB against 62.8 KB; the
// 16-bit gray's low byte is blur noise deflate cannot squeeze), so a 1440 m
// map's ground fits a bundle. Little-endian:
//   0  char[4] "NKGL"
//   4  u16     version = 1
//   6  u16     flags = 0
//   8  u32     samples_x      (0.3 m grid: map cells + 1)
//   12 u32     samples_z
//   16 u32     spacing_mm = 300
//   20 u32     level_count    (terrace levels; samples hold 0 .. level_count)
//   24 runs, row by row (south first), never crossing a row: u16 length >= 1,
//      u8 level.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_types.h"

namespace network_example::game_server::terrain {

// NKSM: the stamp's frame (see above).
struct StampMesh {
    std::vector<std::int32_t> vertices_mm;   // x, y, z per vertex
    std::vector<std::uint32_t> indices;      // three per triangle

    bool empty() const { return indices.empty(); }
};

struct StampAsset {
    std::string name;
    std::int32_t cells_x = 0;
    std::int32_t cells_z = 0;
    std::vector<std::int16_t> cm;  // (cells_z + 1) rows of (cells_x + 1)
    // Per sample like cm, 1 = a hole; empty = none (every sample solid).
    std::vector<std::uint8_t> hole;
    StampMesh mesh;                // empty: none

    std::int32_t samples_x() const { return cells_x + 1; }
    std::int16_t at(std::int32_t i, std::int32_t j) const {
        return cm[static_cast<std::size_t>(j) * static_cast<std::size_t>(samples_x()) +
                  static_cast<std::size_t>(i)];
    }
    bool has_holes() const { return !hole.empty(); }
    bool solid(std::int32_t i, std::int32_t j) const {
        return hole.empty() ||
            hole[static_cast<std::size_t>(j) * static_cast<std::size_t>(samples_x()) + static_cast<std::size_t>(i)] == 0;
    }
};

// A painted ground: either gray on the 1.2 m grid (NKGM) or, when level_count
// is set, terrace levels on the 0.3 m grid (NKGL). samples_x / samples_z count
// whichever grid it holds.
struct GroundMapAsset {
    std::string name;
    std::int32_t samples_x = 0;
    std::int32_t samples_z = 0;
    std::vector<std::uint16_t> gray;
    std::int32_t level_count = 0;
    std::vector<std::uint8_t> levels;

    bool is_levels() const { return level_count > 0; }
};

// A stamp: flags bit 0 set, edges a multiple of 6 m, every border sample 0,
// and with a hole mask the rules above. out->mesh is left empty.
bool parse_stamp(std::span<const std::uint8_t> bytes, std::string name, StampAsset* out, std::string* error);

// Any NKHF heightfield without a hole mask (a stamp or a map dump) as a grid
// of absolute cm.
bool parse_height_grid(std::span<const std::uint8_t> bytes, HeightGrid* out, std::string* error);

std::vector<std::uint8_t> write_nkhf(const HeightGrid& grid, std::uint16_t flags);

// A stamp as NKHF: v1 without holes (byte for byte write_nkhf(grid, 1)), v2
// with them.
std::vector<std::uint8_t> write_stamp_nkhf(const StampAsset& stamp);

// An NKSM for a stamp of cells_x by cells_z cells: checks the header, the
// counts, every vertex inside the footprint and every index.
bool parse_stamp_mesh(std::span<const std::uint8_t> bytes, std::int32_t cells_x, std::int32_t cells_z, StampMesh* out,
    std::string* error);

std::vector<std::uint8_t> write_nksm(const StampMesh& mesh);

// NKGM or NKGL, by magic.
bool parse_ground_map(std::span<const std::uint8_t> bytes, std::string name, GroundMapAsset* out, std::string* error);

std::vector<std::uint8_t> write_nkgm(const GroundMapAsset& map);
std::vector<std::uint8_t> write_nkgl(const GroundMapAsset& map);

}  // namespace network_example::game_server::terrain
