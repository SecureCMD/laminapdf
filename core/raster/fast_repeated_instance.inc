// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Band rasterizer fast path for repeated instances, included inside the band class of raster.cpp: forms drawn
// again just as the one before them, skipped once a pass leaves the band as it was. The output is the general
// path's, byte for byte.
    // The commands of a form. A form drawn again just as the one before it (forms that each draw the next ten
    // times) is a function of the pixels it draws on: once a pass leaves them as they were, every further pass
    // does too, and the repeats left are skipped. Only where the pixels of the band or layer (with a group's own
    // alpha and shape, and the regions of shared edges) are all the state a pass reads and writes: not in a
    // pattern cell or a texture. Repeats nested this way cost a few passes per level, not ten to the power.
    bool sameInstance(const Cmd& a, const Cmd& b) const {
        if (a.op != Op::Instance || b.op != Op::Instance || a.flags != b.flags || a.ocg != b.ocg || a.a != b.a || a.b != b.b ||
            !std::equal(a.bb, a.bb + 4, b.bb))
            return false;
        if (a.paint == b.paint) return true;
        // each instance of a group has its own entry: the same group if they say the same
        const size_t ng = (a.flags & kGroup) ? (*groups_).size() : 0;
        if (a.paint == 0 || b.paint == 0 || a.paint > ng || b.paint > ng) return false;
        const GroupInfo &p = (*groups_)[a.paint - 1], &q = (*groups_)[b.paint - 1];
        return p.alpha == q.alpha && p.blend == q.blend && p.isolated == q.isolated && p.knockout == q.knockout;
    }
    void drawRepeats(const DL& sub, const Mat& M, float sc, int depth) {
        const size_t n = sub.cmds.size();
        std::vector<uint32_t> before;
        std::vector<uint8_t> beforeA, beforeS;  // a group's alpha and shape
        std::vector<std::pair<size_t, Regions>> beforeR;  // the pixels with regions, and theirs
        auto regionsIn = [&](int x0, int x1, int y0, int y1, std::vector<std::pair<size_t, Regions>>& out) {
            out.clear();
            if (regionOf_.empty()) return;
            for (int y = y0; y < y1; ++y) {
                if (rowRegions_[size_t(y - Y0_)] == 0) continue;
                for (int x = x0; x < x1; ++x) {
                    const size_t pi = size_t(y - Y0_) * size_t(W_) + size_t(x);
                    const int32_t gi = regionOf_[pi];
                    if (gi < 0) continue;
                    Regions g{};  // the regions in use only, so that equal ones compare equal
                    const Regions& G = regions_[size_t(gi)];
                    g.last = G.last;
                    g.n = G.n;
                    std::copy(G.g, G.g + G.n, g.g);
                    out.emplace_back(pi, g);
                }
            }
        };
        std::vector<std::pair<size_t, Regions>> afterR;
        for (size_t i = 0; i < n; ++i) {
            const Cmd& c = sub.cmds[i];
            const bool repeated = i + 1 < n && sameInstance(c, sub.cmds[i + 1]);
            if (!repeated || tileDepth_ != 0 || avgMode_ || maskOut_) {
                cmd(sub, c, M, sc, depth, true);
                continue;
            }
            flushTiny();  // before the pixels are kept to compare
            // the rows and columns the form may change: its box and a margin, or the whole band
            int x0 = 0, x1 = W_, y0 = Y0_, y1 = Y1_;
            if (validBox(sub.box(c))) {
                const DevBox b = xfBox(M, sub.box(c));
                x0 = std::max(0, int(std::floor(std::max(b.x0, -1e9f))) - 2);
                x1 = std::min(W_, int(std::ceil(std::min(b.x1, 1e9f))) + 2);
                y0 = std::max(Y0_, int(std::floor(std::max(b.y0, -1e9f))) - 2);
                y1 = std::min(Y1_, int(std::ceil(std::min(b.y1, 1e9f))) + 2);
            }
            if (x0 >= x1 || y0 >= y1) {
                cmd(sub, c, M, sc, depth, true);
                continue;
            }
            const size_t w = size_t(x1 - x0), h = size_t(y1 - y0);
            uint8_t* const ag = grp_ ? grp_->ag : nullptr;
            uint8_t* const sh = grp_ ? grp_->sh : nullptr;
            before.resize(w * h);
            beforeA.resize(ag ? w * h : 0);
            beforeS.resize(sh ? w * h : 0);
            for (int y = y0; y < y1; ++y) {
                const size_t o = size_t(y - y0) * w, l = size_t(y - Y0_) * size_t(W_) + size_t(x0);
                std::memcpy(&before[o], rowAt(y) + x0, w * 4);
                if (ag) std::memcpy(&beforeA[o], ag + l, w);
                if (sh) std::memcpy(&beforeS[o], sh + l, w);
            }
            const bool kept = !regionOf_.empty();  // regions of shared edges in this band
            if (kept) regionsIn(x0, x1, y0, y1, beforeR);
            cmd(sub, c, M, sc, depth, true);
            bool same = true;
            for (int y = y0; y < y1 && same; ++y) {
                const size_t o = size_t(y - y0) * w, l = size_t(y - Y0_) * size_t(W_) + size_t(x0);
                same = !std::memcmp(&before[o], rowAt(y) + x0, w * 4) && (!ag || !std::memcmp(&beforeA[o], ag + l, w)) &&
                       (!sh || !std::memcmp(&beforeS[o], sh + l, w));
            }
            if (same && kept) {
                regionsIn(x0, x1, y0, y1, afterR);
                same = afterR.size() == beforeR.size();
                for (size_t k = 0; k < afterR.size() && same; ++k)
                    same = afterR[k].first == beforeR[k].first &&
                           !std::memcmp(&afterR[k].second, &beforeR[k].second, sizeof(Regions));
            }
            if (same)
                while (i + 1 < n && sameInstance(c, sub.cmds[i + 1])) ++i;
        }
    }
