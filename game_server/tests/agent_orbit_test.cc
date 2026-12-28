// ai.locomotion.orbit's walk (agent_orbit.h), on navmeshes with known edges.
//
//   A  in the open: half a second after the target stands it is on a loop
//      round it, at its speed, and stays at its distance;
//   B  on a road too narrow to go round the target: a loop beside it, slower,
//      never turning faster than its cap, all of the body over the ground;
//   C  the target walks off: it keeps up, and comes back to a loop when the
//      target stands again;
//   D  it never passes close to the target on the way to a loop;
//   E  a target on another level: it goes there first, and a jump is not one;
//   F  nowhere to loop: it stands off at its distance.

#include <cstdio>
#include <cstdlib>
#include <string>

#include "game_server/tests/agent_orbit_walker.h"
#include "game_server/tests/test_flat_navmesh.h"

namespace {

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

using orbit_test::across;
using orbit_test::Walker;

Walker walker(const network_example::game_server::PatrolNavigation& nav, KernelVec3 mount,
              KernelVec3 player) {
    Walker w;
    w.tuning = orbit_test::mount_tuning();
    w.nav = &nav;
    w.mount = mount;
    w.player = player;
    return w;
}

}  // namespace

int main() {
    namespace gs = network_example::game_server;
    std::string error;
    gs::PatrolNavigation field;
    require(test_flat_navmesh::build(&field, -60.0f, 60.0f, -60.0f, 60.0f, 0.0f, &error));

    // A, over several draws so that it turns back in some.
    int turned_back = 0;
    for (std::uint32_t seed = 1; seed <= 6; ++seed) {
        Walker w = walker(field, {14.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
        w.random = seed * 7919u;
        for (int tick = 0; tick < 60; ++tick) w.tick();
        require(w.looping() && !w.state.beside);
        const std::int8_t direction = w.state.direction;
        bool turned = false;
        for (int tick = 0; tick < 450; ++tick) {
            const KernelVec3 before = w.mount;
            w.tick();
            require(w.looping());
            require(w.gap() > 9.5f && w.gap() < 12.5f);
            require(across(before, w.mount) > 0.9f * 7.0f * orbit_test::kTick);
            turned = turned || w.state.direction != direction;
        }
        turned_back += turned ? 1 : 0;
    }
    std::printf("A: turned back in %d of 6 runs\n", turned_back);
    require(turned_back > 0 && turned_back < 6);

    // B. Eight metres of road: seven of navmesh.
    gs::PatrolNavigation road;
    require(test_flat_navmesh::build(&road, -60.0f, 60.0f, -3.4f, 3.4f, 0.0f, &error));
    Walker narrow = walker(road, {12.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    for (int tick = 0; tick < 120; ++tick) narrow.tick();
    require(narrow.looping() && narrow.state.beside);
    float slowest = 99.0f;
    float fastest = 0.0f;
    float widest = 0.0f;
    float nearest = 99.0f;
    for (int tick = 0; tick < 600; ++tick) {
        const KernelVec3 before = narrow.mount;
        narrow.tick();
        require(narrow.looping());
        const float speed = across(before, narrow.mount) / orbit_test::kTick;
        slowest = std::min(slowest, speed);
        fastest = std::max(fastest, speed);
        nearest = std::min(nearest, narrow.gap());
        const KernelVec2 h = narrow.state.heading;
        const float length = std::hypot(h.x, h.y);
        for (const float along : {1.5f, -1.5f}) {
            for (const float side : {0.95f, -0.95f}) {
                widest = std::max(widest, std::fabs(
                    narrow.mount.z + (h.y * along + h.x * side) / length));
            }
        }
    }
    std::printf("B: %.1f..%.1f m/s, turned at most %.0f deg/s, body out to %.2f m, "
                "nearest %.1f m\n",
                slowest, fastest, narrow.sharpest_degrees_per_second, widest, nearest);
    require(slowest > 2.5f && fastest < 5.1f);
    require(narrow.sharpest_degrees_per_second < 121.0f);
    require(widest < 3.4f + 0.9f + 0.25f);
    require(nearest > 7.0f);

    // C. Runs off along the field at 4 m/s, then stands.
    Walker chase = walker(field, {11.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    for (int tick = 0; tick < 60; ++tick) chase.tick();
    require(chase.looping());
    float furthest = 0.0f;
    for (int tick = 0; tick < 300; ++tick) {
        chase.player.x -= 4.0f * orbit_test::kTick;
        chase.tick({-4.0f, 0.0f, 0.0f});
        if (tick > 120) furthest = std::max(furthest, chase.gap());
    }
    std::printf("C: at most %.1f m behind a running target\n", furthest);
    require(furthest < 13.0f);
    for (int tick = 0; tick < 60; ++tick) chase.tick();
    require(chase.looping());

    // D. A road again, from the far side of a target standing in it: the only
    // loops there are past the target, so it uses one on its own side.
    for (const float start : {-14.0f, 14.0f, -20.0f, 20.0f}) {
        Walker w = walker(road, {start, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f});
        for (int tick = 0; tick < 240; ++tick) {
            w.tick();
            require(w.gap() > 5.0f);
        }
        require(w.looping());
        require((w.mount.x > 0.0f) == (start > 0.0f));
    }

    // E. No way up to it: it stands. In the air over the same level: it loops.
    Walker below = walker(field, {14.0f, 0.0f, 0.0f}, {0.0f, 6.0f, 0.0f});
    for (int tick = 0; tick < 90; ++tick) below.tick();
    require(!below.looping());
    Walker jump = walker(field, {14.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    for (int tick = 0; tick < 60; ++tick) jump.tick();
    jump.player.y = 4.0f;
    for (int tick = 0; tick < 30; ++tick) {
        jump.tick({}, false);
        require(jump.looping());
    }

    // F. A ledge 2 m wide.
    gs::PatrolNavigation ledge;
    require(test_flat_navmesh::build(&ledge, -60.0f, 60.0f, -1.0f, 1.0f, 0.0f, &error));
    Walker stuck = walker(ledge, {20.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f});
    for (int tick = 0; tick < 240; ++tick) stuck.tick();
    require(!stuck.looping());
    std::printf("F: stands %.1f m off\n", stuck.gap());
    require(stuck.gap() > 10.0f && stuck.gap() < 12.0f);
    std::puts("agent_orbit_test passed");
    return 0;
}
