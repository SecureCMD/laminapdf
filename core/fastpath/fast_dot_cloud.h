// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for clouds of tiny shapes (kFastDotCloud): long lists of paths of one subpath each, a few pixels
// across at most: dots (strokes of no length with round caps, thinner than a pixel) and filled quadrilaterals.
// Drawn the general way, each one goes through everything a path of any size may need. Here its edges are
// accumulated in a small buffer of its own and its few pixels composited at once. The arithmetic, its order and
// the pixel writes are the general path's, so the result is the same byte for byte; a shape that does not fit
// ends the run, and the general path draws it.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda::fastpath {

struct DotCloud {
    static constexpr float kMaxSide = 3.f;  // device pixels
    static constexpr int kRows = 6, kCols = 32;

    // How the commands of one paint are drawn, worked out when the paint changes.
    struct Look {
        uint32_t paint = ~0u;
        uint8_t flags = 0;
        bool fits = false;
        uint32_t color = 0;
        float alpha = 0;
        float r = 0, rv = 0;  // dots: the disc's radius, and its polygon's
    };
    static constexpr int kDotVerts = 8;

    // Draws the commands of the band's list from bin[k] on, up to the first that does not fit; returns how many.
    // B: the band rasterizer.
    template <class B, class M>
    static size_t draw(B& b, const DL& d, const std::vector<uint32_t>& bin, size_t k, const M& m, float sc) {
        const size_t from = k;
        if (!fitsBand(b, d, sc)) return 0;
        const auto& clip = b.clips_.back();
        if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1) return 0;
        b.ensureMask(int(b.clips_.size()) - 1);
        // A clip whose samples are not known combines by another rule: left to the general path.
        if (const int mask = b.clips_.back().mask; mask >= 0 && !b.pool_[size_t(mask)].samples) return 0;
        b.mode_ = kBlendNormal;
        b.updateSimple();
        Look look;
        for (; k < bin.size(); ++k) {
            const Cmd& c = d.cmds[bin[k]];
            if (c.op != Op::Path || c.ocg || (c.flags != kFill && c.flags != kStroke)) break;
            if (c.b != (c.flags == kStroke ? 2u : 4u) && !(c.flags == kFill && c.b == 5)) break;
            // a clip after it may hide what it draws (see the band's loop): left to the general path
            if (k + 1 < bin.size() && d.cmds[bin[k + 1]].op == Op::ClipPush) break;
            if (c.paint != look.paint || c.flags != look.flags) look = lookOf(b, c, sc);
            if (!look.fits) break;
            const PathData pd = pathData(d, c, b.ps_);
            if (!(c.flags == kStroke ? dot(b, pd, m, look) : quad(b, pd, m, look))) break;
            b.st.pathsDrawn++;
            b.st.tinyShapes++;
        }
        return k - from;
    }

private:
    template <class B>
    static bool fitsBand(const B& b, const DL& d, float sc) {
        return b.simd_ && b.shared_ && b.tileDepth_ == 0 && b.vpx_ == 1.f && !b.grp_ && !b.maskOut_ && !b.maskSink_ &&
               !b.normalOnly_ && !b.pointTex_ && !b.denRows_ && !b.hide_.on && !b.pen_ && d.fs * sc < 1.f;
    }

    template <class B>
    static Look lookOf(const B& b, const Cmd& c, float sc) {
        Look l;
        l.paint = c.paint;
        l.flags = c.flags;
        if (c.paint >= b.paints_->size()) return l;
        const Paint& p = (*b.paints_)[c.paint];
        if (p.blend != kBlendNormal) return l;
        if (c.flags == kFill) {
            l.color = p.fill;
            l.fits = (p.fill >> 24) && !p.fillShade;
            l.alpha = 1.f;
        } else {
            // Drawn a pixel wide: opaque, or as light as it is thin with the dot's own area (Band::path).
            const float wdev = p.width * sc;
            l.color = p.stroke;
            l.fits = (p.stroke >> 24) && !p.strokeShade && !p.dash && p.cap == 1 && wdev > 0.f && wdev < 1.f;
            l.alpha = b.thinFull_ ? 1.f : wdev;
            l.r = 0.5f;
            if (!b.thinFull_) l.r *= std::sqrt(wdev);
            static const float fix = float(std::sqrt(3.14159265358979 / (kDotVerts / 2.0 * std::sin(6.28318530717959 / kDotVerts))));
            l.rv = l.r * fix;  // as Band::disc
        }
        l.alpha *= float(l.color >> 24) / 255.f;
        return l;
    }

    template <class B>
    using PtOf = typename B::Point;

    // A subpath of one segment too short to have a direction: the round caps' disc.
    template <class B, class M>
    static bool dot(B& b, const PathData& pd, const M& m, const Look& l) {
        if (Verb(pd.verbs[0]) != Verb::Move || Verb(pd.verbs[1]) != Verb::Line) return false;
        const auto c = B::toDevice(m, pd.pts[0], pd.pts[1]), e = B::toDevice(m, pd.pts[2], pd.pts[3]);
        if (!(std::fabs(e.x - c.x) + std::fabs(e.y - c.y) < 1.f / 64)) return false;
        if (!(c.x - l.rv > 1.f && c.x + l.rv < float(b.W_) - 1.f && std::fabs(c.y) < 1e6f)) return false;
        if (c.y + l.r <= float(b.Y0_) || c.y - l.r >= float(b.Y1_)) return true;  // outside the band
        static const auto kTurn = [] {
            std::array<std::array<float, 2>, kDotVerts> t{};
            for (int i = 0; i < kDotVerts; ++i) {
                const float a = 6.2831853f * i / kDotVerts;
                t[size_t(i)] = {std::cos(a), std::sin(a)};
            }
            return t;
        }();
        PtOf<B> q[kDotVerts];
        for (size_t i = 0; i < kDotVerts; ++i) q[i] = {c.x + l.rv * kTurn[i][0], c.y + l.rv * kTurn[i][1]};
        float area = 0, ymin = q[0].y, ymax = q[0].y;
        for (int i = 0; i < kDotVerts; ++i) {
            const auto &u = q[i], &v = q[(i + 1) % kDotVerts];
            area += u.x * v.y - v.x * u.y;
            ymin = std::min(ymin, u.y), ymax = std::max(ymax, u.y);
        }
        if (area < 0) std::reverse(q, q + kDotVerts);
        if (ymax <= float(b.Y0_) || ymin >= float(b.Y1_)) return true;
        paint<false>(b, q, kDotVerts, c.x - l.rv, c.x + l.rv, ymin, ymax, l);
        return true;
    }

    // Four corners, closed by hand or not.
    template <class B, class M>
    static bool quad(B& b, const PathData& pd, const M& m, const Look& l) {
        if (Verb(pd.verbs[0]) != Verb::Move || Verb(pd.verbs[1]) != Verb::Line || Verb(pd.verbs[2]) != Verb::Line ||
            Verb(pd.verbs[3]) != Verb::Line || (pd.nv == 5 && Verb(pd.verbs[4]) != Verb::Close))
            return false;
        PtOf<B> q[4];
        for (int i = 0; i < 4; ++i) q[i] = B::toDevice(m, pd.pts[2 * i], pd.pts[2 * i + 1]);
        const float x0 = std::min(std::min(q[0].x, q[1].x), std::min(q[2].x, q[3].x));
        const float x1 = std::max(std::max(q[0].x, q[1].x), std::max(q[2].x, q[3].x));
        const float y0 = std::min(std::min(q[0].y, q[1].y), std::min(q[2].y, q[3].y));
        const float y1 = std::max(std::max(q[0].y, q[1].y), std::max(q[2].y, q[3].y));
        if (!(x0 > 1.f && x1 < float(b.W_) - 1.f && x1 - x0 < kMaxSide && y1 - y0 < kMaxSide && std::fabs(y0) < 1e6f))
            return false;
        for (const auto& p : q)
            if (!std::isfinite(p.x + p.y)) return false;
        if (y1 <= float(b.Y0_) || y0 >= float(b.Y1_)) return true;
        paint<true>(b, q, 4, x0, x1, y0, y1, l);
        return true;
    }

    // Where the edges cross the 8 sample rows of each pixel row.
    struct Crossings {
        int n[kRows * 8];
        int col[kRows * 8][4];
        int dir[kRows * 8][4];
        // The samples of pixel x in band row 'row' (of the buffer) the shape covers.
        uint64_t mask(int row, int x) const {
            uint64_t bits = 0;
            for (int k = 0; k < 8; ++k) {
                const int i = row * 8 + k;
                if (!n[i]) continue;
                uint64_t byte = 0;
                for (int c = 0; c < 8; ++c) {
                    int w = 0;
                    for (int j = 0; j < n[i]; ++j)
                        if (col[i][j] <= x * 8 + c) w += dir[i][j];
                    byte |= uint64_t(w != 0) << c;
                }
                bits |= byte << (8 * k);
            }
            return bits;
        }
    };

    // Accumulates the closed polygon q (inside the band's width) and composites it. kSampled: a fill, combined by
    // where it lies in each pixel; otherwise by its coverage alone.
    template <bool kSampled, class B>
    static void paint(B& b, const PtOf<B>* q, int n, float x0, float x1, float y0, float y1, const Look& l) {
        const float top = float(b.Y0_), bottom = float(b.Y1_), W = float(b.W_);
        const int row0 = int(std::floor(std::max(y0, top))), off = int(x0) & ~15;
        const int rows = std::min(kRows, int(std::ceil(std::min(y1, bottom))) - row0);
        alignas(32) float acc[kRows][kCols];
        std::memset(acc, 0, sizeof(float) * size_t(kCols) * size_t(rows));
        Crossings cr;
        if constexpr (kSampled) std::memset(cr.n, 0, sizeof(int) * 8 * size_t(rows));
        for (int i = 0; i < n; ++i) {
            float ax = q[i].x, ay = q[i].y, bx = q[(i + 1) % n].x, by = q[(i + 1) % n].y, dir = 1.f;
            if (ay == by) continue;
            if (ay > by) std::swap(ax, bx), std::swap(ay, by), dir = -1.f;
            const float ys = std::max(ay, top), ye = std::min(by, bottom);
            if (ys >= ye) continue;
            if constexpr (kSampled) {
                const float dxdy = (bx - ax) / (by - ay);
                const int k0 = std::max(int(std::ceil(ys * 8.f - 0.5f)), b.Y0_ * 8);
                const int k1 = std::min(int(std::ceil(ye * 8.f - 0.5f)), b.Y1_ * 8);
                for (int k = k0; k < k1; ++k) {
                    const float sy = (float(k) + 0.5f) * 0.125f;
                    const float xx = ax + (sy - ay) * dxdy;
                    const int at = k - row0 * 8, j = cr.n[at]++;
                    cr.col[at][j] = int(std::ceil(xx * 8.f - 0.5f));
                    cr.dir[at][j] = dir > 0 ? 1 : -1;
                }
            }
            B::eachRow(ax, ay, bx, by, ys, ye, [&](int iy, float x, float xn, float h) {
                int a, e;
                B::pieceInto(acc[iy - row0], off, 0.f, W, x, xn, h * dir, a, e);
            });
        }
        const auto& clip = b.clips_.back();
        const uint8_t* const clipCov = clip.mask >= 0 ? b.pool_[size_t(clip.mask)].px.data() : nullptr;
        const uint64_t* const clipSmp = clip.mask >= 0 ? b.pool_[size_t(clip.mask)].smp.data() : nullptr;
        const int px0 = int(x0), px1 = int(x1) + 1;  // the pixels it may cover, and the one its sums end in
        float sums[16];
        for (int i = 0; i < rows; ++i) {
            const int y = row0 + i, r = y - b.Y0_;
            if (y < clip.y0 || y >= clip.y1) continue;
            float s = 0;
            for (int blk = off >> 4; blk <= px1 >> 4; ++blk) {
                const int bx0 = blk * 16;
                s = b.k_->prefix16(acc[i] + (bx0 - off), s, sums);
                // on the opaque page, a block inside the clip and with no regions yet: what covers a pixel whole is
                // written plainly (in a layer, every pixel goes the way of the partial ones)
                const bool plain = b.simple_ && bx0 >= clip.x0 && bx0 + 16 <= clip.x1 &&
                                   b.blockRegions_[size_t(r) * size_t(b.cellBlocks_) + size_t(blk)] == 0;
                for (int x = std::max({px0, bx0, clip.x0}), e = std::min({px1 + 1, bx0 + 16, clip.x1}); x < e; ++x) {
                    const float cv = std::min(1.f, std::fabs(sums[x - bx0]));
                    if (!(cv > B::kLeast)) continue;
                    if (clipCov) {  // its coverage times the clip's, on the samples both cover
                        const size_t at = size_t(r) * size_t(b.W_) + size_t(x);
                        const uint8_t mv = clipCov[at];
                        if (!mv) continue;
                        const float ce = cv * float(mv) * (1.f / 255.f);
                        if (ce <= B::kLeast) continue;
                        uint64_t own = 0;  // none known for a dot, drawn wider than it is
                        if constexpr (kSampled) {
                            const uint64_t mk = cv < 1.f - B::kLeast ? cr.mask(i, x) : 0;
                            own = B::ownSamples(&mk, cv) & (mv == 255 ? ~0ull : clipSmp[at]);
                        }
                        b.sharedPut(r, x, ce, own ? &own : nullptr, l.color, l.alpha);
                        continue;
                    }
                    if (plain && cv >= 1.f) {
                        b.put(b.rowAt(y)[x], l.color, cv * l.alpha);
                        continue;
                    }
                    if constexpr (kSampled) {
                        const uint64_t mk = cv < 1.f - B::kLeast ? cr.mask(i, x) : 0;
                        b.sharedPut(r, x, cv, &mk, l.color, l.alpha);
                    } else {
                        b.sharedPut(r, x, cv, nullptr, l.color, l.alpha);
                    }
                }
            }
        }
    }
};

}  // namespace leyenda::fastpath
