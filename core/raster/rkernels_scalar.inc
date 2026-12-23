// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The portable per-pixel arithmetic every kernel build must reproduce. Included inside an anonymous namespace
// of each file that uses it, so a file built for a higher CPU level keeps its own copy.

constexpr float kMinCov = 1.f / 256.f;  // coverage below this paints nothing

// Source-over of straight colour c with alpha a onto an opaque destination (the page).
inline void blendOpaque(uint32_t& d, uint32_t c, float a) {
    if (a >= 0.996f) {
        d = c | 0xff000000u;
        return;
    }
    uint32_t ai = uint32_t(a * 256.f + 0.5f), ia = 256 - ai;
    uint32_t r = ((d & 0xff) * ia + (c & 0xff) * ai) >> 8;
    uint32_t g = (((d >> 8) & 0xff) * ia + ((c >> 8) & 0xff) * ai) >> 8;
    uint32_t b = (((d >> 16) & 0xff) * ia + ((c >> 16) & 0xff) * ai) >> 8;
    d = 0xff000000u | b << 16 | g << 8 | r;
}

// The association is fixed (per group of 4: a, a+b, (b+c)+a, (c+d)+(a+b), each then added to the carry) so
// every build gives identical sums while the carry chain is one add per 4 px.
inline float prefix16Scalar(float* row, float s, float* sums) {
    for (int i = 0; i < 16; i += 4) {
        const float a = row[i], b = row[i + 1], c = row[i + 2], d = row[i + 3];
        const float t0 = (a + 0.f) + 0.f, t1 = (a + b) + 0.f, t2 = (b + c) + (a + 0.f), t3 = (c + d) + (a + b);
        sums[i] = s + t0; sums[i + 1] = s + t1; sums[i + 2] = s + t2; sums[i + 3] = s + t3;
        s = sums[i + 3];
        row[i] = row[i + 1] = row[i + 2] = row[i + 3] = 0;
    }
    return s;
}

inline void spanOpaqueTail(uint32_t* p, int x, int n, uint32_t c, float a) {
    for (; x < n; ++x) blendOpaque(p[x], c, a);
}

inline void spanMaskedTail(uint32_t* p, const uint8_t* m, int x, int n, uint32_t c, float a) {
    for (; x < n; ++x)
        if (m[x]) blendOpaque(p[x], c, a * m[x] / 255.f);
}

// Bilinear blend of one channel (bit k) of four samples: 0 to 255 * 65536.
inline uint32_t imageLerp(uint32_t q00, uint32_t q10, uint32_t q01, uint32_t q11, int k, uint32_t fx, uint32_t fy) {
    const uint32_t t0 = ((q00 >> k) & 0xff) * (256 - fx) + ((q10 >> k) & 0xff) * fx;
    const uint32_t t1 = ((q01 >> k) & 0xff) * (256 - fx) + ((q11 >> k) & 0xff) * fx;
    return t0 * (256 - fy) + t1 * fy;
}

inline void imageRowTail(uint32_t* p, int x, int n, const rk::ImageRow& s) {
    for (; x < n; ++x) {
        const int32_t i0 = s.cx0[x];
        if (i0 < 0) continue;
        const int32_t i1 = s.cx1[x];
        const uint32_t q00 = s.r0[i0], q10 = s.r0[i1], q01 = s.r1[i0], q11 = s.r1[i1];
        if (((q00 | q10 | q01 | q11) >> 24) == 0) continue;  // fully transparent (sparse stencil masks)
        const uint32_t fx = s.cfx[x];
        const uint32_t a16 = ((q00 & q10 & q01 & q11) >> 24) == 255 ? 255u << 16 : imageLerp(q00, q10, q01, q11, 24, fx, s.fy);
        uint32_t a = uint32_t((uint64_t(a16) * s.ga) >> 8);
        if (s.m) a = uint32_t((uint64_t(a) * s.m[x]) / 255);
        if (a <= (255u << 16) / 256) continue;  // kMinCov
        const uint32_t col = s.stencil ? s.fill
                                       : ((imageLerp(q00, q10, q01, q11, 0, fx, s.fy) + 32768) >> 16) |
                                             ((imageLerp(q00, q10, q01, q11, 8, fx, s.fy) + 32768) >> 16) << 8 |
                                             ((imageLerp(q00, q10, q01, q11, 16, fx, s.fy) + 32768) >> 16) << 16;
        blendOpaque(p[x], col, float(a) * (1.f / (255.f * 65536.f)));
    }
}
