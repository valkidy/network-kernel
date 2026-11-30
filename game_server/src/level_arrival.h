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
//      (c) flat hatch   the exit lying flat, face up, when hatch_radius
//                       around it stays within hatch_range;
//      (b) sky hatch    the exit hanging face down sky_hatch_height over the
//                       landing point, not set on the ground: arrivals drop.
//
// Every kind is the one portal prefab turned (Kernel_ServerCreatePortalWith-
// ExitRotation); the turns are Unity's Euler angles in degrees, applied roll
// (about z), then pitch (about x), then yaw (about y), so the numbers read the
// same as in Unity's inspector. A prefab's front is its local +z.
#pragma once

#include <optional>
#include <string>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/terrain/terrain_types.h"

class dtNavMesh;

namespace network_example::game_server {

// The entity template a stamp site names to be the map's entrance.
inline constexpr const char* kLevelGateExitTemplate = "level_gate_exit";

struct EulerDegrees {
    float roll = 0.0f;
    float pitch = 0.0f;
    float yaw = 0.0f;
};

struct LevelArrivalParams {
    EulerDegrees ground{0.0f, 0.0f, -90.0f};      // upright, front to -x
    EulerDegrees flat_hatch{0.0f, -90.0f, -90.0f}; // front up, top to -x
    EulerDegrees sky_hatch{0.0f, 90.0f, -90.0f};   // front down, top to -x
    float sky_hatch_height_meters = 4.0f;
    float flat_radius_meters = 12.0f;
    float flat_range_meters = 1.0f;
    float hatch_radius_meters = 1.5f;
    float hatch_range_meters = 0.6f;
    float stamp_reach_radius_meters = 2.0f;        // the stamp entrance's ground to the navmesh
};

// Unity's Euler order: q = yaw (y) * pitch (x) * roll (z).
KernelQuat euler_rotation(const EulerDegrees& e);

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
