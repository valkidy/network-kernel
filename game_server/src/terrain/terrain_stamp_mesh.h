// Stamp collision meshes (NKSM, terrain_assets.h) placed where their stamps
// stand: the solid parts a heightfield cannot hold (a round pedestal,
// pillars). They join the static scene beside the canopy -- collision and
// navmesh alike -- rebuilt from the recipe and the library on both sides, so
// nothing extra crosses the network and nothing extra is hashed (the library
// hash already covers every mesh).
#pragma once

#include <cstdint>

#include "game_server/src/terrain/terrain_compose.h"
#include "game_server/src/terrain/terrain_physics.h"

namespace network_example::game_server::terrain {

// Where placement p puts a point of its stamp's own frame (x, z mm from the
// stamp's low corner, edge_mm the stamp's edge): mm from the footprint's low
// corner. The inverse of turn_source: a stamp sample lands on the map sample
// write_stamps writes it to.
void place_stamp_point(const TerrainPlacement& p, std::int64_t edge_mm, std::int64_t x_mm, std::int64_t z_mm,
    std::int64_t* u_mm, std::int64_t* v_mm);

// Appends every placed stamp's mesh, in placement order, in the static
// scene's frame (world mm, map centre at the origin; y = the placement's
// base plus the stamp-frame height). A mirrored placement reverses each
// triangle's winding so its front face stays the front. Returns how many
// placements added a mesh. The recipe must already have passed
// validate_recipe against `library`.
std::uint32_t append_stamp_meshes(const TerrainRecipe& recipe, const TerrainLibrary& library, StaticExtras* out);

}  // namespace network_example::game_server::terrain
