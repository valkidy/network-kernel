#include "game_server/src/terrain/terrain_physics.h"

#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/StreamWrapper.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/TaperedCylinderShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <sstream>
#include <string>

namespace network_example::game_server::terrain {
namespace {

// physics_world.cc's artifact header (kJoltMagic, schema 1, 88 bytes).
constexpr std::array<std::uint8_t, 8> kJoltMagic = {'N', 'K', 'M', 'J', 'O', 'L', 'T', '1'};
constexpr std::uint32_t kArtifactSchemaVersion = 1;
constexpr std::uint32_t kArtifactHeaderSize = 88;

void put32(std::vector<std::uint8_t>* b, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) b->push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}
void put64(std::vector<std::uint8_t>* b, std::uint64_t v) {
    for (int k = 0; k < 8; ++k) b->push_back(static_cast<std::uint8_t>(v >> (8 * k)));
}
void putf(std::vector<std::uint8_t>* b, float v) { put32(b, std::bit_cast<std::uint32_t>(v)); }

std::uint64_t jolt_version_id() {
    using JPH::uint64;
    return JPH_VERSION_ID;
}

std::uint32_t native_endianness() {
    return std::endian::native == std::endian::little ? 1u : 2u;
}

// Jolt's Factory is process-global. Create one only when nobody has (the
// kernel's PhysicsWorld refuses to start while a Factory it does not own
// exists), and tear it down again afterwards -- mesh_bake's JoltRuntime.
class ScopedJoltRuntime final {
public:
    ScopedJoltRuntime() {
        JPH::RegisterDefaultAllocator();
        if (JPH::Factory::sInstance != nullptr) {
            return;
        }
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
        owned_ = true;
    }
    ~ScopedJoltRuntime() {
        if (!owned_) return;
        JPH::UnregisterTypes();
        delete JPH::Factory::sInstance;
        JPH::Factory::sInstance = nullptr;
    }
    ScopedJoltRuntime(const ScopedJoltRuntime&) = delete;
    ScopedJoltRuntime& operator=(const ScopedJoltRuntime&) = delete;

private:
    bool owned_ = false;
};

// Jolt's default convex radius, capped for thin cylinders.
constexpr float kCylinderConvexRadius = 0.05f;

}  // namespace

std::uint64_t static_extras_hash(const StaticExtras& extras) {
    Fnv64 h;
    h.bytes("NKSX", 4);
    h.u32(2);   // 2: cylinders carry a top radius
    h.u32(static_cast<std::uint32_t>(extras.mesh.vertices_mm.size()));
    for (const std::int32_t v : extras.mesh.vertices_mm) h.u32(static_cast<std::uint32_t>(v));
    h.u32(static_cast<std::uint32_t>(extras.mesh.indices.size()));
    for (const std::uint32_t i : extras.mesh.indices) h.u32(i);
    h.u32(static_cast<std::uint32_t>(extras.cylinders.size()));
    for (const StaticCylinder& c : extras.cylinders) {
        h.u32(static_cast<std::uint32_t>(c.x_mm));
        h.u32(static_cast<std::uint32_t>(c.z_mm));
        h.u32(static_cast<std::uint32_t>(c.bottom_mm));
        h.u32(static_cast<std::uint32_t>(c.top_mm));
        h.u32(static_cast<std::uint32_t>(c.radius_mm));
        h.u32(static_cast<std::uint32_t>(c.top_radius_mm));
    }
    return h.value();
}

bool check_static_extras(const StaticExtras& extras, std::string* error) {
    for (const StaticMesh* mesh : {&extras.mesh, &extras.nav_fill}) {
        const std::size_t vertices = mesh->vertices_mm.size() / 3;
        if (mesh->vertices_mm.size() % 3 != 0 || mesh->indices.size() % 3 != 0) {
            *error = "static mesh: vertex or index count is not a multiple of 3";
            return false;
        }
        for (const std::uint32_t i : mesh->indices) {
            if (i >= vertices) {
                *error = "static mesh: index " + std::to_string(i) + " past " + std::to_string(vertices) + " vertices";
                return false;
            }
        }
    }
    for (const StaticCylinder& c : extras.cylinders) {
        // Jolt wants the half height and the radius above the convex radius.
        if (c.radius_mm <= 100 || c.top_mm - c.bottom_mm <= 200 || (c.top_radius_mm != 0 && c.top_radius_mm <= 100)) {
            *error = "static cylinder: radii must exceed 0.1 m and height 0.2 m";
            return false;
        }
    }
    return true;
}

float terrain_world_origin_x(const HeightGrid& grid) {
    return -static_cast<float>(grid.samples_x - 1) * static_cast<float>(kCellMm) / 2000.0f;
}

float terrain_world_origin_z(const HeightGrid& grid) {
    return -static_cast<float>(grid.samples_z - 1) * static_cast<float>(kCellMm) / 2000.0f;
}

bool build_static_scene_artifact(const HeightGrid& grid, const TerrainArtifactOptions& options,
    std::vector<std::uint8_t>* artifact, TerrainArtifactStats* stats, std::string* error) {
    if (grid.samples_x < 2 || grid.samples_z < 2 ||
        grid.cm.size() != static_cast<std::size_t>(grid.samples_x) * static_cast<std::size_t>(grid.samples_z)) {
        *error = "terrain heightfield is empty or malformed";
        return false;
    }
    if (options.tile_cells < 2 || options.block_size < 2 || options.block_size > 8 ||
        options.bits_per_sample < 1 || options.bits_per_sample > 16 || options.sample_stride < 1 ||
        options.tile_cells % options.sample_stride != 0 || (grid.samples_x - 1) % options.sample_stride != 0 ||
        (grid.samples_z - 1) % options.sample_stride != 0) {
        *error = "terrain artifact options out of range";
        return false;
    }
    ScopedJoltRuntime runtime;
    const std::int32_t stride = options.sample_stride;
    const float cell = static_cast<float>(kCellMm) * static_cast<float>(stride) / 1000.0f;
    const float ox = terrain_world_origin_x(grid), oz = terrain_world_origin_z(grid);
    // In collision cells (stride grid cells each).
    const std::int32_t cx = (grid.samples_x - 1) / stride, cz = (grid.samples_z - 1) / stride;
    const std::int32_t tile = options.tile_cells / stride;
    JPH::StaticCompoundShapeSettings compound;
    float lo = 1e30f, hi = -1e30f;
    std::uint32_t tiles = 0;
    for (std::int32_t tz = 0; tz < cz; tz += tile) {
        for (std::int32_t tx = 0; tx < cx; tx += tile) {
            // A square tile; past the map edge its samples are no-collision.
            const std::int32_t n = tile + 1;
            JPH::Array<float> samples(static_cast<std::size_t>(n) * static_cast<std::size_t>(n), JPH::HeightFieldShapeConstants::cNoCollisionValue);
            for (std::int32_t j = 0; j < n && tz + j <= cz; ++j) {
                for (std::int32_t i = 0; i < n && tx + i <= cx; ++i) {
                    const float h = static_cast<float>(grid.at((tx + i) * stride, (tz + j) * stride)) / 100.0f;
                    samples[static_cast<std::size_t>(j) * static_cast<std::size_t>(n) + static_cast<std::size_t>(i)] = h;
                    lo = std::min(lo, h);
                    hi = std::max(hi, h);
                }
            }
            JPH::HeightFieldShapeSettings settings(samples.data(), JPH::Vec3::sZero(), JPH::Vec3(cell, 1.0f, cell), static_cast<JPH::uint32>(n));
            settings.mBlockSize = options.block_size;
            settings.mBitsPerSample = options.bits_per_sample;
            JPH::ShapeSettings::ShapeResult tile = settings.Create();
            if (tile.HasError()) {
                *error = "Jolt HeightFieldShape creation failed: " + std::string(tile.GetError().c_str());
                return false;
            }
            compound.AddShape(JPH::Vec3(ox + static_cast<float>(tx) * cell, 0.0f, oz + static_cast<float>(tz) * cell), JPH::Quat::sIdentity(), tile.Get());
            ++tiles;
        }
    }
    std::uint32_t extra_vertices = 0, extra_triangles = 0;
    std::uint64_t source_hash = height_grid_hash(grid);
    if (options.extras != nullptr && !options.extras->empty()) {
        const StaticExtras& extras = *options.extras;
        if (!check_static_extras(extras, error)) return false;
        if (!extras.mesh.indices.empty()) {
            JPH::VertexList vertices;
            vertices.reserve(extras.mesh.vertices_mm.size() / 3);
            for (std::size_t k = 0; k < extras.mesh.vertices_mm.size(); k += 3) {
                const float y = static_cast<float>(extras.mesh.vertices_mm[k + 1]) / 1000.0f;
                vertices.push_back(JPH::Float3(static_cast<float>(extras.mesh.vertices_mm[k]) / 1000.0f, y,
                    static_cast<float>(extras.mesh.vertices_mm[k + 2]) / 1000.0f));
                lo = std::min(lo, y);
                hi = std::max(hi, y);
            }
            JPH::IndexedTriangleList triangles;
            triangles.reserve(extras.mesh.indices.size() / 3);
            for (std::size_t k = 0; k < extras.mesh.indices.size(); k += 3) {
                triangles.push_back(JPH::IndexedTriangle(extras.mesh.indices[k], extras.mesh.indices[k + 1], extras.mesh.indices[k + 2]));
            }
            JPH::MeshShapeSettings mesh(std::move(vertices), std::move(triangles));
            JPH::ShapeSettings::ShapeResult m = mesh.Create();
            if (m.HasError()) {
                *error = "Jolt MeshShape creation failed: " + std::string(m.GetError().c_str());
                return false;
            }
            compound.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), m.Get());
            extra_vertices = static_cast<std::uint32_t>(extras.mesh.vertices_mm.size() / 3);
            extra_triangles = static_cast<std::uint32_t>(extras.mesh.indices.size() / 3);
        }
        for (const StaticCylinder& c : extras.cylinders) {
            const float half = static_cast<float>(c.top_mm - c.bottom_mm) / 2000.0f;
            const float radius = static_cast<float>(c.radius_mm) / 1000.0f;
            JPH::ShapeSettings::ShapeResult r;
            if (c.tapered()) {
                const float top_radius = static_cast<float>(c.top_radius_mm) / 1000.0f;
                JPH::TaperedCylinderShapeSettings frustum(
                    half, top_radius, radius, std::min({kCylinderConvexRadius, half, radius, top_radius}));
                r = frustum.Create();
            } else {
                JPH::CylinderShapeSettings cylinder(half, radius, std::min({kCylinderConvexRadius, half, radius}));
                r = cylinder.Create();
            }
            if (r.HasError()) {
                *error = "Jolt cylinder shape creation failed: " + std::string(r.GetError().c_str());
                return false;
            }
            const float mid = static_cast<float>(c.bottom_mm + c.top_mm) / 2000.0f;
            compound.AddShape(JPH::Vec3(static_cast<float>(c.x_mm) / 1000.0f, mid, static_cast<float>(c.z_mm) / 1000.0f),
                JPH::Quat::sIdentity(), r.Get());
            lo = std::min(lo, static_cast<float>(c.bottom_mm) / 1000.0f);
            hi = std::max(hi, static_cast<float>(c.top_mm) / 1000.0f);
        }
        // The heights and the extras: either changing changes the artifact's name.
        Fnv64 h;
        h.bytes("NKSS", 4);
        h.u32(static_cast<std::uint32_t>(source_hash));
        h.u32(static_cast<std::uint32_t>(source_hash >> 32));
        const std::uint64_t x = static_extras_hash(extras);
        h.u32(static_cast<std::uint32_t>(x));
        h.u32(static_cast<std::uint32_t>(x >> 32));
        source_hash = h.value();
    }
    JPH::ShapeSettings::ShapeResult shape = compound.Create();
    if (shape.HasError()) {
        *error = "Jolt StaticCompoundShape creation failed: " + std::string(shape.GetError().c_str());
        return false;
    }
    std::ostringstream output(std::ios::binary | std::ios::out);
    JPH::StreamOutWrapper stream(output);
    JPH::Shape::ShapeToIDMap shape_map;
    JPH::Shape::MaterialToIDMap material_map;
    shape.Get()->SaveWithChildren(stream, shape_map, material_map);
    if (stream.IsFailed()) {
        *error = "Jolt terrain shape serialization failed";
        return false;
    }
    const std::string payload = output.str();

    artifact->clear();
    artifact->reserve(kArtifactHeaderSize + payload.size());
    artifact->insert(artifact->end(), kJoltMagic.begin(), kJoltMagic.end());
    put32(artifact, kArtifactSchemaVersion);
    put32(artifact, kArtifactHeaderSize);
    put64(artifact, jolt_version_id());
    put32(artifact, native_endianness());
    // vertex_count: collision samples (+ extra mesh vertices); triangle_count likewise.
    put32(artifact, static_cast<std::uint32_t>((cx + 1) * (cz + 1)) + extra_vertices);
    put32(artifact, static_cast<std::uint32_t>(2u * static_cast<std::uint32_t>(cx) * static_cast<std::uint32_t>(cz)) + extra_triangles);
    put32(artifact, 0);
    put64(artifact, source_hash);                                        // heights, or heights + extras
    put64(artifact, (static_cast<std::uint64_t>(options.tile_cells) << 16) | (options.block_size << 8) | options.bits_per_sample);
    put64(artifact, payload.size());
    putf(artifact, ox); putf(artifact, lo); putf(artifact, oz);
    putf(artifact, -ox); putf(artifact, hi); putf(artifact, -oz);
    artifact->insert(artifact->end(), payload.begin(), payload.end());
    if (stats != nullptr) {
        stats->tiles = tiles;
        stats->payload_bytes = payload.size();
    }
    return true;
}

}  // namespace network_example::game_server::terrain
