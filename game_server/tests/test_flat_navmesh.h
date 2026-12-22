// A navmesh of one flat rectangle, built by hand rather than baked: enough for
// a test that only needs "walkable here, not there" with a known edge.

#ifndef GAME_SERVER_TESTS_TEST_FLAT_NAVMESH_H_
#define GAME_SERVER_TESTS_TEST_FLAT_NAVMESH_H_

#include <DetourAlloc.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>

#include <array>
#include <cmath>
#include <string>

#include "game_server/src/patrol_navigation.h"

namespace test_flat_navmesh {

// The rectangle x in [min_x, max_x], z in [min_z, max_z] at height y.
inline bool build(
    network_example::game_server::PatrolNavigation* navigation,
    float min_x, float max_x, float min_z, float max_z, float y,
    std::string* error) {
    constexpr float kCell = 0.1f;
    constexpr int kVertsPerPoly = 6;
    const auto qx = [&](float x) { return static_cast<unsigned short>(std::lround((x - min_x) / kCell)); };
    const auto qz = [&](float z) { return static_cast<unsigned short>(std::lround((z - min_z) / kCell)); };
    const unsigned short qy = 0;
    // Clockwise seen from above (+y), as Recast emits them.
    std::array<unsigned short, 12> verts{
        qx(min_x), qy, qz(min_z),
        qx(min_x), qy, qz(max_z),
        qx(max_x), qy, qz(max_z),
        qx(max_x), qy, qz(min_z),
    };
    std::array<unsigned short, kVertsPerPoly * 2> polys{};
    polys.fill(0xffff);
    for (unsigned short i = 0; i < 4; ++i) polys[i] = i;
    unsigned short flags = 1;
    unsigned char area = 0;
    dtNavMeshCreateParams params{};
    params.verts = verts.data();
    params.vertCount = 4;
    params.polys = polys.data();
    params.polyFlags = &flags;
    params.polyAreas = &area;
    params.polyCount = 1;
    params.nvp = kVertsPerPoly;
    params.walkableHeight = 2.0f;
    params.walkableRadius = 0.4f;
    params.walkableClimb = 0.5f;
    params.bmin[0] = min_x;
    params.bmin[1] = y - 1.0f;
    params.bmin[2] = min_z;
    params.bmax[0] = max_x;
    params.bmax[1] = y + 1.0f;
    params.bmax[2] = max_z;
    params.cs = kCell;
    params.ch = kCell;
    params.buildBvTree = true;
    // The polygon's own height: quantized y 0 sits at bmin.y, so lift bmin.
    params.bmin[1] = y;
    unsigned char* data = nullptr;
    int size = 0;
    if (!dtCreateNavMeshData(&params, &data, &size)) {
        *error = "dtCreateNavMeshData failed";
        return false;
    }
    dtNavMesh* mesh = dtAllocNavMesh();
    if (mesh == nullptr ||
        dtStatusFailed(mesh->init(data, size, DT_TILE_FREE_DATA))) {
        dtFree(data);
        dtFreeNavMesh(mesh);
        *error = "dtNavMesh::init failed";
        return false;
    }
    return navigation->adopt(mesh, error);
}

}  // namespace test_flat_navmesh

#endif  // GAME_SERVER_TESTS_TEST_FLAT_NAVMESH_H_
