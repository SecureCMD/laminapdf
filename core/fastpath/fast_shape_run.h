// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for clouds of tiny shapes (kFastDotCloud), the reading half: contents that go on for long as paths of
// one subpath each (a line, a rectangle, a quadrilateral), painted one by one with nothing between them. The
// graphics state cannot change in such a run, so the interpreter draws the first shape of each kind of painting
// and the others take its paint and flags: only their points and boxes are worked out, with the interpreter's own
// arithmetic, so the display list is the same. Whatever does not fit exactly ends the run.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "content/parlex.h"
#include "displaylist/display_list.h"

namespace leyenda::fastpath {

class FillRun;

class ShapeRun {
    friend class FillRun;
    using Chunk = ParallelLexer::Chunk;
    using Group = ParallelLexer::Group;
    static constexpr uint32_t op(char a, char b = 0) { return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8; }

    // What painting with one operator gives in the state of the run.
    struct Look {
        bool known = false;
        uint8_t flags = 0;
        uint32_t paint = 0;
        float grow = 0;  // of the box, on every side
    };
    // A shape read from the groups: its points as written (a rectangle's, worked out).
    struct Shape {
        uint32_t groups = 0;
        int look = 0;  // 0 S, 1 f, 2 f*
        uint8_t nv = 0, np = 0;
        bool closed = false;
        double p[8];
    };

    static bool numbers(const Chunk& ch, const Group& g, uint32_t name, uint32_t n) {
        if (g.op != name || g.tn != n || g.syntax) return false;
        for (uint32_t k = 0; k < n; ++k)
            if (ch.kinds[g.t0 + k] != 0) return false;
        return true;
    }

    static bool read(const Chunk& ch, uint32_t i, uint32_t end, Shape& s) {
        const Group* const g = ch.groups.data();
        const uint32_t from = i;
        s.closed = false;
        if (numbers(ch, g[i], op('r', 'e'), 4)) {
            const auto* t = &ch.toks[g[i].t0];
            const double x = t[0].n, y = t[1].n, w = t[2].n, h = t[3].n;
            const double p[8] = {x, y, x + w, y, x + w, y + h, x, y + h};
            std::copy(p, p + 8, s.p);
            s.np = 4;
            s.closed = true;
            ++i;
        } else {
            if (!numbers(ch, g[i], op('m'), 2)) return false;
            s.p[0] = ch.toks[g[i].t0].n;
            s.p[1] = ch.toks[g[i].t0 + 1].n;
            s.np = 1;
            for (++i; i < end && s.np < 4 && numbers(ch, g[i], op('l'), 2); ++i, ++s.np) {
                s.p[2 * s.np] = ch.toks[g[i].t0].n;
                s.p[2 * s.np + 1] = ch.toks[g[i].t0 + 1].n;
            }
            if (s.np < 2) return false;
            if (i < end && numbers(ch, g[i], op('h'), 0)) {
                s.closed = true;
                ++i;
            }
        }
        if (i >= end || g[i].tn || g[i].syntax) return false;
        switch (g[i].op) {
            case op('S'): s.look = 0; break;
            case op('f'): case op('F'): s.look = 1; break;
            case op('f', '*'): s.look = 2; break;
            default: return false;
        }
        s.nv = uint8_t(s.np + s.closed);
        s.groups = i + 1 - from;
        return true;
    }

    // DL::setBox for a box well inside the range of its steps (false: not so).
    static bool box(const DL& dl, Cmd& c, float x0, float y0, float x1, float y1) {
        const double fs = dl.fs;
        const double t[4] = {(double(x0) - dl.fcx) / fs, (double(y0) - dl.fcy) / fs, (double(x1) - dl.fcx) / fs,
                             (double(y1) - dl.fcy) / fs};
        for (double v : t)
            if (!(v > -32000.0 && v < 32000.0)) return false;
        const auto floorOf = [](double v) { const int k = int(v); return k - (double(k) > v); };
        const auto ceilOf = [](double v) { const int k = int(v); return k + (double(k) < v); };
        c.bb[0] = int16_t(floorOf(t[0]) - 1);
        c.bb[1] = int16_t(floorOf(t[1]) - 1);
        c.bb[2] = int16_t(ceilOf(t[2]) + 1);
        c.bb[3] = int16_t(ceilOf(t[3]) + 1);
        dl.ext[0] = std::min(dl.ext[0], x0);
        dl.ext[1] = std::min(dl.ext[1], y0);
        dl.ext[2] = std::max(dl.ext[2], x1);
        dl.ext[3] = std::max(dl.ext[3], y1);
        return true;
    }

public:
    // Draws the shapes from group i on, up to the first group that is not one; returns how many groups they take
    // (0: the interpreter goes on with group i as usual). I: the interpreter, C: its context.
    template <class I, class C>
    static uint32_t draw(I& in, C& c, const Chunk& ch, uint32_t i, uint32_t end) {
        const uint32_t first = ch.groups[i].op;
        if (first != op('m') && first != op('r', 'e')) return 0;
        if (!c.verbs.empty() || !c.pts.empty() || c.contPath || c.clipPending) return 0;
        Shape s, next;
        if (!read(ch, i, end, s) || i + s.groups >= end || !read(ch, i + s.groups, end, next)) return 0;  // two at least
        const uint32_t from = i;
        DL& dl = in.out_.dls[c.dl];
        const auto m = c.gs.ctm;
        Look looks[3];
        constexpr uint32_t kBatch = 64;  // shapes worked out before they go to the list
        while (i < end) {
            Cmd cmds[kBatch];
            uint8_t verbs[kBatch * 5];
            float pts[kBatch * 8];
            uint32_t n = 0, nv = 0, np = 0, groups = 0;
            uint64_t lines = 0;
            const uint32_t v0 = uint32_t(dl.verbs.size()), p0 = uint32_t(dl.pts.size() / 2);
            bool more = true, learn = false;
            while (n < kBatch) {
                if (i + groups >= end || !read(ch, i + groups, end, s)) {
                    more = false;
                    break;
                }
                const Look& l = looks[s.look];
                if (!l.known) {
                    learn = true;
                    break;
                }
                float* const q = pts + 2 * np;
                for (int k = 0; k < s.np; ++k) {
                    q[2 * k] = float(m.a * s.p[2 * k] + m.c * s.p[2 * k + 1] + m.e);
                    q[2 * k + 1] = float(m.b * s.p[2 * k] + m.d * s.p[2 * k + 1] + m.f);
                }
                float x0 = q[0], y0 = q[1], x1 = x0, y1 = y0;
                bool finite = std::isfinite(x0) && std::isfinite(y0);
                for (int k = 1; k < s.np; ++k) {
                    const float x = q[2 * k], y = q[2 * k + 1];
                    finite = finite && std::isfinite(x) && std::isfinite(y);
                    x0 = std::min(x0, x), x1 = std::max(x1, x);
                    y0 = std::min(y0, y), y1 = std::max(y1, y);
                }
                Cmd& cmd = cmds[n];
                cmd = Cmd{Op::Path, l.flags, c.ocg, l.paint, v0 + nv, s.nv, p0 + np, {}};
                if (!finite || !box(dl, cmd, x0 - l.grow, y0 - l.grow, x1 + l.grow, y1 + l.grow)) {
                    more = false;
                    break;
                }
                verbs[nv] = uint8_t(Verb::Move);
                for (int k = 1; k < s.np; ++k) verbs[nv + uint32_t(k)] = uint8_t(Verb::Line);
                if (s.closed) verbs[nv + s.np] = uint8_t(Verb::Close);
                c.sx = s.p[0], c.sy = s.p[1];
                c.cx = s.closed ? c.sx : s.p[2 * s.np - 2];
                c.cy = s.closed ? c.sy : s.p[2 * s.np - 1];
                lines += uint64_t(s.np - 1);
                groups += s.groups;
                nv += s.nv;
                np += s.np;
                ++n;
            }
            if (n) {
                dl.verbs.insert(dl.verbs.end(), verbs, verbs + nv);
                dl.pts.insert(dl.pts.end(), pts, pts + 2 * np);
                dl.cmds.insert(dl.cmds.end(), cmds, cmds + n);
                in.out_.st.paths += n;
                in.out_.st.tinyShapes += n;
                in.out_.st.segments += lines;
                in.out_.st.ops += groups;
                i += groups;
                const uint32_t tick = in.cancelTick_;
                in.cancelTick_ += groups;
                if ((tick >> 10) != (in.cancelTick_ >> 10) && in.poll(ch.endOf(ch.groups[i - 1]))) in.cancelled_ = true;
                if (in.cancelled_) break;
            }
            if (learn) {
                // Drawn by the interpreter, and its paint and flags kept.
                const size_t before = dl.cmds.size();
                for (uint32_t k = 0; k < s.groups && !in.abort_ && !in.cancelled_; ++k) in.replay(c, ch, ch.groups[i + k]);
                i += s.groups;
                if (in.abort_ || in.cancelled_ || dl.cmds.size() != before + 1 || !learnFrom(in, c, dl.cmds.back(), looks[s.look]))
                    break;
            }
            if (!more) break;
        }
        return i - from;
    }

private:
    template <class I, class C>
    static bool learnFrom(const I& in, const C& c, const Cmd& cmd, Look& l) {
        if (cmd.op != Op::Path) return false;
        const Paint& p = in.out_.paints[cmd.paint];
        l.paint = cmd.paint;
        l.flags = cmd.flags;
        l.grow = 0.f;
        if (cmd.flags & kStroke) {
            if ((p.join == 0 && p.miter > 100.f) || !std::isfinite(p.width)) return false;  // depends on the corners
            l.grow = std::max(p.width, 0.f) * 0.5f * strokeReach(p, 0.f);
            double longest;
            if (p.pen && I::anisotropic(c.gs.ctm, &longest)) l.grow *= float(longest / c.gs.ctm.scale());
        }
        l.known = true;
        return true;
    }
};

}  // namespace leyenda::fastpath
