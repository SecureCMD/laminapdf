// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastLatticeMesh, decoding: the vertex rows of a large lattice-form mesh (type 5) read on several
// threads, piece by piece as the stream is inflated. Each vertex gets exactly the values the one-by-one reader gives
// it: the same bits, the same arithmetic, the same colour function (which the caller only passes when it may run on
// several threads at once).
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <thread>

#include "cpu/fork_join.h"

namespace leyenda {

struct LatticeRows {
    int vpr = 0, bpc = 0, bpcomp = 0, nc = 0;  // vertices per row, bits per coordinate / component, components
    const double* dec = nullptr;                // the Decode array: 4 + 2 * nc numbers
    bool byT = false;                           // a parametric value (or one tint) instead of colours
    float t0 = 0, t1 = 1;
    float box[4] = {1e30f, 1e30f, -1e30f, -1e30f};  // bounds of the vertices read so far

    size_t rowBits() const { return size_t(vpr) * size_t(2 * bpc + nc * bpcomp); }

    // Reads rows [r0, r1) of the stream p (n bytes, row 0 at its first bit) into xy (x, y per vertex) and c
    // (colour per vertex) or t, which already hold r1 rows.
    template <class XY, class C, class T, class Color>
    void read(const uint8_t* p, size_t n, size_t r0, size_t r1, XY& xy, C& c, T& t, Color&& colorOf) {
        if (r1 <= r0) return;
        const size_t rb = rowBits();
        // Bits [bit, bit + k) as an unsigned number, most significant first (as the stream reader takes them).
        auto raw = [&](size_t& bit, int k) -> uint32_t {
            if (k <= 0) return 0;
            const size_t at = bit >> 3;
            if (at + 8 <= n) {
                uint64_t w = 0;
                for (int i = 0; i < 8; ++i) w = w << 8 | p[at + size_t(i)];
                const uint32_t v = uint32_t((w << (bit & 7)) >> (64 - k));
                bit += size_t(k);
                return v;
            }
            uint32_t v = 0;
            for (int i = 0; i < k; ++i, ++bit) v = v << 1 | ((p[bit >> 3] >> (7 - (bit & 7))) & 1);
            return v;
        };
        // Whole bytes: 8, 16 or 32 bits starting on a byte read straight (the same number raw() gives).
        auto bytes = [&](size_t& bit, int k) -> uint32_t {
            const uint8_t* q = p + (bit >> 3);
            bit += size_t(k);
            if (k == 8) return q[0];
            if (k == 16) return uint32_t(q[0]) << 8 | q[1];
            return uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3];
        };
        auto whole = [](int k) { return k == 8 || k == 16 || k == 32; };
        const bool aligned = whole(bpc) && (nc == 0 || whole(bpcomp));
        const double* d = dec;
        const int parts = int(std::clamp<size_t>((r1 - r0) / 32, 1, std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 8)));
        float boxes[8][4];
        auto run = [&](int part, auto&& get) {
            const size_t a = r0 + (r1 - r0) * size_t(part) / size_t(parts), e = r0 + (r1 - r0) * size_t(part + 1) / size_t(parts);
            float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
            size_t bit = a * rb;
            float comp[8];
            for (size_t v = a * size_t(vpr); v < e * size_t(vpr); ++v) {
                const float x = float(d[0] + get(bit, bpc) * (d[1] - d[0]));
                const float y = float(d[2] + get(bit, bpc) * (d[3] - d[2]));
                for (int i = 0; i < nc; ++i) comp[i] = float(d[4 + 2 * i] + get(bit, bpcomp) * (d[5 + 2 * i] - d[4 + 2 * i]));
                xy[2 * v] = x;
                xy[2 * v + 1] = y;
                bx0 = std::min(bx0, x); bx1 = std::max(bx1, x);
                by0 = std::min(by0, y); by1 = std::max(by1, y);
                if (byT) t[v] = t1 != t0 ? std::clamp((comp[0] - t0) / (t1 - t0), 0.f, 1.f) : 0.f;
                else c[v] = colorOf(comp);
            }
            boxes[part][0] = bx0; boxes[part][1] = by0; boxes[part][2] = bx1; boxes[part][3] = by1;
        };
        // The value of k bits, as the stream reader works it out.
        auto scale = [](uint32_t v, int k) { return k ? double(v) / double((uint64_t(1) << k) - 1) : 0.0; };
        forkJoin(parts, [&](int part) {
            if (aligned) run(part, [&](size_t& bit, int k) { return scale(bytes(bit, k), k); });
            else run(part, [&](size_t& bit, int k) { return scale(raw(bit, k), k); });
        });
        for (int k = 0; k < parts; ++k) {
            box[0] = std::min(box[0], boxes[k][0]); box[1] = std::min(box[1], boxes[k][1]);
            box[2] = std::max(box[2], boxes[k][2]); box[3] = std::max(box[3], boxes[k][3]);
        }
    }
};

}  // namespace leyenda
