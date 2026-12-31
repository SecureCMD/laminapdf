// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The x86-64-v3 (AVX2) build of the rasterizer kernels: 8 pixels per step. Runs only on CPUs that have the
// instructions (see rk::best). GCC and Clang build it under a target pragma, MSVC with /arch:AVX2 for this file
// alone (core/CMakeLists.txt). FMA is deliberately not enabled: the portable x86 code does not fuse, and every
// build must give its bytes.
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
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
namespace {
#include "raster/rkernels_scalar.inc"

// d = (d * (256 - ai) + c * ai + 128) >> 8 per colour channel as blendChannel, alpha forced opaque, 8 pixels.
// The unpacks and the pack work inside each 128-bit half, so pixels come back in their own order.
inline __m256i blend8(__m256i d, __m256i c, __m256i ai) {
    const __m256i z = _mm256_setzero_si256(), k256 = _mm256_set1_epi16(256);
    const __m256i ail = _mm256_unpacklo_epi8(ai, z), aih = _mm256_unpackhi_epi8(ai, z);
    __m256i lo = _mm256_mullo_epi16(_mm256_unpacklo_epi8(d, z), _mm256_sub_epi16(k256, ail));
    __m256i hi = _mm256_mullo_epi16(_mm256_unpackhi_epi8(d, z), _mm256_sub_epi16(k256, aih));
    lo = _mm256_add_epi16(lo, _mm256_mullo_epi16(_mm256_unpacklo_epi8(c, z), ail));
    hi = _mm256_add_epi16(hi, _mm256_mullo_epi16(_mm256_unpackhi_epi8(c, z), aih));
    const __m256i half = _mm256_set1_epi16(128);  // rounded to the nearest
    __m256i r =
        _mm256_packus_epi16(_mm256_srli_epi16(_mm256_add_epi16(lo, half), 8), _mm256_srli_epi16(_mm256_add_epi16(hi, half), 8));
    // unchanged though painted (ai > 0, c != d): one level toward c (blendChannel)
    const __m256i still = _mm256_andnot_si256(_mm256_cmpeq_epi8(ai, z), _mm256_cmpeq_epi8(r, d));
    const __m256i cle = _mm256_cmpeq_epi8(_mm256_max_epu8(c, d), d), dle = _mm256_cmpeq_epi8(_mm256_max_epu8(c, d), c);
    r = _mm256_sub_epi8(r, _mm256_andnot_si256(cle, still));  // c > d: + 1
    r = _mm256_add_epi8(r, _mm256_andnot_si256(dle, still));  // d > c: - 1
    return _mm256_or_si256(r, _mm256_set1_epi32(int(0xff000000u)));
}

inline __m256i spreadMask() {
    return _mm256_setr_epi8(0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12, 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12,
                            12, 12, 12);
}

// Coverage of 8 running sums: min(1, |s|), or the even-odd fold of |s|.
inline __m256 coverage8(__m256 s, bool eo) {
    const __m256 one = _mm256_set1_ps(1.f), two = _mm256_set1_ps(2.f), half = _mm256_set1_ps(0.5f);
    __m256 a = _mm256_and_ps(s, _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff)));
    if (eo) {
        a = _mm256_sub_ps(a, _mm256_mul_ps(two, _mm256_floor_ps(_mm256_mul_ps(a, half))));
        return _mm256_blendv_ps(a, _mm256_sub_ps(two, a), _mm256_cmp_ps(a, one, _CMP_GT_OQ));
    }
    return _mm256_min_ps(a, one);
}

void spanOpaque(uint32_t* p, int n, uint32_t c, float a) {
    int x = 0;
    if (a < 0.996f) {
        const uint8_t ai = uint8_t(uint32_t(a * 256.f + 0.5f));
        const __m256i cv = _mm256_set1_epi32(int(c)), av = _mm256_set1_epi8(char(ai));
        for (; x + 8 <= n; x += 8) {
            __m256i* q = reinterpret_cast<__m256i*>(p + x);
            _mm256_storeu_si256(q, blend8(_mm256_loadu_si256(q), cv, av));
        }
    }
    spanOpaqueTail(p, x, n, c, a);
}

bool blockOpaque(uint32_t* p, const float* sums, bool eo, uint32_t c, float alpha) {
    const __m256 half = _mm256_set1_ps(0.5f), k256 = _mm256_set1_ps(256.f);
    const __m256 minCov = _mm256_set1_ps(kMinCov), full = _mm256_set1_ps(0.996f), al = _mm256_set1_ps(alpha);
    const __m256i cv = _mm256_set1_epi32(int(c)), cOpaque = _mm256_set1_epi32(int(c | 0xff000000u));
    const __m256i spread = spreadMask();
    for (int i = 0; i < 16; i += 8) {
        __m256 a = coverage8(_mm256_loadu_ps(sums + i), eo);
        const __m256 paint = _mm256_cmp_ps(a, minCov, _CMP_GT_OQ);
        if (!_mm256_movemask_ps(paint)) continue;
        a = _mm256_mul_ps(a, al);
        const __m256 opaque = _mm256_cmp_ps(a, full, _CMP_GE_OQ);
        const __m256i ai = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(a, k256), half));
        __m256i* q = reinterpret_cast<__m256i*>(p + i);
        const __m256i d = _mm256_loadu_si256(q);
        __m256i r = blend8(d, cv, _mm256_shuffle_epi8(ai, spread));
        r = _mm256_blendv_epi8(r, cOpaque, _mm256_castps_si256(opaque));
        _mm256_storeu_si256(q, _mm256_blendv_epi8(d, r, _mm256_castps_si256(paint)));
    }
    return true;
}

void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) {
    int x = 0;
    const __m256 av = _mm256_set1_ps(a), k255 = _mm256_set1_ps(255.f), k256 = _mm256_set1_ps(256.f);
    const __m256 half = _mm256_set1_ps(0.5f), full = _mm256_set1_ps(0.996f);
    const __m256i cv = _mm256_set1_epi32(int(c)), cOpaque = _mm256_set1_epi32(int(c | 0xff000000u));
    const __m256i spread = spreadMask(), z = _mm256_setzero_si256();
    for (; x + 8 <= n; x += 8) {
        uint64_t m8;
        memcpy(&m8, m + x, 8);
        if (!m8) continue;
        __m256i* q = reinterpret_cast<__m256i*>(p + x);
        if (m8 == ~uint64_t(0) && a >= 0.9961f) { _mm256_storeu_si256(q, cOpaque); continue; }
        const __m256i mi = _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(m + x)));
        const __m256 aa = _mm256_div_ps(_mm256_mul_ps(av, _mm256_cvtepi32_ps(mi)), k255);
        const __m256i ai = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(aa, k256), half));
        const __m256i d = _mm256_loadu_si256(q);
        __m256i r = blend8(d, cv, _mm256_shuffle_epi8(ai, spread));
        r = _mm256_blendv_epi8(r, cOpaque, _mm256_castps_si256(_mm256_cmp_ps(aa, full, _CMP_GE_OQ)));
        _mm256_storeu_si256(q, _mm256_blendv_epi8(r, d, _mm256_cmpeq_epi32(mi, z)));
    }
    spanMaskedTail(p, m, x, n, c, a);
}

bool blockMasked(uint32_t* p, const uint8_t* m, const float* sums, bool eo, uint32_t c, float alpha) {
    const __m256 half = _mm256_set1_ps(0.5f), k255 = _mm256_set1_ps(255.f), k256 = _mm256_set1_ps(256.f);
    const __m256 minCov = _mm256_set1_ps(kMinCov), full = _mm256_set1_ps(0.996f), al = _mm256_set1_ps(alpha);
    const __m256i cv = _mm256_set1_epi32(int(c)), cOpaque = _mm256_set1_epi32(int(c | 0xff000000u));
    const __m256i spread = spreadMask();
    const __m128i m16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(m));
    if (_mm_testz_si128(m16, m16)) return true;  // fully clipped out
    const __m256i mq[2] = {_mm256_cvtepu8_epi32(m16), _mm256_cvtepu8_epi32(_mm_srli_si128(m16, 8))};
    for (int i = 0; i < 16; i += 8) {
        __m256 a = coverage8(_mm256_loadu_ps(sums + i), eo);
        const __m256 paint = _mm256_cmp_ps(a, minCov, _CMP_GT_OQ);
        if (!_mm256_movemask_ps(paint)) continue;
        a = _mm256_mul_ps(_mm256_mul_ps(a, al), _mm256_div_ps(_mm256_cvtepi32_ps(mq[i / 8]), k255));
        const __m256i ai = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(a, k256), half));
        __m256i* q = reinterpret_cast<__m256i*>(p + i);
        const __m256i d = _mm256_loadu_si256(q);
        __m256i r = blend8(d, cv, _mm256_shuffle_epi8(ai, spread));
        r = _mm256_blendv_epi8(r, cOpaque, _mm256_castps_si256(_mm256_cmp_ps(a, full, _CMP_GE_OQ)));
        _mm256_storeu_si256(q, _mm256_blendv_epi8(d, r, _mm256_castps_si256(paint)));
    }
    return true;
}

// byte = min(1, coverage) * (parent / 255) * 255 + 0.5, multiply and add apart as in the portable code here;
// 0 where coverage is at most kMinCov.
bool maskBlock(uint8_t* o, const uint8_t* q, const float* sums, bool eo) {
    const __m256 one = _mm256_set1_ps(1.f), half = _mm256_set1_ps(0.5f), k255 = _mm256_set1_ps(255.f);
    const __m256 minCov = _mm256_set1_ps(kMinCov);
    const __m128i q16 = q ? _mm_loadu_si128(reinterpret_cast<const __m128i*>(q)) : _mm_setzero_si128();
    const __m256i qv[2] = {_mm256_cvtepu8_epi32(q16), _mm256_cvtepu8_epi32(_mm_srli_si128(q16, 8))};
    __m256i out[2];
    for (int i = 0; i < 16; i += 8) {
        const __m256 a = coverage8(_mm256_loadu_ps(sums + i), eo);
        const __m256 paint = _mm256_cmp_ps(a, minCov, _CMP_GT_OQ);
        __m256 y = _mm256_min_ps(a, one);
        y = q ? _mm256_mul_ps(y, _mm256_div_ps(_mm256_cvtepi32_ps(qv[i / 8]), k255)) : _mm256_mul_ps(y, one);
        const __m256i u = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(y, k255), half));
        out[i / 8] = _mm256_and_si256(u, _mm256_castps_si256(paint));
    }
    const __m128i lo = _mm_packus_epi32(_mm256_castsi256_si128(out[0]), _mm256_extracti128_si256(out[0], 1));
    const __m128i hi = _mm_packus_epi32(_mm256_castsi256_si128(out[1]), _mm256_extracti128_si256(out[1], 1));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(o), _mm_packus_epi16(lo, hi));
    return true;
}

// The running sums stay 4 wide: the carry chain is the dependency, and the 4-wide association is the one every
// build shares.
float prefix16(float* row, float s, float* sums) {
    const __m128 z = _mm_setzero_ps();
    __m128 carry = _mm_set1_ps(s);
    for (int i = 0; i < 16; i += 4) {
        __m128 v = _mm_loadu_ps(row + i);
        v = _mm_add_ps(v, _mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(v), 4)));
        v = _mm_add_ps(v, _mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(v), 8)));
        v = _mm_add_ps(carry, v);
        _mm_storeu_ps(sums + i, v);
        _mm_storeu_ps(row + i, z);
        carry = _mm_shuffle_ps(v, v, 0xFF);
    }
    return _mm_cvtss_f32(carry);
}

// Exact x / 255 of each 32-bit lane: (x * 0x80808081) >> 39, which holds for every 32-bit x.
inline __m256i div255(__m256i x) {
    const __m256i k = _mm256_set1_epi32(int(0x80808081u));
    const __m256i even = _mm256_srli_epi64(_mm256_mul_epu32(x, k), 39);
    const __m256i odd = _mm256_slli_epi64(_mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(x, 32), k), 39), 32);
    return _mm256_blend_epi32(even, odd, 0xAA);
}

// imageLerp of channel K for 8 pixels; every product fits 32 bits.
template <int K>
inline __m256i lerp8(__m256i q00, __m256i q10, __m256i q01, __m256i q11, __m256i fx, __m256i ifx, __m256i fy,
                     __m256i ify) {
    const __m256i ff = _mm256_set1_epi32(0xff);
    auto ch = [&](__m256i q) { return _mm256_and_si256(_mm256_srli_epi32(q, K), ff); };
    const __m256i t0 = _mm256_add_epi32(_mm256_mullo_epi32(ch(q00), ifx), _mm256_mullo_epi32(ch(q10), fx));
    const __m256i t1 = _mm256_add_epi32(_mm256_mullo_epi32(ch(q01), ifx), _mm256_mullo_epi32(ch(q11), fx));
    return _mm256_add_epi32(_mm256_mullo_epi32(t0, ify), _mm256_mullo_epi32(t1, fy));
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
    const __m128i fy = _mm_set1_epi16(short(s.fy)), ify = _mm_set1_epi16(short(256 - s.fy));
    const __m256i none = _mm256_set1_epi32(-1);
    const int* r0 = reinterpret_cast<const int*>(s.r0);
    const int* r1 = reinterpret_cast<const int*>(s.r1);
    for (; x + 8 <= n; x += 8) {
        __m256i i0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s.cx0 + x));
        const __m256i in = _mm256_cmpgt_epi32(i0, none);
        if (!_mm256_movemask_ps(_mm256_castsi256_ps(in))) continue;
        i0 = _mm256_and_si256(i0, in);
        const __m256i i1 = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(s.cx1 + x)), in);
        const __m256i q00 = _mm256_i32gather_epi32(r0, i0, 4), q10 = _mm256_i32gather_epi32(r0, i1, 4);
        const __m256i q01 = _mm256_i32gather_epi32(r1, i0, 4), q11 = _mm256_i32gather_epi32(r1, i1, 4);
        const __m128i f8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.cfx + x));
        const __m128i lo = opaque4(_mm256_castsi256_si128(q00), _mm256_castsi256_si128(q10), _mm256_castsi256_si128(q01),
                                   _mm256_castsi256_si128(q11), f8, fy, ify);
        const __m128i hi = opaque4(_mm256_extracti128_si256(q00, 1), _mm256_extracti128_si256(q10, 1),
                                   _mm256_extracti128_si256(q01, 1), _mm256_extracti128_si256(q11, 1),
                                   _mm_srli_si128(f8, 8), fy, ify);
        __m256i* q = reinterpret_cast<__m256i*>(p + x);
        _mm256_storeu_si256(q, _mm256_blendv_epi8(_mm256_loadu_si256(q), _mm256_set_m128i(hi, lo), in));
    }
    imageRowTail(p, x, n, s);
}

void imageRow(uint32_t* p, int n, const ImageRow& s) {
    if (s.opaque) return imageRowOpaque(p, n, s);
    int x = 0;
    if (s.ga <= 256) {  // (a16 * ga) fits 32 bits
        const __m256i fy = _mm256_set1_epi32(int(s.fy)), ify = _mm256_set1_epi32(int(256 - s.fy));
        const __m256i ga = _mm256_set1_epi32(int(s.ga)), k256 = _mm256_set1_epi32(256), none = _mm256_set1_epi32(-1);
        const __m256i z = _mm256_setzero_si256(), thr = _mm256_set1_epi32(int((255u << 16) / 256));
        const __m256i rnd = _mm256_set1_epi32(32768), fillv = _mm256_set1_epi32(int(s.fill));
        const __m256i top = _mm256_set1_epi32(int(0xff000000u)), spread = spreadMask();
        const __m256 scale = _mm256_set1_ps(1.f / (255.f * 65536.f)), full = _mm256_set1_ps(0.996f);
        const __m256 k256f = _mm256_set1_ps(256.f), half = _mm256_set1_ps(0.5f);
        const int* r0 = reinterpret_cast<const int*>(s.r0);
        const int* r1 = reinterpret_cast<const int*>(s.r1);
        for (; x + 8 <= n; x += 8) {
            __m256i i0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s.cx0 + x));
            const __m256i in = _mm256_cmpgt_epi32(i0, none);
            if (!_mm256_movemask_ps(_mm256_castsi256_ps(in))) continue;
            i0 = _mm256_and_si256(i0, in);  // pixels outside read column 0, and are not painted
            const __m256i i1 = _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(s.cx1 + x)), in);
            const __m256i q00 = _mm256_i32gather_epi32(r0, i0, 4), q10 = _mm256_i32gather_epi32(r0, i1, 4);
            const __m256i q01 = _mm256_i32gather_epi32(r1, i0, 4), q11 = _mm256_i32gather_epi32(r1, i1, 4);
            const __m256i seen =
                _mm256_srli_epi32(_mm256_or_si256(_mm256_or_si256(q00, q10), _mm256_or_si256(q01, q11)), 24);
            const __m256i fx = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s.cfx + x)));
            const __m256i ifx = _mm256_sub_epi32(k256, fx);
            // All four samples opaque give 255 << 16 here too, as the portable shortcut does.
            __m256i a = _mm256_srli_epi32(_mm256_mullo_epi32(lerp8<24>(q00, q10, q01, q11, fx, ifx, fy, ify), ga), 8);
            if (s.m)
                a = div255(_mm256_mullo_epi32(
                    a, _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(s.m + x)))));
            const __m256i paint =
                _mm256_andnot_si256(_mm256_cmpeq_epi32(seen, z), _mm256_and_si256(in, _mm256_cmpgt_epi32(a, thr)));
            if (!_mm256_movemask_ps(_mm256_castsi256_ps(paint))) continue;
            __m256i col = fillv;
            if (!s.stencil) {
                const __m256i r =
                    _mm256_srli_epi32(_mm256_add_epi32(lerp8<0>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                const __m256i g =
                    _mm256_srli_epi32(_mm256_add_epi32(lerp8<8>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                const __m256i b =
                    _mm256_srli_epi32(_mm256_add_epi32(lerp8<16>(q00, q10, q01, q11, fx, ifx, fy, ify), rnd), 16);
                col = _mm256_or_si256(r, _mm256_or_si256(_mm256_slli_epi32(g, 8), _mm256_slli_epi32(b, 16)));
            }
            const __m256 af = _mm256_mul_ps(_mm256_cvtepi32_ps(a), scale);
            const __m256 opaque = _mm256_cmp_ps(af, full, _CMP_GE_OQ);
            const __m256i ai = _mm256_cvttps_epi32(_mm256_add_ps(_mm256_mul_ps(af, k256f), half));
            __m256i* q = reinterpret_cast<__m256i*>(p + x);
            const __m256i d = _mm256_loadu_si256(q);
            __m256i out = blend8(d, col, _mm256_shuffle_epi8(ai, spread));
            out = _mm256_blendv_epi8(out, _mm256_or_si256(col, top), _mm256_castps_si256(opaque));
            _mm256_storeu_si256(q, _mm256_blendv_epi8(d, out, paint));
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

// gradPoint eight pixels at a time: the same operations in the same order (no fused multiply-add, as in the
// portable build), each branch a lane mask. The colours are looked up one by one.
#define CMPLT(a, b) _mm256_cmp_ps(a, b, _CMP_LT_OQ)
#define CMPGT(a, b) _mm256_cmp_ps(a, b, _CMP_GT_OQ)
// m ? a : b, lane by lane.
inline __m256 gradSel(__m256 m, __m256 a, __m256 b) { return _mm256_blendv_ps(b, a, m); }
// The lanes where gradPoint's ok(u) holds: not r0 + u * dr < 0, nor u < 0 unextended, nor u > 1 unextended.
inline __m256 gradOk(__m256 u, __m256 vr0, __m256 vdr, __m256 no0, __m256 no1) {
    const __m256 zero = _mm256_set1_ps(0.f), one = _mm256_set1_ps(1.f);
    __m256 bad = CMPLT(_mm256_add_ps(vr0, _mm256_mul_ps(u, vdr)), zero);
    bad = _mm256_or_ps(bad, _mm256_and_ps(CMPLT(u, zero), no0));
    bad = _mm256_or_ps(bad, _mm256_and_ps(CMPGT(u, one), no1));
    return _mm256_xor_ps(bad, _mm256_castsi256_ps(_mm256_set1_epi32(-1)));
}

void gradRowLanes(uint32_t* o, int x0, int n, float y, const Gradient& g) {
    const double cy = g.ic * y, dy = g.id * y;  // gradPoint's g.ic * y and g.id * y, the same for the row
    const __m256d ia = _mm256_set1_pd(g.ia), ib = _mm256_set1_pd(g.ib), ie = _mm256_set1_pd(g.ie), ifn = _mm256_set1_pd(g.ifn);
    const __m256d vcy = _mm256_set1_pd(cy), vdy = _mm256_set1_pd(dy);
    const __m256 zero = _mm256_set1_ps(0.f), one = _mm256_set1_ps(1.f), half = _mm256_set1_ps(0.5f);
    const __m256 no0 = _mm256_castsi256_ps(_mm256_set1_epi32(g.extend0 ? 0 : -1));
    const __m256 no1 = _mm256_castsi256_ps(_mm256_set1_epi32(g.extend1 ? 0 : -1));
    const __m256 box = _mm256_castsi256_ps(_mm256_set1_epi32(g.hasBBox ? -1 : 0));
    const __m256 absMask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff));
    const __m256 bx0 = _mm256_set1_ps(g.bbox[0]), by0 = _mm256_set1_ps(g.bbox[1]), bx1 = _mm256_set1_ps(g.bbox[2]),
                 by1 = _mm256_set1_ps(g.bbox[3]);
    const __m256i iota = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const float rx0 = g.c[0], ry0 = g.c[1], r0 = g.c[2];
    const float dcx = g.c[3] - rx0, dcy = g.c[4] - ry0, dr = g.c[5] - r0;
    const bool linear = std::fabs(g.ra) < 1e-9f * (dcx * dcx + dcy * dcy + dr * dr + 1e-30f);
    const __m256 vr0 = _mm256_set1_ps(r0), vdr = _mm256_set1_ps(dr), vra = _mm256_set1_ps(g.ra);
    alignas(32) float tv[8];
    alignas(32) uint32_t outside[8], back[8];
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        const __m256 xf = _mm256_add_ps(_mm256_cvtepi32_ps(_mm256_add_epi32(_mm256_set1_epi32(x0 + i), iota)), half);
        const __m256d xl = _mm256_cvtps_pd(_mm256_castps256_ps128(xf)), xh = _mm256_cvtps_pd(_mm256_extractf128_ps(xf, 1));
        const __m256 sx = _mm256_set_m128(_mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(ia, xh), vcy), ie)),
                                          _mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(ia, xl), vcy), ie)));
        const __m256 sy = _mm256_set_m128(_mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(ib, xh), vdy), ifn)),
                                          _mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(ib, xl), vdy), ifn)));
        __m256 out = _mm256_or_ps(_mm256_or_ps(CMPLT(sx, bx0), CMPGT(sx, bx1)),
                               _mm256_or_ps(CMPLT(sy, by0), CMPGT(sy, by1)));
        out = _mm256_and_ps(out, box);
        __m256 t, bg;
        if (g.type == 2) {
            const __m256 ax = _mm256_sub_ps(sx, _mm256_set1_ps(g.c[0])), ay = _mm256_sub_ps(sy, _mm256_set1_ps(g.c[1]));
            t = _mm256_mul_ps(_mm256_add_ps(_mm256_mul_ps(ax, _mm256_set1_ps(g.dx)), _mm256_mul_ps(ay, _mm256_set1_ps(g.dy))),
                           _mm256_set1_ps(g.il2));
            const __m256 lt = CMPLT(t, zero);
            bg = _mm256_and_ps(lt, no0);
            t = gradSel(lt, zero, t);
            const __m256 gt = CMPGT(t, one);
            bg = _mm256_or_ps(bg, _mm256_and_ps(gt, no1));
            t = gradSel(gt, one, t);
        } else {
            const __m256 px = _mm256_sub_ps(sx, _mm256_set1_ps(rx0)), py = _mm256_sub_ps(sy, _mm256_set1_ps(ry0));
            const __m256 b = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(px, _mm256_set1_ps(dcx)), _mm256_mul_ps(py, _mm256_set1_ps(dcy))),
                                        _mm256_mul_ps(vr0, vdr));
            const __m256 cc = _mm256_sub_ps(_mm256_add_ps(_mm256_mul_ps(px, px), _mm256_mul_ps(py, py)), _mm256_mul_ps(vr0, vr0));
            if (linear) {
                bg = CMPLT(_mm256_and_ps(b, absMask), _mm256_set1_ps(1e-12f));
                t = _mm256_div_ps(cc, _mm256_mul_ps(_mm256_set1_ps(2.f), b));
                bg = _mm256_or_ps(bg, _mm256_andnot_ps(gradOk(t, vr0, vdr, no0, no1), _mm256_castsi256_ps(_mm256_set1_epi32(-1))));
            } else {
                const __m256 disc = _mm256_sub_ps(_mm256_mul_ps(b, b), _mm256_mul_ps(vra, cc));
                bg = CMPLT(disc, zero);
                const __m256 sq = _mm256_sqrt_ps(disc);
                const __m256 t1 = _mm256_div_ps(_mm256_add_ps(b, sq), vra), t2 = _mm256_div_ps(_mm256_sub_ps(b, sq), vra);
                const __m256 sw = CMPLT(t1, t2);  // larger first
                const __m256 hi = gradSel(sw, t2, t1), lo = gradSel(sw, t1, t2);
                const __m256 ok1 = gradOk(hi, vr0, vdr, no0, no1), ok2 = gradOk(lo, vr0, vdr, no0, no1);
                t = gradSel(ok1, hi, lo);
                bg = _mm256_or_ps(bg, _mm256_andnot_ps(_mm256_or_ps(ok1, ok2), _mm256_castsi256_ps(_mm256_set1_epi32(-1))));
            }
            const __m256 lt = CMPLT(t, zero), gt = CMPLT(one, t);  // std::clamp(t, 0, 1)
            t = gradSel(lt, zero, gradSel(gt, one, t));
        }
        _mm256_store_ps(tv, t);
        _mm256_store_ps(reinterpret_cast<float*>(outside), out);
        _mm256_store_ps(reinterpret_cast<float*>(back), bg);
        for (int k = 0; k < 8; ++k)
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
#undef CMPLT
#undef CMPGT

// Channel 'sh' of eight samples, as floats.
inline __m256 channel8(__m256i q, int sh) {
    return _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srl_epi32(q, _mm_cvtsi32_si128(sh)), _mm256_set1_epi32(0xff)));
}

// x * (1 - f) + y * f, as the portable code writes it.
inline __m256 mix8(__m256 x, __m256 y, __m256 f, __m256 omf) {
    return _mm256_add_ps(_mm256_mul_ps(x, omf), _mm256_mul_ps(y, f));
}

// sharpenFraction over four fractions as doubles: std::clamp((f - 0.5) * mag + 0.5, 0, 1).
inline __m256d sharpen4d(__m256d f, __m256d mag) {
    const __m256d h = _mm256_set1_pd(0.5), z = _mm256_setzero_pd(), one = _mm256_set1_pd(1);
    __m256d r = _mm256_add_pd(_mm256_mul_pd(_mm256_sub_pd(f, h), mag), h);
    r = _mm256_blendv_pd(r, z, _mm256_cmp_pd(r, z, _CMP_LT_OQ));
    return _mm256_blendv_pd(r, one, _mm256_cmp_pd(r, one, _CMP_GT_OQ));
}

inline __m256 halves(__m128 lo, __m128 hi) { return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1); }

inline __m256 sharpen8(__m256 f, double mag) {
    const __m256d m = _mm256_set1_pd(mag);
    const __m256d lo = sharpen4d(_mm256_cvtps_pd(_mm256_castps256_ps128(f)), m);
    const __m256d hi = sharpen4d(_mm256_cvtps_pd(_mm256_extractf128_ps(f, 1)), m);
    return halves(_mm256_cvtpd_ps(lo), _mm256_cvtpd_ps(hi));
}

// u < 0 || u >= 1 || v < 0 || v >= 1, four pixels, as four 32-bit lanes.
inline __m128 outside4(__m256d u, __m256d v) {
    const __m256d z = _mm256_setzero_pd(), one = _mm256_set1_pd(1);
    const __m256d o = _mm256_or_pd(_mm256_or_pd(_mm256_cmp_pd(u, z, _CMP_LT_OQ), _mm256_cmp_pd(u, one, _CMP_GE_OQ)),
                                   _mm256_or_pd(_mm256_cmp_pd(v, z, _CMP_LT_OQ), _mm256_cmp_pd(v, one, _CMP_GE_OQ)));
    return _mm256_castps256_ps128(_mm256_permutevar8x32_ps(_mm256_castpd_ps(o), _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
}

inline __m128 sx4(__m256d u, __m256d lw) { return _mm256_cvtpd_ps(_mm256_sub_pd(_mm256_mul_pd(u, lw), _mm256_set1_pd(0.5))); }
inline __m128 sy4(__m256d v, __m256d lh) {
    return _mm256_cvtpd_ps(_mm256_sub_pd(_mm256_mul_pd(_mm256_sub_pd(_mm256_set1_pd(1), v), lh), _mm256_set1_pd(0.5)));
}

// imagePixel eight pixels a step, the portable arithmetic lane by lane; u and v summed one pixel at a time.
void sampleRowLanes(uint32_t* col, float* a, int n, const ImageSample& s) {
    double u = s.u, v = s.v;
    const __m256d dlw = _mm256_set1_pd(double(s.lw)), dlh = _mm256_set1_pd(double(s.lh));
    const __m256i wmax = _mm256_set1_epi32(s.lw - 1), hmax = _mm256_set1_epi32(s.lh - 1), z32 = _mm256_setzero_si256();
    const __m256i one32 = _mm256_set1_epi32(1);
    const __m256 onef = _mm256_set1_ps(1), k255 = _mm256_set1_ps(255), ga = _mm256_set1_ps(s.alpha);
    const __m256 minCov = _mm256_set1_ps(kMinCov), halff = _mm256_set1_ps(.5f), all = _mm256_castsi256_ps(_mm256_set1_epi32(-1));
    const bool shU = s.crisp && s.magU > 1, shV = s.crisp && s.magV > 1;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        alignas(32) double us[8], vs[8];
        for (int k = 0; k < 8; ++k, u += s.du, v += s.dv) us[k] = u, vs[k] = v;
        const __m256d u0 = _mm256_load_pd(us), u1 = _mm256_load_pd(us + 4), v0 = _mm256_load_pd(vs), v1 = _mm256_load_pd(vs + 4);
        const __m256 outside = halves(outside4(u0, v0), outside4(u1, v1));
        if (_mm256_movemask_ps(outside) == 0xff) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(col + i), z32);
            _mm256_storeu_ps(a + i, _mm256_setzero_ps());
            continue;
        }
        const __m256 sx = halves(sx4(u0, dlw), sx4(u1, dlw)), sy = halves(sy4(v0, dlh), sy4(v1, dlh));
        const __m256i ix = _mm256_cvttps_epi32(_mm256_floor_ps(sx)), iy = _mm256_cvttps_epi32(_mm256_floor_ps(sy));
        __m256 fx = _mm256_sub_ps(sx, _mm256_cvtepi32_ps(ix)), fy = _mm256_sub_ps(sy, _mm256_cvtepi32_ps(iy));
        if (shU) fx = sharpen8(fx, s.magU);
        if (shV) fy = sharpen8(fy, s.magV);
        alignas(32) int32_t x0[8], x1[8], y0[8], y1[8];
        _mm256_store_si256(reinterpret_cast<__m256i*>(x0), _mm256_max_epi32(_mm256_min_epi32(ix, wmax), z32));
        _mm256_store_si256(reinterpret_cast<__m256i*>(x1), _mm256_max_epi32(_mm256_min_epi32(_mm256_add_epi32(ix, one32), wmax), z32));
        _mm256_store_si256(reinterpret_cast<__m256i*>(y0), _mm256_max_epi32(_mm256_min_epi32(iy, hmax), z32));
        _mm256_store_si256(reinterpret_cast<__m256i*>(y1), _mm256_max_epi32(_mm256_min_epi32(_mm256_add_epi32(iy, one32), hmax), z32));
        alignas(32) uint32_t t00[8], t10[8], t01[8], t11[8];
        for (int k = 0; k < 8; ++k) {
            const uint32_t* r0 = s.src + size_t(y0[k]) * size_t(s.lw);
            const uint32_t* r1 = s.src + size_t(y1[k]) * size_t(s.lw);
            t00[k] = r0[x0[k]], t10[k] = r0[x1[k]], t01[k] = r1[x0[k]], t11[k] = r1[x1[k]];
        }
        const __m256i q00 = _mm256_load_si256(reinterpret_cast<const __m256i*>(t00)), q10 = _mm256_load_si256(reinterpret_cast<const __m256i*>(t10));
        const __m256i q01 = _mm256_load_si256(reinterpret_cast<const __m256i*>(t01)), q11 = _mm256_load_si256(reinterpret_cast<const __m256i*>(t11));
        const __m256 omfx = _mm256_sub_ps(onef, fx), omfy = _mm256_sub_ps(onef, fy);
        __m256 c[4];
        for (int k = s.stencil ? 3 : 0; k < 4; ++k) {
            const __m256 ta = mix8(channel8(q00, 8 * k), channel8(q10, 8 * k), fx, omfx);
            const __m256 tb = mix8(channel8(q01, 8 * k), channel8(q11, 8 * k), fx, omfx);
            c[k] = mix8(ta, tb, fy, omfy);
        }
        __m256 al = _mm256_mul_ps(_mm256_div_ps(c[3], k255), ga);
        if (s.m) {
            long long mb;
            std::memcpy(&mb, s.m + i, 8);
            al = _mm256_mul_ps(al, _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(_mm_cvtsi64_si128(mb))), k255));
        }
        const __m256i keep = _mm256_castps_si256(_mm256_andnot_ps(_mm256_or_ps(outside, _mm256_cmp_ps(al, minCov, _CMP_LE_OQ)), all));
        __m256i cv = _mm256_set1_epi32(int32_t(s.fill));
        if (!s.stencil)
            cv = _mm256_or_si256(_mm256_or_si256(_mm256_cvttps_epi32(_mm256_add_ps(c[0], halff)),
                                                 _mm256_slli_epi32(_mm256_cvttps_epi32(_mm256_add_ps(c[1], halff)), 8)),
                                 _mm256_slli_epi32(_mm256_cvttps_epi32(_mm256_add_ps(c[2], halff)), 16));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(col + i), _mm256_and_si256(cv, keep));
        _mm256_storeu_ps(a + i, _mm256_and_ps(al, _mm256_castsi256_ps(keep)));
    }
    sampleRowTail(col, a, i, n, u, v, s);
}

// No step is fused here: a build that fuses the portable arithmetic gets the portable row.
void sampleRow(uint32_t* col, float* a, int n, const ImageSample& s) {
    static const bool fused = fusesMulAdd();
    if (fused) sampleRowPortable(col, a, n, s);
    else sampleRowLanes(col, a, n, s);
}

const Kernels kAvx2{spanOpaque, blockOpaque, spanMasked, blockMasked, maskBlock, prefix16, imageRow, areaLine, areaRow, gradRow, sampleRow};

}  // namespace
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

// Outside the region above: runs on any x86 CPU (under MSVC it is AVX2 code too, but only returns a pointer).
const Kernels* avx2Kernels() { return &kAvx2; }
#else
const Kernels* avx2Kernels() { return nullptr; }
#endif

}  // namespace leyenda::rk
