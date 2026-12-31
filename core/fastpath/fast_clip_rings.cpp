// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "fastpath/fast_clip_rings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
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

double segDist(V2 o, V2 a, V2 b) {
    const V2 ab = b - a;
    const double l = dot(ab, ab);
    const double t = l > 0 ? std::clamp(dot(o - a, ab) / l, 0.0, 1.0) : 0.0;
    const V2 q = a + ab * t - o;
    return std::sqrt(dot(q, q));
}

// One piece of an outline: a line (b == a, c == d) or a cubic curve.
struct Curve {
    V2 a, b, c, d;
};

constexpr int kSectors = 128;     // angular sectors around the point
constexpr int kGroupSectors = 4;  // settled together, apart from the other groups (on any thread)
constexpr int kGroups = kSectors / kGroupSectors;

int sectorAt(V2 v) {  // v relative to the point
    const int s = int((std::atan2(v.y, v.x) + M_PI) * (kSectors / (2 * M_PI)));
    return std::clamp(s, 0, kSectors - 1);
}
// Whether a curve turns one way around o by less than half a turn (its control points do).
bool oneWay(V2 o, const Curve& k) {
    const V2 a = k.a - o, b = k.b - o, c = k.c - o, d = k.d - o;
    return cross(a, b) >= 0 && cross(b, c) >= 0 && cross(c, d) >= 0 && cross(a, c) >= 0 && cross(b, d) >= 0 &&
           cross(a, d) > 0;
}

}  // namespace

// Settles a run in one group of sectors [g0, g1): the front there, and the pieces cut away so far.
class RingSettler {
public:
    struct Piece {
        float x0, y0, x1, y1;
        uint32_t cin, cout;
    };
    RingSettler(std::vector<Piece>& out, V2 o, int w, int h, double tol, int64_t budget, int g0, int g1)
        : out_(out), o_(o), w_(w), h_(h), tol_(tol), budget_(budget), g0_(g0), g1_(g1),
          zero_(g0 <= kSectors / 2 && kSectors / 2 < g1) {
        for (int s = 0; s <= kSectors; ++s) {
            const double t = -M_PI + 2 * M_PI * s / kSectors;
            ray_[s] = {std::cos(t), std::sin(t)};
        }
        ray_[kSectors] = ray_[0];
        const V2 corner[4] = {{0, 0}, {double(w), 0}, {double(w), double(h)}, {0, double(h)}};
        for (int s = g0; s < g1; ++s) {
            auto& f = sec_[s].f;
            f.push_back({rectHit(ray_[s]), 0});
            V2 in[4];
            int nin = 0;
            for (const V2& c : corner)
                if (cross(ray_[s], c - o_) > 0 && cross(c - o_, ray_[s + 1]) > 0) in[nin++] = c;
            std::sort(in, in + nin, [&](V2 a, V2 b) { return cross(a - o_, b - o_) > 0; });
            for (int k = 0; k < nin; ++k) f.push_back({in[k], 0});
            f.push_back({rectHit(ray_[s + 1]), 0});
            sec_[s].rmax = 0;
            for (const Node& n : f) sec_[s].rmax = std::max(sec_[s].rmax, dist(n.p));
        }
    }

    void fill(uint32_t colour) { cur_ = colour; }

    // A clip whose outline is the closed sequence of curves, the angle around o increasing along it; span[k]:
    // the sectors curve k reaches (first, last), or first < 0 if it does not turn one way around o. False: it
    // does not fit (the run gives up).
    bool clip(const std::vector<Curve>& outline, const int16_t* span) {
        pts_.clear();
        ok_.clear();
        turns_ = 0;
        pts_.push_back(outline[0].a);
        for (size_t k = 0; k < outline.size(); ++k) {
            const Curve& c = outline[k];
            if (span[2 * k] >= 0 && !meets(span[2 * k], span[2 * k + 1])) {  // another group's
                add(c.d, false);
                continue;
            }
            if (!piece(c.a, c.b, c.c, c.d, 0)) return fail(why_ ? why_ : "outline");
        }
        // One turn around o: the pieces, each turning one way by less than half a turn, cross the ray to the
        // right of o once. That ray lies in one group, which counts.
        if (zero_ && turns_ != 1) return fail("not one turn around the point");
        pts_.pop_back();  // the last point is the first one
        return merge();
    }

    // The pieces left at the end hold the last colour inside.
    void finish() {
        for (int s = g0_; s < g1_; ++s) {
            const auto& f = sec_[s].f;
            for (size_t k = 0; k + 1 < f.size(); ++k) cut(f[k].p, f[k + 1].p, f[k].col);
        }
    }

    int64_t work() const { return work_; }
    const char* why() const { return why_; }

private:
    struct Node {
        V2 p;
        uint32_t col;  // the colour beyond the piece from this point to the next
    };
    struct Sector {
        std::vector<Node> f;  // from ray s to ray s + 1, by angle
        double rmax = 0;      // the farthest point of the front in it
    };

    bool fail(const char* why) {
        why_ = why;
        return false;
    }
    double dist(V2 p) const { return std::sqrt(dot(p - o_, p - o_)); }
    static int sectorOf(V2 v) { return sectorAt(v); }
    bool mine(int s) const { return s >= g0_ && s < g1_; }
    // Whether sectors s0, s0 + 1, ..., s1 (going round) meet the group.
    bool meets(int s0, int s1) const { return s0 <= s1 ? s0 < g1_ && s1 >= g0_ : s0 < g1_ || s1 >= g0_; }
    V2 rectHit(V2 r) const {
        double t = INFINITY;
        if (r.x > 1e-15) t = std::min(t, (w_ - o_.x) / r.x);
        if (r.x < -1e-15) t = std::min(t, -o_.x / r.x);
        if (r.y > 1e-15) t = std::min(t, (h_ - o_.y) / r.y);
        if (r.y < -1e-15) t = std::min(t, -o_.y / r.y);
        return o_ + r * t;
    }
    // Where the line through u and v meets the ray from o through direction dir.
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

    // A piece of the front cut away: colour difference integrated once.
    void cut(V2 a, V2 b, uint32_t beyond) {
        if (beyond == cur_ || a.y == b.y) return;
        out_.push_back({float(a.x), float(a.y), float(b.x), float(b.y), cur_, beyond});
    }

    // ---- an outline into pieces that either may cut the front (leaves, flat to tol_) or lie beyond it ----
    void add(V2 p, bool leaf) {
        const V2 a = pts_.back() - o_, b = p - o_;
        if (a.y < 0 && b.y >= 0 && a.x + (b.x - a.x) * (-a.y / (b.y - a.y)) > 0) ++turns_;
        pts_.push_back(p);
        ok_.push_back(leaf);
    }
    bool piece(V2 p0, V2 p1, V2 p2, V2 p3, int depth) {
        if (++work_ > budget_) return fail("work budget");
        if (!finite(p0) || !finite(p1) || !finite(p2) || !finite(p3)) return fail("not finite");
        const V2 a = p0 - o_, b = p1 - o_, c = p2 - o_, d = p3 - o_;
        const double c03 = cross(a, d);
        // The control points turn one way around o, by less than half a turn: so does the curve (it crosses
        // each ray from o at most as often as they do).
        const bool mono = cross(a, b) >= 0 && cross(b, c) >= 0 && cross(c, d) >= 0 && cross(a, c) >= 0 &&
                          cross(b, d) >= 0 && c03 > 0;
        int s0 = 0, s1 = 0;
        if (mono) {
            s0 = sectorOf(a), s1 = sectorOf(d);
            if (!meets(s0, s1)) {  // another group's
                add(p3, false);
                return true;
            }
        }
        const V2 e = p3 - p0;
        const double len = std::sqrt(dot(e, e));
        const double q1 = len > 1e-12 ? cross(e, p1 - p0) / len : 0, q2 = len > 1e-12 ? cross(e, p2 - p0) / len : 0;
        const double dev = len > 1e-12 ? std::max(std::abs(q1), std::abs(q2))
                                       : std::max(std::sqrt(dot(p1 - p0, p1 - p0)), std::sqrt(dot(p2 - p0, p2 - p0)));
        if (mono && beyond(p0, p3, std::max({0.0, q1, q2}), dev, len, s0, s1)) {
            add(p3, false);
            return true;
        }
        if (dev <= tol_) {
            if (!(c03 > 0)) {
                if (len < 1e-9) return true;  // a point
                return fail("outline turns back around the point");
            }
            add(p3, true);
            return true;
        }
        if (depth >= 48) return fail("curve too fine");
        const V2 q01 = half(p0, p1), q12 = half(p1, p2), q23 = half(p2, p3);
        const V2 q012 = half(q01, q12), q123 = half(q12, q23), m = half(q012, q123);
        return piece(p0, q01, q012, m, depth + 1) && piece(m, q123, q23, p3, depth + 1);
    }
    // Whether a curve turning one way around o (sectors s0..s1) lies beyond the front in this group: its
    // control points' hull does, as seen first from the farthest the front comes in those sectors, then from the
    // front itself in its angular range, against the curve's chord moved in by how far the control points lie
    // inside it (inner).
    bool beyond(V2 p0, V2 p3, double inner, double dev, double len, int s0, int s1) {
        // The sectors of the curve in the group, going round from the first.
        int a = s0, b = s1;
        if (!mine(a)) a = g0_;
        if (!mine(b)) b = g1_ - 1;
        const double lo = segDist(o_, p0, p3) - dev;  // the control points' hull lies within dev of the chord
        double far = 0;
        for (int s = a;; s = (s + 1) % kSectors) {
            far = std::max(far, sec_[s].rmax);
            if (s == b) break;
        }
        if (lo > far + 1e-9) return true;
        if (len < 1e-12) return false;
        // The front between the rays through p0 and p3: inside the chord's half-plane, moved in by inner.
        const V2 e = p3 - p0;
        const double need = (inner + 1e-9) * len;
        auto inside = [&](V2 f) { return cross(e, f - p0) > need; };
        for (int s = a;; s = (s + 1) % kSectors) {
            const auto& f = sec_[s].f;
            const size_t m = f.size() - 1;
            size_t i = 0, j = m - 1;
            const bool first = s == s0, last = s == s1;
            if (first) i = before(f, p0 - o_, true);
            if (last) j = before(f, p3 - o_, false);
            if (first && !inside(onRay(f[i].p, f[i + 1].p, p0 - o_))) return false;
            if (last && !inside(onRay(f[j].p, f[j + 1].p, p3 - o_))) return false;
            const size_t from = first ? i + 1 : 0, to = last ? j : m;
            for (size_t k = from; k <= to && k <= m; ++k) {
                ++work_;
                if (!inside(f[k].p)) return false;
            }
            if (s == b) break;
        }
        return true;
    }
    // The piece of f (k, k + 1) that holds the angle of v: the last point at or before it (atOrBefore), or
    // strictly before it.
    size_t before(const std::vector<Node>& f, V2 v, bool atOrBefore) const {
        const size_t m = f.size() - 1;
        size_t lo = 1, hi = m;  // first point after v in [1, m)
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2;
            const double c = cross(f[mid].p - o_, v);
            if (atOrBefore ? c >= 0 : c > 0) lo = mid + 1;
            else hi = mid;
        }
        return lo - 1;
    }

    // ---- the leaves into the front, sector by sector ----
    struct Q {
        V2 p;
        int ray;  // a ray's index, or -1
        bool ok;  // the piece from here to the next point is a leaf
    };
    bool merge() {
        // Leaves split where they cross a ray between sectors.
        q_.clear();
        const size_t n = pts_.size();
        for (size_t k = 0; k < n; ++k) {
            const V2 a = pts_[k], b = pts_[(k + 1) % n];
            q_.push_back({a, -1, bool(ok_[k])});
            if (!ok_[k]) continue;
            const int sa = sectorOf(a - o_), sb = sectorOf(b - o_);
            for (int s = sa; s != sb;) {
                s = (s + 1) % kSectors;
                q_.push_back({onRay(a, b, ray_[s]), s, true});
            }
        }
        // Start where a chain can start: on a ray, or after a piece beyond the front.
        const size_t m = q_.size();
        size_t start = m;
        for (size_t k = 0; k < m && start == m; ++k)
            if (q_[k].ray >= 0 || !q_[(k + m - 1) % m].ok) start = k;
        if (start == m) return fail("no place to start");
        chain_.clear();
        int rayStart = -1;
        for (size_t t = 0; t <= m; ++t) {
            const Q& x = q_[(start + t) % m];
            if (!chain_.empty()) chain_.push_back(x.p);
            const bool ends = chain_.size() >= 2 && (x.ray >= 0 || !x.ok || t == m);
            if (ends) {
                const int s = rayStart >= 0 ? rayStart % kSectors
                              : x.ray >= 0  ? (x.ray + kSectors - 1) % kSectors
                                            : sectorOf(half(chain_[0], chain_[1]) - o_);
                if (mine(s)) mergeChain(s, rayStart >= 0, x.ray >= 0);
                chain_.clear();
                if (work_ > budget_) return fail("work budget");
            }
            if (t == m) break;
            if (x.ok && chain_.empty()) {
                chain_.push_back(x.p);
                rayStart = x.ray;
            }
            if (!x.ok) chain_.clear(), rayStart = -1;
        }
        return work_ <= budget_ || fail("work budget");
    }

    // Whether the chain h comes nearer than the front g anywhere: at the points of each, against the other's
    // piece at that angle (between them both are straight). Only then is it merged.
    // g: the front from its point at the chain's first angle (ga), through f[i0 + 1 .. j0], to its point at the
    // last angle (gb).
    bool cuts(V2 ga, V2 gb, const std::vector<Node>& f, size_t i0, size_t j0, const std::vector<V2>& h) const {
        const size_t hn = h.size() - 1, gn = j0 - i0 + 1;
        auto gp = [&](size_t k) { return k == 0 ? ga : k == gn ? gb : f[i0 + k].p; };
        size_t gi = 0, hj = 0;
        auto inside = [&](V2 p, V2 u, V2 v) {  // p on o's side of the line u v, by more than tol_
            const V2 e = v - u;
            return cross(e, p - u) > 1e-12 * (1 + dot(e, e));
        };
        if (inside(h[0], gp(0), gp(1))) return true;
        while (gi < gn && hj < hn) {
            const V2 g1 = gp(gi + 1);
            if (cross(g1 - o_, h[hj + 1] - o_) >= 0) {  // a point of the front first
                const V2 u = h[hj], v = h[hj + 1], e = v - u;
                if (cross(e, g1 - u) < -1e-12 * (1 + dot(e, e))) return true;  // beyond the chain
                ++gi;
            } else {
                if (inside(h[hj + 1], gp(gi), g1)) return true;
                ++hj;
            }
        }
        return false;
    }

    // The front of sector s and the chain h (a polyline turning one way, between the rays through its ends):
    // the nearer of the two at every angle. What the chain cuts away of the front gets its colour difference.
    void mergeChain(int s, bool startRay, bool endRay) {
        auto& f = sec_[s].f;
        const auto& h = chain_;
        const size_t m = f.size() - 1, hn = h.size() - 1;
        const V2 a = h.front() - o_, b = h.back() - o_;
        const size_t i = startRay ? 0 : before(f, a, true);
        size_t j = endRay ? m - 1 : before(f, b, false);
        if (j < i) j = i;
        const Node ga = startRay ? f[0] : Node{onRay(f[i].p, f[i + 1].p, a), f[i].col};
        const Node gb = endRay ? f[m] : Node{onRay(f[j].p, f[j + 1].p, b), f[j].col};
        work_ += int64_t(j - i + 1 + hn);
        if (!cuts(ga.p, gb.p, f, i, j, h)) return;
        g_.clear();
        g_.push_back(ga);
        for (size_t k = i + 1; k <= j; ++k) g_.push_back(f[k]);
        g_.push_back(gb);
        const size_t gn = g_.size() - 1;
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
        bool st = nearer(g_[0].p, h[0]), changed = st;
        V2 from = g_[0].p;  // where the stretch of the front being cut away began
        if (st) emit(h[0], cur_);
        else emit(g_[0].p, g_[0].col);
        while (gi < gn || hj < hn) {
            bool takeG, takeH;
            if (gi == gn) takeG = false, takeH = true;
            else if (hj == hn) takeG = true, takeH = false;
            else {
                const double c = cross(g_[gi + 1].p - o_, h[hj + 1] - o_);
                takeG = c >= 0;
                takeH = c <= 0;
            }
            const size_t gs = std::min(gi, gn - 1), hs = std::min(hj, hn - 1);
            const V2 dir = takeG ? g_[gi + 1].p - o_ : h[hj + 1] - o_;
            const V2 ng = takeG ? g_[gi + 1].p : gi == gn ? g_[gn].p : onRay(g_[gs].p, g_[gs + 1].p, dir);
            const V2 nh = takeH ? h[hj + 1] : hj == hn ? h[hn] : onRay(h[hs], h[hs + 1], dir);
            const bool ns = nearer(ng, nh);
            if (ns != st) {
                const V2 x = meet(g_[gs].p, g_[gs + 1].p, h[hs], h[hs + 1]);
                if (st) {
                    cut(from, x, g_[gs].col);
                    emit(x, g_[gs].col);
                } else {
                    emit(x, cur_);
                    from = x;
                    changed = true;
                }
            }
            if (takeG) {
                if (ns) {
                    cut(from, ng, g_[gi].col);
                    from = ng;
                } else {
                    emit(ng, g_[gi + 1].col);
                }
                ++gi;
            }
            if (takeH) {
                if (ns) emit(nh, cur_);
                ++hj;
            }
            st = ns;
        }
        if (!changed) return;
        if (st && !endRay) emit(g_[gn].p, g_[gn].col);
        nf_.clear();
        if (!startRay) nf_.insert(nf_.end(), f.begin(), f.begin() + std::ptrdiff_t(i) + 1);
        nf_.insert(nf_.end(), e_.begin(), e_.end());
        if (!endRay) nf_.insert(nf_.end(), f.begin() + std::ptrdiff_t(j) + 1, f.end());
        f.swap(nf_);
        double r = 0;
        for (const Node& k : f) r = std::max(r, dist(k.p));
        sec_[s].rmax = r;
    }

    std::vector<Piece>& out_;
    V2 o_;
    int w_, h_;
    double tol_;
    int64_t budget_, work_ = 0;
    int g0_, g1_;
    bool zero_;  // the group holds the ray to the right of o
    uint32_t cur_ = 0;
    V2 ray_[kSectors + 1];
    Sector sec_[kSectors];
    std::vector<V2> pts_, chain_;
    std::vector<uint8_t> ok_;
    int turns_ = 0;
    const char* why_ = nullptr;
    std::vector<Q> q_;
    std::vector<Node> g_, e_, nf_;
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
    // The colours, and the outlines in the device (once, for every group).
    std::unordered_map<uint32_t, uint32_t> colourOf;
    palette_.assign(4, 0.f);
    const size_t runLen = kEnd - k0;
    std::vector<uint32_t> colAt(runLen, 0);
    std::vector<size_t> slot(runLen + 1, 0);
    std::vector<uint32_t> clipAt;
    for (size_t i = k0; i < kEnd; ++i) {
        const Cmd& c = d.cmds[i];
        slot[i - k0 + 1] = slot[i - k0];
        if (c.op == Op::Path) {
            const uint32_t abgr = paints[c.paint].fill | 0xff000000u;
            auto [it, fresh] = colourOf.emplace(abgr, uint32_t(palette_.size() / 4));
            if (fresh)
                palette_.insert(palette_.end(), {float(abgr & 0xff), float((abgr >> 8) & 0xff), float((abgr >> 16) & 0xff), 1.f});
            colAt[i - k0] = it->second;
        } else if (c.op == Op::ClipPush) {
            slot[i - k0 + 1] += size_t(c.b) + 1;
            clipAt.push_back(uint32_t(i));
        }
    }
    std::vector<float> curves(slot[runLen] * 8);
    std::vector<int16_t> spans(slot[runLen] * 2);
    std::vector<uint32_t> ncurves(runLen, 0);
    std::atomic<bool> bad{false};
    constexpr int kDecodeTasks = 64;
    forEach(kDecodeTasks, [&](int t) {
        PathScratch tps;
        for (size_t k = clipAt.size() * size_t(t) / kDecodeTasks; k < clipAt.size() * size_t(t + 1) / kDecodeTasks; ++k) {
            const size_t i = clipAt[k] - k0;
            float* v = &curves[slot[i] * 8];
            const size_t nc = outlineOf(d, d.cmds[clipAt[k]], M, tps, v);
            ncurves[i] = uint32_t(nc);
            if (!nc) {
                bad = true;
                continue;
            }
            // Followed with the angle around o increasing (the control polygon's orientation).
            auto at = [&](size_t c, int p) { return V2{v[8 * c + 2 * p], v[8 * c + 2 * p + 1]}; };
            double area = 0;
            for (size_t c = 0; c < nc; ++c)
                for (int p = 0; p < 3; ++p) area += cross(at(c, p) - o, at(c, p + 1) - o);
            if (!(std::abs(area) > 1e-9)) {
                bad = true;
                continue;
            }
            if (area < 0) {
                std::reverse(reinterpret_cast<std::array<float, 8>*>(v), reinterpret_cast<std::array<float, 8>*>(v) + nc);
                for (size_t c = 0; c < nc; ++c) {
                    float* q = v + 8 * c;
                    std::swap(q[0], q[6]), std::swap(q[1], q[7]), std::swap(q[2], q[4]), std::swap(q[3], q[5]);
                }
            }
            int16_t* sp = &spans[slot[i] * 2];
            for (size_t c = 0; c < nc; ++c) {
                const Curve cu{at(c, 0), at(c, 1), at(c, 2), at(c, 3)};
                const bool one = oneWay(o, cu);
                sp[2 * c] = int16_t(one ? sectorAt(cu.a - o) : -1);
                sp[2 * c + 1] = int16_t(one ? sectorAt(cu.d - o) : -1);
            }
        }
    });
    if (bad) {
        declined = "clip not one closed outline with an area";
        return false;
    }
    // The groups of sectors, each through the whole run.
    const int64_t budget = int64_t(workScale * (5e7 + 4000.0 * double(nclips)));
    std::vector<std::vector<RingSettler::Piece>> out(kGroups);
    std::vector<int64_t> spent(kGroups, 0);
    std::vector<const char*> why(kGroups, nullptr);
    std::atomic<bool> stop{false};
    forEach(kGroups, [&](int g) {
        RingSettler rs(out[size_t(g)], o, w, h, 1.0 / 128, budget / 4, g * kGroupSectors, (g + 1) * kGroupSectors);
        std::vector<Curve> outline;
        for (size_t i = k0; i < kEnd && !stop.load(std::memory_order_relaxed); ++i) {
            const Cmd& c = d.cmds[i];
            if (c.op == Op::Path) {
                rs.fill(colAt[i - k0]);
            } else if (c.op == Op::ClipPush) {
                const float* v = &curves[slot[i - k0] * 8];
                outline.resize(ncurves[i - k0]);
                for (Curve& k : outline) {
                    k = {{v[0], v[1]}, {v[2], v[3]}, {v[4], v[5]}, {v[6], v[7]}};
                    v += 8;
                }
                if (!rs.clip(outline, &spans[slot[i - k0] * 2])) {
                    why[size_t(g)] = rs.why();
                    stop = true;
                    break;
                }
            }
        }
        if (!why[size_t(g)]) rs.finish();
        spent[size_t(g)] = rs.work();
    });
    for (int g = 0; g < kGroups; ++g) work += spent[size_t(g)];
    for (int g = 0; g < kGroups; ++g)
        if (why[size_t(g)] && !declined) declined = why[size_t(g)];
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
        std::vector<RingSettler::Piece>().swap(v);
    }
    pieces = pieces_.size();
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
    const std::vector<uint32_t>& list = strips_[size_t(y / kStrip)];
    for (int k = 0; k < 8; ++k) {
        // Where the pieces cross this row of samples, with the change of colour across each, left to right.
        const double sy = y + (k + 0.5) / 8;
        cross.clear();
        for (const uint32_t i : list) {
            const Piece& p = pieces_[i];
            if (!(sy >= std::min(p.y0, p.y1) && sy < std::max(p.y0, p.y1))) continue;
            const double xc = std::clamp(p.x0 + (sy - p.y0) * (double(p.x1) - p.x0) / (double(p.y1) - p.y0), 0.0, double(w_));
            const float sgn = p.y1 > p.y0 ? 1.f : -1.f;
            const float* cin = &palette_[size_t(p.cin) * 4];
            const float* cout = &palette_[size_t(p.cout) * 4];
            cross.push_back({float(xc), sgn * (cout[0] - cin[0]), sgn * (cout[1] - cin[1]), sgn * (cout[2] - cin[2]),
                             sgn * (cout[3] - cin[3])});
        }
        std::stable_sort(cross.begin(), cross.end(), [](const auto& a, const auto& b) { return a[0] < b[0]; });
        double c4[4] = {0, 0, 0, 0};
        size_t j = 0;
        for (size_t q = 0; q < n; ++q)
            for (int c = 0; c < 8; ++c) {
                const float sx = float(xs[q] + (c + 0.5) / 8);  // a sample at or right of a crossing is beyond it
                for (; j < cross.size() && cross[j][0] <= sx; ++j)
                    for (int ch = 0; ch < 4; ++ch) c4[ch] += cross[j][size_t(ch) + 1];
                out[q * 64 + size_t(8 * k + c)] =
                    c4[3] > 0.5 ? 0xff000000u | q8(float(c4[2])) << 16 | q8(float(c4[1])) << 8 | q8(float(c4[0])) : 0;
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
