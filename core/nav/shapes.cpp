// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/shapes.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace leyenda::ink {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct P {
    double x, y;
};

double dist(P a, P b) { return std::hypot(a.x - b.x, a.y - b.y); }

double segDist(P p, P a, P b) {
    const double dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy;
    double t = l2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    return std::hypot(a.x + t * dx - p.x, a.y + t * dy - p.y);
}

double pathLength(const std::vector<P>& v) {
    double l = 0;
    for (size_t i = 1; i < v.size(); ++i) l += dist(v[i - 1], v[i]);
    return l;
}

// Ramer-Douglas-Peucker on an open polyline; indices kept.
void rdp(const std::vector<P>& v, size_t a, size_t b, double eps, std::vector<size_t>& keep) {
    double best = -1;
    size_t at = a;
    for (size_t i = a + 1; i < b; ++i) {
        const double d = segDist(v[i], v[a], v[b]);
        if (d > best) best = d, at = i;
    }
    if (best > eps) {
        rdp(v, a, at, eps, keep);
        keep.push_back(at);
        rdp(v, at, b, eps, keep);
    }
}

std::vector<P> simplify(const std::vector<P>& v, double eps) {
    std::vector<size_t> keep{0};
    if (v.size() > 1) rdp(v, 0, v.size() - 1, eps, keep);
    keep.push_back(v.size() - 1);
    std::sort(keep.begin(), keep.end());
    keep.erase(std::unique(keep.begin(), keep.end()), keep.end());
    std::vector<P> out;
    for (size_t i : keep) out.push_back(v[i]);
    return out;
}

// Mean distance of points from a closed or open polyline.
double meanDist(const std::vector<P>& pts, const std::vector<P>& poly, bool closed) {
    if (pts.empty() || poly.size() < 2) return 1e300;
    double sum = 0;
    for (P p : pts) {
        double best = 1e300;
        for (size_t i = 0; i + 1 < poly.size(); ++i) best = std::min(best, segDist(p, poly[i], poly[i + 1]));
        if (closed) best = std::min(best, segDist(p, poly.back(), poly.front()));
        sum += best;
    }
    return sum / double(pts.size());
}

// Turning angle at b, in degrees (0: straight on).
double turn(P a, P b, P c) {
    const double a1 = std::atan2(b.y - a.y, b.x - a.x), a2 = std::atan2(c.y - b.y, c.x - b.x);
    double d = std::fabs(a2 - a1) * 180 / kPi;
    return d > 180 ? 360 - d : d;
}

void boxOf(const std::vector<P>& v, double b[4]) {
    b[0] = b[1] = 1e300, b[2] = b[3] = -1e300;
    for (P p : v) b[0] = std::min(b[0], p.x), b[1] = std::min(b[1], p.y), b[2] = std::max(b[2], p.x), b[3] = std::max(b[3], p.y);
}

void put(FittedShape& s, const std::vector<P>& v) {
    s.points.clear();
    for (P p : v) s.points.push_back(p.x), s.points.push_back(p.y);
    boxOf(v, s.box);
}

// A closed stroke as an ellipse: centre and axes from the second moments of the outline (uniform along it),
// then scaled so that the points' mean normalised radius is 1. err: mean distance from it.
bool fitEllipse(const std::vector<P>& v, double& cx, double& cy, double& a, double& b, double& th, double& err) {
    // weight each point by the outline length around it, so dense slow parts do not pull the fit
    double W = 0, mx = 0, my = 0;
    const size_t n = v.size();
    std::vector<double> w(n);
    for (size_t i = 0; i < n; ++i) {
        w[i] = 0.5 * (dist(v[i], v[(i + n - 1) % n]) + dist(v[i], v[(i + 1) % n]));
        W += w[i], mx += w[i] * v[i].x, my += w[i] * v[i].y;
    }
    if (!(W > 0)) return false;
    mx /= W, my /= W;
    double sxx = 0, syy = 0, sxy = 0;
    for (size_t i = 0; i < n; ++i) {
        const double x = v[i].x - mx, y = v[i].y - my;
        sxx += w[i] * x * x, syy += w[i] * y * y, sxy += w[i] * x * y;
    }
    sxx /= W, syy /= W, sxy /= W;
    th = 0.5 * std::atan2(2 * sxy, sxx - syy);
    const double c = std::cos(th), s = std::sin(th);
    const double vu = c * c * sxx + 2 * c * s * sxy + s * s * syy, vv = s * s * sxx - 2 * c * s * sxy + c * c * syy;
    if (!(vu > 0 && vv > 0)) return false;
    // the axes: least squares of A u^2 + B t^2 = 1 in the turned frame
    double suu = 0, stt = 0, sut = 0, su = 0, st = 0;
    for (size_t i = 0; i < n; ++i) {
        const double x = v[i].x - mx, y = v[i].y - my, u = c * x + s * y, t = -s * x + c * y;
        const double u2 = u * u, t2 = t * t;
        suu += w[i] * u2 * u2, stt += w[i] * t2 * t2, sut += w[i] * u2 * t2, su += w[i] * u2, st += w[i] * t2;
    }
    const double det = suu * stt - sut * sut;
    if (!(std::fabs(det) > 0)) return false;
    const double A = (su * stt - st * sut) / det, B = (st * suu - su * sut) / det;
    if (!(A > 0 && B > 0)) return false;
    a = 1 / std::sqrt(A), b = 1 / std::sqrt(B);
    double e = 0;
    for (size_t i = 0; i < n; ++i) {
        const double x = v[i].x - mx, y = v[i].y - my, u = c * x + s * y, t = -s * x + c * y;
        const double r = std::hypot(u / a, t / b);
        e += w[i] * std::fabs(r - 1) * std::sqrt(a * b);
    }
    err = e / W;
    cx = mx, cy = my;
    return true;
}

}  // namespace

FittedShape fitShape(const std::vector<std::vector<double>>& strokes, double tolerance) {
    FittedShape out;
    if (!(tolerance > 0)) tolerance = 0.06;
    std::vector<std::vector<P>> ss;
    for (const auto& s : strokes) {
        std::vector<P> v;
        for (size_t i = 0; i + 1 < s.size(); i += 2)
            if (std::isfinite(s[i]) && std::isfinite(s[i + 1]) && (v.empty() || dist(v.back(), {s[i], s[i + 1]}) > 1e-6))
                v.push_back({s[i], s[i + 1]});
        if (v.size() >= 2) ss.push_back(std::move(v));
    }
    if (ss.empty()) return out;
    // the main stroke: the longest
    std::sort(ss.begin(), ss.end(), [](const auto& a, const auto& b) { return pathLength(a) > pathLength(b); });
    const std::vector<P>& m = ss[0];
    double box[4];
    boxOf(m, box);
    const double size = std::max(std::hypot(box[2] - box[0], box[3] - box[1]), 1e-9);
    const double len = pathLength(m);
    if (len < 1e-6) return out;
    const double tol = tolerance * size;
    const bool closed = dist(m.front(), m.back()) < 0.2 * size && len > 2 * size;

    if (!closed) {
        // a line, from the start, as far as the ink keeps close to the chord; what follows near the end: a head
        size_t end = m.size() - 1;
        auto straight = [&](size_t e) {
            double worst = 0;
            for (size_t i = 0; i <= e; ++i) worst = std::max(worst, segDist(m[i], m[0], m[e]));
            return worst <= std::max(tol, 0.04 * dist(m[0], m[e]));
        };
        while (end > 1 && !straight(end)) --end;
        const double chord = dist(m[0], m[end]);
        const bool whole = end == m.size() - 1;
        auto headAt = [&](P tip, P from, const std::vector<P>& h) {
            // a head: ink near the tip, going back from it at 15 to 75 degrees to the line, on both sides
            const double ang = std::atan2(tip.y - from.y, tip.x - from.x);
            bool left = false, right = false;
            for (P p : h) {
                const double d = dist(p, tip);
                if (d > 0.4 * chord) return false;
                if (d < 0.05 * chord) continue;
                double a = std::atan2(p.y - tip.y, p.x - tip.x) - (ang + kPi);
                while (a > kPi) a -= 2 * kPi;
                while (a < -kPi) a += 2 * kPi;
                const double deg = std::fabs(a) * 180 / kPi;
                if (deg >= 12 && deg <= 80) (a > 0 ? left : right) = true;
            }
            return left && right;
        };
        if (chord > 0.5 * len || (whole && chord > 0.9 * len)) {
            // the rest of the main stroke and the other strokes, as a head at either end
            std::vector<P> rest(m.begin() + long(end) + 1, m.end());  // after the line's end
            for (size_t k = 1; k < ss.size(); ++k) rest.insert(rest.end(), ss[k].begin(), ss[k].end());
            const P a = m[0], b = m[end];
            out.points = {a.x, a.y, b.x, b.y};
            boxOf({a, b}, out.box);
            out.error = meanDist(std::vector<P>(m.begin(), m.begin() + long(end) + 1), {a, b}, false) / size;
            if (rest.empty()) {
                out.kind = Shape::Line;
                return out;
            }
            // which end the extra ink is near
            P mid{0, 0};
            for (P p : rest) mid.x += p.x, mid.y += p.y;
            mid.x /= double(rest.size()), mid.y /= double(rest.size());
            if (dist(mid, b) <= dist(mid, a) ? headAt(b, a, rest) : false) out.arrowEnd = true;
            else if (dist(mid, a) < dist(mid, b) && headAt(a, b, rest)) out.arrowStart = true;
            if (out.arrowStart || out.arrowEnd) {
                out.kind = Shape::Arrow;
                return out;
            }
            if (whole && ss.size() == 1) {
                out.kind = Shape::Line;
                return out;
            }
        }
        // a polyline of a few straight pieces
        const std::vector<P> poly = simplify(m, tol);
        if (poly.size() >= 3 && poly.size() <= 8) {
            const double e = meanDist(m, poly, false);
            bool corners = true;
            for (size_t i = 1; i + 1 < poly.size(); ++i) corners = corners && turn(poly[i - 1], poly[i], poly[i + 1]) > 20;
            if (corners && e <= 0.5 * tol) {
                out.kind = Shape::Polyline;
                put(out, poly);
                out.error = e / size;
            }
        }
        return out;
    }

    // closed: a polygon of a few corners, or an ellipse, whichever fits better
    std::vector<P> ring = m;
    ring.back() = ring.front();
    std::vector<P> poly = simplify(ring, tol);
    if (poly.size() > 1 && dist(poly.front(), poly.back()) < tol) poly.pop_back();
    // drop corners where the outline hardly turns (the start's seam)
    for (bool again = true; again && poly.size() > 3;) {
        again = false;
        for (size_t i = 0; i < poly.size(); ++i) {
            const P a = poly[(i + poly.size() - 1) % poly.size()], b = poly[i], c = poly[(i + 1) % poly.size()];
            if (turn(a, b, c) < 25) {
                poly.erase(poly.begin() + long(i));
                again = true;
                break;
            }
        }
    }
    const double polyErr = poly.size() >= 3 ? meanDist(m, poly, true) : 1e300;
    double cx = 0, cy = 0, a = 0, b = 0, th = 0, ellErr = 1e300;
    const bool ell = fitEllipse(std::vector<P>(m.begin(), m.end() - (dist(m.front(), m.back()) < 1e-9 ? 1 : 0)), cx, cy,
                                a, b, th, ellErr);
    const bool polygonFits = poly.size() >= 3 && poly.size() <= 8 && polyErr <= 0.6 * tol;
    const bool ellipseFits = ell && ellErr <= 0.6 * tol;
    if (ellipseFits && (!polygonFits || ellErr < 0.7 * polyErr)) {
        out.kind = Shape::Ellipse;
        out.error = ellErr / size;
        // level when its axes lie along x and y (or it is nearly round)
        double deg = std::fmod(std::fabs(th) * 180 / kPi, 90);
        deg = std::min(deg, 90 - deg);
        out.level = deg <= 10 || std::fabs(a - b) < 0.08 * std::max(a, b);
        std::vector<P> v;
        for (int i = 0; i < 32; ++i) {
            const double t = 2 * kPi * i / 32, u = a * std::cos(t), w = b * std::sin(t);
            v.push_back({cx + u * std::cos(th) - w * std::sin(th), cy + u * std::sin(th) + w * std::cos(th)});
        }
        put(out, v);
        if (out.level) {
            // the box of the level ellipse: its axes along x and y
            const bool swap = std::fabs(std::sin(th)) > std::fabs(std::cos(th));
            const double ax = swap ? b : a, ay = swap ? a : b;
            out.box[0] = cx - ax, out.box[1] = cy - ay, out.box[2] = cx + ax, out.box[3] = cy + ay;
        }
        return out;
    }
    if (!polygonFits) return out;
    out.error = polyErr / size;
    if (poly.size() == 4) {
        bool right = true;
        for (size_t i = 0; i < 4; ++i) right = right && std::fabs(turn(poly[(i + 3) % 4], poly[i], poly[(i + 1) % 4]) - 90) <= 18;
        if (right) {
            out.kind = Shape::Rectangle;
            // the sides' mean direction, then a true rectangle about the corners' centre
            double sc = 0, ss2 = 0;
            for (size_t i = 0; i < 4; ++i) {
                const double ang = 4 * std::atan2(poly[(i + 1) % 4].y - poly[i].y, poly[(i + 1) % 4].x - poly[i].x);
                sc += std::cos(ang), ss2 += std::sin(ang);
            }
            const double dir = std::atan2(ss2, sc) / 4, c = std::cos(dir), s = std::sin(dir);
            // the sides from the corners' mean extent across that direction (the ink overshoots at corners)
            double cu[4], cw[4];
            for (size_t i = 0; i < 4; ++i) cu[i] = c * poly[i].x + s * poly[i].y, cw[i] = -s * poly[i].x + c * poly[i].y;
            std::sort(cu, cu + 4), std::sort(cw, cw + 4);
            const double u0 = 0.5 * (cu[0] + cu[1]), u1 = 0.5 * (cu[2] + cu[3]), w0 = 0.5 * (cw[0] + cw[1]), w1 = 0.5 * (cw[2] + cw[3]);
            const std::vector<P> rect = {{c * u0 - s * w0, s * u0 + c * w0}, {c * u1 - s * w0, s * u1 + c * w0},
                                         {c * u1 - s * w1, s * u1 + c * w1}, {c * u0 - s * w1, s * u0 + c * w1}};
            double deg = std::fmod(std::fabs(dir) * 180 / kPi, 90);
            deg = std::min(deg, 90 - deg);
            out.level = deg <= 10;
            put(out, rect);
            if (out.level) {
                // level: the box of the corners
                double bx[4];
                boxOf(rect, bx);
                const double mxx = 0.5 * (bx[0] + bx[2]), myy = 0.5 * (bx[1] + bx[3]);
                const double hw = 0.5 * (deg < 45 ? (u1 - u0) : (w1 - w0)), hh = 0.5 * (deg < 45 ? (w1 - w0) : (u1 - u0));
                const bool swap = std::fabs(std::sin(dir)) > std::fabs(std::cos(dir));
                const double ex = swap ? hh : hw, ey = swap ? hw : hh;
                out.box[0] = mxx - ex, out.box[1] = myy - ey, out.box[2] = mxx + ex, out.box[3] = myy + ey;
            }
            return out;
        }
    }
    out.kind = Shape::Polygon;
    put(out, poly);
    return out;
}

}  // namespace leyenda::ink
