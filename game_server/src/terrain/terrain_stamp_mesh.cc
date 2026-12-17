#include "game_server/src/terrain/terrain_stamp_mesh.h"

namespace network_example::game_server::terrain {

void place_stamp_point(const TerrainPlacement& p, std::int64_t edge_mm, std::int64_t x_mm, std::int64_t z_mm,
    std::int64_t* u_mm, std::int64_t* v_mm) {
    // turn_source turns first, then mirrors the source's x: undo the mirror,
    // then the turn.
    const std::int64_t mx = p.mirror ? edge_mm - x_mm : x_mm;
    switch (p.turns & 3u) {
    case 1: *u_mm = edge_mm - z_mm; *v_mm = mx; break;
    case 2: *u_mm = edge_mm - mx; *v_mm = edge_mm - z_mm; break;
    case 3: *u_mm = z_mm; *v_mm = edge_mm - mx; break;
    default: *u_mm = mx; *v_mm = z_mm; break;
    }
}

std::uint32_t append_stamp_meshes(const TerrainRecipe& r, const TerrainLibrary& lib, StaticExtras* out) {
    const std::int64_t half_x = static_cast<std::int64_t>(r.cells_x) * kCellMm / 2;
    const std::int64_t half_z = static_cast<std::int64_t>(r.cells_z) * kCellMm / 2;
    std::uint32_t added = 0;
    for (const TerrainPlacement& p : r.placements) {
        const StampAsset& s = lib.stamps[p.stamp];
        if (s.mesh.empty()) continue;
        ++added;
        const std::int64_t edge = static_cast<std::int64_t>(s.cells_x) * kCellMm;
        const std::int64_t x0 = static_cast<std::int64_t>(p.x_cells) * kCellMm - half_x;
        const std::int64_t z0 = static_cast<std::int64_t>(p.z_cells) * kCellMm - half_z;
        const std::int64_t base = static_cast<std::int64_t>(p.base_cm) * 10;
        std::vector<std::int32_t>& v = out->mesh.vertices_mm;
        const std::uint32_t first = static_cast<std::uint32_t>(v.size() / 3);
        for (std::size_t k = 0; k + 2 < s.mesh.vertices_mm.size(); k += 3) {
            std::int64_t u = 0, w = 0;
            place_stamp_point(p, edge, s.mesh.vertices_mm[k], s.mesh.vertices_mm[k + 2], &u, &w);
            v.push_back(static_cast<std::int32_t>(x0 + u));
            v.push_back(static_cast<std::int32_t>(base + s.mesh.vertices_mm[k + 1]));
            v.push_back(static_cast<std::int32_t>(z0 + w));
        }
        std::vector<std::uint32_t>& t = out->mesh.indices;
        for (std::size_t k = 0; k + 2 < s.mesh.indices.size(); k += 3) {
            const std::uint32_t a = first + s.mesh.indices[k], b = first + s.mesh.indices[k + 1], c = first + s.mesh.indices[k + 2];
            t.push_back(a);
            t.push_back(p.mirror ? c : b);
            t.push_back(p.mirror ? b : c);
        }
    }
    return added;
}

}  // namespace network_example::game_server::terrain
