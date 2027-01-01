// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for runs of tiny marks of one colour (kFastMarkUnion), judged: long lists of paths of one subpath each,
// a few pixels across at most (dots: strokes of no length with round caps; short round-capped lines; filled
// quadrilaterals), all of the same colour and opacity, painted one after another. Such marks usually stand for an
// area drawn in many strokes of a pen: one pixel may hold a hundred or more. Composited one by one, each by the
// share of the pixel it covers, they add up wherever they overlap, so a pixel half covered by the area comes out
// nearly opaque and the area's edges come out hard and too far out. Here the run is drawn as what it covers
// together: the samples of each pixel (8 x 8, as the band's shared pixels keep them) that any mark of the run
// covers, at its true geometry, composited once with that coverage and those samples when the run ends.
//
// By coverage only (the 1 px policy draws thin strokes a pixel wide on purpose). Whatever does not fit ends the run.
#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda::fastpath {

struct MarkUnion {
    static constexpr float kMaxSide = 3.f;  // device pixels, of a mark's box
    static constexpr int kMinRun = 64;      // marks: shorter runs are left to the other paths
    static constexpr size_t kMaxPixels = size_t(1) << 18;  // of a band: its samples, 8 bytes a pixel, at most 2 MB
    // The marks' areas over the pixels they touch: below this, a run is not an area drawn in many marks but lines or
    // specks apart (a trace, a hatch), which 8 x 8 samples would break into dots; left to the others.
    static constexpr double kMinDepth = 2;

    // The samples covered so far by the run, by pixel of the band, and the pixels touched.
    struct Scratch {
        std::vector<uint64_t> bits;
        std::vector<uint32_t> touched;
        double area = 0;  // of the run's marks, in device pixels
        // a run found too thin: the list and the end of the run, not looked at again
        const std::vector<uint32_t>* thinBin = nullptr;
        size_t thinEnd = 0;
    };

    // Draws the run of marks of the band's list from bin[k] on, up to the first that does not fit; returns how
    // many it drew (0: none, the others draw them).
    template <class B, class M>
    static size_t draw(B& b, const DL& d, const std::vector<uint32_t>& bin, size_t k, const M& m, float sc, Scratch& s) {
        if (!fits(b)) return 0;
        if (&bin == s.thinBin && k < s.thinEnd) return 0;
        const auto& clip = b.clips_.back();
        if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1) return 0;
        b.ensureMask(int(b.clips_.size()) - 1);
        if (const int mask = b.clips_.back().mask; mask >= 0 && !b.pool_[size_t(mask)].samples) return 0;
        // the run's colour, from its first mark
        Look look;
        if (!lookOf(b, d.cmds[bin[k]], sc, look)) return 0;
        size_t end = k;
        while (end < bin.size() && end - k < size_t(kMinRun) && same(b, d, bin, end, sc, look)) ++end;
        if (end - k < size_t(kMinRun)) return 0;
        const size_t px = size_t(b.W_) * size_t(b.Y1_ - b.Y0_);
        if (px > kMaxPixels) return 0;
        if (s.bits.size() < px) s.bits.assign(px, 0);
        s.touched.clear();
        s.area = 0;
        b.mode_ = kBlendNormal;
        b.updateSimple();
        size_t i = k;
        Look l = look;
        for (; i < bin.size(); ++i) {
            if (i >= end && !same(b, d, bin, i, sc, l)) break;
            const Cmd& c = d.cmds[bin[i]];
            if (c.paint != l.paint || c.flags != l.flags) lookOf(b, c, sc, l);
            const PathData pd = pathData(d, c, b.ps_);
            if (!(c.flags == kStroke ? line(b, pd, m, l, s) : quad(b, pd, m, s))) break;
            b.st.pathsDrawn++;
            b.st.tinyShapes++;
        }
        const bool thin = s.area < kMinDepth * double(s.touched.size());
        if (i - k < size_t(kMinRun) || thin) {  // undone, left to the others
            if (thin) s.thinBin = &bin, s.thinEnd = i;
            for (uint32_t p : s.touched) s.bits[p] = 0;
            b.st.pathsDrawn -= i - k;
            b.st.tinyShapes -= i - k;
            return 0;
        }
        composite(b, look, s);
        return i - k;
    }

private:
    struct Look {
        uint32_t paint = ~0u;
        uint8_t flags = 0;
        uint32_t color = 0;  // with its opacity
        float alpha = 1.f;
        float r = 0;  // strokes: half the device width
    };

    template <class B>
    static bool fits(const B& b) {
        return b.simd_ && b.shared_ && !b.thinFull_ && b.tileDepth_ == 0 && b.vpx_ == 1.f && !b.grp_ && !b.maskOut_ &&
               !b.maskSink_ && !b.normalOnly_ && !b.pointTex_ && !b.denRows_ && !b.hide_.on && !b.pen_;
    }

    template <class B>
    static bool lookOf(const B& b, const Cmd& c, float sc, Look& l) {
        if (c.op != Op::Path || c.ocg || (c.flags != kFill && c.flags != kStroke)) return false;
        if (c.b != (c.flags == kStroke ? 2u : 4u) && !(c.flags == kFill && c.b == 5)) return false;
        if (c.paint >= b.paints_->size()) return false;
        const Paint& p = (*b.paints_)[c.paint];
        if (p.blend != kBlendNormal) return false;
        uint32_t color;
        if (c.flags == kFill) {
            if (p.fillShade) return false;
            color = p.fill;
        } else {
            const float wdev = p.width * sc;
            if (p.strokeShade || p.dash || p.cap != 1 || !(wdev > 0.f && wdev < kMaxSide)) return false;
            color = p.stroke;
            l.r = 0.5f * wdev;
        }
        if (!(color >> 24)) return false;
        l.paint = c.paint;
        l.flags = c.flags;
        l.color = color;
        l.alpha = float(color >> 24) / 255.f;
        return true;
    }

    // Whether the command at bin[i] goes on with the run (whose colour is the look's).
    template <class B>
    static bool same(const B& b, const DL& d, const std::vector<uint32_t>& bin, size_t i, float sc, const Look& l) {
        const Cmd& c = d.cmds[bin[i]];
        // a clip after it may hide what it draws (see the band's loop): left to the others
        if (i + 1 < bin.size() && d.cmds[bin[i + 1]].op == Op::ClipPush) return false;
        if (c.op != Op::Path || c.ocg || (c.flags != kFill && c.flags != kStroke)) return false;
        if (c.b != (c.flags == kStroke ? 2u : 4u) && !(c.flags == kFill && c.b == 5)) return false;
        if (c.paint == l.paint && c.flags == l.flags) return true;
        Look o;
        return lookOf(b, c, sc, o) && o.color == l.color;
    }

    // The samples of a pixel are at (c + 1/2) / 8, (k + 1/2) / 8 of it: bit 8 k + c.
    template <class B, class F>
    static void eachSample(B& b, Scratch& s, float x0, float y0, float x1, float y1, F&& inside) {
        const int sx0 = std::max(int(std::ceil(x0 * 8.f - 0.5f)), 0);
        const int sx1 = std::min(int(std::floor(x1 * 8.f - 0.5f)), b.W_ * 8 - 1);
        const int sy0 = std::max(int(std::ceil(y0 * 8.f - 0.5f)), b.Y0_ * 8);
        const int sy1 = std::min(int(std::floor(y1 * 8.f - 0.5f)), b.Y1_ * 8 - 1);
        for (int sy = sy0; sy <= sy1; ++sy) {
            const float y = (float(sy) + 0.5f) * 0.125f;
            const size_t row = size_t(sy / 8 - b.Y0_) * size_t(b.W_);
            for (int sx = sx0; sx <= sx1; ++sx) {
                const size_t p = row + size_t(sx / 8);
                const uint64_t bit = 1ull << (8 * (sy & 7) + (sx & 7));
                uint64_t& w = s.bits[p];
                if (w & bit) continue;
                if (!inside((float(sx) + 0.5f) * 0.125f, y)) continue;
                if (!w) s.touched.push_back(uint32_t(p));
                w |= bit;
            }
        }
    }

    // A stroke of one segment with round caps: the points nearer the segment than half its width.
    template <class B, class M>
    static bool line(B& b, const PathData& pd, const M& m, const Look& l, Scratch& s) {
        if (Verb(pd.verbs[0]) != Verb::Move || Verb(pd.verbs[1]) != Verb::Line) return false;
        const auto a = B::toDevice(m, pd.pts[0], pd.pts[1]), e = B::toDevice(m, pd.pts[2], pd.pts[3]);
        if (!std::isfinite(a.x + a.y + e.x + e.y)) return false;
        const float x0 = std::min(a.x, e.x) - l.r, x1 = std::max(a.x, e.x) + l.r;
        const float y0 = std::min(a.y, e.y) - l.r, y1 = std::max(a.y, e.y) + l.r;
        if (!(x1 - x0 < kMaxSide && y1 - y0 < kMaxSide)) return false;
        if (y1 <= float(b.Y0_) || y0 >= float(b.Y1_) || x1 <= 0.f || x0 >= float(b.W_)) return true;
        const float dx = e.x - a.x, dy = e.y - a.y, len2 = dx * dx + dy * dy, r2 = l.r * l.r;
        // shorter than 1/64 px the general path finds no direction: a disc around its start
        const bool disc = std::fabs(dx) + std::fabs(dy) < 1.f / 64;
        s.area += 3.14159265 * double(r2) + (disc ? 0.0 : 2.0 * double(l.r) * std::sqrt(double(len2)));
        eachSample(b, s, x0, y0, x1, y1, [&](float x, float y) {
            float px = x - a.x, py = y - a.y;
            if (!disc) {
                const float t = std::clamp((px * dx + py * dy) / len2, 0.f, 1.f);
                px -= t * dx, py -= t * dy;
            }
            return px * px + py * py <= r2;
        });
        return true;
    }

    // Four corners, closed by hand or not, turning one way: the points on their inner side of every side.
    template <class B, class M>
    static bool quad(B& b, const PathData& pd, const M& m, Scratch& s) {
        if (Verb(pd.verbs[0]) != Verb::Move || Verb(pd.verbs[1]) != Verb::Line || Verb(pd.verbs[2]) != Verb::Line ||
            Verb(pd.verbs[3]) != Verb::Line || (pd.nv == 5 && Verb(pd.verbs[4]) != Verb::Close))
            return false;
        typename B::Point q[4];
        for (int i = 0; i < 4; ++i) q[i] = B::toDevice(m, pd.pts[2 * i], pd.pts[2 * i + 1]);
        float x0 = q[0].x, x1 = q[0].x, y0 = q[0].y, y1 = q[0].y;
        for (const auto& p : q) {
            if (!std::isfinite(p.x + p.y)) return false;
            x0 = std::min(x0, p.x), x1 = std::max(x1, p.x), y0 = std::min(y0, p.y), y1 = std::max(y1, p.y);
        }
        if (!(x1 - x0 < kMaxSide && y1 - y0 < kMaxSide)) return false;
        // convex, turning one way: then nonzero and even-odd agree, and inside is on one side of every edge
        float turn = 0;
        for (int i = 0; i < 4; ++i) {
            const auto &u = q[i], &v = q[(i + 1) & 3], &w = q[(i + 2) & 3];
            const float t = (v.x - u.x) * (w.y - v.y) - (v.y - u.y) * (w.x - v.x);
            if (t == 0) return false;
            if (turn != 0 && (t > 0) != (turn > 0)) return false;
            turn = t;
        }
        if (y1 <= float(b.Y0_) || y0 >= float(b.Y1_) || x1 <= 0.f || x0 >= float(b.W_)) return true;
        const float sg = turn > 0 ? 1.f : -1.f;
        s.area += 0.5 * std::fabs(double((q[2].x - q[0].x) * (q[3].y - q[1].y) - (q[3].x - q[1].x) * (q[2].y - q[0].y)));
        eachSample(b, s, x0, y0, x1, y1, [&](float x, float y) {
            for (int i = 0; i < 4; ++i) {
                const auto &u = q[i], &v = q[(i + 1) & 3];
                if (sg * ((v.x - u.x) * (y - u.y) - (v.y - u.y) * (x - u.x)) < 0) return false;
            }
            return true;
        });
        return true;
    }

    // The run's colour on the samples it covers, inside the clip.
    template <class B>
    static void composite(B& b, const Look& l, Scratch& s) {
        const auto& clip = b.clips_.back();
        const uint8_t* const clipCov = clip.mask >= 0 ? b.pool_[size_t(clip.mask)].px.data() : nullptr;
        const uint64_t* const clipSmp = clip.mask >= 0 ? b.pool_[size_t(clip.mask)].smp.data() : nullptr;
        std::sort(s.touched.begin(), s.touched.end());  // the pixels in order: the result does not hang on the marks'
        for (uint32_t p : s.touched) {
            uint64_t mk = s.bits[p];
            s.bits[p] = 0;
            const int r = int(p / uint32_t(b.W_)), x = int(p % uint32_t(b.W_));
            const int y = b.Y0_ + r;
            if (y < clip.y0 || y >= clip.y1 || x < clip.x0 || x >= clip.x1) continue;
            if (clipCov) {
                const uint8_t mv = clipCov[p];
                if (!mv) continue;
                if (mv != 255) mk &= clipSmp[p];
            }
            if (!mk) continue;
            const float cv = float(std::popcount(mk)) * (1.f / 64.f);
            b.sharedPut(r, x, cv, &mk, l.color, l.alpha);
        }
    }
};

}  // namespace leyenda::fastpath
