// Server-side generation of the giantwood canopy (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md
// K3; spec docs/GIANTWOOD_CANOPY_PLAN.md §19.3). Runs on the composed map, so
// it sees the ground the players walk on, stamps included. Integer only: a
// seed generates the same canopy on every server, and the result goes into the
// recipe (terrain_canopy_format.h) for clients to build from.
//
// K3a (this part): the canopy field on a 3.6 m grid -- forest depth, the
// smoothed ground the layers follow (spec §19.2: max filter then blur, sigma
// raised until both layer surfaces are no steeper than the road grade cap),
// the layer surfaces, and layer 2's room (depth, height cap, pieces >= 0.1 ha,
// "layer 1 only" below the total threshold).
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_compose.h"

namespace network_example::game_server::terrain {

inline constexpr std::int32_t kCanopyCellSamples = 12;                            // heightfield samples per canopy cell
inline constexpr std::int32_t kCanopyCellMm = kCanopyCellSamples * kCellMm;      // 3.6 m

// A box on the ground the canopy keeps its ground structures off (a stamp's
// claim plus a gap; user 2026-12-03, trees clear stamps). Map-centred mm.
struct CanopyKeepOut {
    std::int64_t x0_mm = 0, z0_mm = 0, x1_mm = 0, z1_mm = 0;
};

// What a layout group (terrain_layout.h LayoutGroup) asks of the trees, by the
// points as they were placed: map-centred metres. Server only, like the
// layout: the recipe carries the trunks that came out of it.
struct CanopyTreePlan {
    struct At { double x = 0.0, z = 0.0; };
    // Nothing that stands on the ground within half_width of these lines, a
    // trunk's flare included.
    struct Path { At from, to; };
    std::vector<Path> paths;
    double path_half_width_m = 0.0;
    // One trunk at each of these, its radius drawn from the range; where it does
    // not fit, moved by up to drift_m. Left out when nothing that near fits.
    std::vector<At> set;
    double set_radius_min_m = 4.0, set_radius_max_m = 6.0;
    double drift_m = 0.0;
    // The density trees by side of this polygon (empty: `outside` is everywhere).
    struct Trees {
        bool none = false;
        double radius_min_m = 8.0, radius_max_m = 12.0;
        double spacing_m = 0.0;               // 0: the canopy's density_spacing
    };
    std::vector<At> outline;
    Trees inside, outside;
};

struct CanopyField {
    std::int32_t nx = 0, nz = 0;              // canopy cells per axis (corners, like samples)
    std::int64_t half_x_mm = 0, half_z_mm = 0;  // cell (0, 0) sits at (-half_x, -half_z)
    const HeightGrid* heights = nullptr;      // the composed ground (the caller's; outlives the field)
    std::vector<std::int32_t> ground_mm;      // ... sampled at the cells
    std::vector<std::int32_t> depth_mm;       // into the forest; 0 outside
    // Kept off by every trunk with its flare, every spiral and the low part
    // of every ground ramp; roads and platforms may pass high over them.
    std::vector<CanopyKeepOut> keep_out;
    const CanopyTreePlan* tree_plan = nullptr;   // a layout group's (the caller's); null: none
    std::vector<std::int32_t> follow_mm;      // smoothed ground + margin: what the layers follow
    std::vector<std::int32_t> piece;          // layer 2 room: piece id, -1 where there is none
    std::vector<std::int64_t> piece_m2;       // per piece id (all pieces, kept or not)
    std::vector<std::uint8_t> piece_kept;     // per piece id
    std::int32_t sigma_mm = 0;
    std::int32_t margin_mm = 0;
    std::int32_t steepest_q16 = 0;            // of the layer surfaces where they are checked
    std::int64_t layer2_all_m2 = 0;           // room by depth alone
    std::int64_t layer2_kept_m2 = 0;          // after the height cap, the piece size and the drops
    bool layer1_only = false;
    std::int32_t undulation_seed[2] = {0, 0};

    std::size_t at(std::int32_t i, std::int32_t j) const {
        return static_cast<std::size_t>(j) * static_cast<std::size_t>(nx) + static_cast<std::size_t>(i);
    }
    // Nearest cell of a world point (mm, centred frame), clamped to the grid.
    std::size_t cell(std::int64_t x_mm, std::int64_t z_mm) const;
    std::int32_t depth(std::int64_t x_mm, std::int64_t z_mm) const { return depth_mm[cell(x_mm, z_mm)]; }
    std::int32_t ground(std::int64_t x_mm, std::int64_t z_mm) const;   // bilinear on the 0.3 m samples
    // What the layers follow at a point (bilinear on follow_mm).
    std::int32_t follow(std::int64_t x_mm, std::int64_t z_mm) const;
    // A layer's walking surface (1 or 2): layer height + follow (bilinear) + undulation.
    std::int32_t layer_y(int layer, std::int64_t x_mm, std::int64_t z_mm, const CanopyParams& p) const;
    // The same over a given follow height (the layout lowers it near entrances).
    std::int32_t layer_y_over(int layer, std::int64_t x_mm, std::int64_t z_mm, std::int64_t follow_at, const CanopyParams& p) const;
    // Whether a layer has room at a point: layer 1 by depth; layer 2 by its kept room.
    bool room(int layer, std::int64_t x_mm, std::int64_t z_mm, const CanopyParams& p) const;
};

// drop_pieces: layer 2 piece ids to leave out (the fallback rule, spec §19.2);
// ids are stable for a map and parameters (scan order).
bool build_canopy_field(const TerrainRecipe& recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    const CanopyParams& params, std::span<const std::int32_t> drop_pieces, CanopyField* out, std::string* error);

}  // namespace network_example::game_server::terrain
