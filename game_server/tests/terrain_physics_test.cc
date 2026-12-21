// The composed heightfield as a kernel static scene (implementation plan
// P1.7 / P1.8): the artifact loads through PhysicsWorld::load_static_scene, its
// surface matches the int16 heights (including on tile seams), a character
// capsule walks across tile seams without catching, and how big the artifact
// gets (T5: the 16 MB KERNEL_STATIC_COLLISION_SCENE_MAX_BYTES). Static extras
// beside the heightfield (giantwood canopy plan K1): a mesh a capsule walks up
// onto and along, a cylinder that stops it, the extras hash, and an artifact
// without extras unchanged.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "game_server/src/terrain/terrain_physics.h"
#include "game_server/tests/terrain_test_data.h"
#include "physics/public/physics_world.h"

namespace {

namespace terrain = network_example::game_server::terrain;
namespace physics = network_example::physics;

physics::CollisionObjectIdentity terrain_identity() {
    physics::CollisionObjectIdentity id;
    id.collider_id = 1;
    id.scene_id = 1;
    id.kind = physics::CollisionObjectKind::kTerrain;
    id.layer = physics::CollisionLayer::kTerrain;
    return id;
}

std::vector<std::uint8_t> artifact_for(const terrain::HeightGrid& g, const terrain::TerrainArtifactOptions& o,
    terrain::TerrainArtifactStats* stats = nullptr) {
    std::vector<std::uint8_t> a;
    std::string error;
    if (!terrain::build_static_scene_artifact(g, o, &a, stats, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        require(false);
    }
    return a;
}

bool height_at(const physics::PhysicsWorld& w, float x, float z, float* y) {
    physics::RayCastRequest r;
    r.origin = glm::vec3(x, 500.0f, z);
    r.direction = glm::vec3(0.0f, -1.0f, 0.0f);
    r.max_distance = 1000.0f;
    physics::CollisionHit hit;
    if (!w.ray_cast_closest(r, &hit)) return false;
    *y = hit.position.y;
    return true;
}

// Every stride-th sample, plus every sample on a tile seam: the surface must be
// there, and at the sample height.
float surface_error(const terrain::HeightGrid& g, const terrain::TerrainArtifactOptions& o, int stride, int* seam_samples) {
    physics::PhysicsWorld world;
    require(world.valid());
    std::string error;
    require(world.load_static_scene(artifact_for(g, o), terrain_identity(), &error));
    world.optimize_broad_phase();
    const float ox = terrain::terrain_world_origin_x(g), oz = terrain::terrain_world_origin_z(g);
    float worst = 0;
    *seam_samples = 0;
    for (int j = 0; j < g.samples_z; ++j) {
        for (int i = 0; i < g.samples_x; ++i) {
            const bool seam = (i % o.tile_cells == 0) || (j % o.tile_cells == 0);
            if (!seam && (i % stride != 0 || j % stride != 0)) continue;
            // Nudge in from the outer map edge so the ray hits inside the field.
            // A ray straight through a vertex can graze past every triangle that
            // shares it; aim a few mm off the sample (and in from the map edge).
            const float x = ox + 0.3f * std::clamp(static_cast<float>(i) + 0.011f, 0.011f, g.samples_x - 1.011f);
            const float z = oz + 0.3f * std::clamp(static_cast<float>(j) + 0.007f, 0.007f, g.samples_z - 1.007f);
            float y = 0;
            if (!height_at(world, x, z, &y)) {
                std::fprintf(stderr, "no surface at sample (%d, %d) world (%.3f, %.3f) seam=%d\n", i, j, x, z, seam ? 1 : 0);
                require(false);
            }
            // 3 mm off the sample: allow the steepest neighbouring rise over that.
            const int i1 = std::min(i + 1, g.samples_x - 1), j1 = std::min(j + 1, g.samples_z - 1);
            const float slope = std::max({std::abs(g.at(i1, j) - g.at(i, j)), std::abs(g.at(i, j1) - g.at(i, j)),
                std::abs(g.at(i1, j1) - g.at(i, j))}) / 100.0f / 0.3f;
            const float want = g.at(i, j) / 100.0f;
            worst = std::max(worst, std::fabs(y - want) - slope * 0.0045f);
            if (seam) ++*seam_samples;
        }
    }
    return worst;
}

terrain::HeightGrid synthetic(int cells, float (*h)(float x, float z)) {
    terrain::HeightGrid g;
    g.samples_x = g.samples_z = cells + 1;
    for (int j = 0; j <= cells; ++j)
        for (int i = 0; i <= cells; ++i)
            g.cm.push_back(static_cast<std::int16_t>(std::lround(h(i * 0.3f, j * 0.3f) * 100.0f)));
    return g;
}

struct Walk {
    float travelled = 0;
    float expected = 0;
    int grounded_ticks = 0;
    int ticks = 0;
    float slowest_tick = 1e9f;   // horizontal metres in one tick
};

// A player-sized capsule pushed at 5 m/s from `from` toward `to`, 30 Hz,
// starting on the topmost surface under `from`.
Walk walk(const std::vector<std::uint8_t>& artifact, glm::vec2 from, glm::vec2 to, int ticks, glm::vec3* end = nullptr) {
    physics::PhysicsWorld world;
    require(world.valid());
    std::string error;
    require(world.load_static_scene(artifact, terrain_identity(), &error));
    world.optimize_broad_phase();
    physics::CharacterDescriptor c;
    c.character_id = 77;
    c.shape.type = physics::CollisionShapeType::kCapsule;
    c.shape.radius = 0.4f;
    c.shape.capsule_half_height = 0.5f;
    c.shape.local_center = glm::vec3(0.0f, 0.9f, 0.0f);
    require(world.upsert_character(c, &error));
    float y = 0;
    require(height_at(world, from.x, from.y, &y));
    glm::vec3 pos(from.x, y + 0.05f, from.y);
    glm::vec3 vel(0.0f);
    const glm::vec2 dir = glm::normalize(to - from);
    const float dt = 1.0f / 30.0f;
    Walk w;
    for (int t = 0; t < ticks; ++t) {
        physics::CharacterMoveRequest m;
        m.character_id = 77;
        m.current_position = pos;
        // CharacterVirtual moves by the velocity it is given; gravity is the
        // caller's to integrate (as the kernel's movement does).
        m.linear_velocity = glm::vec3(dir.x * 5.0f, vel.y - 9.81f * dt, dir.y * 5.0f);
        m.delta_seconds = dt;
        physics::CharacterMoveResult r;
        require(world.move_character(m, &r, &error));
        const float step = glm::length(glm::vec2(r.position.x - pos.x, r.position.z - pos.z));
        if (t > 5) w.slowest_tick = std::min(w.slowest_tick, step);
        if (t > 5 && step < 0.8f * 5.0f / 30.0f && std::getenv("TERRAIN_WALK_TRACE") != nullptr)
            std::printf("  slow tick %d: (%.2f, %.2f, %.2f) moved %.3f state %d vel (%.2f, %.2f, %.2f)\n", t, r.position.x, r.position.y, r.position.z, step,
                static_cast<int>(r.ground_state), r.linear_velocity.x, r.linear_velocity.y, r.linear_velocity.z);
        w.travelled += step;
        if (r.ground_state == physics::CharacterGroundState::kGrounded) ++w.grounded_ticks;
        pos = r.position;
        vel = r.linear_velocity;
        // Standing on ground cancels the fall (the kernel's movement does the same).
        if (r.ground_state == physics::CharacterGroundState::kGrounded) vel.y = 0.0f;
        ++w.ticks;
    }
    w.expected = 5.0f * dt * static_cast<float>(ticks);
    if (end != nullptr) *end = pos;
    return w;
}

Walk walk(const terrain::HeightGrid& g, glm::vec2 from, glm::vec2 to, int ticks) {
    return walk(artifact_for(g, terrain::TerrainArtifactOptions{}), from, to, ticks);
}

float flat(float, float);

// A quad as two triangles, a b c d counter-clockwise seen from above (normal up).
void quad(terrain::StaticMesh* m, glm::ivec3 a, glm::ivec3 b, glm::ivec3 c, glm::ivec3 d) {
    const auto base = static_cast<std::uint32_t>(m->vertices_mm.size() / 3);
    for (const glm::ivec3& v : {a, b, c, d}) {
        m->vertices_mm.push_back(v.x);
        m->vertices_mm.push_back(v.y);
        m->vertices_mm.push_back(v.z);
    }
    for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) m->indices.push_back(base + i);
}

// On the flat 20 m field (96 m map): a 20% ramp from the ground at x = -40 m up
// to a deck at 24 m, the deck on to x = 20 m, 8 m wide (z -4..4); a trunk
// cylinder (r 5 m) standing on the ground off the road at (0, 20).
terrain::StaticExtras canopy_sample() {
    terrain::StaticExtras e;
    // Seen from above (+y), x right and z down the screen is clockwise for
    // (-x,-z) (+x,-z) (+x,+z): the up-facing order is (-x,+z) (+x,+z) (+x,-z) (-x,-z).
    quad(&e.mesh, {-40000, 20000, 4000}, {-20000, 24000, 4000}, {-20000, 24000, -4000}, {-40000, 20000, -4000});
    quad(&e.mesh, {-20000, 24000, 4000}, {20000, 24000, 4000}, {20000, 24000, -4000}, {-20000, 24000, -4000});
    e.cylinders.push_back(terrain::StaticCylinder{0, 20000, 15000, 60000, 5000});
    return e;
}

// The first triangle's normal, from the mesh as given: up for a walkable face.
float first_normal_y(const terrain::StaticMesh& m) {
    auto v = [&](std::uint32_t i) {
        return glm::vec3(m.vertices_mm[3 * i], m.vertices_mm[3 * i + 1], m.vertices_mm[3 * i + 2]);
    };
    return glm::normalize(glm::cross(v(m.indices[1]) - v(m.indices[0]), v(m.indices[2]) - v(m.indices[0]))).y;
}

void check_extras() {
    const terrain::HeightGrid g = synthetic(320, flat);
    const terrain::StaticExtras e = canopy_sample();
    require(first_normal_y(e.mesh) > 0.9f);
    std::string error;
    require(terrain::check_static_extras(e, &error));

    // Null and empty extras: the heightfield-only artifact, byte for byte.
    const std::vector<std::uint8_t> plain = artifact_for(g, terrain::TerrainArtifactOptions{});
    terrain::StaticExtras none;
    terrain::TerrainArtifactOptions with_none;
    with_none.extras = &none;
    require(artifact_for(g, with_none) == plain);

    terrain::TerrainArtifactOptions o;
    o.extras = &e;
    const std::vector<std::uint8_t> a = artifact_for(g, o);
    require(a != plain);
    // Same extras, same hash and bytes; one vertex 1 mm off, another hash.
    const terrain::StaticExtras again = canopy_sample();
    require(terrain::static_extras_hash(again) == terrain::static_extras_hash(e));
    require(artifact_for(g, o) == a);
    terrain::StaticExtras moved = canopy_sample();
    moved.mesh.vertices_mm[1] += 1;
    require(terrain::static_extras_hash(moved) != terrain::static_extras_hash(e));
    terrain::StaticExtras fat = canopy_sample();
    fat.cylinders[0].radius_mm += 1;
    require(terrain::static_extras_hash(fat) != terrain::static_extras_hash(e));

    // nav_fill is for the navmesh bake: neither the hash nor the collision knows it.
    terrain::StaticExtras filled = canopy_sample();
    quad(&filled.nav_fill, {-20000, 23000, 4000}, {20000, 23000, 4000}, {20000, 23000, -4000}, {-20000, 23000, -4000});
    require(terrain::static_extras_hash(filled) == terrain::static_extras_hash(e));
    terrain::TerrainArtifactOptions of;
    of.extras = &filled;
    require(artifact_for(g, of) == a);
    filled.nav_fill.indices.back() = 99;
    require(!terrain::check_static_extras(filled, &error));

    // Malformed extras are refused, not built.
    terrain::StaticExtras bad = canopy_sample();
    bad.mesh.indices.back() = 99;
    require(!terrain::check_static_extras(bad, &error));
    std::vector<std::uint8_t> out;
    terrain::TerrainArtifactOptions ob;
    ob.extras = &bad;
    require(!terrain::build_static_scene_artifact(g, ob, &out, nullptr, &error));

    // The surface: deck at 24 m, ramp halfway at 22 m, ground beside the road.
    {
        physics::PhysicsWorld world;
        require(world.valid());
        require(world.load_static_scene(a, terrain_identity(), &error));
        world.optimize_broad_phase();
        float y = 0;
        require(height_at(world, 0.37f, 0.11f, &y) && std::fabs(y - 24.0f) < 0.01f);
        require(height_at(world, -30.0f, 0.11f, &y) && std::fabs(y - 22.0f) < 0.01f);
        require(height_at(world, 0.37f, 10.0f, &y) && std::fabs(y - 20.0f) < 0.01f);
        require(height_at(world, 0.37f, 20.0f, &y) && std::fabs(y - 60.0f) < 0.01f);   // trunk top
    }

    // Up the ramp from the ground and along the deck.
    glm::vec3 end;
    const Walk up = walk(a, {-45.0f, 0.0f}, {15.0f, 0.0f}, 300, &end);
    std::printf("walk %-8s travelled %.2f of %.2f m, grounded %d/%d ticks, slowest tick %.3f m, ends at (%.2f, %.2f, %.2f)\n",
        "canopy", up.travelled, up.expected, up.grounded_ticks, up.ticks, up.slowest_tick, end.x, end.y, end.z);
    require(up.travelled >= 0.95f * up.expected);
    require(up.grounded_ticks >= up.ticks - 10);
    require(end.x > 0.0f && end.x < 20.0f && std::fabs(end.y - 24.0f) < 0.1f);

    // Into the trunk: stopped at its side (r 5 m + capsule r 0.4 m), on the ground.
    const Walk into = walk(a, {-20.0f, 20.0f}, {20.0f, 20.0f}, 240, &end);
    std::printf("walk %-8s travelled %.2f m, ends at (%.2f, %.2f, %.2f)\n", "trunk", into.travelled, end.x, end.y, end.z);
    require(end.x < -5.0f && end.x > -5.6f && std::fabs(end.y - 20.0f) < 0.1f);
    // Beside it, unstopped.
    const Walk past = walk(a, {-20.0f, 28.0f}, {20.0f, 28.0f}, 240, &end);
    require(past.travelled >= 0.95f * past.expected);
}

float flat(float, float) { return 20.0f; }
float ramp(float x, float) { return 10.0f + x * std::tan(10.0f * static_cast<float>(terrain_test::kPi) / 180.0f); }
float rolling(float x, float z) { return 20.0f + 1.5f * std::sin(x / 7.0f) * std::cos(z / 9.0f); }

void check_walk(const char* name, const terrain::HeightGrid& g, glm::vec2 a, glm::vec2 b) {
    const Walk w = walk(g, a, b, 360);
    std::printf("walk %-8s travelled %.2f of %.2f m, grounded %d/%d ticks, slowest tick %.3f m (of %.3f)\n",
        name, w.travelled, w.expected, w.grounded_ticks, w.ticks, w.slowest_tick, 5.0f / 30.0f);
    require(w.travelled >= 0.95f * w.expected);
    require(w.slowest_tick >= 0.8f * 5.0f / 30.0f);
    require(w.grounded_ticks >= w.ticks - 10);
}

}  // namespace

int main() {
    const terrain::TerrainLibrary lib = terrain_test::load_library();
    const terrain::TerrainRecipe recipe = terrain_test::parity_recipe(lib);
    terrain::HeightGrid map;
    std::string error;
    require(terrain::compose(recipe, lib, &map, &error));

    // Surface vs the int16 heights, for a few Jolt block sizes / precisions.
    struct Variant { std::uint32_t block, bits; float bound; };
    for (const Variant v : {Variant{4, 8, 0.05f}, Variant{8, 8, 0.05f}, Variant{8, 12, 0.01f}, Variant{4, 16, 0.01f}}) {
        terrain::TerrainArtifactOptions o;
        o.block_size = v.block;
        o.bits_per_sample = v.bits;
        terrain::TerrainArtifactStats st;
        const std::size_t bytes = artifact_for(map, o, &st).size();
        int seams = 0;
        const float err = surface_error(map, o, 3, &seams);
        std::printf("216 m, block %u, %2u bits/sample: %u tiles, artifact %zu bytes (%.2f B/sample), worst |surface - height| %.3f m (%d seam samples + every 3rd)\n",
            v.block, v.bits, st.tiles, bytes, static_cast<double>(bytes) / map.cm.size(), err, seams);
        require(err <= v.bound);
    }

    // T5: size on a larger map (the 216 m map repeated), extrapolated to 1440 m.
    terrain::HeightGrid big;
    big.samples_x = big.samples_z = 3361;    // 1008 m
    big.cm.resize(static_cast<std::size_t>(3361) * 3361);
    for (int j = 0; j < 3361; ++j)
        for (int i = 0; i < 3361; ++i)
            big.cm[static_cast<std::size_t>(j) * 3361 + i] = map.at(i % 720, j % 720);
    for (std::uint32_t block : {2u, 4u, 8u}) {
        terrain::TerrainArtifactOptions o;
        o.block_size = block;
        const std::uint32_t bits = o.bits_per_sample;
        const std::size_t bytes = artifact_for(big, o).size();
        const double per = static_cast<double>(bytes) / big.cm.size();
        std::printf("1008 m, block %u, %2u bits/sample: artifact %.1f MB (%.2f B/sample) -> 1440 m about %.1f MB (limit 16 MB)\n",
            block, bits, bytes / 1048576.0, per, per * 4801.0 * 4801.0 / 1048576.0);
    }

    // Walking across tile seams (48 m tiles; on a 96 m map the seam is at world 0).
    check_walk("flat", synthetic(320, flat), {-20.0f, 3.0f}, {20.0f, 3.0f});
    check_walk("corner", synthetic(320, flat), {-14.0f, -14.0f}, {14.0f, 14.0f});
    check_walk("ramp", synthetic(320, ramp), {-20.0f, 1.0f}, {20.0f, 1.0f});
    check_walk("rolling", synthetic(320, rolling), {-20.0f, -12.0f}, {20.0f, 12.0f});
    check_extras();
    std::printf("terrain_physics_test passed\n");
    return 0;
}
