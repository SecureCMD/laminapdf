// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for runs of small filled polygons, each with its own colour (kFastScanRuns), the drawing half: paths of
// one subpath of straight lines, filled, with nothing but fill colours between them. The interpreter sets the
// colours and draws the first polygon; the others take its paint with the colour in force, and only their points
// and boxes are worked out, with the interpreter's own arithmetic, so the display list is the same. Whatever does
// not fit exactly ends the run.
#pragma once
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "content/parlex.h"
#include "displaylist/display_list.h"
#include "fastpath/fast_shape_run.h"

namespace leyenda::fastpath {

class FillRun {
    using Chunk = ParallelLexer::Chunk;
    using Group = ParallelLexer::Group;
    static constexpr uint32_t kPoints = 16;   // of one polygon, at most
    static constexpr uint32_t kBatch = 32;    // polygons worked out before they go to the list
    static constexpr uint32_t op(char a, char b = 0, char c = 0) {
        return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16;
    }
    static bool colour(uint32_t k) {
        return k == op('r', 'g') || k == op('g') || k == op('k') || k == op('c', 's') || k == op('s', 'c') ||
               k == op('s', 'c', 'n');
    }
    static bool point(const Chunk& ch, const Group& g, uint32_t name) {
        return g.op == name && g.tn == 2 && !g.syntax && ch.kinds[g.t0] == 0 && ch.kinds[g.t0 + 1] == 0;
    }
    // The polygon from group i on: how many groups it takes with its painting (0: not one).
    static uint32_t polygon(const Chunk& ch, uint32_t i, uint32_t end, uint32_t& np, bool& closed, bool& evenOdd) {
        const Group* const g = ch.groups.data();
        const uint32_t from = i;
        if (!point(ch, g[i], op('m'))) return 0;
        for (np = 1, ++i; i < end && np < kPoints && point(ch, g[i], op('l')); ++i) ++np;
        if (np < 2) return 0;
        closed = i < end && g[i].op == op('h') && !g[i].tn && !g[i].syntax;
        if (closed) ++i;
        if (i >= end || g[i].tn || g[i].syntax) return 0;
        evenOdd = g[i].op == op('f', '*');
        if (!evenOdd && g[i].op != op('f') && g[i].op != op('F')) return 0;
        return i + 1 - from;
    }

public:
    // Draws the polygons from group i on, with their colours; returns how many groups they take (0: the interpreter
    // goes on with group i as usual). I: the interpreter, on a segment's thread; C: its context.
    template <class I, class C>
    static uint32_t draw(I& in, C& c, const Chunk& ch, uint32_t i, uint32_t end) {
        const Group* const g = ch.groups.data();
        if (g[i].op != op('m') && !colour(g[i].op)) return 0;
        if (!c.verbs.empty() || !c.pts.empty() || c.contPath || c.clipPending || c.uncolored) return 0;
        uint32_t np = 0;
        bool closed = false, evenOdd = false;
        {
            uint32_t k = i;
            while (k < end && k < i + 3 && colour(g[k].op)) ++k;
            if (k >= end || !polygon(ch, k, end, np, closed, evenOdd)) return 0;
        }
        const uint32_t from = i;
        DL& dl = in.out_.dls[c.dl];
        const auto m = c.gs.ctm;
        const auto plain = [&c] { return I::scanFillComps(c) && !c.gs.fillPattern && !c.gs.paint.fillShade; };
        Paint paint;
        bool known = false;   // 'paint' is what a fill gives in this state, but for its colour
        bool looked = false;  // 'index' is the paint of the colour in force
        uint32_t index = 0;
        Cmd cmds[kBatch];
        uint8_t verbs[kBatch * (kPoints + 1)];
        float pts[kBatch * kPoints * 2];
        uint32_t n = 0, nv = 0, nq = 0, groups = 0;
        uint64_t lines = 0;
        const auto flush = [&] {
            if (!n) return;
            dl.verbs.insert(dl.verbs.end(), verbs, verbs + nv);
            dl.pts.insert(dl.pts.end(), pts, pts + 2 * nq);
            dl.cmds.insert(dl.cmds.end(), cmds, cmds + n);
            in.out_.st.paths += n;
            in.out_.st.fillRuns += n;
            in.out_.st.segments += lines;
            in.out_.st.ops += groups;
            const uint32_t tick = in.cancelTick_;
            in.cancelTick_ += groups;
            if ((tick >> 10) != (in.cancelTick_ >> 10) && in.poll(ch.endOf(g[i - 1]))) in.cancelled_ = true;
            n = nv = nq = groups = 0;
            lines = 0;
        };
        while (i < end && !in.abort_ && !in.cancelled_) {
            if (colour(g[i].op)) {
                in.replay(c, ch, g[i++]);
                looked = false;
                continue;
            }
            const uint32_t took = polygon(ch, i, end, np, closed, evenOdd);
            if (!took || !plain()) break;
            if (!known) {  // drawn by the interpreter, and its paint kept
                const size_t before = dl.cmds.size();
                for (uint32_t k = 0; k < took && !in.abort_ && !in.cancelled_; ++k) in.replay(c, ch, g[i + k]);
                i += took;
                if (in.abort_ || in.cancelled_ || dl.cmds.size() != before + 1 || dl.cmds.back().op != Op::Path ||
                    (dl.cmds.back().flags & ~kEvenOdd) != kFill)
                    break;
                paint = in.out_.paints[dl.cmds.back().paint];
                known = true;
                continue;
            }
            float* const q = pts + 2 * nq;
            float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
            bool finite = true;
            for (uint32_t k = 0; k < np; ++k) {
                const auto* t = &ch.toks[g[i + k].t0];
                const float x = float(m.a * t[0].n + m.c * t[1].n + m.e), y = float(m.b * t[0].n + m.d * t[1].n + m.f);
                q[2 * k] = x;
                q[2 * k + 1] = y;
                finite = finite && std::isfinite(x) && std::isfinite(y);
                x0 = std::min(x0, x), x1 = std::max(x1, x);
                y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
            uint8_t* const v = verbs + nv;
            const uint32_t count = np + closed;
            v[0] = uint8_t(Verb::Move);
            for (uint32_t k = 1; k < np; ++k) v[k] = uint8_t(Verb::Line);
            if (closed) v[np] = uint8_t(Verb::Close);
            if (!looked) {
                paint.fill = c.gs.paint.fill;
                index = in.paintIndex(paint);
                in.notePaint(c.gs, true, false);
                looked = true;
            }
            // Never kOpposite: that takes subpaths that wind both ways, and this is only one.
            const uint8_t flags = uint8_t(kFill | (evenOdd ? kEvenOdd : 0));
            Cmd& cmd = cmds[n];
            cmd = Cmd{Op::Path, flags, c.ocg, index, uint32_t(dl.verbs.size()) + nv, count, uint32_t(dl.pts.size() / 2) + nq, {}};
            if (!finite || !ShapeRun::box(dl, cmd, x0, y0, x1, y1)) break;
            const auto* first = &ch.toks[g[i].t0];
            const auto* last = closed ? first : &ch.toks[g[i + np - 1].t0];
            c.sx = first[0].n, c.sy = first[1].n;
            c.cx = last[0].n, c.cy = last[1].n;
            lines += np - 1;
            groups += took;
            nv += count;
            nq += np;
            ++n;
            i += took;
            if (n == kBatch) flush();
        }
        flush();
        return i - from;
    }
};

}  // namespace leyenda::fastpath
