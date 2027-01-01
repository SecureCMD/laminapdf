// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The portable per-pixel arithmetic every kernel build must reproduce. Included inside an anonymous namespace
// of each file that uses it, so a file built for a higher CPU level keeps its own copy.

constexpr float kMinCov = 1.f / 256.f;  // coverage below this paints nothing

// Source-over of straight colour c with alpha a onto an opaque destination (the page).
// One channel of d over by c at ai/256, rounded to the nearest; but a paint that changes the channel moves it
// at least one level toward c, so paint repeated at partial coverage reaches its colour instead of stopping
// where one step is under half a level.
inline uint32_t blendChannel(uint32_t d, uint32_t c, uint32_t ai, uint32_t ia) {
    uint32_t r = (d * ia + c * ai + 128) >> 8;
    if (r == d && ai != 0) r += c > d ? 1 : c < d ? uint32_t(-1) : 0;
    return r;
}

inline void blendOpaque(uint32_t& d, uint32_t c, float a) {
    if (a >= 0.996f) {
        d = c | 0xff000000u;
        return;
    }
    const uint32_t ai = uint32_t(a * 256.f + 0.5f), ia = 256 - ai;
    uint32_t out = 0xff000000u;
    for (int k = 0; k < 24; k += 8) out |= blendChannel((d >> k) & 0xff, (c >> k) & 0xff, ai, ia) << k;
    d = out;
}

// min(255, round(v * 255 / a)) for a premultiplied channel v at alpha a, as table[a * 256 + v] (row 0 unused).
inline const uint8_t* unpremultiplyTable() {
    static const uint8_t* const t = [] {
        static uint8_t r[65536];
        for (uint32_t a = 1; a < 256; ++a)
            for (uint32_t v = 0; v < 256; ++v) r[a * 256 + v] = uint8_t(std::min(255u, (v * 255u + a / 2) / a));
        return r;
    }();
    return t;
}

// Source-over of straight colour c with alpha a onto premultiplied d (layers are not opaque).
inline void blend(uint32_t& d, uint32_t c, float a) {
    if (a >= 0.996f) {
        d = c | 0xff000000u;
        return;
    }
    // rounded as blendOpaque rounds, each premultiplied channel toward its value at alpha 1
    const uint32_t ai = uint32_t(a * 256.f + 0.5f), ia = 256 - ai;
    uint32_t out = blendChannel(d >> 24, 255u, ai, ia) << 24;
    for (int k = 0; k < 24; k += 8) out |= blendChannel((d >> k) & 0xff, (c >> k) & 0xff, ai, ia) << k;
    d = out;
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

// The fraction between two samples, for a crisp image enlarged 'mag' times: the samples' common edge lies at
// fraction 0.5, and only the pixel it crosses blends them (by how much of it lies on each side).
inline double sharpenFraction(double f, double mag) {
    return mag > 1 ? std::clamp((f - 0.5) * mag + 0.5, 0.0, 1.0) : f;
}

// The four channels (byte order: c[0] from the low byte, c[3] alpha) of an image at (u, v) of its unit square,
// blended between the four samples about it of a level lw x lh; fetch(x, y) gives a sample. False outside.
template <class Fetch>
inline bool imageChannels(double u, double v, int lw, int lh, bool crisp, double magU, double magV, const Fetch& fetch,
                          float* c) {
    if (u < 0 || u >= 1 || v < 0 || v >= 1) return false;
    float sx = float(u * lw - 0.5), sy = float((1 - v) * lh - 0.5);
    const int ix = int(std::floor(sx)), iy = int(std::floor(sy));
    float fx = sx - float(ix), fy = sy - float(iy);
    if (crisp) fx = float(sharpenFraction(fx, magU)), fy = float(sharpenFraction(fy, magV));
    const int ix0 = std::clamp(ix, 0, lw - 1), ix1 = std::clamp(ix + 1, 0, lw - 1);
    const int iy0 = std::clamp(iy, 0, lh - 1), iy1 = std::clamp(iy + 1, 0, lh - 1);
    const uint32_t q00 = fetch(ix0, iy0), q10 = fetch(ix1, iy0), q01 = fetch(ix0, iy1), q11 = fetch(ix1, iy1);
    for (int k = 0; k < 4; ++k) {
        const int sh = 8 * k;
        const float a = float((q00 >> sh) & 0xff) * (1 - fx) + float((q10 >> sh) & 0xff) * fx;
        const float b = float((q01 >> sh) & 0xff) * (1 - fx) + float((q11 >> sh) & 0xff) * fx;
        c[k] = a * (1 - fy) + b * fy;
    }
    return true;
}

// One pixel of an image row: its colour (no alpha byte) and alpha, both 0 where it takes nothing. m: the clip
// mask's value there (nullptr: none).
inline void imagePixel(double u, double v, const rk::ImageSample& s, const uint8_t* m, uint32_t& col, float& a) {
    col = 0;
    a = 0;
    float c[4];
    auto fetch = [&](int x, int y) { return s.src[size_t(y) * size_t(s.lw) + size_t(x)]; };
    if (!imageChannels(u, v, s.lw, s.lh, s.crisp, s.magU, s.magV, fetch, c)) return;
    float al = c[3] / 255.f * s.alpha;
    if (m) al *= *m / 255.f;
    if (al <= kMinCov) return;
    a = al;
    col = s.stencil ? s.fill : uint32_t(c[0] + .5f) | uint32_t(c[1] + .5f) << 8 | uint32_t(c[2] + .5f) << 16;
}

inline void sampleRowTail(uint32_t* col, float* a, int i, int n, double u, double v, const rk::ImageSample& s) {
    for (; i < n; ++i, u += s.du, v += s.dv) imagePixel(u, v, s, s.m ? s.m + i : nullptr, col[i], a[i]);
}

inline uint32_t div255(uint32_t x) { return (x + 128 + ((x + 128) >> 8)) >> 8; }

inline void areaLineTail(uint16_t* o, int x, int n, const rk::AreaTap* t, const uint32_t* line, bool premul) {
    for (; x < n; ++x) {
        uint16_t* q = o + size_t(x) * 4;
        const rk::AreaTap& a = t[x];
        if (a.first < 0) { q[0] = q[1] = q[2] = q[3] = 0; continue; }
        const uint32_t* s = line + a.first;
        uint32_t acc[4] = {0, 0, 0, 0};
        for (int k = 0; k < 3; ++k) {
            const uint32_t v = s[k], al = v >> 24;
            for (int c = 0; c < 4; ++c) {
                uint32_t ch = (v >> (8 * c)) & 0xff;
                if (premul && c < 3) ch = div255(ch * al);
                acc[c] += a.w[k] * ch;
            }
        }
        for (int c = 0; c < 4; ++c) q[c] = uint16_t(acc[c]);
    }
}

inline void areaRowTail(uint32_t* p, int x, int n, const uint16_t* a, const uint16_t* b, const uint16_t* c, uint32_t w0,
                        uint32_t w1, uint32_t w2) {
    for (; x < n; ++x) {
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
            const size_t i = size_t(x) * 4 + size_t(k);
            v |= ((w0 * a[i] + w1 * b[i] + w2 * c[i] + 32768u) >> 16) << (8 * k);
        }
        p[x] = v;
    }
}

// Whether this build fuses a * b + c written in one expression into one rounding: clang contracts so by
// default (-ffp-contract=on) where the CPU has a fused multiply-add; GCC in ISO mode and MSVC do not, nor does
// any compiler for x86-64 without FMA. A vector build reproduces gradPoint only as the build compiled it, so
// it asks. 1 + 2^-12 squared is 1 + 2^-11 + 2^-24, whose 2^-24 survives only a fused sum.
inline bool fusesMulAdd() {
    volatile float va = 1.f + 0x1p-12f, vc = -(1.f + 0x1p-11f);
    const float a = va, c = vc;
    return a * a + c != 0.f;
}

// Index into a 512-entry shading LUT for t in [0,1]; any other value, NaN included, clamps.
inline size_t lutIndex(float t) {
    const float v = t * 511.f + 0.5f;
    return v > 0 ? size_t(std::min(v, 511.f)) : 0;
}

// The colour of an axial or radial shading at device point (x, y).
inline uint32_t gradPoint(const rk::Gradient& g, float x, float y) {
    float sx = float(g.ia * x + g.ic * y + g.ie), sy = float(g.ib * x + g.id * y + g.ifn);
    if (g.hasBBox && (sx < g.bbox[0] || sx > g.bbox[2] || sy < g.bbox[1] || sy > g.bbox[3])) return 0;
    if (g.type == 2) {
        float t = ((sx - g.c[0]) * g.dx + (sy - g.c[1]) * g.dy) * g.il2;
        if (t < 0) { if (!g.extend0) return g.bg; t = 0; }
        if (t > 1) { if (!g.extend1) return g.bg; t = 1; }
        return g.lut[lutIndex(t)] | 0xff000000u;
    }
    float x0 = g.c[0], y0 = g.c[1], r0 = g.c[2];
    float dcx = g.c[3] - x0, dcy = g.c[4] - y0, dr = g.c[5] - r0;
    float px = sx - x0, py = sy - y0;
    float b = px * dcx + py * dcy + r0 * dr, cc = px * px + py * py - r0 * r0;
    float t;
    auto ok = [&](float u) {
        if (r0 + u * dr < 0) return false;
        if (u < 0 && !g.extend0) return false;
        if (u > 1 && !g.extend1) return false;
        return true;
    };
    if (std::fabs(g.ra) < 1e-9f * (dcx * dcx + dcy * dcy + dr * dr + 1e-30f)) {
        if (std::fabs(b) < 1e-12f) return g.bg;
        t = cc / (2 * b);
        if (!ok(t)) return g.bg;
    } else {
        float disc = b * b - g.ra * cc;
        if (disc < 0) return g.bg;
        float sq = std::sqrt(disc);
        float t1 = (b + sq) / g.ra, t2 = (b - sq) / g.ra;
        if (t1 < t2) std::swap(t1, t2);  // larger first
        if (ok(t1)) t = t1;
        else if (ok(t2)) t = t2;
        else return g.bg;
    }
    return g.lut[lutIndex(std::clamp(t, 0.f, 1.f))] | 0xff000000u;
}

inline void gradRowTail(uint32_t* o, int x0, int i, int n, float y, const rk::Gradient& g) {
    for (; i < n; ++i) o[i] = gradPoint(g, float(x0 + i) + 0.5f, y);
}
