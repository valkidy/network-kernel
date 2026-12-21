// A composed heightfield as the kernel's static collision scene
// (implementation plan P1.7): square Jolt HeightFieldShape tiles in one
// StaticCompoundShape, serialized with SaveWithChildren and wrapped in the
// 88 byte NKMJOLT1 header that PhysicsWorld::load_static_scene validates.
// load_static_scene restores any Jolt shape (sRestoreWithChildren), so this
// needs no new kernel export: it goes through KernelStaticCollisionSceneConfig
// like a baked joltmesh.
//
// Tiles: tile_cells x tile_cells cells (48 m by default), neighbours sharing
// their edge row of samples; the last tile in a row or column is shorter when
// the map edge is not a multiple of the tile. Jolt rounds a tile's sample count
// up to its block size and fills the padding with no-collision samples, so a
// 161-sample tile needs no special handling (T7).
//
// Coordinates: sample (i, j) lands at world x = i * 0.3 m - origin, z likewise,
// with origin = half the map edge -- the map centre is the world origin (plan
// §9). The heights are the grid's cm / 100.
//
// Unlike compose, this is float work inside Jolt and is not part of the hash.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_types.h"

namespace network_example::game_server::terrain {

// Static shapes beside the heightfield, in the same compound: the giantwood
// canopy's roads, platforms and spirals as one triangle mesh, its trunks as
// vertical cylinders (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K1). World
// millimetres, map centre at the origin -- the heightfield's frame. Integers,
// so a client and the server hash the same thing whatever their float
// arithmetic does (plan D5); Jolt gets them as metres.
struct StaticMesh {
    std::vector<std::int32_t> vertices_mm;   // x, y, z per vertex
    // Three per triangle. A walkable face is counter-clockwise seen from above
    // (its normal points up): Recast reads the winding (canopy plan §20.3).
    std::vector<std::uint32_t> indices;
};

struct StaticCylinder {                      // upright
    std::int32_t x_mm = 0;
    std::int32_t z_mm = 0;
    std::int32_t bottom_mm = 0;
    std::int32_t top_mm = 0;
    std::int32_t radius_mm = 0;                 // at bottom_mm
    // 0: a straight cylinder, radius_mm all the way up. Otherwise a frustum,
    // radius_mm at the bottom to this at the top: a trunk's flare, whose
    // sides the navmesh may walk where they are gentle enough.
    std::int32_t top_radius_mm = 0;

    bool tapered() const { return top_radius_mm > 0 && top_radius_mm != radius_mm; }
};

struct StaticExtras {
    StaticMesh mesh;
    std::vector<StaticCylinder> cylinders;
    // For the navmesh bake only: sheets inside the mesh's thick closed bodies.
    // Recast sees surfaces, not solids, so the ground inside a buried ramp
    // would be a room to stand in. Nothing collides with or draws them and
    // static_extras_hash leaves them out: only the server bakes.
    StaticMesh nav_fill;

    bool empty() const { return mesh.indices.empty() && cylinders.empty(); }
};

// FNV-1a over "NKSX", version, then every vertex, index and cylinder, in order.
// The value a recipe records and a client compares (K4).
std::uint64_t static_extras_hash(const StaticExtras& extras);

// Counts, index ranges, cylinder sizes. Empty is valid.
bool check_static_extras(const StaticExtras& extras, std::string* error);

struct TerrainArtifactOptions {
    std::int32_t tile_cells = 160;          // 48 m
    std::uint32_t block_size = 8;           // Jolt HeightFieldShapeSettings::mBlockSize, 2-8; 8 is smallest (1.64 B/sample at 1 km)
    std::uint32_t bits_per_sample = 8;      // ... ::mBitsPerSample, 1-16; 8 keeps the surface within 1.7 cm of the int16 heights
    // Collide against every sample_stride-th sample (1 = the 0.3 m grid, 2 =
    // 0.6 m). Coarser means fewer triangles under each character and a
    // smaller artifact, at the price of the surface cutting corners off the
    // composed heights. tile_cells and the map edge must divide by it.
    std::int32_t sample_stride = 1;
    // Added to the compound after the heightfield tiles. Null or empty: the
    // artifact is byte for byte the heightfield-only one.
    const StaticExtras* extras = nullptr;
};

struct TerrainArtifactStats {
    std::uint32_t tiles = 0;
    std::uint64_t payload_bytes = 0;
};

// World position of sample 0 (the map's low corner): minus half the map edge.
float terrain_world_origin_x(const HeightGrid& grid);
float terrain_world_origin_z(const HeightGrid& grid);

bool build_static_scene_artifact(const HeightGrid& grid, const TerrainArtifactOptions& options,
    std::vector<std::uint8_t>* artifact, TerrainArtifactStats* stats, std::string* error);

}  // namespace network_example::game_server::terrain
