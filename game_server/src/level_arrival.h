// Where those coming into a terrain level step out (the level gate's arrival)
// and where its players spawn, chosen on the server once the map and its
// navmesh are known (docs: memory level-entrance-plan, 2026-11-30):
//
//   1. the map's entrance stamp: a stamp site option whose entity template is
//      the level gate's exit (level_gate_exit), turned with its stamp -- used
//      when the ground under it is on the navmesh's biggest component;
//   2. otherwise, from the nearest such point to the map's centre (the
//      landing point), by the ground around it:
//      (a) ground gate  the existing upright exit, when flat_radius around
//                       the landing point stays within flat_range;
//      (c) flat hatch   the exit lying flat, face up, flat_hatch_height over
//                       the ground, when hatch_radius around it stays within
//                       hatch_range; lifted, it is not set on the ground and
//                       arrivals drop out of it;
//      (b) sky hatch    the exit hanging face down sky_hatch_height over the
//                       landing point, not set on the ground: arrivals drop.
//
// Every kind is the one portal prefab turned (Kernel_ServerCreatePortalWith-
// ExitRotation) by EulerDegrees (gameplay_config.h). The turns and the
// thresholds are the catalog's level_gate.arrival_choice (LevelArrivalParams).
#pragma once

#include <optional>
#include <string>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/terrain/terrain_types.h"

class dtNavMesh;

namespace network_example::game_server {

// The entity template a stamp site names to be the map's entrance.
inline constexpr const char* kLevelGateExitTemplate = "level_gate_exit";
// The level gate itself: the template a stamp site names to be the map's way
// back to the camp (level_gate.entrance), standing at the option's place with
// its stamp's heading. The scene's own level_gate.entrance wins over it.
inline constexpr const char* kLevelGateEntranceTemplate = "level_gate_entrance";

// The way arrivals face out of an exit prop turned by `rotation`: its front
// (+z) laid level; when the front points steeply up or down, the way its top
// leans (a hatch keeps the heading of the door it was turned from). *drop:
// the front points steeply down -- the exit hangs over a drop, and the
// forward returned (y < -0.7, heading kept) tells the kernel not to ground it.
KernelVec3 arrival_forward(const KernelQuat& rotation, bool* drop);

struct StampEntrance {
    KernelVec3 position{};   // map, scene coordinates
    KernelQuat rotation{0.0f, 0.0f, 0.0f, 1.0f};
    bool grounded = true;
};

struct LevelArrival {
    SceneArrivalKind kind = SceneArrivalKind::kDefault;
    SceneGatePose arrival;   // authored = true, the exit's rotation and grounding set
    KernelVec3 spawn{};      // on the ground at the landing point, 1.5 m up
    std::string note;        // one line for the log
};

// False with *error when the navmesh has no point an arrival could reach
// (within the map); false with an empty error when there is no navmesh.
bool choose_level_arrival(const terrain::HeightGrid& heights, const dtNavMesh* navmesh,
    const std::optional<StampEntrance>& stamp, const LevelArrivalParams& params, LevelArrival* out,
    std::string* error);

}  // namespace network_example::game_server
