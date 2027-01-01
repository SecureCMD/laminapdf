// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for the page thread's scan of very large contents (kFastScanRuns). That thread follows the state the
// contents leave, operator by operator, to know in which state each segment starts. Most of such contents are
// paths, their painting, their fill colours and labels: paths and text leave nothing in the state, and of the
// colours and font sizes set one after another only the last ones do. A run of them is read here in one loop, and
// the last colour and font operators are then scanned as usual.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>

#include "content/parlex.h"

namespace leyenda::fastpath {

class ScanRun {
    using Chunk = ParallelLexer::Chunk;
    using Group = ParallelLexer::Group;
    static constexpr uint32_t op(char a, char b = 0) { return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8; }

    static bool numbers(const Chunk& ch, const Group& g, uint32_t n) {
        if (g.tn != n) return false;
        for (uint32_t k = 0; k < n; ++k)
            if (ch.kinds[g.t0 + k] != 0) return false;
        return true;
    }
    static bool named(const Chunk& ch, uint32_t tok, const char* name, size_t n) {
        const auto t = ch.toks[tok];
        return ParallelLexer::lenOf(t) == n && std::memcmp(ch.data.data() + ParallelLexer::offOf(t), name, n) == 0;
    }
    // The components of the device space a cs names (0: another space).
    static uint32_t deviceComps(const Chunk& ch, const Group& g) {
        if (g.tn != 1 || ch.kinds[g.t0] != 1) return 0;
        if (named(ch, g.t0, "DeviceRGB", 9)) return 3;
        if (named(ch, g.t0, "DeviceGray", 10)) return 1;
        if (named(ch, g.t0, "DeviceCMYK", 10)) return 4;
        return 0;
    }

public:
    // Scans the groups from i on, at most 'most' of them and up to the first that is not of these kinds or ends at
    // or past the chunk's own part; returns how many (0: scan group i as usual). I: the interpreter, in scan
    // mode; C: its context.
    template <class I, class C>
    static uint32_t scan(I& in, C& c, const Chunk& ch, size_t i, uint32_t most) {
        if (c.clipPending || c.uncolored) return 0;
        const Group* const g = ch.groups.data();
        const size_t end = std::min(ch.groups.size(), i + size_t(most));
        const Group *move = nullptr, *path = nullptr, *space = nullptr, *colour = nullptr, *size = nullptr;
        bool open = c.scanPath, inText = c.inText;
        uint64_t pathOps = in.pathOps_;
        // The components of the fill space in force; 0 while not looked at, kOther when colours are left alone.
        constexpr uint32_t kOther = 99;
        uint32_t comps = 0;
        const auto fill = [&]() -> uint32_t {
            if (comps == 0) comps = uint32_t(in.scanFillComps(c));
            if (comps == 0) comps = kOther;
            return comps;
        };
        int text = -1;  // whether text shown is the segment's: the font and mode do not change in a run
        size_t k = i;
        for (; k < end; ++k) {
            const Group& q = g[k];
            if (q.end >= ch.mainLen) break;
            bool ok = true;
            switch (q.op) {
                case op('m'): case op('r', 'e'):
                    move = &q;
                    [[fallthrough]];
                case op('l'): case op('c'): case op('v'): case op('y'):
                    open = true;
                    path = &q;
                    break;
                case op('h'):
                    if (open) path = &q;
                    break;
                case op('S'): case op('s'): case op('f'): case op('F'): case op('f', '*'): case op('B'): case op('B', '*'):
                case op('b'): case op('b', '*'): case op('n'):
                    open = false;
                    break;
                case op('r', 'g'): case op('g'): case op('k'): {
                    const uint32_t n = q.op == op('g') ? 1 : q.op == op('k') ? 4 : 3;
                    ok = in.scanDevice(c) && numbers(ch, q, n);
                    if (ok) space = &q, colour = nullptr, comps = n;
                    break;
                }
                case op('c', 's'): {
                    const uint32_t n = deviceComps(ch, q);
                    ok = n && in.scanDevice(c);
                    if (ok) space = &q, colour = nullptr, comps = n;
                    break;
                }
                case op('s', 'c'):
                case uint32_t('s') | uint32_t('c') << 8 | uint32_t('n') << 16:
                    ok = in.scanDevice(c) && fill() != kOther && numbers(ch, q, fill());
                    if (ok) colour = &q;
                    break;
                case op('B', 'T'):  // not one whose text object the page's thread runs (see Interp::step)
                    ok = !in.knockBTAt(c, ch.endOf(q));
                    if (ok) inText = true;
                    break;
                case op('E', 'T'): inText = false; break;
                case op('T', 'd'): case op('T', 'm'): case op('T', '*'): break;
                case op('T', 'j'): case op('T', 'J'): case op('\''):
                    if (text < 0) text = in.scanText(c);
                    ok = text > 0;
                    break;
                case op('T', 'f'): {  // the same font again, in any size
                    const auto t = q.tn == 2 ? ch.toks[q.t0] : ParallelLexer::Tok{};
                    ok = q.tn == 2 && ch.kinds[q.t0] == 1 && ch.kinds[q.t0 + 1] == 0 &&
                         in.scanSameFont(c, ch.data.data() + ParallelLexer::offOf(t), ParallelLexer::lenOf(t));
                    if (ok) size = &q;
                    break;
                }
                default: ok = false; break;
            }
            if (!ok) break;
            pathOps = open ? pathOps + 1 : 0;
        }
        const uint32_t n = uint32_t(k - i);
        if (n == 0) return 0;
        if (move) in.lastMoveCh_ = &ch, in.lastMoveG_ = move;
        if (path) in.lastPathCh_ = &ch, in.lastPathG_ = path;
        for (const Group* q : {space, colour, size})
            if (q) in.scanGroup(c, ch, *q);
        c.scanPath = open;
        c.inText = inText;
        in.pathOps_ = pathOps;
        in.out_.st.scanRuns += n;
        return n;
    }
};

}  // namespace leyenda::fastpath
