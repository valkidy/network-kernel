// The giantwood canopy as recipe data (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K3;
// spec docs/GIANTWOOD_CANOPY_PLAN.md §19). Module 8 of the ground program:
// its parameter block holds the catalog's tunables, its structure blocks what
// the server generated, all in integer millimetres in the map's centred frame.
// The client never re-runs the generation (spec §19.7); it builds geometry
// from these blocks (K4).
//
// Parameter block, version 2 (ramp_grade added): CanopyParams as consecutive little-endian i32.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"

namespace network_example::game_server::terrain {

inline constexpr std::uint8_t kModuleCanopy = 8;
inline constexpr std::uint8_t kCanopyVersion = 2;

// Defaults are the prototype's (spec §19.2-§19.4, §19.8). Grades in Q16.
struct CanopyParams {
    std::int32_t forest_zone = 0;              // region index of the forest (enclosed zoning: 0)
    std::int32_t layer1_mm = 24000;            // above the smoothed ground
    std::int32_t layer2_mm = 38000;
    std::int32_t undulation_mm = 2000;         // +- within a layer
    std::int32_t undulation_wl_mm = 220000;
    std::int32_t road_width_mm = 8000;
    // How deep a road, ring or spiral hangs under the middle of its walking
    // surface: they are half cylinders, flat side up (user 2026-12-21; a flat
    // slab of 1000 before). Half of road_width_mm makes the section round.
    std::int32_t deck_mm = 4000;
    std::int32_t layer1_depth_mm = 28000;      // room: forest depth a layer needs
    std::int32_t layer2_depth_mm = 75000;
    std::int32_t grade_check_depth1_mm = 20000;  // where the smoothed surface's grade is checked
    std::int32_t grade_check_depth2_mm = 65000;
    std::int32_t sigma_start_mm = 15000;
    std::int32_t sigma_step_mm = 5000;
    std::int32_t sigma_max_mm = 200000;
    std::int32_t road_grade_cap_q16 = 13107;   // 20%
    std::int32_t layer2_height_cap_mm = 60000; // layer 2 surface above the ground
    std::int32_t layer2_piece_min_m2 = 1000;   // 0.1 ha
    std::int32_t layer2_min_total_m2 = 20000;  // below: layer 1 only (2 ha, impl plan D2)
    std::int32_t spiral_grade_q16 = 8520;      // 13%
    std::int32_t link_grade_q16 = 13107;       // 20%, roads between the layers
    std::int32_t ramp_grade_q16 = 13107;       // 20%, ground ramps
    std::int32_t node_spacing1_mm = 45000;
    std::int32_t node_spacing2_mm = 52000;
    std::int32_t max_edge_mm = 95000;
    std::int32_t extra_edge_q16 = 11796;       // 18%
    std::int32_t dead_end_q16 = 14418;         // 22%
    std::int32_t dead_end_min_mm = 18000;
    std::int32_t dead_end_max_mm = 32000;
    std::int32_t disc_gap_mm = 110000;
    std::int32_t disc_min_mm = 17000;
    std::int32_t disc_max_mm = 22000;
    std::int32_t disc_count_max = 6;
    std::int32_t trunk_radius_mm = 10000;      // spiral and entrance trunks
    std::int32_t ring_band_mm = 6000;          // from the trunk to the ring's nominal edge; built kCanopyRingOverlapMm past both
    std::int32_t entrance_width_mm = 6000;
    std::int32_t spiral_gap_mm = 140000;       // layer spirals apart
    std::int32_t spiral_depth_mm = 110000;
    std::int32_t entrance_depth_min_mm = 22000;
    std::int32_t entrance_depth_max_mm = 40000;
    std::int32_t entrance_min = 4;
    std::int32_t entrance_cap = 12;
    std::int32_t entrance_max_edge_mm = 120000;
    std::int32_t link_count = 2;               // at 648 m / share 0.35, scaled by forest area
    std::int32_t ground_ramp_count = 3;
    std::int32_t support_every_mm = 30000;
    std::int32_t density_spacing_mm = 42000;
    std::int32_t flare_q16 = 88474;            // trunk base 1.35 r
    std::int32_t base_gap_mm = 8000;           // between trunk bases (giant capsule 6 m + 2 m)
    std::int32_t crossing_gap_mm = 6000;
    std::int32_t ramp_crossing_gap_mm = 5000;

    bool operator==(const CanopyParams&) const = default;
};

// The parameters a catalog may set (impl plan K7), by key: a field's name with
// _mm dropped (the catalog gives metres), _q16 read as _percent, any other
// as a whole number. forest_zone is not among them (the roll sets it).
enum class CanopyParamUnit : std::uint8_t { kMetres, kPercent, kWhole };
struct CanopyParamField {
    const char* key;
    std::int32_t CanopyParams::*member;
    CanopyParamUnit unit;
};
std::span<const CanopyParamField> canopy_param_fields();
// A catalog value in a field's unit as the field holds it (mm, Q16 llround, as is).
std::int64_t canopy_param_value(CanopyParamUnit unit, double catalog_value);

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
    std::int32_t y_mm = 0;               // its platform's walking surface (the layer there)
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

enum class CanopyTrunkKind : std::uint8_t { kLayerSpiral = 0, kEntrance = 1, kSupport = 2, kDisc = 3, kDensity = 4 };

// A trunk: a cylinder from the ground through every layer (K4 sets its ends).
struct CanopyTrunk {
    std::int32_t x_mm = 0, z_mm = 0, radius_mm = 0;
    CanopyTrunkKind kind = CanopyTrunkKind::kDensity;
};

// Everything the server generated, as module 8's structure blocks carry it.
struct CanopyStructures {
    std::int32_t sigma_mm = 0, margin_mm = 0;   // the smoothing the layers used (spec §19.7)
    bool layer1_only = false;
    std::uint64_t mesh_hash = 0;                // static_extras_hash of the geometry (K4); clients rebuild and compare
    std::vector<CanopyAnchor> anchors;
    std::vector<CanopyNode> nodes;
    std::vector<CanopyRoad> roads;
    std::vector<CanopyTrunk> trunks;
};

// One block per record, the record kind in its first byte; header first, then
// anchors, nodes, roads, trunks (the order the indices refer to).
std::vector<ProgramBlock> encode_canopy(const CanopyStructures& s);
// Structure blocks of module 8, in program order. False on a malformed or
// out-of-order block, or an index out of range.
bool decode_canopy(std::span<const ProgramBlock* const> blocks, CanopyStructures* out, std::string* error);

// A recipe's canopy: its parameter block and decoded structures. *has is
// false (and true returned) when the program carries no module 8 structures.
bool recipe_canopy(const TerrainRecipe& recipe, CanopyParams* params, CanopyStructures* out, bool* has, std::string* error);

// Marks blocked (no navmesh, no spawn) the samples inside a trunk's collision
// -- its flared base (flare_q16 x radius), or the trunk for an entrance spiral,
// which has none -- within box of an nx x nz sample grid centred on the origin
// (spec §19.4). Blocking only the trunk left the ring between it and the
// flare as a walled-in island per tree (K6: ground reach 0.979).
void mark_canopy_blocked(std::span<const CanopyTrunk> trunks, std::int32_t flare_q16, std::int32_t nx, std::int32_t nz, const SampleBox& box,
    std::vector<std::uint8_t>* blocked);

// The radius of the level platform a road meets at this node (K4 builds it):
// an anchor's ring outer edge, a disc, else a pad half a road wide + 0.6 m.
inline constexpr std::int32_t kCanopyPadMarginMm = 600;
std::int64_t canopy_platform_radius_mm(const CanopyNode& n, const CanopyParams& p);

// Rings and spirals are built this much past their band on both sides: into
// the trunk, so no gap shows against its facets, and out, so that a 3 m
// radius body fits between the trunk and the rim (band 6 m: 8 m wide, as the
// roads; at 0 such bodies cannot use a spiral).
inline constexpr std::int32_t kCanopyRingOverlapMm = 1000;

// What a spiral climbs in one turn at the spiral grade, along its middle.
std::int64_t canopy_spiral_rise_per_turn_mm(const CanopyParams& p);
// Where one turn of a spiral, its rings or a road at them passes over another
// with less than deck_mm + 3 m between, the upper one is built thinner, down to
// this, to leave 3 m to walk in. (Keeping the full depth took a mouth of 0.43
// turn at 20%: no room was left on a ring for its roads, and 4 of 16 648 m
// forests lost their whole layer 2, 2026-12-21.)
inline constexpr std::int32_t kCanopyThinMm = 1000;
inline constexpr std::int32_t kCanopyHeadroomMm = 3000;
// How much of a turn (1/2^24) a spiral is too low under the ring over it even
// for that: the mouth cut out of the upper ring, and on a layer spiral's lower
// ring the stretch roads must not join. The layout keeps roads out of it, the
// geometry cuts it.
std::int64_t canopy_spiral_mouth_q24(const CanopyParams& p);

// A point on a road's centre line, t in [0, 1] (what K4 builds from).
void canopy_road_point(const CanopyRoad& road, double t, double* x_mm, double* z_mm);
double canopy_road_y(const CanopyRoad& road, double t);   // mm, linear between the samples

std::vector<std::uint8_t> encode(const CanopyParams& p);
bool decode(std::span<const std::uint8_t> b, CanopyParams* p);

// The canopy module for a registry: decodes (and so checks) its blocks;
// writes the trunk interiors into `blocked`.
std::unique_ptr<Module> make_canopy_module();

}  // namespace network_example::game_server::terrain
