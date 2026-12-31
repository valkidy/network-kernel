#include "game_server/src/terrain/terrain_canopy_layout.h"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "game_server/src/terrain/terrain_canopy_geometry.h"
#include "game_server/src/terrain/terrain_zoning.h"

namespace network_example::game_server::terrain {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSampleCellM = 12.0;     // the crossing-check grid
constexpr double kSkipEndsM = 14.0;       // a road's ends may meet others (at its nodes)
// An entrance spiral climbs at most this many turns (user 2026-12-04: 4-5
// read as too many). Where the layer surface sits higher above an entrance's
// ground than that, it is lowered there and rises back at a fraction of the
// road grade cap, so the lowered surface stays within the cap.
constexpr double kEntranceTurnsMax = 3.0;
constexpr double kEntranceTurnsSlackM = 0.2;    // under the limit: the geometry rounds its rise per turn
constexpr std::int64_t kLowerSlopeShareQ16 = 39322;   // 60% of the road grade cap
constexpr double kRingRoomMarginTurns = 0.01;   // beyond a road's half width, each side of a spiral's sector

// Salts (module 8): 11/12 undulation (terrain_canopy.cc); here one per step.
enum Salt : std::uint32_t { kSpirals = 21, kEntrances = 22, kNodes = 23, kEdges = 24, kTips = 25, kDiscs = 26, kCurves = 27, kLinks = 28, kRamps = 29, kTrees = 30 };

double uni(ProgramRng& r, double lo, double hi) {
    return lo + (hi - lo) * static_cast<double>(r.next() >> 11) * 0x1.0p-53;
}
bool chance(ProgramRng& r, std::int32_t q16) { return static_cast<std::int64_t>(r.next() >> 48) < q16; }
double m(std::int64_t mm) { return static_cast<double>(mm) / 1000.0; }
std::int32_t mm(double metres) { return static_cast<std::int32_t>(std::llround(metres * 1000.0)); }

struct V2 { double x = 0, z = 0; };
double dist(V2 a, V2 b) { return std::hypot(a.x - b.x, a.z - b.z); }

// Road centre-line samples (x, y, z) in metres, for the crossing checks.
struct P3 { double x, y, z; };

class SampleGrid {
public:
    SampleGrid(double half_x, double half_z)
        : hx_(half_x), hz_(half_z), gx_(static_cast<int>(2 * half_x / kSampleCellM) + 1),
          gz_(static_cast<int>(2 * half_z / kSampleCellM) + 1), cells_(static_cast<std::size_t>(gx_) * gz_) {}
    void add(const std::vector<P3>& pts) {
        for (const P3& p : pts) cells_[key(cx(p.x), cz(p.z))].push_back(p);
    }
    template <typename F>
    bool any(double x, double z, double r, F&& pred) const {
        const int n = static_cast<int>(r / kSampleCellM) + 1, i0 = cx(x), j0 = cz(z);
        for (int j = std::max(0, j0 - n); j <= std::min(gz_ - 1, j0 + n); ++j)
            for (int i = std::max(0, i0 - n); i <= std::min(gx_ - 1, i0 + n); ++i)
                for (const P3& p : cells_[key(i, j)])
                    if ((p.x - x) * (p.x - x) + (p.z - z) * (p.z - z) <= r * r && pred(p)) return true;
        return false;
    }

private:
    int cx(double x) const { return std::clamp(static_cast<int>(std::floor((x + hx_) / kSampleCellM)), 0, gx_ - 1); }
    int cz(double z) const { return std::clamp(static_cast<int>(std::floor((z + hz_) / kSampleCellM)), 0, gz_ - 1); }
    std::size_t key(int i, int j) const { return static_cast<std::size_t>(j) * gx_ + i; }
    double hx_, hz_;
    int gx_, gz_;
    std::vector<std::vector<P3>> cells_;
};

class Builder {
public:
    Builder(const CanopyField& f, const CanopyParams& p, std::int32_t seed, CanopyLayout* out)
        : f_(f), p_(p), seed_(seed), L_(*out), grid_(m(f.half_x_mm), m(f.half_z_mm)) {}

    bool run(const CanopyAsk& ask, std::string* error);

private:
    ProgramRng rng(Salt s) const { return ProgramRng(program_rng_seed(seed_, kModuleCanopy, s)); }
    double depth(double x, double z) const { return m(f_.depth(mm(x), mm(z))); }
    double gnd(double x, double z) const { return m(f_.ground(mm(x), mm(z))); }
    double layer_y(int layer, double x, double z) const { return m(surface_y(layer, mm(x), mm(z))); }
    // A layer's surface as the layout builds it: the field's, lowered near
    // entrances whose spiral would climb more than kEntranceTurnsMax turns.
    std::int32_t surface_y(int layer, std::int64_t x_mm, std::int64_t z_mm) const;
    void lower_entrances(const std::vector<V2>& entrances);
    double lower_slope() const { return (static_cast<std::int64_t>(p_.road_grade_cap_q16) * kLowerSlopeShareQ16 >> 16) / 65536.0; }
    bool room(int layer, double x, double z) const { return f_.room(layer, mm(x), mm(z), p_); }
    V2 at(std::int32_t k) const { return {m(L_.nodes[k].x_mm), m(L_.nodes[k].z_mm)}; }
    // Gaps in height are set for a 1 m deck; a deeper underside adds to them,
    // so the room under a road stays what it was.
    double deck_extra() const { return std::max(0.0, m(p_.deck_mm) - 1.0); }
    double ring() const { return m(p_.trunk_radius_mm) + m(p_.ring_band_mm); }
    // More than r from every keep-out box (field.keep_out) and kept path.
    bool off_stamps(double x, double z, double r) const {
        for (const CanopyKeepOut& k : f_.keep_out) {
            const double dx = std::max({m(k.x0_mm) - x, 0.0, x - m(k.x1_mm)}), dz = std::max({m(k.z0_mm) - z, 0.0, z - m(k.z1_mm)});
            if (dx * dx + dz * dz <= r * r) return false;
        }
        return off_paths(x, z, r);
    }
    // More than r clear of every path a layout group keeps open.
    bool off_paths(double x, double z, double r) const {
        if (f_.tree_plan == nullptr) return true;
        const double keep = r + f_.tree_plan->path_half_width_m;
        for (const CanopyTreePlan::Path& p : f_.tree_plan->paths) {
            const double dx = p.to.x - p.from.x, dz = p.to.z - p.from.z, length2 = dx * dx + dz * dz;
            const double t = length2 > 0.0 ? std::clamp(((x - p.from.x) * dx + (z - p.from.z) * dz) / length2, 0.0, 1.0) : 0.0;
            if (std::hypot(x - p.from.x - t * dx, z - p.from.z - t * dz) <= keep) return false;
        }
        return true;
    }
    // An anchor's ground footprint: its spiral ring, or its trunk's flare.
    double anchor_reach() const { return std::max(ring(), m(p_.trunk_radius_mm) * p_.flare_q16 / 65536.0); }

    std::vector<V2> darts(ProgramRng& r, int count, int tries, double spacing, const std::vector<V2>& existing,
        const auto& ok) const;
    void anchors(const CanopyAsk& ask);
    void networks();
    // Whether a road leaving node k in direction ang (radians) still leaves
    // its ring room for the sector a spiral needs there (ring_need_turns).
    bool ring_room(std::int32_t k, double ang) const;
    double ring_need_turns(std::int32_t k) const;
    void dead_ends();
    void discs();
    void road_curves();
    void links();
    void ground_ramps();
    void reach_and_edge();
    void trees();
    bool clear(double x, double z, double r, std::int32_t ignore_disc) const;

    // Curves and checks.
    void set_curve(CanopyRoad* road, V2 p0, V2 p3, double bend) const;
    std::vector<P3> dense(const CanopyRoad& road) const;
    bool vertical_ok(const std::vector<P3>& pts, double gap) const;
    bool clear_of_anchors(const std::vector<P3>& pts) const;
    std::vector<std::uint8_t> reach() const;
    void add_road(const CanopyRoad& road) {
        L_.roads.push_back(road);
        road_pts_.push_back(dense(road));
        grid_.add(road_pts_.back());
    }

    const CanopyField& f_;
    const CanopyParams& p_;
    const std::int32_t seed_;
    CanopyLayout& L_;
    SampleGrid grid_;
    // Per lowered entrance: where, and the follow height there; the follow
    // anywhere is at most the lowest of these plus the lowering slope times
    // the distance.
    struct Lowering { double x, z, follow_mm; };
    std::vector<Lowering> lowered_;
    std::vector<std::pair<std::int32_t, std::int32_t>> edges_;   // same-layer node pairs
    std::vector<std::vector<double>> ring_dirs_;                 // per node: directions of its roads (anchors' rings)
    std::vector<std::int32_t> deg_;
    std::vector<std::int32_t> anchor_node_[2];                   // per anchor: its node on layer 1 / 2 (-1: none)
    std::vector<V2> ramp_feet_;
    std::vector<std::vector<P3>> road_pts_;   // per road, as checked
};

std::vector<V2> Builder::darts(ProgramRng& r, int count, int tries, double spacing, const std::vector<V2>& existing,
    const auto& ok) const {
    std::vector<V2> out;
    const double hx = m(f_.half_x_mm), hz = m(f_.half_z_mm);
    for (int t = 0; t < tries && static_cast<int>(out.size()) < count; ++t) {
        const V2 q{m(mm(uni(r, -hx, hx))), m(mm(uni(r, -hz, hz)))};
        if (!ok(q)) continue;
        bool far = true;
        for (const V2& a : existing) far = far && dist(q, a) >= spacing;
        for (const V2& a : out) far = far && dist(q, a) >= spacing;
        if (far) out.push_back(q);
    }
    return out;
}

// Step 5: layer spirals deep in layer 2's room, then entrance spirals along the
// forest's edge, each as far as it can be from the others (farthest point).
void Builder::anchors(const CanopyAsk& ask) {
    ProgramRng rs = rng(kSpirals);
    const double sp_depth = m(ask.spiral_depth_mm);
    const std::vector<V2> spirals = f_.layer1_only ? std::vector<V2>{}
        : darts(rs, ask.layer_spirals, 20000, m(ask.spiral_gap_mm), {},
              [&](V2 q) { return depth(q.x, q.z) >= sp_depth && room(2, q.x, q.z) && off_stamps(q.x, q.z, anchor_reach()); });
    ProgramRng re = rng(kEntrances);
    const double lo = m(p_.entrance_depth_min_mm), hi = m(p_.entrance_depth_max_mm);
    const std::vector<V2> pool = darts(re, 400, 20000, 20.0, {}, [&](V2 q) {
        const double d = depth(q.x, q.z);
        if (d < lo || d > hi || !off_stamps(q.x, q.z, anchor_reach())) return false;
        for (const V2& s : spirals)
            if (dist(q, s) < 70.0) return false;
        return true;
    });
    const int want = std::max(2, static_cast<int>(std::lround(ask.entrances * L_.area_factor_q16 / 65536.0)));
    std::vector<V2> entrances;
    for (int e = 0; e < want && !pool.empty(); ++e) {
        std::size_t best = 0;
        double best_d = -1e18;
        for (std::size_t k = 0; k < pool.size(); ++k) {
            double d = 1e9 - pool[k].x;   // the first: the westmost
            for (const V2& c : entrances) d = std::min(d, dist(pool[k], c));
            if (d > best_d) { best_d = d; best = k; }
        }
        if (best_d <= 0) break;   // the pool is used up
        entrances.push_back(pool[best]);
    }
    for (const V2& s : spirals) L_.anchors.push_back({mm(s.x), mm(s.z), 1, 2});
    for (const V2& e : entrances) L_.anchors.push_back({mm(e.x), mm(e.z), 0, 1});
    L_.layer_spirals = static_cast<std::int32_t>(spirals.size());
    L_.entrances = static_cast<std::int32_t>(entrances.size());
    lower_entrances(entrances);
}

// The layers follow the ground's envelope, which hills outside the forest lift
// near its edge, where the entrances are: an entrance climbed 27-44 m, up to
// 4.2 turns (issue_20261204_043043). Each entrance whose layer 1 is more than
// kEntranceTurnsMax turns above the lowest ground under its spiral gets the
// surface lowered to that height at its centre, in a cone that rises at the
// lowering slope (a min of two surfaces within the grade cap stays within it).
// The cone is kept off the forest's ground, so layer 1 stays a layer height
// over it (the giant clearance: 21 m under the old 1 m slabs, 18 m under the
// half tubes); where forest hills stop the cone, the
// entrance stays higher (entrances_over_turns). Measured 2026-12-04 on 13
// level_forest_648 seeds: 103 of 107 entrances over 3 turns -> none (2.55-
// 2.99), every map accepted at the first attempt.
void Builder::lower_entrances(const std::vector<V2>& entrances) {
    lowered_.clear();
    L_.entrances_over_turns = 0;
    const double rm = (2.0 * m(p_.trunk_radius_mm) + m(p_.ring_band_mm)) / 2.0;
    const double rise_per_turn = (p_.spiral_grade_q16 / 65536.0) * 2.0 * kPi * rm;
    const double rise_most = kEntranceTurnsMax * rise_per_turn - kEntranceTurnsSlackM;
    const double slope = lower_slope(), cell = m(kCanopyCellMm);
    for (const V2& e : entrances) {
        double ground = 1e18;
        for (int k = 0; k < 32; ++k) ground = std::min(ground, gnd(e.x + rm * std::cos(k * kPi / 16), e.z + rm * std::sin(k * kPi / 16)));
        const double over = m(f_.layer_y(1, mm(e.x), mm(e.z), p_)) - ground - rise_most;
        if (over <= 0) continue;
        const double follow = m(f_.follow(mm(e.x), mm(e.z)));
        double bottom = follow - over;
        // The cone lies under the follow surface only within over / slope (the
        // follow is no steeper than the cap); keep it on or over the forest's
        // ground there (outside, where nothing is built, hills may rise through).
        const double reach = over / slope + cell;
        const std::int32_t i0 = std::max(0, static_cast<std::int32_t>(std::floor((e.x - reach + m(f_.half_x_mm)) / cell)));
        const std::int32_t i1 = std::min(f_.nx - 1, static_cast<std::int32_t>(std::ceil((e.x + reach + m(f_.half_x_mm)) / cell)));
        const std::int32_t j0 = std::max(0, static_cast<std::int32_t>(std::floor((e.z - reach + m(f_.half_z_mm)) / cell)));
        const std::int32_t j1 = std::min(f_.nz - 1, static_cast<std::int32_t>(std::ceil((e.z + reach + m(f_.half_z_mm)) / cell)));
        for (std::int32_t j = j0; j <= j1; ++j)
            for (std::int32_t i = i0; i <= i1; ++i) {
                const double d = std::hypot(i * cell - m(f_.half_x_mm) - e.x, j * cell - m(f_.half_z_mm) - e.z);
                if (d <= reach && f_.depth_mm[f_.at(i, j)] > 0) bottom = std::max(bottom, m(f_.ground_mm[f_.at(i, j)]) - slope * d);
            }
        if (bottom >= follow) {
            ++L_.entrances_over_turns;
            continue;
        }
        if (follow - bottom < over) ++L_.entrances_over_turns;
        lowered_.push_back({e.x, e.z, bottom * 1000.0});
    }
    L_.entrances_lowered = static_cast<std::int32_t>(lowered_.size());
}

std::int32_t Builder::surface_y(int layer, std::int64_t x_mm, std::int64_t z_mm) const {
    const std::int64_t follow = f_.follow(x_mm, z_mm);
    if (lowered_.empty()) return f_.layer_y_over(layer, x_mm, z_mm, follow, p_);
    const double slope = lower_slope();
    double cone = 1e18;
    for (const Lowering& l : lowered_) cone = std::min(cone, l.follow_mm + slope * 1000.0 * std::hypot(m(x_mm) - l.x, m(z_mm) - l.z));
    return f_.layer_y_over(layer, x_mm, z_mm, std::min<std::int64_t>(follow, std::llround(cone)), p_);
}

// A spiral's rings keep one sector free of roads: the mouth cut out of its
// upper ring, and on a layer spiral's lower ring the stretch it climbs too low
// over to join (canopy_spiral_mouth_q24); a road meeting the ring covers about
// half its width either side, plus a margin. Four layer-2 roads on one upper ring left its widest gap at 0.339
// turn against a 0.377 turn mouth: a road met the ring inside the mouth and
// the node beyond it was cut off (2026-12-04).
double Builder::ring_need_turns(std::int32_t k) const {
    const CanopyNode& n = L_.nodes[static_cast<std::size_t>(k)];
    if (n.kind != CanopyNodeKind::kAnchor) return 0.0;
    const CanopyAnchor& an = L_.anchors[static_cast<std::size_t>(n.anchor)];
    if (n.layer != an.high && (n.layer != an.low || an.low == 0)) return 0.0;
    const double sector = static_cast<double>(canopy_spiral_mouth_q24(p_)) / (1 << 24);
    const double half_road = std::asin(std::min(1.0, m(p_.road_width_mm) / 2.0 / (ring() - 0.5))) / (2.0 * kPi);
    return sector + 2.0 * (half_road + kRingRoomMarginTurns);
}

bool Builder::ring_room(std::int32_t k, double ang) const {
    const double need = ring_need_turns(k);
    if (need <= 0.0) return true;
    std::vector<double> t;
    for (const double a : ring_dirs_[static_cast<std::size_t>(k)]) t.push_back(a / (2.0 * kPi) - std::floor(a / (2.0 * kPi)));
    t.push_back(ang / (2.0 * kPi) - std::floor(ang / (2.0 * kPi)));
    std::sort(t.begin(), t.end());
    double widest = t.front() + 1.0 - t.back();
    for (std::size_t i = 1; i < t.size(); ++i) widest = std::max(widest, t[i] - t[i - 1]);
    return widest >= need;
}

// Step 6: anchors + Poisson nodes per layer, a Gabriel graph whose edges do not
// pass an anchor trunk they do not end at, its minimum spanning tree plus a
// share of the rest.
void Builder::networks() {
    ProgramRng rn = rng(kNodes);
    anchor_node_[0].assign(L_.anchors.size(), -1);
    anchor_node_[1].assign(L_.anchors.size(), -1);
    for (int layer = 1; layer <= 2; ++layer) {
        std::vector<V2> pts;
        for (std::size_t a = 0; a < L_.anchors.size(); ++a) {
            const CanopyAnchor& an = L_.anchors[a];
            if (an.low != layer && an.high != layer) continue;
            anchor_node_[layer - 1][a] = static_cast<std::int32_t>(L_.nodes.size());
            L_.nodes.push_back({an.x_mm, an.z_mm, static_cast<std::uint8_t>(layer), CanopyNodeKind::kAnchor, static_cast<std::int32_t>(a), 0});
            pts.push_back({m(an.x_mm), m(an.z_mm)});
        }
        const double spacing = m(layer == 1 ? p_.node_spacing1_mm : p_.node_spacing2_mm);
        for (const V2& q : darts(rn, 1 << 30, 30000, spacing, pts, [&](V2 c) { return room(layer, c.x, c.z); }))
            L_.nodes.push_back({mm(q.x), mm(q.z), static_cast<std::uint8_t>(layer), CanopyNodeKind::kNode, -1, 0});
    }
    ring_dirs_.assign(L_.nodes.size(), {});
    ProgramRng rx = rng(kEdges);
    const double max_edge = m(p_.max_edge_mm), keep_off = ring() + m(p_.crossing_gap_mm);
    for (int layer = 1; layer <= 2; ++layer) {
        std::vector<std::int32_t> ks;
        for (std::size_t k = 0; k < L_.nodes.size(); ++k)
            if (L_.nodes[k].layer == layer) ks.push_back(static_cast<std::int32_t>(k));
        struct Cand { double d; std::int32_t a, b; };
        std::vector<Cand> cand;
        for (std::size_t i = 0; i < ks.size(); ++i)
            for (std::size_t j = i + 1; j < ks.size(); ++j) {
                const std::int32_t a = ks[i], b = ks[j];
                const V2 pa = at(a), pb = at(b);
                const double d = dist(pa, pb);
                if (d > max_edge) continue;
                const V2 mid{(pa.x + pb.x) / 2, (pa.z + pb.z) / 2};
                bool ok = true;
                for (const std::int32_t c : ks) {
                    if (c == a || c == b) continue;
                    const V2 pc = at(c);
                    if (dist(pc, mid) < d / 2) { ok = false; break; }   // not Gabriel
                    if (L_.nodes[c].kind != CanopyNodeKind::kAnchor) continue;
                    const double along = (pc.x - pa.x) * (pb.x - pa.x) + (pc.z - pa.z) * (pb.z - pa.z);
                    const double off = std::abs((pb.x - pa.x) * (pa.z - pc.z) - (pa.x - pc.x) * (pb.z - pa.z)) / d;
                    if (along > 0 && along < d * d && off < keep_off) { ok = false; break; }
                }
                if (ok) cand.push_back({d, a, b});
            }
        std::stable_sort(cand.begin(), cand.end(), [](const Cand& x, const Cand& y) { return x.d < y.d; });
        std::vector<std::int32_t> par(L_.nodes.size());
        std::iota(par.begin(), par.end(), 0);
        auto find = [&](std::int32_t k) {
            while (par[k] != k) k = par[k] = par[par[k]];
            return k;
        };
        const auto add = [&](const Cand& c, double ab) {
            edges_.push_back({c.a, c.b});
            ring_dirs_[static_cast<std::size_t>(c.a)].push_back(ab);
            ring_dirs_[static_cast<std::size_t>(c.b)].push_back(ab + kPi);
        };
        // A road that would crowd a spiral's mouth waits; it goes in after all
        // the others only if nothing else joins its two ends.
        std::vector<std::pair<Cand, double>> crowding;
        for (const Cand& c : cand) {
            const double ab = std::atan2(at(c.b).z - at(c.a).z, at(c.b).x - at(c.a).x);
            if (!ring_room(c.a, ab) || !ring_room(c.b, ab + kPi)) {
                crowding.push_back({c, ab});
                continue;
            }
            if (find(c.a) != find(c.b)) {
                par[find(c.a)] = find(c.b);
            } else if (!chance(rx, p_.extra_edge_q16)) {
                continue;
            }
            add(c, ab);
        }
        for (const auto& [c, ab] : crowding) {
            if (find(c.a) == find(c.b)) continue;
            par[find(c.a)] = find(c.b);
            add(c, ab);
        }
    }
    deg_.assign(L_.nodes.size(), 0);
    for (const auto& [a, b] : edges_) { ++deg_[a]; ++deg_[b]; }
}

// Step 7: a share of the plain nodes grows a short branch, away from its neighbours.
void Builder::dead_ends() {
    ProgramRng r = rng(kTips);
    const std::size_t n0 = L_.nodes.size();
    for (std::size_t k = 0; k < n0; ++k) {
        if (L_.nodes[k].kind != CanopyNodeKind::kNode || !chance(r, p_.dead_end_q16)) continue;
        const int layer = L_.nodes[k].layer;
        const V2 pk = at(static_cast<std::int32_t>(k));
        double sx = 0, sz = 0;
        bool any = false;
        for (const auto& [a, b] : edges_) {
            if (a != static_cast<std::int32_t>(k) && b != static_cast<std::int32_t>(k)) continue;
            const V2 o = at(a == static_cast<std::int32_t>(k) ? b : a);
            sx += pk.x - o.x;
            sz += pk.z - o.z;
            any = true;
        }
        const double away = any ? std::atan2(sz, sx) : uni(r, 0, 6.3);
        const double ang = away + uni(r, -0.6, 0.6), ln = uni(r, m(p_.dead_end_min_mm), m(p_.dead_end_max_mm));
        const V2 t{m(mm(pk.x + ln * std::cos(ang))), m(mm(pk.z + ln * std::sin(ang)))};
        if (!room(layer, t.x, t.z)) continue;
        bool crowded = false;
        for (std::size_t o = 0; o < L_.nodes.size() && !crowded; ++o)
            crowded = L_.nodes[o].layer == layer && dist(t, at(static_cast<std::int32_t>(o))) < 25.0;
        if (crowded) continue;
        const std::int32_t tip = static_cast<std::int32_t>(L_.nodes.size());
        L_.nodes.push_back({mm(t.x), mm(t.z), static_cast<std::uint8_t>(layer), CanopyNodeKind::kTip, -1, 0});
        edges_.push_back({static_cast<std::int32_t>(k), tip});
        ++deg_[k];
        deg_.push_back(1);
    }
}

// Step 8: discs at junctions of three or more roads, spread apart.
void Builder::discs() {
    ProgramRng r = rng(kDiscs);
    std::vector<std::pair<double, std::int32_t>> order;
    for (std::size_t k = 0; k < L_.nodes.size(); ++k) order.push_back({-deg_[k] - uni(r, 0, 1), static_cast<std::int32_t>(k)});
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::int32_t> made;
    for (const auto& [key, k] : order) {
        if (static_cast<std::int32_t>(made.size()) >= p_.disc_count_max) break;
        if (L_.nodes[k].kind != CanopyNodeKind::kNode || deg_[k] < 3) continue;
        bool near = false;
        for (const std::int32_t d : made) near = near || dist(at(k), at(d)) < m(p_.disc_gap_mm);
        if (near) continue;
        L_.nodes[k].kind = CanopyNodeKind::kDisc;
        made.push_back(k);
    }
    for (const std::int32_t d : made) L_.nodes[d].disc_radius_mm = mm(uni(r, m(p_.disc_min_mm), m(p_.disc_max_mm)));
}

void Builder::set_curve(CanopyRoad* road, V2 p0, V2 p3, double bend) const {
    const double dx = p3.x - p0.x, dz = p3.z - p0.z, ln = std::hypot(dx, dz);
    const double ux = dx / ln, uz = dz / ln, nx = -uz, nz = ux;
    const V2 c[4] = {p0, {p0.x + ux * ln / 3 + nx * bend, p0.z + uz * ln / 3 + nz * bend},
        {p0.x + ux * 2 * ln / 3 + nx * bend, p0.z + uz * 2 * ln / 3 + nz * bend}, p3};
    for (int i = 0; i < 4; ++i) {
        road->ctrl_mm[i][0] = mm(c[i].x);
        road->ctrl_mm[i][1] = mm(c[i].z);
    }
}

std::vector<P3> Builder::dense(const CanopyRoad& road) const {
    double x0, z0, x1, z1;
    canopy_road_point(road, 0, &x0, &z0);
    canopy_road_point(road, 1, &x1, &z1);
    const int n = std::max(8, static_cast<int>(std::hypot(x1 - x0, z1 - z0) / 2500.0));
    std::vector<P3> out;
    out.reserve(n + 1);
    for (int i = 0; i <= n; ++i) {
        const double t = static_cast<double>(i) / n;
        double x, z;
        canopy_road_point(road, t, &x, &z);
        out.push_back({x / 1000.0, canopy_road_y(road, t) / 1000.0, z / 1000.0});
    }
    return out;
}

// Where two roads cross in plan, one passes at least `gap` above the other.
bool Builder::vertical_ok(const std::vector<P3>& pts, double gap) const {
    std::vector<double> acc(pts.size(), 0.0);
    for (std::size_t i = 1; i < pts.size(); ++i) acc[i] = acc[i - 1] + std::hypot(pts[i].x - pts[i - 1].x, pts[i].z - pts[i - 1].z);
    const double total = acc.back(), r = m(p_.road_width_mm) + 1.0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (acc[i] < kSkipEndsM || acc[i] > total - kSkipEndsM) continue;
        const double y = pts[i].y;
        if (grid_.any(pts[i].x, pts[i].z, r, [&](const P3& q) { return std::abs(q.y - y) < gap; })) return false;
    }
    return true;
}

bool Builder::clear_of_anchors(const std::vector<P3>& pts) const {
    const double keep = ring() + m(p_.crossing_gap_mm);
    for (const P3& q : pts)
        for (const CanopyAnchor& a : L_.anchors)
            if (std::hypot(q.x - m(a.x_mm), q.z - m(a.z_mm)) < keep) return false;
    return true;
}

// Each layer road: a gentle bend in plan, ends trimmed to an anchor's ring,
// heights from its layer's surface.
void Builder::road_curves() {
    ProgramRng r = rng(kCurves);
    const double trim = ring() - 0.5;
    auto end = [&](std::int32_t k, V2 toward) {
        const V2 p = at(k);
        if (L_.nodes[k].kind != CanopyNodeKind::kAnchor) return p;
        const double a = std::atan2(toward.z - p.z, toward.x - p.x);
        return V2{p.x + trim * std::cos(a), p.z + trim * std::sin(a)};
    };
    for (const auto& [a, b] : edges_) {
        CanopyRoad road;
        road.kind = CanopyRoadKind::kRoad;
        road.layer = L_.nodes[a].layer;
        road.from = a;
        road.to = b;
        set_curve(&road, end(a, at(b)), end(b, at(a)), uni(r, -0.12, 0.12) * dist(at(a), at(b)));
        for (int i = 0; i < kCanopyRoadSamples; ++i) {
            double x, z;
            canopy_road_point(road, static_cast<double>(i) / (kCanopyRoadSamples - 1), &x, &z);
            road.y_mm[i] = surface_y(road.layer, std::llround(x), std::llround(z));
        }
        add_road(road);
    }
}

std::vector<std::uint8_t> Builder::reach() const {
    const std::size_t n = L_.nodes.size(), ground = n;
    std::vector<std::vector<std::int32_t>> adj(n + 1);
    auto tie = [&](std::size_t a, std::size_t b) {
        adj[a].push_back(static_cast<std::int32_t>(b));
        adj[b].push_back(static_cast<std::int32_t>(a));
    };
    for (const CanopyRoad& r : L_.roads) tie(static_cast<std::size_t>(r.from), r.to < 0 ? ground : static_cast<std::size_t>(r.to));
    for (std::size_t a = 0; a < L_.anchors.size(); ++a) {
        const std::int32_t n1 = anchor_node_[0][a], n2 = anchor_node_[1][a];
        if (L_.anchors[a].low == 0 && n1 >= 0) tie(ground, static_cast<std::size_t>(n1));
        if (L_.anchors[a].low == 1 && n1 >= 0 && n2 >= 0) tie(static_cast<std::size_t>(n1), static_cast<std::size_t>(n2));
    }
    std::vector<std::uint8_t> seen(n + 1, 0);
    std::vector<std::size_t> st{ground};
    seen[ground] = 1;
    while (!st.empty()) {
        const std::size_t u = st.back();
        st.pop_back();
        for (const std::int32_t v : adj[u])
            if (!seen[static_cast<std::size_t>(v)]) { seen[static_cast<std::size_t>(v)] = 1; st.push_back(static_cast<std::size_t>(v)); }
    }
    return seen;
}

// Step 9a: layer 2 -> layer 1 links; the first one joins a stranded piece of layer 2 when there is one.
void Builder::links() {
    ProgramRng r = rng(kLinks);
    const double grade = p_.link_grade_q16 / 65536.0, need = m(p_.layer2_mm - p_.layer1_mm) / grade;
    struct Cand { double key; std::int32_t a, b; };
    std::vector<Cand> cands;
    auto plain = [&](std::int32_t k) { return L_.nodes[k].kind == CanopyNodeKind::kNode || L_.nodes[k].kind == CanopyNodeKind::kTip; };
    for (std::size_t a = 0; a < L_.nodes.size(); ++a) {
        if (L_.nodes[a].layer != 2 || !plain(static_cast<std::int32_t>(a))) continue;
        for (std::size_t b = 0; b < L_.nodes.size(); ++b) {
            if (L_.nodes[b].layer != 1 || !plain(static_cast<std::int32_t>(b))) continue;
            const double d = dist(at(static_cast<std::int32_t>(a)), at(static_cast<std::int32_t>(b)));
            if (d >= need * 1.05 && d <= need * 1.7) cands.push_back({uni(r, 0, 1), static_cast<std::int32_t>(a), static_cast<std::int32_t>(b)});
        }
    }
    std::stable_sort(cands.begin(), cands.end(), [](const Cand& x, const Cand& y) { return x.key < y.key; });
    for (const Cand& c : cands) {
        if (L_.links >= L_.links_wanted) break;
        if (L_.links == 0 && cands.size() > 5) {
            const std::vector<std::uint8_t> seen = reach();
            if (seen[static_cast<std::size_t>(c.a)]) {
                bool stranded = false;
                for (const Cand& o : cands) stranded = stranded || !seen[static_cast<std::size_t>(o.a)];
                if (stranded) continue;
            }
        }
        CanopyRoad road;
        road.kind = CanopyRoadKind::kLink;
        road.layer = 2;
        road.from = c.a;
        road.to = c.b;
        set_curve(&road, at(c.a), at(c.b), uni(r, -0.1, 0.1) * dist(at(c.a), at(c.b)));
        const std::int32_t ya = surface_y(2, L_.nodes[c.a].x_mm, L_.nodes[c.a].z_mm);
        const std::int32_t yb = surface_y(1, L_.nodes[c.b].x_mm, L_.nodes[c.b].z_mm);
        for (int i = 0; i < kCanopyRoadSamples; ++i)
            road.y_mm[i] = static_cast<std::int32_t>(ya + std::llround(static_cast<double>(yb - ya) * i / (kCanopyRoadSamples - 1)));
        const std::vector<P3> pts = dense(road);
        if (!clear_of_anchors(pts) || !vertical_ok(pts, m(p_.crossing_gap_mm) + deck_extra())) continue;
        add_road(road);
        ++L_.links;
    }
}

// Step 9b: ground ramps inside the forest, from shallow layer-1 nodes, spread
// apart; each checked for its real grade and for not digging into a hill.
void Builder::ground_ramps() {
    ProgramRng r = rng(kRamps);
    const double grade = p_.ramp_grade_q16 / 65536.0, need = m(p_.layer1_mm) / grade;
    std::vector<std::int32_t> order;
    for (std::size_t k = 0; k < L_.nodes.size(); ++k)
        if (L_.nodes[k].layer == 1) order.push_back(static_cast<std::int32_t>(k));
    std::stable_sort(order.begin(), order.end(), [&](std::int32_t a, std::int32_t b) {
        return f_.depth(L_.nodes[a].x_mm, L_.nodes[a].z_mm) < f_.depth(L_.nodes[b].x_mm, L_.nodes[b].z_mm);
    });
    for (const std::int32_t b : order) {
        if (L_.ground_ramps >= L_.ramps_wanted) break;
        const CanopyNodeKind kd = L_.nodes[b].kind;
        const V2 pb = at(b);
        if ((kd != CanopyNodeKind::kNode && kd != CanopyNodeKind::kTip) || depth(pb.x, pb.z) > 90.0) continue;
        bool close = false;
        for (const V2& g : ramp_feet_) close = close || dist(pb, g) < 150.0;
        if (close) continue;
        double sx = 0, sz = 0;
        bool any = false;
        for (const auto& [a, o] : edges_) {
            if (a != b && o != b) continue;
            const V2 q = at(a == b ? o : a);
            sx += pb.x - q.x;
            sz += pb.z - q.z;
            any = true;
        }
        const double away = any ? std::atan2(sz, sx) : 0.0;
        const std::int32_t yb = surface_y(1, L_.nodes[b].x_mm, L_.nodes[b].z_mm);
        for (int tries = 0; tries < 12; ++tries) {
            const double ang = away + uni(r, -1.0, 1.0), fac = uni(r, 1.05, 1.3);
            double ln = need * fac;
            for (int k = 0; k < 3; ++k) {
                const V2 g{pb.x + ln * std::cos(ang), pb.z + ln * std::sin(ang)};
                ln = std::max(20.0, (m(yb) - gnd(g.x, g.z)) / grade * fac);
            }
            const V2 g{m(mm(pb.x + ln * std::cos(ang))), m(mm(pb.z + ln * std::sin(ang)))};
            if (depth(g.x, g.z) < 10.0) continue;   // the foot stays inside the forest
            CanopyRoad road;
            road.kind = CanopyRoadKind::kGroundRamp;
            road.layer = 1;
            road.from = b;
            road.to = -1;
            set_curve(&road, pb, g, uni(r, -0.15, 0.15) * ln);
            const std::int32_t yg = f_.ground(mm(g.x), mm(g.z));
            for (int i = 0; i < kCanopyRoadSamples; ++i)
                road.y_mm[i] = static_cast<std::int32_t>(yb + std::llround(static_cast<double>(yg - yb) * i / (kCanopyRoadSamples - 1)));
            const std::vector<P3> pts = dense(road);
            const std::size_t upper = static_cast<std::size_t>((pts.size() - 1) * 0.9);
            bool digs = false;
            for (std::size_t i = 0; i < upper && !digs; ++i) digs = pts[i].y < gnd(pts[i].x, pts[i].z) + 0.5;
            if (digs) continue;
            // Low over the ground (its surface under 10 m, so under 6 m of
            // headroom below the middle of a 4 m deep road): off the stamps.
            bool over_stamp = false;
            for (std::size_t i = 0; i < pts.size() && !over_stamp; ++i)
                over_stamp = pts[i].y - gnd(pts[i].x, pts[i].z) < 10.0 && !off_stamps(pts[i].x, pts[i].z, m(p_.road_width_mm) / 2);
            if (over_stamp) continue;
            double len = 0;
            for (std::size_t i = 1; i < pts.size(); ++i) len += std::hypot(pts[i].x - pts[i - 1].x, pts[i].z - pts[i - 1].z);
            const double drop = m(yb - yg);
            if (drop / std::max(1.0, len) > grade * 1.1 || drop < 5.0) continue;
            if (!clear_of_anchors(pts) || !vertical_ok(pts, m(p_.ramp_crossing_gap_mm) + deck_extra())) continue;
            add_road(road);
            ramp_feet_.push_back(g);
            ++L_.ground_ramps;
            break;
        }
    }
}

// Step 11's input: what the ground reaches, and how far the forest's edge is
// from the nearest way up (entrance spirals and ramp feet).
void Builder::reach_and_edge() {
    const std::vector<std::uint8_t> seen = reach();
    std::vector<std::int32_t> pieces;
    for (std::size_t k = 0; k < L_.nodes.size(); ++k) {
        if (seen[k]) continue;
        if (L_.nodes[k].layer == 1) {
            ++L_.unreachable_layer1;
        } else {
            ++L_.unreachable_layer2;
            const std::int32_t pc = f_.piece[f_.cell(L_.nodes[k].x_mm, L_.nodes[k].z_mm)];
            if (pc >= 0 && std::find(pieces.begin(), pieces.end(), pc) == pieces.end()) pieces.push_back(pc);
        }
    }
    std::sort(pieces.begin(), pieces.end());
    L_.unreachable_pieces = pieces;
    std::vector<V2> ways = ramp_feet_;
    for (const CanopyAnchor& a : L_.anchors)
        if (a.low == 0) ways.push_back({m(a.x_mm), m(a.z_mm)});
    std::vector<double> d;
    for (std::int32_t j = 0; j < f_.nz; ++j)
        for (std::int32_t i = 0; i < f_.nx; ++i) {
            if (f_.depth_mm[f_.at(i, j)] <= 0) continue;
            bool edge = i == 0 || j == 0 || i + 1 == f_.nx || j + 1 == f_.nz;
            if (!edge)
                edge = f_.depth_mm[f_.at(i + 1, j)] <= 0 || f_.depth_mm[f_.at(i - 1, j)] <= 0 || f_.depth_mm[f_.at(i, j + 1)] <= 0 ||
                    f_.depth_mm[f_.at(i, j - 1)] <= 0;
            if (!edge) continue;
            const V2 q{m(static_cast<std::int64_t>(i) * kCanopyCellMm - f_.half_x_mm), m(static_cast<std::int64_t>(j) * kCanopyCellMm - f_.half_z_mm)};
            double best = 1e18;
            for (const V2& w : ways) best = std::min(best, dist(q, w));
            d.push_back(best);
        }
    if (d.empty() || ways.empty()) return;
    std::sort(d.begin(), d.end());
    L_.edge_median_mm = mm(d[d.size() / 2]);
    L_.edge_max_mm = mm(d.back());
}

// Step 12: trunks from the ground through every layer -- supports under every
// hanging road, supports at disc rims, then density trees -- each clear of
// every layer's roads and discs and of the other trunks' flared bases.
bool Builder::clear(double x, double z, double r, std::int32_t ignore_disc) const {
    if (depth(x, z) < r + 2) return false;
    if (!off_stamps(x, z, r * p_.flare_q16 / 65536.0)) return false;   // the flare stays off the stamps
    if (grid_.any(x, z, r + m(p_.road_width_mm) / 2 + 1.5, [](const P3&) { return true; })) return false;
    const double flare = p_.flare_q16 / 65536.0, gap = m(p_.base_gap_mm);
    for (const CanopyTrunk& t : L_.trunks)
        if (std::hypot(x - m(t.x_mm), z - m(t.z_mm)) < flare * (r + m(t.radius_mm)) + gap) return false;
    for (std::size_t d = 0; d < L_.nodes.size(); ++d) {
        if (L_.nodes[d].kind != CanopyNodeKind::kDisc || static_cast<std::int32_t>(d) == ignore_disc) continue;
        if (dist({x, z}, at(static_cast<std::int32_t>(d))) < m(L_.nodes[d].disc_radius_mm) + r + 2) return false;
    }
    return true;
}

// Even-odd rule: any simple polygon, either way round.
bool inside_outline(const std::vector<CanopyTreePlan::At>& outline, double x, double z) {
    bool in = false;
    for (std::size_t i = 0, j = outline.size() - 1; i < outline.size(); j = i++) {
        const CanopyTreePlan::At &a = outline[i], &b = outline[j];
        if ((a.z > z) != (b.z > z) && x < (b.x - a.x) * (z - a.z) / (b.z - a.z) + a.x) in = !in;
    }
    return in;
}

void Builder::trees() {
    ProgramRng rt = rng(kTrees);
    for (const CanopyAnchor& a : L_.anchors)
        L_.trunks.push_back({a.x_mm, a.z_mm, p_.trunk_radius_mm, a.low == 0 ? CanopyTrunkKind::kEntrance : CanopyTrunkKind::kLayerSpiral});
    const double every = m(p_.support_every_mm), half_w = m(p_.road_width_mm) / 2;
    auto put = [&](double x, double z, double r, CanopyTrunkKind kind) {
        L_.trunks.push_back({mm(x), mm(z), mm(r), kind});
    };
    for (std::size_t k = 0; k < L_.roads.size(); ++k) {
        const std::vector<P3>& all = road_pts_[k];
        const std::size_t n = L_.roads[k].kind == CanopyRoadKind::kGroundRamp ? static_cast<std::size_t>(all.size() * 0.75) : all.size();
        for (std::size_t i = 0; i < n; ++i) {
            const P3& q = all[i];
            if (q.y - gnd(q.x, q.z) < 6.0) continue;
            bool held = false;
            for (const CanopyTrunk& t : L_.trunks) held = held || std::hypot(q.x - m(t.x_mm), q.z - m(t.z_mm)) - m(t.radius_mm) < every;
            if (held) continue;
            const P3& a = all[i == 0 ? 0 : i - 1];
            const P3& b = all[std::min(i + 1, n - 1)];
            const double tx = b.x - a.x, tz = b.z - a.z, ln = std::max(1e-9, std::hypot(tx, tz));
            const double sx = -tz / ln, sz = tx / ln;
            const int first = chance(rt, 32768) ? 1 : -1;
            bool placed = false;
            for (const int side : {first, -first}) {
                for (const double r : {uni(rt, 8, 11), 7.0}) {
                    const double off = half_w + r + 2.0, cx = q.x + side * sx * off, cz = q.z + side * sz * off;
                    if (clear(cx, cz, r, -1)) { put(cx, cz, r, CanopyTrunkKind::kSupport); placed = true; break; }
                }
                if (placed) break;
            }
        }
    }
    for (std::size_t d = 0; d < L_.nodes.size(); ++d) {
        if (L_.nodes[d].kind != CanopyNodeKind::kDisc) continue;
        const double R = m(L_.nodes[d].disc_radius_mm);
        const V2 c = at(static_cast<std::int32_t>(d));
        int got = 0;
        for (int k = 0; k < 24 && got < 3; ++k) {
            const double ang = 2 * kPi * k / 24 + uni(rt, 0, 0.2), r = uni(rt, 6, 8);
            const double cx = c.x + (R + r - 5) * std::cos(ang), cz = c.z + (R + r - 5) * std::sin(ang);
            if (clear(cx, cz, r, static_cast<std::int32_t>(d))) { put(cx, cz, r, CanopyTrunkKind::kDisc); ++got; }
        }
    }
    const double hx = m(f_.half_x_mm), hz = m(f_.half_z_mm);
    const CanopyTreePlan* plan = f_.tree_plan;
    if (plan != nullptr) {
        constexpr int kTries = 60;           // from the point itself out to drift_m
        for (const CanopyTreePlan::At& at : plan->set)
            for (int k = 0; k < kTries; ++k) {
                const double w = plan->drift_m * k / kTries, r = uni(rt, plan->set_radius_min_m, plan->set_radius_max_m);
                const double x = at.x + uni(rt, -w, w), z = at.z + uni(rt, -w, w);
                if (clear(x, z, r, -1)) { put(x, z, r, CanopyTrunkKind::kDensity); break; }
            }
    }
    const CanopyTreePlan::Trees everywhere;
    for (int t = 0; t < 40000; ++t) {
        const double x = uni(rt, -hx, hx), z = uni(rt, -hz, hz);
        const CanopyTreePlan::Trees& trees = plan == nullptr ? everywhere
            : !plan->outline.empty() && inside_outline(plan->outline, x, z) ? plan->inside : plan->outside;
        if (trees.none) continue;
        const double r = uni(rt, trees.radius_min_m, trees.radius_max_m);
        const double spacing = trees.spacing_m > 0.0 ? trees.spacing_m : m(p_.density_spacing_mm);
        bool far = true;
        for (const CanopyTrunk& o : L_.trunks) far = far && std::hypot(x - m(o.x_mm), z - m(o.z_mm)) >= spacing + (r + m(o.radius_mm) - 20) * 0.5;
        if (far && clear(x, z, r, -1)) put(x, z, r, CanopyTrunkKind::kDensity);
    }
}

bool Builder::run(const CanopyAsk& ask, std::string* error) {
    if (p_.node_spacing1_mm <= 0 || p_.node_spacing2_mm <= 0 || p_.link_grade_q16 <= 0 || p_.ramp_grade_q16 <= 0 || p_.max_edge_mm <= 0) {
        *error = "canopy layout: parameters out of range";
        return false;
    }
    std::int64_t forest = 0;
    for (const std::int32_t d : f_.depth_mm) forest += d > 0;
    const double area_m2 = static_cast<double>(forest) * m(kCanopyCellMm) * m(kCanopyCellMm);
    L_.area_factor_q16 = static_cast<std::int32_t>(std::llround(area_m2 / (0.35 * 648.0 * 648.0) * 65536.0));
    const double af = L_.area_factor_q16 / 65536.0;
    L_.links_wanted = f_.layer1_only ? 0 : std::max(1, static_cast<int>(std::lround(p_.link_count * af)));
    L_.ramps_wanted = std::max(1, static_cast<int>(std::lround(p_.ground_ramp_count * af)));
    anchors(ask);
    networks();
    dead_ends();
    discs();
    road_curves();
    links();
    ground_ramps();
    reach_and_edge();
    trees();
    for (CanopyNode& n : L_.nodes) n.y_mm = surface_y(n.layer, n.x_mm, n.z_mm);
    // A dead end's tip is a pad on its own: when it lies close to a wide
    // platform, the road between their edges is all that can carry the layer's
    // rise, so the tip is brought towards the platform's height until that
    // stretch is within the road grade cap (K6: a tip 4 m past a 20 m disc's
    // edge sat 4 m lower, a 45-degree ramp the navmesh cut).
    for (const CanopyRoad& r : L_.roads) {
        if (r.kind != CanopyRoadKind::kRoad || r.from < 0 || r.to < 0) continue;
        for (const auto& [tip, other] : {std::pair{r.to, r.from}, std::pair{r.from, r.to}}) {
            CanopyNode& t = L_.nodes[static_cast<std::size_t>(tip)];
            const CanopyNode& o = L_.nodes[static_cast<std::size_t>(other)];
            if (t.kind != CanopyNodeKind::kTip || o.kind == CanopyNodeKind::kTip) continue;
            const std::int64_t dx = static_cast<std::int64_t>(t.x_mm) - o.x_mm, dz = static_cast<std::int64_t>(t.z_mm) - o.z_mm;
            const std::int64_t gap = std::max<std::int64_t>(0, static_cast<std::int64_t>(std::sqrt(static_cast<double>(dx * dx + dz * dz))) -
                canopy_platform_radius_mm(t, p_) - canopy_platform_radius_mm(o, p_));
            const std::int64_t most = gap * p_.road_grade_cap_q16 / 65536;
            t.y_mm = static_cast<std::int32_t>(std::clamp<std::int64_t>(t.y_mm, o.y_mm - most, o.y_mm + most));
        }
    }
    return true;
}

}  // namespace

bool lay_out_canopy(const CanopyField& field, const CanopyParams& params, std::int32_t ground_seed, const CanopyAsk& ask,
    CanopyLayout* out, std::string* error) {
    *out = CanopyLayout{};
    Builder b(field, params, ground_seed, out);
    return b.run(ask, error);
}


bool generate_canopy(const TerrainRecipe& recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    const CanopyParams& p, CanopyStructures* out, CanopyReport* report, std::string* error, std::span<const std::int32_t> drop,
    std::span<const CanopyKeepOut> keep_out, const CanopyTreePlan* tree_plan) {
    constexpr std::int32_t kLoosenFloorMm = 80000;   // the prototype's floor for both the spiral gap and depth
    constexpr int kAttempts = 8, kFallbackPasses = 4;
    CanopyReport rep;
    std::vector<std::int32_t> dropped(drop.begin(), drop.end());
    CanopyField field;
    for (int pass = 0;; ++pass) {
        if (!build_canopy_field(recipe, heights, region, p, dropped, &field, error)) return false;
        field.keep_out.assign(keep_out.begin(), keep_out.end());
        field.tree_plan = tree_plan;
        CanopyAsk ask;
        ask.spiral_gap_mm = p.spiral_gap_mm;
        ask.spiral_depth_mm = p.spiral_depth_mm;
        CanopyLayout l;
        for (int attempt = 0; attempt < kAttempts; ++attempt) {
            for (ask.entrances = p.entrance_min; ask.entrances <= p.entrance_cap; ++ask.entrances) {
                if (!lay_out_canopy(field, p, recipe.program.ground_seed, ask, &l, error)) return false;
                ++rep.layouts;
                if (l.edge_max_mm <= p.entrance_max_edge_mm) break;
            }
            ask.entrances = std::min(ask.entrances, p.entrance_cap);
            const double trunks = static_cast<double>(l.trunks.size());
            const double share = field.layer2_all_m2 > 0 ? static_cast<double>(field.layer2_kept_m2) / field.layer2_all_m2 : 0.0;
            const std::int32_t lo = field.layer2_kept_m2 > 0 ? std::max(1, static_cast<int>(std::ceil(trunks / 20 * share))) : 0;
            const std::int32_t hi = static_cast<std::int32_t>(l.trunks.size() / 10);
            rep.spiral_floor = lo;
            rep.spiral_cap = hi;
            if (attempt == 0 && ask.layer_spirals > lo) {   // fewer asked when layer 2 shrank
                ask.layer_spirals = lo;
                continue;
            }
            rep.counts_met = l.layer_spirals >= lo && l.layer_spirals <= hi;
            if (rep.counts_met) break;
            if (attempt + 1 == kAttempts) break;
            if (l.layer_spirals < ask.layer_spirals) {   // darts could not fit them: loosen
                ask.spiral_gap_mm = std::max(kLoosenFloorMm, ask.spiral_gap_mm - 20000);
                ask.spiral_depth_mm = std::max(kLoosenFloorMm, ask.spiral_depth_mm - 10000);
            } else {
                ++ask.layer_spirals;
            }
        }
        rep.ask = ask;
        rep.layout = std::move(l);
        rep.fallback_passes = pass;
        if (rep.layout.unreachable_pieces.empty() || pass + 1 >= kFallbackPasses) break;
        for (const std::int32_t pc : rep.layout.unreachable_pieces) dropped.push_back(pc);
        std::sort(dropped.begin(), dropped.end());
    }
    rep.dropped_pieces = dropped;
    rep.layer2_all_m2 = field.layer2_all_m2;
    rep.layer2_kept_m2 = field.layer2_kept_m2;
    out->sigma_mm = field.sigma_mm;
    out->margin_mm = field.margin_mm;
    out->layer1_only = field.layer1_only;
    out->anchors = rep.layout.anchors;
    out->nodes = rep.layout.nodes;
    out->roads = rep.layout.roads;
    out->trunks = rep.layout.trunks;
    if (report != nullptr) *report = std::move(rep);
    return true;
}

bool add_canopy_structures(TerrainRecipe* recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    std::string* error, CanopyReport* report, std::span<const std::int32_t> drop, std::span<const CanopyKeepOut> keep_out,
    const CanopyTreePlan* tree_plan) {
    GroundProgram& prog = recipe->program;
    const ProgramBlock* params = nullptr;
    for (const ProgramBlock& b : prog.modules)
        if (b.id == kModuleCanopy) params = &b;
    if (!prog.active() || params == nullptr) return true;
    for (const ProgramBlock& b : prog.structures)
        if (b.id == kModuleCanopy) return true;   // generated already (a recorded recipe)
    CanopyParams p;
    if (!decode(params->payload, &p)) {
        *error = "canopy: bad parameter block";
        return false;
    }
    std::vector<std::uint8_t> built;
    if (region.empty()) {
        if (!build_region_map(*recipe, &built, error)) return false;
        region = built;
    }
    CanopyStructures s;
    if (!generate_canopy(*recipe, heights, region, p, &s, report, error, drop, keep_out, tree_plan)) return false;
    StaticExtras geometry;   // K4: what clients build from these blocks; its hash travels with them
    if (!build_canopy_geometry(s, p, heights, &geometry, nullptr, error)) return false;
    s.mesh_hash = static_extras_hash(geometry);
    std::vector<ProgramBlock> blocks = encode_canopy(s);
    if (prog.structures.size() + blocks.size() > kMaxProgramStructures) {
        *error = "canopy: too many structure blocks";
        return false;
    }
    for (ProgramBlock& b : blocks) prog.structures.push_back(std::move(b));
    return true;
}


bool canopy_fallback(TerrainRecipe* recipe, const HeightGrid& heights, std::span<const std::uint8_t> region,
    std::span<const std::int32_t> unreached_nodes, std::vector<std::int32_t>* dropped, bool* rebuilt, std::string* error,
    std::span<const CanopyKeepOut> keep_out, const CanopyTreePlan* tree_plan) {
    *rebuilt = false;
    CanopyParams p;
    CanopyStructures s;
    bool has = false;
    if (!recipe_canopy(*recipe, &p, &s, &has, error)) return false;
    if (!has) return true;
    std::vector<std::uint8_t> built;
    if (region.empty()) {
        if (!build_region_map(*recipe, &built, error)) return false;
        region = built;
    }
    CanopyField field;   // piece ids do not depend on the drops (scan order)
    if (!build_canopy_field(*recipe, heights, region, p, {}, &field, error)) return false;
    std::vector<std::int32_t> fresh;
    for (const std::int32_t k : unreached_nodes) {
        if (k < 0 || static_cast<std::size_t>(k) >= s.nodes.size() || s.nodes[static_cast<std::size_t>(k)].layer != 2) continue;
        const std::int32_t pc = field.piece[field.cell(s.nodes[static_cast<std::size_t>(k)].x_mm, s.nodes[static_cast<std::size_t>(k)].z_mm)];
        if (pc < 0 || std::find(dropped->begin(), dropped->end(), pc) != dropped->end() ||
            std::find(fresh.begin(), fresh.end(), pc) != fresh.end())
            continue;
        fresh.push_back(pc);
    }
    if (fresh.empty()) return true;
    dropped->insert(dropped->end(), fresh.begin(), fresh.end());
    std::sort(dropped->begin(), dropped->end());
    auto& st = recipe->program.structures;
    st.erase(std::remove_if(st.begin(), st.end(), [](const ProgramBlock& b) { return b.id == kModuleCanopy; }), st.end());
    if (!add_canopy_structures(recipe, heights, region, error, nullptr, *dropped, keep_out, tree_plan)) return false;
    *rebuilt = true;
    return true;
}

}  // namespace network_example::game_server::terrain
