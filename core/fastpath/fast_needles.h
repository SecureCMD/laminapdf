// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastCrossingPath: a nonzero fill of one path made of very many needles (triangles far thinner than a
// pixel), crossing each other all over.
//
// The path is first cut into closed loops: walking each subpath, a vertex met again closes the loop walked since
// its last visit. Winding numbers of the loops add up to the path's, and a stretch walked there and back (a loop
// of two straight edges) winds nowhere, so the cut is exact. Thin triangles turning one way are the needles; every
// other loop is the rest, drawn by the general path. A needle repeated exactly is kept once: turning the same way,
// it paints nothing new under the nonzero rule.
//
// Where everything winds one way the fill paints the union of the loops. Each needle lays its exact area along its
// median, a pixel at a time, in the path's order. In a pixel, a run of consecutive needles that do not overlap is
// one grating: its areas add (up to the whole pixel, as an evenly spaced grating covers its width over its
// spacing). Separate runs cross at angles, in lattices far finer than a pixel, where the uncovered shares
// multiply; the rest combines with the needles the same way. Where consecutive needles overlap (worked out once,
// from their medians and widths) a run may cover part of a pixel more than once: those pixels are worked out again
// in cells. The general path measures the union on two sample lines a row, which see needles nearly parallel to
// them poorly; this path is judged against the exact union rather than matched to the general one.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

struct Needle {
    float mx, my;  // middle of the base (the shortest side), in device pixels
    float dx, dy;  // from there to the apex
    float a2;      // twice the area, in square device pixels
    float y0, y1;  // device rows reached
    float idx, idy;  // 1 / dx, 1 / dy (0 for 0)
    float ovLo, ovHi;  // where along it (t) it overlaps a neighbour in the path's order (ovLo > ovHi: nowhere)
    uint32_t seq;    // place among the path's triangles
};

struct NeedleSet {
    std::vector<Needle> needles;     // by y0
    std::vector<uint8_t> restVerbs;  // the other loops, as a path in the input's space
    std::vector<float> restPts;
    uint32_t restLoops = 0, repeats = 0;
};

namespace needles {

inline constexpr uint32_t kMinNeedles = 1024;
inline constexpr float kMaxWidth = 0.25f;  // device pixels: a needle's height over its longest side
inline constexpr float kMaxBase = 0.5f;    // device pixels: its shortest side
inline constexpr uint32_t kMaxRestLoops = 4096;
inline constexpr float kSliver = 0.02f;
// Needles this close in the path's order still count as consecutive (one may miss the pixel, or be a repeat).
inline constexpr uint32_t kGap = 2;  // device pixels: the widest base a needle is laid with

struct V2 {
    float x, y;
};
inline uint64_t keyOf(V2 p) {
    uint32_t a, b;
    std::memcpy(&a, &p.x, 4);
    std::memcpy(&b, &p.y, 4);
    return uint64_t(a) << 32 | b;
}
inline bool same(V2 a, V2 b) { return a.x == b.x && a.y == b.y; }

struct Tri {
    uint64_t k[3];
    bool operator==(const Tri& o) const { return k[0] == o.k[0] && k[1] == o.k[1] && k[2] == o.k[2]; }
};
struct TriHash {
    size_t operator()(const Tri& t) const {
        uint64_t h = t.k[0] * 0x9E3779B97F4A7C15ull;
        h ^= (t.k[1] + 0x7F4A7C159E3779B9ull) * 0xC2B2AE3D27D4EB4Full;
        h ^= (t.k[2] + 0x165667B19E3779F9ull) * 0x9E3779B185EBCA87ull;
        return size_t(h ^ (h >> 29));
    }
};

// A vertex of the walk, with the control points of a curved edge leading to it.
struct Node {
    V2 p;
    bool curve;
    V2 c1, c2;
};

}  // namespace needles

// Cuts a path (verbs and points as a display list holds them, mapped to device pixels by M) into needles and the
// rest. False when it does not fit: too few needles, needles turning both ways, too much rest, or rest loops that
// could wind against the needles.
inline bool buildNeedles(const uint8_t* verbs, uint32_t nv, const float* pts, const Mat& M, NeedleSet& out) {
    using namespace needles;
    out = NeedleSet{};
    auto dev = [&M](V2 p) {
        return V2{float(M.a * p.x + M.c * p.y + M.e), float(M.b * p.x + M.d * p.y + M.f)};
    };
    std::vector<Node> stack;
    std::unordered_map<uint64_t, uint32_t> at;  // vertex -> its place on the stack
    std::unordered_set<Tri, TriHash> seen;
    seen.reserve(size_t(nv) / 3);
    struct RestLoop {
        float area;            // signed, of its control polygon, in square device pixels
        float x0, y0, x1, y1;  // device box of its points
    };
    std::vector<RestLoop> rest;
    int sign = 0;
    uint32_t tris = 0, kept = 0;
    struct {
        bool ok = false;
        uint32_t seq = 0;
        V2 M{}, D{};
        float w = 0;
        size_t first = 0;
    } prevTri;
    bool ok = true;

    // A curve with each control point on one of its ends is the straight edge between them.
    auto straight = [](V2 a, const Node& n) {
        return !n.curve || ((same(n.c1, a) || same(n.c1, n.p)) && (same(n.c2, a) || same(n.c2, n.p)));
    };
    auto addRest = [&](size_t from, size_t to) {  // the loop stack[from] .. stack[to] (== stack[from])
        if (rest.size() >= kMaxRestLoops) { ok = false; return; }
        RestLoop L{0, 1e30f, 1e30f, -1e30f, -1e30f};
        V2 prev = dev(stack[from].p);
        auto take = [&](V2 q) {
            L.x0 = std::min(L.x0, q.x); L.y0 = std::min(L.y0, q.y);
            L.x1 = std::max(L.x1, q.x); L.y1 = std::max(L.y1, q.y);
            L.area += prev.x * q.y - q.x * prev.y;
            prev = q;
        };
        take(prev);
        out.restVerbs.push_back(uint8_t(Verb::Move));
        out.restPts.insert(out.restPts.end(), {stack[from].p.x, stack[from].p.y});
        for (size_t i = from + 1; i <= to; ++i) {
            const Node& n = stack[i];
            if (straight(stack[i - 1].p, n)) {
                out.restVerbs.push_back(uint8_t(Verb::Line));
            } else {
                out.restVerbs.push_back(uint8_t(Verb::Cubic));
                out.restPts.insert(out.restPts.end(), {n.c1.x, n.c1.y, n.c2.x, n.c2.y});
                take(dev(n.c1));
                take(dev(n.c2));
            }
            out.restPts.insert(out.restPts.end(), {n.p.x, n.p.y});
            take(dev(n.p));
        }
        out.restVerbs.push_back(uint8_t(Verb::Close));
        L.area *= 0.5f;
        rest.push_back(L);
    };
    auto addLoop = [&](size_t from, size_t to) {  // stack[to] repeats stack[from]
        const size_t edges = to - from;
        bool lines = true;
        for (size_t i = from + 1; i <= to && lines; ++i) lines = straight(stack[i - 1].p, stack[i]);
        if (lines && edges <= 2) return;  // a point, or there and back: winds nowhere
        if (!lines || edges != 3) return addRest(from, to);
        const V2 u[3] = {stack[from].p, stack[from + 1].p, stack[from + 2].p};
        const V2 P[3] = {dev(u[0]), dev(u[1]), dev(u[2])};
        const double a2 = double(P[1].x - P[0].x) * double(P[2].y - P[0].y) -
                          double(P[2].x - P[0].x) * double(P[1].y - P[0].y);
        float len[3];
        for (int i = 0; i < 3; ++i) len[i] = std::hypot(P[(i + 1) % 3].x - P[i].x, P[(i + 1) % 3].y - P[i].y);
        const int sh = int(std::min_element(len, len + 3) - len);  // shortest side: P[sh] to P[sh + 1]
        const float lmax = *std::max_element(len, len + 3);
        if (!(a2 != 0) || !(lmax > 0) || !(std::fabs(a2) / lmax < kMaxWidth) || !(len[sh] < kMaxBase) ||
            !std::isfinite(a2))
            return addRest(from, to);
        const int s = a2 > 0 ? 1 : -1;
        if (sign && s != sign) { ok = false; return; }
        sign = s;
        ++tris;
        uint64_t k[3] = {keyOf(u[0]), keyOf(u[1]), keyOf(u[2])};
        std::sort(k, k + 3);
        if (!seen.insert(Tri{{k[0], k[1], k[2]}}).second) { out.repeats++; return; }
        const V2 A = P[sh], B = P[(sh + 1) % 3], C = P[(sh + 2) % 3];
        // Where it overlaps the needle before it in the path's order, on each of the two (both nearly straight
        // strips narrowing to their apex: the distance from one's median to the other's against their widths).
        const V2 bm{0.5f * (A.x + B.x), 0.5f * (A.y + B.y)}, bd{C.x - bm.x, C.y - bm.y};
        const float dl = std::hypot(bd.x, bd.y), wb = dl > 0 ? float(std::fabs(a2)) / dl : 0.f;
        float lo = 1, hi = 0;
        const size_t first = out.needles.size();
        if (prevTri.ok && tris - prevTri.seq <= kGap) {
            auto overlap = [](V2 m, V2 d, float w, V2 m2, V2 d2, float w2, float& olo, float& ohi) {
                const float l2 = std::hypot(d2.x, d2.y);
                if (!(l2 > 0)) return;
                const float nx = -d2.y / l2, ny = d2.x / l2;
                const float d0 = (m.x - m2.x) * nx + (m.y - m2.y) * ny, d1 = d.x * nx + d.y * ny;
                const float W = 0.5f * (w + w2);
                // |d0 + d1 t| < W (1 - t), t in [0, 1]
                float a = 0, b = 1;
                auto less = [&](float q, float c) {  // q t < c
                    if (q > 0) b = std::min(b, c / q);
                    else if (q < 0) a = std::max(a, c / q);
                    else if (!(c > 0)) a = 2;
                };
                less(d1 + W, W - d0);
                less(W - d1, W + d0);
                if (a < b) olo = std::min(olo, a), ohi = std::max(ohi, b);
            };
            overlap(bm, bd, wb, prevTri.M, prevTri.D, prevTri.w, lo, hi);
            float plo = 1, phi = 0;
            overlap(prevTri.M, prevTri.D, prevTri.w, bm, bd, wb, plo, phi);
            if (plo < phi)
                for (size_t i = prevTri.first; i < first; ++i) {
                    out.needles[i].ovLo = std::min(out.needles[i].ovLo, plo);
                    out.needles[i].ovHi = std::max(out.needles[i].ovHi, phi);
                }
        }
        prevTri = {true, tris, bm, bd, wb, first};
        // Its area lies along the median, so a needle is cut lengthwise into slivers of base at most kSliver: what
        // lies across a pixel's side (a needle along it) is then shared between the pixels as it should be.
        ++kept;
        const int parts = std::clamp(int(std::ceil(len[sh] / kSliver)), 1, 32);
        for (int i = 0; i < parts; ++i) {
            const float f0 = float(i) / parts, f1 = float(i + 1) / parts;
            const V2 a{A.x + (B.x - A.x) * f0, A.y + (B.y - A.y) * f0}, b{A.x + (B.x - A.x) * f1, A.y + (B.y - A.y) * f1};
            Needle n;
            n.mx = 0.5f * (a.x + b.x);
            n.my = 0.5f * (a.y + b.y);
            n.dx = C.x - n.mx;
            n.dy = C.y - n.my;
            n.a2 = float(std::fabs(a2)) / float(parts);
            n.y0 = std::min({a.y, b.y, C.y});
            n.y1 = std::max({a.y, b.y, C.y});
            n.seq = tris;
            n.ovLo = lo;
            n.ovHi = hi;
            n.idx = n.dx != 0 ? 1.f / n.dx : 0.f;
            n.idy = n.dy != 0 ? 1.f / n.dy : 0.f;
            out.needles.push_back(n);
        }
    };
    auto push = [&](const Node& n) {
        stack.push_back(n);
        const uint64_t key = keyOf(n.p);
        auto it = at.find(key);
        if (it == at.end() || it->second >= stack.size() - 1 || !same(stack[it->second].p, n.p)) {
            at[key] = uint32_t(stack.size() - 1);
            return;
        }
        const size_t from = it->second, to = stack.size() - 1;
        addLoop(from, to);
        for (size_t i = from + 1; i < to; ++i) {
            auto e = at.find(keyOf(stack[i].p));
            if (e != at.end() && e->second == i) at.erase(e);
        }
        stack.resize(from + 1);
    };
    auto endSub = [&] {
        if (stack.size() > 1) push(Node{stack[0].p, false, {}, {}});  // the closing edge, back to the start
        stack.clear();
        at.clear();
    };
    const float* p = pts;
    for (uint32_t i = 0; i < nv && ok; ++i) {
        switch (Verb(verbs[i])) {
            case Verb::Move:
                endSub();
                push(Node{{p[0], p[1]}, false, {}, {}});
                p += 2;
                break;
            case Verb::Line:
                if (stack.empty()) { ok = false; break; }
                push(Node{{p[0], p[1]}, false, {}, {}});
                p += 2;
                break;
            case Verb::Cubic:
                if (stack.empty()) { ok = false; break; }
                push(Node{{p[4], p[5]}, true, {p[0], p[1]}, {p[2], p[3]}});
                p += 6;
                break;
            case Verb::Close:
                endSub();
                break;
        }
    }
    if (ok) endSub();
    out.restLoops = uint32_t(rest.size());
    if (!ok || kept < kMinNeedles || kept < 3 * size_t(rest.size())) return false;
    // A rest loop winding against the needles must lie within one winding with them (a hole in a figure): the
    // box of a larger one of their turn holds it.
    for (const RestLoop& L : rest) {
        if (L.area == 0 || (L.area > 0) == (sign > 0)) continue;
        bool held = false;
        for (const RestLoop& O : rest)
            if ((O.area > 0) == (sign > 0) && std::fabs(O.area) >= std::fabs(L.area) && O.x0 <= L.x0 &&
                O.y0 <= L.y0 && O.x1 >= L.x1 && O.y1 >= L.y1) {
                held = true;
                break;
            }
        if (!held) return false;
    }
    std::sort(out.needles.begin(), out.needles.end(), [](const Needle& a, const Needle& b) { return a.y0 < b.y0; });
    return true;
}

// Scratch for needleRows, one per thread.
struct NeedleRowScratch {
    std::vector<uint32_t> cand, candOv, last;
    std::vector<Needle> local;
    std::vector<float> run;
    std::vector<uint8_t> folded;  // a needle overlapping a neighbour reaches here
    std::vector<int> flag;
    struct Piece {
        uint32_t k;
        uint32_t next;  // the pixel's next piece (~0u: none)
        float t0, t1;
    };
    std::vector<uint32_t> head, tail;  // per pixel: its first and last piece
    std::vector<Piece> pieces;  // the row's, in the needles' order
    std::vector<float> open;
};

namespace needles {
// Cells across and down a pixel where overlapping needles are capped (foldedPixels).
inline constexpr int kSub = 8;
}  // namespace needles

// Walks the median of needle n through row y: piece(col, t0, t1) for each pixel it crosses.
template <class Piece>
inline void walkRow(const Needle& n, int y, Piece&& piece) {
    const float fy = float(y), fy1 = float(y + 1);
    float ta, tb;
    if (n.dy != 0) {
        ta = (fy - n.my) * n.idy;
        tb = (fy1 - n.my) * n.idy;
        if (ta > tb) std::swap(ta, tb);
        ta = std::max(ta, 0.f);
        tb = std::min(tb, 1.f);
        if (!(ta < tb)) return;
    } else {
        if (n.my < fy || n.my >= fy1) return;
        ta = 0, tb = 1;
    }
    const float xa = n.mx + ta * n.dx, xb = n.mx + tb * n.dx;
    if (n.dx > 0) {
        int col = int(std::floor(xa));
        const int lst = int(std::floor(xb));
        const float inv = n.idx;
        float t0 = ta;
        for (; col < lst; ++col) {
            const float t1 = std::min(tb, (float(col + 1) - n.mx) * inv);
            piece(col, t0, t1);
            t0 = t1;
        }
        piece(lst, t0, tb);
    } else if (n.dx < 0) {
        int col = int(std::ceil(xa)) - 1;
        const int lst = int(std::ceil(xb)) - 1;
        const float inv = n.idx;
        float t0 = ta;
        for (; col > lst; --col) {
            const float t1 = std::min(tb, (float(col) - n.mx) * inv);
            piece(col, t0, t1);
            t0 = t1;
        }
        piece(lst, t0, tb);
    } else {
        piece(int(std::floor(xa)), ta, tb);
    }
}

// The marked pixels of row y again, where a run of needles overlapping each other may cover part of the pixel
// more than once (it may also end inside it). Its area is spread over kSub x kSub cells of the pixel (each piece
// between the four cells nearest it, so that a grating finer than a cell stays even) and capped cell by cell.
inline void foldedPixels(const std::vector<Needle>& N, NeedleRowScratch& sc, int y) {
    using namespace needles;
    constexpr int K = kSub * kSub;
    const float fy = float(y);
    for (int col : sc.flag) {
        const float x0 = float(col);
        float open = 1;
        float grid[K] = {};
        uint32_t lastSq = 0;
        auto close = [&] {
            float u = 0;
            for (float& g : grid) {
                u += std::min(1.f, g * K);
                g = 0;
            }
            open *= 1.f - u * (1.f / K);
        };
        for (uint32_t pi = sc.head[size_t(col)]; pi != ~0u; pi = sc.pieces[pi].next) {
            const NeedleRowScratch::Piece& pc = sc.pieces[pi];
            const Needle& n = N[pc.k];
            const uint32_t sq = n.seq + 1;
            if (lastSq && !(lastSq + kGap >= sq)) close();  // a new run
            lastSq = sq;
            const float dt = (pc.t1 - pc.t0) * (1.f / kSub);
            for (int j = 0; j < kSub; ++j) {
                const float tm = pc.t0 + dt * (float(j) + 0.5f);
                const float v = n.a2 * dt * (1.f - tm);
                const float gx = std::clamp((n.mx + tm * n.dx - x0) * kSub - 0.5f, 0.f, float(kSub - 1));
                const float gy = std::clamp((n.my + tm * n.dy - fy) * kSub - 0.5f, 0.f, float(kSub - 1));
                const int ix = std::min(int(gx), kSub - 2), iy = std::min(int(gy), kSub - 2);
                const float fx = gx - float(ix), fyy = gy - float(iy);
                float* g = grid + iy * kSub + ix;
                g[0] += v * (1 - fx) * (1 - fyy);
                g[1] += v * fx * (1 - fyy);
                g[kSub] += v * (1 - fx) * fyy;
                g[kSub + 1] += v * fx * fyy;
            }
        }
        if (lastSq) close();
        sc.open[size_t(col)] = open;
    }
}

// The needles' uncovered share of each pixel of rows y0 .. y1 - 1, W pixels wide: row(y, open, x0, x1) for each
// row any needle reaches, open[x] for x in [x0, x1] (1 elsewhere). Needles are taken in the path's order: in a
// pixel, a run of consecutive ones is one grating, whose areas add; separate runs multiply their open shares.
template <class Row>
void needleRows(const NeedleSet& s, int y0, int y1, int W, NeedleRowScratch& sc, Row&& row) {
    using needles::kGap;
    const std::vector<Needle>& N = s.needles;
    const size_t end = size_t(std::lower_bound(N.begin(), N.end(), float(y1), [](const Needle& n, float y) {
                                  return n.y0 < y;
                              }) - N.begin());
    sc.cand.clear();
    for (size_t k = 0; k < end; ++k)
        if (N[k].y1 > float(y0)) sc.cand.push_back(uint32_t(k));
    std::sort(sc.cand.begin(), sc.cand.end(), [&N](uint32_t a, uint32_t b) { return N[a].seq < N[b].seq; });
    // The band's needles, copied in the path's order so that each row reads them in turn.
    std::vector<Needle>& B = sc.local;
    B.clear();
    sc.candOv.clear();  // those that overlap a neighbour somewhere
    for (uint32_t k : sc.cand) {
        if (N[k].ovLo < N[k].ovHi) sc.candOv.push_back(uint32_t(B.size()));
        B.push_back(N[k]);
    }
    sc.open.assign(size_t(W), 1.f);
    sc.folded.assign(size_t(W), 0);
    sc.head.assign(size_t(W), ~0u);
    sc.tail.assign(size_t(W), ~0u);
    sc.run.assign(size_t(W), 0.f);
    sc.last.assign(size_t(W), 0u);
    float* open = sc.open.data();
    float* run = sc.run.data();
    uint32_t* last = sc.last.data();
    for (int y = y0; y < y1; ++y) {
        const float fy = float(y), fy1 = float(y + 1);
        int L = W, H = -1;
        sc.pieces.clear();
        // The pixels to work out again are those an overlapping stretch reaches: marked first, so that pieces are
        // kept for them alone.
        for (uint32_t k : sc.candOv) {
            const Needle& n = B[k];
            if (n.y1 <= fy || n.y0 >= fy1) continue;
            walkRow(n, y, [&](int col, float t0, float t1) {
                if (col >= 0 && col < W && t1 > n.ovLo && t0 < n.ovHi) sc.folded[size_t(col)] = 1;
            });
        }
        for (uint32_t k = 0; k < uint32_t(B.size()); ++k) {
            const Needle& n = B[k];
            if (n.y1 <= fy || n.y0 >= fy1) continue;
            const uint32_t sq = n.seq + 1;  // 0: no needle yet
            auto put = [&](int col, float t0, float t1) {
                if (col < 0 || col >= W) return;
                const float v = n.a2 * (t1 - t0) * (1.f - 0.5f * (t0 + t1));
                if (last[col] && last[col] + kGap >= sq) {
                    run[col] += v;
                } else {
                    open[col] *= 1.f - std::min(1.f, run[col]);
                    run[col] = v;
                }
                last[col] = sq;
                L = std::min(L, col);
                H = std::max(H, col);
                if (!sc.folded[size_t(col)]) return;
                const uint32_t pi = uint32_t(sc.pieces.size());
                sc.pieces.push_back({k, ~0u, t0, t1});
                if (sc.head[size_t(col)] == ~0u) sc.head[size_t(col)] = pi;
                else sc.pieces[sc.tail[size_t(col)]].next = pi;
                sc.tail[size_t(col)] = pi;
            };
            walkRow(n, y, put);
        }
        if (H < L) continue;
        sc.flag.clear();
        for (int x = L; x <= H; ++x) {
            if (sc.folded[x]) sc.flag.push_back(x);
            open[x] *= 1.f - std::min(1.f, run[x]);
            run[x] = 0;
            last[x] = 0;
            sc.folded[x] = 0;
        }
        if (!sc.flag.empty()) foldedPixels(B, sc, y);
        std::fill(sc.head.begin() + L, sc.head.begin() + H + 1, ~0u);
        row(y, open, L, H);
        std::fill(sc.open.begin() + L, sc.open.begin() + H + 1, 1.f);
    }
}

}  // namespace leyenda
