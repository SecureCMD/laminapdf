// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Display-list compaction (see DL in display_list.h).
//
// Path encoding at DL::geom[Cmd.a]:
//   plain:   [verb runs][points]
//   chunked: (Cmd.flags & kChunked) [u32 ng][ng x GroupDir][group 0: verb runs, points][group 1] ...
// verb runs: byte = verb << 6 | (count - 1).
// points: one control byte per 2 points (2 bits per coordinate: 0 = zero delta, 1/2/4 bytes), then the
//   little-endian zigzag deltas in quanta. The delta chain starts at the DL origin (gox, goy) for each path
//   and each group. The buffer is padded so 4-byte loads never overrun.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <memory>

#include "displaylist/display_list.h"

namespace lamina {

namespace {

struct GroupDir {
    uint32_t off, nv, np;  // byte offset from the path start; verb and point counts
    float bb[4];           // DL-space bbox, expanded by one quantum
};
constexpr uint32_t kGroupPts = 256;  // target points per group

inline uint32_t zig32(int64_t v) { int32_t t = int32_t(v); return uint32_t((t << 1) ^ (t >> 31)); }
inline uint8_t lenClass(uint32_t z) { return uint8_t((z != 0) + (z > 0xffu) + (z > 0xffffu)); }
inline uint32_t pointsOf(Verb v) { return v == Verb::Cubic ? 3 : v == Verb::Close ? 0 : 1; }

void encodeRun(std::vector<uint8_t>& g, const uint8_t* v, uint32_t nv, const float* pt, uint32_t np, float q,
               int32_t ox, int32_t oy) {
    // encode into an uninitialized scratch buffer (worst case), then append only the bytes produced
    thread_local std::unique_ptr<uint8_t[]> buf;
    thread_local size_t bufCap = 0;
    size_t need = nv + size_t(np) * 8 + np / 2 + 8;
    if (need > bufCap) { bufCap = std::max(need, bufCap * 2); buf.reset(new uint8_t[bufCap]); }
    uint8_t* const o0 = buf.get();
    uint8_t* o = o0;
    for (uint32_t k = 0; k < nv;) {
        uint8_t vb = v[k];
        uint32_t n = 1;
        while (k + n < nv && v[k + n] == vb && n < 64) ++n;
        *o++ = uint8_t(vb << 6 | (n - 1));
        k += n;
    }
    static constexpr uint8_t kLen[4] = {0, 1, 2, 4};
    const double iq = 1.0 / q;
    int32_t px = ox, py = oy;
    uint8_t* ctrl = nullptr;
    for (uint32_t k = 0; k < np; ++k) {
        int32_t x = int32_t(std::lrint(double(pt[k * 2]) * iq)), y = int32_t(std::lrint(double(pt[k * 2 + 1]) * iq));
        uint32_t zx = zig32(int64_t(x) - px), zy = zig32(int64_t(y) - py);
        uint8_t lx = lenClass(zx), ly = lenClass(zy);
        if (!(k & 1)) { ctrl = o++; *ctrl = uint8_t(lx | ly << 2); }
        else *ctrl |= uint8_t((lx | ly << 2) << 4);
        memcpy(o, &zx, 4); o += kLen[lx];  // little-endian hosts (arm64, x86-64)
        memcpy(o, &zy, 4); o += kLen[ly];
        px = x; py = y;
    }
    g.insert(g.end(), o0, o);
}

void decodeRun(const DL& d, const uint8_t* p, uint32_t nv, uint32_t np, uint8_t* verbsOut, float* o) {
    for (uint32_t i = 0; i < nv;) {
        uint8_t r = *p++;
        uint32_t n = std::min<uint32_t>((r & 63) + 1, nv - i);
        uint8_t v = r >> 6;
        for (uint32_t j = 0; j < n; ++j) verbsOut[i + j] = v;  // runs are short: no memset call
        i += n;
    }
    static constexpr uint32_t kMask[4] = {0, 0xffu, 0xffffu, 0xffffffffu};
    static constexpr uint8_t kLen[4] = {0, 1, 2, 4};
    int64_t x = d.gox, y = d.goy;
    const double q = d.gq;
    const float qf = d.gq;
    const bool fx = d.gExactF;
    uint8_t ctrl = 0;
    for (uint32_t k = 0; k < np; ++k) {
        if (!(k & 1)) ctrl = *p++;
        else ctrl >>= 4;
        uint32_t lx = ctrl & 3, ly = (ctrl >> 2) & 3, w;
        memcpy(&w, p, 4);
        uint32_t zx = w & kMask[lx];
        p += kLen[lx];
        memcpy(&w, p, 4);
        uint32_t zy = w & kMask[ly];
        p += kLen[ly];
        x += int32_t(zx >> 1) ^ -int32_t(zx & 1);
        y += int32_t(zy >> 1) ^ -int32_t(zy & 1);
        if (fx) { o[k * 2] = float(x) * qf; o[k * 2 + 1] = float(y) * qf; }
        else { o[k * 2] = float(double(x) * q); o[k * 2 + 1] = float(double(y) * q); }
    }
}

}  // namespace

void decodePathInto(const DL& d, const Cmd& c, uint8_t* verbsOut, float* ptsOut) {
    const uint8_t* base = d.geom.data() + c.a;
    if (!(c.flags & kChunked)) return decodeRun(d, base, c.b, c.c, verbsOut, ptsOut);
    uint32_t ng;
    memcpy(&ng, base, 4);
    for (uint32_t i = 0; i < ng; ++i) {
        GroupDir g;
        memcpy(&g, base + 4 + size_t(i) * sizeof(GroupDir), sizeof g);
        decodeRun(d, base + g.off, g.nv, g.np, verbsOut, ptsOut);
        verbsOut += g.nv;
        ptsOut += size_t(g.np) * 2;
    }
}

PathData decodePath(const DL& d, const Cmd& c, PathScratch& s) {
    s.reserve(c.b, c.c);
    decodePathInto(d, c, s.verbs.get(), s.pts.get());
    return {s.verbs.get(), c.b, s.pts.get()};
}

PathData decodePathCulled(const DL& d, const Cmd& c, PathScratch& s, const Mat& M, const float view[4], float pad) {
    if (!(c.flags & kChunked)) return decodePath(d, c, s);
    const uint8_t* base = d.geom.data() + c.a;
    uint32_t ng;
    memcpy(&ng, base, 4);
    s.reserve(c.b, c.c);
    uint32_t nv = 0, np = 0;
    for (uint32_t i = 0; i < ng; ++i) {
        GroupDir g;
        memcpy(&g, base + 4 + size_t(i) * sizeof(GroupDir), sizeof g);
        // device bbox of the group (affine: transform the 4 corners)
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        for (int k = 0; k < 4; ++k) {
            double gx = g.bb[k & 1 ? 2 : 0], gy = g.bb[k & 2 ? 3 : 1];
            float tx = float(M.a * gx + M.c * gy + M.e), ty = float(M.b * gx + M.d * gy + M.f);
            x0 = std::min(x0, tx); x1 = std::max(x1, tx); y0 = std::min(y0, ty); y1 = std::max(y1, ty);
        }
        if (x1 + pad <= view[0] || x0 - pad >= view[2] || y1 + pad <= view[1] || y0 - pad >= view[3]) continue;
        decodeRun(d, base + g.off, g.nv, g.np, s.verbs.get() + nv, s.pts.get() + size_t(np) * 2);
        nv += g.nv;
        np += g.np;
    }
    return {s.verbs.get(), nv, s.pts.get()};
}

std::pair<size_t, size_t> compactDL(PageDL& pd) {
    size_t before = pd.bytes();
    size_t dedup = 0, chunked = 0;
    // Largest scale at which each DL is drawn (page DL = 1; forms via their Instance matrices).
    std::vector<double> scale(pd.dls.size(), 0);
    if (!scale.empty()) scale[0] = 1;
    for (size_t i = 0; i < pd.dls.size(); ++i) {
        if (scale[i] == 0) scale[i] = 1;  // unreferenced
        for (const Cmd& c : pd.dls[i].cmds)
            if (c.op == Op::Instance && c.b < pd.dls.size() && c.b > i)
                scale[c.b] = std::max(scale[c.b], scale[i] * std::max(1e-6, pd.dls[i].mats[c.a].scale()));
    }
    std::vector<uint32_t> subStart;  // per path: verb index, point index of each subpath start
    std::vector<uint32_t> subPt;
    for (size_t i = 0; i < pd.dls.size(); ++i) {
        DL& d = pd.dls[i];
        if (d.gq != 0) continue;
        // quantum: 1/256 page unit, as a power of two in this DL's units
        constexpr double qbase = 1.0 / 512;  // 1/512 page unit
        float q = float(std::ldexp(1.0, int(std::floor(std::log2(qbase / scale[i])))));
        // origin and range from the command bboxes (they bound every point; a pass over the points is
        // a serial min/max chain over tens of MB)
        float mx = 1e30f, my = 1e30f, ext = 0;
        for (const Cmd& c : d.cmds) {
            if ((c.op != Op::Path && c.op != Op::ClipPush) || c.bb[0] > c.bb[2]) continue;
            Box b = d.box(c);
            mx = std::min(mx, b[0]); my = std::min(my, b[1]);
            ext = std::max({ext, std::fabs(b[0]), std::fabs(b[1]), std::fabs(b[2]), std::fabs(b[3])});
        }
        // frame clamping: points may lie outside a clamped box; take the range from the points then
        for (const Cmd& c : d.cmds)
            if ((c.op == Op::Path || c.op == Op::ClipPush) && c.bb[0] <= c.bb[2] &&
                (c.bb[0] == -32768 || c.bb[1] == -32768 || c.bb[2] == 32767 || c.bb[3] == 32767)) {
                const float* pt = d.pts.data() + size_t(c.c) * 2;
                uint32_t n = 0;
                for (uint32_t k = 0; k < c.b; ++k) n += pointsOf(Verb(d.verbs[c.a + k]));
                for (uint32_t k = 0; k < n; ++k) {
                    mx = std::min(mx, pt[k * 2]); my = std::min(my, pt[k * 2 + 1]);
                    ext = std::max({ext, std::fabs(pt[k * 2]), std::fabs(pt[k * 2 + 1])});
                }
            }
        if (mx > 1e29f) { mx = 0; my = 0; }
        if (!(ext < 1e30f)) ext = 1e30f;
        while (ext / q > float(1 << 29)) q *= 2;  // deltas must fit int32
        int32_t ox = int32_t(std::floor(mx / q)), oy = int32_t(std::floor(my / q));
        std::vector<uint8_t> g;
        g.reserve(d.pts.size() * 3 / 2 + d.cmds.size() * 4);
        struct Seen { uint64_t h; uint32_t off, len, nv, used; };
        size_t tcap = 16;
        while (tcap < d.cmds.size() * 2) tcap <<= 1;
        std::vector<Seen> seen(tcap, Seen{0, 0, 0, 0, 0});  // open addressing, linear probing
        for (Cmd& c : d.cmds) {
            if (c.op != Op::Path && c.op != Op::ClipPush) continue;
            const uint8_t* v = d.verbs.data() + c.a;
            const float* pt = d.pts.data() + size_t(c.c) * 2;
            subStart.clear(); subPt.clear();
            uint32_t np = 0;
            for (uint32_t k = 0; k < c.b; ++k) {
                if (Verb(v[k]) == Verb::Move) { subStart.push_back(k); subPt.push_back(np); }
                np += pointsOf(Verb(v[k]));
            }
            size_t start = g.size();
            bool chunk = np >= 2 * kGroupPts && subStart.size() >= 2 && subStart[0] == 0;
            if (!chunk) {
                encodeRun(g, v, c.b, pt, np, q, ox, oy);
            } else {
                // groups of whole subpaths, ~kGroupPts points each (drawing order is usually spatially coherent)
                std::vector<std::pair<uint32_t, uint32_t>> bounds;  // subpath index ranges
                for (size_t s0 = 0; s0 < subStart.size();) {
                    size_t s1 = s0 + 1;
                    while (s1 < subStart.size() && subPt[s1] - subPt[s0] < kGroupPts) ++s1;
                    bounds.push_back({uint32_t(s0), uint32_t(s1)});
                    s0 = s1;
                }
                uint32_t ng = uint32_t(bounds.size());
                g.resize(start + 4 + size_t(ng) * sizeof(GroupDir));
                memcpy(&g[start], &ng, 4);
                for (uint32_t gi = 0; gi < ng; ++gi) {
                    uint32_t sa = bounds[gi].first, sb = bounds[gi].second;
                    uint32_t v0 = subStart[sa], v1 = sb < subStart.size() ? subStart[sb] : c.b;
                    uint32_t p0 = subPt[sa], p1 = sb < subStart.size() ? subPt[sb] : np;
                    GroupDir gd{uint32_t(g.size() - start), v1 - v0, p1 - p0, {1e30f, 1e30f, -1e30f, -1e30f}};
                    for (uint32_t k = p0; k < p1; ++k) {
                        gd.bb[0] = std::min(gd.bb[0], pt[k * 2]); gd.bb[2] = std::max(gd.bb[2], pt[k * 2]);
                        gd.bb[1] = std::min(gd.bb[1], pt[k * 2 + 1]); gd.bb[3] = std::max(gd.bb[3], pt[k * 2 + 1]);
                    }
                    gd.bb[0] -= q; gd.bb[1] -= q; gd.bb[2] += q; gd.bb[3] += q;
                    memcpy(&g[start + 4 + size_t(gi) * sizeof(GroupDir)], &gd, sizeof gd);
                    encodeRun(g, v + v0, v1 - v0, pt + size_t(p0) * 2, p1 - p0, q, ox, oy);
                }
                c.flags |= kChunked;
                chunked++;
            }
            // identical geometry (repeated clips, symbols drawn in place) shares one encoding
            uint64_t h = 0x9E3779B97F4A7C15ull ^ c.b ^ (uint64_t(chunk) << 40);
            {
                size_t k = start, e = g.size();
                for (; k + 8 <= e; k += 8) { uint64_t w; memcpy(&w, &g[k], 8); h = (h ^ w) * 0xff51afd7ed558ccdull; h ^= h >> 29; }
                for (; k < e; ++k) h = (h ^ g[k]) * 0x100000001b3ull;
            }
            uint32_t off = uint32_t(start), len = uint32_t(g.size() - start);
            for (size_t slot = h & (tcap - 1);; slot = (slot + 1) & (tcap - 1)) {
                Seen& e = seen[slot];
                if (!e.used) { e = Seen{h, off, len, c.b, 1}; break; }
                if (e.h == h && e.len == len && e.nv == c.b && memcmp(&g[e.off], &g[start], len) == 0) {
                    off = e.off;
                    g.resize(start);
                    dedup++;
                    break;
                }
            }
            c.a = off;
            c.c = np;
            d.growBox(c, q);
        }
        g.insert(g.end(), 4, 0);  // padding for 4-byte loads
        g.shrink_to_fit();
        d.geom.swap(g);
        d.gq = q; d.gox = ox; d.goy = oy;
        d.gExactF = ext / q < float(1 << 23);
        std::vector<uint8_t>().swap(d.verbs);
        std::vector<float>().swap(d.pts);
        d.cmds.shrink_to_fit();
        d.glyphPos.shrink_to_fit();
        d.glyphs.shrink_to_fit();
        d.mats.shrink_to_fit();
    }
    pd.paints.shrink_to_fit();
    pd.st.dedupPaths = dedup;
    pd.st.chunkedPaths = chunked;
    return {before, pd.bytes()};
}

}  // namespace lamina
