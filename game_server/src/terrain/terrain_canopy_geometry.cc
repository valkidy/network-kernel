#include "game_server/src/terrain/terrain_canopy_geometry.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <vector>

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t kTurn = 1 << 24;                 // angles: 1/2^24 turn
constexpr std::int64_t kTwoPiQ32 = 26986075409;         // round(2 pi 2^32)
constexpr std::int64_t kOpenMin = kTurn * 30 / 100;     // spiral mouth under the upper ring: at least 0.3 turn ...
constexpr std::int64_t kHeadroomMm = 3000;              // ... and wide enough that what is under a ring keeps 3 m
constexpr std::int64_t kBlendFadeMm = 20000;            // a road's height fades into its platform's over 20 m
constexpr std::int64_t kTrunkBelowMm = 3000, kFlareTopMm = 6000, kTrunkAboveMm = 30000;
// The flare's side (user 2026-12-04, docs/GIANTWOOD_CANOPY_REVIEW_20261204.md
// item 3): a frustum from the flare radius at the ground up to the trunk at
// tan 35 deg, under the navmesh's 45 deg with room for 16 flat facets, so
// units walk over the roots instead of meeting a ring wall. r 10 m: 2.45 m
// high; r 4 m: 0.98 m. It goes on at that slope under the ground, where a
// trunk on a slope shows more of it downhill.
constexpr std::int64_t kFlareTanQ16 = 45889;   // tan 35 deg
constexpr int kDiscSegments = 40, kPadSegments = 20, kRingSegments = 40, kCylinderCandidates = 72, kSpiralPerTurn = 48;

std::int64_t fdiv(std::int64_t a, std::int64_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
std::int64_t rdiv(std::int64_t a, std::int64_t b) { return fdiv(2 * a + b, 2 * b); }

std::int64_t isqrt(std::int64_t v) {
    if (v <= 0) return 0;
    std::int64_t r = static_cast<std::int64_t>(__builtin_sqrt(static_cast<double>(v)));
    while (r * r > v) --r;
    while ((r + 1) * (r + 1) <= v) ++r;
    return r;
}

// cos and sin (Q30) of an angle in 1/2^24 turn: integer series on the first
// octant (error < 1e-9), so every platform gets the same bits.
void cos_sin_q30(std::int64_t a, std::int64_t* c, std::int64_t* s) {
    a = ((a % kTurn) + kTurn) % kTurn;
    const int quadrant = static_cast<int>(a >> 22);
    std::int64_t r = a & ((1 << 22) - 1);
    const bool flip = r > (1 << 21);
    if (flip) r = (1 << 22) - r;
    using I = __int128;
    const I one = I(1) << 32;
    const I x = (I(r) * kTwoPiQ32) >> 24;
    auto mul = [](I u, I v) { return (u * v) >> 32; };
    const I x2 = mul(x, x);
    I sn = one - x2 / 72;
    sn = one - mul(x2, sn) / 42;
    sn = one - mul(x2, sn) / 20;
    sn = one - mul(x2, sn) / 6;
    sn = mul(x, sn);
    I cs = one - x2 / 90;
    cs = one - mul(x2, cs) / 56;
    cs = one - mul(x2, cs) / 30;
    cs = one - mul(x2, cs) / 12;
    cs = one - mul(x2, cs) / 2;
    if (flip) std::swap(sn, cs);
    std::int64_t cc = static_cast<std::int64_t>((cs + 2) >> 2), ss = static_cast<std::int64_t>((sn + 2) >> 2);
    switch (quadrant) {
    case 1: { const std::int64_t t = cc; cc = -ss; ss = t; break; }
    case 2: cc = -cc; ss = -ss; break;
    case 3: { const std::int64_t t = cc; cc = ss; ss = -t; break; }
    default: break;
    }
    *c = cc;
    *s = ss;
}

std::int64_t polar(std::int64_t centre, std::int64_t radius, std::int64_t q30) { return centre + rdiv(radius * q30, std::int64_t(1) << 30); }

std::int32_t ground_mm(const HeightGrid& g, std::int64_t x_mm, std::int64_t z_mm) {
    const std::int64_t hx = static_cast<std::int64_t>(g.samples_x - 1) * kCellMm / 2, hz = static_cast<std::int64_t>(g.samples_z - 1) * kCellMm / 2;
    const std::int64_t fx = std::clamp<std::int64_t>(x_mm + hx, 0, static_cast<std::int64_t>(g.samples_x - 1) * kCellMm - 1);
    const std::int64_t fz = std::clamp<std::int64_t>(z_mm + hz, 0, static_cast<std::int64_t>(g.samples_z - 1) * kCellMm - 1);
    const std::int32_t i = static_cast<std::int32_t>(fx / kCellMm), j = static_cast<std::int32_t>(fz / kCellMm);
    const std::int64_t u = fx - static_cast<std::int64_t>(i) * kCellMm, v = fz - static_cast<std::int64_t>(j) * kCellMm;
    const std::int64_t a = g.at(i, j) * 10, b = g.at(i + 1, j) * 10, c = g.at(i, j + 1) * 10, d = g.at(i + 1, j + 1) * 10;
    const std::int64_t top = a * (kCellMm - u) + b * u, bottom = c * (kCellMm - u) + d * u;
    return static_cast<std::int32_t>(rdiv(top * (kCellMm - v) + bottom * v, static_cast<std::int64_t>(kCellMm) * kCellMm));
}

struct P { std::int64_t x, y, z; };
struct Section { P a, b; };   // the two top edges of a slab section

class Builder {
public:
    Builder(const CanopyStructures& s, const CanopyParams& p, const HeightGrid& g, StaticExtras* out, CanopyGeometryStats* st)
        : s_(s), p_(p), g_(g), m_(out->mesh), out_(*out), st_(*st) {}
    bool run(std::string* error);

private:
    std::uint32_t vert(const P& q) {
        m_.vertices_mm.push_back(static_cast<std::int32_t>(q.x));
        m_.vertices_mm.push_back(static_cast<std::int32_t>(q.y));
        m_.vertices_mm.push_back(static_cast<std::int32_t>(q.z));
        return static_cast<std::uint32_t>(m_.vertices_mm.size() / 3 - 1);
    }
    P at(std::uint32_t v) const { return {m_.vertices_mm[3 * v], m_.vertices_mm[3 * v + 1], m_.vertices_mm[3 * v + 2]}; }
    // facing +1: normal up (walkable, counter-clockwise from above); -1 down; 0 as given.
    void tri(std::uint32_t a, std::uint32_t b, std::uint32_t c, int facing) {
        if (facing != 0) {
            const P pa = at(a), pb = at(b), pc = at(c);
            const std::int64_t ny = (pb.z - pa.z) * (pc.x - pa.x) - (pb.x - pa.x) * (pc.z - pa.z);
            if ((ny < 0 && facing > 0) || (ny > 0 && facing < 0)) std::swap(b, c);
        }
        m_.indices.insert(m_.indices.end(), {a, b, c});
    }
    void quad(std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d, int facing) {
        tri(a, b, c, facing);
        tri(a, c, d, facing);
    }
    void slab(const std::vector<Section>& secs);
    void foot(std::vector<Section>* secs, bool at_start);
    void disc(std::int64_t cx, std::int64_t cz, std::int64_t y, std::int64_t r, int segments);
    // cut: leave out the mouth, [mouth_from, mouth_from + open]; the spiral
    // arrives at its far end winding anticlockwise (dir 1), its near end clockwise.
    void ring(std::int64_t cx, std::int64_t cz, std::int64_t y, bool cut, std::int64_t mouth_from, std::int64_t open, int dir);
    void road(const CanopyRoad& r);
    void spiral(std::size_t anchor);
    void step(std::int64_t a, std::int64_t b, const char* at) {
        const std::int32_t d = static_cast<std::int32_t>(std::abs(a - b));
        if (d > st_.max_junction_step_mm) { st_.max_junction_step_mm = d; st_.max_junction_at = at; }
    }
    std::int64_t platform_radius(std::int32_t k) const;

    const CanopyStructures& s_;
    const CanopyParams& p_;
    const HeightGrid& g_;
    StaticMesh& m_;
    StaticExtras& out_;
    CanopyGeometryStats& st_;
};

void Builder::slab(const std::vector<Section>& secs) {
    const std::int64_t deck = p_.deck_mm;
    std::vector<std::uint32_t> v;   // per section: top a, top b, bottom b, bottom a
    for (const Section& s : secs) {
        v.push_back(vert(s.a));
        v.push_back(vert(s.b));
        v.push_back(vert({s.b.x, s.b.y - deck, s.b.z}));
        v.push_back(vert({s.a.x, s.a.y - deck, s.a.z}));
    }
    for (std::size_t k = 0; k + 1 < secs.size(); ++k) {
        const std::uint32_t* p0 = &v[4 * k];
        const std::uint32_t* p1 = &v[4 * k + 4];
        quad(p0[0], p0[1], p1[1], p1[0], +1);   // top
        quad(p0[3], p0[2], p1[2], p1[3], -1);   // bottom
        quad(p0[0], p1[0], p1[3], p0[3], 0);    // sides
        quad(p0[1], p1[1], p1[2], p0[2], 0);
    }
    for (const std::size_t k : {std::size_t{0}, secs.size() - 1}) quad(v[4 * k], v[4 * k + 1], v[4 * k + 2], v[4 * k + 3], 0);
}

// A surface that lands on the ground (entrance spiral, ground ramp): its last
// section's two edges sit on the ground under them, and the cross slope
// fades back to level over the next few sections -- no step on a slope.
void Builder::foot(std::vector<Section>* secs, bool at_start) {
    constexpr std::size_t kFootSections = 6;
    const std::size_t n = secs->size();
    const std::size_t end = at_start ? 0 : n - 1;
    const Section& e = (*secs)[end];
    const std::int64_t da = ground_mm(g_, e.a.x, e.a.z) - e.a.y, db = ground_mm(g_, e.b.x, e.b.z) - e.b.y;
    const std::size_t k = std::min(kFootSections, n - 1);
    for (std::size_t i = 0; i < k; ++i) {
        Section& q = (*secs)[at_start ? i : n - 1 - i];
        q.a.y += rdiv(da * static_cast<std::int64_t>(k - i), static_cast<std::int64_t>(k));
        q.b.y += rdiv(db * static_cast<std::int64_t>(k - i), static_cast<std::int64_t>(k));
    }
}

void Builder::disc(std::int64_t cx, std::int64_t cz, std::int64_t y, std::int64_t r, int segments) {
    const std::uint32_t ct = vert({cx, y, cz}), cb = vert({cx, y - p_.deck_mm, cz});
    std::vector<std::uint32_t> top, bot;
    for (int k = 0; k < segments; ++k) {
        std::int64_t c, s;
        cos_sin_q30(k * kTurn / segments, &c, &s);
        const std::int64_t x = polar(cx, r, c), z = polar(cz, r, s);
        top.push_back(vert({x, y, z}));
        bot.push_back(vert({x, y - p_.deck_mm, z}));
    }
    for (int k = 0; k < segments; ++k) {
        const int w = (k + 1) % segments;
        tri(ct, top[k], top[w], +1);
        tri(cb, bot[k], bot[w], -1);
        quad(top[k], top[w], bot[w], bot[k], 0);
    }
}

void Builder::ring(std::int64_t cx, std::int64_t cz, std::int64_t y, bool cut, std::int64_t mouth_from, std::int64_t open, int dir) {
    const std::int64_t r0 = p_.trunk_radius_mm, r1 = r0 + p_.ring_band_mm;
    // Open at the end the spiral arrives on: a segment starting right there stays.
    auto in_mouth = [&](std::int64_t a) {
        const std::int64_t d = ((a - mouth_from) % kTurn + kTurn) % kTurn;
        return dir > 0 ? d < open : d > 0 && d <= open;
    };
    // The spiral ends at `at`, level with the ring: the ring starts exactly
    // there (a part segment), so the two meet edge to edge. Cutting the whole
    // segment that straddled it left a 0-9 degree gap (up to 2 m at the ring's
    // middle) that the agent radius widened past touching (2026-12-04).
    const std::int64_t at = ((dir > 0 ? mouth_from + open : mouth_from) % kTurn + kTurn) % kTurn;
    for (int k = 0; k < kRingSegments; ++k) {
        std::int64_t a0 = k * kTurn / kRingSegments, a1 = (k + 1) * kTurn / kRingSegments;
        const std::int64_t am = (a0 + a1) / 2;
        if (cut && a0 < at && at < a1) {
            if (dir > 0) a0 = at;   // the segment the spiral ends in: only its part outside the mouth
            else a1 = at;
        } else if (cut && (in_mouth(a0) || in_mouth(a1) || in_mouth(am))) {
            // Cut every other segment that reaches into the mouth, not just
            // those centred in it (the spiral passes under that side).
            continue;
        }
        std::int64_t c0, s0, c1, s1;
        cos_sin_q30(a0, &c0, &s0);
        cos_sin_q30(a1, &c1, &s1);
        const std::vector<Section> secs = {
            {{polar(cx, r0, c0), y, polar(cz, r0, s0)}, {polar(cx, r1, c0), y, polar(cz, r1, s0)}},
            {{polar(cx, r0, c1), y, polar(cz, r0, s1)}, {polar(cx, r1, c1), y, polar(cz, r1, s1)}},
        };
        slab(secs);
    }
}

std::int64_t Builder::platform_radius(std::int32_t k) const {
    return canopy_platform_radius_mm(s_.nodes[static_cast<std::size_t>(k)], p_);
}

void Builder::road(const CanopyRoad& r) {
    const auto& c = r.ctrl_mm;
    const std::int64_t chord = isqrt((static_cast<std::int64_t>(c[3][0]) - c[0][0]) * (static_cast<std::int64_t>(c[3][0]) - c[0][0]) +
        (static_cast<std::int64_t>(c[3][1]) - c[0][1]) * (static_cast<std::int64_t>(c[3][1]) - c[0][1]));
    const std::int64_t n = std::max<std::int64_t>(8, chord / 2500), n3 = n * n * n;
    std::vector<P> pts;
    for (std::int64_t i = 0; i <= n; ++i) {
        const std::int64_t u = n - i, w0 = u * u * u, w1 = 3 * u * u * i, w2 = 3 * u * i * i, w3 = i * i * i;
        const std::int64_t x = rdiv(w0 * c[0][0] + w1 * c[1][0] + w2 * c[2][0] + w3 * c[3][0], n3);
        const std::int64_t z = rdiv(w0 * c[0][1] + w1 * c[1][1] + w2 * c[2][1] + w3 * c[3][1], n3);
        const std::int64_t q = i * (kCanopyRoadSamples - 1), k = std::min<std::int64_t>(q / n, kCanopyRoadSamples - 2), f = q - k * n;
        pts.push_back({x, r.y_mm[k] + rdiv(static_cast<std::int64_t>(r.y_mm[k + 1] - r.y_mm[k]) * f, n), z});
    }
    auto inside = [&](std::int32_t node, const P& pt) {
        const CanopyNode& nd = s_.nodes[static_cast<std::size_t>(node)];
        const std::int64_t dx = pt.x - nd.x_mm, dz = pt.z - nd.z_mm, rp = platform_radius(node);
        return rp >= 0 && isqrt(dx * dx + dz * dz) <= rp;
    };
    // Between two platforms: level on each, and between their edges the curve's
    // own heights plus a correction growing linearly along the curve from the
    // first platform's to the second's. The rise the curve made under the
    // platforms is spread over the whole span between them -- the least steep
    // a road can be that joins both with no step (K6: two 5 m fades on a
    // short road from a wide disc made a 30-degree ramp Recast cut).
    std::int64_t ia = -1, ib = -1;
    if (r.to >= 0) {
        ia = 0;
        while (ia <= n && inside(r.from, pts[static_cast<std::size_t>(ia)])) ++ia;
        ib = n;
        while (ib >= 0 && inside(r.to, pts[static_cast<std::size_t>(ib)])) --ib;
    }
    if (r.to >= 0 && ia <= ib) {
        std::vector<std::int64_t> len(pts.size(), 0);
        for (std::size_t i = 1; i < pts.size(); ++i) {
            const std::int64_t dx = pts[i].x - pts[i - 1].x, dz = pts[i].z - pts[i - 1].z;
            len[i] = len[i - 1] + isqrt(dx * dx + dz * dz);
        }
        const std::int64_t ya = s_.nodes[static_cast<std::size_t>(r.from)].y_mm, yb = s_.nodes[static_cast<std::size_t>(r.to)].y_mm;
        const std::int64_t ca = ya - pts[static_cast<std::size_t>(ia)].y, cb = yb - pts[static_cast<std::size_t>(ib)].y;
        const std::int64_t span = std::max<std::int64_t>(1, len[static_cast<std::size_t>(ib)] - len[static_cast<std::size_t>(ia)]);
        for (std::int64_t i = 0; i <= n; ++i) {
            P& pt = pts[static_cast<std::size_t>(i)];
            if (i < ia) pt.y = ya;
            else if (i > ib) pt.y = yb;
            else pt.y += ca + rdiv((cb - ca) * (len[static_cast<std::size_t>(i)] - len[static_cast<std::size_t>(ia)]), span);
        }
    } else {
        // A ground ramp (its foot has no platform), or platforms that overlap
        // along the curve: level within each, fading back to the curve's own
        // heights over 20 m (at most half of what lies between them).
        std::int64_t fade = kBlendFadeMm;
        if (r.to >= 0) {
            const CanopyNode& na = s_.nodes[static_cast<std::size_t>(r.from)];
            const CanopyNode& nb = s_.nodes[static_cast<std::size_t>(r.to)];
            const std::int64_t dx = static_cast<std::int64_t>(nb.x_mm) - na.x_mm, dz = static_cast<std::int64_t>(nb.z_mm) - na.z_mm;
            const std::int64_t between = isqrt(dx * dx + dz * dz) - std::max<std::int64_t>(0, platform_radius(r.from)) -
                std::max<std::int64_t>(0, platform_radius(r.to));
            fade = std::clamp<std::int64_t>(between / 2, 1, kBlendFadeMm);
        }
        for (P& pt : pts) {
            std::int64_t dy = 0;
            for (const std::int32_t node : {r.from, r.to}) {
                if (node < 0) continue;
                const std::int64_t rp = platform_radius(node);
                if (rp < 0) continue;
                const CanopyNode& nd = s_.nodes[static_cast<std::size_t>(node)];
                const std::int64_t d = isqrt((pt.x - nd.x_mm) * (pt.x - nd.x_mm) + (pt.z - nd.z_mm) * (pt.z - nd.z_mm));
                const std::int64_t w = d <= rp ? 65536 : std::max<std::int64_t>(0, 65536 - (d - rp) * 65536 / fade);
                dy += rdiv(w * (nd.y_mm - pt.y), 65536);
            }
            pt.y += dy;
        }
    }
    // The steepest stretch a walker meets along the road.
    for (std::size_t i = 1; i < pts.size(); ++i) {
        const std::int64_t dx = pts[i].x - pts[i - 1].x, dz = pts[i].z - pts[i - 1].z, h = isqrt(dx * dx + dz * dz);
        if (h <= 0) continue;
        const std::int64_t g = std::abs(pts[i].y - pts[i - 1].y) * 65536 / h;
        if (g > st_.max_road_grade_q16) {
            st_.max_road_grade_q16 = static_cast<std::int32_t>(std::min<std::int64_t>(g, INT32_MAX));
            st_.max_road_grade_road = static_cast<std::int32_t>(&r - s_.roads.data());
        }
    }
    const std::int64_t hw = p_.road_width_mm / 2;
    std::vector<Section> secs;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const P& a = pts[i == 0 ? 0 : i - 1];
        const P& b = pts[std::min(i + 1, pts.size() - 1)];
        const std::int64_t tx = b.x - a.x, tz = b.z - a.z, ln = std::max<std::int64_t>(1, isqrt(tx * tx + tz * tz));
        const std::int64_t ox = rdiv(-tz * hw, ln), oz = rdiv(tx * hw, ln);
        secs.push_back({{pts[i].x + ox, pts[i].y, pts[i].z + oz}, {pts[i].x - ox, pts[i].y, pts[i].z - oz}});
    }
    if (r.to < 0) foot(&secs, false);
    slab(secs);
    // Junctions: each end against its platform's height (or the ground at a ramp's foot, at both edges).
    for (const auto& [node, end] : {std::pair{r.from, std::size_t{0}}, std::pair{r.to, pts.size() - 1}}) {
        if (node >= 0) {
            step(pts[end].y, s_.nodes[static_cast<std::size_t>(node)].y_mm, "road end vs platform");
        } else {
            step(secs[end].a.y, ground_mm(g_, secs[end].a.x, secs[end].a.z), "ramp foot vs ground");
            step(secs[end].b.y, ground_mm(g_, secs[end].b.x, secs[end].b.z), "ramp foot vs ground");
        }
    }
}

void Builder::spiral(std::size_t a) {
    const CanopyAnchor& an = s_.anchors[a];
    std::int32_t node[3] = {-1, -1, -1};   // per layer
    for (std::size_t k = 0; k < s_.nodes.size(); ++k)
        if (s_.nodes[k].kind == CanopyNodeKind::kAnchor && s_.nodes[k].anchor == static_cast<std::int32_t>(a))
            node[s_.nodes[k].layer] = static_cast<std::int32_t>(k);
    if (node[an.high] < 0 || (an.low > 0 && node[an.low] < 0)) return;
    const std::int64_t cx = an.x_mm, cz = an.z_mm;
    const std::int64_t r0 = p_.trunk_radius_mm, r1 = r0 + p_.ring_band_mm, rm = (r0 + r1) / 2;
    const std::int64_t yhi = s_.nodes[static_cast<std::size_t>(node[an.high])].y_mm;
    const std::int64_t ylo0 = an.low > 0 ? s_.nodes[static_cast<std::size_t>(node[an.low])].y_mm : ground_mm(g_, cx, cz);
    const std::int64_t circ = (rm * kTwoPiQ32) >> 32, rise_per_turn = std::max<std::int64_t>(1, p_.spiral_grade_q16 * circ / 65536);
    const std::int64_t span = std::max<std::int64_t>(kTurn, (yhi - ylo0) * kTurn / rise_per_turn);
    // Where the spiral is less than deck + 3 m under a ring: the mouth cut out
    // of the upper ring, and on the lower ring the stretch roads should not
    // join (spec §19.4; a 0.3 turn mouth left 2.2 m, which Recast's voxels cut
    // below the 2 m agent: a layer spiral at +-20 m relief was unreachable).
    const std::int64_t open = std::clamp<std::int64_t>((p_.deck_mm + kHeadroomMm) * kTurn / rise_per_turn, kOpenMin, kTurn * 3 / 4);
    // Attachments: where roads meet the ring on each layer, as directions.
    struct Dir { std::int64_t x, z, len; };
    std::vector<Dir> att[3];
    for (const CanopyRoad& r : s_.roads)
        for (const auto& [nd, end] : {std::pair{r.from, 0}, std::pair{r.to, 3}}) {
            if (nd < 0 || s_.nodes[static_cast<std::size_t>(nd)].kind != CanopyNodeKind::kAnchor || s_.nodes[static_cast<std::size_t>(nd)].anchor != static_cast<std::int32_t>(a)) continue;
            const std::int64_t dx = r.ctrl_mm[end][0] - cx, dz = r.ctrl_mm[end][1] - cz;
            att[s_.nodes[static_cast<std::size_t>(nd)].layer].push_back({dx, dz, std::max<std::int64_t>(1, isqrt(dx * dx + dz * dz))});
        }
    // How close any attachment comes to a sector of the ring: the largest
    // cosine between one and a point of the sector (Q30; 1 when inside).
    auto closeness = [](const std::vector<Dir>& ds, std::int64_t from, std::int64_t to) {
        constexpr int kSamples = 16;
        std::int64_t best = std::numeric_limits<std::int64_t>::min();
        for (int k = 0; k <= kSamples; ++k) {
            std::int64_t c, s;
            cos_sin_q30(from + (to - from) * k / kSamples, &c, &s);
            for (const Dir& d : ds) best = std::max(best, (d.x * c + d.z * s) / d.len);
        }
        return best;
    };
    // The start angle keeps the upper ring's roads out of the mouth and (a
    // layer spiral) the lower ring's roads off its low first stretch. With the
    // length fixed by the rise, one angle sets both ends, and with 3-4 roads
    // there was often no angle clear of both: a road met the ring inside the
    // mouth, or under the first stretch, and hung free -- the node beyond it
    // unreachable (2026-12-04, noise maps). The spiral may also wind clockwise,
    // which puts the mouth and the first stretch on the other side of its ends;
    // anticlockwise is kept where it is no worse.
    std::int64_t th0 = 0, best = std::numeric_limits<std::int64_t>::max();
    int dir = 1;
    for (const int d : {1, -1}) {
        for (int k = 0; k < kCylinderCandidates; ++k) {
            const std::int64_t t0 = k * kTurn / kCylinderCandidates, t1 = t0 + d * span;
            std::int64_t score = d > 0 ? closeness(att[an.high], t1 - open, t1) : closeness(att[an.high], t1, t1 + open);   // the mouth
            if (an.low > 0)   // low headroom over the lower ring
                score = std::max(score, d > 0 ? closeness(att[an.low], t0, t0 + open) : closeness(att[an.low], t0 - open, t0));
            if (score < best) { best = score; th0 = t0; dir = d; }
        }
    }
    const std::int64_t th1 = th0 + dir * span;
    std::int64_t c0, s0;
    cos_sin_q30(th0, &c0, &s0);
    const std::int64_t ylo = an.low > 0 ? ylo0 : ground_mm(g_, polar(cx, rm, c0), polar(cz, rm, s0));
    if (an.low > 0) ring(cx, cz, ylo, false, 0, 0, 1);
    ring(cx, cz, yhi, true, dir > 0 ? th1 - open : th1, open, dir);
    const std::int64_t n = std::max<std::int64_t>(kSpiralPerTurn, span * kSpiralPerTurn / kTurn);
    std::vector<Section> secs;
    for (std::int64_t i = 0; i <= n; ++i) {
        std::int64_t c, s;
        cos_sin_q30(th0 + (th1 - th0) * i / n, &c, &s);   // either way round (dir)
        const std::int64_t y = ylo + rdiv((yhi - ylo) * i, n);
        secs.push_back({{polar(cx, r0, c), y, polar(cz, r0, s)}, {polar(cx, r1, c), y, polar(cz, r1, s)}});
    }
    if (an.low == 0) foot(&secs, true);
    slab(secs);
    if (an.low == 0) {
        step(secs[0].a.y, ground_mm(g_, secs[0].a.x, secs[0].a.z), "entrance spiral foot vs ground");
        step(secs[0].b.y, ground_mm(g_, secs[0].b.x, secs[0].b.z), "entrance spiral foot vs ground");
    }
}

bool Builder::run(std::string* error) {
    out_ = StaticExtras{};
    st_ = CanopyGeometryStats{};
    if (p_.road_width_mm <= 0 || p_.deck_mm <= 0 || p_.trunk_radius_mm <= 0 || p_.ring_band_mm <= 0 || p_.spiral_grade_q16 <= 0) {
        *error = "canopy geometry: parameters out of range";
        return false;
    }
    for (const CanopyRoad& r : s_.roads) road(r);
    for (std::size_t k = 0; k < s_.nodes.size(); ++k) {
        const CanopyNode& n = s_.nodes[k];
        if (n.kind == CanopyNodeKind::kDisc) disc(n.x_mm, n.z_mm, n.y_mm, n.disc_radius_mm, kDiscSegments);
        else if (n.kind != CanopyNodeKind::kAnchor) disc(n.x_mm, n.z_mm, n.y_mm, p_.road_width_mm / 2 + kCanopyPadMarginMm, kPadSegments);
    }
    for (std::size_t a = 0; a < s_.anchors.size(); ++a) spiral(a);
    std::int64_t top = std::numeric_limits<std::int32_t>::min();
    for (const CanopyNode& n : s_.nodes) top = std::max<std::int64_t>(top, n.y_mm);
    top += kTrunkAboveMm;
    for (const CanopyTrunk& t : s_.trunks) {
        const std::int64_t g = ground_mm(g_, t.x_mm, t.z_mm);
        out_.cylinders.push_back({t.x_mm, t.z_mm, static_cast<std::int32_t>(g - kTrunkBelowMm), static_cast<std::int32_t>(std::max(top, g + kFlareTopMm + 1000)), t.radius_mm});
        if (t.kind != CanopyTrunkKind::kEntrance) {
            const std::int64_t rim = static_cast<std::int64_t>(t.radius_mm) * p_.flare_q16 / 65536;
            const std::int64_t rise = std::max<std::int64_t>(300, (rim - t.radius_mm) * kFlareTanQ16 / 65536);
            const std::int64_t bottom_radius = rim + kTrunkBelowMm * 65536 / kFlareTanQ16;
            StaticCylinder flare{t.x_mm, t.z_mm, static_cast<std::int32_t>(g - kTrunkBelowMm), static_cast<std::int32_t>(g + rise),
                static_cast<std::int32_t>(bottom_radius)};
            flare.top_radius_mm = t.radius_mm;
            out_.cylinders.push_back(flare);
        }
    }
    st_.vertices = static_cast<std::int64_t>(m_.vertices_mm.size() / 3);
    st_.triangles = static_cast<std::int64_t>(m_.indices.size() / 3);
    st_.cylinders = static_cast<std::int32_t>(out_.cylinders.size());
    return check_static_extras(out_, error);
}

}  // namespace

std::int32_t canopy_ground_mm(const HeightGrid& heights, std::int64_t x_mm, std::int64_t z_mm) { return ground_mm(heights, x_mm, z_mm); }

bool build_canopy_geometry(const CanopyStructures& s, const CanopyParams& p, const HeightGrid& heights, StaticExtras* out,
    CanopyGeometryStats* stats, std::string* error) {
    CanopyGeometryStats local;
    Builder b(s, p, heights, out, stats != nullptr ? stats : &local);
    return b.run(error);
}

bool canopy_extras_for_recipe(const TerrainRecipe& recipe, const HeightGrid& heights, StaticExtras* out, bool* has,
    std::string* error) {
    *out = StaticExtras{};
    CanopyParams p;
    CanopyStructures s;
    if (!recipe_canopy(recipe, &p, &s, has, error)) return false;
    if (!*has) return true;
    if (!build_canopy_geometry(s, p, heights, out, nullptr, error)) return false;
    const std::uint64_t hash = static_extras_hash(*out);
    if (hash != s.mesh_hash) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "canopy geometry hashes to %016llx, recorded %016llx: this build builds it differently",
            static_cast<unsigned long long>(hash), static_cast<unsigned long long>(s.mesh_hash));
        *error = buf;
        return false;
    }
    return true;
}

}  // namespace network_example::game_server::terrain
