// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/ink.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace leyenda {

namespace {

constexpr int kMaxStrokes = 1 << 16;
constexpr size_t kMaxPoints = size_t(1) << 18;  // over all strokes
constexpr double kMaxCoord = 1e7;
constexpr double kMaxWidth = 1e4;
constexpr double kMergeDist = 1e-4;  // consecutive points closer than this are one point
constexpr double kFlatness = 0.02;   // page units
constexpr int kMaxPieces = 16;       // pieces per smoothed segment of a variable-width stroke
constexpr double kCircleK = 0.5522847498;
constexpr double kMargin = 1;

struct Pt {
    double x, y, r;  // r: half the width
};

struct Bounds {
    double x0 = HUGE_VAL, y0 = HUGE_VAL, x1 = -HUGE_VAL, y1 = -HUGE_VAL;
    void add(double x, double y, double r) {
        x0 = std::min(x0, x - r);
        y0 = std::min(y0, y - r);
        x1 = std::max(x1, x + r);
        y1 = std::max(y1, y + r);
    }
    bool empty() const { return !(x0 <= x1 && y0 <= y1); }
};

void putNum(std::string& o, double v) {
    const long long q = std::llround(v * 1000);
    if (q == 0) {
        o += '0';
        return;
    }
    unsigned long long a = q < 0 ? 0ull - static_cast<unsigned long long>(q) : static_cast<unsigned long long>(q);
    if (q < 0) o += '-';
    o += std::to_string(a / 1000);
    unsigned frac = unsigned(a % 1000);
    if (frac) {
        char d[4] = {char('0' + frac / 100), char('0' + frac / 10 % 10), char('0' + frac % 10), 0};
        int len = 3;
        while (d[len - 1] == '0') --len;
        o += '.';
        o.append(d, size_t(len));
    }
}

void putXY(std::string& o, double x, double y) {
    putNum(o, x);
    o += ' ';
    putNum(o, y);
    o += ' ';
}

double clamp01(float v) { return std::isfinite(v) ? std::clamp(double(v), 0.0, 1.0) : 0.0; }

// Finite points of a stroke, consecutive duplicates merged (keeping the larger width).
std::vector<Pt> collect(const InkStroke& s, bool useWidths, double styleHalf, size_t& budget) {
    std::vector<Pt> pts;
    if (!s.points || s.count <= 0 || budget == 0) return pts;
    const size_t n = std::min(size_t(s.count), budget);
    budget -= n;
    pts.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const double x = s.points[2 * i], y = s.points[2 * i + 1];
        if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > kMaxCoord || std::fabs(y) > kMaxCoord) continue;
        double r = styleHalf;
        if (useWidths) {
            const double w = s.widths[i];
            if (std::isfinite(w) && w > 0) r = std::min(w, kMaxWidth) / 2;
        }
        if (!pts.empty() && std::hypot(x - pts.back().x, y - pts.back().y) < kMergeDist) {
            pts.back().r = std::max(pts.back().r, r);
            continue;
        }
        pts.push_back({x, y, r});
    }
    return pts;
}

// Bezier control points of the centripetal Catmull-Rom segment from p[i] to p[i + 1]; the ends are
// continued by reflection.
void controls(const std::vector<Pt>& p, size_t i, double b1[2], double b2[2]) {
    const Pt& p1 = p[i];
    const Pt& p2 = p[i + 1];
    const double p0x = i > 0 ? p[i - 1].x : 2 * p1.x - p2.x, p0y = i > 0 ? p[i - 1].y : 2 * p1.y - p2.y;
    const bool last = i + 2 >= p.size();
    const double p3x = last ? 2 * p2.x - p1.x : p[i + 2].x, p3y = last ? 2 * p2.y - p1.y : p[i + 2].y;
    const double d1 = std::sqrt(std::hypot(p1.x - p0x, p1.y - p0y));
    const double d2 = std::sqrt(std::hypot(p2.x - p1.x, p2.y - p1.y));
    const double d3 = std::sqrt(std::hypot(p3x - p2.x, p3y - p2.y));
    const double d1s = d1 * d1, d2s = d2 * d2, d3s = d3 * d3;
    if (d1 > 0) {
        const double c = 2 * d1s + 3 * d1 * d2 + d2s, den = 3 * d1 * (d1 + d2);
        b1[0] = (d1s * p2.x - d2s * p0x + c * p1.x) / den;
        b1[1] = (d1s * p2.y - d2s * p0y + c * p1.y) / den;
    } else {
        b1[0] = p1.x;
        b1[1] = p1.y;
    }
    if (d3 > 0) {
        const double c = 2 * d3s + 3 * d3 * d2 + d2s, den = 3 * d3 * (d3 + d2);
        b2[0] = (d3s * p1.x - d2s * p3x + c * p2.x) / den;
        b2[1] = (d3s * p1.y - d2s * p3y + c * p2.y) / den;
    } else {
        b2[0] = p2.x;
        b2[1] = p2.y;
    }
}

double bez(double a, double b, double c, double d, double t) {
    const double u = 1 - t;
    return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * d;
}

// Parameters in (0, 1) where one coordinate of a cubic is extreme.
int extrema(double a, double b, double c, double d, double t[2]) {
    const double qa = -a + 3 * b - 3 * c + d, qb = 2 * (a - 2 * b + c), qc = b - a;
    int n = 0;
    auto take = [&](double v) {
        if (v > 0 && v < 1) t[n++] = v;
    };
    if (std::fabs(qa) < 1e-12) {
        if (std::fabs(qb) > 1e-12) take(-qc / qb);
        return n;
    }
    const double disc = qb * qb - 4 * qa * qc;
    if (disc < 0) return 0;
    const double sq = std::sqrt(disc);
    take((-qb + sq) / (2 * qa));
    take((-qb - sq) / (2 * qa));
    return n;
}

void addCurveBounds(Bounds& bb, double x0, double y0, const double b1[2], const double b2[2], double x3, double y3,
                    double r) {
    bb.add(x3, y3, r);
    double t[2];
    int n = extrema(x0, b1[0], b2[0], x3, t);
    for (int k = 0; k < n; ++k) bb.add(bez(x0, b1[0], b2[0], x3, t[k]), bez(y0, b1[1], b2[1], y3, t[k]), r);
    n = extrema(y0, b1[1], b2[1], y3, t);
    for (int k = 0; k < n; ++k) bb.add(bez(x0, b1[0], b2[0], x3, t[k]), bez(y0, b1[1], b2[1], y3, t[k]), r);
}

// Counterclockwise circle.
void circle(std::string& o, double cx, double cy, double r) {
    const double k = r * kCircleK;
    putXY(o, cx + r, cy);
    o += "m ";
    putXY(o, cx + r, cy + k);
    putXY(o, cx + k, cy + r);
    putXY(o, cx, cy + r);
    o += "c ";
    putXY(o, cx - k, cy + r);
    putXY(o, cx - r, cy + k);
    putXY(o, cx - r, cy);
    o += "c ";
    putXY(o, cx - r, cy - k);
    putXY(o, cx - k, cy - r);
    putXY(o, cx, cy - r);
    o += "c ";
    putXY(o, cx + k, cy - r);
    putXY(o, cx + r, cy - k);
    putXY(o, cx + r, cy);
    o += "c h\n";
}

struct Hull {
    double rs[2], re[2], le[2], ls[2];  // corners: right start, right end, left end, left start
};

// Hull of the circles (a, ra) and (b, rb); false when one contains the other.
bool hull(const Pt& a, const Pt& b, Hull& h) {
    const double dx = b.x - a.x, dy = b.y - a.y, len = std::hypot(dx, dy);
    if (len <= std::fabs(a.r - b.r) + 1e-9) return false;
    const double ux = dx / len, uy = dy / len, nx = -uy, ny = ux;
    const double s = (a.r - b.r) / len, c = std::sqrt(std::max(0.0, 1 - s * s));
    const double rx = s * ux - c * nx, ry = s * uy - c * ny;  // right side normal
    const double lx = s * ux + c * nx, ly = s * uy + c * ny;  // left side normal
    h = {{a.x + a.r * rx, a.y + a.r * ry}, {b.x + b.r * rx, b.y + b.r * ry}, {b.x + b.r * lx, b.y + b.r * ly},
         {a.x + a.r * lx, a.y + a.r * ly}};
    return true;
}

// Counterclockwise polygon.
void polygon(std::string& o, const double* const* v, int n) {
    for (int i = 0; i < n; ++i) {
        putXY(o, v[i][0], v[i][1]);
        o += i ? "l " : "m ";
    }
    o += "h\n";
}

void emitHull(std::string& o, const Hull& h) {
    const double* v[4] = {h.rs, h.re, h.le, h.ls};
    polygon(o, v, 4);
}

void strokePath(std::string& o, Bounds& bb, const std::vector<Pt>& p, double half) {
    putXY(o, p[0].x, p[0].y);
    o += "m\n";
    bb.add(p[0].x, p[0].y, half);
    if (p.size() == 2) {
        putXY(o, p[1].x, p[1].y);
        o += "l\n";
        bb.add(p[1].x, p[1].y, half);
        return;
    }
    for (size_t i = 0; i + 1 < p.size(); ++i) {
        double b1[2], b2[2];
        controls(p, i, b1, b2);
        putXY(o, b1[0], b1[1]);
        putXY(o, b2[0], b2[1]);
        putXY(o, p[i + 1].x, p[i + 1].y);
        o += "c\n";
        addCurveBounds(bb, p[i].x, p[i].y, b1, b2, p[i + 1].x, p[i + 1].y, half);
    }
}

// Round ends, then quads offset along the normal of the smoothed curve: consecutive quads share their
// edges. Where the curve turns tighter than the width, round pieces instead.
void outline(std::string& o, Bounds& bb, const std::vector<Pt>& p) {
    circle(o, p.front().x, p.front().y, p.front().r);
    bb.add(p.front().x, p.front().y, p.front().r);
    if (p.size() < 2) return;
    circle(o, p.back().x, p.back().y, p.back().r);
    if (p.size() == 2) {
        bb.add(p.back().x, p.back().y, p.back().r);
        Hull h{};
        if (hull(p[0], p[1], h)) emitHull(o, h);
        return;
    }
    for (size_t i = 0; i + 1 < p.size(); ++i) {
        const Pt& a = p[i];
        const Pt& b = p[i + 1];
        double b1[2], b2[2];
        controls(p, i, b1, b2);
        const double len = std::hypot(b.x - a.x, b.y - a.y);
        const double dev = std::max(std::fabs((b1[0] - a.x) * (b.y - a.y) - (b1[1] - a.y) * (b.x - a.x)),
                                    std::fabs((b2[0] - a.x) * (b.y - a.y) - (b2[1] - a.y) * (b.x - a.x))) /
                           len;
        const int pieces = std::clamp(int(std::ceil(std::sqrt(0.75 * dev / kFlatness))), 1, kMaxPieces);
        Pt prev{};
        double pl[2] = {0, 0}, pr[2] = {0, 0};
        for (int k = 0; k <= pieces; ++k) {
            const double t = double(k) / pieces, u = 1 - t;
            const Pt cur = k == 0        ? a
                           : k == pieces ? b
                                         : Pt{bez(a.x, b1[0], b2[0], b.x, t), bez(a.y, b1[1], b2[1], b.y, t),
                                              a.r + (b.r - a.r) * t};
            double tx = u * u * (b1[0] - a.x) + 2 * u * t * (b2[0] - b1[0]) + t * t * (b.x - b2[0]);
            double ty = u * u * (b1[1] - a.y) + 2 * u * t * (b2[1] - b1[1]) + t * t * (b.y - b2[1]);
            double tl = std::hypot(tx, ty);
            if (!(tl > 1e-9)) {
                tx = b.x - a.x;
                ty = b.y - a.y;
                tl = std::hypot(tx, ty);
            }
            const double nx = -ty / tl * cur.r, ny = tx / tl * cur.r;
            const double cl[2] = {cur.x + nx, cur.y + ny}, cr[2] = {cur.x - nx, cur.y - ny};
            if (k > 0) {
                const double dx = cur.x - prev.x, dy = cur.y - prev.y;
                const bool forward =
                    (cl[0] - pl[0]) * dx + (cl[1] - pl[1]) * dy > 0 && (cr[0] - pr[0]) * dx + (cr[1] - pr[1]) * dy > 0;
                if (forward) {
                    const double* v[4] = {pr, cr, cl, pl};
                    polygon(o, v, 4);
                } else {
                    Hull h{};
                    if (hull(prev, cur, h)) emitHull(o, h);
                    circle(o, prev.x, prev.y, prev.r);
                    circle(o, cur.x, cur.y, cur.r);
                }
                bb.add(cur.x, cur.y, cur.r);
            }
            prev = cur;
            pl[0] = cl[0];
            pl[1] = cl[1];
            pr[0] = cr[0];
            pr[1] = cr[1];
        }
    }
}

}  // namespace

InkAppearance inkAppearance(const InkStroke* strokes, int strokeCount, const InkStyle& style) {
    InkAppearance out;
    const double width =
        std::isfinite(style.width) && style.width > 0 ? std::min(double(style.width), kMaxWidth) : 1.0;
    const double half = width / 2;
    std::string color;
    for (int k = 0; k < 3; ++k) {
        putNum(color, clamp01(style.color[k]));
        color += ' ';
    }
    std::string lines, fills;
    Bounds bb;
    size_t budget = kMaxPoints;
    const int n = strokes ? std::min(strokeCount, kMaxStrokes) : 0;
    for (int s = 0; s < n; ++s) {
        const bool variable = strokes[s].widths != nullptr;
        const std::vector<Pt> p = collect(strokes[s], variable, half, budget);
        if (p.empty()) continue;
        if (variable) outline(fills, bb, p);
        else if (p.size() == 1) {
            circle(fills, p[0].x, p[0].y, half);
            bb.add(p[0].x, p[0].y, half);
        } else strokePath(lines, bb, p, half);
    }
    if (!lines.empty()) {
        out.content += "1 J 1 j [] 0 d ";
        putNum(out.content, width);
        out.content += " w " + color + "RG\n" + lines + "S\n";
    }
    if (!fills.empty()) out.content += color + "rg\n" + fills + "f\n";
    if (bb.empty()) {
        out.bbox[0] = out.bbox[1] = 0;
        out.bbox[2] = out.bbox[3] = 1;
    } else {
        out.bbox[0] = std::floor(bb.x0 - kMargin);
        out.bbox[1] = std::floor(bb.y0 - kMargin);
        out.bbox[2] = std::ceil(bb.x1 + kMargin);
        out.bbox[3] = std::ceil(bb.y1 + kMargin);
    }
    return out;
}

}  // namespace leyenda
