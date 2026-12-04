#ifndef GAME_SERVER_PATROL_NAVIGATION_H_
#define GAME_SERVER_PATROL_NAVIGATION_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "kernel/public/kernel_types.h"

class dtNavMesh;
class dtNavMeshQuery;

namespace network_example::game_server {

// How far a straight walk gets before the navmesh ends.
struct PatrolLineReach {
    // Of the way from `from` to `to`, in [0, 1]; 1 is all the way.
    float fraction = 1.0f;
    // The walkable surface's height where the walk stops.
    float surface_y = 0.0f;
};

struct PatrolRouteRequest {
    KernelVec3 start{0.0f, 0.0f, 0.0f};
    KernelVec3 end{0.0f, 0.0f, 0.0f};
    // How far off the navmesh a requested point may be and still be pulled onto
    // it. Roughly an agent radius: close enough to stand, rather than close
    // enough to be somewhere else.
    float snap_half_extent_meters = 1.0f;
    // Reject a route that walks much further than the straight line between its
    // ends. //game_server:patrol_nav_bench measured a worst case of 18.10 on a
    // built level -- two points 20 m apart needing a 270 m walk -- which is a
    // squad that would spend its whole life going round one wall. Zero accepts
    // any route that connects at all.
    float max_detour_ratio = 0.0f;
};

// The navmesh, at run time.
//
// The asset has been shipping all along: mesh_asset_bakes emits a .navmesh
// beside every .joltmesh and the catalog bundle already carries it to clients.
// What was missing was anything that kept the loaded result -- mesh_bake.cc
// builds exactly this pair to validate a bake and then throws it away.
//
// It lives in game_server, not the kernel, and takes nothing from the kernel to
// work. Navigation is what the AI decides with; the kernel's movement is driven
// by the character controller and does not know a navmesh exists.
class PatrolNavigation {
public:
    PatrolNavigation();
    ~PatrolNavigation();
    PatrolNavigation(PatrolNavigation&&) noexcept;
    PatrolNavigation& operator=(PatrolNavigation&&) noexcept;
    PatrolNavigation(const PatrolNavigation&) = delete;
    PatrolNavigation& operator=(const PatrolNavigation&) = delete;

    // `artifact` is the whole baked file, header included.
    bool load(const std::vector<std::uint8_t>& artifact, std::string* error);
    // Takes ownership of a navmesh built at runtime (the terrain generator's
    // multi-tile bake, game_server/src/terrain/terrain_navmesh.h) instead of
    // loading a baked file. On failure the mesh is still freed.
    bool adopt(dtNavMesh* mesh, std::string* error);
    bool valid() const;

    // Pulls a point onto walkable ground. False when there is none within
    // `half_extent_meters`, which on a real level is most of what an authored
    // rectangle covers -- the bench measured 89.7% of a walled terrain already
    // walkable and 94.9% once snapped.
    bool snap(
        const KernelVec3& position,
        float half_extent_meters,
        KernelVec3* out_position) const;

    // The corners of a walkable route, start excluded, so the result is the
    // waypoint list a squad walks. False when either end is off the navmesh,
    // when they are not connected, or when the route detours further than the
    // request allows.
    bool find_route(
        const PatrolRouteRequest& request,
        std::vector<KernelVec3>* waypoints) const;

    // Whether walking straight from `from` to `to` stays on walkable ground:
    // false at a wall, a cliff edge or anything else the navmesh ends at.
    // `from` is matched to the navmesh within `half_extent_meters`
    // horizontally and a few metres up or down, so a point on a plateau is not
    // read as the ground below it. Unknown -- no navmesh, or `from` off it --
    // is reported as nullopt, for the caller to decide.
    std::optional<bool> walkable_line(
        const KernelVec3& from,
        const KernelVec3& to,
        float half_extent_meters) const;

    // walkable_line's question, answered with how far: what a squad slot that
    // hangs past a road edge is pulled back to (fit_squad_slots). Same match
    // and same nullopt.
    std::optional<PatrolLineReach> walkable_reach(
        const KernelVec3& from,
        const KernelVec3& to,
        float half_extent_meters) const;

    // The horizontal extent of every tile, which is what a map that authored
    // no playable bounds is taken to be. False without a mesh.
    bool horizontal_bounds(
        float* min_x, float* min_z, float* max_x, float* max_z) const;

    // Where the navmesh's origin sits in the world: zero for the camp, the
    // slot's offset for a level (docs/SCENE_TABLE_PLAN.md S3). Every query
    // above takes and returns world space.
    void set_origin(const KernelVec3& origin) { origin_ = origin; }
    const KernelVec3& origin() const { return origin_; }

    // Asked when this mesh has no answer: snap and find_route returning false,
    // walkable_line returning nullopt. A wide body's mesh (baked 3 m in from
    // every wall) falls back to the shared one, so an agent standing closer
    // to a wall than that, or a goal off the wide mesh, still gets the route
    // it got before there was a second mesh. Not owned; may be null.
    void set_fallback(const PatrolNavigation* fallback) { fallback_ = fallback; }

private:
    bool snap_local(
        const KernelVec3& position,
        float half_extent_meters,
        KernelVec3* out_position) const;
    bool find_route_local(
        const PatrolRouteRequest& request,
        std::vector<KernelVec3>* waypoints) const;
    std::optional<bool> walkable_line_local(
        const KernelVec3& from,
        const KernelVec3& to,
        float half_extent_meters) const;
    std::optional<PatrolLineReach> walkable_reach_local(
        const KernelVec3& from,
        const KernelVec3& to,
        float half_extent_meters) const;
    bool horizontal_bounds_local(
        float* min_x, float* min_z, float* max_x, float* max_z) const;

    dtNavMesh* mesh_ = nullptr;
    dtNavMeshQuery* query_ = nullptr;
    KernelVec3 origin_{0.0f, 0.0f, 0.0f};
    const PatrolNavigation* fallback_ = nullptr;
};

}  // namespace network_example::game_server

#endif  // GAME_SERVER_PATROL_NAVIGATION_H_
