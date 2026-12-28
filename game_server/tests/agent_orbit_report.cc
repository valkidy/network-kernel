// The mount's orbit (agent_orbit.h) on the forest demo's own navmesh, walked
// without a kernel: on the ground and up on the canopy, with a target that
// stands, runs and stands again. Prints how often there is a loop, what kind,
// how long it is on it, how near it comes, and what a tick costs.
//
//   bazel run -c opt //game_server:agent_orbit_report  [ORBIT_CASES=80]

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "game_server/src/gameplay_config.h"
#include "game_server/src/patrol_navigation.h"
#include "game_server/src/scene_table.h"
#include "game_server/src/terrain/terrain_canopy_format.h"
#include "game_server/src/terrain/terrain_navmesh.h"
#include "game_server/tests/agent_orbit_walker.h"

namespace {

namespace gs = network_example::game_server;
namespace terrain = network_example::game_server::terrain;

void require_impl(bool condition, int line, const char* text) {
    if (condition) return;
    std::fprintf(stderr, "require failed at line %d: %s\n", line, text);
    std::abort();
}
#define require(expr) require_impl(static_cast<bool>(expr), __LINE__, #expr)

using orbit_test::across;

std::vector<std::uint8_t> read_bundle() {
    const char* srcdir = std::getenv("TEST_SRCDIR");
    const char* workspace = std::getenv("TEST_WORKSPACE");
    require(srcdir != nullptr);
    std::ifstream stream(std::filesystem::path(srcdir) / (workspace != nullptr ? workspace : "_main") /
            "game_server/gameplay_catalog_bundle/bundle.zip",
        std::ios::binary);
    require(stream.good());
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

struct Rng {
    std::uint32_t s;
    float next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return static_cast<float>(s & 0xffffffu) / 16777216.0f;
    }
};

struct Tally {
    int cases = 0, around = 0, beside = 0, none = 0, passed_close = 0;
    long standing = 0, standing_on_loop = 0, can_charge = 0, ticks = 0, over_edge = 0, loop_ticks = 0;
    std::vector<double> first_loop_seconds;
    std::vector<double> tick_us;
};

}  // namespace

int main() {
    gs::SceneCatalogSource source;
    source.bundle = std::make_shared<const std::vector<std::uint8_t>>(read_bundle());
    source.entry_path = "gameplay_catalog.yaml";
    const gs::PreparedScene scene = gs::prepare_scene(source, "level_forest_boss", 1u);
    require(scene.ok);
    std::string error;
    dtNavMesh* mesh =
        terrain::read_navmesh_tiles(scene.config.navigation_mesh.artifact, &error);
    require(mesh != nullptr);
    gs::PatrolNavigation nav;
    require(nav.adopt(mesh, &error));
    const KernelVec3 offset = scene.config.scene_offset;
    KernelVec3 spawn = scene.config.player.spawn_position;
    spawn = {spawn.x - offset.x, spawn.y - offset.y, spawn.z - offset.z};

    terrain::CanopyParams params;
    terrain::CanopyStructures canopy;
    bool has = false;
    require(terrain::recipe_canopy(scene.terrain_recipe.recipe, &params, &canopy, &has, &error));
    std::vector<KernelVec3> up;
    for (const terrain::CanopyRoad& road : canopy.roads) {
        for (int i = 2; i <= 30; i += 4) {
            double x = 0.0, z = 0.0;
            terrain::canopy_road_point(road, i / 32.0, &x, &z);
            up.push_back({static_cast<float>(x / 1000.0),
                          static_cast<float>(terrain::canopy_road_y(road, i / 32.0) / 1000.0),
                          static_cast<float>(z / 1000.0)});
        }
    }
    const auto way = [&](const KernelVec3& a, const KernelVec3& b, std::vector<KernelVec3>* out) {
        gs::PatrolRouteRequest request;
        request.start = a;
        request.end = b;
        return nav.find_route(request, out) && !out->empty() && across(out->back(), b) < 1.0f &&
            std::fabs(out->back().y - b.y) < 1.0f;
    };
    Rng rng{12345u};
    const char* asked = std::getenv("ORBIT_CASES");
    const int cases = asked != nullptr ? std::atoi(asked) : 80;
    std::vector<KernelVec3> corners;
    for (const bool canopy_case : {false, true}) {
        Tally tally;
        for (int n = 0; n < cases * 60 && tally.cases < cases; ++n) {
            const KernelVec3 wanted = canopy_case
                ? up[static_cast<std::size_t>(rng.next() * static_cast<float>(up.size()))]
                : KernelVec3{-95.0f + rng.next() * 190.0f, spawn.y, -95.0f + rng.next() * 190.0f};
            KernelVec3 player{};
            if (!nav.snap(wanted, 0.5f, &player) ||
                (canopy_case && std::fabs(player.y - wanted.y) > 1.5f) ||
                (!canopy_case && std::fabs(player.y - spawn.y) > 4.0f) ||
                !way(spawn, player, &corners)) {
                continue;
            }
            KernelVec3 mount{};
            bool placed = false;
            for (int k = 0; k < 40 && !placed; ++k) {
                const float angle = rng.next() * 6.2831853f;
                placed = nav.snap({player.x + 11.0f * std::cos(angle), player.y,
                                   player.z + 11.0f * std::sin(angle)}, 1.0f, &mount) &&
                    std::fabs(mount.y - player.y) < 2.5f && way(mount, player, &corners);
            }
            KernelVec3 far{};
            std::vector<KernelVec3> run;
            for (int k = 0; k < 40 && run.empty(); ++k) {
                const KernelVec3 to = canopy_case
                    ? up[static_cast<std::size_t>(rng.next() * static_cast<float>(up.size()))]
                    : KernelVec3{-95.0f + rng.next() * 190.0f, spawn.y, -95.0f + rng.next() * 190.0f};
                if (!nav.snap(to, 0.5f, &far) || across(far, player) < 40.0f ||
                    !way(player, far, &run)) {
                    run.clear();
                }
            }
            if (!placed || run.empty()) continue;
            ++tally.cases;

            orbit_test::Walker w;
            w.tuning = orbit_test::mount_tuning();
            w.nav = &nav;
            w.mount = mount;
            w.player = player;
            w.random = static_cast<std::uint32_t>(n + 1) * 2654435761u | 1u;
            std::size_t next = 0;
            bool close = false;
            int first = -1;
            for (int tick = 0; tick < 900; ++tick) {
                // Stands 7 s, runs 5 s, stands 8 s, runs 4 s, stands.
                const bool running = (tick >= 210 && tick < 360) || (tick >= 600 && tick < 720);
                KernelVec3 velocity{};
                if (running && next < run.size()) {
                    const float gap = across(run[next], w.player);
                    if (gap < 0.2f) {
                        ++next;
                    } else {
                        velocity = {(run[next].x - w.player.x) / gap * 4.0f, 0.0f,
                                    (run[next].z - w.player.z) / gap * 4.0f};
                        orbit_test::slide(nav, {velocity.x / 4.0f, velocity.z / 4.0f}, 4.0f, &w.player);
                    }
                }
                const float before = w.gap();
                const auto started = std::chrono::steady_clock::now();
                w.tick(velocity);
                tally.tick_us.push_back(std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - started).count());
                ++tally.ticks;
                const bool settled = !running && (tick < 210 ? tick > 60 : tick < 600 ? tick > 420 : tick > 780);
                if (w.looping() && first < 0) {
                    first = tick;
                    (w.state.beside ? tally.beside : tally.around) += 1;
                    tally.first_loop_seconds.push_back(tick / 30.0);
                }
                if (settled) {
                    ++tally.standing;
                    tally.standing_on_loop += w.looping();
                }
                // Comes in under 5 m by its own steps, not the target's.
                close = close || (!running && before >= 5.0f && w.gap() < 5.0f);
                const auto line = nav.walkable_line(w.mount, w.player, 1.0f);
                tally.can_charge += w.gap() >= 10.0f && w.gap() <= 18.0f && line.value_or(false) &&
                    std::fabs(w.mount.y - w.player.y) <= 3.0f;
                if (w.looping() && w.state.beside) {
                    ++tally.loop_ticks;
                    const KernelVec2 h = w.state.heading;
                    const float length = std::max(0.01f, std::hypot(h.x, h.y));
                    float out = 0.0f;
                    for (const float along : {1.5f, -1.5f}) {
                        for (const float side : {0.95f, -0.95f}) {
                            const KernelVec3 corner{
                                w.mount.x + (h.x * along - h.y * side) / length, w.mount.y,
                                w.mount.z + (h.y * along + h.x * side) / length};
                            KernelVec3 snapped{};
                            out = std::max(out, nav.snap(corner, 2.0f, &snapped)
                                ? across(corner, snapped) : 2.0f);
                        }
                    }
                    tally.over_edge += out > 1.1f;
                }
            }
            if (first < 0) ++tally.none;
            tally.passed_close += close;
        }
        std::sort(tally.tick_us.begin(), tally.tick_us.end());
        std::sort(tally.first_loop_seconds.begin(), tally.first_loop_seconds.end());
        const auto percent = [](long part, long whole) {
            return 100.0 * static_cast<double>(part) / static_cast<double>(std::max(1L, whole));
        };
        const auto at = [](const std::vector<double>& v, double q) {
            return v.empty() ? 0.0 : v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))];
        };
        double total = 0.0;
        for (const double us : tally.tick_us) total += us;
        std::printf("%s: %d cases; first loop round %d, beside %d, never %d\n",
            canopy_case ? "canopy" : "ground", tally.cases, tally.around, tally.beside, tally.none);
        std::printf("  on a loop %.0f%% of the time the target stands; first after %.1f s (p90 %.1f)\n",
            percent(tally.standing_on_loop, tally.standing), at(tally.first_loop_seconds, 0.5),
            at(tally.first_loop_seconds, 0.9));
        std::printf("  could charge %.0f%% of all ticks; walked in under 5 m in %d cases\n",
            percent(tally.can_charge, tally.ticks), tally.passed_close);
        std::printf("  beside: a corner over the ground's edge %.1f%% of ticks\n",
            percent(tally.over_edge, tally.loop_ticks));
        std::printf("  tick: mean %.1f us, p99 %.0f us, worst %.0f us\n",
            total / static_cast<double>(std::max<std::size_t>(1u, tally.tick_us.size())),
            at(tally.tick_us, 0.99), at(tally.tick_us, 1.0));
    }
    return 0;
}
