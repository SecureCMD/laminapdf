// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastPointQuadrature: the blocks of a point-sampled group (Band::pointGroup) evaluated a row of points at
// a time. The same points, the same textures, the same composites in the same order as the general path, so the
// same bytes. Each level's points are kept as one array per channel, texels are fetched for a whole row before any
// of them is composited, rectangle clips are resolved once per row, and the composites run four points at once.
//
// Host gives the page's state and the general path's pieces: its textures (made by the general path, on first use
// and in the same order), its masks, its composite of each blend mode (used as it is for single points) and its
// matrix helpers. When a texture does not fit the budget, group() returns false before any pixel is written, as
// the general path does.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

#if (defined(__GNUC__) || defined(__clang__)) && !(defined(__arm__) && !defined(__aarch64__))
#define LEYENDA_PQ_VECTOR 1
// Four points at once, in the compiler's own vectors: each operation is the scalar one lane by lane (IEEE, the same
// contraction of a * b + c written in one expression), so a lane gets what Band::compositeT gives that point. Only
// the base instruction set of the target is used (SSE2, the 64-bit ARM NEON), so every CPU takes this one build.
// Not on 32-bit ARM, whose NEON unit flushes tiny values to zero where the scalar unit keeps them: point by point.
namespace pq {
typedef float f4 __attribute__((vector_size(16)));
typedef int32_t i4 __attribute__((vector_size(16)));
typedef uint32_t u4 __attribute__((vector_size(16)));
inline f4 splat(float v) { return f4{v, v, v, v}; }
inline f4 sel(i4 m, f4 x, f4 y) { return (f4)(((i4)x & m) | ((i4)y & ~m)); }
inline f4 load(const float* p) { f4 v; std::memcpy(&v, p, sizeof v); return v; }
inline u4 loadu(const uint32_t* p) { u4 v; std::memcpy(&v, p, sizeof v); return v; }
inline void store(float* p, f4 v) { std::memcpy(p, &v, sizeof v); }
inline f4 min1(f4 x) { return sel(x < splat(1), x, splat(1)); }  // std::min(1.f, x)
inline f4 absv(f4 x) { return (f4)((i4)x & i4{0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff}); }
inline f4 lum(f4 c0, f4 c1, f4 c2) { return splat(0.3f) * c0 + splat(0.59f) * c1 + splat(0.11f) * c2; }
inline void setLum(f4& c0, f4& c1, f4& c2, f4 l) {
    const f4 d = l - lum(c0, c1, c2);
    c0 = c0 + d;
    c1 = c1 + d;
    c2 = c2 + d;
    const f4 L = lum(c0, c1, c2);
    f4 n = c0, x = c0;
    n = sel(c1 < n, c1, n);
    n = sel(c2 < n, c2, n);
    x = sel(x < c1, c1, x);
    x = sel(x < c2, c2, x);
    const i4 lo = (n < splat(0)) & (L - n > splat(1e-6f)), hi = (x > splat(1)) & (x - L > splat(1e-6f));
    f4* c[3] = {&c0, &c1, &c2};
    for (f4* ci : c) {
        *ci = sel(lo, L + (*ci - L) * L / (L - n), *ci);
        *ci = sel(hi, L + (*ci - L) * (splat(1) - L) / (x - L), *ci);
    }
}
// Modes done four points at once (the others, point by point with Band::compositeT itself).
constexpr bool vectorMode(int m) { return m != 9 && m != 12 && m != 13; }
template <int kMode>
inline f4 blendSep(f4 cb, f4 cs) {
    const f4 one = splat(1), zero = splat(0);
    if constexpr (kMode == 1) return cb * cs;
    else if constexpr (kMode == 2) return cb + cs - cb * cs;
    else if constexpr (kMode == 3) return sel(cb <= splat(0.5f), splat(2) * cb * cs, one - splat(2) * (one - cb) * (one - cs));
    else if constexpr (kMode == 4) return sel(cs < cb, cs, cb);
    else if constexpr (kMode == 5) return sel(cb < cs, cs, cb);
    else if constexpr (kMode == 6) return sel(cb <= zero, zero, sel(cs >= one, one, min1(cb / (one - cs))));
    else if constexpr (kMode == 7) return sel(cb >= one, one, sel(cs <= zero, zero, one - min1((one - cb) / cs)));
    else if constexpr (kMode == 8) return sel(cs <= splat(0.5f), splat(2) * cb * cs, one - splat(2) * (one - cb) * (one - cs));
    else if constexpr (kMode == 10) return absv(cb - cs);
    else if constexpr (kMode == 11) return cb + cs - splat(2) * cb * cs;
    else return cs;
}
// Band::compositeT<kMode> on four points: straight colour c at alpha a onto premultiplied d.
template <int kMode>
inline void comp(f4& d0, f4& d1, f4& d2, f4& d3, f4 c0, f4 c1, f4 c2, f4 a) {
    const f4 one = splat(1);
    const i4 skip = a <= splat(0);
    a = sel(one < a, one, a);
    const f4 da = d3;
    f4 r0 = c0, r1 = c1, r2 = c2;
    if constexpr (kMode != 0) {
        const f4 ida = sel(da > splat(0), one / da, splat(0));
        const f4 cb0 = min1(d0 * ida), cb1 = min1(d1 * ida), cb2 = min1(d2 * ida);
        if constexpr (kMode == 14) {
            setLum(r0, r1, r2, lum(cb0, cb1, cb2));
        } else if constexpr (kMode == 15) {
            r0 = cb0; r1 = cb1; r2 = cb2;
            setLum(r0, r1, r2, lum(c0, c1, c2));
        } else {
            r0 = blendSep<kMode>(cb0, c0);
            r1 = blendSep<kMode>(cb1, c1);
            r2 = blendSep<kMode>(cb2, c2);
        }
    }
    const f4 ia = one - a, k0 = (one - da) * a, k1 = da * a;
    const f4 n0 = d0 * ia + c0 * k0 + r0 * k1, n1 = d1 * ia + c1 * k0 + r1 * k1, n2 = d2 * ia + c2 * k0 + r2 * k1;
    const f4 n3 = da * ia + a;
    d0 = sel(skip, d0, n0);
    d1 = sel(skip, d1, n1);
    d2 = sel(skip, d2, n2);
    d3 = sel(skip, d3, n3);
}
}  // namespace pq
#endif

template <class Host, int kPoints>
class PointQuadrature {
public:
    static constexpr int K = kPoints;            // points per pixel side (the page's, Band::pointThreshold)
    static constexpr int kTile = Host::kTile;    // pixels per block side
    static constexpr int S = K * kTile;          // points per block side
    static constexpr size_t kPlane = size_t(S) * S;
    using Tex = typename Host::Tex;
    using Mask = typename Host::Mask;
    using Leaf = typename Host::Leaf;

    explicit PointQuadrature(Host& h) : h_(h) {
        for (int b = 0; b < 256; ++b) by255_[b] = b / 255.f;
    }

    // Does group 'dl' have a shape this evaluates? Forms holding forms (with soft masks and rectangle clips) and
    // forms that only paint, as Band::pointKind tells them; anything else is left to the general path.
    bool accepts(uint32_t dl) { return h_.pointKind(dl) != 0; }

    // Group 'dl' at M2 composited with blend 'blend' and opacity 'alpha' over pixels [x0, x1) x [y0, y1) of 'out'
    // (w px per row, row y0 first), each pixel under clip mask 'mk' (stride mkW, its first row mkY0; null: none).
    // False: a texture could not be made (the general path then draws the group as before).
    bool group(uint32_t dl, const Mat& M2, int blend, float alpha, int x0, int x1, int y0, int y1, uint32_t* out,
               const uint8_t* mk, int mkW, int mkY0) {
        fail_ = false;
        masks_.clear();
        level(0);
        bool ok = true;
        withMode(blend, [&](auto MODE) {
            constexpr int kMode = decltype(MODE)::value;
            const int w = x1 - x0;
            for (int by = y0; by < y1 && !fail_; by += kTile)
                for (int bx = x0 / kTile * kTile; bx < x1 && !fail_; bx += kTile) {
                    const int ex = std::min(x1, bx + kTile), ey = std::min(y1, by + kTile);
                    X0_ = bx * K;
                    Y0_ = by * K;
                    std::fill(buf_[0].begin(), buf_[0].end(), 0.f);
                    draw(dl, M2, 0, X0_, Y0_, ex * K, ey * K, 1);
                    finalBlock<kMode>(bx, by, ex, ey, std::max(bx, x0), alpha, out, w, x0, y0, mk, mkW, mkY0);
                }
            ok = !fail_;
        });
        return ok;
    }

private:
    struct MaskUse {
        const Mask* m;  // null: a rectangle clip
        Mat toTex;      // device -> mask texel, or -> the clip's form
        float box[4];   // the clip rectangle, in its form
    };

    template <class F>
    static void withMode(int mode, F&& f) {
        switch (mode & 15) {
            case 0: return f(std::integral_constant<int, 0>{});
            case 1: return f(std::integral_constant<int, 1>{});
            case 2: return f(std::integral_constant<int, 2>{});
            case 3: return f(std::integral_constant<int, 3>{});
            case 4: return f(std::integral_constant<int, 4>{});
            case 5: return f(std::integral_constant<int, 5>{});
            case 6: return f(std::integral_constant<int, 6>{});
            case 7: return f(std::integral_constant<int, 7>{});
            case 8: return f(std::integral_constant<int, 8>{});
            case 9: return f(std::integral_constant<int, 9>{});
            case 10: return f(std::integral_constant<int, 10>{});
            case 11: return f(std::integral_constant<int, 11>{});
            case 12: return f(std::integral_constant<int, 12>{});
            case 13: return f(std::integral_constant<int, 13>{});
            case 14: return f(std::integral_constant<int, 14>{});
            default: return f(std::integral_constant<int, 15>{});
        }
    }

    void level(int lv) {
        if (buf_.size() <= size_t(lv)) buf_.resize(size_t(lv) + 1);
        if (buf_[size_t(lv)].size() < 4 * kPlane) buf_[size_t(lv)].assign(4 * kPlane, 0.f);
    }
    size_t at(int x, int y) const { return size_t(y - Y0_) * S + size_t(x - X0_); }
    float* plane(int lv, int c) { return buf_[size_t(lv)].data() + size_t(c) * kPlane; }

    // The product of the masks in force at the points [x0, x1) of row y, as Band::ptMask gives it for each; only
    // at the points 'need' marks (need(j) for point x0 + j), the others are left as they are. A rectangle clip
    // passes the points of one run of the row: each side's test, the point mapped by Host::xf as rounded there, is
    // monotone along the row, so the run's ends are found by bisection with that same test; only soft masks are
    // then looked up point by point.
    template <class Need>
    void maskRow(int x0, int x1, int y, float* m, Need&& need) {
        const float py = (y + 0.5f) / K;
        const size_t nm = masks_.size();
        if (rowc_.size() < 2 * nm) rowc_.resize(2 * nm);
        for (size_t k = 0; k < nm; ++k) {  // Mat::c and Mat::d times y in Host::xf: the same along the row
            rowc_[2 * k] = masks_[k].toTex.c * py;
            rowc_[2 * k + 1] = masks_[k].toTex.d * py;
        }
        auto map = [&](size_t k, int x, float& tx, float& ty) {
            const Mat& T = masks_[k].toTex;
            const float px = (x + 0.5f) / K;
            tx = float(T.a * px + rowc_[2 * k] + T.e);
            ty = float(T.b * px + rowc_[2 * k + 1] + T.f);
        };
        int lo = x0, hi = x1;  // the run inside every rectangle clip
        size_t soft = 0;
        for (size_t k = 0; k < nm && lo < hi; ++k) {
            const MaskUse& u = masks_[k];
            if (u.m) {
                ++soft;
                continue;
            }
            for (int side = 0; side < 4 && lo < hi; ++side) {
                auto pass = [&](int x) {
                    float tx, ty;
                    map(k, x, tx, ty);
                    return side == 0 ? tx >= u.box[0] : side == 1 ? tx < u.box[2] : side == 2 ? ty >= u.box[1] : ty < u.box[3];
                };
                const bool a = pass(lo), b = pass(hi - 1);
                if (a && b) continue;
                if (!a && !b) {
                    lo = hi;
                    break;
                }
                int l = lo, h = hi - 1;  // pass(l) != pass(h): the last point that tests as l does
                while (h - l > 1) {
                    const int mid = l + (h - l) / 2;
                    (pass(mid) == a ? l : h) = mid;
                }
                if (a) hi = l + 1;
                else lo = h;
            }
        }
        for (int x = x0; x < x1; ++x) {
            if (!need(x - x0)) continue;
            if (x < lo || x >= hi) {
                m[x - x0] = 0;
                continue;
            }
            float v = 1;
            if (soft)
                for (size_t k = 0; k < nm; ++k) {
                    const MaskUse& u = masks_[k];
                    if (!u.m) continue;
                    const Mask& P = *u.m;
                    uint8_t b = P.outside;
                    if (P.n > 0) {
                        float tx, ty;
                        map(k, x, tx, ty);
                        const int ix = int(std::floor(tx)), iy = int(std::floor(ty));
                        if (ix >= 0 && iy >= 0 && ix < P.n && iy < P.n) b = P.v[size_t(iy) * P.n + ix];
                    }
                    v *= by255_[b];
                }
            m[x - x0] = v;
        }
    }

    // Composites, at the n points of a row of level lv starting at offset 'o', the straight colours of the texels
    // v (alpha byte 0: nothing) at opacity a8 / 255 * alpha (or aa[j] when given), times the masks m (if any).
    template <int kMode>
    void texelsRow(int lv, size_t o, int n, const uint32_t* v, const float* aa, float alpha, const float* m) {
        float* R = plane(lv, 0) + o;
        float* G = plane(lv, 1) + o;
        float* B = plane(lv, 2) + o;
        float* A = plane(lv, 3) + o;
        int j = 0;
#ifdef LEYENDA_PQ_VECTOR
        if constexpr (pq::vectorMode(kMode)) {
            using namespace pq;
            for (; j + 4 <= n; j += 4) {
                const u4 vv = loadu(v + j), a8 = vv >> 24;
                const i4 valid = (i4)(a8 != u4{0, 0, 0, 0});
                const u4 ff = {0xff, 0xff, 0xff, 0xff};
                const f4 af = __builtin_convertvector(a8, f4);
                const f4 c0 = min1(__builtin_convertvector(vv & ff, f4) / af), c1 = min1(__builtin_convertvector((vv >> 8) & ff, f4) / af),
                         c2 = min1(__builtin_convertvector((vv >> 16) & ff, f4) / af);
                f4 a = aa ? load(aa + j) : af / splat(255.f) * splat(alpha);
                if (m) a *= load(m + j);
                f4 d0 = load(R + j), d1 = load(G + j), d2 = load(B + j), d3 = load(A + j);
                f4 e0 = d0, e1 = d1, e2 = d2, e3 = d3;
                pq::comp<kMode>(e0, e1, e2, e3, c0, c1, c2, a);
                store(R + j, sel(valid, e0, d0));
                store(G + j, sel(valid, e1, d1));
                store(B + j, sel(valid, e2, d2));
                store(A + j, sel(valid, e3, d3));
            }
        }
#endif
        for (; j < n; ++j) {
            const uint32_t vv = v[j], a8 = vv >> 24;
            float d[4] = {R[j], G[j], B[j], A[j]};
            if (a8) {
                const float cs[3] = {std::min(1.f, float(vv & 0xff) / a8), std::min(1.f, float((vv >> 8) & 0xff) / a8),
                                     std::min(1.f, float((vv >> 16) & 0xff) / a8)};
                float a = aa ? aa[j] : a8 / 255.f * alpha;
                if (m) a *= m[j];
                Host::template comp<kMode>(d, cs, a);
            }
            R[j] = d[0];
            G[j] = d[1];
            B[j] = d[2];
            A[j] = d[3];
        }
    }

    // Composites the n points of a row of level lv + 1 onto those of level lv, at opacity alpha times the masks m.
    template <int kMode>
    void levelRow(int lv, size_t o, int n, float alpha, const float* m) {
        const float* sR = plane(lv + 1, 0) + o;
        const float* sG = plane(lv + 1, 1) + o;
        const float* sB = plane(lv + 1, 2) + o;
        const float* sA = plane(lv + 1, 3) + o;
        float* R = plane(lv, 0) + o;
        float* G = plane(lv, 1) + o;
        float* B = plane(lv, 2) + o;
        float* A = plane(lv, 3) + o;
        int j = 0;
#ifdef LEYENDA_PQ_VECTOR
        if constexpr (pq::vectorMode(kMode)) {
            using namespace pq;
            for (; j + 4 <= n; j += 4) {
                const f4 s3 = load(sA + j);
                const i4 valid = ~(s3 <= splat(0));
                const f4 c0 = min1(load(sR + j) / s3), c1 = min1(load(sG + j) / s3), c2 = min1(load(sB + j) / s3);
                f4 a = s3 * splat(alpha);
                if (m) a *= load(m + j);
                f4 d0 = load(R + j), d1 = load(G + j), d2 = load(B + j), d3 = load(A + j);
                f4 e0 = d0, e1 = d1, e2 = d2, e3 = d3;
                pq::comp<kMode>(e0, e1, e2, e3, c0, c1, c2, a);
                store(R + j, sel(valid, e0, d0));
                store(G + j, sel(valid, e1, d1));
                store(B + j, sel(valid, e2, d2));
                store(A + j, sel(valid, e3, d3));
            }
        }
#endif
        for (; j < n; ++j) {
            const float s3 = sA[j];
            float d[4] = {R[j], G[j], B[j], A[j]};
            if (s3 > 0) {
                const float cs[3] = {std::min(1.f, sR[j] / s3), std::min(1.f, sG[j] / s3), std::min(1.f, sB[j] / s3)};
                float a = s3 * alpha;
                if (m) a *= m[j];
                Host::template comp<kMode>(d, cs, a);
            }
            R[j] = d[0];
            G[j] = d[1];
            B[j] = d[2];
            A[j] = d[3];
        }
    }

    // Each pixel of the block: its points composited one by one onto the pixel (as it is in 'out') and averaged.
    template <int kMode>
    void finalBlock(int bx, int by, int ex, int ey, int xs, float alpha, uint32_t* out, int w, int ox, int oy,
                    const uint8_t* mk, int mkW, int mkY0) {
        constexpr float inv = 1.f / (K * K);
        const float* P0 = plane(0, 0);
        const float* P1 = plane(0, 1);
        const float* P2 = plane(0, 2);
        const float* P3 = plane(0, 3);
        float rr[4][K * K];
        for (int y = by; y < ey; ++y)
            for (int x = xs; x < ex; ++x) {
                uint32_t& o = out[size_t(y - oy) * w + (x - ox)];
                const float m = (mk ? mk[size_t(y - mkY0) * mkW + x] / 255.f : 1.f) * alpha;
                if (m <= 0) continue;
                const float b[4] = {float(o & 0xff) / 255, float((o >> 8) & 0xff) / 255, float((o >> 16) & 0xff) / 255,
                                    float(o >> 24) / 255};
                bool any = false;
                for (int sy = 0; sy < K; ++sy) {
                    const size_t row = at(x * K, y * K + sy);
                    int sx = 0;
#ifdef LEYENDA_PQ_VECTOR
                    if constexpr (pq::vectorMode(kMode)) {
                        using namespace pq;
                        for (; sx + 4 <= K; sx += 4) {
                            const f4 s3 = load(P3 + row + sx);
                            const i4 valid = s3 > splat(0);
                            const f4 c0 = min1(load(P0 + row + sx) / s3), c1 = min1(load(P1 + row + sx) / s3),
                                     c2 = min1(load(P2 + row + sx) / s3);
                            f4 e0 = splat(b[0]), e1 = splat(b[1]), e2 = splat(b[2]), e3 = splat(b[3]);
                            pq::comp<kMode>(e0, e1, e2, e3, c0, c1, c2, s3 * splat(m));
                            store(&rr[0][sy * K + sx], sel(valid, e0, splat(b[0])));
                            store(&rr[1][sy * K + sx], sel(valid, e1, splat(b[1])));
                            store(&rr[2][sy * K + sx], sel(valid, e2, splat(b[2])));
                            store(&rr[3][sy * K + sx], sel(valid, e3, splat(b[3])));
                            for (int q = 0; q < 4; ++q) any = any || valid[q];
                        }
                    }
#endif
                    for (; sx < K; ++sx) {
                        const float s3 = P3[row + sx];
                        float r[4] = {b[0], b[1], b[2], b[3]};
                        if (s3 > 0) {
                            const float cs[3] = {std::min(1.f, P0[row + sx] / s3), std::min(1.f, P1[row + sx] / s3),
                                                 std::min(1.f, P2[row + sx] / s3)};
                            Host::template comp<kMode>(r, cs, s3 * m);
                        }
                        any = any || s3 > 0;
                        for (int i = 0; i < 4; ++i) rr[i][sy * K + sx] = r[i];
                    }
                }
                if (!any) continue;
                float acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < K * K; ++k)
                    for (int i = 0; i < 4; ++i) acc[i] += rr[i][k];
                uint32_t v = 0;
                for (int i = 0; i < 4; ++i) v |= uint32_t(std::clamp(acc[i] * inv * 255.f + 0.5f, 0.f, 255.f)) << (8 * i);
                o = v;
            }
    }

    // DL 'dl' at M drawn onto level lv over points [x0, x1) x [y0, y1), as Band::pointDraw draws it.
    void draw(uint32_t dl, const Mat& M, int lv, int x0, int y0, int x1, int y1, int depth) {
        const DL& d = h_.dl(dl);
        if (h_.pointKind(dl) == 1) {
            leaf(dl, M, lv, x0, y0, x1, y1);
            return;
        }
        const size_t masks0 = masks_.size();
        for (const Cmd& c : d.cmds) {
            if (fail_) return;
            if (c.op == Op::ClipPush) {
                if (!(c.flags & kSoftMask)) {
                    MaskUse u{nullptr, Host::invert(M), {}};
                    if (!h_.rectPath(d, c, u.box)) { fail_ = true; return; }
                    masks_.push_back(u);
                    continue;
                }
                const Mask* P = h_.pointMask(c.paint);
                if (!P) { fail_ = true; return; }
                masks_.push_back(MaskUse{P, Host::invert(M).mul(Mat{P->k, 0, 0, P->k, -P->box[0] * P->k + P->ox, -P->box[1] * P->k + P->oy}), {}});
                continue;
            }
            if (c.op == Op::ClipPop) {
                if (masks_.size() > masks0) masks_.pop_back();
                continue;
            }
            if (c.op != Op::Instance || h_.hidden(c) || depth > Host::kListDepth) continue;
            int cx0 = x0, cy0 = y0, cx1 = x1, cy1 = y1;
            if (Host::validBox(d.box(c))) {
                float b[4];
                Host::xfBox(M, d.box(c), b);
                cx0 = std::max(x0, int(std::floor(std::clamp(b[0] * K, -1e9f, 1e9f))));
                cy0 = std::max(y0, int(std::floor(std::clamp(b[1] * K, -1e9f, 1e9f))));
                cx1 = std::min(x1, int(std::ceil(std::clamp(b[2] * K, -1e9f, 1e9f))));
                cy1 = std::min(y1, int(std::ceil(std::clamp(b[3] * K, -1e9f, 1e9f))));
            }
            if (cx0 >= cx1 || cy0 >= cy1) continue;
            const Mat M2 = d.mats[c.a].mul(M);
            const GroupInfo* gi = h_.groupOf(c);
            if (!gi) {
                draw(c.b, M2, lv, cx0, cy0, cx1, cy1, depth + 1);
                continue;
            }
            if (gi->alpha <= 0) continue;
            float cbx[4];
            if (h_.contentBox(c.b, cbx) &&
                (std::max(cbx[2] - cbx[0], cbx[3] - cbx[1]) * M2.scale() * K > Host::kDirectSide || h_.planDirect(c.b, M2.scale() * K))) {
                direct(c.b, M2, *gi, lv, cx0, cy0, cx1, cy1, depth);
                continue;
            }
            const Tex* T = h_.groupTex(c.b, M2.scale() * K, depth + 1);
            if (!T) { fail_ = true; return; }
            if (T->w == 0) continue;
            texture(*T, M2, *gi, lv, cx0, cy0, cx1, cy1);
            if (fail_) return;
        }
        masks_.resize(std::min(masks_.size(), masks0));
    }

    // A copy too large for a texture: its own points, then composited onto level lv.
    void direct(uint32_t dl, const Mat& M2, const GroupInfo& gi, int lv, int cx0, int cy0, int cx1, int cy1, int depth) {
        level(lv + 1);
        for (int y = cy0; y < cy1; ++y)
            for (int c = 0; c < 4; ++c) std::fill(plane(lv + 1, c) + at(cx0, y), plane(lv + 1, c) + at(cx1, y), 0.f);
        std::vector<MaskUse> outer;
        outer.swap(masks_);
        draw(dl, M2, lv + 1, cx0, cy0, cx1, cy1, depth + 1);
        masks_.swap(outer);
        if (fail_) return;
        const int n = cx1 - cx0;
        if (mrow_.size() < size_t(n)) mrow_.resize(size_t(n));
        const float* m = masks_.empty() ? nullptr : mrow_.data();
        withMode(gi.blend, [&](auto MODE) {
            for (int y = cy0; y < cy1; ++y) {
                if (m) {
                    const float* sA = plane(lv + 1, 3) + at(cx0, y);
                    maskRow(cx0, cx1, y, mrow_.data(), [&](int j) { return !(sA[j] <= 0); });
                }
                levelRow<decltype(MODE)::value>(lv, at(cx0, y), n, gi.alpha, m);
            }
        });
    }

    // A group's texture looked up at the nearest texel of each point and composited onto level lv.
    void texture(const Tex& T, const Mat& M2, const GroupInfo& gi, int lv, int cx0, int cy0, int cx1, int cy1) {
        constexpr int kB = Host::kBlock;
        const Mat Q = Host::invert(M2).mul(Mat{T.res, 0, 0, T.res, -T.box[0] * T.res, -T.box[1] * T.res});
        const float dx = float(Q.a / K), dy = float(Q.b / K);
        const int n = cx1 - cx0;
        if (vrow_.size() < size_t(n)) vrow_.resize(size_t(n));
        if (mrow_.size() < size_t(n)) mrow_.resize(size_t(n));
        const float* m = masks_.empty() ? nullptr : mrow_.data();
        withMode(gi.blend, [&](auto MODE) {
            int lbx = -1, lby = -1;
            const uint32_t* bp = nullptr;
            for (int y = cy0; y < cy1 && !fail_; ++y) {
                float tx, ty;
                Host::xf(Q, (cx0 + 0.5f) / K, (y + 0.5f) / K, tx, ty);
                uint32_t* v = vrow_.data();
                bool any = false;
                for (int j = 0; j < n; ++j, tx += dx, ty += dy) {
                    const int ix = int(std::floor(tx)), iy = int(std::floor(ty));
                    if (ix < 0 || iy < 0 || ix >= T.w || iy >= T.h) {
                        v[j] = 0;
                        continue;
                    }
                    const int kx = int(unsigned(ix) / kB), ky = int(unsigned(iy) / kB);
                    if (kx != lbx || ky != lby) {
                        bp = h_.texBlock(T, kx, ky);
                        if (!bp) { fail_ = true; return; }
                        lbx = kx;
                        lby = ky;
                    }
                    v[j] = bp[(unsigned(iy) % kB) * kB + unsigned(ix) % kB];
                    any = any || v[j] >> 24;
                }
                if (!any) continue;
                if (m) maskRow(cx0, cx1, y, mrow_.data(), [&](int j) { return (v[j] >> 24) != 0; });
                texelsRow<decltype(MODE)::value>(lv, at(cx0, y), n, v, nullptr, gi.alpha, m);
            }
        });
    }

    // A form that only paints: each of its commands' textures at the nearest texel of each point (or, in a texel
    // two commands share, the sample nearest to it), composited onto level lv with the command's blend mode.
    void leaf(uint32_t dl, const Mat& M, int lv, int x0, int y0, int x1, int y1) {
        const Leaf* L = h_.pointLeaf(dl, M.scale() * K / K);  // as the general path asks, with K for its page's K
        if (!L) { fail_ = true; return; }
        if (L->n <= 0) return;
        const Mat Q = Host::invert(M).mul(Mat{L->k, 0, 0, L->k, -L->box[0] * L->k + L->ox, -L->box[1] * L->k + L->oy});
        const float dx = float(Q.a / K), dy = float(Q.b / K);
        const int N = L->n, n = x1 - x0;
        if (vrow_.size() < size_t(n)) vrow_.resize(size_t(n));
        if (mrow_.size() < size_t(n)) mrow_.resize(size_t(n));
        if (arow_.size() < size_t(n)) arow_.resize(size_t(n));
        const float* m = masks_.empty() ? nullptr : mrow_.data();
        for (const auto& op : L->ops) {
            withMode(op.mode, [&](auto MODE) {
                for (int y = y0; y < y1; ++y) {
                    float tx, ty;
                    Host::xf(Q, (x0 + 0.5f) / K, (y + 0.5f) / K, tx, ty);
                    uint32_t* v = vrow_.data();
                    float* aa = arow_.data();
                    bool any = false;
                    for (int j = 0; j < n; ++j, tx += dx, ty += dy) {
                        v[j] = 0;
                        const int ix = int(std::floor(tx)), iy = int(std::floor(ty));
                        if (ix < 0 || iy < 0 || ix >= N || iy >= N) continue;
                        const uint32_t vv = op.px[size_t(iy) * N + ix], a8 = vv >> 24;
                        if (!a8) continue;
                        float a = a8 / 255.f;
                        if (!op.mk.empty()) {
                            const uint64_t mm = op.mk[size_t(iy) * N + ix];
                            if (mm && std::fabs(float(std::popcount(mm)) / 64.f - a / op.alpha) <= 0.25f) {
                                const int sx = std::clamp(int((tx - float(ix)) * 8.f), 0, 7), sy = std::clamp(int((ty - float(iy)) * 8.f), 0, 7);
                                if (!((mm >> (8 * sy + sx)) & 1)) continue;
                                a = op.alpha;
                            }
                        }
                        v[j] = vv;
                        aa[j] = a;
                        any = true;
                    }
                    if (!any) continue;
                    if (m) maskRow(x0, x1, y, mrow_.data(), [&](int j) { return (v[j] >> 24) != 0; });
                    texelsRow<decltype(MODE)::value>(lv, at(x0, y), n, v, aa, 1.f, m);
                }
            });
        }
    }

    Host& h_;
    bool fail_ = false;
    int X0_ = 0, Y0_ = 0;  // the block's first point
    std::vector<std::vector<float>> buf_;  // per level: the block's points, one plane per channel (premultiplied)
    std::vector<MaskUse> masks_;
    std::vector<uint32_t> vrow_;
    std::vector<float> mrow_, arow_;
    std::vector<double> rowc_;
    float by255_[256];  // b / 255.f
};

}  // namespace leyenda
