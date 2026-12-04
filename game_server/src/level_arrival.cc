#include "game_server/src/level_arrival.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "game_server/src/terrain/terrain_navmesh.h"

namespace network_example::game_server {
namespace {

constexpr float kDegrees = 3.14159265358979323846f / 180.0f;
constexpr float kSteep = 0.7f;   // the kernel's drop rule (find_clear_exit_spot)

KernelQuat multiply(const KernelQuat& a, const KernelQuat& b) {
    return KernelQuat{
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

KernelVec3 rotate(const KernelQuat& q, const KernelVec3& v) {
    // v + 2 w (u x v) + 2 u x (u x v)
    const float ux = q.x, uy = q.y, uz = q.z;
    const float cx = uy * v.z - uz * v.y, cy = uz * v.x - ux * v.z, cz = ux * v.y - uy * v.x;
    const float dx = uy * cz - uz * cy, dy = uz * cx - ux * cz, dz = ux * cy - uy * cx;
    return KernelVec3{v.x + 2.0f * (q.w * cx + dx), v.y + 2.0f * (q.w * cy + dy), v.z + 2.0f * (q.w * cz + dz)};
}

// Ground height (m) at scene (x, z), bilinear on the 0.3 m grid.
float ground_at(const terrain::HeightGrid& g, float x, float z) {
    const float fx = std::clamp((x + (g.samples_x - 1) * 0.15f) / 0.3f, 0.0f, static_cast<float>(g.samples_x - 1));
    const float fz = std::clamp((z + (g.samples_z - 1) * 0.15f) / 0.3f, 0.0f, static_cast<float>(g.samples_z - 1));
    const std::int32_t i = std::min(static_cast<std::int32_t>(fx), g.samples_x - 2);
    const std::int32_t j = std::min(static_cast<std::int32_t>(fz), g.samples_z - 2);
    const float tx = fx - i, tz = fz - j;
    const float a = g.at(i, j) + (g.at(i + 1, j) - g.at(i, j)) * tx;
    const float b = g.at(i, j + 1) + (g.at(i + 1, j + 1) - g.at(i, j + 1)) * tx;
    return (a + (b - a) * tz) / 100.0f;
}

// Highest minus lowest ground within `radius` of (x, z), on the 0.3 m samples.
float ground_range(const terrain::HeightGrid& g, float x, float z, float radius) {
    const float half_x = (g.samples_x - 1) * 0.15f, half_z = (g.samples_z - 1) * 0.15f;
    const std::int32_t i0 = std::max(0, static_cast<std::int32_t>(std::floor((x - radius + half_x) / 0.3f)));
    const std::int32_t i1 = std::min(g.samples_x - 1, static_cast<std::int32_t>(std::ceil((x + radius + half_x) / 0.3f)));
    const std::int32_t j0 = std::max(0, static_cast<std::int32_t>(std::floor((z - radius + half_z) / 0.3f)));
    const std::int32_t j1 = std::min(g.samples_z - 1, static_cast<std::int32_t>(std::ceil((z + radius + half_z) / 0.3f)));
    std::int32_t lo = 32767, hi = -32768;
    for (std::int32_t j = j0; j <= j1; ++j)
        for (std::int32_t i = i0; i <= i1; ++i) {
            const float dx = i * 0.3f - half_x - x, dz = j * 0.3f - half_z - z;
            if (dx * dx + dz * dz > radius * radius) continue;
            lo = std::min<std::int32_t>(lo, g.at(i, j));
            hi = std::max<std::int32_t>(hi, g.at(i, j));
        }
    return hi < lo ? 0.0f : (hi - lo) / 100.0f;
}

const char* kind_name(SceneArrivalKind k) {
    switch (k) {
        case SceneArrivalKind::kStamp: return "entrance stamp";
        case SceneArrivalKind::kGround: return "ground gate";
        case SceneArrivalKind::kFlatHatch: return "flat hatch";
        case SceneArrivalKind::kSkyHatch: return "sky hatch";
        default: return "default";
    }
}

}  // namespace

namespace {
// Down, keeping a level heading for the arrival: y = -1 / sqrt(1.25) < -0.7.
KernelVec3 dropping(const KernelVec3& heading) {
    const float n = std::sqrt(1.25f);
    return KernelVec3{heading.x * 0.5f / n, -1.0f / n, heading.z * 0.5f / n};
}
}  // namespace

KernelVec3 arrival_forward(const KernelQuat& rotation, bool* drop) {
    const KernelVec3 front = rotate(rotation, KernelVec3{0.0f, 0.0f, 1.0f});
    KernelVec3 heading = front;
    if (front.y > kSteep) heading = rotate(rotation, KernelVec3{0.0f, -1.0f, 0.0f});   // face up: its top leans back
    if (front.y < -kSteep) heading = rotate(rotation, KernelVec3{0.0f, 1.0f, 0.0f});   // face down: its top leans forward
    heading.y = 0.0f;
    float length = std::hypot(heading.x, heading.z);
    if (length < 1e-4f) {
        heading = KernelVec3{-1.0f, 0.0f, 0.0f};
        length = 1.0f;
    }
    heading = KernelVec3{heading.x / length, 0.0f, heading.z / length};
    *drop = front.y < -kSteep;
    return *drop ? dropping(heading) : heading;
}

bool choose_level_arrival(const terrain::HeightGrid& heights, const dtNavMesh* navmesh,
    const std::optional<StampEntrance>& stamp, const LevelArrivalParams& params, LevelArrival* out,
    std::string* error) {
    error->clear();
    *out = LevelArrival{};
    if (navmesh == nullptr) return false;
    char line[256];
    std::string why;
    terrain::ReachPoint at;
    if (stamp.has_value()) {
        if (terrain::nearest_main_reach(*navmesh, heights, stamp->position.x, stamp->position.z,
                params.stamp_reach_radius_meters, &at, error)) {
            bool drop = false;
            out->kind = SceneArrivalKind::kStamp;
            out->arrival.authored = true;
            out->arrival.position = stamp->position;
            out->arrival.has_rotation = true;
            out->arrival.rotation = stamp->rotation;
            out->arrival.forward = arrival_forward(stamp->rotation, &drop);
            out->arrival.grounded = stamp->grounded && !drop;
            if (out->arrival.grounded) out->arrival.position.y = ground_at(heights, stamp->position.x, stamp->position.z);
            out->spawn = KernelVec3{at.x, ground_at(heights, at.x, at.z) + 1.5f, at.z};
            std::snprintf(line, sizeof(line), "level arrival: %s at (%.1f, %.1f, %.1f)%s", kind_name(out->kind),
                out->arrival.position.x, out->arrival.position.y, out->arrival.position.z, drop ? ", hanging over a drop" : "");
            out->note = line;
            return true;
        }
        if (!error->empty()) return false;
        std::snprintf(line, sizeof(line), "; the entrance stamp at (%.1f, %.1f) is off the reachable ground", stamp->position.x,
            stamp->position.z);
        why = line;
    }
    const float half = std::max(heights.samples_x, heights.samples_z) * 0.15f;
    if (!terrain::nearest_main_reach(*navmesh, heights, 0.0f, 0.0f, half * 1.415f, &at, error)) {
        if (error->empty()) *error = "no reachable ground anywhere on the map for the level's arrival";
        return false;
    }
    const float ground = ground_at(heights, at.x, at.z);
    const float flat = ground_range(heights, at.x, at.z, params.flat_radius_meters);
    const float hatch = ground_range(heights, at.x, at.z, params.hatch_radius_meters);
    EulerDegrees turn = params.ground;
    out->kind = SceneArrivalKind::kGround;
    if (flat > params.flat_range_meters) {
        out->kind = hatch <= params.hatch_range_meters ? SceneArrivalKind::kFlatHatch : SceneArrivalKind::kSkyHatch;
        turn = out->kind == SceneArrivalKind::kFlatHatch ? params.flat_hatch : params.sky_hatch;
    }
    bool drop = false;
    out->arrival.authored = true;
    out->arrival.has_rotation = true;
    out->arrival.rotation = euler_rotation(turn);
    out->arrival.forward = arrival_forward(out->arrival.rotation, &drop);
    float lift = drop ? params.sky_hatch_height_meters : 0.0f;
    if (out->kind == SceneArrivalKind::kFlatHatch && params.flat_hatch_height_meters > 0.0f) {
        // Lifted off the ground: arrivals drop out of it, so the exit is not
        // set on the ground (finish_scene_placement, and the kernel, which
        // keeps an exit facing this steeply down where it was put).
        lift = params.flat_hatch_height_meters;
        out->arrival.forward = dropping(out->arrival.forward);
        drop = true;
    }
    out->arrival.grounded = !drop;
    out->arrival.position = KernelVec3{at.x, ground + lift, at.z};
    out->spawn = KernelVec3{at.x, ground + 1.5f, at.z};
    std::snprintf(line, sizeof(line), "level arrival: %s at (%.1f, %.1f, %.1f), %.1f m from the centre; ground %.2f m over %.0f m, %.2f m over %.1f m%s",
        kind_name(out->kind), out->arrival.position.x, out->arrival.position.y, out->arrival.position.z, std::hypot(at.x, at.z), flat,
        params.flat_radius_meters, hatch, params.hatch_radius_meters, why.c_str());
    out->note = line;
    return true;
}

}  // namespace network_example::game_server
