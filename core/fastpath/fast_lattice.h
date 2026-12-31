// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastLatticeMesh, decoding: the vertex rows of a large lattice-form mesh (type 5) read on several
// threads at once. Each vertex gets exactly the values the one-by-one reader gives it: the same bits, the same
// arithmetic, the same colour function (which the caller only passes when it may run on several threads).
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <thread>

#include "cpu/fork_join.h"

namespace leyenda {

struct LatticeRows {
    const uint8_t* p = nullptr;  // the decoded stream
    size_t n = 0;
    int vpr = 0, bpc = 0, bpcomp = 0, nc = 0;  // vertices per row, bits per coordinate / component, components
    const double* dec = nullptr;                // the Decode array: 4 + 2 * nc numbers
    bool byT = false;                           // a parametric value (or one tint) instead of colours
    float t0 = 0, t1 = 1;
    size_t maxVertices = 0;                     // vertices kept at most (whole rows)
};

// Reads the rows into xy (x, y per vertex) and c (colour per vertex) or t; returns the row count and sets
// 'dropped' when rows past maxVertices were left out. box gets the bounds of the vertices read.
template <class XY, class C, class T, class Color>
int readLatticeRows(const LatticeRows& in, XY& xy, C& c, T& t, float box[4], bool& dropped, Color&& colorOf) {
    const int vbits = 2 * in.bpc + in.nc * in.bpcomp;
    const size_t rowBits = size_t(in.vpr) * size_t(vbits);
    size_t rows = in.n / rowBits * 8 + (in.n % rowBits) * 8 / rowBits;  // in.n * 8 / rowBits without overflow
    const size_t cap = in.maxVertices / size_t(in.vpr);
    dropped = rows > cap;
    rows = std::min(rows, cap);
    const size_t nv = rows * size_t(in.vpr);
    xy.resize(nv * 2);
    if (in.byT) t.resize(nv);
    else c.resize(nv);
    // Bits [bit, bit + k) as an unsigned number, most significant first (as the stream reader takes them).
    auto raw = [&](size_t& bit, int k) -> uint32_t {
        if (k <= 0) return 0;
        const size_t at = bit >> 3;
        if (at + 8 <= in.n) {
            uint64_t w = 0;
            for (int i = 0; i < 8; ++i) w = w << 8 | in.p[at + size_t(i)];
            const uint32_t v = uint32_t((w << (bit & 7)) >> (64 - k));
            bit += size_t(k);
            return v;
        }
        uint32_t v = 0;
        for (int i = 0; i < k; ++i, ++bit) v = v << 1 | ((in.p[bit >> 3] >> (7 - (bit & 7))) & 1);
        return v;
    };
    auto get = [&](size_t& bit, int k) { return k ? double(raw(bit, k)) / double((uint64_t(1) << k) - 1) : 0.0; };
    const double* dec = in.dec;
    const int parts = int(std::clamp<size_t>(rows / 64, 1, std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 8)));
    float boxes[8][4];
    forkJoin(parts, [&](int part) {
        const size_t r0 = rows * size_t(part) / size_t(parts), r1 = rows * size_t(part + 1) / size_t(parts);
        float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
        size_t bit = r0 * rowBits;
        float comp[8];
        for (size_t v = r0 * size_t(in.vpr); v < r1 * size_t(in.vpr); ++v) {
            const float x = float(dec[0] + get(bit, in.bpc) * (dec[1] - dec[0]));
            const float y = float(dec[2] + get(bit, in.bpc) * (dec[3] - dec[2]));
            for (int i = 0; i < in.nc; ++i) comp[i] = float(dec[4 + 2 * i] + get(bit, in.bpcomp) * (dec[5 + 2 * i] - dec[4 + 2 * i]));
            xy[2 * v] = x;
            xy[2 * v + 1] = y;
            bx0 = std::min(bx0, x); bx1 = std::max(bx1, x);
            by0 = std::min(by0, y); by1 = std::max(by1, y);
            if (in.byT) t[v] = in.t1 != in.t0 ? std::clamp((comp[0] - in.t0) / (in.t1 - in.t0), 0.f, 1.f) : 0.f;
            else c[v] = colorOf(comp);
        }
        boxes[part][0] = bx0; boxes[part][1] = by0; boxes[part][2] = bx1; boxes[part][3] = by1;
    });
    float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
    for (int k = 0; k < parts; ++k) {
        bx0 = std::min(bx0, boxes[k][0]); by0 = std::min(by0, boxes[k][1]);
        bx1 = std::max(bx1, boxes[k][2]); by1 = std::max(by1, boxes[k][3]);
    }
    box[0] = bx0; box[1] = by0; box[2] = bx1; box[3] = by1;
    return int(rows);
}

}  // namespace leyenda
