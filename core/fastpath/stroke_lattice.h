// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastStrokeLattice, detection: a stroked path whose subpaths are each the closed outline of one cell
// of a regular lattice of rectangles (a grid drawn cell by cell). Its stroke is then the union of two families of
// parallel strips along the lattice lines, which the band rasterizer covers exactly instead of segment by segment.
#pragma once
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

struct StrokeLattice {
    // In the path's own coordinates: the corner of cell (0, 0) and the two sides of a cell, at a right angle.
    double ox = 0, oy = 0, ax = 0, ay = 0, bx = 0, by = 0;
    // A run of cell sides along one lattice line: the line (an index along the other side), and the sides
    // [from, to) along it, in cell units.
    struct Run {
        int32_t line, from, to;
    };
    std::vector<Run> alongA;  // lines at b-offset 'line', covering a-offsets [from, to); sorted by line, from
    std::vector<Run> alongB;  // lines at a-offset 'line', covering b-offsets [from, to); sorted by line, from
    // The outer corners of the cells' union, where a run of each family ends: the lattice point and the quadrant
    // outside (du, dv = -1 or +1 along a and b). Joins other than mitres differ from the strips there only.
    struct Corner {
        int32_t i, j;
        int8_t du, dv;
    };
    std::vector<Corner> corners;
    size_t cells = 0;
    double tol = 0;  // how far, in cell units, a point of the path may lie from the lattice drawn instead
};

namespace stroke_lattice {

constexpr int kMaxPoints = 12;  // points of a cell's outline, at most (corners and points along its sides)

// Walks the subpaths of a path: sub(points, n) for each, with the closing point and repeated points dropped.
// False when a subpath has a curve, is left open (its ends would be capped, not joined), has fewer than four or
// more than kMaxPoints points, or when sub returns false.
template <class F>
bool eachSubpath(const uint8_t* verbs, uint32_t nv, const float* pts, F&& sub) {
    double p[2 * (kMaxPoints + 1)];
    int n = 0;
    bool open = false;
    size_t k = 0;
    for (uint32_t i = 0; i < nv; ++i) {
        const Verb vb = Verb(verbs[i]);
        if (vb == Verb::Move) {
            if (open) return false;
            p[0] = pts[2 * k], p[1] = pts[2 * k + 1];
            ++k, n = 1, open = true;
        } else if (vb == Verb::Line) {
            if (!open) return false;
            const double x = pts[2 * k], y = pts[2 * k + 1];
            ++k;
            if (x == p[2 * n - 2] && y == p[2 * n - 1]) continue;  // no length: no direction, no join
            if (n > kMaxPoints) return false;
            p[2 * n] = x, p[2 * n + 1] = y, ++n;
        } else if (vb == Verb::Close) {
            if (!open) return false;
            if (n > 1 && p[2 * n - 2] == p[0] && p[2 * n - 1] == p[1]) --n;
            if (n < 4 || !sub(p, n)) return false;
            open = false;
        } else {
            return false;
        }
    }
    return !open;
}

// Finds the lattice of the path, if it is one. 'quantum' is the step of the path's coordinates (0: floats): each
// point may lie that far from the lattice, plus a thousandth of a cell.
inline bool detect(const uint8_t* verbs, uint32_t nv, const float* pts, double quantum, size_t minCells,
                   StrokeLattice& out) {
    out = StrokeLattice{};
    // The frame: corner of cell (0, 0) and sides; first from the first subpath, then fitted to every subpath's
    // centre by least squares (x = ox + (i + 1/2) ax + (j + 1/2) bx, and so for y), as the cells come.
    double ox = 0, oy = 0, ax = 0, ay = 0, bx = 0, by = 0;
    bool have = false;
    double S[3][3] = {}, X[3] = {}, Y[3] = {};
    size_t count = 0, nextFit = 4;
    int32_t imin = INT32_MAX, imax = INT32_MIN, jmin = INT32_MAX, jmax = INT32_MIN;
    double big = 0;  // the largest coordinate
    auto refit = [&] {
        // With cells on more than one line in each direction, all three unknowns per coordinate. With cells along
        // one line, the corner and the side along that line (the other side as it was): its index w = i or j, the
        // other index fixed, so x = (ox + (other + 1/2) side) + (w + 1/2) along.
        const bool di = imax > imin, dj = jmax > jmin;
        if (!(di && dj)) {
            if (!di && !dj) {
                ox = (X[0] - (S[0][1] * ax + S[0][2] * bx)) / S[0][0];
                oy = (Y[0] - (S[0][1] * ay + S[0][2] * by)) / S[0][0];
                return;
            }
            const int w = di ? 1 : 2;  // the index that varies
            const double n0 = S[0][0], s1 = S[0][w], s2 = S[w][w], D = n0 * s2 - s1 * s1;
            if (!(std::fabs(D) > 0)) return;
            const double cx = (n0 * X[w] - s1 * X[0]) / D, cy = (n0 * Y[w] - s1 * Y[0]) / D;  // the side, fitted
            const double kx = (X[0] - s1 * cx) / n0, ky = (Y[0] - s1 * cy) / n0;              // the line's start
            const double other = (di ? S[0][2] : S[0][1]) / n0;  // the fixed index plus 1/2
            if (di) ax = cx, ay = cy, ox = kx - other * bx, oy = ky - other * by;
            else bx = cx, by = cy, ox = kx - other * ax, oy = ky - other * ay;
            return;
        }
        auto det3 = [](const double m[3][3]) {
            const double c0 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c1 = m[1][0] * m[2][2] - m[1][2] * m[2][0];
            return m[0][0] * c0 - m[0][1] * c1 + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        };
        const double D = det3(S);
        if (!(std::fabs(D) > 0)) return;
        double sol[2][3];  // Cramer's rule, for x and for y
        for (int c = 0; c < 2; ++c)
            for (int col = 0; col < 3; ++col) {
                double m[3][3];
                for (int r = 0; r < 3; ++r)
                    for (int q = 0; q < 3; ++q) m[r][q] = q == col ? (c ? Y[r] : X[r]) : S[r][q];
                sol[c][col] = det3(m) / D;
            }
        ox = sol[0][0], ax = sol[0][1], bx = sol[0][2];
        oy = sol[1][0], ay = sol[1][1], by = sol[1][2];
    };
    const bool shaped = eachSubpath(verbs, nv, pts, [&](const double* p, int n) {
        for (int q = 0; q < 2 * n; ++q) big = std::max(big, std::fabs(p[q]));
        if (!have) {  // the first frame: the first segment's direction, the extent along and across it
            const double dx = p[2] - p[0], dy = p[3] - p[1], L = std::hypot(dx, dy);
            if (!(L > 0)) return false;
            const double ux = dx / L, uy = dy / L;
            double u0 = 1e300, u1 = -1e300, v0 = 1e300, v1 = -1e300;
            for (int q = 0; q < n; ++q) {
                const double u = p[2 * q] * ux + p[2 * q + 1] * uy, v = -p[2 * q] * uy + p[2 * q + 1] * ux;
                u0 = std::min(u0, u), u1 = std::max(u1, u), v0 = std::min(v0, v), v1 = std::max(v1, v);
            }
            if (!(u1 - u0 > 0 && v1 - v0 > 0)) return false;
            ox = u0 * ux - v0 * uy, oy = u0 * uy + v0 * ux;
            ax = ux * (u1 - u0), ay = uy * (u1 - u0), bx = -uy * (v1 - v0), by = ux * (v1 - v0);
            have = true;
        }
        // The subpath's centre (middle of its extremes along each side) in the current frame, and its cell: a
        // centre near a cell boundary means the frame is not good enough to tell.
        // Cell coordinates through the inverse of [a b] (the fitted sides need not be quite at a right angle).
        const double det = ax * by - ay * bx;
        if (!(std::fabs(det) > 0)) return false;
        double u0 = 1e300, u1 = -1e300, v0 = 1e300, v1 = -1e300;
        for (int q = 0; q < n; ++q) {
            const double x = p[2 * q] - ox, y = p[2 * q + 1] - oy;
            const double u = (x * by - y * bx) / det, v = (y * ax - x * ay) / det;
            u0 = std::min(u0, u), u1 = std::max(u1, u), v0 = std::min(v0, v), v1 = std::max(v1, v);
        }
        const double mu = 0.5 * (u0 + u1), mv = 0.5 * (v0 + v1);
        const double ri = std::floor(mu), rj = std::floor(mv);
        if (!(std::fabs(mu - ri - 0.5) < 0.25 && std::fabs(mv - rj - 0.5) < 0.25 && std::fabs(ri) < 1e9 &&
              std::fabs(rj) < 1e9))
            return false;
        const int32_t i = int32_t(ri), j = int32_t(rj);
        const double cx = ox + mu * ax + mv * bx, cy = oy + mu * ay + mv * by;
        const double w[3] = {1, i + 0.5, j + 0.5};
        for (int r = 0; r < 3; ++r) {
            for (int q = 0; q < 3; ++q) S[r][q] += w[r] * w[q];
            X[r] += w[r] * cx, Y[r] += w[r] * cy;
        }
        imin = std::min(imin, i), imax = std::max(imax, i), jmin = std::min(jmin, j), jmax = std::max(jmax, j);
        if (++count == nextFit) refit(), nextFit *= 2;
        return true;
    });
    if (!shaped || count < minCells) return false;
    refit();
    // Sides at a right angle, of the lengths fitted: b turned to be perpendicular to a.
    const double la = std::hypot(ax, ay), lb = std::hypot(bx, by);
    if (!(la > 0 && lb > 0)) return false;
    {
        const double sg = ax * by - ay * bx >= 0 ? 1.0 : -1.0;
        bx = -sg * ay / la * lb, by = sg * ax / la * lb;
    }
    const double tol = 1e-3 + (quantum + big * 0x1p-23) / std::min(la, lb);
    if (!(tol < 0.1)) return false;  // cells told apart with room to spare

    // Every point on its cell's outline, every segment along a side, the outline once round; the cells.
    struct Cell {
        int32_t i, j;
    };
    std::vector<Cell> cells;
    cells.reserve(count);
    const double la2 = la * la, lb2 = lb * lb;
    const bool fits = eachSubpath(verbs, nv, pts, [&](const double* p, int n) {
        double u[kMaxPoints + 1], v[kMaxPoints + 1], u0 = 1e300, v0 = 1e300;
        for (int q = 0; q < n; ++q) {
            const double x = p[2 * q] - ox, y = p[2 * q + 1] - oy;
            u[q] = (x * ax + y * ay) / la2, v[q] = (x * bx + y * by) / lb2;
            u0 = std::min(u0, u[q]), v0 = std::min(v0, v[q]);
        }
        const double ri = std::floor(u0 + 0.5), rj = std::floor(v0 + 0.5);
        if (!(std::fabs(ri) < 1e9 && std::fabs(rj) < 1e9)) return false;
        auto near = [&](double a, double b) { return std::fabs(a - b) <= tol; };
        auto side = [&](int q) {  // bits 0, 1: on u = i, i + 1; bits 2, 3: on v = j, j + 1 (within the cell)
            if (!(u[q] >= ri - tol && u[q] <= ri + 1 + tol && v[q] >= rj - tol && v[q] <= rj + 1 + tol)) return 0;
            return (near(u[q], ri) ? 1 : 0) | (near(u[q], ri + 1) ? 2 : 0) | (near(v[q], rj) ? 4 : 0) |
                   (near(v[q], rj + 1) ? 8 : 0);
        };
        double len = 0, area = 0;
        for (int q = 0; q < n; ++q) {
            const int r = (q + 1) % n;
            if (!(side(q) & side(r))) return false;  // not along one side
            len += std::fabs(u[r] - u[q]) + std::fabs(v[r] - v[q]);
            area += u[q] * v[r] - u[r] * v[q];
        }
        // Once round: as long as the outline, enclosing the cell (not back and forth along it).
        if (!(std::fabs(len - 4) <= 8 * tol && std::fabs(std::fabs(area) * 0.5 - 1) <= 8 * tol)) return false;
        cells.push_back({int32_t(ri), int32_t(rj)});
        return true;
    });
    if (!fits) return false;
    out.ox = ox, out.oy = oy, out.ax = ax, out.ay = ay, out.bx = bx, out.by = by, out.tol = tol;

    std::sort(cells.begin(), cells.end(), [](Cell a, Cell b) { return a.j != b.j ? a.j < b.j : a.i < b.i; });
    cells.erase(std::unique(cells.begin(), cells.end(), [](Cell a, Cell b) { return a.i == b.i && a.j == b.j; }),
                cells.end());
    out.cells = cells.size();
    // The sides of every cell, each once: along a, on lines j and j + 1; along b, on lines i and i + 1.
    struct Side {
        int32_t line, at;
    };
    std::vector<Side> sa, sb;
    sa.reserve(2 * cells.size()), sb.reserve(2 * cells.size());
    for (const Cell& c : cells) {
        sa.push_back({c.j, c.i}), sa.push_back({c.j + 1, c.i});
        sb.push_back({c.i, c.j}), sb.push_back({c.i + 1, c.j});
    }
    auto runs = [](std::vector<Side>& s, std::vector<StrokeLattice::Run>& r) {
        std::sort(s.begin(), s.end(), [](Side a, Side b) { return a.line != b.line ? a.line < b.line : a.at < b.at; });
        for (size_t q = 0; q < s.size();) {
            const int32_t line = s[q].line, from = s[q].at;
            int32_t to = from + 1;
            for (++q; q < s.size() && s[q].line == line && s[q].at <= to; ++q) to = std::max(to, s[q].at + 1);
            r.push_back({line, from, to});
        }
    };
    runs(sa, out.alongA);
    runs(sb, out.alongB);
    // Corners: the ends of A runs that are also ends of B runs. An end looks away from its run.
    struct End {
        int32_t i, j;
        int8_t d;
    };
    std::vector<End> ea, eb;
    ea.reserve(2 * out.alongA.size()), eb.reserve(2 * out.alongB.size());
    for (const StrokeLattice::Run& r : out.alongA) ea.push_back({r.from, r.line, -1}), ea.push_back({r.to, r.line, 1});
    for (const StrokeLattice::Run& r : out.alongB) eb.push_back({r.line, r.from, -1}), eb.push_back({r.line, r.to, 1});
    auto byPoint = [](const End& a, const End& b) { return a.j != b.j ? a.j < b.j : a.i < b.i; };
    std::sort(ea.begin(), ea.end(), byPoint);
    std::sort(eb.begin(), eb.end(), byPoint);
    for (size_t x = 0, y = 0; x < ea.size() && y < eb.size();) {
        if (byPoint(ea[x], eb[y])) ++x;
        else if (byPoint(eb[y], ea[x])) ++y;
        else out.corners.push_back({ea[x].i, ea[x].j, ea[x].d, eb[y].d}), ++x, ++y;
    }
    return true;
}

}  // namespace stroke_lattice
}  // namespace leyenda
