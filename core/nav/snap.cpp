// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/snap.h"

#include <algorithm>
#include <cmath>

namespace leyenda::ink {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Pt {
    double x, y;
};

// Equidistant points along the stroke (at most 128), without the first and last 3% of its length: the hook where
// the pen lands and the tail where it lifts.
std::vector<Pt> resample(const float* p, int n) {
    std::vector<double> acc(size_t(n), 0.0);
    for (int i = 1; i < n; ++i)
        acc[size_t(i)] = acc[size_t(i) - 1] + std::hypot(double(p[2 * i]) - p[2 * i - 2], double(p[2 * i + 1]) - p[2 * i - 1]);
    const double len = acc.back();
    std::vector<Pt> out;
    if (!(len > 0)) return out;
    const double from = 0.03 * len, to = 0.97 * len;
    const int m = 128;
    size_t j = 1;
    for (int k = 0; k < m; ++k) {
        const double s = from + (to - from) * k / (m - 1);
        while (j + 1 < size_t(n) && acc[j] < s) ++j;
        const double seg = acc[j] - acc[j - 1];
        const double t = seg > 0 ? std::clamp((s - acc[j - 1]) / seg, 0.0, 1.0) : 0.0;
        out.push_back({p[2 * j - 2] + t * (double(p[2 * j]) - p[2 * j - 2]),
                       p[2 * j - 1] + t * (double(p[2 * j + 1]) - p[2 * j - 1])});
    }
    return out;
}

// Times a sequence turns back by more than h.
int turns(const std::vector<double>& s, double h) {
    if (s.empty()) return 0;
    int count = 0, dir = 0;
    double hi = s[0], lo = s[0];  // the extremes since the last turn
    for (double v : s) {
        hi = std::max(hi, v), lo = std::min(lo, v);
        if (dir >= 0 && v < hi - h) {
            if (dir > 0) ++count;
            dir = -1, lo = v;
        } else if (dir <= 0 && v > lo + h) {
            if (dir < 0) ++count;
            dir = 1, hi = v;
        }
    }
    return count;
}

struct Candidate {
    double cost;
    int line;
    SnapKind kind;
};

}  // namespace

SnapResult snapStroke(const float* pts, int n, const std::vector<SnapLine>& lines, const SnapOptions& o) {
    SnapResult r;
    if (!pts || n < 2 || lines.empty()) return r;
    for (int i = 0; i < 2 * n; ++i)
        if (!std::isfinite(pts[i])) return r;
    const std::vector<Pt> s = resample(pts, n);
    if (s.size() < 8) return r;

    // Principal axis.
    double cx = 0, cy = 0;
    for (const Pt& q : s) cx += q.x, cy += q.y;
    cx /= double(s.size()), cy /= double(s.size());
    double sxx = 0, syy = 0, sxy = 0;
    for (const Pt& q : s) {
        const double x = q.x - cx, y = q.y - cy;
        sxx += x * x, syy += y * y, sxy += x * y;
    }
    const double th = 0.5 * std::atan2(2 * sxy, sxx - syy);
    const double ax = std::cos(th), ay = std::sin(th);
    std::vector<double> us, vs;
    double umin = 1e300, umax = -1e300, arc = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const double x = s[i].x - cx, y = s[i].y - cy;
        us.push_back(x * ax + y * ay);
        vs.push_back(-x * ay + y * ax);
        umin = std::min(umin, us.back()), umax = std::max(umax, us.back());
        if (i) arc += std::hypot(s[i].x - s[i - 1].x, s[i].y - s[i - 1].y);
    }
    const double len = umax - umin;
    // The ends of the whole stroke along its axis (the trimmed ends only judge its shape).
    double fmin = umin, fmax = umax;
    for (int i = 0; i < n; ++i) {
        const double u = (pts[2 * i] - cx) * ax + (pts[2 * i + 1] - cy) * ay;
        fmin = std::min(fmin, u), fmax = std::max(fmax, u);
    }
    if (!(len > 0) || !(arc > 0)) return r;
    double rms = 0, maxDev = 0;
    for (double v : vs) rms += v * v, maxDev = std::max(maxDev, std::fabs(v));
    rms = std::sqrt(rms / double(vs.size()));
    // Straightness on the stroke smoothed over a few points: the tremor of a hand is not a curve.
    double sarc = 0;
    {
        const int h = 3, m = int(s.size());
        double px = 0, py = 0;
        for (int i = 0; i < m; ++i) {
            double x = 0, y = 0;
            const int a = std::max(0, i - h), b = std::min(m - 1, i + h);
            for (int k = a; k <= b; ++k) x += s[size_t(k)].x, y += s[size_t(k)].y;
            x /= double(b - a + 1), y /= double(b - a + 1);
            if (i) sarc += std::hypot(x - px, y - py);
            px = x, py = y;
        }
    }
    arc = std::max(sarc, 1e-9);
    const double chord = std::hypot(s.back().x - s.front().x, s.back().y - s.front().y);
    // A stroke drawn along a line: once across, without going back.
    if (turns(us, 0.03 * len) > 1) return r;
    const bool straight = chord / arc > 0.92 && rms / len < 0.04 && maxDev / len < 0.10;
    // A wavy line: its centre straight, many small waves across it.
    const bool wavy = !straight && turns(vs, std::max(0.01 * len, 0.25 * maxDev)) >= 4 && maxDev / len < 0.2 &&
                      chord / arc > 0.4;
    if (!straight && !wavy) return r;

    const double maxAngle = (o.maxAngle > 0 ? o.maxAngle : 10) * kPi / 180;
    std::vector<Candidate> cands;
    for (size_t li = 0; li < lines.size(); ++li) {
        const SnapLine& L = lines[li];
        if (L.u0.empty() || !(L.em > 0)) continue;
        // The stroke's direction against the line's, either way round.
        const double cosA = std::fabs(ax * L.dx + ay * L.dy);
        const double ang = std::acos(std::min(1.0, cosA));
        if (ang > maxAngle) continue;
        auto uOf = [&](double x, double y) { return (x - L.ox) * L.dx + (y - L.oy) * L.dy; };
        auto vOf = [&](double x, double y) { return (x - L.ox) * L.nx + (y - L.oy) * L.ny; };
        const double e0x = cx + ax * fmin, e0y = cy + ay * fmin, e1x = cx + ax * fmax, e1y = cy + ay * fmax;
        double su0 = uOf(e0x, e0y), su1 = uOf(e1x, e1y);
        if (su0 > su1) std::swap(su0, su1);
        const double lu0 = *std::min_element(L.u0.begin(), L.u0.end()), lu1 = *std::max_element(L.u1.begin(), L.u1.end());
        const double overlap = std::max(0.0, std::min(su1, lu1) - std::max(su0, lu0)) / std::max(su1 - su0, 1e-9);
        if (overlap < 0.5) continue;
        const double vn = vOf(cx, cy) / L.em;
        const bool covers = o.highlighter || (o.width > 0 && o.width >= 0.5 * L.em * (L.ascent - L.descent));
        // Waves too small for the letters are the hand's tremor: a plain line.
        const bool waves = wavy && maxDev >= 0.05 * L.em;
        SnapKind kind = SnapKind::None;
        double centre = 0;
        if (covers) {
            if (vn >= L.descent - 0.1 && vn <= L.ascent + 0.05) kind = SnapKind::Highlight, centre = 0.5 * (L.descent + L.ascent);
        } else if (vn >= -0.5 && vn <= 0.1) {
            kind = waves ? SnapKind::Squiggly : SnapKind::Underline, centre = -0.15;
        } else if (vn > 0.1 && vn <= 0.7 && !waves) {
            kind = SnapKind::StrikeOut, centre = 0.3;
        }
        if (kind == SnapKind::None) continue;
        const double cost = std::fabs(vn - centre) + 0.5 * ang / maxAngle + (1 - overlap);
        cands.push_back({cost, int(li), kind});
    }
    if (cands.empty()) return r;
    std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
        return a.cost != b.cost ? a.cost < b.cost : a.line < b.line;
    });
    const Candidate& best = cands[0];
    double margin = 1;
    if (cands.size() > 1) margin = (cands[1].cost - best.cost) / std::max(cands[1].cost, 1e-9);
    if (margin < 0.15) return r;  // two readings about as good: keep the ink

    // The pieces the stroke runs over, clipped to whole words.
    const SnapLine& L = lines[size_t(best.line)];
    auto uOf = [&](double x, double y) { return (x - L.ox) * L.dx + (y - L.oy) * L.dy; };
    double a = uOf(cx + ax * fmin, cy + ay * fmin), b = uOf(cx + ax * fmax, cy + ay * fmax);
    if (a > b) std::swap(a, b);
    const double tol = 0.25 * L.em;
    const int np = int(L.u0.size());
    std::vector<char> in(size_t(np), 0);
    for (int i = 0; i < np; ++i) {
        const double c = 0.5 * (L.u0[size_t(i)] + L.u1[size_t(i)]);
        in[size_t(i)] = c >= a - tol && c <= b + tol;
    }
    if (!o.byPiece) {
        // A word the stroke covers for at least 40% of its width is taken whole, otherwise left out.
        for (int i = 0; i < np;) {
            const int w = L.word[size_t(i)];
            int j = i + 1;
            while (j < np && w >= 0 && L.word[size_t(j)] == w) ++j;
            if (w >= 0) {
                // Right-to-left words run the other way along the line: their extent, whatever the order.
                const double w0 = *std::min_element(L.u0.begin() + i, L.u0.begin() + j);
                const double w1 = *std::max_element(L.u1.begin() + i, L.u1.begin() + j);
                const double cov = std::max(0.0, std::min(b, w1) - std::max(a, w0)) / std::max(w1 - w0, 1e-9);
                std::fill(in.begin() + i, in.begin() + j, char(cov >= 0.4));
            }
            i = j;
        }
    }
    int first = -1, last = -1;
    for (int i = 0; i < np; ++i)
        if (in[size_t(i)] && L.word[size_t(i)] >= 0) {
            if (first < 0) first = i;
            last = i;
        }
    if (first < 0) return r;
    r.kind = best.kind;
    r.line = best.line;
    r.first = first;
    r.count = last - first + 1;
    r.margin = margin;
    return r;
}

}  // namespace leyenda::ink
