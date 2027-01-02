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
#include <thread>

#include "displaylist/display_list.h"
#include "cpu/thread_limit.h"
#include "fastpath/fast_short_paths.h"
#include "cpu/per_thread.h"

namespace leyenda {

namespace {

struct GroupDir {
    uint32_t off, nv, np;  // byte offset from the path start; verb and point counts
    float bb[4];           // DL-space bbox, expanded by one quantum
};
constexpr uint32_t kGroupPts = 256;  // target points per group

inline uint32_t zig32(int64_t v) { int32_t t = int32_t(v); return uint32_t((t << 1) ^ (t >> 31)); }
inline uint8_t lenClass(uint32_t z) { return uint8_t((z != 0) + (z > 0xffu) + (z > 0xffffu)); }
inline uint32_t pointsOf(Verb v) { return v == Verb::Cubic ? 3 : v == Verb::Close ? 0 : 1; }

void encodeRun(DL::Vec<uint8_t>& g, const uint8_t* v, uint32_t nv, const float* pt, uint32_t np, float q,
               int32_t ox, int32_t oy) {
    // encode into an uninitialized scratch buffer (worst case), then append only the bytes produced
    struct Scratch {
        std::unique_ptr<uint8_t[]> buf;
        size_t cap = 0;
    };
    Scratch& sc = perThread<Scratch>([] {});
    std::unique_ptr<uint8_t[]>& buf = sc.buf;
    size_t& bufCap = sc.cap;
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
    // Coordinates beyond what the quantum spans (the range is capped at 1e30 units) are clamped to it.
    auto quant = [](double x) {
        constexpr double kLim = double(1 << 29);
        return int32_t(std::lrint(x >= -kLim ? (x <= kLim ? x : kLim) : (x < 0 ? -kLim : 0)));
    };
    int32_t px = ox, py = oy;
    uint8_t* ctrl = nullptr;
    for (uint32_t k = 0; k < np; ++k) {
        int32_t x = quant(double(pt[k * 2]) * iq), y = quant(double(pt[k * 2 + 1]) * iq);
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

bool fillWindsBothWays(const uint8_t* verbs, uint32_t nv, const float* pts) {
    struct SubBox { float x0, y0, x1, y1; int8_t sign; bool hole; };
    std::vector<SubBox> B;
    double area = 0, sx = 0, sy = 0, px = 0, py = 0;
    float bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
    bool open = false, pos = false, neg = false;
    auto close = [&] {
        if (open) {
            area += px * sy - sx * py;
            const int8_t sg = area > 0 ? 1 : area < 0 ? -1 : 0;
            if (sg && std::fabs(area) > 1e-9 * std::max(1.0, double(bx1 - bx0) * double(by1 - by0))) {
                B.push_back({bx0, by0, bx1, by1, sg, false});
                (sg > 0 ? pos : neg) = true;
            }
        }
        area = 0;
        open = false;
    };
    auto to = [&](double x, double y) {
        area += px * y - x * py;
        px = x;
        py = y;
        bx0 = std::min(bx0, float(x)); by0 = std::min(by0, float(y));
        bx1 = std::max(bx1, float(x)); by1 = std::max(by1, float(y));
    };
    const float* p = pts;
    for (uint32_t i = 0; i < nv; ++i) {
        switch (Verb(verbs[i])) {
            case Verb::Move: close(); sx = px = p[0]; sy = py = p[1]; bx0 = bx1 = p[0]; by0 = by1 = p[1]; open = true; p += 2; break;
            case Verb::Line: to(p[0], p[1]); p += 2; break;
            case Verb::Cubic: to(p[0], p[1]); to(p[2], p[3]); to(p[4], p[5]); p += 6; break;
            case Verb::Close: close(); break;
        }
    }
    close();
    if (!pos || !neg) return false;
    std::vector<uint32_t> order(B.size()), live;
    for (uint32_t i = 0; i < B.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return B[a].x0 < B[b].x0; });
    constexpr size_t kMaxTests = size_t(1) << 21;
    size_t tests = 0;
    // pair(i, j) for every two boxes whose x ranges meet (touching included); false: stop
    auto sweep = [&](auto&& pair) {
        live.clear();
        for (uint32_t i : order) {
            const SubBox& b = B[i];
            const float eps = 1e-4f * std::max({b.x1 - b.x0, b.y1 - b.y0, 1e-6f});
            size_t k = 0;
            bool go = true;
            for (uint32_t j : live) {
                if (B[j].x1 + eps < b.x0) continue;  // ended before this one
                live[k++] = j;
                if (go && (++tests > kMaxTests || !pair(i, j, eps))) go = false;
            }
            if (!go) return false;
            live.resize(k);
            live.push_back(i);
        }
        return true;
    };
    auto inside = [](const SubBox& a, const SubBox& o) { return a.x0 >= o.x0 && a.x1 <= o.x1 && a.y0 >= o.y0 && a.y1 <= o.y1; };
    if (!sweep([&](uint32_t i, uint32_t j, float) {
            SubBox &a = B[i], &b = B[j];
            if (a.sign != b.sign) {
                if (inside(a, b)) a.hole = true;
                if (inside(b, a)) b.hole = true;
            }
            return true;
        }))
        return true;  // too many to compare
    bool found = false;
    if (!sweep([&](uint32_t i, uint32_t j, float eps) {
            const SubBox &a = B[i], &b = B[j];
            found = a.sign != b.sign && !a.hole && !b.hole && a.y0 <= b.y1 + eps && b.y0 <= a.y1 + eps;
            return !found;
        }))
        return true;
    return false;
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

// Compaction state of one DL. compactDL creates and finishes it in one go; compactPartial (page DL, while the
// interpreter runs) keeps it between batches so the raw verb/point buffers can be reused.
struct CompactState {
    float q = 0;
    int32_t ox = 0, oy = 0;
    float ext = 0;      // largest |coordinate| seen (for gExactF)
    uint32_t done = 0;  // cmds [0, done) are encoded in g
    DL::Vec<uint8_t> g;
    // Shared-geometry table (open addressing, at most half full; len 0 = free slot). It stops growing at
    // kSeenMax slots: later paths are still matched against it, but no longer added.
    struct Seen { uint32_t h, off, len, nv; };
    static constexpr size_t kSeenMax = size_t(1) << 21;
    DL::Vec<Seen> seen;
    size_t used = 0;
    size_t dedup = 0, chunked = 0;
    bool shortPaths = false;  // the fast path for short paths may encode those it fits
    std::vector<uint32_t> subStart, subPt;
    // The last large paths encoded, as they came in: one met again takes the same encoding without being
    // encoded again (clips pushed again many times over).
    struct Recent {
        std::vector<uint8_t> verbs;
        std::vector<float> pts;
        uint32_t off = 0, np = 0;
        bool chunk = false;
        uint64_t used = 0;
    };
    static constexpr uint32_t kRecentMinVerbs = 4096;
    Recent recent[4];
    uint64_t recentTick = 0;
    // The batch being encoded on its own thread while the interpreter goes on (compactPartial): copies of its
    // commands, written back over cmds [batchFrom, ...) once it ends, and the raw buffers it reads. While it
    // runs, the encoder fields above are its own.
    std::thread job;
    DL::Vec<Cmd> batch;
    DL::Vec<uint8_t> batchVerbs;
    DL::Vec<float> batchPts;
    uint32_t batchFrom = 0;
    CompactState() = default;
    CompactState(const CompactState&) = delete;
    CompactState& operator=(const CompactState&) = delete;
    ~CompactState() {
        if (job.joinable()) job.join();
    }
};

namespace {

constexpr float kMaxQuanta = float(1 << 29);  // deltas must fit int32

// Origin and range of the paths in cmds [from, to) (min corner and largest |coordinate|).
void rangeOf(const DL& d, uint32_t from, uint32_t to, float& mx, float& my, float& ext) {
    // from the command bboxes (they bound every point; a pass over the points is a serial min/max chain)
    for (uint32_t i = from; i < to; ++i) {
        const Cmd& c = d.cmds[i];
        if ((c.op != Op::Path && c.op != Op::ClipPush) || c.bb[0] > c.bb[2]) continue;
        Box b = d.box(c);
        mx = std::min(mx, b[0]); my = std::min(my, b[1]);
        ext = std::max({ext, std::fabs(b[0]), std::fabs(b[1]), std::fabs(b[2]), std::fabs(b[3])});
    }
    // frame clamping: points may lie outside a clamped box; take the range from the points then
    for (uint32_t i = from; i < to; ++i) {
        const Cmd& c = d.cmds[i];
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
    }
    if (!(ext < 1e30f)) ext = 1e30f;
}

// Encodes the raw paths of cmds [0, n), whose verbs and points are in 'verbs' and 'pts', into s.g. fs: the DL's
// box step. Reads and writes nothing else of the DL, so that it can run beside the interpreter.
void encodeCmds(Cmd* cmds, uint32_t n, const uint8_t* verbs, const float* pts, float fs, CompactState& s) {
    const float q = s.q;
    if (s.shortPaths) fastpath::ShortPaths::reserve(s, n);
    if (s.seen.empty()) s.seen.assign(1024, CompactState::Seen{0, 0, 0, 0});
    for (uint32_t ci = 0; ci < n; ++ci) {
        Cmd& c = cmds[ci];
        if (c.op != Op::Path && c.op != Op::ClipPush) continue;
        const uint8_t* v = verbs + c.a;
        const float* pt = pts + size_t(c.c) * 2;
        if (s.shortPaths && fastpath::ShortPaths::encode(s, c, v, pt, fs)) continue;
        DL::Vec<uint8_t>& g = s.g;
        s.subStart.clear(); s.subPt.clear();
        uint32_t np = 0;
        for (uint32_t k = 0; k < c.b; ++k) {
            if (Verb(v[k]) == Verb::Move) { s.subStart.push_back(k); s.subPt.push_back(np); }
            np += pointsOf(Verb(v[k]));
        }
        size_t start = g.size();
        bool chunk = np >= 2 * kGroupPts && s.subStart.size() >= 2 && s.subStart[0] == 0;
        CompactState::Recent* again = nullptr;
        if (c.b >= CompactState::kRecentMinVerbs) {
            for (CompactState::Recent& r : s.recent)
                if (r.np == np && r.verbs.size() == c.b && !memcmp(r.verbs.data(), v, c.b) &&
                    !memcmp(r.pts.data(), pt, size_t(np) * 2 * sizeof(float))) {
                    again = &r;
                    break;
                }
        }
        if (again) {
            again->used = ++s.recentTick;
            if (again->chunk) {
                c.flags |= kChunked;
                s.chunked++;
            }
            s.dedup++;
            c.a = again->off;
            c.c = np;
            DL::growBoxIn(c, q, fs);
            continue;
        }
        if (!chunk) {
            encodeRun(g, v, c.b, pt, np, q, s.ox, s.oy);
        } else {
            // groups of whole subpaths, ~kGroupPts points each (drawing order is usually spatially coherent)
            std::vector<std::pair<uint32_t, uint32_t>> bounds;  // subpath index ranges
            for (size_t s0 = 0; s0 < s.subStart.size();) {
                size_t s1 = s0 + 1;
                while (s1 < s.subStart.size() && s.subPt[s1] - s.subPt[s0] < kGroupPts) ++s1;
                bounds.push_back({uint32_t(s0), uint32_t(s1)});
                s0 = s1;
            }
            uint32_t ng = uint32_t(bounds.size());
            g.resize(start + 4 + size_t(ng) * sizeof(GroupDir));
            memcpy(&g[start], &ng, 4);
            for (uint32_t gi = 0; gi < ng; ++gi) {
                uint32_t sa = bounds[gi].first, sb = bounds[gi].second;
                uint32_t v0 = s.subStart[sa], v1 = sb < s.subStart.size() ? s.subStart[sb] : c.b;
                uint32_t p0 = s.subPt[sa], p1 = sb < s.subStart.size() ? s.subPt[sb] : np;
                GroupDir gd{uint32_t(g.size() - start), v1 - v0, p1 - p0, {1e30f, 1e30f, -1e30f, -1e30f}};
                for (uint32_t k = p0; k < p1; ++k) {
                    gd.bb[0] = std::min(gd.bb[0], pt[k * 2]); gd.bb[2] = std::max(gd.bb[2], pt[k * 2]);
                    gd.bb[1] = std::min(gd.bb[1], pt[k * 2 + 1]); gd.bb[3] = std::max(gd.bb[3], pt[k * 2 + 1]);
                }
                gd.bb[0] -= q; gd.bb[1] -= q; gd.bb[2] += q; gd.bb[3] += q;
                memcpy(&g[start + 4 + size_t(gi) * sizeof(GroupDir)], &gd, sizeof gd);
                encodeRun(g, v + v0, v1 - v0, pt + size_t(p0) * 2, p1 - p0, q, s.ox, s.oy);
            }
            c.flags |= kChunked;
            s.chunked++;
        }
        // identical geometry (repeated clips, symbols drawn in place) shares one encoding
        uint64_t h = 0x9E3779B97F4A7C15ull ^ c.b ^ (uint64_t(chunk) << 40);
        {
            size_t k = start, e = g.size();
            for (; k + 8 <= e; k += 8) { uint64_t w; memcpy(&w, &g[k], 8); h = (h ^ w) * 0xff51afd7ed558ccdull; h ^= h >> 29; }
            for (; k < e; ++k) h = (h ^ g[k]) * 0x100000001b3ull;
        }
        uint32_t off = uint32_t(start), len = uint32_t(g.size() - start);
        const uint32_t h32 = uint32_t(h ^ (h >> 32));
        if (s.used * 2 >= s.seen.size() && s.seen.size() < CompactState::kSeenMax) {
            DL::Vec<CompactState::Seen> old(s.seen.size() * 2, CompactState::Seen{0, 0, 0, 0});
            old.swap(s.seen);
            const size_t m = s.seen.size() - 1;
            for (const auto& e : old)
                if (e.len)
                    for (size_t slot = e.h & m;; slot = (slot + 1) & m)
                        if (!s.seen[slot].len) { s.seen[slot] = e; break; }
        }
        const bool full = s.used * 2 >= s.seen.size();
        const size_t mask = s.seen.size() - 1;
        for (size_t slot = h32 & mask; len;) {
            CompactState::Seen& e = s.seen[slot];
            if (!e.len) {
                if (!full) { e = CompactState::Seen{h32, off, len, c.b}; s.used++; }
                break;
            }
            if (e.h == h32 && e.len == len && e.nv == c.b && memcmp(&g[e.off], &g[start], len) == 0) {
                off = e.off;
                g.resize(start);
                s.dedup++;
                break;
            }
            slot = (slot + 1) & mask;
        }
        c.a = off;
        c.c = np;
        DL::growBoxIn(c, q, fs);
        if (c.b >= CompactState::kRecentMinVerbs) {
            CompactState::Recent* r = &s.recent[0];
            for (CompactState::Recent& e : s.recent)
                if (e.used < r->used) r = &e;
            r->verbs.assign(v, v + c.b);
            r->pts.assign(pt, pt + size_t(np) * 2);
            r->off = off;
            r->np = np;
            r->chunk = chunk;
            r->used = ++s.recentTick;
        }
    }
}

// Encodes the raw paths of cmds [s.done, end) into s.g.
void encodeRange(DL& d, CompactState& s) {
    encodeCmds(d.cmds.data() + s.done, uint32_t(d.cmds.size()) - s.done, d.verbs.data(), d.pts.data(), d.fs, s);
    s.done = uint32_t(d.cmds.size());
}

// The encoded batch back over the commands it was copied from.
void place(DL& d, CompactState& s) {
    std::copy(s.batch.begin(), s.batch.end(), d.cmds.begin() + s.batchFrom);
    s.done = s.batchFrom + uint32_t(s.batch.size());
    s.batch.clear();
    s.batchVerbs.clear();
    s.batchPts.clear();
}

// Waits for the batch being encoded, if any, and puts its encoded commands in place.
void settle(DL& d, CompactState& s) {
    if (!s.job.joinable()) return;
    s.job.join();
    place(d, s);
}

// Back to the raw encoding (a batch found coordinates the chosen quantum cannot hold): the encoded paths are
// decoded in front of the raw tail.
void undoPartial(DL& d, CompactState& s) {
    settle(d, s);
    DL t;
    t.geom = std::move(s.g);
    t.geom.insert(t.geom.end(), 4, 0);
    t.gq = s.q; t.gox = s.ox; t.goy = s.oy;
    DL::Vec<uint8_t> verbs;
    DL::Vec<float> pts;
    std::vector<uint8_t> vb;
    std::vector<float> pb;
    for (uint32_t i = 0; i < s.done; ++i) {
        Cmd& c = d.cmds[i];
        if (c.op != Op::Path && c.op != Op::ClipPush) continue;
        vb.resize(c.b);
        pb.resize(size_t(c.c) * 2);
        decodePathInto(t, c, vb.data(), pb.data());
        c.flags = uint8_t(c.flags & ~kChunked);
        const uint32_t v0 = uint32_t(verbs.size()), p0 = uint32_t(pts.size() / 2);
        verbs.insert(verbs.end(), vb.begin(), vb.end());
        pts.insert(pts.end(), pb.begin(), pb.end());
        c.a = v0;
        c.c = p0;
    }
    const uint32_t vs = uint32_t(verbs.size()), ps = uint32_t(pts.size() / 2);
    for (uint32_t i = s.done; i < d.cmds.size(); ++i) {
        Cmd& c = d.cmds[i];
        if (c.op != Op::Path && c.op != Op::ClipPush) continue;
        c.a += vs;
        c.c += ps;
    }
    verbs.insert(verbs.end(), d.verbs.begin(), d.verbs.end());
    pts.insert(pts.end(), d.pts.begin(), d.pts.end());
    d.verbs.swap(verbs);
    d.pts.swap(pts);
    d.rawReplaced();
    d.cs.reset();
}

}  // namespace

// The page DL's compaction state, created on first use; null when it is not compacted while interpreting.
static CompactState* pageState(DL& d) {
    if (d.gq != 0 || d.noPartial) return nullptr;
    if (!d.cs) {
        // page DL: drawn at scale 1, so the quantum is known before the paths are; the origin is the frame
        auto s = std::make_shared<CompactState>();
        s->q = float(1.0 / 512);
        const float fx0 = d.fcx - 32768.f * d.fs, fy0 = d.fcy - 32768.f * d.fs;
        const float fext = std::max({std::fabs(fx0), std::fabs(fy0), std::fabs(d.fcx + 32768.f * d.fs),
                                     std::fabs(d.fcy + 32768.f * d.fs)});
        if (!(fext / s->q < kMaxQuanta)) return nullptr;  // a frame this large: compact at the end instead
        s->ox = int32_t(std::floor(fx0 / s->q));
        s->oy = int32_t(std::floor(fy0 / s->q));
        d.cs = std::move(s);
    }
    return d.cs.get();
}

void compactPartial(DL& d) {
    if (!pageState(d)) return;
    CompactState& s = *d.cs;
    settle(d, s);
    float mx = 1e30f, my = 1e30f, ext = 0;
    rangeOf(d, s.done, uint32_t(d.cmds.size()), mx, my, ext);
    if (!(ext / s.q <= kMaxQuanta)) {  // beyond what this quantum holds: give up on compacting early
        undoPartial(d, s);
        d.noPartial = true;
        return;
    }
    s.ext = std::max(s.ext, ext);
    // The batch is encoded on its own thread while the interpreter goes on with fresh buffers (those of the
    // batch before, reused); settle() puts it in place before the next batch or the end.
    s.batchFrom = s.done;
    s.batch.assign(d.cmds.begin() + s.done, d.cmds.end());
    s.batchVerbs.swap(d.verbs);
    s.batchPts.swap(d.pts);
    d.verbs.clear();
    d.pts.clear();
    d.rawReplaced();
    CompactState* sp = &s;  // lives as long as the DL holds it, and its destructor waits for the thread
    const float fs = d.fs;
    auto encode = [sp, fs] {
        encodeCmds(sp->batch.data(), uint32_t(sp->batch.size()), sp->batchVerbs.data(), sp->batchPts.data(), fs, *sp);
    };
    if (ThreadLimit::alone()) {
        encode();
        place(d, s);
    } else {
        s.job = std::thread(encode);
    }
}

bool compactGrid(DL& d, float& q, int32_t& ox, int32_t& oy) {
    CompactState* s = pageState(d);
    if (!s) return false;
    q = s->q;
    ox = s->ox;
    oy = s->oy;
    return true;
}

bool compactPiece(const DL& d, float q, int32_t ox, int32_t oy, CompactPiece& out, bool shortPaths) {
    float mx = 1e30f, my = 1e30f, ext = 0;
    rangeOf(d, 0, uint32_t(d.cmds.size()), mx, my, ext);
    if (!(ext / q <= kMaxQuanta)) return false;
    out.s = std::make_shared<CompactState>();
    out.s->shortPaths = shortPaths;
    out.s->q = q;
    out.s->ox = ox;
    out.s->oy = oy;
    out.s->ext = ext;
    out.cmds.assign(d.cmds.begin(), d.cmds.end());
    encodeCmds(out.cmds.data(), uint32_t(out.cmds.size()), d.verbs.data(), d.pts.data(), d.fs, *out.s);
    return true;
}

bool appendPiece(DL& d, CompactPiece& p) {
    CompactState* sp = pageState(d);
    if (!sp || sp->q != p.s->q || sp->ox != p.s->ox || sp->oy != p.s->oy) return false;
    CompactState& s = *sp;
    settle(d, s);
    if (s.done < d.cmds.size()) {  // raw paths before it: encoded first, here
        float mx = 1e30f, my = 1e30f, ext = 0;
        rangeOf(d, s.done, uint32_t(d.cmds.size()), mx, my, ext);
        if (!(ext / s.q <= kMaxQuanta)) return false;
        s.ext = std::max(s.ext, ext);
        encodeRange(d, s);
        d.verbs.clear();
        d.pts.clear();
        d.rawReplaced();
    }
    const uint32_t base = uint32_t(s.g.size());
    s.g.insert(s.g.end(), p.s->g.begin(), p.s->g.end());
    for (Cmd c : p.cmds) {
        if (c.op == Op::Path || c.op == Op::ClipPush) c.a += base;
        d.cmds.push_back(c);
    }
    s.done = uint32_t(d.cmds.size());
    s.ext = std::max(s.ext, p.s->ext);
    s.dedup += p.s->dedup;
    s.chunked += p.s->chunked;
    return true;
}

void compactSettle(DL& d) {
    if (d.cs) settle(d, *d.cs);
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
    // The cell of a tiling pattern is drawn at its pattern matrix's scale in each DL painting with it, which can
    // be thousands (a cell a hundredth of a unit wide filling a page): raised to it, with the forms inside, until
    // nothing changes (a few rounds: cells and forms may come in any order).
    for (int round = 0; round < 4; ++round) {
        bool raised = false;
        auto raise = [&](uint32_t to, double s) {
            s = std::min(s, 1e9);
            if (to >= scale.size() || !(s > scale[to])) return;
            scale[to] = s;
            raised = true;
        };
        for (size_t i = 0; i < pd.dls.size(); ++i)
            for (const Cmd& c : pd.dls[i].cmds) {
                if (c.op == Op::Instance) {
                    if (c.b < pd.dls.size() && c.b > i) raise(c.b, scale[i] * std::max(1e-6, pd.dls[i].mats[c.a].scale()));
                    continue;
                }
                const bool painted = c.op == Op::Path || c.op == Op::Glyphs || (c.op == Op::Image && (c.flags & kStencil));
                if (!painted || c.paint >= pd.paints.size()) continue;
                const Paint& p = pd.paints[c.paint];
                for (uint16_t ref : {p.fillShade, p.strokeShade}) {
                    if (ref == 0 || ref > pd.shadings.size()) continue;
                    const Shading& S = pd.shadings[ref - 1];
                    if (S.type == Shading::kTiling) raise(S.cell, scale[i] * std::max(1e-6, S.m.scale()));
                }
            }
        if (!raised) break;
    }
    for (size_t i = 0; i < pd.dls.size(); ++i) {
        DL& d = pd.dls[i];
        if (d.gq != 0) continue;
        if (d.cs) {  // started while interpreting: encode the rest with the same quantum and origin
            settle(d, *d.cs);
            float mx = 1e30f, my = 1e30f, ext = 0;
            rangeOf(d, d.cs->done, uint32_t(d.cmds.size()), mx, my, ext);
            if (!(ext / d.cs->q <= kMaxQuanta)) undoPartial(d, *d.cs);
            else d.cs->ext = std::max(d.cs->ext, ext);
        }
        if (!d.cs) {
            // quantum: 1/512 page unit, as a power of two in this DL's units
            constexpr double qbase = 1.0 / 512;
            auto s = std::make_shared<CompactState>();
            float q = float(std::ldexp(1.0, int(std::floor(std::log2(qbase / scale[i])))));
            float mx = 1e30f, my = 1e30f, ext = 0;
            rangeOf(d, 0, uint32_t(d.cmds.size()), mx, my, ext);
            if (mx > 1e29f) { mx = 0; my = 0; }
            while (ext / q > kMaxQuanta) q *= 2;
            s->q = q;
            s->ext = ext;
            mx = std::clamp(mx, -ext, ext);  // a range capped at 1e30 may not reach the smallest coordinate
            my = std::clamp(my, -ext, ext);
            s->ox = int32_t(std::floor(mx / q));
            s->oy = int32_t(std::floor(my / q));
            s->g.reserve(d.pts.size() * 3 / 2 + d.cmds.size() * 4);
            size_t tcap = 16;
            while (tcap < d.cmds.size() * 2 && tcap < CompactState::kSeenMax) tcap <<= 1;
            s->seen.assign(tcap, CompactState::Seen{0, 0, 0, 0});
            d.cs = std::move(s);
        }
        CompactState& s = *d.cs;
        encodeRange(d, s);
        DL::Vec<uint8_t>& g = s.g;
        g.insert(g.end(), 4, 0);  // padding for 4-byte loads
        // no shrink_to_fit: these vectors take system pages, and capacity never written takes no memory
        d.geom.swap(g);
        d.gq = s.q; d.gox = s.ox; d.goy = s.oy;
        d.gExactF = s.ext / s.q < float(1 << 23);
        dedup += s.dedup;
        chunked += s.chunked;
        d.cs.reset();
        DL::Vec<uint8_t>().swap(d.verbs);
        DL::Vec<float>().swap(d.pts);
        d.rawReplaced();
    }
    pd.paints.shrink_to_fit();
    pd.st.dedupPaths = dedup;
    pd.st.chunkedPaths = chunked;
    return {before, pd.bytes()};
}

}  // namespace leyenda
