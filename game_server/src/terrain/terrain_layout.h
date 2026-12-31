// Server-side layout: picks stamps and finds each one a site, a base height and
// a turn, producing the recipe both ends then compose (implementation plan
// P2.1). A port of TerrainMapLayers.Layout (unity-terrain-example fe57fb3) for
// the painted-map ground:
//
//   - the stamps the map must hold (`required`), biggest first, then
//     stamp_count more from the pool (repeats allowed), biggest first;
//   - for each, try every site on the 12 m grid that keeps the footprint one
//     grid cell in from the map edge: base = midway between the lowest and
//     highest ground 8 m out, snapped to the nearest terrace level, plus
//     edge_raise so the border is a ridge rather than a dent (and high enough that the
//     stamp's lowest point stays 1 m above zero); ring = how far a ring_slope
//     cone needs to reach that ground (at least min_ring, at most max_ring);
//     the claim (footprint + ring) may not overlap an earlier claim nor cross a
//     cliff; the narrowest ring wins, with a little noise;
//   - turn: of the four turns and the mirror, the one that faces the stamp's
//     open sides toward the sides where the ground is closest to its base.
//
// This runs on the server only and its result travels in the recipe, so it may
// use float and does not need to match across platforms; it is still
// deterministic for a given seed on one build (own PRNG, no <random>).
// It does not reproduce Unity's placements (Unity draws from System.Random);
// P2.5 compares the quality of the result, not the sites.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "game_server/src/terrain/terrain_canopy.h"
#include "game_server/src/terrain/terrain_compose.h"

namespace network_example::game_server::terrain {

// `count` of a stamp on every map, each at least apart_m (centre to centre)
// from every other required stamp; between two, the larger apart holds.
// near_stamp set (`near: {id, min, max}`): each also stands near_min_m to
// near_max_m from a placed one of that required stamp (and no nearer than
// near_min_m to any), which takes the place of apart between the two. Such a
// stamp is placed after every required stamp without a near, so the one it
// measures from stands already (issue 5: the exit 40-70 m from the king).
// avoid (`avoid: [{id, distance}]`) sets the distance to another required
// stamp's in place of both aparts: an altar keeps 70 m from the next one but
// only 30 m from the king.
struct RequiredStamp {
    std::uint32_t stamp = 0;                 // index into the library
    std::int32_t count = 1;
    double apart_m = 0.0;
    std::int64_t near_stamp = -1;            // index into the library; -1: none
    double near_min_m = 0.0;
    double near_max_m = 0.0;
    struct Avoid {
        std::uint32_t stamp = 0;             // index into the library
        double distance_m = 0.0;
    };
    std::vector<Avoid> avoid;
};

// Metres between one of `a` and one of `b`, from both rules.
double required_apart_m(const RequiredStamp& a, const RequiredStamp& b);

// Stamps placed as one figure (`stamps.group`): named points in metres of the
// group's own frame, turned and moved over the map as a whole until every one
// has a site within tolerance_m of where the figure puts it, by the same rules
// any stamp's site keeps. The figure is data: nothing here knows what it is
// for. What the trees do about it goes by the same points. Like hand-placed
// stamps, the ones it names are not asked for their biome tags.
struct LayoutGroup {
    struct Point {
        std::string name;
        std::uint32_t stamp = 0;             // index into the library
        double x_m = 0.0, z_m = 0.0;
        std::int32_t facing = -1;            // the point its stamp's +z is turned to (nearest quarter turn); -1: as any stamp
    };
    std::vector<Point> points;               // placements come out in this order, before any other
    double tolerance_m = 5.0;
    double turn_jitter_deg = 0.0;            // off the four quarter turns, either way
    bool mirror = false;                     // x flipped on half the maps, by the seed
    std::int32_t tries = 600;
    using Line = std::pair<std::int32_t, std::int32_t>;   // two points
    double path_width_m = 0.0;               // no trunk on the ground across these
    std::vector<Line> paths;
    std::vector<Line> between;               // one trunk halfway along each
    double between_radius_min_m = 4.0, between_radius_max_m = 6.0;
    std::vector<std::int32_t> outline;       // the polygon inside / outside go by
    CanopyTreePlan::Trees inside, outside;
};

struct LayoutParams {
    std::int32_t stamp_count = 12;           // drawn at random, besides the required ones
    std::vector<RequiredStamp> required;
    std::optional<LayoutGroup> group;        // placed before everything else; its points count as required
    std::vector<std::uint32_t> stamp_pool;   // indices into the library; empty = all
    double base_step_m = 1.5;                // unused since issue 18: the base snaps to the terrace levels
    double edge_raise_m = 0.3;               // a stamp's border stands this far above its level (a ridge, not a dent)
    double ring_slope_deg = 30.0;
    double min_ring_m = 4.0;
    double max_ring_m = 24.0;
    double around_m = 8.0;                   // where the base looks at the ground
    double cliff_probe_m = 1.5;              // CrossesCliff's step
    double cliff_rise_m = 1.1;               // a rise this big over one probe step is a cliff
    double min_floor_m = 1.0;                // a stamp's lowest point stays this far above 0
    double ring_noise_m = 4.0;               // site score = ring + noise in [0, ring_noise)
    double center_clear_m = 0.0;             // no stamp or its ring within this of the map centre (half-size of a square)
    // Ground programs (docs/BIOME_FRAMEWORK_SPEC.md §9, D4): whether a stamp
    // may stand in a zone (by its footprint's centre). Empty = anywhere.
    std::function<bool(std::uint32_t stamp, std::uint8_t zone)> stamp_allowed;
};

struct LayoutReport {
    std::int32_t picked = 0;
    std::int32_t placed = 0;
    std::int32_t rejected_ring = 0;
    std::int32_t rejected_overlap = 0;
    std::int32_t rejected_cliff = 0;         // a cliff, or a ground program's no_stamp sample
    std::int32_t rejected_zone = 0;          // stamp_allowed said no
    std::int32_t rejected_apart = 0;         // too near another required stamp
    std::int32_t rejected_near = 0;          // outside its near band
    std::int32_t required = 0;               // of picked: those the map must hold ...
    std::int32_t required_placed = 0;        // ... and of placed
    std::vector<std::string> unplaced;       // stamp names that found no site
    std::vector<CanopyTreePlan::At> group_points;   // where the group's stamps stand (centres, map-centred), in its order
    std::int32_t group_tries = 0;            // turns and moves it took
};

// What a placed group asks of the trees.
CanopyTreePlan group_tree_plan(const LayoutGroup& group, const std::vector<CanopyTreePlan::At>& points);

// Small deterministic PRNG (splitmix64).
class LayoutRng {
public:
    explicit LayoutRng(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next();
    double next_double();                    // [0, 1)
    std::uint32_t next_below(std::uint32_t n);

private:
    std::uint64_t state_;
};

// Per stamp side (S, E, N, W in the stamp's own frame): the share of a band
// 3 m inside the border that sits within 0.6 m of border height.
std::vector<double> stamp_openness(const StampAsset& stamp);

// Fills recipe->placements. recipe must already describe the map and ground
// (cells, ground map, orientation, terrace params, ring slope): the layout
// reads the composed terrace stage to score sites. ring_tan_q16 is set from
// params.ring_slope_deg.
// fields: a ground program's (D4) -- its terrace, no_stamp samples counted as
// cliffs, zones for stamp_allowed; built here when the recipe has a program
// and none is given.
bool layout_stamps(TerrainRecipe* recipe, const TerrainLibrary& library, const LayoutParams& params,
    LayoutReport* report, std::string* error, const BiomeFields* fields = nullptr);

// Where stamps could stand (docs/BIOME_FRAMEWORK_SPEC.md §8.2), in m²: the
// map's cliff-probe lattice points (every cliff_probe_m) that layout would
// not call a cliff -- the same rule, so a ground program's no_stamp samples
// count as cliffs -- and that lie outside the centre clearance, times the
// lattice cell. Reads the terrace stage as layout_stamps does; fields as there.
bool usable_stamp_area_m2(const TerrainRecipe& recipe, const TerrainLibrary& library, const LayoutParams& params,
    double* out_m2, std::string* error, const BiomeFields* fields = nullptr);

// A stamp placed by hand (docs/LEVEL_AUTHORING_TOOLS_PLAN.md G5): where its
// footprint's low corner goes on the 0.3 m grid, its turn and mirror, and
// optionally its base; without one the base is the layout's own rule (midway
// between the lowest and highest ground around_m out).
struct FixedPlacement {
    std::uint32_t stamp = 0;                 // index into the library
    std::int32_t x_cells = 0;
    std::int32_t z_cells = 0;
    std::uint8_t turns = 0;
    bool mirror = false;
    bool has_base = false;
    std::int32_t base_cm = 0;
};

// Fills recipe->placements with `fixed`, each given the base and ring the
// layout would give it (ring from ring_slope, at least min_ring). Refused --
// false with *error naming the placement -- when a footprint leaves the map,
// needs a ring wider than max_ring, overlaps another's claim or the centre
// clearance, or its claim crosses a cliff: a hand-placed map is fixed, so
// those are the author's to fix, not the generator's to work around.
bool place_fixed_stamps(TerrainRecipe* recipe, const TerrainLibrary& library, const LayoutParams& params,
    const std::vector<FixedPlacement>& fixed, LayoutReport* report, std::string* error, const BiomeFields* fields = nullptr);

}  // namespace network_example::game_server::terrain
