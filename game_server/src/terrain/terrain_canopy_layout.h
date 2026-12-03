// The giantwood canopy's layout (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K3; spec
// docs/GIANTWOOD_CANOPY_PLAN.md §19.3 steps 5-9 and 11): cross-layer anchors,
// each layer's road network, dead ends, junction discs, layer links and ground
// ramps, then which tree nodes the ground reaches.
//
// Server only (spec §19.7): the draws come from a seeded ProgramRng, the
// geometry in between is double, and everything kept is integer millimetres
// in the map's centred frame -- the recipe carries the result, clients never
// re-run this. Road heights are 9 samples along the curve; the checks here
// (crossings, digging, grades) run on what those samples build, so the
// geometry K4 makes from the recipe is the geometry that was checked.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_canopy.h"

namespace network_example::game_server::terrain {

// A cross-layer trunk: low 0 is an entrance spiral (ground <-> layer 1),
// low 1 a layer spiral (layer 1 <-> 2).
struct CanopyAnchor {
    std::int32_t x_mm = 0, z_mm = 0;
    std::uint8_t low = 0, high = 1;
};

enum class CanopyNodeKind : std::uint8_t { kAnchor = 0, kNode = 1, kDisc = 2, kTip = 3 };

struct CanopyNode {
    std::int32_t x_mm = 0, z_mm = 0;
    std::uint8_t layer = 1;
    CanopyNodeKind kind = CanopyNodeKind::kNode;
    std::int32_t anchor = -1;            // kAnchor: index into anchors
    std::int32_t disc_radius_mm = 0;     // kDisc
};

enum class CanopyRoadKind : std::uint8_t { kRoad = 0, kLink = 1, kGroundRamp = 2 };

inline constexpr int kCanopyRoadSamples = 9;   // heights at t = i / 8

struct CanopyRoad {
    CanopyRoadKind kind = CanopyRoadKind::kRoad;
    std::uint8_t layer = 1;              // kRoad: its layer; kLink: 2 (from) to 1; kGroundRamp: 1 to the ground
    std::int32_t from = -1, to = -1;     // node ids; a ground ramp's `to` is -1 (the ground)
    std::int32_t ctrl_mm[4][2] = {};     // cubic Bezier in plan (x, z); ends trimmed to anchor rings
    std::int32_t y_mm[kCanopyRoadSamples] = {};   // walking surface; a ramp's last is the ground at its foot
};

// What one layout attempt asks for (the count loop, K3c, varies these).
struct CanopyAsk {
    std::int32_t layer_spirals = 2;      // before the area scale (none on a layer-1-only map)
    std::int32_t entrances = 4;          // before the area scale
    std::int32_t spiral_gap_mm = 140000;
    std::int32_t spiral_depth_mm = 110000;
};

struct CanopyLayout {
    std::vector<CanopyAnchor> anchors;
    std::vector<CanopyNode> nodes;
    std::vector<CanopyRoad> roads;
    // What came out, for the count loop and the tests.
    std::int32_t area_factor_q16 = 0;    // forest area / (0.35 x 648 m x 648 m)
    std::int32_t layer_spirals = 0, entrances = 0, links = 0, ground_ramps = 0;
    std::int32_t links_wanted = 0, ramps_wanted = 0;
    std::int64_t edge_max_mm = 0, edge_median_mm = 0;   // forest edge to the nearest way up
    std::int32_t unreachable_layer1 = 0, unreachable_layer2 = 0;
    std::vector<std::int32_t> unreachable_pieces;      // layer 2 piece ids (field.piece), sorted
};

bool lay_out_canopy(const CanopyField& field, const CanopyParams& params, std::int32_t ground_seed, const CanopyAsk& ask,
    CanopyLayout* out, std::string* error);

// A point on a road's centre line, t in [0, 1] (the same evaluation K4 uses).
void canopy_road_point(const CanopyRoad& road, double t, double* x_mm, double* z_mm);
double canopy_road_y(const CanopyRoad& road, double t);   // mm, linear between the samples

}  // namespace network_example::game_server::terrain
