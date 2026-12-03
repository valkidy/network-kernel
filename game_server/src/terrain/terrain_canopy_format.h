// The giantwood canopy as recipe data (docs/GIANTWOOD_CANOPY_IMPL_PLAN.md K3;
// spec docs/GIANTWOOD_CANOPY_PLAN.md §19). Module 8 of the ground program:
// its parameter block holds the catalog's tunables, its structure blocks what
// the server generated, all in integer millimetres in the map's centred frame.
// The client never re-runs the generation (spec §19.7); it builds geometry
// from these blocks (K4).
//
// Parameter block, version 1: CanopyParams as consecutive little-endian i32.
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_biome.h"

namespace network_example::game_server::terrain {

inline constexpr std::uint8_t kModuleCanopy = 8;
inline constexpr std::uint8_t kCanopyVersion = 1;

// Defaults are the prototype's (spec §19.2-§19.4, §19.8). Grades in Q16.
struct CanopyParams {
    std::int32_t forest_zone = 0;              // region index of the forest (enclosed zoning: 0)
    std::int32_t layer1_mm = 24000;            // above the smoothed ground
    std::int32_t layer2_mm = 38000;
    std::int32_t undulation_mm = 2000;         // +- within a layer
    std::int32_t undulation_wl_mm = 220000;
    std::int32_t road_width_mm = 8000;
    std::int32_t deck_mm = 1000;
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
    std::int32_t link_grade_q16 = 13107;       // 20%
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
    std::int32_t ring_band_mm = 6000;          // ring platform width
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
};

std::vector<std::uint8_t> encode(const CanopyParams& p);
bool decode(std::span<const std::uint8_t> b, CanopyParams* p);

// The canopy module for a registry: decodes its blocks; writes no fields yet
// (K4 adds the trunk interiors to `blocked`).
std::unique_ptr<Module> make_canopy_module();

}  // namespace network_example::game_server::terrain
