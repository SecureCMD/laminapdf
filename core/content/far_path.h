// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Paths with points very far from what can be seen, brought near it before they are kept.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

#include "displaylist/display_list.h"

namespace leyenda {

// The points of a display list are floats, and share one step once compact: a point 1e10 units away would leave
// neither the slope of its own path nor the place of every other path of the list. Such a path is cut at the sides
// of a square well outside the list's frame, and what lies beyond a side is moved onto it. The frame holds all that
// can be seen of the list wherever it is drawn, so the square serves every placement of a list used many times.
// Nothing changes inside the square: neither the path there nor how many times it winds around each point; what
// moved stays farther from the frame than the stroke reaches. One path then serves fill, stroke and clip alike.
class FarPath {
public:
    static constexpr double kFar = double(1 << 19);

    struct Dashes {
        double period = 0;  // 0: not dashed
        double a = 1, b = 0, c = 0, d = 1;  // from DL vectors to the units the period is in
    };

    // How far from the origin a point of this list must be for its path to be looked at. A page is drawn at its own
    // size; the others may be enlarged, and their step is finer the more they are: in proportion to their frame.
    static double farOf(const DL& dl, bool page) {
        return page ? kFar : std::min(kFar, 256 * 32768.0 * dl.fs);
    }

    // 'reach': how far the stroke goes from its path (0: no stroke).
    FarPath(const DL& dl, double far, double reach, const Dashes& dashes) : dash_(dashes), cx_(dl.fcx), cy_(dl.fcy) {
        const double frame = 32768.0 * dl.fs;
        // no farther out than it must: the nearer the ends of a line, the finer its slope
        side_ = std::max(2 * frame, frame + 1.01 * std::min(reach, 1e30));
        keep_ = 1.25 * side_;
        far_ = std::max(far, keep_);
        x0_ = cx_ - side_, x1_ = cx_ + side_;
        y0_ = cy_ - side_, y1_ = cy_ + side_;
    }
    // Whether a path may keep this point, when it has no other too far.
    bool holds(double x, double y) const { return std::fabs(x - cx_) <= far_ && std::fabs(y - cy_) <= far_; }

    // The path 'verbs', 'pts' (x, y pairs; float or double) written to 'outVerbs', 'outPts'.
    template <class V, class P, class T>
    void clip(const V& verbs, const T* pts, V& outVerbs, P& outPts) {
        Writer<V, P> w{*this, outVerbs, outPts};
        const size_t n = verbs.size();
        auto next = [&] {
            const Pt p{finite(double(pts[0])), finite(double(pts[1]))};
            pts += 2;
            return p;
        };
        Pt cur{0, 0}, start{0, 0};  // of the path as given
        bool open = false;          // in a subpath that is not closed: a fill closes it all the same
        Pt last{0, 0};              // where that one ends
        // A subpath from 'start', its verbs after the first from k on.
        auto begin = [&](size_t k) {
            const T* p = pts;
            for (; k < n && Verb(verbs[k]) != Verb::Move && Verb(verbs[k]) != Verb::Close; ++k)
                p += Verb(verbs[k]) == Verb::Cubic ? 6 : 2;
            open = k == n || Verb(verbs[k]) == Verb::Move;
            last = p == pts ? start : Pt{finite(double(p[-2])), finite(double(p[-1]))};
            w.begin(start, last, open);
        };
        auto end = [&] {
            if (open) w.end(last, start);
            open = false;
        };
        for (size_t k = 0; k < n; ++k) {
            const Verb v = Verb(verbs[k]);
            if (k > 0 && v != Verb::Move && Verb(verbs[k - 1]) == Verb::Close) begin(k);  // on from the one closed
            switch (v) {
                case Verb::Move:
                    end();
                    cur = start = next();
                    begin(k + 1);
                    break;
                case Verb::Line: {
                    const Pt b = next();
                    w.line(cur, b);
                    cur = b;
                    break;
                }
                case Verb::Cubic: {
                    const Pt b = next(), c = next(), d = next();
                    w.cubic(cur, b, c, d, kHalvings);
                    w.to(kept(d));
                    cur = d;
                    break;
                }
                case Verb::Close:
                    if (!(near(cur) && near(start))) w.line(cur, start);  // the closing line, cut like the others
                    w.put(Verb::Close, {});
                    cur = start;
                    break;
            }
        }
        end();
    }

private:
    struct Pt {
        double x, y;
    };
    static constexpr int kHalvings = 120;

    static double finite(double v) { return v == v ? std::clamp(v, -1e150, 1e150) : 0; }
    static Pt half(Pt a, Pt b) { return {a.x / 2 + b.x / 2, a.y / 2 + b.y / 2}; }
    bool near(Pt p) const { return std::fabs(p.x - cx_) <= keep_ && std::fabs(p.y - cy_) <= keep_; }
    bool inside(Pt p) const { return p.x > x0_ && p.x < x1_ && p.y > y0_ && p.y < y1_; }
    Pt clamped(Pt p) const { return {std::clamp(p.x, x0_, x1_), std::clamp(p.y, y0_, y1_)}; }
    Pt kept(Pt p) const { return near(p) ? p : clamped(p); }
    // a * b - c * d, right to the last digits also when the products nearly cancel
    static double minus(double a, double b, double c, double d) {
        const double cd = c * d;
        return std::fma(a, b, -cd) - std::fma(c, d, -cd);
    }
    // Lengths count only for dashes.
    double length(Pt a, Pt b) const {
        if (!(dash_.period > 0)) return 0;
        const double x = b.x - a.x, y = b.y - a.y;
        return std::hypot(dash_.a * x + dash_.c * y, dash_.b * x + dash_.d * y);
    }
    double length(Pt a, Pt b, Pt c, Pt d) const {
        if (!(dash_.period > 0)) return 0;
        constexpr int kSteps = 256;
        double sum = 0;
        Pt p = a;
        for (int i = 1; i <= kSteps; ++i) {
            const double t = double(i) / kSteps, u = 1 - t;
            const double w0 = u * u * u, w1 = 3 * u * u * t, w2 = 3 * u * t * t, w3 = t * t * t;
            const Pt q{w0 * a.x + w1 * b.x + w2 * c.x + w3 * d.x, w0 * a.y + w1 * b.y + w2 * c.y + w3 * d.y};
            sum += length(p, q);
            p = q;
        }
        return sum;
    }

    template <class V, class P>
    struct Writer {
        const FarPath& f;
        V& verbs;
        P& pts;
        Pt at{0, 0};      // the end of the path written
        double owed = 0;  // how much longer the path as given is than the one written, since they last agreed

        void put(Verb v, std::initializer_list<Pt> ps) {
            verbs.push_back(uint8_t(v));
            for (const Pt& p : ps) {
                pts.push_back(float(p.x));
                pts.push_back(float(p.y));
            }
        }
        // A line outside the square, that the path as given does not have.
        void to(Pt p) {
            if (p.x == at.x && p.y == at.y) return;
            put(Verb::Line, {p});
            owed -= f.length(at, p);
            at = p;
        }
        // Before the path goes on as given: a line straight out from the square and back, as long as what is owed
        // less whole periods, so the dashes go on in step.
        void settle() {
            const double period = f.dash_.period, all = owed;
            owed = 0;
            if (!(period > 0) || all == 0) return;
            const double rest = all - period * std::floor(all / period);
            if (!(rest > 1e-6 * period && rest < (1 - 1e-6) * period)) return;
            const double x = at.x - f.cx_, y = at.y - f.cy_;
            const Pt way = std::fabs(x) >= std::fabs(y) ? Pt{x < 0 ? -1. : 1., 0} : Pt{0, y < 0 ? -1. : 1.};
            const double out = rest / 2 / f.length({0, 0}, way);
            if (!(out < f.side_ / 2)) return;  // dashes this long go out of step
            const Pt back = at;
            put(Verb::Line, {Pt{at.x + way.x * out, at.y + way.y * out}});
            put(Verb::Line, {back});
        }
        // The line from a to b cut where it crosses the lines the sides lie on: a, the cuts in order, b.
        struct Cuts {
            Pt p[6];
            int n;
        };
        Cuts cuts(Pt a, Pt b) const {
            struct Cross {
                double key;
                Pt p;
            } cross[4];
            int n = 0;
            const double dx = b.x - a.x, dy = b.y - a.y, k = minus(a.y, b.x, a.x, b.y);
            const double big = std::max(std::fabs(dx), std::fabs(dy));
            auto add = [&](Pt p) {  // in its place among the others
                const double key = p.x * (dx / big) + p.y * (dy / big);
                int i = n++;
                for (; i > 0 && cross[i - 1].key > key; --i) cross[i] = cross[i - 1];
                cross[i] = {key, p};
            };
            for (const double s : {f.x0_, f.x1_})
                if ((a.x < s) != (b.x < s)) add({s, dy == 0 ? a.y : (s * dy + k) / dx});
            for (const double s : {f.y0_, f.y1_})
                if ((a.y < s) != (b.y < s)) add({dx == 0 ? a.x : (s * dx - k) / dy, s});
            Cuts c;
            c.p[0] = a;
            for (int i = 0; i < n; ++i) c.p[i + 1] = cross[i].p;
            c.p[n + 1] = b;
            c.n = n + 2;
            return c;
        }
        void line(Pt a, Pt b) {
            if (f.near(a) && f.near(b)) {
                settle();
                put(Verb::Line, {b});
                at = b;
                return;
            }
            const Cuts c = cuts(a, b);
            for (int i = 0; i + 1 < c.n; ++i) {
                const Pt p = c.p[i], q = c.p[i + 1];
                to(f.clamped(p));
                if (f.inside(half(p, q))) {
                    settle();
                    at = f.clamped(q);
                    put(Verb::Line, {at});
                } else {
                    owed += f.length(p, q);
                    to(f.clamped(q));
                }
            }
            to(f.kept(b));
        }
        // The line that closes an open subpath when it is filled is not written, as the stroke lacks it: the path
        // starts and ends where that line meets the square, so the straight line between both is the same one.
        void begin(Pt start, Pt last, bool open) {
            at = f.kept(start);
            owed = 0;
            if (open && !(f.near(start) && f.near(last))) {
                const Cuts c = cuts(last, start);
                int i = 0;
                while (i + 1 < c.n && !f.inside(half(c.p[i], c.p[i + 1]))) ++i;
                if (i + 2 < c.n) {  // in and out again before the start
                    at = f.clamped(c.p[i + 1]);
                    put(Verb::Move, {at});
                    for (i += 2; i < c.n; ++i) to(f.clamped(c.p[i]));
                    to(f.kept(start));
                    return;
                }
            }
            put(Verb::Move, {at});
        }
        void end(Pt last, Pt start) {
            if (f.near(start) && f.near(last)) return;
            const Cuts c = cuts(last, start);
            for (int i = 0; i + 1 < c.n; ++i) {
                if (f.inside(half(c.p[i], c.p[i + 1]))) return;
                to(f.clamped(c.p[i]));
                to(f.clamped(c.p[i + 1]));
            }
            to(f.kept(start));
        }
        // Kept where its control points are near, moved where they all lie beyond one side, else halved.
        void cubic(Pt a, Pt b, Pt c, Pt d, int depth) {
            if (f.near(a) && f.near(b) && f.near(c) && f.near(d)) {
                to(a);
                settle();
                put(Verb::Cubic, {b, c, d});
                at = d;
                return;
            }
            const bool beyond = std::min({a.x, b.x, c.x, d.x}) >= f.x1_ || std::max({a.x, b.x, c.x, d.x}) <= f.x0_ ||
                                std::min({a.y, b.y, c.y, d.y}) >= f.y1_ || std::max({a.y, b.y, c.y, d.y}) <= f.y0_;
            if (beyond || depth == 0) {
                to(f.clamped(a));
                owed += f.length(a, b, c, d);
                to(f.clamped(d));
                return;
            }
            const Pt ab = half(a, b), bc = half(b, c), cd = half(c, d), abc = half(ab, bc), bcd = half(bc, cd);
            const Pt m = half(abc, bcd);
            cubic(a, ab, abc, m, depth - 1);
            cubic(m, bcd, cd, d, depth - 1);
        }
    };

    Dashes dash_;
    double cx_, cy_, side_;  // the square: its centre, half its side
    double keep_, far_;      // how far points stay as they are in a path that is cut, and in one that need not be
    double x0_, y0_, x1_, y1_;
};

}  // namespace leyenda
