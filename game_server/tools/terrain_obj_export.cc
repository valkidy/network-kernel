// Writes a terrain level's composed map as a Wavefront OBJ, for looking at it
// in Unity (or anything else) before the client draws terrain itself (P5).
//
//   terrain_obj_export <bundle.zip> <entry.yaml> <out.obj> [stride]
//
// The map is composed from the bundle's cooked recipe exactly as a client does
// (and refused the same way if it does not match). Vertices are in kernel world
// metres, map centre at the origin; stride takes every Nth 0.3 m sample
// (default 2 = 0.6 m). Triangles follow the collision's split (Jolt's
// HeightFieldShape diagonal), facing up. A map with a giantwood canopy also
// gets its collision mesh and trunk cylinders (objects Canopy, Trunks).
//
// In Unity: Unity's OBJ importer flips x, so put the instance under a parent
// with scale.x = -1 (the same rule as every collision OBJ in this project).

#include <cmath>
#include <cstdio>
#include <utility>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/terrain_catalog.h"

int main(int argc, char** argv) {
    namespace gs = network_example::game_server;
    if (argc < 4 || argc > 5) {
        std::fprintf(stderr, "usage: %s <bundle.zip> <entry.yaml> <out.obj> [stride]\n", argv[0]);
        return 2;
    }
    const int stride = argc == 5 ? std::atoi(argv[4]) : 2;
    if (stride < 1) {
        std::fprintf(stderr, "stride must be >= 1\n");
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<std::uint8_t> bundle((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        gs::GameServerGameplayConfig config = gs::load_gameplay_config_from_bundle_memory(
            bundle.data(), static_cast<std::uint32_t>(bundle.size()), argv[2]);
        if (!config.terrain.enabled) {
            std::fprintf(stderr, "%s has no terrain\n", argv[2]);
            return 1;
        }
        const std::vector<std::uint8_t> cooked =
            gs::read_cooked_terrain_recipe(bundle.data(), static_cast<std::uint32_t>(bundle.size()), config.terrain);
        gs::PreparedTerrain prepared;
        std::string error;
        if (!gs::prepare_catalog_terrain(&config, cooked, gs::TerrainRole::kClient, &prepared, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        const gs::terrain::HeightGrid& g = prepared.heights;
        const int nx = (g.samples_x - 1) / stride + 1, nz = (g.samples_z - 1) / stride + 1;
        const double ox = -(g.samples_x - 1) * 0.15, oz = -(g.samples_z - 1) * 0.15;
        std::FILE* f = std::fopen(argv[3], "wb");
        if (f == nullptr) {
            std::fprintf(stderr, "cannot write %s\n", argv[3]);
            return 1;
        }
        std::fprintf(f, "# %s seed %d heights %016llx, %d x %d samples every %.1f m, kernel world metres\n", argv[2],
            prepared.recipe.recipe.seed, static_cast<unsigned long long>(prepared.recipe.heights_hash), nx, nz, 0.3 * stride);
        for (int j = 0; j < nz; ++j)
            for (int i = 0; i < nx; ++i)
                std::fprintf(f, "v %.2f %.2f %.2f\n", ox + i * stride * 0.3, g.at(i * stride, j * stride) / 100.0, oz + j * stride * 0.3);
        auto v = [nx](int i, int j) { return j * nx + i + 1; };
        for (int j = 0; j + 1 < nz; ++j)
            for (int i = 0; i + 1 < nx; ++i) {
                std::fprintf(f, "f %d %d %d\n", v(i, j), v(i, j + 1), v(i + 1, j + 1));
                std::fprintf(f, "f %d %d %d\n", v(i, j), v(i + 1, j + 1), v(i + 1, j));
            }
        // The giantwood canopy (when the map has one): its collision mesh, and
        // each trunk cylinder as a 16-sided prism.
        const gs::terrain::StaticExtras& c = prepared.canopy;
        int base = nx * nz, extra_v = 0, extra_t = 0;
        if (!c.empty()) {
            std::fprintf(f, "o Canopy\n");
            for (std::size_t k = 0; k + 2 < c.mesh.vertices_mm.size(); k += 3)
                std::fprintf(f, "v %.3f %.3f %.3f\n", c.mesh.vertices_mm[k] / 1000.0, c.mesh.vertices_mm[k + 1] / 1000.0, c.mesh.vertices_mm[k + 2] / 1000.0);
            for (std::size_t k = 0; k + 2 < c.mesh.indices.size(); k += 3)
                std::fprintf(f, "f %d %d %d\n", base + 1 + static_cast<int>(c.mesh.indices[k]), base + 1 + static_cast<int>(c.mesh.indices[k + 1]),
                    base + 1 + static_cast<int>(c.mesh.indices[k + 2]));
            extra_v += static_cast<int>(c.mesh.vertices_mm.size() / 3);
            extra_t += static_cast<int>(c.mesh.indices.size() / 3);
            base += static_cast<int>(c.mesh.vertices_mm.size() / 3);
            std::fprintf(f, "o Trunks\n");
            for (const gs::terrain::StaticCylinder& t : c.cylinders) {
                const int top_radius = t.tapered() ? t.top_radius_mm : t.radius_mm;
                for (int s = 0; s < 16; ++s)
                    for (const auto& [y, r] : {std::pair{t.bottom_mm, t.radius_mm}, std::pair{t.top_mm, top_radius}})
                        std::fprintf(f, "v %.3f %.3f %.3f\n", (t.x_mm + r * std::cos(s * 0.39269908)) / 1000.0, y / 1000.0,
                            (t.z_mm + r * std::sin(s * 0.39269908)) / 1000.0);
                for (int s = 0; s < 16; ++s) {
                    const int a = base + 1 + 2 * s, b = base + 1 + 2 * ((s + 1) % 16);
                    std::fprintf(f, "f %d %d %d\nf %d %d %d\n", a, b, b + 1, a, b + 1, a + 1);
                }
                base += 32;
                extra_v += 32;
                extra_t += 32;
            }
        }
        std::fclose(f);
        std::printf("%s: %d vertices, %d triangles (heights %016llx; canopy %d vertices, %d triangles, %zu trunk cylinders)\n", argv[3],
            nx * nz + extra_v, 2 * (nx - 1) * (nz - 1) + extra_t, static_cast<unsigned long long>(prepared.recipe.heights_hash), extra_v, extra_t,
            c.cylinders.size());
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
