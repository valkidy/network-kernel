#include "game_server/src/terrain/terrain_canopy_layout.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace network_example::game_server::terrain {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSampleCellM = 12.0;     // the crossing-check grid
constexpr double kSkipEndsM = 14.0;       // a road's ends may meet others (at its nodes)

// Salts (module 8): 11/12 undulation (terrain_canopy.cc); here one per step.
enum Salt : std::uint32_t { kSpirals = 21, kEntrances = 22, kNodes = 23, kEdges = 24, kTips = 25, kDiscs = 26, kCurves = 27, kLinks = 28, kRamps = 29 };

double uni(ProgramRng& r, double lo, double hi) {
    return lo + (hi - lo) * static_cast<double>(r.next() >> 11) * 0x1.0p-53;
}
bool chance(ProgramRng& r, std::int32_t q16) { return static_cast<std::int64_t>(r.next() >> 48) < q16; }
double m(std::int64_t mm) { return static_cast<double>(mm) / 1000.0; }
std::int32_t mm(double metres) { return static_cast<std::int32_t>(std::llround(metres * 1000.0)); }

struct V2 { double x = 0, z = 0; };
double dist(V2 a, V2 b) { return std::hypot(a.x - b.x, a.z - b.z); }

double bez(double t, double a, double b, double c, double d) {
    const double u = 1 - t;
    return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * d;
}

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
    double layer_y(int layer, double x, double z) const { return m(f_.layer_y(layer, mm(x), mm(z), p_)); }
    bool room(int layer, double x, double z) const { return f_.room(layer, mm(x), mm(z), p_); }
    V2 at(std::int32_t k) const { return {m(L_.nodes[k].x_mm), m(L_.nodes[k].z_mm)}; }
    double ring() const { return m(p_.trunk_radius_mm) + m(p_.ring_band_mm); }

    std::vector<V2> darts(ProgramRng& r, int count, int tries, double spacing, const std::vector<V2>& existing,
        const auto& ok) const;
    void anchors(const CanopyAsk& ask);
    void networks();
    void dead_ends();
    void discs();
    void road_curves();
    void links();
    void ground_ramps();
    void reach_and_edge();

    // Curves and checks.
    void set_curve(CanopyRoad* road, V2 p0, V2 p3, double bend) const;
    std::vector<P3> dense(const CanopyRoad& road) const;
    bool vertical_ok(const std::vector<P3>& pts, double gap) const;
    bool clear_of_anchors(const std::vector<P3>& pts) const;
    std::vector<std::uint8_t> reach() const;
    void add_road(const CanopyRoad& road) {
        L_.roads.push_back(road);
        grid_.add(dense(road));
    }

    const CanopyField& f_;
    const CanopyParams& p_;
    const std::int32_t seed_;
    CanopyLayout& L_;
    SampleGrid grid_;
    std::vector<std::pair<std::int32_t, std::int32_t>> edges_;   // same-layer node pairs
    std::vector<std::int32_t> deg_;
    std::vector<std::int32_t> anchor_node_[2];                   // per anchor: its node on layer 1 / 2 (-1: none)
    std::vector<V2> ramp_feet_;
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
              [&](V2 q) { return depth(q.x, q.z) >= sp_depth && room(2, q.x, q.z); });
    ProgramRng re = rng(kEntrances);
    const double lo = m(p_.entrance_depth_min_mm), hi = m(p_.entrance_depth_max_mm);
    const std::vector<V2> pool = darts(re, 400, 20000, 20.0, {}, [&](V2 q) {
        const double d = depth(q.x, q.z);
        if (d < lo || d > hi) return false;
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
        for (const Cand& c : cand) {
            if (find(c.a) != find(c.b)) {
                par[find(c.a)] = find(c.b);
                edges_.push_back({c.a, c.b});
            } else if (chance(rx, p_.extra_edge_q16)) {
                edges_.push_back({c.a, c.b});
            }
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
            road.y_mm[i] = f_.layer_y(road.layer, std::llround(x), std::llround(z), p_);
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
        const std::int32_t ya = f_.layer_y(2, L_.nodes[c.a].x_mm, L_.nodes[c.a].z_mm, p_);
        const std::int32_t yb = f_.layer_y(1, L_.nodes[c.b].x_mm, L_.nodes[c.b].z_mm, p_);
        for (int i = 0; i < kCanopyRoadSamples; ++i)
            road.y_mm[i] = static_cast<std::int32_t>(ya + std::llround(static_cast<double>(yb - ya) * i / (kCanopyRoadSamples - 1)));
        const std::vector<P3> pts = dense(road);
        if (!clear_of_anchors(pts) || !vertical_ok(pts, m(p_.crossing_gap_mm))) continue;
        add_road(road);
        ++L_.links;
    }
}

// Step 9b: ground ramps inside the forest, from shallow layer-1 nodes, spread
// apart; each checked for its real grade and for not digging into a hill.
void Builder::ground_ramps() {
    ProgramRng r = rng(kRamps);
    const double grade = p_.link_grade_q16 / 65536.0, need = m(p_.layer1_mm) / grade;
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
        const std::int32_t yb = f_.layer_y(1, L_.nodes[b].x_mm, L_.nodes[b].z_mm, p_);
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
            double len = 0;
            for (std::size_t i = 1; i < pts.size(); ++i) len += std::hypot(pts[i].x - pts[i - 1].x, pts[i].z - pts[i - 1].z);
            const double drop = m(yb - yg);
            if (drop / std::max(1.0, len) > grade * 1.1 || drop < 5.0) continue;
            if (!clear_of_anchors(pts) || !vertical_ok(pts, m(p_.ramp_crossing_gap_mm))) continue;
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

bool Builder::run(const CanopyAsk& ask, std::string* error) {
    if (p_.node_spacing1_mm <= 0 || p_.node_spacing2_mm <= 0 || p_.link_grade_q16 <= 0 || p_.max_edge_mm <= 0) {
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
    return true;
}

}  // namespace

void canopy_road_point(const CanopyRoad& road, double t, double* x_mm, double* z_mm) {
    const auto& c = road.ctrl_mm;
    *x_mm = bez(t, c[0][0], c[1][0], c[2][0], c[3][0]);
    *z_mm = bez(t, c[0][1], c[1][1], c[2][1], c[3][1]);
}

double canopy_road_y(const CanopyRoad& road, double t) {
    const double s = std::clamp(t, 0.0, 1.0) * (kCanopyRoadSamples - 1);
    const int i = std::min(static_cast<int>(s), kCanopyRoadSamples - 2);
    return road.y_mm[i] + (road.y_mm[i + 1] - road.y_mm[i]) * (s - i);
}

bool lay_out_canopy(const CanopyField& field, const CanopyParams& params, std::int32_t ground_seed, const CanopyAsk& ask,
    CanopyLayout* out, std::string* error) {
    *out = CanopyLayout{};
    Builder b(field, params, ground_seed, out);
    return b.run(ask, error);
}

}  // namespace network_example::game_server::terrain
