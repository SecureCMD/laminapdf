// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "fastpath/fast_clip_rings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <numbers>
#include <unordered_map>

namespace leyenda::fastpath {

namespace {

struct V2 {
    double x, y;
};
inline V2 operator-(V2 a, V2 b) { return {a.x - b.x, a.y - b.y}; }
inline V2 operator+(V2 a, V2 b) { return {a.x + b.x, a.y + b.y}; }
inline V2 operator*(V2 a, double t) { return {a.x * t, a.y * t}; }
inline double cross(V2 a, V2 b) { return a.x * b.y - a.y * b.x; }
inline double dot(V2 a, V2 b) { return a.x * b.x + a.y * b.y; }
inline V2 half(V2 a, V2 b) { return {(a.x + b.x) * 0.5, (a.y + b.y) * 0.5}; }
bool finite(V2 p) { return std::isfinite(p.x) && std::isfinite(p.y); }

// One piece of an outline: a line (b == a, c == d) or a cubic curve.
struct Curve {
    V2 a, b, c, d;
};

constexpr int kSectors = 64;  // angular sectors around the point, each settled on its own (on any thread)
constexpr int kOctant = kSectors / 8;
constexpr double kRingsTolerance = 1.0 / 64;  // flatness of the chords, in device pixels

// tan(k pi / (4 kOctant)), k = 1..kOctant - 1: the sector boundaries within an octant.
struct OctantSplits {
    double t[kOctant - 1];
    OctantSplits() {
        for (int k = 1; k < kOctant; ++k) t[k - 1] = std::tan(k * std::numbers::pi / (4 * kOctant));
    }
};
const OctantSplits kSplits;

// v relative to the point; sector s spans angles [-pi + 2 pi s / kSectors, -pi + 2 pi (s + 1) / kSectors).
int sectorAt(V2 v) {
    static_assert(kSectors % 8 == 0 && kSectors >= 16, "whole sectors to an octant");
    const double ax = std::abs(v.x), ay = std::abs(v.y);
    const bool flat = ax >= ay;
    const double t = flat ? (ax > 0 ? ay / ax : 0) : ax / ay;
    const int k = int(std::upper_bound(kSplits.t, kSplits.t + kOctant - 1, t) - kSplits.t);  // in sectors
    const double a = flat ? k + 0.5 : 2 * kOctant - 0.5 - k;  // the angle in the first quadrant, mid-sector
    const double half = 4 * kOctant;                           // half a turn
    const double th = v.x >= 0 ? (v.y >= 0 ? a : -a) : (v.y >= 0 ? half - a : a - half);
    return std::clamp(int(th + half), 0, kSectors - 1);
}
V2 rayOf(int s) {
    const double t = -std::numbers::pi + 2 * std::numbers::pi * (s % kSectors) / kSectors;
    return {std::cos(t), std::sin(t)};
}
// Whether a curve turns one way around o by less than half a turn (its control points do): then so does every
// piece of it, and the rays from o through its ends bound it.
bool oneWay(V2 o, const Curve& k) {
    const V2 a = k.a - o, b = k.b - o, c = k.c - o, d = k.d - o;
    // within rounding of the points' own size: a control point on its end point, or on the chord
    auto ahead = [](V2 u, V2 v) { return cross(u, v) >= -1e-12 * (dot(u, u) + dot(v, v)); };
    return ahead(a, b) && ahead(b, c) && ahead(c, d) && ahead(a, c) && ahead(b, d) && cross(a, d) > 0;
}

}  // namespace

// Settles a run in one sector: its front (a polyline from the sector's first ray to its last, by angle), and the
// pieces cut away from it so far.
class Wedge {
public:
    struct Piece {
        float x0, y0, x1, y1;
        uint32_t cin, cout;
    };
    Wedge(std::vector<Piece>& out, V2 o, int w, int h, double tol, int64_t budget, int s)
        : out_(out), o_(o), w_(w), h_(h), tol_(tol), budget_(budget), s_(s), r0_(rayOf(s)), r1_(rayOf(s + 1)) {
        f_.push_back({rectHit(r0_), 0});
        const V2 corner[4] = {{0, 0}, {double(w), 0}, {double(w), double(h)}, {0, double(h)}};
        V2 in[4];
        int nin = 0;
        for (const V2& c : corner)
            if (cross(r0_, c - o_) > 0 && cross(c - o_, r1_) > 0) in[nin++] = c;
        for (int i = 1; i < nin; ++i)  // at most four, by angle around o
            for (int j = i; j > 0 && cross(in[j] - o_, in[j - 1] - o_) > 0; --j) std::swap(in[j], in[j - 1]);
        for (int k = 0; k < nin; ++k) f_.push_back({in[k], 0});
        f_.push_back({rectHit(r1_), 0});
        support();
    }

    void fill(uint32_t colour) { cur_ = colour; }

    // A clip: n curves (8 floats each, the angle around o increasing along them, each turning one way by less
    // than half a turn); first[s]: the curve that crosses into sector s. False: the run gives up.
    bool clip(const float* cv, uint32_t n, const uint16_t* first) {
        if (++work_ > budget_) return fail("work budget");
        const int nc = int(n);
        const int fa = first[s_], fb = first[(s_ + 1) % kSectors];
        const int cnt = std::min(nc, (fb - fa + nc) % nc + 3);  // one more each side: sectors found by angle
        const int k0 = (fa - 1 + nc) % nc;
        in_.clear();
        bool beyond = true;
        for (int t = 0; t < cnt; ++t) {
            const float* q = cv + 8 * size_t((k0 + t) % nc);
            const Curve c{{q[0], q[1]}, {q[2], q[3]}, {q[4], q[5]}, {q[6], q[7]}};
            if (!(cross(r0_, c.d - o_) > 0 && cross(r1_, c.a - o_) < 0)) {  // not in the sector
                if (!in_.empty()) break;
                continue;
            }
            in_.push_back(c);
            beyond = beyond && past(c);
        }
        if (in_.empty()) return fail("outline misses a sector");
        if (beyond) return true;
        if (!flatten()) return false;
        const size_t m = chain_.size();
        if (m < 2 || !(cross(r0_, chain_[0] - o_) <= 0 && cross(r0_, chain_[1] - o_) > 0) ||
            !(cross(r1_, chain_[m - 2] - o_) < 0 && cross(r1_, chain_[m - 1] - o_) >= 0))
            return fail("outline out of order in a sector");
        chain_[0] = onRay(chain_[0], chain_[1], r0_);
        chain_[m - 1] = onRay(chain_[m - 2], chain_[m - 1], r1_);
        bool near = false;
        for (const V2& p : chain_) near = near || dot(nrm_, p - o_) <= limit_;
        if (!near) return true;
        if (merge()) support();
        return work_ <= budget_ || fail("work budget");
    }

    // The curves as chords flat to tol_, from the last point before the first ray to the first after the last.
    bool flatten() {
    chain_.clear();
    for (const Curve& c : in_) {
        const double m = std::sqrt(std::max(dot(c.a - c.b * 2 + c.c, c.a - c.b * 2 + c.c),
                                            dot(c.b - c.c * 2 + c.d, c.b - c.c * 2 + c.d)));
        const double want = std::ceil(std::sqrt(0.75 * m / tol_));  // chord error <= h^2 / 8 * max |B''|
        if (!(want <= 65536)) return fail("curve too long");
        const int np = std::max(1, int(want));
        const V2 b1 = (c.b - c.a) * 3, c1 = (c.c - c.b) * 3 - b1, d1 = c.d - c.a - b1 - c1;
        auto at = [&](int i) {
            if (i == 0) return c.a;
            if (i == np) return c.d;
            const double t = double(i) / np;
            return c.a + (b1 + (c1 + d1 * t) * t) * t;
        };
        int lo = 0, hi = np;
        if (cross(r0_, c.a - o_) < 0) {  // the last point at or before the first ray
            int l = 0, u = np;
            while (u - l > 1) {
                const int mid = (l + u) / 2;
                if (cross(r0_, at(mid) - o_) > 0) u = mid;
                else l = mid;
            }
            lo = l;
        }
        if (cross(r1_, c.d - o_) > 0) {  // the first point at or after the last ray
            int l = lo, u = np;
            while (u - l > 1) {
                const int mid = (l + u) / 2;
                if (cross(r1_, at(mid) - o_) >= 0) u = mid;
                else l = mid;
            }
            hi = u;
        }
        for (int i = lo; i <= hi; ++i) {
            const V2 p = at(i);
            if (i == 0 && !chain_.empty() && chain_.back().x == p.x && chain_.back().y == p.y) continue;
            chain_.push_back(p);
        }
        work_ += hi - lo + 1;
    }
        return true;
    }

    // The pieces left at the end hold the last colour inside.
    void finish() {
        for (size_t k = 0; k + 1 < f_.size(); ++k) cut(f_[k].p, f_[k + 1].p, f_[k].col);
    }

    int64_t work() const { return work_; }
    const char* why() const { return why_; }

private:
    struct Node {
        V2 p;
        uint32_t col;  // the colour beyond the piece from this point to the next
    };

    bool fail(const char* why) {
        why_ = why;
        return false;
    }
    V2 rectHit(V2 r) const {
        double t = INFINITY;
        if (r.x > 1e-15) t = std::min(t, (w_ - o_.x) / r.x);
        if (r.x < -1e-15) t = std::min(t, -o_.x / r.x);
        if (r.y > 1e-15) t = std::min(t, (h_ - o_.y) / r.y);
        if (r.y < -1e-15) t = std::min(t, -o_.y / r.y);
        return o_ + r * t;
    }
    // Where the line through u and v meets the ray from o along dir.
    V2 onRay(V2 u, V2 v, V2 dir) const {
        const V2 e = v - u;
        const double den = cross(dir, e);
        if (std::abs(den) < 1e-300) return u;
        return o_ + dir * (cross(u - o_, e) / den);
    }
    // Where segment g0 g1 meets the line through h0 h1 (clamped to the segment).
    static V2 meet(V2 g0, V2 g1, V2 h0, V2 h1) {
        const V2 e = g1 - g0, f = h1 - h0;
        const double den = cross(e, f);
        if (std::abs(den) < 1e-300) return g0;
        return g0 + e * std::clamp(cross(h0 - g0, f) / den, 0.0, 1.0);
    }
    // A line beyond the whole front, seen from o: points farther out than it along both rays are beyond it.
    void support() {
        const V2 e = f_.back().p - f_.front().p;
        nrm_ = {e.y, -e.x};  // away from o
        double lim = 0;
        for (const Node& k : f_) lim = std::max(lim, dot(nrm_, k.p - o_));
        limit_ = lim * (1 + 1e-12) + 1e-12;
        if (!(dot(nrm_, r0_) > 0 && dot(nrm_, r1_) > 0 && lim > 0)) limit_ = INFINITY;  // no such line: test it all
    }
    // Whether the part of curve c in the sector lies beyond that line. A curve bowing away from o lies beyond its
    // chord on every ray, so the chord's part in the sector will do, or else those of its halves (which bow
    // away too), a few times over; any other curve by its control points.
    bool past(const Curve& c, int depth = 4) const {
        const V2 a = c.a - o_, b = c.b - o_, cc = c.c - o_, d = c.d - o_, ch = d - a;
        if (cross(ch, b - a) <= 0 && cross(ch, cc - a) <= 0) {
            const V2 pa = cross(r0_, a) >= 0 ? a : onRay(c.a, c.d, r0_) - o_;
            const V2 pd = cross(r1_, d) <= 0 ? d : onRay(c.a, c.d, r1_) - o_;
            if (dot(nrm_, pa) > limit_ && dot(nrm_, pd) > limit_) return true;
            if (depth == 0 || (c.b.x == c.a.x && c.b.y == c.a.y && c.c.x == c.d.x && c.c.y == c.d.y)) return false;  // a line
            const V2 q01 = half(c.a, c.b), q12 = half(c.b, c.c), q23 = half(c.c, c.d);
            const V2 q012 = half(q01, q12), q123 = half(q12, q23), m = half(q012, q123);
            const bool inL = cross(r0_, m - o_) > 0, inR = cross(r1_, m - o_) < 0;  // the halves that meet the sector
            return (!inL || past({c.a, q01, q012, m}, depth - 1)) && (!inR || past({m, q123, q23, c.d}, depth - 1));
        }
        return dot(nrm_, a) > limit_ && dot(nrm_, b) > limit_ && dot(nrm_, cc) > limit_ && dot(nrm_, d) > limit_;
    }

    // A piece of the front cut away: colour difference integrated once.
    void cut(V2 a, V2 b, uint32_t beyond) {
        if (beyond == cur_ || a.y == b.y) return;
        out_.push_back({float(a.x), float(a.y), float(b.x), float(b.y), cur_, beyond});
    }

    // Whether the chain h comes nearer than the front anywhere: at the points of each, against the other's
    // piece at that angle (between them both are straight). Only then is it merged.
    bool cuts(const std::vector<V2>& h) const {
        const size_t hn = h.size() - 1, gn = f_.size() - 1;
        size_t gi = 0, hj = 0;
        auto inside = [&](V2 p, V2 u, V2 v) {  // p on o's side of the line u v
            const V2 e = v - u;
            return cross(e, p - u) > 1e-12 * (1 + dot(e, e));
        };
        if (inside(h[0], f_[0].p, f_[1].p)) return true;
        while (gi < gn && hj < hn) {
            const V2 g1 = f_[gi + 1].p;
            if (cross(g1 - o_, h[hj + 1] - o_) >= 0) {  // a point of the front first
                const V2 u = h[hj], v = h[hj + 1], e = v - u;
                if (cross(e, g1 - u) < -1e-12 * (1 + dot(e, e))) return true;  // beyond the chain
                ++gi;
            } else {
                if (inside(h[hj + 1], f_[gi].p, g1)) return true;
                ++hj;
            }
        }
        return false;
    }

    // The front and the chain (both from the first ray to the last, by angle): the nearer of the two at every
    // angle. What the chain cuts away of the front gets its colour difference. True: the front changed.
    bool merge() {
        const auto& h = chain_;
        const auto& g = f_;
        const size_t hn = h.size() - 1, gn = g.size() - 1;
        work_ += int64_t(gn + hn);
        if (!cuts(h)) return false;
        auto nearer = [&](V2 gp, V2 hp) {
            const double rg = dot(gp - o_, gp - o_), rh = dot(hp - o_, hp - o_);
            return rh < rg * (1 - 1e-12) - 1e-18;
        };
        e_.clear();
        auto emit = [&](V2 p, uint32_t col) {
            if (!e_.empty() && std::abs(e_.back().p.x - p.x) < 1e-12 && std::abs(e_.back().p.y - p.y) < 1e-12) {
                e_.back().col = col;
                return;
            }
            e_.push_back({p, col});
        };
        size_t gi = 0, hj = 0;
        bool st = nearer(g[0].p, h[0]);
        V2 from = g[0].p;  // where the stretch of the front being cut away began
        if (st) emit(h[0], cur_);
        else emit(g[0].p, g[0].col);
        while (gi < gn || hj < hn) {
            bool takeG, takeH;
            if (gi == gn) takeG = false, takeH = true;
            else if (hj == hn) takeG = true, takeH = false;
            else {
                const double c = cross(g[gi + 1].p - o_, h[hj + 1] - o_);
                takeG = c >= 0;
                takeH = c <= 0;
            }
            const size_t gs = std::min(gi, gn - 1), hs = std::min(hj, hn - 1);
            const V2 dir = takeG ? g[gi + 1].p - o_ : h[hj + 1] - o_;
            const V2 ng = takeG ? g[gi + 1].p : gi == gn ? g[gn].p : onRay(g[gs].p, g[gs + 1].p, dir);
            const V2 nh = takeH ? h[hj + 1] : hj == hn ? h[hn] : onRay(h[hs], h[hs + 1], dir);
            const bool ns = nearer(ng, nh);
            if (ns != st) {
                const V2 x = meet(g[gs].p, g[gs + 1].p, h[hs], h[hs + 1]);
                if (st) {
                    cut(from, x, g[gs].col);
                    emit(x, g[gs].col);
                } else {
                    emit(x, cur_);
                    from = x;
                }
            }
            if (takeG) {
                if (ns) {
                    cut(from, ng, g[gi].col);
                    from = ng;
                } else {
                    emit(ng, g[gi + 1].col);
                }
                ++gi;
            }
            if (takeH) {
                if (ns) emit(nh, cur_);
                ++hj;
            }
            st = ns;
        }
        f_.swap(e_);
        return true;
    }

    std::vector<Piece>& out_;
    V2 o_;
    int w_, h_;
    double tol_;
    int64_t budget_, work_ = 0;
    int s_;
    V2 r0_, r1_;  // the sector's rays
    uint32_t cur_ = 0;
    std::vector<Node> f_, e_;
    V2 nrm_{0, 0};
    double limit_ = INFINITY;
    std::vector<Curve> in_;
    std::vector<V2> chain_;
    const char* why_ = nullptr;
};

namespace {

V2 xf(const Mat& M, float x, float y) { return {M.a * x + M.c * y + M.e, M.b * x + M.d * y + M.f}; }

// A fill of the whole view: an axis-aligned rectangle (in the device) around it, one opaque colour, Normal.
bool coversView(const DL& d, const Cmd& c, const DL::Vec<Paint>& paints, const Mat& M, int w, int h, PathScratch& ps) {
    if (c.op != Op::Path || !(c.flags & kFill) || (c.flags & (kStroke | kPatternFill | kOpposite))) return false;
    if (c.paint >= paints.size()) return false;
    const Paint& p = paints[c.paint];
    if (p.fillShade || (p.fill >> 24) != 255 || p.blend != kBlendNormal) return false;
    if (c.b < 4 || c.b > 6) return false;
    const PathData pdt = pathData(d, c, ps);
    if (pdt.nv < 4 || Verb(pdt.verbs[0]) != Verb::Move) return false;
    V2 v[6];
    size_t nv = 0;
    const float* pt = pdt.pts;
    for (uint32_t k = 0; k < pdt.nv; ++k) {
        const Verb vb = Verb(pdt.verbs[k]);
        if (vb == Verb::Close) {
            if (k + 1 != pdt.nv) return false;
            continue;
        }
        if (vb == Verb::Cubic || (vb == Verb::Move && k > 0) || nv == 6) return false;
        v[nv++] = xf(M, pt[0], pt[1]);
        pt += 2;
    }
    if (nv == 5 && v[4].x == v[0].x && v[4].y == v[0].y) --nv;
    if (nv != 4) return false;
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (size_t k = 0; k < 4; ++k) {
        const V2 a = v[k], b = v[(k + 1) % 4];
        if (!finite(a)) return false;
        if (std::abs(a.x - b.x) > 1e-6 && std::abs(a.y - b.y) > 1e-6) return false;  // not along an axis
        x0 = std::min(x0, a.x), y0 = std::min(y0, a.y), x1 = std::max(x1, a.x), y1 = std::max(y1, a.y);
    }
    return x0 <= 0 && y0 <= 0 && x1 >= w && y1 >= h;
}

// A clip of one outline (one subpath).
bool clipFits(const DL& d, const Cmd& c, PathScratch& ps) {
    if (c.op != Op::ClipPush || (c.flags & (kSoftMask | kClipOpposite)) || c.b < 2) return false;
    const PathData pdt = pathData(d, c, ps);
    for (uint32_t k = 1; k < pdt.nv; ++k)
        if (Verb(pdt.verbs[k]) == Verb::Move) return false;
    return pdt.nv >= 2 && Verb(pdt.verbs[0]) == Verb::Move;
}

// A clip's outline in the device, closed, as floats (8 per curve: a, b, c, d); at most c.b + 1 curves.
size_t outlineOf(const DL& d, const Cmd& c, const Mat& M, PathScratch& ps, float* out) {
    const PathData pdt = pathData(d, c, ps);
    if (pdt.nv < 2 || Verb(pdt.verbs[0]) != Verb::Move) return 0;
    const float* pt = pdt.pts;
    const V2 first = xf(M, pt[0], pt[1]);
    V2 cur = first;
    pt += 2;
    size_t n = 0;
    auto put = [&](V2 a, V2 b, V2 cc, V2 dd) {
        float* o = out + 8 * n++;
        o[0] = float(a.x), o[1] = float(a.y), o[2] = float(b.x), o[3] = float(b.y);
        o[4] = float(cc.x), o[5] = float(cc.y), o[6] = float(dd.x), o[7] = float(dd.y);
    };
    for (uint32_t k = 1; k < pdt.nv; ++k) {
        switch (Verb(pdt.verbs[k])) {
            case Verb::Move: return 0;
            case Verb::Line: {
                const V2 p = xf(M, pt[0], pt[1]);
                put(cur, cur, p, p);
                cur = p;
                pt += 2;
                break;
            }
            case Verb::Cubic: {
                const V2 p1 = xf(M, pt[0], pt[1]), p2 = xf(M, pt[2], pt[3]), p3 = xf(M, pt[4], pt[5]);
                put(cur, p1, p2, p3);
                cur = p3;
                pt += 6;
                break;
            }
            case Verb::Close:
                if (k + 1 != pdt.nv) return 0;
                break;
        }
    }
    // closed in floats: the last point is the first one exactly
    if (float(cur.x) != float(first.x) || float(cur.y) != float(first.y)) put(cur, cur, first, first);
    return n;
}

}  // namespace

bool ClipRings::build(const PageDL& pd, const DL::Vec<Paint>& paints, const Mat& M, int w, int h,
                      const std::vector<uint8_t>* ocgHidden, const Runner* run, double workScale) {
    *this = ClipRings();
    if (w <= 0 || h <= 0 || pd.dls.empty()) return false;
    const DL& d = pd.dls[0];
    const size_t n = std::min<size_t>(d.cmds.size(), pd.annotFrom);
    PathScratch ps;
    // The run: clips of one outline and fills of the whole view (one at least), then the pops of all its clips.
    // What lies outside the clips in force at its first fill keeps what was drawn before; the clips in force
    // before the run apply to it as to anything drawn there. The point to look from: the middle of what the
    // boxes of the run's clips leave.
    size_t k0 = n, kEnd = n, nclips = 0;
    double bx0 = 0, by0 = 0, bx1 = w, by1 = h;
    for (size_t i = 0; i < n; ++i) {
        const Cmd& c = d.cmds[i];
        const bool fills = c.op == Op::Path && !pd.hidden(c, ocgHidden) && coversView(d, c, paints, M, w, h, ps);
        if (!fills && !clipFits(d, c, ps)) continue;
        size_t j = i, cl = 0, fl = 0;
        double x0 = 0, y0 = 0, x1 = w, y1 = h;
        for (; j < n; ++j) {
            const Cmd& q = d.cmds[j];
            if (clipFits(d, q, ps)) {
                const Box b = d.box(q);
                const V2 c0 = xf(M, b[0], b[1]), c1 = xf(M, b[2], b[1]), c2 = xf(M, b[0], b[3]), c3 = xf(M, b[2], b[3]);
                x0 = std::max(x0, std::min({c0.x, c1.x, c2.x, c3.x}));
                x1 = std::min(x1, std::max({c0.x, c1.x, c2.x, c3.x}));
                y0 = std::max(y0, std::min({c0.y, c1.y, c2.y, c3.y}));
                y1 = std::min(y1, std::max({c0.y, c1.y, c2.y, c3.y}));
                ++cl;
                continue;
            }
            if (q.op == Op::Path && !pd.hidden(q, ocgHidden) && coversView(d, q, paints, M, w, h, ps)) {
                ++fl;
                continue;
            }
            break;
        }
        size_t pops = 0, e = j;
        while (e < n && pops < cl && d.cmds[e].op == Op::ClipPop) ++pops, ++e;
        if (cl >= kRingsMinClips && fl > 0 && pops == cl) {
            k0 = i, kEnd = e, nclips = cl;
            bx0 = x0, by0 = y0, bx1 = x1, by1 = y1;
            break;
        }
        i = j - 1;  // c fits: j > i
    }
    if (k0 == n) return false;
    clips = nclips;
    if (!(bx0 < bx1 && by0 < by1)) {
        declined = "no common point";
        return false;
    }
    const V2 o{(bx0 + bx1) * 0.5, (by0 + by1) * 0.5};
    if (!(o.x > 0 && o.x < w && o.y > 0 && o.y < h)) {
        declined = "point outside the view";
        return false;
    }
    auto forEach = [&](int tasks, const std::function<void(int)>& f) {
        if (run && *run) (*run)(tasks, f);
        else for (int t = 0; t < tasks; ++t) f(t);
    };
    // The colours, and what happens in order: a fill (its colour) or a clip (its index).
    std::unordered_map<uint32_t, uint32_t> colourOf;
    palette_.assign(4, 0.f);
    std::vector<int32_t> events;
    std::vector<uint32_t> clipAt;
    events.reserve(kEnd - k0);
    for (size_t i = k0; i < kEnd; ++i) {
        const Cmd& c = d.cmds[i];
        if (c.op == Op::Path) {
            const uint32_t abgr = paints[c.paint].fill | 0xff000000u;
            auto [it, fresh] = colourOf.emplace(abgr, uint32_t(palette_.size() / 4));
            if (fresh)
                palette_.insert(palette_.end(), {float(abgr & 0xff), float((abgr >> 8) & 0xff), float((abgr >> 16) & 0xff), 1.f});
            events.push_back(-int32_t(it->second) - 1);
        } else if (c.op == Op::ClipPush) {
            events.push_back(int32_t(clipAt.size()));
            clipAt.push_back(uint32_t(i));
        }
    }
    // The outlines in the device, the angle around o increasing along them, in curves that each turn one way
    // by less than half a turn; and where each crosses into each sector (one turn: each sector once).
    struct ClipIx {
        uint32_t task = 0, off = 0, n = 0;
        uint16_t first[kSectors];
    };
    std::vector<ClipIx> ix(clipAt.size());
    constexpr int kDecodeTasks = 64;
    std::vector<std::vector<float>> curves(kDecodeTasks);
    std::vector<const char*> bad(kDecodeTasks, nullptr);
    forEach(kDecodeTasks, [&](int t) {
        PathScratch tps;
        std::vector<float> raw;
        std::vector<float>& out = curves[size_t(t)];
        auto at = [&](size_t c, int p) { return V2{raw[8 * c + 2 * size_t(p)], raw[8 * c + 2 * size_t(p) + 1]}; };
        auto put = [&](const Curve& k) {
            out.insert(out.end(), {float(k.a.x), float(k.a.y), float(k.b.x), float(k.b.y), float(k.c.x), float(k.c.y),
                                   float(k.d.x), float(k.d.y)});
        };
        // A curve as pieces turning one way (halved a few times at most).
        std::function<bool(const Curve&, int)> mono = [&](const Curve& k, int depth) {
            if (k.a.x == k.d.x && k.a.y == k.d.y && k.a.x == k.b.x && k.a.y == k.b.y && k.a.x == k.c.x && k.a.y == k.c.y)
                return true;  // a point
            if (oneWay(o, k)) {
                put(k);
                return true;
            }
            if (depth == 4) return false;
            const V2 q01 = half(k.a, k.b), q12 = half(k.b, k.c), q23 = half(k.c, k.d);
            const V2 q012 = half(q01, q12), q123 = half(q12, q23), m = half(q012, q123);
            return mono({k.a, q01, q012, m}, depth + 1) && mono({m, q123, q23, k.d}, depth + 1);
        };
        for (size_t k = clipAt.size() * size_t(t) / kDecodeTasks; k < clipAt.size() * size_t(t + 1) / kDecodeTasks && !bad[size_t(t)]; ++k) {
            const Cmd& c = d.cmds[clipAt[k]];
            raw.resize((size_t(c.b) + 1) * 8);
            const size_t nc = outlineOf(d, c, M, tps, raw.data());
            if (!nc) {
                bad[size_t(t)] = "clip not one closed outline";
                break;
            }
            double area = 0;
            for (size_t q = 0; q < nc; ++q)
                for (int p = 0; p < 3; ++p) area += cross(at(q, p) - o, at(q, p + 1) - o);
            if (!(std::abs(area) > 1e-9)) {
                bad[size_t(t)] = "clip of no area";
                break;
            }
            if (area < 0) {
                std::reverse(reinterpret_cast<std::array<float, 8>*>(raw.data()),
                             reinterpret_cast<std::array<float, 8>*>(raw.data()) + nc);
                for (size_t q = 0; q < nc; ++q) {
                    float* v = raw.data() + 8 * q;
                    std::swap(v[0], v[6]), std::swap(v[1], v[7]), std::swap(v[2], v[4]), std::swap(v[3], v[5]);
                }
            }
            ClipIx& x = ix[k];
            x.task = uint32_t(t);
            x.off = uint32_t(out.size() / 8);
            for (size_t q = 0; q < nc && !bad[size_t(t)]; ++q)
                if (!mono({at(q, 0), at(q, 1), at(q, 2), at(q, 3)}, 0)) bad[size_t(t)] = "outline turns back around the point";
            if (bad[size_t(t)]) break;
            x.n = uint32_t(out.size() / 8 - x.off);
            if (x.n < 2 || x.n > 65535) {
                bad[size_t(t)] = "outline of too few or too many pieces";
                break;
            }
            const float* v = &out[size_t(x.off) * 8];
            int cur = sectorAt(V2{v[0], v[1]} - o), steps = 0;
            for (uint32_t q = 0; q < x.n && steps <= kSectors; ++q) {
                const int e = sectorAt(V2{v[8 * q + 6], v[8 * q + 7]} - o);
                while (cur != e && steps <= kSectors) {
                    cur = (cur + 1) % kSectors;
                    x.first[cur] = uint16_t(q);
                    ++steps;
                }
            }
            if (steps != kSectors) bad[size_t(t)] = "not one turn around the point";
        }
    });
    for (const char* b : bad)
        if (b && !declined) declined = b;
    if (declined) {
        const size_t c0 = clips;
        const char* r = declined;
        *this = ClipRings();
        clips = c0, declined = r;
        return false;
    }
    // Each sector through the whole run.
    const int64_t budget = int64_t(workScale * (5e7 + 4000.0 * double(nclips)));
    std::vector<std::vector<Wedge::Piece>> out(kSectors);
    std::vector<int64_t> spent(kSectors, 0);
    std::vector<const char*> why(kSectors, nullptr);
    std::atomic<bool> stop{false};
    forEach(kSectors, [&](int s) {
        Wedge wg(out[size_t(s)], o, w, h, kRingsTolerance, budget / 8, s);
        for (const int32_t e : events) {
            if (e < 0) {
                wg.fill(uint32_t(-e - 1));
                continue;
            }
            const ClipIx& x = ix[size_t(e)];
            if (stop.load(std::memory_order_relaxed)) break;
            if (!wg.clip(&curves[x.task][size_t(x.off) * 8], x.n, x.first)) {
                why[size_t(s)] = wg.why();
                stop = true;
                break;
            }
        }
        if (!why[size_t(s)]) wg.finish();
        spent[size_t(s)] = wg.work();
    });
    for (int s = 0; s < kSectors; ++s) work += spent[size_t(s)];
    for (int s = 0; s < kSectors; ++s)
        if (why[size_t(s)] && !declined) declined = why[size_t(s)];
    if (!declined && work > budget) declined = "work budget";
    if (declined) {
        const size_t c0 = clips;
        const int64_t w0 = work;
        const char* r = declined;
        *this = ClipRings();
        clips = c0, work = w0, declined = r;
        return false;
    }
    size_t total = 0;
    for (const auto& v : out) total += v.size();
    pieces_.reserve(total);
    for (auto& v : out) {
        for (const auto& p : v) pieces_.push_back({p.x0, p.y0, p.x1, p.y1, p.cin, p.cout});
        std::vector<Wedge::Piece>().swap(v);
    }
    pieces = pieces_.size();
    static std::atomic<uint64_t> builds{0};
    serial_ = ++builds;
    w_ = w, h_ = h;
    k0_ = uint32_t(k0), kEnd_ = uint32_t(kEnd);
    strips_.assign(size_t((h + kStrip - 1) / kStrip), {});
    for (size_t k = 0; k < pieces_.size(); ++k) {
        const Piece& p = pieces_[k];
        const float lo = std::max(0.f, std::min(p.y0, p.y1)), hi = std::min(float(h), std::max(p.y0, p.y1));
        if (!(lo < hi)) continue;
        const int s0 = int(lo) / kStrip, s1 = std::min(int(strips_.size()) - 1, int(std::ceil(hi)) / kStrip);
        for (int s = s0; s <= s1; ++s) strips_[size_t(s)].push_back(uint32_t(k));
    }
    return true;
}

// The exact area to the right of the piece in each row r0..r1-1, times its colour difference, as differences
// along the row (their sums along the row give the areas).
void ClipRings::accumulate(const Piece& p, int r0, int r1, float* acc, size_t stride) const {
    double x0 = std::clamp(double(p.x0), 0.0, double(w_)), y0 = p.y0;
    double x1 = std::clamp(double(p.x1), 0.0, double(w_)), y1 = p.y1;
    if (y0 == y1) return;
    double dir = 1;
    if (y0 > y1) std::swap(x0, x1), std::swap(y0, y1), dir = -1;
    const double ys = std::max(y0, double(r0)), ye = std::min(y1, double(r1));
    if (!(ys < ye)) return;
    const float* cin = &palette_[size_t(p.cin) * 4];
    const float* cout = &palette_[size_t(p.cout) * 4];
    const float wr = cout[0] - cin[0], wg = cout[1] - cin[1], wb = cout[2] - cin[2], wa = cout[3] - cin[3];
    const double dxdy = (x1 - x0) / (y1 - y0);
    // x where the piece enters and leaves each row, from its ends alone: the same whatever rows are asked for
    auto add = [&](float* row, int xi, double v) {
        float* c = row + size_t(xi) * 4;
        const float f = float(v);
        c[0] += f * wr, c[1] += f * wg, c[2] += f * wb, c[3] += f * wa;
    };
    for (int y = int(std::floor(ys)); y < ye; ++y) {
        const double ya = std::max(double(y), ys), yb = std::min(double(y + 1), ye);
        const double dy = yb - ya;
        const double x = std::clamp(x0 + (ya - y0) * dxdy, 0.0, double(w_));
        const double xn = std::clamp(x0 + (yb - y0) * dxdy, 0.0, double(w_));
        const double dd = dy * dir;
        float* row = acc + size_t(y - r0) * stride;
        const double xa = std::min(x, xn), xb = std::max(x, xn);
        const double fa = std::floor(xa);
        const int ia = int(fa), ib = int(std::ceil(xb));
        if (ib <= ia + 1) {
            const double xm = 0.5 * (x + xn) - fa;
            add(row, ia, dd * (1 - xm));
            add(row, ia + 1, dd * xm);
        } else {
            const double s = 1 / (xb - xa);
            const double af = xa - fa;
            const double a0 = 0.5 * s * (1 - af) * (1 - af);
            const double bf = xb - ib + 1;
            const double am = 0.5 * s * bf * bf;
            add(row, ia, dd * a0);
            if (ib == ia + 2) {
                add(row, ia + 1, dd * (1 - a0 - am));
            } else {
                const double a1 = s * (1.5 - af);
                add(row, ia + 1, dd * (a1 - a0));
                for (int xi = ia + 2; xi < ib - 1; ++xi) add(row, xi, dd * s);
                const double a2 = a1 + (ib - ia - 3) * s;
                add(row, ib - 1, dd * (1 - a2 - am));
            }
            add(row, ib, dd * am);
        }
    }
}

// Rows y0..y1-1 strip by strip: the pieces' differences summed along each row, given to put(row, x, red, green,
// blue, alpha) with the run's paint premultiplied and alpha the area it covers.
template <class Put>
static void sweepRows(int y0, int y1, int w, int h, int strip, const std::vector<std::vector<uint32_t>>& strips,
                      std::vector<float>& acc, const std::function<void(const uint32_t*, size_t, int, int, float*, size_t)>& accumulateAll,
                      Put&& put) {
    const size_t stride = size_t(w + 2) * 4;
    for (int s = std::max(0, y0) / strip; s < int(strips.size()) && s * strip < y1; ++s) {
        const int r0 = std::max(y0, s * strip), r1 = std::min({y1, (s + 1) * strip, h});
        if (r0 >= r1) continue;
        acc.assign(size_t(r1 - r0) * stride, 0.f);
        accumulateAll(strips[size_t(s)].data(), strips[size_t(s)].size(), r0, r1, acc.data(), stride);
        for (int y = r0; y < r1; ++y) {
            const float* a = acc.data() + size_t(y - r0) * stride;
            float r = 0, g = 0, b = 0, al = 0;
            for (int x = 0; x < w; ++x) {
                r += a[4 * x], g += a[4 * x + 1], b += a[4 * x + 2], al += a[4 * x + 3];
                put(y, x, r, g, b, al);
            }
        }
    }
}

static inline uint32_t q8(float v) { return uint32_t(std::clamp(int(std::lround(v)), 0, 255)); }

void ClipRings::source(int y0, int y1, uint32_t* out, std::vector<float>& acc) const {
    sweepRows(y0, y1, w_, h_, kStrip, strips_, acc,
              [&](const uint32_t* ks, size_t nk, int r0, int r1, float* a, size_t stride) {
                  for (size_t k = 0; k < nk; ++k) accumulate(pieces_[ks[k]], r0, r1, a, stride);
              },
              [&](int y, int x, float r, float g, float b, float al) {
                  out[size_t(y - y0) * size_t(w_) + size_t(x)] =
                      al >= 1 - 1e-5f ? 0xff000000u | q8(b) << 16 | q8(g) << 8 | q8(r)
                      : al > 1e-5f    ? q8(255 * al) << 24 | q8(b) << 16 | q8(g) << 8 | q8(r)
                                      : 0;
              });
}

void ClipRings::samples(int y, const int* xs, size_t n, uint32_t* out, std::vector<std::array<float, 5>>& cross) const {
    std::fill(out, out + 64 * n, 0u);
    if (y < 0 || y >= h_ || n == 0 || strips_.empty()) return;
    // The pieces that reach this row (the strip's pieces sorted into its rows once, on each thread), then each
    // row of samples among them.
    struct Edge {
        float lo, hi, x0, y0, dxdy, d[4];  // its rows; where it crosses y = y0; the change of colour across it
    };
    struct Rows {
        uint64_t build = 0;
        int strip = -1;
        std::vector<Edge> row[kStrip];
    };
    thread_local Rows cache;
    thread_local std::vector<double> sum;     // per column: the changes of colour of the crossings in it
    thread_local std::vector<int32_t> which;  // per column: the wanted pixel there, or -1
    const int strip = y / kStrip;
    if (cache.build != serial_ || cache.strip != strip) {
        cache.build = serial_, cache.strip = strip;
        for (auto& r : cache.row) r.clear();
        for (const uint32_t i : strips_[size_t(strip)]) {
            const Piece& p = pieces_[i];
            const float lo = std::min(p.y0, p.y1), hi = std::max(p.y0, p.y1);
            const float sgn = p.y1 > p.y0 ? 1.f : -1.f;
            const float* cin = &palette_[size_t(p.cin) * 4];
            const float* cout = &palette_[size_t(p.cout) * 4];
            const Edge e{lo, hi, p.x0, p.y0, float((double(p.x1) - p.x0) / (double(p.y1) - p.y0)),
                         {sgn * (cout[0] - cin[0]), sgn * (cout[1] - cin[1]), sgn * (cout[2] - cin[2]), sgn * (cout[3] - cin[3])}};
            for (int r = std::max(strip * kStrip, int(std::floor(lo))); r < std::min((strip + 1) * kStrip, h_) && float(r) < hi; ++r)
                if (hi > float(r) && lo < float(r + 1)) cache.row[r - strip * kStrip].push_back(e);
        }
    }
    const std::vector<Edge>& list = cache.row[y - strip * kStrip];
    const int xmax = xs[n - 1];
    sum.resize(size_t(xmax + 1) * 4);
    which.assign(size_t(xmax + 1), -1);
    for (size_t q = 0; q < n; ++q) which[size_t(xs[q])] = int32_t(q);
    for (int k = 0; k < 8; ++k) {
        // Where the pieces cross this row of samples, with the change of colour across each: summed by column,
        // and kept one by one in the wanted pixels (cross[i][0]: x; the pixel's index in the order they come).
        const double sy = y + (k + 0.5) / 8;
        std::fill(sum.begin(), sum.end(), 0.0);
        cross.clear();
        for (const Edge& e : list) {
            if (!(sy >= e.lo && sy < e.hi)) continue;
            const double xc = std::clamp(e.x0 + (sy - e.y0) * e.dxdy, 0.0, double(w_));
            const int col = std::min(int(xc), w_ - 1);
            if (col > xmax) continue;  // right of every wanted sample
            const float* d = e.d;
            if (which[size_t(col)] >= 0) {
                cross.push_back({float(xc), d[0], d[1], d[2], d[3]});
                continue;
            }
            for (int ch = 0; ch < 4; ++ch) sum[size_t(col) * 4 + size_t(ch)] += d[ch];
        }
        std::stable_sort(cross.begin(), cross.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
        double run[4] = {0, 0, 0, 0};  // the colour at the left edge of column x
        size_t j = 0;
        int x = 0;
        for (size_t q = 0; q < n; ++q) {
            for (; x < xs[q]; ++x)
                for (int ch = 0; ch < 4; ++ch) run[ch] += sum[size_t(x) * 4 + size_t(ch)];
            for (; j < cross.size() && cross[j][0] < float(xs[q]); ++j)  // in an earlier wanted pixel
                for (int ch = 0; ch < 4; ++ch) run[ch] += cross[j][size_t(ch) + 1];
            double c4[4] = {run[0], run[1], run[2], run[3]};
            size_t jj = j;
            for (int c = 0; c < 8; ++c) {
                const float sx = float(xs[q] + (c + 0.5) / 8);  // a sample at or right of a crossing is beyond it
                for (; jj < cross.size() && cross[jj][0] <= sx; ++jj)
                    for (int ch = 0; ch < 4; ++ch) c4[ch] += cross[jj][size_t(ch) + 1];
                out[q * 64 + size_t(8 * k + c)] =
                    c4[3] > 0.5 ? 0xff000000u | q8(float(c4[2])) << 16 | q8(float(c4[1])) << 8 | q8(float(c4[0])) : 0;
            }
        }
    }
}

void ClipRings::draw(int y0, int y1, uint32_t* const* rows, std::vector<float>& acc) const {
    sweepRows(y0, y1, w_, h_, kStrip, strips_, acc,
              [&](const uint32_t* ks, size_t nk, int r0, int r1, float* a, size_t stride) {
                  for (size_t k = 0; k < nk; ++k) accumulate(pieces_[ks[k]], r0, r1, a, stride);
              },
              [&](int y, int x, float r, float g, float b, float al) {
                  uint32_t& p = rows[y - y0][x];
                  if (al >= 1 - 1e-5f) {  // the run's paint covers the pixel
                      p = 0xff000000u | q8(b) << 16 | q8(g) << 8 | q8(r);
                  } else if (al > 1e-5f) {  // over what was there (premultiplied, as on the page or in a layer)
                      const uint32_t dv = p;
                      const float k = 1 - al;
                      p = q8(255 * al + k * float(dv >> 24)) << 24 | q8(b + k * float((dv >> 16) & 0xff)) << 16 |
                          q8(g + k * float((dv >> 8) & 0xff)) << 8 | q8(r + k * float(dv & 0xff));
                  }
              });
}

}  // namespace leyenda::fastpath

