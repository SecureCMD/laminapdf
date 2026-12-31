// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for chains of nested clips (kFastClipChain): runs of clips that only narrow, each followed by fills of
// one opaque colour over what is still open. Drawn the general way, every fill writes every pixel left open: the
// whole page once per clip. Here the pixels a fill covers whole where the clip is whole are kept per band row as a
// pending span that holds the fill's colour in fact but not yet in memory; a later fill that covers them again
// only changes that colour. They are written when a fill leaves them out, before anything else is drawn on them,
// and at the end of the run. The pixels around them (the edges of the clip and of the fill) are drawn the general
// way, so the result is the general path's, byte for byte.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda::fastpath {

// Detector. bin[k] is the band's command list entry at which a run may start. Returns the index one past the end
// of a clip chain starting there (clip pushes without soft masks and plain fills of one opaque colour in Normal
// blend, at least kClipChainMinSteps of each, nothing else between them), or k when there is none. Reads each
// command of the run once, and stops at the first that does not fit.
inline constexpr size_t kClipChainMinSteps = 8;
size_t clipChainEnd(const PageDL& pd, const std::vector<uint32_t>& bin, size_t k, size_t* stop);

// Whether c is a fill a clip chain is made of: a fill alone (no stroke) of one opaque colour, Normal blend.
bool chainFill(const PageDL& pd, const Cmd& c);

// Pending spans, one per band row: pixels x0..x1-1 of the row hold colour c (written as it is, alpha included).
class PendingSpans {
public:
    void reset(int rows) {
        if (rows_.size() < size_t(rows)) rows_.resize(size_t(rows));
        any_ = false;
    }
    bool any() const { return any_; }

    // Writes every pending span through put(row, x0, x1, colour) and forgets them.
    template <class Put>
    void flush(Put&& put) {
        if (!any_) return;
        for (int r = r0_; r < r1_; ++r) flushRow(r, put);
        any_ = false;
    }
    // Pixels x0..x1-1 of row r are about to be drawn: a pending span there is written first.
    template <class Put>
    void touch(int r, int x0, int x1, Put&& put) {
        if (!any_) return;
        const Span& q = rows_[size_t(r)];
        if (q.x0 < q.x1 && x0 < q.x1 && q.x0 < x1) flushRow(r, put);
    }
    // A fill of colour c covers pixels k0..k1-1 of row r whole where the clip is whole: they become its pending
    // span. What was pending outside them keeps its colour and is written now.
    template <class Put>
    void take(int r, int k0, int k1, uint32_t c, Put&& put) {
        Span& q = rows_[size_t(r)];
        if (q.x0 < q.x1) {
            if (q.x0 < k0) put(r, q.x0, std::min(q.x1, k0), q.c);
            if (k1 < q.x1) put(r, std::max(q.x0, k1), q.x1, q.c);
        }
        q = Span{k0, k1, c};
        if (!any_) r0_ = r, r1_ = r + 1;
        r0_ = std::min(r0_, r), r1_ = std::max(r1_, r + 1);
        any_ = true;
    }
    // The pending span of row r (empty: x0 == x1).
    int x0(int r) const { return rows_[size_t(r)].x0; }
    int x1(int r) const { return rows_[size_t(r)].x1; }

private:
    struct Span {
        int x0 = 0, x1 = 0;
        uint32_t c = 0;
    };
    template <class Put>
    void flushRow(int r, Put& put) {
        Span& q = rows_[size_t(r)];
        if (q.x0 < q.x1) put(r, q.x0, q.x1, q.c);
        q.x0 = q.x1 = 0;
    }
    std::vector<Span> rows_;
    bool any_ = false;
    int r0_ = 0, r1_ = 0;  // rows that may hold a span
};

}  // namespace leyenda::fastpath
