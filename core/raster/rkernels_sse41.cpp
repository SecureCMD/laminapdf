// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The x86-64-v2 (SSE4.1) build of the rasterizer kernels; runs only on CPUs that have the instructions (see
// rk::best). Same operations in the same order as the portable code: x86 has no fused multiply-add in the
// portable build, so none here either.
#include "raster/rkernels.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

#include <cstring>

#if defined(LEYENDA_CPU_X86)
#include <immintrin.h>
#endif

namespace leyenda::rk {

#if defined(LEYENDA_CPU_X86)
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("sse4.1"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("sse4.1")
#endif
namespace {
#include "raster/rkernels_scalar.inc"

// d = (d * (256 - ai) + c * ai + 128) >> 8 per colour channel as blendChannel, alpha forced opaque; every term
// fits 16 bits.
inline __m128i blend4(__m128i d, __m128i c, __m128i ai) {
    const __m128i z = _mm_setzero_si128(), k256 = _mm_set1_epi16(256);
    const __m128i ail = _mm_unpacklo_epi8(ai, z), aih = _mm_unpackhi_epi8(ai, z);
    __m128i lo = _mm_mullo_epi16(_mm_unpacklo_epi8(d, z), _mm_sub_epi16(k256, ail));
    __m128i hi = _mm_mullo_epi16(_mm_unpackhi_epi8(d, z), _mm_sub_epi16(k256, aih));
    lo = _mm_add_epi16(lo, _mm_mullo_epi16(_mm_unpacklo_epi8(c, z), ail));
    hi = _mm_add_epi16(hi, _mm_mullo_epi16(_mm_unpackhi_epi8(c, z), aih));
    const __m128i half = _mm_set1_epi16(128);  // rounded to the nearest
    __m128i r =
        _mm_packus_epi16(_mm_srli_epi16(_mm_add_epi16(lo, half), 8), _mm_srli_epi16(_mm_add_epi16(hi, half), 8));
    // unchanged though painted (ai > 0, c != d): one level toward c (blendChannel)
    const __m128i still = _mm_andnot_si128(_mm_cmpeq_epi8(ai, z), _mm_cmpeq_epi8(r, d));
    const __m128i cle = _mm_cmpeq_epi8(_mm_max_epu8(c, d), d), dle = _mm_cmpeq_epi8(_mm_max_epu8(c, d), c);
    r = _mm_sub_epi8(r, _mm_andnot_si128(cle, still));  // c > d: + 1
    r = _mm_add_epi8(r, _mm_andnot_si128(dle, still));  // d > c: - 1
    return _mm_or_si128(r, _mm_set1_epi32(int(0xff000000u)));
}

inline __m128i spreadMask() { return _mm_setr_epi8(0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12); }
inline __m128 absMask() { return _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff)); }

// Coverage of 4 running sums: min(1, |s|), or the even-odd fold of |s|.
inline __m128 coverage4(__m128 s, bool eo) {
    const __m128 one = _mm_set1_ps(1.f), two = _mm_set1_ps(2.f), half = _mm_set1_ps(0.5f);
    __m128 a = _mm_and_ps(s, absMask());
    if (eo) {
        a = _mm_sub_ps(a, _mm_mul_ps(two, _mm_floor_ps(_mm_mul_ps(a, half))));
        return _mm_blendv_ps(a, _mm_sub_ps(two, a), _mm_cmpgt_ps(a, one));
    }
    return _mm_min_ps(a, one);
}

void spanOpaque(uint32_t* p, int n, uint32_t c, float a) {
    int x = 0;
    if (a < 0.996f) {
        const uint8_t ai = uint8_t(uint32_t(a * 256.f + 0.5f));
        const __m128i cv = _mm_set1_epi32(int(c)), av = _mm_set1_epi8(char(ai));
        for (; x + 4 <= n; x += 4) {
            __m128i* q = reinterpret_cast<__m128i*>(p + x);
            _mm_storeu_si128(q, blend4(_mm_loadu_si128(q), cv, av));
        }
    }
    spanOpaqueTail(p, x, n, c, a);
}

bool blockOpaque(uint32_t* p, const float* sums, bool eo, uint32_t c, float alpha) {
    const __m128 half = _mm_set1_ps(0.5f), k256 = _mm_set1_ps(256.f);
    const __m128 minCov = _mm_set1_ps(kMinCov), full = _mm_set1_ps(0.996f), al = _mm_set1_ps(alpha);
    const __m128i cv = _mm_set1_epi32(int(c)), cOpaque = _mm_set1_epi32(int(c | 0xff000000u)), spread = spreadMask();
    for (int i = 0; i < 16; i += 4) {
        __m128 a = coverage4(_mm_loadu_ps(sums + i), eo);
        const __m128 paint = _mm_cmpgt_ps(a, minCov);
        if (!_mm_movemask_ps(paint)) continue;
        a = _mm_mul_ps(a, al);
        const __m128 opaque = _mm_cmpge_ps(a, full);
        const __m128i ai = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(a, k256), half));
        __m128i* q = reinterpret_cast<__m128i*>(p + i);
        const __m128i d = _mm_loadu_si128(q);
        __m128i r = blend4(d, cv, _mm_shuffle_epi8(ai, spread));
        r = _mm_blendv_epi8(r, cOpaque, _mm_castps_si128(opaque));
        _mm_storeu_si128(q, _mm_blendv_epi8(d, r, _mm_castps_si128(paint)));
    }
    return true;
}

void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) {
    int x = 0;
    const __m128 av = _mm_set1_ps(a), k255 = _mm_set1_ps(255.f), k256 = _mm_set1_ps(256.f);
    const __m128 half = _mm_set1_ps(0.5f), full = _mm_set1_ps(0.996f);
    const __m128i cv = _mm_set1_epi32(int(c)), cOpaque = _mm_set1_epi32(int(c | 0xff000000u)), spread = spreadMask();
    const __m128i z = _mm_setzero_si128();
    for (; x + 4 <= n; x += 4) {
        uint32_t m4;
        memcpy(&m4, m + x, 4);
        if (!m4) continue;
        __m128i* q = reinterpret_cast<__m128i*>(p + x);
        if (m4 == 0xffffffffu && a >= 0.9961f) { _mm_storeu_si128(q, cOpaque); continue; }
        const __m128i mi = _mm_cvtepu8_epi32(_mm_cvtsi32_si128(int(m4)));
        const __m128 aa = _mm_div_ps(_mm_mul_ps(av, _mm_cvtepi32_ps(mi)), k255);
        const __m128i ai = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(aa, k256), half));
        const __m128i d = _mm_loadu_si128(q);
        __m128i r = blend4(d, cv, _mm_shuffle_epi8(ai, spread));
        r = _mm_blendv_epi8(r, cOpaque, _mm_castps_si128(_mm_cmpge_ps(aa, full)));
        _mm_storeu_si128(q, _mm_blendv_epi8(r, d, _mm_cmpeq_epi32(mi, z)));
    }
    spanMaskedTail(p, m, x, n, c, a);
}

bool blockMasked(uint32_t* p, const uint8_t* m, const float* sums, bool eo, uint32_t c, float alpha) {
    const __m128 half = _mm_set1_ps(0.5f), k255 = _mm_set1_ps(255.f), k256 = _mm_set1_ps(256.f);
    const __m128 minCov = _mm_set1_ps(kMinCov), full = _mm_set1_ps(0.996f), al = _mm_set1_ps(alpha);
    const __m128i cv = _mm_set1_epi32(int(c)), cOpaque = _mm_set1_epi32(int(c | 0xff000000u)), spread = spreadMask();
    const __m128i m16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(m));
    if (_mm_testz_si128(m16, m16)) return true;  // fully clipped out
    for (int i = 0; i < 16; i += 4) {
        __m128 a = coverage4(_mm_loadu_ps(sums + i), eo);
        const __m128 paint = _mm_cmpgt_ps(a, minCov);
        if (!_mm_movemask_ps(paint)) continue;
        __m128i mq = m16;
        switch (i) {  // the shift must be a constant
            case 4: mq = _mm_srli_si128(m16, 4); break;
            case 8: mq = _mm_srli_si128(m16, 8); break;
            case 12: mq = _mm_srli_si128(m16, 12); break;
            default: break;
        }
        a = _mm_mul_ps(_mm_mul_ps(a, al), _mm_div_ps(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(mq)), k255));
        const __m128i ai = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(a, k256), half));
        __m128i* q = reinterpret_cast<__m128i*>(p + i);
        const __m128i d = _mm_loadu_si128(q);
        __m128i r = blend4(d, cv, _mm_shuffle_epi8(ai, spread));
        r = _mm_blendv_epi8(r, cOpaque, _mm_castps_si128(_mm_cmpge_ps(a, full)));
        _mm_storeu_si128(q, _mm_blendv_epi8(d, r, _mm_castps_si128(paint)));
    }
    return true;
}

// byte = min(1, coverage) * (parent / 255) * 255 + 0.5, multiply and add apart as in the portable code here;
// 0 where coverage is at most kMinCov.
bool maskBlock(uint8_t* o, const uint8_t* q, const float* sums, bool eo) {
    const __m128 one = _mm_set1_ps(1.f), half = _mm_set1_ps(0.5f), k255 = _mm_set1_ps(255.f);
    const __m128 minCov = _mm_set1_ps(kMinCov);
    const __m128i q16 = q ? _mm_loadu_si128(reinterpret_cast<const __m128i*>(q)) : _mm_setzero_si128();
    __m128i out[4];
    for (int i = 0; i < 16; i += 4) {
        const __m128 a = coverage4(_mm_loadu_ps(sums + i), eo);
        const __m128 paint = _mm_cmpgt_ps(a, minCov);
        __m128 y = _mm_min_ps(a, one);
        if (q) {
            __m128i qi = q16;
            switch (i) {
                case 4: qi = _mm_srli_si128(q16, 4); break;
                case 8: qi = _mm_srli_si128(q16, 8); break;
                case 12: qi = _mm_srli_si128(q16, 12); break;
                default: break;
            }
            y = _mm_mul_ps(y, _mm_div_ps(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(qi)), k255));
        } else {
            y = _mm_mul_ps(y, one);
        }
        const __m128i u = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(y, k255), half));
        out[i / 4] = _mm_and_si128(u, _mm_castps_si128(paint));
    }
    const __m128i lo = _mm_packus_epi32(out[0], out[1]), hi = _mm_packus_epi32(out[2], out[3]);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm_packus_epi16(lo, hi));
    return true;
}

float prefix16(float* row, float s, float* sums) {
    const __m128 z = _mm_setzero_ps();
    __m128 carry = _mm_set1_ps(s);
    for (int i = 0; i < 16; i += 4) {
        __m128 v = _mm_loadu_ps(row + i);
        v = _mm_add_ps(v, _mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(v), 4)));  // a, a+b, b+c, c+d
        v = _mm_add_ps(v, _mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(v), 8)));  // a, a+b, (b+c)+a, (c+d)+(a+b)
        v = _mm_add_ps(carry, v);
        _mm_storeu_ps(sums + i, v);
        _mm_storeu_ps(row + i, z);
        carry = _mm_shuffle_ps(v, v, 0xFF);
    }
    return _mm_cvtss_f32(carry);
}

// Exact x / 255 of each 32-bit lane: (x * 0x80808081) >> 39, which holds for every 32-bit x.
inline __m128i div255(__m128i x) {
    const __m128i k = _mm_set1_epi32(int(0x80808081u));
    const __m128i even = _mm_srli_epi64(_mm_mul_epu32(x, k), 39);
    const __m128i odd = _mm_slli_epi64(_mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(x, 32), k), 39), 32);
    return _mm_blend_epi16(even, odd, 0xCC);
}

// imageLerp of channel K for 4 pixels; every product fits 32 bits.
template <int K>
inline __m128i lerp4(__m128i q00, __m128i q10, __m128i q01, __m128i q11, __m128i fx, __m128i ifx, __m128i fy,
                     __m128i ify) {
    const __m128i ff = _mm_set1_epi32(0xff);
    auto ch = [&](__m128i q) { return _mm_and_si128(_mm_srli_epi32(q, K), ff); };
    const __m128i t0 = _mm_add_epi32(_mm_mullo_epi32(ch(q00), ifx), _mm_mullo_epi32(ch(q10), fx));
    const __m128i t1 = _mm_add_epi32(_mm_mullo_epi32(ch(q01), ifx), _mm_mullo_epi32(ch(q11), fx));
    return _mm_add_epi32(_mm_mullo_epi32(t0, ify), _mm_mullo_epi32(t1, fy));
}

// Opaque samples replacing the pixels, four at a time: all four channels together, 16-bit across a row (at most
// 255 * 256), 32-bit down; (v + 32768) >> 16 as the general path rounds. f4: the four fractions (16-bit, low half).
inline __m128i opaque4(__m128i q00, __m128i q10, __m128i q01, __m128i q11, __m128i f4, __m128i fy, __m128i ify) {
    const __m128i k256 = _mm_set1_epi16(256), rnd = _mm_set1_epi32(32768);
    const __m128i f2 = _mm_unpacklo_epi16(f4, f4);
    const __m128i fxl = _mm_unpacklo_epi32(f2, f2), fxh = _mm_unpackhi_epi32(f2, f2);
    const __m128i ifxl = _mm_sub_epi16(k256, fxl), ifxh = _mm_sub_epi16(k256, fxh);
    auto row = [&](__m128i a, __m128i b, __m128i f, __m128i nf, bool high) {
        const __m128i ca = _mm_cvtepu8_epi16(high ? _mm_srli_si128(a, 8) : a);
        const __m128i cb = _mm_cvtepu8_epi16(high ? _mm_srli_si128(b, 8) : b);
        return _mm_add_epi16(_mm_mullo_epi16(ca, nf), _mm_mullo_epi16(cb, f));
    };
    auto down = [&](__m128i t0, __m128i t1) {  // t0 * ify + t1 * fy, rounded >> 16, as 16-bit
        const __m128i l0 = _mm_mullo_epi16(t0, ify), h0 = _mm_mulhi_epu16(t0, ify);
        const __m128i l1 = _mm_mullo_epi16(t1, fy), h1 = _mm_mulhi_epu16(t1, fy);
        __m128i lo = _mm_add_epi32(_mm_add_epi32(_mm_unpacklo_epi16(l0, h0), _mm_unpacklo_epi16(l1, h1)), rnd);
        __m128i hi = _mm_add_epi32(_mm_add_epi32(_mm_unpackhi_epi16(l0, h0), _mm_unpackhi_epi16(l1, h1)), rnd);
        return _mm_packus_epi32(_mm_srli_epi32(lo, 16), _mm_srli_epi32(hi, 16));
    };
    const __m128i a = down(row(q00, q10, fxl, ifxl, false), row(q01, q11, fxl, ifxl, false));
    const __m128i b = down(row(q00, q10, fxh, ifxh, true), row(q01, q11, fxh, ifxh, true));
    return _mm_or_si128(_mm_packus_epi16(a, b), _mm_set1_epi32(int(0xff000000u)));
}

void imageRowOpaque(uint32_t* p, int n, const ImageRow& s) {
    int x = 0;
    const __m128i fy = _mm_set1_epi16(short(s.fy)), ify = _mm_set1_epi16(short(256 - s.fy)), none = _mm_set1_epi32(-1);
    for (; x + 4 <= n; x += 4) {
        __m128i i0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.cx0 + x));
        const __m128i in = _mm_cmpgt_epi32(i0, none);
        if (!_mm_movemask_ps(_mm_castsi128_ps(in))) continue;
        i0 = _mm_and_si128(i0, in);
        const __m128i i1 = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s.cx1 + x)), in);
        alignas(16) int32_t a0[4], a1[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(a0), i0);
        _mm_store_si128(reinterpret_cast<__m128i*>(a1), i1);
        const __m128i q00 = _mm_setr_epi32(int(s.r0[a0[0]]), int(s.r0[a0[1]]), int(s.r0[a0[2]]), int(s.r0[a0[3]]));
        const __m128i q10 = _mm_setr_epi32(int(s.r0[a1[0]]), int(s.r0[a1[1]]), int(s.r0[a1[2]]), int(s.r0[a1[3]]));
        const __m128i q01 = _mm_setr_epi32(int(s.r1[a0[0]]), int(s.r1[a0[1]]), int(s.r1[a0[2]]), int(s.r1[a0[3]]));
        const __m128i q11 = _mm_setr_epi32(int(s.r1[a1[0]]), int(s.r1[a1[1]]), int(s.r1[a1[2]]), int(s.r1[a1[3]]));
        const __m128i f4 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(s.cfx + x));
        const __m128i col = opaque4(q00, q10, q01, q11, f4, fy, ify);
        __m128i* q = reinterpret_cast<__m128i*>(p + x);
        _mm_storeu_si128(q, _mm_blendv_epi8(_mm_loadu_si128(q), col, in));
    }
    imageRowTail(p, x, n, s);
}

void imageRow(uint32_t* p, int n, const ImageRow& s) {
    if (s.opaque) return imageRowOpaque(p, n, s);
    int x = 0;
    if (s.ga <= 256) {  // (a16 * ga) fits 32 bits
        const __m128i fy = _mm_set1_epi32(int(s.fy)), ify = _mm_set1_epi32(int(256 - s.fy));
        const __m128i ga = _mm_set1_epi32(int(s.ga)), k256 = _mm_set1_epi32(256), none = _mm_set1_epi32(-1);
        const __m128i z = _mm_setzero_si128(), thr = _mm_set1_epi32(int((255u << 16) / 256)), rnd = _mm_set1_epi32(32768);
        const __m128i fillv = _mm_set1_epi32(int(s.fill)), top = _mm_set1_epi32(int(0xff000000u)), spread = spreadMask();
        const __m128 scale = _mm_set1_ps(1.f / (255.f * 65536.f)), full = _mm_set1_ps(0.996f);
        const __m128 k256f = _mm_set1_ps(256.f), half = _mm_set1_ps(0.5f);
        for (; x + 4 <= n; x += 4) {
            __m128i i0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.cx0 + x));
            const __m128i in = _mm_cmpgt_epi32(i0, none);
            if (!_mm_movemask_ps(_mm_castsi128_ps(in))) continue;
            i0 = _mm_and_si128(i0, in);  // pixels outside read column 0, and are not painted
            const __m128i i1 = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s.cx1 + x)), in);
            alignas(16) int32_t a0[4], a1[4];
            _mm_store_si128(reinterpret_cast<__m128i*>(a0), i0);
            _mm_store_si128(reinterpret_cast<__m128i*>(a1), i1);
            const __m128i q00 = _mm_setr_epi32(int(s.r0[a0[0]]), int(s.r0[a0[1]]), int(s.r0[a0[2]]), int(s.r0[a0[3]]));
            const __m128i q10 = _mm_setr_epi32(int(s.r0[a1[0]]), int(s.r0[a1[1]]), int(s.r0[a1[2]]), int(s.r0[a1[3]]));
            const __m128i q01 = _mm_setr_epi32(int(s.r1[a0[0]]), int(s.r1[a0[1]]), int(s.r1[a0[2]]), int(s.r1[a0[3]]));
            const __m128i q11 = _mm_setr_epi32(int(s.r1[a1[0]]), int(s.r1[a1[1]]), int(s.r1[a1[2]]), int(s.r1[a1[3]]));
            const __m128i seen = _mm_srli_epi32(_mm_or_si128(_mm_or_si128(q00, q10), _mm_or_si128(q01, q11)), 24);
            const __m128i fx = _mm_cvtepu16_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s.cfx + x)));
            const __m128i ifx = _mm_sub_epi32(k256, fx);
            // All four samples opaque give 255 << 16 here too, as the portable shortcut does.
            __m128i a = _mm_srli_epi32(_mm_mullo_epi32(lerp4<24>(q00, q10, q01, q11, fx, ifx, fy, ify), ga), 8);
            if (s.m) {
                int32_t mb;
                std::memcpy(&mb, s.m + x, 4);
                a = div255(_mm_mullo_epi32(a, _mm_cvtepu8_epi32(_mm_cvtsi32_si128(mb))));
            }
            const __m128i paint = _mm_andnot_si128(_mm_cmpeq_epi32(seen, z), _mm_and_si128(in, _mm_cmpgt_epi32(a, thr)));
            if (!_mm_movemask_ps(_mm_castsi128_ps(paint))) continue;
            __m128i col = fillv;
            if (!s.stencil) {
                const __m128i r = _mm_srli_epi32(_mm_add_epi32(lerp4<0>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                const __m128i g = _mm_srli_epi32(_mm_add_epi32(lerp4<8>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                const __m128i b = _mm_srli_epi32(_mm_add_epi32(lerp4<16>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                col = _mm_or_si128(r, _mm_or_si128(_mm_slli_epi32(g, 8), _mm_slli_epi32(b, 16)));
            }
            const __m128 af = _mm_mul_ps(_mm_cvtepi32_ps(a), scale);
            const __m128 opaque = _mm_cmpge_ps(af, full);
            const __m128i ai = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(af, k256f), half));
            __m128i* q = reinterpret_cast<__m128i*>(p + x);
            const __m128i d = _mm_loadu_si128(q);
            __m128i out = blend4(d, col, _mm_shuffle_epi8(ai, spread));
            out = _mm_blendv_epi8(out, _mm_or_si128(col, top), _mm_castps_si128(opaque));
            _mm_storeu_si128(q, _mm_blendv_epi8(d, out, paint));
        }
    }
    imageRowTail(p, x, n, s);
}

// Three samples per pixel: the first two in one 8-byte load, the third alone; 16-bit products (each sum is at
// most 255 * 256).
inline __m128i premul8(__m128i v) {  // two pixels: colour lanes times their alpha, / 255 rounded
    const __m128i al = _mm_shufflehi_epi16(_mm_shufflelo_epi16(v, 0xff), 0xff);
    const __m128i t = _mm_add_epi16(_mm_mullo_epi16(v, al), _mm_set1_epi16(128));
    const __m128i q = _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
    return _mm_blend_epi16(q, v, 0x88);
}

void areaLine(uint16_t* o, int n, const AreaTap* t, const uint32_t* line, bool premul) {
    for (int x = 0; x < n; ++x) {
        const AreaTap& a = t[x];
        if (a.first < 0) { _mm_storel_epi64(reinterpret_cast<__m128i*>(o + size_t(x) * 4), _mm_setzero_si128()); continue; }
        const uint32_t* s = line + a.first;
        __m128i s01 = _mm_cvtepu8_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s)));
        __m128i s2 = _mm_cvtepu8_epi16(_mm_cvtsi32_si128(int(s[2])));
        if (premul) { s01 = premul8(s01); s2 = premul8(s2); }
        const __m128i w01 = _mm_set_epi16(short(a.w[1]), short(a.w[1]), short(a.w[1]), short(a.w[1]), short(a.w[0]),
                                          short(a.w[0]), short(a.w[0]), short(a.w[0]));
        const __m128i m = _mm_mullo_epi16(s01, w01);
        __m128i r = _mm_add_epi16(m, _mm_srli_si128(m, 8));
        r = _mm_add_epi16(r, _mm_mullo_epi16(s2, _mm_set1_epi16(short(a.w[2]))));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(o + size_t(x) * 4), r);
    }
}

void areaRow(uint32_t* p, int n, const uint16_t* a, const uint16_t* b, const uint16_t* c, uint32_t w0, uint32_t w1,
             uint32_t w2) {
    int x = 0;
    const __m128i half = _mm_set1_epi32(32768), z = _mm_setzero_si128();
    const __m128i k0 = _mm_set1_epi32(int(w0)), k1 = _mm_set1_epi32(int(w1)), k2 = _mm_set1_epi32(int(w2));
    for (; x + 2 <= n; x += 2) {
        const size_t i = size_t(x) * 4;
        const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
        const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
        const __m128i vc = _mm_loadu_si128(reinterpret_cast<const __m128i*>(c + i));
        auto sum = [&](__m128i (*widen)(__m128i, __m128i)) {
            __m128i s = _mm_add_epi32(half, _mm_mullo_epi32(widen(va, z), k0));
            s = _mm_add_epi32(s, _mm_mullo_epi32(widen(vb, z), k1));
            s = _mm_add_epi32(s, _mm_mullo_epi32(widen(vc, z), k2));
            return _mm_srli_epi32(s, 16);
        };
        const __m128i lo = sum([](__m128i v, __m128i zz) { return _mm_unpacklo_epi16(v, zz); });
        const __m128i hi = sum([](__m128i v, __m128i zz) { return _mm_unpackhi_epi16(v, zz); });
        const __m128i q16 = _mm_packus_epi32(lo, hi);
        const __m128i q8 = _mm_packus_epi16(q16, z);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(p + x), q8);
    }
    areaRowTail(p, x, n, a, b, c, w0, w1, w2);
}

// m ? a : b, lane by lane.
inline __m128 gradSel(__m128 m, __m128 a, __m128 b) { return _mm_blendv_ps(b, a, m); }
// The lanes where gradPoint's ok(u) holds: not r0 + u * dr < 0, nor u < 0 unextended, nor u > 1 unextended.
inline __m128 gradOk(__m128 u, __m128 vr0, __m128 vdr, __m128 no0, __m128 no1) {
    const __m128 zero = _mm_set1_ps(0.f), one = _mm_set1_ps(1.f);
    __m128 bad = _mm_cmplt_ps(_mm_add_ps(vr0, _mm_mul_ps(u, vdr)), zero);
    bad = _mm_or_ps(bad, _mm_and_ps(_mm_cmplt_ps(u, zero), no0));
    bad = _mm_or_ps(bad, _mm_and_ps(_mm_cmpgt_ps(u, one), no1));
    return _mm_xor_ps(bad, _mm_castsi128_ps(_mm_set1_epi32(-1)));
}

// gradPoint four pixels at a time: the same operations in the same order (no fused multiply-add, as in the
// portable build), each branch a lane mask. The colours are looked up one by one.
void gradRowLanes(uint32_t* o, int x0, int n, float y, const Gradient& g) {
    const double cy = g.ic * y, dy = g.id * y;  // gradPoint's g.ic * y and g.id * y, the same for the row
    const __m128d ia = _mm_set1_pd(g.ia), ib = _mm_set1_pd(g.ib), ie = _mm_set1_pd(g.ie), ifn = _mm_set1_pd(g.ifn);
    const __m128d vcy = _mm_set1_pd(cy), vdy = _mm_set1_pd(dy);
    const __m128 zero = _mm_set1_ps(0.f), one = _mm_set1_ps(1.f), half = _mm_set1_ps(0.5f);
    const __m128 no0 = _mm_castsi128_ps(_mm_set1_epi32(g.extend0 ? 0 : -1));
    const __m128 no1 = _mm_castsi128_ps(_mm_set1_epi32(g.extend1 ? 0 : -1));
    const __m128 box = _mm_castsi128_ps(_mm_set1_epi32(g.hasBBox ? -1 : 0));
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    const __m128 bx0 = _mm_set1_ps(g.bbox[0]), by0 = _mm_set1_ps(g.bbox[1]), bx1 = _mm_set1_ps(g.bbox[2]),
                 by1 = _mm_set1_ps(g.bbox[3]);
    const __m128i iota = _mm_setr_epi32(0, 1, 2, 3);
    const float rx0 = g.c[0], ry0 = g.c[1], r0 = g.c[2];
    const float dcx = g.c[3] - rx0, dcy = g.c[4] - ry0, dr = g.c[5] - r0;
    const bool linear = std::fabs(g.ra) < 1e-9f * (dcx * dcx + dcy * dcy + dr * dr + 1e-30f);
    const __m128 vr0 = _mm_set1_ps(r0), vdr = _mm_set1_ps(dr), vra = _mm_set1_ps(g.ra);
    alignas(16) float tv[4];
    alignas(16) uint32_t outside[4], back[4];
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        const __m128 xf = _mm_add_ps(_mm_cvtepi32_ps(_mm_add_epi32(_mm_set1_epi32(x0 + i), iota)), half);
        const __m128d xl = _mm_cvtps_pd(xf), xh = _mm_cvtps_pd(_mm_movehl_ps(xf, xf));
        const __m128 sx = _mm_movelh_ps(_mm_cvtpd_ps(_mm_add_pd(_mm_add_pd(_mm_mul_pd(ia, xl), vcy), ie)),
                                        _mm_cvtpd_ps(_mm_add_pd(_mm_add_pd(_mm_mul_pd(ia, xh), vcy), ie)));
        const __m128 sy = _mm_movelh_ps(_mm_cvtpd_ps(_mm_add_pd(_mm_add_pd(_mm_mul_pd(ib, xl), vdy), ifn)),
                                        _mm_cvtpd_ps(_mm_add_pd(_mm_add_pd(_mm_mul_pd(ib, xh), vdy), ifn)));
        __m128 out = _mm_or_ps(_mm_or_ps(_mm_cmplt_ps(sx, bx0), _mm_cmpgt_ps(sx, bx1)),
                               _mm_or_ps(_mm_cmplt_ps(sy, by0), _mm_cmpgt_ps(sy, by1)));
        out = _mm_and_ps(out, box);
        __m128 t, bg;
        if (g.type == 2) {
            const __m128 ax = _mm_sub_ps(sx, _mm_set1_ps(g.c[0])), ay = _mm_sub_ps(sy, _mm_set1_ps(g.c[1]));
            t = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(ax, _mm_set1_ps(g.dx)), _mm_mul_ps(ay, _mm_set1_ps(g.dy))),
                           _mm_set1_ps(g.il2));
            const __m128 lt = _mm_cmplt_ps(t, zero);
            bg = _mm_and_ps(lt, no0);
            t = gradSel(lt, zero, t);
            const __m128 gt = _mm_cmpgt_ps(t, one);
            bg = _mm_or_ps(bg, _mm_and_ps(gt, no1));
            t = gradSel(gt, one, t);
        } else {
            const __m128 px = _mm_sub_ps(sx, _mm_set1_ps(rx0)), py = _mm_sub_ps(sy, _mm_set1_ps(ry0));
            const __m128 b = _mm_add_ps(_mm_add_ps(_mm_mul_ps(px, _mm_set1_ps(dcx)), _mm_mul_ps(py, _mm_set1_ps(dcy))),
                                        _mm_mul_ps(vr0, vdr));
            const __m128 cc = _mm_sub_ps(_mm_add_ps(_mm_mul_ps(px, px), _mm_mul_ps(py, py)), _mm_mul_ps(vr0, vr0));
            if (linear) {
                bg = _mm_cmplt_ps(_mm_and_ps(b, absMask), _mm_set1_ps(1e-12f));
                t = _mm_div_ps(cc, _mm_mul_ps(_mm_set1_ps(2.f), b));
                bg = _mm_or_ps(bg, _mm_andnot_ps(gradOk(t, vr0, vdr, no0, no1), _mm_castsi128_ps(_mm_set1_epi32(-1))));
            } else {
                const __m128 disc = _mm_sub_ps(_mm_mul_ps(b, b), _mm_mul_ps(vra, cc));
                bg = _mm_cmplt_ps(disc, zero);
                const __m128 sq = _mm_sqrt_ps(disc);
                const __m128 t1 = _mm_div_ps(_mm_add_ps(b, sq), vra), t2 = _mm_div_ps(_mm_sub_ps(b, sq), vra);
                const __m128 sw = _mm_cmplt_ps(t1, t2);  // larger first
                const __m128 hi = gradSel(sw, t2, t1), lo = gradSel(sw, t1, t2);
                const __m128 ok1 = gradOk(hi, vr0, vdr, no0, no1), ok2 = gradOk(lo, vr0, vdr, no0, no1);
                t = gradSel(ok1, hi, lo);
                bg = _mm_or_ps(bg, _mm_andnot_ps(_mm_or_ps(ok1, ok2), _mm_castsi128_ps(_mm_set1_epi32(-1))));
            }
            const __m128 lt = _mm_cmplt_ps(t, zero), gt = _mm_cmplt_ps(one, t);  // std::clamp(t, 0, 1)
            t = gradSel(lt, zero, gradSel(gt, one, t));
        }
        _mm_store_ps(tv, t);
        _mm_store_ps(reinterpret_cast<float*>(outside), out);
        _mm_store_ps(reinterpret_cast<float*>(back), bg);
        for (int k = 0; k < 4; ++k)
            o[i + k] = outside[k] ? 0 : back[k] ? g.bg : g.lut[lutIndex(tv[k])] | 0xff000000u;
    }
    gradRowTail(o, x0, i, n, y, g);
}

// No step is fused here: a build that fuses the portable arithmetic (FMA enabled for the whole build) gets the
// portable row.
void gradRow(uint32_t* o, int x0, int n, float y, const Gradient& g) {
    static const bool fused = fusesMulAdd();
    if (fused) gradRowTail(o, x0, 0, n, y, g);
    else gradRowLanes(o, x0, n, y, g);
}

// Channel 'sh' of four samples, as floats.
inline __m128 channel4(__m128i q, int sh) {
    return _mm_cvtepi32_ps(_mm_and_si128(_mm_srl_epi32(q, _mm_cvtsi32_si128(sh)), _mm_set1_epi32(0xff)));
}

// x * (1 - f) + y * f, as the portable code writes it.
inline __m128 mix4(__m128 x, __m128 y, __m128 f, __m128 omf) { return _mm_add_ps(_mm_mul_ps(x, omf), _mm_mul_ps(y, f)); }

// sharpenFraction over two fractions as doubles: std::clamp((f - 0.5) * mag + 0.5, 0, 1).
inline __m128d sharpen2(__m128d f, __m128d mag) {
    const __m128d h = _mm_set1_pd(0.5), z = _mm_setzero_pd(), one = _mm_set1_pd(1);
    __m128d r = _mm_add_pd(_mm_mul_pd(_mm_sub_pd(f, h), mag), h);
    r = _mm_blendv_pd(r, z, _mm_cmplt_pd(r, z));
    return _mm_blendv_pd(r, one, _mm_cmpgt_pd(r, one));
}

inline __m128 sharpen4(__m128 f, double mag) {
    const __m128d m = _mm_set1_pd(mag);
    const __m128d lo = sharpen2(_mm_cvtps_pd(f), m), hi = sharpen2(_mm_cvtps_pd(_mm_movehl_ps(f, f)), m);
    return _mm_movelh_ps(_mm_cvtpd_ps(lo), _mm_cvtpd_ps(hi));
}

// u < 0 || u >= 1 || v < 0 || v >= 1, two pixels.
inline __m128d outside2(__m128d u, __m128d v) {
    const __m128d z = _mm_setzero_pd(), one = _mm_set1_pd(1);
    return _mm_or_pd(_mm_or_pd(_mm_cmplt_pd(u, z), _mm_cmpge_pd(u, one)), _mm_or_pd(_mm_cmplt_pd(v, z), _mm_cmpge_pd(v, one)));
}

// imagePixel four pixels a step, the portable arithmetic lane by lane; u and v summed one pixel at a time.
void sampleRowLanes(uint32_t* col, float* a, int n, const ImageSample& s) {
    double u = s.u, v = s.v;
    const __m128d dlw = _mm_set1_pd(double(s.lw)), dlh = _mm_set1_pd(double(s.lh)), h = _mm_set1_pd(0.5), one = _mm_set1_pd(1);
    const __m128i wmax = _mm_set1_epi32(s.lw - 1), hmax = _mm_set1_epi32(s.lh - 1), z32 = _mm_setzero_si128();
    const __m128i one32 = _mm_set1_epi32(1);
    const __m128 onef = _mm_set1_ps(1), k255 = _mm_set1_ps(255), ga = _mm_set1_ps(s.alpha), minCov = _mm_set1_ps(kMinCov);
    const __m128 halff = _mm_set1_ps(.5f), all = _mm_castsi128_ps(_mm_set1_epi32(-1));
    const bool shU = s.crisp && s.magU > 1, shV = s.crisp && s.magV > 1;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        alignas(16) double us[4], vs[4];
        for (int k = 0; k < 4; ++k, u += s.du, v += s.dv) us[k] = u, vs[k] = v;
        const __m128d u0 = _mm_load_pd(us), u1 = _mm_load_pd(us + 2), v0 = _mm_load_pd(vs), v1 = _mm_load_pd(vs + 2);
        const __m128 outside = _mm_shuffle_ps(_mm_castpd_ps(outside2(u0, v0)), _mm_castpd_ps(outside2(u1, v1)), _MM_SHUFFLE(2, 0, 2, 0));
        if (_mm_movemask_ps(outside) == 0xf) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(col + i), z32);
            _mm_storeu_ps(a + i, _mm_setzero_ps());
            continue;
        }
        const __m128 sx = _mm_movelh_ps(_mm_cvtpd_ps(_mm_sub_pd(_mm_mul_pd(u0, dlw), h)), _mm_cvtpd_ps(_mm_sub_pd(_mm_mul_pd(u1, dlw), h)));
        const __m128 sy = _mm_movelh_ps(_mm_cvtpd_ps(_mm_sub_pd(_mm_mul_pd(_mm_sub_pd(one, v0), dlh), h)),
                                        _mm_cvtpd_ps(_mm_sub_pd(_mm_mul_pd(_mm_sub_pd(one, v1), dlh), h)));
        const __m128i ix = _mm_cvttps_epi32(_mm_floor_ps(sx)), iy = _mm_cvttps_epi32(_mm_floor_ps(sy));
        __m128 fx = _mm_sub_ps(sx, _mm_cvtepi32_ps(ix)), fy = _mm_sub_ps(sy, _mm_cvtepi32_ps(iy));
        if (shU) fx = sharpen4(fx, s.magU);
        if (shV) fy = sharpen4(fy, s.magV);
        alignas(16) int32_t x0[4], x1[4], y0[4], y1[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(x0), _mm_max_epi32(_mm_min_epi32(ix, wmax), z32));
        _mm_store_si128(reinterpret_cast<__m128i*>(x1), _mm_max_epi32(_mm_min_epi32(_mm_add_epi32(ix, one32), wmax), z32));
        _mm_store_si128(reinterpret_cast<__m128i*>(y0), _mm_max_epi32(_mm_min_epi32(iy, hmax), z32));
        _mm_store_si128(reinterpret_cast<__m128i*>(y1), _mm_max_epi32(_mm_min_epi32(_mm_add_epi32(iy, one32), hmax), z32));
        alignas(16) uint32_t t00[4], t10[4], t01[4], t11[4];
        for (int k = 0; k < 4; ++k) {
            const uint32_t* r0 = s.src + size_t(y0[k]) * size_t(s.lw);
            const uint32_t* r1 = s.src + size_t(y1[k]) * size_t(s.lw);
            t00[k] = r0[x0[k]], t10[k] = r0[x1[k]], t01[k] = r1[x0[k]], t11[k] = r1[x1[k]];
        }
        const __m128i q00 = _mm_load_si128(reinterpret_cast<const __m128i*>(t00)), q10 = _mm_load_si128(reinterpret_cast<const __m128i*>(t10));
        const __m128i q01 = _mm_load_si128(reinterpret_cast<const __m128i*>(t01)), q11 = _mm_load_si128(reinterpret_cast<const __m128i*>(t11));
        const __m128 omfx = _mm_sub_ps(onef, fx), omfy = _mm_sub_ps(onef, fy);
        __m128 c[4];
        for (int k = s.stencil ? 3 : 0; k < 4; ++k) {
            const __m128 ta = mix4(channel4(q00, 8 * k), channel4(q10, 8 * k), fx, omfx);
            const __m128 tb = mix4(channel4(q01, 8 * k), channel4(q11, 8 * k), fx, omfx);
            c[k] = mix4(ta, tb, fy, omfy);
        }
        __m128 al = _mm_mul_ps(_mm_div_ps(c[3], k255), ga);
        if (s.m) {
            int32_t mb;
            std::memcpy(&mb, s.m + i, 4);
            al = _mm_mul_ps(al, _mm_div_ps(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(mb))), k255));
        }
        const __m128i keep = _mm_castps_si128(_mm_andnot_ps(_mm_or_ps(outside, _mm_cmple_ps(al, minCov)), all));
        __m128i cv = _mm_set1_epi32(int32_t(s.fill));
        if (!s.stencil)
            cv = _mm_or_si128(_mm_or_si128(_mm_cvttps_epi32(_mm_add_ps(c[0], halff)), _mm_slli_epi32(_mm_cvttps_epi32(_mm_add_ps(c[1], halff)), 8)),
                              _mm_slli_epi32(_mm_cvttps_epi32(_mm_add_ps(c[2], halff)), 16));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(col + i), _mm_and_si128(cv, keep));
        _mm_storeu_ps(a + i, _mm_and_ps(al, _mm_castsi128_ps(keep)));
    }
    sampleRowTail(col, a, i, n, u, v, s);
}

// No step is fused here: a build that fuses the portable arithmetic gets the portable row.
void sampleRow(uint32_t* col, float* a, int n, const ImageSample& s) {
    static const bool fused = fusesMulAdd();
    if (fused) sampleRowPortable(col, a, n, s);
    else sampleRowLanes(col, a, n, s);
}

const Kernels kSse41{spanOpaque, blockOpaque, spanMasked, blockMasked, maskBlock, prefix16, imageRow, areaLine, areaRow, gradRow, sampleRow};

}  // namespace
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

// Outside the region above: runs on any x86 CPU.
const Kernels* sse41Kernels() { return &kSse41; }
#else
const Kernels* sse41Kernels() { return nullptr; }
#endif

}  // namespace leyenda::rk
