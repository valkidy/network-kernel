#include "game_server/src/agent_orbit.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <utility>

#include "game_server/src/patrol_navigation.h"

namespace network_example::game_server {
namespace {

constexpr float kPi = 3.14159265358979f;
constexpr int kDirections = 24;
constexpr float kPointSpacingMeters = 0.5f;
// Cells read per tick, so a search is spread over about the time the target
// has to stand anyway.
constexpr std::size_t kCellsPerTick = 450;
// The navmesh stops an agent radius short of the ground's edge (0.6 m), and
// 0.3 m of a body may hang over that.
constexpr float kBodyBeyondMeshMeters = 0.9f;
// A cell this near the mesh is on it.
constexpr std::uint8_t kOnMeshCentimeters = 15;
constexpr float kArrivalMeters = 0.8f;
// Further off its loop than this -- after a charge, a slip -- it enters again.
constexpr float kOffLoopMeters = 2.5f;
constexpr std::uint32_t kPathRecheckTicks = 15;
constexpr float kPathGoalMovedMeters = 2.0f;
constexpr std::uint32_t kProgressTicks = 45;
constexpr float kProgressMeters = 1.0f;
constexpr float kStillMeters = 0.25f;

float across(const KernelVec3& a, const KernelVec3& b) {
    return std::hypot(b.x - a.x, b.z - a.z);
}

float point_segment_distance(
    const KernelVec3& p, const KernelVec3& a, const KernelVec3& b) {
    const float vx = b.x - a.x;
    const float vz = b.z - a.z;
    const float length_squared = vx * vx + vz * vz;
    const float t = length_squared < 1e-6f
        ? 0.0f
        : std::clamp(((p.x - a.x) * vx + (p.z - a.z) * vz) / length_squared, 0.0f, 1.0f);
    return std::hypot(a.x + vx * t - p.x, a.z + vz * t - p.z);
}

bool has_mesh(const PatrolNavigation* navigation) {
    return navigation != nullptr && navigation->valid();
}

bool line_walkable(
    const PatrolNavigation* navigation, const KernelVec3& from, const KernelVec3& to) {
    return !has_mesh(navigation) ||
        navigation->walkable_line(from, to, 0.6f).value_or(false);
}

// Finds the loop. The ground is read once into cells, and every shape is tried
// on those; only one that fits is then checked against the navmesh itself,
// which knows what cells do not: that two that touch are joined.
class LoopSearch {
public:
    LoopSearch(
        const AgentOrbitTuning& tuning,
        const PatrolNavigation* navigation,
        const KernelVec3& from,
        const KernelVec3& center,
        OrbitGround* ground)
        : tuning_(tuning), navigation_(navigation), from_(from), center_(center),
          ground_(ground) {}

    // Reads up to `count` more cells; true once all of them are in.
    static bool read(
        const AgentOrbitTuning& tuning,
        const PatrolNavigation* navigation,
        const KernelVec3& center,
        std::size_t count,
        std::size_t* cells,
        OrbitGround* ground) {
        constexpr int kSide = OrbitGround::kSide;
        // Nothing a loop uses is further out: its band, and half a body more.
        const float reach = std::min(
            (kSide / 2 - 1) * OrbitGround::kCellMeters,
            std::max(tuning.radius_max_meters, kBesideFarMeters) + 1.5f);
        while (*cells < ground->centimeters.size()) {
            const int column = static_cast<int>(*cells) % kSide - kSide / 2;
            const int row = static_cast<int>(*cells) / kSide - kSide / 2;
            std::uint8_t& cell = ground->centimeters[*cells];
            ++*cells;
            const float dx = static_cast<float>(column) * OrbitGround::kCellMeters;
            const float dz = static_cast<float>(row) * OrbitGround::kCellMeters;
            cell = OrbitGround::kFar;
            if (std::hypot(dx, dz) > reach) continue;
            if (!has_mesh(navigation)) {
                cell = 0;
                continue;
            }
            const KernelVec3 at{center.x + dx, center.y, center.z + dz};
            KernelVec3 snapped{};
            if (navigation->snap(at, kBodyBeyondMeshMeters, &snapped) &&
                std::fabs(snapped.y - center.y) <= tuning.max_height_difference_meters) {
                cell = static_cast<std::uint8_t>(
                    std::min(254.0f, std::round(across(at, snapped) * 100.0f)));
            }
            if (--count == 0u) break;
        }
        return *cells >= ground->centimeters.size();
    }

    bool find(std::vector<KernelVec3>* loop, bool* beside, std::vector<KernelVec3>* way,
              std::size_t* entry) {
        // The cells can miss a gap narrower than they are. The place the
        // navmesh stops the loop is then closed and the loop found again.
        for (int attempt = 0; attempt < 4; ++attempt) {
            std::vector<KernelVec3> corners;
            if (!around(&corners)) break;
            KernelVec3 gap{};
            std::vector<KernelVec3> points = dense(corners);
            if (!joined(&points, &gap)) {
                close(gap);
                continue;
            }
            if (!way_onto(points, way, entry)) break;
            *loop = std::move(points);
            *beside = false;
            return true;
        }
        if (!find_beside(loop, way, entry)) return false;
        *beside = true;
        return true;
    }

private:
    static constexpr float kBesideNearMeters = 8.0f;
    static constexpr float kBesideFarMeters = 18.0f;

    std::uint8_t& cell(float x, float z) {
        constexpr int kSide = OrbitGround::kSide;
        const int column = std::clamp(
            static_cast<int>(std::lround((x - center_.x) / OrbitGround::kCellMeters)) + kSide / 2,
            0, kSide - 1);
        const int row = std::clamp(
            static_cast<int>(std::lround((z - center_.z) / OrbitGround::kCellMeters)) + kSide / 2,
            0, kSide - 1);
        return ground_->centimeters[static_cast<std::size_t>(row * kSide + column)];
    }
    bool on_mesh(float x, float z) { return cell(x, z) <= kOnMeshCentimeters; }
    bool under_body(float x, float z) {
        return cell(x, z) <= static_cast<std::uint8_t>(kBodyBeyondMeshMeters * 100.0f);
    }
    void close(const KernelVec3& at) { cell(at.x, at.z) = OrbitGround::kFar; }

    bool open_line(const KernelVec3& a, const KernelVec3& b) {
        const int steps = std::max(1, static_cast<int>(std::ceil(across(a, b) / 0.4f)));
        for (int step = 0; step <= steps; ++step) {
            const float t = static_cast<float>(step) / static_cast<float>(steps);
            if (!on_mesh(a.x + (b.x - a.x) * t, a.z + (b.z - a.z) * t)) return false;
        }
        return true;
    }

    // A closed loop round the target, as near distance_meters out as the
    // ground lets it: a radius for each direction, each step to the next one
    // walkable, the cheapest whole by dynamic programming over the start.
    bool around(std::vector<KernelVec3>* corners) {
        constexpr int kMaxRadii = 16;
        constexpr float kMaxStepMeters = 3.0f;
        const int radii = std::clamp(
            static_cast<int>(tuning_.radius_max_meters - tuning_.radius_min_meters) + 1,
            1, kMaxRadii);
        const auto radius = [&](int i) {
            return tuning_.radius_min_meters + static_cast<float>(i);
        };
        const auto node = [&](int k, int i) {
            const float angle = 2.0f * kPi * static_cast<float>(k % kDirections) / kDirections;
            return KernelVec3{
                center_.x + radius(i) * std::cos(angle), center_.y,
                center_.z + radius(i) * std::sin(angle)};
        };
        constexpr float kNever = std::numeric_limits<float>::infinity();
        using Row = std::array<float, kMaxRadii>;
        std::array<Row, kMaxRadii> cost;
        for (Row& row : cost) row.fill(kNever);
        for (int i = 0; i < radii; ++i) cost[i][i] = 0.0f;
        std::array<std::array<std::array<std::int8_t, kMaxRadii>, kMaxRadii>, kDirections> back{};
        for (int k = 0; k < kDirections; ++k) {
            std::array<Row, kMaxRadii> edge;
            for (Row& row : edge) row.fill(kNever);
            for (int i = 0; i < radii; ++i) {
                const KernelVec3 from = node(k, i);
                if (!on_mesh(from.x, from.z)) continue;
                for (int j = 0; j < radii; ++j) {
                    const float step = std::fabs(radius(i) - radius(j));
                    if (step > kMaxStepMeters || !open_line(from, node(k + 1, j))) continue;
                    const float off = radius(i) - tuning_.distance_meters;
                    edge[i][j] = off * off + 1.5f * step * step;
                }
            }
            std::array<Row, kMaxRadii> next;
            for (int s = 0; s < radii; ++s) {
                next[s].fill(kNever);
                for (int j = 0; j < radii; ++j) {
                    for (int i = 0; i < radii; ++i) {
                        const float total = cost[s][i] + edge[i][j];
                        if (total < next[s][j]) {
                            next[s][j] = total;
                            back[k][s][j] = static_cast<std::int8_t>(i);
                        }
                    }
                }
            }
            cost = next;
        }
        int start = 0;
        for (int s = 1; s < radii; ++s) {
            if (cost[s][s] < cost[start][start]) start = s;
        }
        if (!(cost[start][start] < kNever)) return false;
        corners->resize(kDirections);
        int at = start;
        for (int k = kDirections - 1; k >= 0; --k) {
            at = back[k][start][at];
            (*corners)[k] = node(k, at);
        }
        return true;
    }

    static std::vector<KernelVec3> dense(const std::vector<KernelVec3>& corners) {
        std::vector<KernelVec3> points;
        for (std::size_t i = 0; i < corners.size(); ++i) {
            const KernelVec3& a = corners[i];
            const KernelVec3& b = corners[(i + 1u) % corners.size()];
            const int pieces =
                std::max(1, static_cast<int>(std::ceil(across(a, b) / kPointSpacingMeters)));
            for (int p = 0; p < pieces; ++p) {
                const float t = static_cast<float>(p) / static_cast<float>(pieces);
                points.push_back({a.x + (b.x - a.x) * t, a.y, a.z + (b.z - a.z) * t});
            }
        }
        return points;
    }

    // Puts the points on the ground and asks the navmesh whether they are
    // joined, a metre and a half at a time; where not, says where.
    bool joined(std::vector<KernelVec3>* points, KernelVec3* gap) {
        if (!has_mesh(navigation_)) return true;
        for (KernelVec3& point : *points) {
            KernelVec3 snapped{};
            if (!navigation_->snap(point, 0.6f, &snapped) || across(point, snapped) > 0.5f) {
                *gap = point;
                return false;
            }
            point = snapped;
        }
        constexpr std::size_t kStride = 3;
        for (std::size_t i = 0; i < points->size(); i += kStride) {
            const KernelVec3& a = (*points)[i];
            const KernelVec3& b = (*points)[std::min(i + kStride, points->size()) % points->size()];
            if (!line_walkable(navigation_, a, b)) {
                *gap = KernelVec3{(a.x + b.x) * 0.5f, a.y, (a.z + b.z) * 0.5f};
                return false;
            }
        }
        return true;
    }

    // Keeps clear of the target on the way, unless it starts beside it.
    bool clear_of_target(const KernelVec3& a, const KernelVec3& b) const {
        return across(from_, center_) < tuning_.clear_meters ||
            point_segment_distance(center_, a, b) >= tuning_.clear_meters;
    }

    // The way onto a loop: straight to its nearest point, or by the navmesh to
    // that one or to one a quarter round it either way.
    bool way_onto(
        const std::vector<KernelVec3>& points, std::vector<KernelVec3>* way,
        std::size_t* entry) const {
        std::size_t nearest = 0;
        for (std::size_t i = 1; i < points.size(); ++i) {
            if (across(points[i], from_) < across(points[nearest], from_)) nearest = i;
        }
        const std::size_t quarter = points.size() / 4u;
        for (const std::size_t offset : {std::size_t{0}, quarter, points.size() - quarter}) {
            const std::size_t at = (nearest + offset) % points.size();
            const KernelVec3& goal = points[at];
            way->clear();
            if (std::fabs(goal.y - from_.y) <= tuning_.max_height_difference_meters &&
                clear_of_target(from_, goal) && line_walkable(navigation_, from_, goal)) {
                way->push_back(goal);
                *entry = at;
                return true;
            }
            if (!has_mesh(navigation_)) continue;
            PatrolRouteRequest request;
            request.start = from_;
            request.end = goal;
            request.max_detour_ratio = 4.0f;
            if (!navigation_->find_route(request, way) || way->empty()) continue;
            KernelVec3 previous = from_;
            const bool clear = std::all_of(way->begin(), way->end(), [&](const KernelVec3& corner) {
                const bool ok = clear_of_target(previous, corner);
                previous = corner;
                return ok;
            });
            if (clear) {
                *entry = at;
                return true;
            }
        }
        return false;
    }

    struct Fit {
        float score = 0.0f;
        KernelVec3 middle{};
        float turned = 0.0f;
        float straight = 0.0f;
        float radius = 0.0f;
    };

    // A racetrack: two straights and two half circles, its points and the way
    // each faces.
    static void racetrack(const Fit& fit, float spacing, std::vector<KernelVec3>* points,
                          std::vector<float>* headings) {
        const float round = 2.0f * fit.straight + 2.0f * kPi * fit.radius;
        const int count = std::max(12, static_cast<int>(std::ceil(round / spacing)));
        points->clear();
        headings->clear();
        const float cosine = std::cos(fit.turned);
        const float sine = std::sin(fit.turned);
        const float half = fit.straight * 0.5f;
        const float bend = kPi * fit.radius;
        for (int i = 0; i < count; ++i) {
            const float along = round * static_cast<float>(i) / static_cast<float>(count);
            float x = 0.0f;
            float z = 0.0f;
            float heading = 0.0f;
            if (along < fit.straight) {
                x = along - half;
                z = -fit.radius;
            } else if (along < fit.straight + bend) {
                heading = (along - fit.straight) / fit.radius;
                x = half + fit.radius * std::sin(heading);
                z = -fit.radius * std::cos(heading);
            } else if (along < 2.0f * fit.straight + bend) {
                heading = kPi;
                x = half - (along - fit.straight - bend);
                z = fit.radius;
            } else {
                const float turn = (along - 2.0f * fit.straight - bend) / fit.radius;
                heading = kPi + turn;
                x = -half - fit.radius * std::sin(turn);
                z = fit.radius * std::cos(turn);
            }
            points->push_back({fit.middle.x + x * cosine - z * sine, fit.middle.y,
                               fit.middle.z + x * sine + z * cosine});
            headings->push_back(heading + fit.turned);
        }
    }

    bool body_fits(const KernelVec3& at, float heading) {
        const float fx = std::cos(heading);
        const float fz = std::sin(heading);
        const float half_length = tuning_.body_length_meters * 0.5f;
        const float half_width = tuning_.body_width_meters * 0.5f;
        for (const float along : {half_length, -half_length}) {
            for (const float side : {half_width, -half_width}) {
                if (!under_body(at.x + fx * along - fz * side, at.z + fz * along + fx * side)) {
                    return false;
                }
            }
        }
        return true;
    }

    // Beside the target, for ground too narrow to go round it on: the widest
    // racetrack the whole body stays on the ground of, 8 to 18 m off.
    bool find_beside(
        std::vector<KernelVec3>* loop, std::vector<KernelVec3>* way, std::size_t* entry) {
        constexpr std::array<float, 4> kWidths{8.0f, 6.0f, 5.0f, 4.0f};
        constexpr std::array<float, 5> kStraights{8.0f, 6.0f, 4.0f, 2.0f, 0.0f};
        constexpr float kLongestMeters = 14.0f;
        constexpr int kTurns = 12;
        constexpr std::size_t kTries = 8;
        std::vector<KernelVec3> points;
        std::vector<float> headings;
        for (const float width : kWidths) {
            std::vector<Fit> fits;
            for (int k = 0; k < kDirections; ++k) {
                const float angle = 2.0f * kPi * static_cast<float>(k) / kDirections;
                for (const float off : {11.0f, 12.0f, 13.0f, 14.0f, 15.0f}) {
                    Fit fit;
                    fit.radius = width * 0.5f;
                    fit.middle = KernelVec3{
                        center_.x + off * std::cos(angle), center_.y,
                        center_.z + off * std::sin(angle)};
                    if (!on_mesh(fit.middle.x, fit.middle.z)) continue;
                    for (int turn = 0; turn < kTurns; ++turn) {
                        fit.turned = kPi * static_cast<float>(turn) / kTurns;
                        for (const float straight : kStraights) {
                            if (straight + width > kLongestMeters) continue;
                            fit.straight = straight;
                            if (fits_ground(fit, &points, &headings)) {
                                fit.score = score(fit, points);
                                fits.push_back(fit);
                                break;  // the longest that fits here
                            }
                        }
                    }
                }
            }
            std::sort(fits.begin(), fits.end(), [](const Fit& a, const Fit& b) {
                return a.score > b.score;
            });
            // Neighbours in the list are much the same loop: a spread of them.
            std::size_t tried = 0;
            std::vector<KernelVec3> tried_at;
            for (const Fit& fit : fits) {
                if (tried >= kTries) break;
                if (std::any_of(tried_at.begin(), tried_at.end(), [&](const KernelVec3& at) {
                        return across(at, fit.middle) < 1.5f;
                    })) {
                    continue;
                }
                tried_at.push_back(fit.middle);
                ++tried;
                racetrack(fit, kPointSpacingMeters, &points, &headings);
                KernelVec3 gap{};
                if (joined(&points, &gap) && way_onto(points, way, entry)) {
                    *loop = points;
                    return true;
                }
            }
        }
        return false;
    }

    bool fits_ground(
        const Fit& fit, std::vector<KernelVec3>* points, std::vector<float>* headings) {
        // The band first, on the capsule the racetrack is: no cell is read.
        const float ux = std::cos(fit.turned) * fit.straight * 0.5f;
        const float uz = std::sin(fit.turned) * fit.straight * 0.5f;
        const KernelVec3 a{fit.middle.x - ux, 0.0f, fit.middle.z - uz};
        const KernelVec3 b{fit.middle.x + ux, 0.0f, fit.middle.z + uz};
        if (point_segment_distance(center_, a, b) - fit.radius < kBesideNearMeters ||
            std::max(across(center_, a), across(center_, b)) + fit.radius > kBesideFarMeters) {
            return false;
        }
        racetrack(fit, 1.0f, points, headings);
        for (std::size_t i = 0; i < points->size(); ++i) {
            const KernelVec3& at = (*points)[i];
            if (!on_mesh(at.x, at.z) || !body_fits(at, (*headings)[i])) return false;
        }
        return true;
    }

    // Long, in sight of the target from its charging distance, and near.
    float score(const Fit& fit, const std::vector<KernelVec3>& points) {
        int seen = 0;
        int asked = 0;
        for (std::size_t i = 0; i < points.size(); i += 4u) {
            ++asked;
            if (across(points[i], center_) >= 10.0f && open_line(points[i], center_)) ++seen;
        }
        return 0.2f * (fit.straight + 2.0f * fit.radius) +
            2.0f * static_cast<float>(seen) / static_cast<float>(std::max(1, asked)) -
            0.35f * across(fit.middle, from_);
    }

    const AgentOrbitTuning& tuning_;
    const PatrolNavigation* navigation_;
    KernelVec3 from_;
    KernelVec3 center_;
    OrbitGround* ground_;
};

KernelVec2 unit_toward(const KernelVec3& from, const KernelVec3& to) {
    const float distance = across(from, to);
    if (distance < 1e-4f) return KernelVec2{0.0f, 0.0f};
    return KernelVec2{(to.x - from.x) / distance, (to.z - from.z) / distance};
}

void drop_loop(AgentOrbitState* state) {
    state->phase = AgentOrbitPhase::kFollow;
    state->loop.clear();
    state->path.clear();
    state->path_found = false;
    state->path_recheck_ticks = 0;
    state->progress_ticks = 0;
}

// Straight at `goal` where the ground allows, else by the navmesh; zero when
// there is no way. Asked again every half second and when the goal moves.
KernelVec2 walk_to(
    const PatrolNavigation* navigation,
    const KernelVec3& position,
    const KernelVec3& goal,
    AgentOrbitState* state) {
    if (!has_mesh(navigation)) return unit_toward(position, goal);
    if (state->path_recheck_ticks > 0u) --state->path_recheck_ticks;
    if (state->path_recheck_ticks == 0u ||
        across(state->path_goal, goal) > kPathGoalMovedMeters) {
        state->path_goal = goal;
        state->path_next = 0;
        state->path.clear();
        // A way across that is on another level is no way there.
        const bool level = std::fabs(goal.y - position.y) <= 1.5f;
        if (level && line_walkable(navigation, position, goal)) {
            state->path.push_back(goal);
            state->path_found = true;
        } else {
            PatrolRouteRequest request;
            request.start = position;
            request.end = goal;
            state->path_found =
                navigation->find_route(request, &state->path) && !state->path.empty();
        }
        // No way: a whole second before it looks again.
        state->path_recheck_ticks =
            state->path_found ? kPathRecheckTicks : kPathRecheckTicks * 2u;
    }
    if (!state->path_found) return KernelVec2{0.0f, 0.0f};
    while (state->path_next + 1u < state->path.size() &&
           across(position, state->path[state->path_next]) <= kArrivalMeters) {
        ++state->path_next;
    }
    return unit_toward(position, state->path[state->path_next]);
}

KernelVec2 scaled(const KernelVec2& unit, float speed, float full_speed) {
    const float magnitude =
        full_speed > 0.0f ? std::clamp(speed / full_speed, 0.0f, 1.0f) : 0.0f;
    return KernelVec2{unit.x * magnitude, unit.y * magnitude};
}

std::uint32_t draw_between(std::uint32_t low, std::uint32_t high, std::uint32_t random) {
    return high <= low ? low : low + random % (high - low + 1u);
}

void begin_entering(
    std::vector<KernelVec3> way, std::size_t entry, AgentOrbitState* state) {
    state->phase = AgentOrbitPhase::kEnter;
    state->path = std::move(way);
    state->path_next = 0;
    state->path_found = true;
    state->loop_index = entry;
    state->progress_ticks = 0;
}

KernelVec2 walk_loop(
    const AgentOrbitTuning& tuning, const OrbitInput& input, AgentOrbitState* state) {
    const std::size_t count = state->loop.size();
    const auto ahead = [&](std::size_t from, int steps) {
        const long long wrapped =
            (static_cast<long long>(from) + state->direction * steps) %
            static_cast<long long>(count);
        return static_cast<std::size_t>(
            wrapped < 0 ? wrapped + static_cast<long long>(count) : wrapped);
    };
    // Where on it: the nearest point a little back to a little on, so the far
    // side of a tight one is never taken for this one.
    std::size_t nearest = state->loop_index;
    for (int steps = -4; steps <= 8; ++steps) {
        const std::size_t at = ahead(state->loop_index, steps);
        if (across(state->loop[at], input.position) <
            across(state->loop[nearest], input.position)) {
            nearest = at;
        }
    }
    state->loop_index = nearest;

    if (state->turn_back_ticks > 0u) --state->turn_back_ticks;
    if (state->turn_back_ticks == 0u) {
        state->turn_back_ticks = draw_between(
            tuning.turn_back_min_ticks, tuning.turn_back_max_ticks, input.random >> 8);
        // Not beside: nothing says a long body can turn round there.
        if (!state->beside &&
            static_cast<float>(input.random % 256u) < tuning.turn_back_chance * 256.0f) {
            state->direction = static_cast<std::int8_t>(-state->direction);
            state->progress_ticks = 0;
        }
    }

    const int look = state->beside ? 3 : 5;
    KernelVec2 heading = unit_toward(input.position, state->loop[ahead(nearest, look)]);
    float speed = input.move_speed_meters_per_second;
    if (state->beside) {
        speed = std::min(speed, tuning.beside_speed_meters_per_second);
        const float cap = tuning.turn_degrees_per_second * kPi / 180.0f;
        // As fast as the bend ahead can be taken inside the turning speed.
        const KernelVec2 here =
            unit_toward(state->loop[ahead(nearest, -1)], state->loop[ahead(nearest, 1)]);
        const KernelVec2 there =
            unit_toward(state->loop[ahead(nearest, 1)], state->loop[ahead(nearest, 3)]);
        const float bend = std::fabs(std::atan2(
            here.x * there.y - here.y * there.x, here.x * there.x + here.y * there.y));
        if (bend > 0.001f) {
            speed = std::min(speed, cap * 2.0f * kPointSpacingMeters / bend);
        }
        if (state->heading.x != 0.0f || state->heading.y != 0.0f) {
            const KernelVec2& was = state->heading;
            const float turn = std::atan2(
                was.x * heading.y - was.y * heading.x, was.x * heading.x + was.y * heading.y);
            const float most = cap * input.delta_seconds;
            if (std::fabs(turn) > most) {
                const float by = turn > 0.0f ? most : -most;
                heading = KernelVec2{
                    was.x * std::cos(by) - was.y * std::sin(by),
                    was.x * std::sin(by) + was.y * std::cos(by)};
                // Far off the way it has to go it turns nearly on the spot, or
                // it would swing wide of the loop to get round.
                if (std::fabs(turn) > 0.6f) speed = std::min(speed, 1.0f);
            }
        }
    }
    state->heading = heading;
    return scaled(heading, speed, input.move_speed_meters_per_second);
}

}  // namespace

bool find_orbit_loop(
    const AgentOrbitTuning& tuning,
    const PatrolNavigation* navigation,
    const KernelVec3& from,
    const KernelVec3& target_feet,
    std::vector<KernelVec3>* loop,
    bool* beside) {
    OrbitGround ground;
    std::size_t cells = 0;
    (void)LoopSearch::read(
        tuning, navigation, target_feet, ground.centimeters.size() + 1u, &cells, &ground);
    std::vector<KernelVec3> way;
    std::size_t entry = 0;
    return LoopSearch(tuning, navigation, from, target_feet, &ground)
        .find(loop, beside, &way, &entry);
}

KernelVec2 step_orbit(
    const AgentOrbitTuning& tuning,
    const PatrolNavigation* navigation,
    const OrbitInput& input,
    AgentOrbitState* state) {
    if (state->target != input.target) {
        const std::uint32_t closing_in = state->closing_in_ticks;
        *state = AgentOrbitState{};
        state->closing_in_ticks = closing_in;
        state->target = input.target;
        state->still_at = input.target_feet;
        state->level_y = input.target_feet.y;
    }
    // A target in the air says nothing about the level it is on.
    if (input.target_grounded) state->level_y = input.target_feet.y;
    const KernelVec3 target{input.target_feet.x, state->level_y, input.target_feet.z};
    if (across(state->still_at, target) > kStillMeters) {
        state->still_at = target;
        state->still_ticks = 0;
        state->ground_cells = 0;
        state->retry_ticks = 0;
    } else {
        ++state->still_ticks;
    }
    if (state->retry_ticks > 0u) --state->retry_ticks;

    // 0: its target's level first, whatever else.
    if (std::fabs(state->level_y - input.position.y) > tuning.max_height_difference_meters) {
        if (state->phase != AgentOrbitPhase::kFollow) drop_loop(state);
        state->heading = walk_to(navigation, input.position, target, state);
        return state->heading;
    }

    if (state->phase != AgentOrbitPhase::kFollow) {
        float nearest = std::numeric_limits<float>::infinity();
        float furthest = 0.0f;
        for (const KernelVec3& point : state->loop) {
            const float distance = across(point, target);
            nearest = std::min(nearest, distance);
            furthest = std::max(furthest, distance);
        }
        // Standing where it stood when it was made it is as good as then.
        bool over = nearest < tuning.clear_meters || furthest > tuning.lose_meters;
        // Not getting anywhere: something is in the way.
        if (++state->progress_ticks >= kProgressTicks) {
            over = over || across(state->progress_at, input.position) < kProgressMeters;
            state->progress_ticks = 0;
        }
        if (state->progress_ticks == 0u || state->progress_ticks == 1u) {
            state->progress_at = input.position;
        }
        if (over) {
            drop_loop(state);
            state->retry_ticks = tuning.retry_ticks;
            state->ground_cells = 0;
        }
    }

    // 1, 2: a loop, once it has stood a while, by a way that keeps clear of it.
    if (state->phase == AgentOrbitPhase::kFollow && state->retry_ticks == 0u &&
        state->still_ticks > 0u) {
        if (state->ground.empty()) state->ground.resize(1u);
        const bool read = LoopSearch::read(
            tuning, navigation, state->still_at, kCellsPerTick, &state->ground_cells,
            &state->ground.front());
        if (read && state->still_ticks >= tuning.settle_ticks) {
            std::vector<KernelVec3> way;
            std::size_t entry = 0;
            LoopSearch search(
                tuning, navigation, input.position, state->still_at, &state->ground.front());
            if (search.find(&state->loop, &state->beside, &way, &entry)) {
                begin_entering(std::move(way), entry, state);
                state->turn_back_ticks = draw_between(
                    tuning.turn_back_min_ticks, tuning.turn_back_max_ticks, input.random >> 8);
            } else {
                state->loop.clear();
                state->retry_ticks = tuning.retry_ticks;
            }
            state->ground_cells = 0;
            state->ground.clear();
            state->ground.shrink_to_fit();
        }
    }

    if (state->phase == AgentOrbitPhase::kLoop &&
        across(state->loop[state->loop_index], input.position) > kOffLoopMeters) {
        // Thrown off it. A new search finds the way back on, or another loop.
        drop_loop(state);
        state->ground_cells = 0;
    }
    if (state->phase == AgentOrbitPhase::kEnter) {
        while (state->path_next < state->path.size() &&
               across(input.position, state->path[state->path_next]) <= kArrivalMeters) {
            ++state->path_next;
        }
        if (state->path_next < state->path.size()) {
            state->heading = unit_toward(input.position, state->path[state->path_next]);
            return state->heading;
        }
        // On it: the way round that carries on the way it came.
        state->phase = AgentOrbitPhase::kLoop;
        const std::size_t count = state->loop.size();
        const KernelVec2 along = unit_toward(
            state->loop[state->loop_index], state->loop[(state->loop_index + 4u) % count]);
        const float same = along.x * state->heading.x + along.y * state->heading.y;
        state->direction = same > 0.1f || (same >= -0.1f && (input.random & 1u) != 0u) ? 1 : -1;
        state->progress_ticks = 0;
    }
    // 3
    if (state->phase == AgentOrbitPhase::kLoop) {
        return walk_loop(tuning, input, state);
    }

    // 4, 5: keeping its distance, as fast as the target gets away and faster
    // the further behind it is.
    const float distance = across(input.position, target);
    const KernelVec2 toward = unit_toward(input.position, target);
    const float getting_away = std::max(
        0.0f, input.target_velocity.x * toward.x + input.target_velocity.z * toward.y);
    const float speed = std::min(
        input.move_speed_meters_per_second,
        getting_away + (distance - tuning.distance_meters) * 1.5f);
    if (speed < 0.5f) {
        return KernelVec2{0.0f, 0.0f};
    }
    state->heading = walk_to(navigation, input.position, target, state);
    return scaled(state->heading, speed, input.move_speed_meters_per_second);
}

}  // namespace network_example::game_server
