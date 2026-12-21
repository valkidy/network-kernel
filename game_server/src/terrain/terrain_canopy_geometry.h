// The giantwood canopy's collision geometry, built from the recipe's module 8
// structure blocks (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K4; spec
// docs/GIANTWOOD_CANOPY_PLAN.md §19.4). Server and client both run it after
// compose: integer millimetres throughout (integer Bezier, integer sine
// series), so every platform builds the same vertices, and the server's
// static_extras_hash travels in the canopy header for the client to check.
//
// Built:
//   - roads, links and ground ramps: half cylinders along their curves, the
//     flat side up (8 m wide, 4 m deep: a branch, user 2026-12-21); level on
//     the platforms they join and 3 m past them, the rise spread over the span
//     between (a ramp fades into its platform over 20 m); at a tree the road
//     runs on under the ring into the trunk;
//   - platforms: discs and a pad at every other node (two roads meeting at a
//     bend leave a wedge open on the outside without one), flat on top, half
//     an ellipsoid below;
//   - around anchor trunks a spiral at the spiral grade and its upper ring, one
//     half cylinder that ends rounded at the mouth (where the spiral passes
//     under it), its start angle chosen away from the roads attached there;
//     an entrance spiral starts on the real ground, a layer spiral on a lower
//     ring closed all the way round. Where one turn passes over another with
//     little room, the upper one is thinner (kCanopyThinMm);
//   - trunks: an upright cylinder from below the ground to above every layer,
//     plus a flared base (not for entrance spirals, whose foot it would
//     bury).
// Every body of the mesh is closed and its faces point out. The tubes are thick
// enough to hold a room Recast would walk in, so extras.nav_fill has sheets
// inside them for the server's bake.
#pragma once

#include <cstdint>
#include <string>

#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_physics.h"

namespace network_example::game_server::terrain {

struct CanopyGeometryStats {
    std::int64_t vertices = 0, triangles = 0;
    std::int32_t cylinders = 0;
    // Largest height difference where a walking surface meets another: road
    // ends against their platforms, spirals against rings and the ground,
    // ramp feet against the ground at their edges.
    std::int32_t max_junction_step_mm = 0;
    const char* max_junction_at = "";   // which kind of junction that was
    // Steepest stretch along any road, link or ramp as built (Q16 rise/run).
    std::int32_t max_road_grade_q16 = 0;
    std::int32_t max_road_grade_road = -1;   // which road (index in the structures)
};

bool build_canopy_geometry(const CanopyStructures& s, const CanopyParams& p, const HeightGrid& heights, StaticExtras* out,
    CanopyGeometryStats* stats, std::string* error);

// The recipe's canopy as static-scene extras. *has = false (true returned)
// for a recipe without one. False on malformed blocks or when the built
// geometry's hash is not the one the server recorded.
// The composed ground (mm) at a point of the centred frame: bilinear on the
// samples, as the geometry stands trunks and feet on it.
std::int32_t canopy_ground_mm(const HeightGrid& heights, std::int64_t x_mm, std::int64_t z_mm);

bool canopy_extras_for_recipe(const TerrainRecipe& recipe, const HeightGrid& heights, StaticExtras* out, bool* has,
    std::string* error);

}  // namespace network_example::game_server::terrain
