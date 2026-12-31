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
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_canopy.h"

namespace network_example::game_server::terrain {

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
    std::vector<CanopyTrunk> trunks;   // the anchors' trunks first
    // What came out, for the count loop and the tests.
    std::int32_t area_factor_q16 = 0;    // forest area / (0.35 x 648 m x 648 m)
    std::int32_t layer_spirals = 0, entrances = 0, links = 0, ground_ramps = 0;
    std::int32_t entrances_lowered = 0;     // layer surface lowered there to keep the spiral within 3 turns
    std::int32_t entrances_over_turns = 0;  // still over 3 turns: hills around kept the surface up
    std::int32_t links_wanted = 0, ramps_wanted = 0;
    std::int64_t edge_max_mm = 0, edge_median_mm = 0;   // forest edge to the nearest way up
    std::int32_t unreachable_layer1 = 0, unreachable_layer2 = 0;
    std::vector<std::int32_t> unreachable_pieces;      // layer 2 piece ids (field.piece), sorted
};

bool lay_out_canopy(const CanopyField& field, const CanopyParams& params, std::int32_t ground_seed, const CanopyAsk& ask,
    CanopyLayout* out, std::string* error);

// The whole generation (spec §19.3 steps 3-12) with the count loop (step 10)
// and the fallback (step 11): entrances from entrance_min up until no forest
// edge is farther than entrance_max_edge from a way up (capped); layer
// spirals between ceil(trunks / 20 x layer 2 kept share) and trunks / 10,
// asking for more or loosening their gap and depth when darts cannot place
// them; layer 2 pieces the ground cannot reach dropped and everything rebuilt.
struct CanopyReport {
    CanopyAsk ask;                        // what the kept layout asked for
    std::int32_t layouts = 0, fallback_passes = 0;
    std::int32_t spiral_floor = 0, spiral_cap = 0;
    bool counts_met = false;              // spirals within floor..cap
    std::vector<std::int32_t> dropped_pieces;
    std::int64_t layer2_all_m2 = 0, layer2_kept_m2 = 0;
    CanopyLayout layout;                  // the kept one, with its measures
};

// drop: layer 2 pieces (field.piece ids) to leave out from the start.
bool generate_canopy(const TerrainRecipe& recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    const CanopyParams& params, CanopyStructures* out, CanopyReport* report, std::string* error,
    std::span<const std::int32_t> drop = {}, std::span<const CanopyKeepOut> keep_out = {}, const CanopyTreePlan* tree_plan = nullptr);

// For a recipe whose program carries module 8's parameter block and no module
// 8 structures yet: generates on the composed heights and appends the blocks.
// Anything else is left alone (true). region: zone per sample; empty builds it.
bool add_canopy_structures(TerrainRecipe* recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    std::string* error, CanopyReport* report = nullptr, std::span<const std::int32_t> drop = {},
    std::span<const CanopyKeepOut> keep_out = {}, const CanopyTreePlan* tree_plan = nullptr);

// The navmesh's fallback (impl plan K6): the layer 2 pieces holding the given
// canopy nodes (indices in the recipe's canopy) join *dropped, and the canopy
// is generated again without them. *rebuilt is false when no new piece came
// up (only layer 1 nodes, or pieces already dropped): nothing changed.
bool canopy_fallback(TerrainRecipe* recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    std::span<const std::int32_t> unreached_nodes, std::vector<std::int32_t>* dropped, bool* rebuilt, std::string* error,
    std::span<const CanopyKeepOut> keep_out = {}, const CanopyTreePlan* tree_plan = nullptr);

}  // namespace network_example::game_server::terrain
