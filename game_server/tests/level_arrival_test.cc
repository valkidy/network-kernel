// A terrain level's arrival (level_arrival.h) on small synthetic maps, each
// with its navmesh baked: the turns and the way arrivals face; flat ground
// keeps the upright gate, a slope gets the flat hatch, ripples the sky hatch;
// a raised plateau at the centre moves the arrival to the nearest reachable
// ground; an entrance stamp wins where it can be reached and is dropped where
// it cannot.

#include <DetourNavMesh.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#include "game_server/src/level_arrival.h"
#include "game_server/src/terrain/terrain_navmesh.h"

namespace {

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "level_arrival_test failed at line %d: %s\n", line, text);
        std::exit(1);
    }
}
#define require(condition) require_impl((condition), __LINE__, #condition)

// A 120 m map, heights in metres from a function of scene (x, z).
terrain::HeightGrid map(const std::function<float(float, float)>& h) {
    terrain::HeightGrid g;
    g.samples_x = g.samples_z = 401;
    g.cm.resize(401u * 401u);
    for (int j = 0; j < 401; ++j)
        for (int i = 0; i < 401; ++i)
            g.cm[static_cast<std::size_t>(j) * 401u + static_cast<std::size_t>(i)] =
                static_cast<std::int16_t>(std::lround(h(i * 0.3f - 60.0f, j * 0.3f - 60.0f) * 100.0f));
    return g;
}

gs::LevelArrival choose(const terrain::HeightGrid& g, const std::optional<gs::StampEntrance>& stamp = std::nullopt,
    const gs::LevelArrivalParams& params = gs::LevelArrivalParams{}) {
    std::string error;
    terrain::NavBakeStats stats;
    dtNavMesh* nav = terrain::bake_terrain_navmesh(g, terrain::NavBakeParams{}, &stats, &error);
    require(nav != nullptr);
    gs::LevelArrival out;
    const bool ok = gs::choose_level_arrival(g, nav, stamp, params, &out, &error);
    dtFreeNavMesh(nav);
    if (!ok) std::fprintf(stderr, "%s\n", error.c_str());
    require(ok);
    std::printf("  %s\n", out.note.c_str());
    return out;
}

bool near(float a, float b, float eps = 0.02f) { return std::fabs(a - b) < eps; }

void turns_and_headings() {
    const gs::LevelArrivalParams p;
    bool drop = true;
    KernelVec3 f = gs::arrival_forward(gs::euler_rotation(p.ground), &drop);
    require(!drop && near(f.x, -1.0f) && near(f.y, 0.0f));
    f = gs::arrival_forward(gs::euler_rotation(p.flat_hatch), &drop);
    require(!drop && near(f.x, -1.0f) && near(f.z, 0.0f));
    f = gs::arrival_forward(gs::euler_rotation(p.sky_hatch), &drop);
    require(drop && f.y < -0.7f && f.x < -0.1f && near(f.z, 0.0f));
    // Unity's order: Euler(90, 0, 0) turns the front (+z) straight down.
    const KernelQuat q = gs::euler_rotation(gs::EulerDegrees{0.0f, 90.0f, 0.0f});
    require(near(q.x, 0.7071f) && near(q.w, 0.7071f));
    std::printf("turns: ground faces -x, flat hatch faces -x, sky hatch drops facing -x\n");
}

void fallback_kinds() {
    std::printf("flat map:\n");
    gs::LevelArrival a = choose(map([](float, float) { return 2.0f; }));
    require(a.kind == gs::SceneArrivalKind::kGround && a.arrival.grounded && a.arrival.has_rotation);
    require(std::hypot(a.arrival.position.x, a.arrival.position.z) < 1.5f && near(a.arrival.position.y, 2.0f));
    require(near(a.spawn.y, 3.5f));

    std::printf("8%% slope:\n");
    a = choose(map([](float x, float) { return 5.0f + 0.08f * x; }));
    // Lifted flat_hatch_height (2.5 m) over the ground, kept there: the
    // forward drops (the kernel's rule), still heading -x for the arrival.
    require(a.kind == gs::SceneArrivalKind::kFlatHatch && !a.arrival.grounded);
    require(near(a.arrival.position.y, a.spawn.y - 1.5f + 2.5f, 0.1f));
    require(a.arrival.forward.y < -0.7f && a.arrival.forward.x < -0.1f && near(a.arrival.forward.z, 0.0f));
    {
        gs::LevelArrivalParams on_ground;
        on_ground.flat_hatch_height_meters = 0.0f;   // 0: on the ground, as before
        const gs::LevelArrival b = choose(map([](float x, float) { return 5.0f + 0.08f * x; }), std::nullopt, on_ground);
        require(b.kind == gs::SceneArrivalKind::kFlatHatch && b.arrival.grounded && near(b.arrival.forward.y, 0.0f));
        require(near(b.arrival.position.y, b.spawn.y - 1.5f, 0.1f));
    }

    std::printf("ripples:\n");
    a = choose(map([](float x, float z) { return 2.0f + 0.6f * std::sin(x * 1.047f) * std::cos(z * 1.047f); }));
    require(a.kind == gs::SceneArrivalKind::kSkyHatch && !a.arrival.grounded);
    require(a.arrival.forward.y < -0.7f);
    require(a.arrival.position.y > a.spawn.y + 1.0f);   // 4 m over the ground, the spawn 1.5 m

    std::printf("plateau at the centre:\n");
    const auto plateau = [](float x, float z) { return std::fabs(x) < 10.0f && std::fabs(z) < 10.0f ? 10.0f : 0.0f; };
    a = choose(map(plateau));
    // Off the plateau, at its cliff foot: the spawn on the low ground.
    require(std::hypot(a.arrival.position.x, a.arrival.position.z) > 9.5f && a.spawn.y < 2.0f);
}

void stamp_entrances() {
    const gs::LevelArrivalParams p;
    std::printf("entrance stamp, flat on the ground:\n");
    gs::LevelArrival a = choose(map([](float, float) { return 1.0f; }),
        gs::StampEntrance{KernelVec3{20.0f, 7.0f, 5.0f}, gs::euler_rotation(p.flat_hatch), true});
    require(a.kind == gs::SceneArrivalKind::kStamp && a.arrival.grounded && near(a.arrival.position.y, 1.0f));
    require(near(a.arrival.position.x, 20.0f) && near(a.spawn.x, 20.0f, 1.01f));

    std::printf("entrance stamp hanging face down:\n");
    a = choose(map([](float, float) { return 1.0f; }),
        gs::StampEntrance{KernelVec3{-15.0f, 6.0f, 0.0f}, gs::euler_rotation(p.sky_hatch), true});
    require(a.kind == gs::SceneArrivalKind::kStamp && !a.arrival.grounded && near(a.arrival.position.y, 6.0f));

    std::printf("entrance stamp on an unreachable plateau:\n");
    const auto plateau = [](float x, float z) { return std::fabs(x - 30.0f) < 8.0f && std::fabs(z) < 8.0f ? 10.0f : 0.0f; };
    a = choose(map(plateau), gs::StampEntrance{KernelVec3{30.0f, 10.0f, 0.0f}, gs::euler_rotation(p.ground), true});
    require(a.kind == gs::SceneArrivalKind::kGround);
    require(a.note.find("off the reachable ground") != std::string::npos);
}

}  // namespace

int main() {
    turns_and_headings();
    fallback_kinds();
    stamp_entrances();
    std::printf("level_arrival_test passed\n");
    return 0;
}
