// Stamp collision meshes (NKSM, docs BOSS_DEMO W7): the format, placement in
// the static scene's frame under every turn and mirror, and the navmesh
// walking onto a low pedestal while a tall pillar blocks it.

#include <DetourNavMesh.h>
#include <DetourNavMeshQuery.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "game_server/src/terrain/terrain_navmesh.h"
#include "game_server/src/terrain/terrain_physics.h"
#include "game_server/src/terrain/terrain_stamp_mesh.h"
#include "game_server/tests/terrain_test_data.h"

namespace {

namespace terrain = network_example::game_server::terrain;

using V3 = std::array<std::int64_t, 3>;

V3 normal(const std::vector<std::int32_t>& v, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    const V3 pa{v[3 * a], v[3 * a + 1], v[3 * a + 2]}, pb{v[3 * b], v[3 * b + 1], v[3 * b + 2]}, pc{v[3 * c], v[3 * c + 1], v[3 * c + 2]};
    const V3 e1{pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]}, e2{pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]};
    return {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
}

// A closed box, every face's front outward (stamp frame, mm).
void add_box(terrain::StampMesh* m, std::int32_t x0, std::int32_t x1, std::int32_t y0, std::int32_t y1, std::int32_t z0,
    std::int32_t z1) {
    const std::uint32_t base = static_cast<std::uint32_t>(m->vertices_mm.size() / 3);
    for (int k = 0; k < 8; ++k) {
        m->vertices_mm.push_back(k & 1 ? x1 : x0);
        m->vertices_mm.push_back(k & 2 ? y1 : y0);
        m->vertices_mm.push_back(k & 4 ? z1 : z0);
    }
    const int faces[6][4] = {{0, 1, 3, 2}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 3, 7, 5}};
    const std::int64_t cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, cz = (z0 + z1) / 2;
    for (const auto& f : faces) {
        for (const auto& t : {std::array<int, 3>{f[0], f[1], f[2]}, std::array<int, 3>{f[0], f[2], f[3]}}) {
            std::uint32_t a = base + t[0], b = base + t[1], c = base + t[2];
            const V3 n = normal(m->vertices_mm, a, b, c);
            const std::int64_t ox = m->vertices_mm[3 * a] - cx, oy = m->vertices_mm[3 * a + 1] - cy, oz = m->vertices_mm[3 * a + 2] - cz;
            if (n[0] * ox + n[1] * oy + n[2] * oz < 0) std::swap(b, c);
            m->indices.insert(m->indices.end(), {a, b, c});
        }
    }
}

void nksm_format() {
    terrain::StampMesh m;
    add_box(&m, 1000, 5000, -200, 400, 2000, 4000);
    std::string error;
    terrain::StampMesh back;
    const std::vector<std::uint8_t> bytes = terrain::write_nksm(m);
    require(bytes.size() == 24 + 12 * 8 + 12 * 12);
    require(terrain::parse_stamp_mesh(bytes, 20, 20, &back, &error));
    require(back.vertices_mm == m.vertices_mm && back.indices == m.indices);
    // A 6 m stamp holds it; outside a 3 m one (x 5000 > 3000) it is refused.
    require(!terrain::parse_stamp_mesh(bytes, 10, 10, &back, &error) && error.find("footprint") != std::string::npos);
    terrain::StampMesh bad = m;
    bad.indices[5] = 8;
    require(!terrain::parse_stamp_mesh(terrain::write_nksm(bad), 20, 20, &back, &error));
    bad = m;
    bad.indices[1] = bad.indices[0];
    require(!terrain::parse_stamp_mesh(terrain::write_nksm(bad), 20, 20, &back, &error));
    std::vector<std::uint8_t> b = bytes;
    b[4] = 2;
    require(!terrain::parse_stamp_mesh(b, 20, 20, &back, &error));
    b = bytes;
    b.push_back(0);
    require(!terrain::parse_stamp_mesh(b, 20, 20, &back, &error));
    require(!terrain::parse_stamp_mesh(terrain::write_nksm(terrain::StampMesh{}), 20, 20, &back, &error));
}

// place_stamp_point undoes turn_source: a stamp sample lands where
// write_stamps writes it.
void placement_inverts_the_turn_rule() {
    for (int o = 0; o < 8; ++o) {
        terrain::TerrainPlacement p;
        p.turns = static_cast<std::uint8_t>(o & 3);
        p.mirror = o >= 4;
        for (int lz = 0; lz <= 40; ++lz)
            for (int lx = 0; lx <= 40; ++lx) {
                std::int64_t u = 0, v = 0;
                terrain::place_stamp_point(p, 12000, lx * 300, lz * 300, &u, &v);
                require(u % 300 == 0 && v % 300 == 0);
                std::int32_t sx = 0, sz = 0;
                terrain::turn_source(static_cast<std::int32_t>(u / 300), static_cast<std::int32_t>(v / 300), 40, p.turns, p.mirror, &sx, &sz);
                require(sx == lx && sz == lz);
            }
    }
}

terrain::TerrainLibrary flat_library(const terrain::StampMesh& mesh) {
    terrain::TerrainLibrary lib;
    terrain::GroundMapAsset g;
    g.samples_x = g.samples_z = 41;
    g.gray.assign(41 * 41, 65535 * 10 / 19);    // flat at 24 m
    lib.ground_maps.push_back(g);
    terrain::StampAsset s;
    s.name = "pedestal";
    s.cells_x = s.cells_z = 40;
    s.cm.assign(41 * 41, 0);
    s.mesh = mesh;
    lib.stamps.push_back(s);
    return lib;
}

terrain::TerrainRecipe flat_recipe(std::uint8_t turns, bool mirror) {
    terrain::TerrainRecipe r;
    r.seed = 3;
    r.cells_x = r.cells_z = 160;                 // 48 m, centre at the origin
    r.detail.amplitude_mm = 0;
    terrain::TerrainPlacement p;
    p.x_cells = 60;                              // -6 m .. 6 m
    p.z_cells = 60;
    p.base_cm = 2400;
    p.ring_mm = 2000;
    p.turns = turns;
    p.mirror = mirror;
    r.placements.push_back(p);
    return r;
}

void meshes_land_in_the_world_frame() {
    terrain::StampMesh m;
    add_box(&m, 1000, 3000, 0, 500, 2000, 6000);   // lopsided
    const terrain::TerrainLibrary lib = flat_library(m);
    for (int o = 0; o < 8; ++o) {
        const terrain::TerrainRecipe r = flat_recipe(static_cast<std::uint8_t>(o & 3), o >= 4);
        terrain::StaticExtras e;
        require(terrain::append_stamp_meshes(r, lib, &e) == 1);
        std::string error;
        require(terrain::check_static_extras(e, &error));
        require(e.mesh.vertices_mm.size() == m.vertices_mm.size() && e.mesh.indices.size() == m.indices.size());
        for (std::size_t k = 0; k < m.vertices_mm.size(); k += 3) {
            std::int64_t u = 0, v = 0;
            terrain::place_stamp_point(r.placements[0], 12000, m.vertices_mm[k], m.vertices_mm[k + 2], &u, &v);
            require(e.mesh.vertices_mm[k] == -6000 + u && e.mesh.vertices_mm[k + 2] == -6000 + v);
            require(e.mesh.vertices_mm[k + 1] == 24000 + m.vertices_mm[k + 1]);
        }
        // Still closed and outward: the top faces up, the rest sideways or down.
        for (std::size_t t = 0; t < e.mesh.indices.size(); t += 3) {
            const V3 n0 = normal(m.vertices_mm, m.indices[t], m.indices[t + 1], m.indices[t + 2]);
            const V3 n1 = normal(e.mesh.vertices_mm, e.mesh.indices[t], e.mesh.indices[t + 1], e.mesh.indices[t + 2]);
            require((n0[1] > 0) == (n1[1] > 0) && (n0[1] < 0) == (n1[1] < 0));
        }
    }
    // Appends after what is there (the canopy), indices offset.
    terrain::StaticExtras e;
    e.mesh.vertices_mm = {0, 0, 0, 1, 0, 0, 0, 0, 1};
    e.mesh.indices = {0, 2, 1};
    require(terrain::append_stamp_meshes(flat_recipe(0, false), lib, &e) == 1);
    require(e.mesh.indices[3] >= 3 && e.mesh.vertices_mm.size() == 9 + m.vertices_mm.size());
    // A stamp without a mesh adds nothing.
    terrain::StaticExtras none;
    require(terrain::append_stamp_meshes(flat_recipe(0, false), flat_library(terrain::StampMesh{}), &none) == 0 && none.empty());
}

// A 0.3 m pedestal is walked onto from the ground; a 2 m pillar is not on the
// navmesh at all.
void navmesh_walks_onto_a_low_pedestal() {
    terrain::StampMesh m;
    add_box(&m, 1000, 5000, -200, 300, 1000, 5000);      // 4 x 4 m pedestal, 0.3 m up
    add_box(&m, 8000, 9000, -200, 2000, 8000, 9000);     // 1 x 1 m pillar, 2 m up
    const terrain::TerrainLibrary lib = flat_library(m);
    const terrain::TerrainRecipe r = flat_recipe(1, true);
    terrain::HeightGrid heights;
    std::string error;
    require(terrain::compose(r, lib, &heights, &error));
    terrain::StaticExtras e;
    require(terrain::append_stamp_meshes(r, lib, &e) == 1);
    terrain::NavBakeParams np;
    np.extras = &e;
    terrain::NavBakeStats st;
    dtNavMesh* nav = terrain::bake_terrain_navmesh(heights, np, &st, &error);
    require(nav != nullptr);
    dtNavMeshQuery q;
    require(dtStatusSucceed(q.init(nav, 4096)));
    dtQueryFilter filter;
    // Stamp-frame centres, world metres.
    auto world = [&](double sx, double sz, float* x, float* z) {
        std::int64_t u = 0, v = 0;
        terrain::place_stamp_point(r.placements[0], 12000, static_cast<std::int64_t>(sx * 1000), static_cast<std::int64_t>(sz * 1000), &u, &v);
        *x = static_cast<float>((u - 6000) / 1000.0);
        *z = static_cast<float>((v - 6000) / 1000.0);
    };
    auto nearest = [&](float x, float y, float z, float half, dtPolyRef* ref, float* at) {
        const float c[3] = {x, y, z};
        const float ext[3] = {half, 0.25f, half};
        *ref = 0;
        // Detour answers with any poly whose bounds overlap the box: insist
        // the nearest point is inside it.
        return dtStatusSucceed(q.findNearestPoly(c, ext, &filter, ref, at)) && *ref != 0 && std::abs(at[0] - x) <= half &&
            std::abs(at[2] - z) <= half;
    };
    float px = 0, pz = 0;
    world(3.0, 3.0, &px, &pz);
    dtPolyRef top = 0, ground = 0;
    float tp[3], gp[3];
    require(nearest(px, 24.3f, pz, 0.3f, &top, tp));
    require(nearest(-20.0f, 24.0f, -20.0f, 0.5f, &ground, gp));
    dtPolyRef beside = 0;
    float bp[3];
    world(3.0, 0.3, &px, &pz);   // stamp ground beside the pedestal
    require(nearest(px, 24.0f, pz, 0.3f, &beside, bp));
    std::printf("navmesh y: pedestal top %.2f, ground beside it %.2f, far ground %.2f\n", tp[1], bp[1], gp[1]);
    // Recast reads everything about a cell height (0.2 m) high: compare with
    // the far ground's 24 m.
    require(std::abs((tp[1] - gp[1]) - 0.3f) < 0.15f);
    std::vector<dtPolyRef> path(1024);
    int n = 0;
    require(dtStatusSucceed(q.findPath(ground, top, gp, tp, &filter, path.data(), &n, static_cast<int>(path.size()))));
    require(n > 0 && path[static_cast<std::size_t>(n - 1)] == top);
    float qx = 0, qz = 0;
    world(8.5, 8.5, &qx, &qz);
    dtPolyRef pillar = 0;
    float pp[3];
    require(!nearest(qx, 24.0f, qz, 0.3f, &pillar, pp));
    require(!nearest(qx, 26.0f, qz, 0.3f, &pillar, pp));
    // Without the mesh the ground is walkable right there.
    terrain::NavBakeParams bare;
    dtNavMesh* plain = terrain::bake_terrain_navmesh(heights, bare, &st, &error);
    require(plain != nullptr);
    dtNavMeshQuery q2;
    require(dtStatusSucceed(q2.init(plain, 4096)));
    const float c[3] = {qx, 24.0f, qz}, ext[3] = {0.3f, 0.25f, 0.3f};
    dtPolyRef ref = 0;
    float at[3];
    require(dtStatusSucceed(q2.findNearestPoly(c, ext, &filter, &ref, at)) && ref != 0 && std::abs(at[0] - qx) <= 0.3f &&
        std::abs(at[2] - qz) <= 0.3f);
    dtFreeNavMesh(plain);
    dtFreeNavMesh(nav);
}

}  // namespace

int main() {
    nksm_format();
    placement_inverts_the_turn_rule();
    meshes_land_in_the_world_frame();
    navmesh_walks_onto_a_low_pedestal();
    std::printf("terrain_stamp_mesh_test passed\n");
    return 0;
}
