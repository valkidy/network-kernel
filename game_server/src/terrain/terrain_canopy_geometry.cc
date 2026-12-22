#include "game_server/src/terrain/terrain_canopy_geometry.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <vector>

namespace network_example::game_server::terrain {
namespace {

constexpr std::int64_t kTurn = 1 << 24;                 // angles: 1/2^24 turn
constexpr std::int64_t kTwoPiQ32 = 26986075409;         // round(2 pi 2^32)
constexpr std::int64_t kBlendFadeMm = 20000;            // a road's height fades into its platform's over 20 m
constexpr std::int64_t kTrunkBelowMm = 3000, kFlareTopMm = 6000, kTrunkAboveMm = 30000;
// The flare's side (user 2026-12-04, docs/GIANTWOOD_CANOPY_REVIEW_20261204.md
// item 3): a frustum from the flare radius at the ground up to the trunk at
// tan 35 deg, under the navmesh's 45 deg with room for 16 flat facets, so
// units walk over the roots instead of meeting a ring wall. r 10 m: 2.45 m
// high; r 4 m: 0.98 m. It goes on at that slope under the ground, where a
// trunk on a slope shows more of it downhill.
constexpr std::int64_t kFlareTanQ16 = 45889;   // tan 35 deg
constexpr int kCylinderCandidates = 72;
// Half tubes (user 2026-12-21): the flat side up is the walking surface, the
// round side hangs deck_mm below its middle.
constexpr int kTubeFaces = 12;                      // round the underside
constexpr std::int64_t kLineStepMm = 400;           // points along a centre line
constexpr std::int64_t kSectionMm = 1700;           // cross sections along a tube
constexpr std::int64_t kRoundOffMm = 2000;          // heights are averaged over this far each way: no kink where a slope begins
constexpr std::int64_t kLevelPastMm = 3000;         // a road stays level this far past its platform's edge
constexpr std::int64_t kFootMm = 10000;             // a foot's cross slope fades back to level over this
constexpr std::int64_t kSinkMm = 30;                // roads lie this far under the platforms' tops: no two faces in one plane
constexpr std::int64_t kNavFillMm = 1000;           // sheets inside a tube at most this far apart (half an agent's height)
constexpr int kDiscSegments = 48, kDiscRows = 10, kPadSegments = 24, kPadRows = 8;
constexpr std::int64_t kPadDeeperMm = 100, kDiscDeeperMm = 1000;   // a platform's bowl under the tubes that end in it
constexpr std::int64_t kDiscDepthPercent = 28;      // of its radius: 17 m -> 5 m, 22 m -> 6.2 m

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
// A cross section of a tube: the middle of its flat top and, from there, its
// edge on the right going along the tube (the left edge is opposite; oy tilts
// the top at a foot on a slope), and how deep the underside hangs there.
struct Section {
    P c;
    std::int64_t ox, oy, oz;
    std::int64_t depth;
    P right() const { return {c.x + ox, c.y + oy, c.z + oz}; }
    P left() const { return {c.x - ox, c.y - oy, c.z - oz}; }
};

std::int64_t plan_distance(const P& a, const P& b) { return isqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z)); }

// A centre line: points close together, and how far along it (in plan) each is.
struct Line {
    std::vector<P> pts;
    std::vector<std::int64_t> s;

    explicit Line(std::vector<P> points) : pts(std::move(points)), s(pts.size(), 0) {
        for (std::size_t i = 1; i < pts.size(); ++i) s[i] = s[i - 1] + std::max<std::int64_t>(1, plan_distance(pts[i], pts[i - 1]));
    }
    std::int64_t length() const { return s.back(); }
    std::size_t segment(std::int64_t t) const {   // its far end's index
        const auto i = static_cast<std::size_t>(std::lower_bound(s.begin(), s.end(), t) - s.begin());
        return std::clamp<std::size_t>(i, 1, pts.size() - 1);
    }
    P at(std::int64_t t) const {
        const std::size_t i = segment(t);
        const P &a = pts[i - 1], &b = pts[i];
        const std::int64_t u = t - s[i - 1], d = s[i] - s[i - 1];
        return {a.x + rdiv((b.x - a.x) * u, d), a.y + rdiv((b.y - a.y) * u, d), a.z + rdiv((b.z - a.z) * u, d)};
    }
    // Every height replaced by the average over `reach` each way (less near an
    // end, whose height stays), twice.
    void round_off(std::int64_t reach) {
        for (int pass = 0; pass < 2; ++pass) {
            std::vector<std::int64_t> area(pts.size(), 0);   // twice the area under the heights up to each point
            for (std::size_t i = 1; i < pts.size(); ++i) area[i] = area[i - 1] + (pts[i].y + pts[i - 1].y) * (s[i] - s[i - 1]);
            const auto area_to = [&](std::int64_t t) {
                const std::size_t i = segment(t);
                return area[i - 1] + (pts[i - 1].y + at(t).y) * (t - s[i - 1]);
            };
            std::vector<std::int64_t> y(pts.size());
            for (std::size_t i = 0; i < pts.size(); ++i) {
                const std::int64_t w = std::min({reach, s[i], length() - s[i]});
                y[i] = w > 0 ? rdiv(area_to(s[i] + w) - area_to(s[i] - w), 4 * w) : pts[i].y;
            }
            for (std::size_t i = 0; i < pts.size(); ++i) pts[i].y = y[i];
        }
    }
};

enum class TubeEnd { kFlat, kRound };

// An anchor's spiral: from angle th0 at height ylo, `span` of a turn in
// direction dir up to yhi, where its upper ring goes on round to the mouth.
struct Climb {
    bool built = false;
    bool from_ground = false;
    std::int64_t cx = 0, cz = 0;
    std::int64_t ylo = 0, yhi = 0;
    std::int64_t th0 = 0, span = 0;
    int dir = 1;

    std::int64_t height(std::int64_t along) const { return ylo + rdiv((yhi - ylo) * std::clamp<std::int64_t>(along, 0, span), span); }
};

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
    std::vector<Section> sections(const Line& line, std::int64_t half_width) const;
    void foot(std::vector<Section>* secs, bool at_start) const;
    void half_tube(const std::vector<Section>& secs, TubeEnd far_end);
    void closed_ring(std::int64_t cx, std::int64_t cz, std::int64_t y, std::int64_t middle, std::int64_t half_width);
    void bowl(std::int64_t cx, std::int64_t cz, std::int64_t y, std::int64_t r, std::int64_t depth, int segments, int rows);
    std::uint32_t tube_vert(const Section& q, int k);
    void tube_strip(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b);
    void fill_between(const Section& a, const Section& b);
    void road(const CanopyRoad& r);
    Climb plan_climb(std::size_t anchor) const;
    void spiral(const Climb& climb);
    // How deep a body may hang `room` over a walking surface.
    std::int64_t depth_in(std::int64_t room) const {
        return std::clamp<std::int64_t>(room - kCanopyHeadroomMm, std::min<std::int64_t>(kCanopyThinMm, p_.deck_mm), p_.deck_mm);
    }
    std::int64_t road_depth_at(const Climb& climb, const P& outside) const;
    std::int64_t ring_middle() const { return (2 * static_cast<std::int64_t>(p_.trunk_radius_mm) + p_.ring_band_mm) / 2; }
    std::int64_t ring_half_width() const { return p_.ring_band_mm / 2 + kCanopyRingOverlapMm; }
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
    std::vector<Climb> climbs_;   // per anchor
};

// Upright cross sections about every kSectionMm along the line, square to it.
std::vector<Section> Builder::sections(const Line& line, std::int64_t half_width) const {
    const std::int64_t length = line.length(), n = std::max<std::int64_t>(2, (length + kSectionMm - 1) / kSectionMm), h = kSectionMm / 2;
    std::vector<Section> secs;
    for (std::int64_t i = 0; i <= n; ++i) {
        const std::int64_t t = length * i / n;
        std::int64_t dx, dz;
        if (t >= h && t + h <= length) {
            const P a = line.at(t - h), b = line.at(t + h);
            dx = b.x - a.x, dz = b.z - a.z;
        } else {   // one-sided at an end, second order
            const std::int64_t d = t < h ? std::min(h, length / 2) : -std::min(h, length / 2), sign = d > 0 ? 1 : -1;
            const P a = line.at(t), b = line.at(t + d), c = line.at(t + 2 * d);
            dx = sign * (4 * b.x - 3 * a.x - c.x), dz = sign * (4 * b.z - 3 * a.z - c.z);
        }
        const std::int64_t len = std::max<std::int64_t>(1, isqrt(dx * dx + dz * dz));
        secs.push_back({line.at(t), rdiv(dz * half_width, len), 0, rdiv(-dx * half_width, len), p_.deck_mm});
    }
    return secs;
}

// A tube that lands on the ground (entrance spiral, ground ramp): both edges of
// its last section sit on the ground under them, and the top fades back to its
// own heights over kFootMm -- no step on a slope.
void Builder::foot(std::vector<Section>* secs, bool at_start) const {
    const std::size_t n = secs->size();
    const auto from_end = [&](std::size_t i) -> Section& { return (*secs)[at_start ? i : n - 1 - i]; };
    const P r = from_end(0).right(), l = from_end(0).left();
    const std::int64_t dr = ground_mm(g_, r.x, r.z) - r.y, dl = ground_mm(g_, l.x, l.z) - l.y;
    std::int64_t along = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0) along += plan_distance(from_end(i).c, from_end(i - 1).c);
        const std::int64_t w = kFootMm - along;
        if (w <= 0) break;
        const std::int64_t up_right = rdiv(dr * w, kFootMm), up_left = rdiv(dl * w, kFootMm);
        Section& q = from_end(i);
        q.c.y += rdiv(up_right + up_left, 2);
        q.oy += rdiv(up_right - up_left, 2);
        if (i == 0) {   // exactly on the ground, whatever the halves rounded to
            q.c.y = rdiv(r.y + dr + l.y + dl, 2);
            q.oy = r.y + dr - q.c.y;
        }
    }
}

// Point k of kTubeFaces round the underside, from the right edge down to the
// middle and up to the left edge.
std::uint32_t Builder::tube_vert(const Section& q, int k) {
    std::int64_t c, s;
    cos_sin_q30(kTurn / 2 * k / kTubeFaces, &c, &s);
    return vert({polar(q.c.x, q.ox, c), polar(q.c.y, q.oy, c) - rdiv(q.depth * s, std::int64_t(1) << 30), polar(q.c.z, q.oz, c)});
}

// The faces between two sections' points: the underside outward, the top up.
void Builder::tube_strip(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
    for (int k = 0; k < kTubeFaces; ++k) quad(a[k], b[k], b[k + 1], a[k + 1], 0);
    quad(a[kTubeFaces], b[kTubeFaces], b[0], a[0], 0);
}

// Level sheets inside the tube, at most kNavFillMm apart, for the navmesh
// (StaticExtras::nav_fill): 3% in from the underside, so none shows outside it.
void Builder::fill_between(const Section& a, const Section& b) {
    const std::int64_t n = (p_.deck_mm + kNavFillMm - 1) / kNavFillMm;
    std::vector<std::int32_t>& v = out_.nav_fill.vertices_mm;
    for (std::int64_t w = 1; w < n; ++w) {
        const std::int64_t wide_q16 = isqrt((n * n - w * w) << 32) / n * 97 / 100;
        const std::uint32_t first = static_cast<std::uint32_t>(v.size() / 3);
        for (const auto& [q, side] : {std::pair{&a, 1}, std::pair{&b, 1}, std::pair{&b, -1}, std::pair{&a, -1}}) {
            v.push_back(static_cast<std::int32_t>(q->c.x + side * rdiv(q->ox * wide_q16, 65536)));
            v.push_back(static_cast<std::int32_t>(q->c.y + side * rdiv(q->oy * wide_q16, 65536) - q->depth * w / n));
            v.push_back(static_cast<std::int32_t>(q->c.z + side * rdiv(q->oz * wide_q16, 65536)));
        }
        out_.nav_fill.indices.insert(out_.nav_fill.indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
    }
}

// One closed body along the sections: flat on top, round below, its near end
// cut off upright, its far end likewise or rounded off by half a bowl.
void Builder::half_tube(const std::vector<Section>& secs, TubeEnd far_end) {
    std::vector<std::vector<std::uint32_t>> v;
    for (const Section& q : secs) {
        v.emplace_back();
        for (int k = 0; k <= kTubeFaces; ++k) v.back().push_back(tube_vert(q, k));
    }
    for (std::size_t i = 0; i + 1 < secs.size(); ++i) {
        tube_strip(v[i], v[i + 1]);
        fill_between(secs[i], secs[i + 1]);
    }
    const std::vector<std::uint32_t>&start = v.front(), &end = v.back();
    for (int k = 1; k < kTubeFaces; ++k) tri(start[0], start[k], start[k + 1], 0);
    if (far_end == TubeEnd::kFlat) {
        for (int k = 1; k < kTubeFaces; ++k) tri(end[0], end[k + 1], end[k], 0);
        return;
    }
    // The section's right half swept half a turn round its middle to the left
    // half; both halves and the lowest point are the section's own vertices.
    constexpr int kHalf = kTubeFaces / 2, kSweep = kTubeFaces;
    const Section& e = secs.back();
    std::vector<std::vector<std::uint32_t>> sweep(kSweep + 1);
    for (int j = 0; j <= kSweep; ++j) {
        std::int64_t c, s;
        cos_sin_q30(kTurn / 2 * j / kSweep, &c, &s);
        const Section q{e.c, polar(0, e.ox, c) + polar(0, -e.oz, s), polar(0, e.oy, c), polar(0, e.oz, c) + polar(0, e.ox, s), e.depth};
        for (int k = 0; k < kHalf; ++k) sweep[j].push_back(j == 0 ? end[k] : j == kSweep ? end[kTubeFaces - k] : tube_vert(q, k));
        sweep[j].push_back(end[kHalf]);
    }
    for (int j = 0; j < kSweep; ++j) {
        const std::vector<std::uint32_t>&a = sweep[j], &b = sweep[j + 1];
        for (int k = 0; k + 1 < kHalf; ++k) quad(a[k], b[k], b[k + 1], a[k + 1], 0);
        tri(a[kHalf - 1], b[kHalf - 1], end[kHalf], 0);
        if (j > 0) tri(end[0], a[0], b[0], +1);
    }
}

// A layer spiral's lower ring: a half tube all the way round.
void Builder::closed_ring(std::int64_t cx, std::int64_t cz, std::int64_t y, std::int64_t middle, std::int64_t half_width) {
    const std::int64_t round = (middle * kTwoPiQ32) >> 32, n = (round + kSectionMm - 1) / kSectionMm;
    std::vector<Section> secs;
    std::vector<std::vector<std::uint32_t>> v;
    for (std::int64_t i = 0; i < n; ++i) {
        std::int64_t c, s;
        cos_sin_q30(i * kTurn / n, &c, &s);   // going round this way, outward is on the right
        secs.push_back({{polar(cx, middle, c), y, polar(cz, middle, s)}, polar(0, half_width, c), 0, polar(0, half_width, s), p_.deck_mm});
        v.emplace_back();
        for (int k = 0; k <= kTubeFaces; ++k) v.back().push_back(tube_vert(secs.back(), k));
    }
    for (std::size_t i = 0; i < secs.size(); ++i) {
        const std::size_t w = (i + 1) % secs.size();
        tube_strip(v[i], v[w]);
        fill_between(secs[i], secs[w]);
    }
}

// A platform: a flat round top, half an ellipsoid below.
void Builder::bowl(std::int64_t cx, std::int64_t cz, std::int64_t y, std::int64_t r, std::int64_t depth, int segments, int rows) {
    const std::uint32_t top = vert({cx, y, cz}), low = vert({cx, y - depth, cz});
    std::vector<std::vector<std::uint32_t>> v;   // from the rim down
    for (int i = 0; i < rows; ++i) {
        std::int64_t across, down;
        cos_sin_q30(kTurn / 4 * i / rows, &across, &down);
        const std::int64_t row_r = polar(0, r, across), row_y = y - polar(0, depth, down);
        v.emplace_back();
        for (int k = 0; k < segments; ++k) {
            std::int64_t c, s;
            cos_sin_q30(k * kTurn / segments, &c, &s);
            v.back().push_back(vert({polar(cx, row_r, c), row_y, polar(cz, row_r, s)}));
        }
    }
    for (int k = 0; k < segments; ++k) {
        const int w = (k + 1) % segments;
        tri(top, v[0][k], v[0][w], +1);
        for (int i = 0; i + 1 < rows; ++i) quad(v[i + 1][k], v[i][k], v[i][w], v[i + 1][w], 0);
        tri(low, v.back()[k], v.back()[w], -1);
    }
}

std::int64_t Builder::platform_radius(std::int32_t k) const {
    return canopy_platform_radius_mm(s_.nodes[static_cast<std::size_t>(k)], p_);
}

void Builder::road(const CanopyRoad& r) {
    const auto& c = r.ctrl_mm;
    const std::int64_t chord = isqrt((static_cast<std::int64_t>(c[3][0]) - c[0][0]) * (static_cast<std::int64_t>(c[3][0]) - c[0][0]) +
        (static_cast<std::int64_t>(c[3][1]) - c[0][1]) * (static_cast<std::int64_t>(c[3][1]) - c[0][1]));
    const std::int64_t n = std::clamp<std::int64_t>(chord / kLineStepMm, 8, 1200), n3 = n * n * n;
    std::vector<P> pts;
    for (std::int64_t i = 0; i <= n; ++i) {
        const std::int64_t u = n - i, w0 = u * u * u, w1 = 3 * u * u * i, w2 = 3 * u * i * i, w3 = i * i * i;
        const std::int64_t x = rdiv(w0 * c[0][0] + w1 * c[1][0] + w2 * c[2][0] + w3 * c[3][0], n3);
        const std::int64_t z = rdiv(w0 * c[0][1] + w1 * c[1][1] + w2 * c[2][1] + w3 * c[3][1], n3);
        const std::int64_t q = i * (kCanopyRoadSamples - 1), k = std::min<std::int64_t>(q / n, kCanopyRoadSamples - 2), f = q - k * n;
        pts.push_back({x, r.y_mm[k] + rdiv(static_cast<std::int64_t>(r.y_mm[k + 1] - r.y_mm[k]) * f, n), z});
    }
    auto distance = [&](std::int32_t node, const P& pt) {
        const CanopyNode& nd = s_.nodes[static_cast<std::size_t>(node)];
        return plan_distance(pt, {nd.x_mm, 0, nd.z_mm});
    };
    // Between two platforms: level on each and a little past its edge (3 m, or
    // a tenth of a short gap between them), so the slope starts outside; from
    // there the curve's own heights plus a correction growing linearly along
    // the curve from the first platform's to the second's. The rise the curve made under the
    // platforms is spread over the whole span between them -- the least steep
    // a road can be that joins both with no step (K6: two 5 m fades on a
    // short road from a wide disc made a 30-degree ramp Recast cut).
    std::vector<std::int64_t> len(pts.size(), 0);
    for (std::size_t i = 1; i < pts.size(); ++i) len[i] = len[i - 1] + plan_distance(pts[i], pts[i - 1]);
    std::int64_t ia = -1, ib = -1, past = r.to >= 0 ? 0 : kLevelPastMm;
    const auto find_edges = [&] {
        ia = 0;
        while (ia <= n && distance(r.from, pts[static_cast<std::size_t>(ia)]) <= platform_radius(r.from) + past) ++ia;
        ib = n;
        while (ib >= 0 && distance(r.to, pts[static_cast<std::size_t>(ib)]) <= platform_radius(r.to) + past) --ib;
    };
    if (r.to >= 0) {
        find_edges();
        if (ia <= ib) {
            past = std::min<std::int64_t>(kLevelPastMm, (len[static_cast<std::size_t>(ib)] - len[static_cast<std::size_t>(ia)]) / 10);
            find_edges();
        }
    }
    if (r.to >= 0 && ia <= ib) {
        const std::int64_t ya = s_.nodes[static_cast<std::size_t>(r.from)].y_mm, yb = s_.nodes[static_cast<std::size_t>(r.to)].y_mm;
        const std::int64_t ca = ya - pts[static_cast<std::size_t>(ia)].y, cb = yb - pts[static_cast<std::size_t>(ib)].y;
        const std::int64_t span = std::max<std::int64_t>(1, len[static_cast<std::size_t>(ib)] - len[static_cast<std::size_t>(ia)]);
        for (std::int64_t i = 0; i <= n; ++i) {
            P& pt = pts[static_cast<std::size_t>(i)];
            if (i < ia) pt.y = ya;
            else if (i > ib) pt.y = yb;
            else pt.y += ca + rdiv((cb - ca) * (len[static_cast<std::size_t>(i)] - len[static_cast<std::size_t>(ia)]), span);
        }
    } else if (r.to < 0) {
        // A ground ramp: level a little past its platform, then one grade down
        // to its foot. (Fading into the curve's own heights over 20 m made its
        // top twice as steep as the rest: 146 m of ramp at 18% with 35% in it.)
        std::size_t top = 0;
        while (top + 1 < pts.size() && distance(r.from, pts[top]) <= platform_radius(r.from) + past) ++top;
        const std::int64_t ya = s_.nodes[static_cast<std::size_t>(r.from)].y_mm, yb = pts.back().y;
        const std::int64_t down = std::max<std::int64_t>(1, len.back() - len[top]);
        for (std::size_t i = 0; i < pts.size(); ++i) pts[i].y = i <= top ? ya : ya + rdiv((yb - ya) * (len[i] - len[top]), down);
    } else {
        // Platforms that overlap along the curve: level within each, fading
        // back to the curve's own heights over 20 m (at most half of what lies
        // between them).
        const CanopyNode& nb = s_.nodes[static_cast<std::size_t>(r.to)];
        const std::int64_t between = distance(r.from, {nb.x_mm, 0, nb.z_mm}) - std::max<std::int64_t>(0, platform_radius(r.from)) -
            std::max<std::int64_t>(0, platform_radius(r.to));
        const std::int64_t fade = std::clamp<std::int64_t>(between / 2, 1, kBlendFadeMm);
        for (P& pt : pts) {
            std::int64_t dy = 0;
            for (const std::int32_t node : {r.from, r.to}) {
                if (node < 0) continue;
                const std::int64_t rp = platform_radius(node) + past, d = distance(node, pt);
                const CanopyNode& nd = s_.nodes[static_cast<std::size_t>(node)];
                const std::int64_t w = d <= rp ? 65536 : std::max<std::int64_t>(0, 65536 - (d - rp) * 65536 / fade);
                dy += rdiv(w * (nd.y_mm - pt.y), 65536);
            }
            pt.y += dy;
        }
    }
    for (P& pt : pts) pt.y -= kSinkMm;
    // At a tree the road grows out of the trunk: on from the ring's edge, bending
    // towards the trunk's middle, until its whole width is inside the trunk.
    const std::int64_t hw = p_.road_width_mm / 2, deep = std::max<std::int64_t>(0, p_.trunk_radius_mm - 1500);
    const std::int64_t end_r = isqrt(std::max<std::int64_t>(0, deep * deep - hw * hw));
    const auto into_trunk = [&](std::int32_t node, const P& last, const P& before) {
        std::vector<P> more;
        if (node < 0 || s_.nodes[static_cast<std::size_t>(node)].kind != CanopyNodeKind::kAnchor) return more;
        const CanopyNode& nd = s_.nodes[static_cast<std::size_t>(node)];
        const std::int64_t d = distance(node, last), reach = (d - end_r) / 2, step = std::max<std::int64_t>(1, plan_distance(last, before));
        if (reach <= 0) return more;
        const P bend{last.x + rdiv((last.x - before.x) * reach, step), last.y, last.z + rdiv((last.z - before.z) * reach, step)};
        const P end{nd.x_mm + rdiv((last.x - nd.x_mm) * end_r, d), last.y, nd.z_mm + rdiv((last.z - nd.z_mm) * end_r, d)};
        const std::int64_t m = std::max<std::int64_t>(4, 2 * reach / kLineStepMm);
        for (std::int64_t i = 1; i <= m; ++i) {
            const std::int64_t u = m - i, w0 = u * u, w1 = 2 * u * i, w2 = i * i;
            more.push_back({rdiv(w0 * last.x + w1 * bend.x + w2 * end.x, m * m), last.y, rdiv(w0 * last.z + w1 * bend.z + w2 * end.z, m * m)});
        }
        return more;
    };
    std::vector<P> whole = into_trunk(r.from, pts[0], pts[4]);
    std::reverse(whole.begin(), whole.end());
    whole.insert(whole.end(), pts.begin(), pts.end());
    const std::vector<P> tail = into_trunk(r.to, pts[pts.size() - 1], pts[pts.size() - 5]);
    whole.insert(whole.end(), tail.begin(), tail.end());
    Line line(std::move(whole));
    line.round_off(past > 0 ? std::min(past, kRoundOffMm) : kRoundOffMm / 2);
    std::vector<Section> secs = sections(line, hw);
    // Over a tree's spiral the road is no deeper than leaves room to walk
    // there; past the ring it gains its full depth again, 1 m every 3 m.
    for (const std::int32_t node : {r.from, r.to}) {
        if (node < 0 || s_.nodes[static_cast<std::size_t>(node)].kind != CanopyNodeKind::kAnchor) continue;
        const CanopyNode& nd = s_.nodes[static_cast<std::size_t>(node)];
        const Climb& climb = climbs_[static_cast<std::size_t>(nd.anchor)];
        if (!climb.built || nd.layer != s_.anchors[static_cast<std::size_t>(nd.anchor)].high) continue;
        const std::int64_t at_ring = road_depth_at(climb, node == r.from ? pts.front() : pts.back());
        const std::int64_t rim = ring_middle() + ring_half_width();
        for (Section& q : secs) q.depth = std::min(q.depth, at_ring + std::max<std::int64_t>(0, distance(node, q.c) - rim) / 3);
    }
    if (r.to < 0) foot(&secs, false);
    // The steepest stretch a walker meets along the road.
    for (std::size_t i = 1; i < secs.size(); ++i) {
        const std::int64_t h = plan_distance(secs[i].c, secs[i - 1].c);
        if (h <= 0) continue;
        const std::int64_t g = std::abs(secs[i].c.y - secs[i - 1].c.y) * 65536 / h;
        if (g > st_.max_road_grade_q16) {
            st_.max_road_grade_q16 = static_cast<std::int32_t>(std::min<std::int64_t>(g, INT32_MAX));
            st_.max_road_grade_road = static_cast<std::int32_t>(&r - s_.roads.data());
        }
    }
    half_tube(secs, TubeEnd::kFlat);
    // Junctions: each end against its platform's height (or the ground at a ramp's foot, at both edges).
    for (const auto& [node, end] : {std::pair{r.from, std::size_t{0}}, std::pair{r.to, secs.size() - 1}}) {
        if (node >= 0) {
            step(secs[end].c.y, s_.nodes[static_cast<std::size_t>(node)].y_mm, "road end vs platform");
        } else {
            step(secs[end].right().y, ground_mm(g_, secs[end].right().x, secs[end].right().z), "ramp foot vs ground");
            step(secs[end].left().y, ground_mm(g_, secs[end].left().x, secs[end].left().z), "ramp foot vs ground");
        }
    }
}

// The depth of a road that meets the upper ring at `outside`: what leaves room
// over the spiral's last pass under it, on the side where the spiral is higher.
std::int64_t Builder::road_depth_at(const Climb& climb, const P& outside) const {
    constexpr int kSteps = 360;
    std::int64_t angle = 0, best = std::numeric_limits<std::int64_t>::min();
    for (int k = 0; k < kSteps; ++k) {
        std::int64_t c, s;
        cos_sin_q30(k * kTurn / kSteps, &c, &s);
        const std::int64_t dot = (outside.x - climb.cx) * c + (outside.z - climb.cz) * s;
        if (dot > best) { best = dot; angle = k * kTurn / kSteps; }
    }
    // How far along the climb its last pass there is, then half a road on.
    const std::int64_t back = (((climb.th0 + climb.dir * climb.span - angle) * climb.dir) % kTurn + kTurn) % kTurn;
    const std::int64_t half_road = (p_.road_width_mm / 2) * kTurn / ((ring_middle() * kTwoPiQ32) >> 32);
    const std::int64_t along = climb.span - back;
    return depth_in(climb.yhi - climb.height(back > half_road ? along + half_road : along));
}

Climb Builder::plan_climb(std::size_t a) const {
    const CanopyAnchor& an = s_.anchors[a];
    Climb climb;
    std::int32_t node[3] = {-1, -1, -1};   // per layer
    for (std::size_t k = 0; k < s_.nodes.size(); ++k)
        if (s_.nodes[k].kind == CanopyNodeKind::kAnchor && s_.nodes[k].anchor == static_cast<std::int32_t>(a))
            node[s_.nodes[k].layer] = static_cast<std::int32_t>(k);
    if (node[an.high] < 0 || (an.low > 0 && node[an.low] < 0)) return climb;
    const std::int64_t cx = an.x_mm, cz = an.z_mm;
    const std::int64_t rm = ring_middle();
    const std::int64_t yhi = s_.nodes[static_cast<std::size_t>(node[an.high])].y_mm;
    const std::int64_t ylo0 = an.low > 0 ? s_.nodes[static_cast<std::size_t>(node[an.low])].y_mm : ground_mm(g_, cx, cz);
    // A layer spiral takes a turn at least: with less, a road on its upper ring
    // more often hung low over its last stretch (648 m maps, seeds 1-12: 5 of
    // 138 spirals cut there, 3 of 142 with a full turn).
    const std::int64_t span = std::max<std::int64_t>(an.low > 0 ? kTurn : kTurn / 4, (yhi - ylo0) * kTurn / canopy_spiral_rise_per_turn_mm(p_));
    // Where the spiral is too low under a ring: the mouth cut out of the upper
    // ring, and on the lower ring the stretch roads should not join (spec
    // §19.4; a 0.3 turn mouth left 2.2 m, which Recast's voxels cut below the
    // 2 m agent: a layer spiral at +-20 m relief was unreachable).
    const std::int64_t open = canopy_spiral_mouth_q24(p_);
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
    std::int64_t c0, s0;
    cos_sin_q30(th0, &c0, &s0);
    const std::int64_t ylo = an.low > 0 ? ylo0 : ground_mm(g_, polar(cx, rm, c0), polar(cz, rm, s0));
    return {true, an.low == 0, cx, cz, ylo, yhi, th0, span, dir};
}

void Builder::spiral(const Climb& climb) {
    if (!climb.built) return;
    const auto& [built, from_ground, cx, cz, ylo, yhi, th0, span, dir] = climb;
    const std::int64_t rm = ring_middle(), half_width = ring_half_width(), th1 = th0 + dir * span, open = canopy_spiral_mouth_q24(p_);
    if (!from_ground) closed_ring(cx, cz, ylo, rm, half_width);
    // The spiral and what the mouth leaves of the upper ring are one tube,
    // so they meet with no gap and no edge (a separate ring once left up to
    // 2 m between them: 2026-12-04). It ends rounded off at the mouth.
    std::vector<P> pts;
    const std::int64_t climb_n = std::max<std::int64_t>(48, ((rm * kTwoPiQ32) >> 32) * span / kTurn / kLineStepMm);
    const std::int64_t level = kTurn - open, level_n = std::max<std::int64_t>(16, ((rm * kTwoPiQ32) >> 32) * level / kTurn / kLineStepMm);
    const auto put = [&](std::int64_t angle, std::int64_t y) {
        std::int64_t c, s;
        cos_sin_q30(angle, &c, &s);
        pts.push_back({polar(cx, rm, c), y, polar(cz, rm, s)});
    };
    for (std::int64_t i = 0; i <= climb_n; ++i) put(th0 + (th1 - th0) * i / climb_n, climb.height(span * i / climb_n));   // either way round (dir)
    for (std::int64_t i = 1; i <= level_n; ++i) put(th1 + dir * (level * i / level_n), yhi);
    Line line(std::move(pts));
    line.round_off(kRoundOffMm);
    std::vector<Section> secs = sections(line, half_width);
    // What this passes over: itself a turn earlier, or a layer spiral's lower ring.
    const std::int64_t last = static_cast<std::int64_t>(secs.size()) - 1;
    for (std::int64_t i = 0; i <= last; ++i) {
        const std::int64_t along = (span + level) * i / last;
        Section& q = secs[static_cast<std::size_t>(i)];
        if (along >= kTurn) q.depth = depth_in(q.c.y - climb.height(along - kTurn));
        else if (!from_ground) q.depth = depth_in(q.c.y - ylo);
    }
    if (from_ground) foot(&secs, true);
    half_tube(secs, TubeEnd::kRound);
    if (from_ground) {
        step(secs[0].right().y, ground_mm(g_, secs[0].right().x, secs[0].right().z), "entrance spiral foot vs ground");
        step(secs[0].left().y, ground_mm(g_, secs[0].left().x, secs[0].left().z), "entrance spiral foot vs ground");
    }
}

bool Builder::run(std::string* error) {
    out_ = StaticExtras{};
    st_ = CanopyGeometryStats{};
    if (p_.road_width_mm <= 0 || p_.deck_mm <= 0 || p_.trunk_radius_mm <= 0 || p_.ring_band_mm <= 0 || p_.spiral_grade_q16 <= 0) {
        *error = "canopy geometry: parameters out of range";
        return false;
    }
    for (std::size_t a = 0; a < s_.anchors.size(); ++a) climbs_.push_back(plan_climb(a));
    for (const CanopyRoad& r : s_.roads) road(r);
    for (std::size_t k = 0; k < s_.nodes.size(); ++k) {
        const CanopyNode& n = s_.nodes[k];
        if (n.kind == CanopyNodeKind::kDisc)
            bowl(n.x_mm, n.z_mm, n.y_mm, n.disc_radius_mm,
                std::max<std::int64_t>(p_.deck_mm + kDiscDeeperMm, n.disc_radius_mm * kDiscDepthPercent / 100), kDiscSegments, kDiscRows);
        else if (n.kind != CanopyNodeKind::kAnchor)
            bowl(n.x_mm, n.z_mm, n.y_mm, p_.road_width_mm / 2 + kCanopyPadMarginMm, p_.deck_mm + kPadDeeperMm, kPadSegments, kPadRows);
    }
    for (const Climb& climb : climbs_) spiral(climb);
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
