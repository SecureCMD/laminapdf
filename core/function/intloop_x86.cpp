// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The x86-64-v2 (SSE4.1) and x86-64-v3 (AVX2) builds of the integer loop kernel; run only on CPUs that have
// the instructions (see intloop::best).
#include "function/intloop.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>

namespace leyenda::intloop {

#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("sse4.1"))), apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("sse4.1")
#endif
namespace {
#include "function/intloop_kernels.inc"

struct Sse41 {
    using T = __m128i;
    static constexpr int W = 4;
    static T load(const int32_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
    static void store(int32_t* p, T v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v); }
    static T dup(int32_t v) { return _mm_set1_epi32(v); }
    static T add(T a, T b) { return _mm_add_epi32(a, b); }
    static T sub(T a, T b) { return _mm_sub_epi32(a, b); }
    static T mul(T a, T b) { return _mm_mullo_epi32(a, b); }
    static T neg(T a) { return _mm_sub_epi32(_mm_setzero_si128(), a); }
    static T abs(T a) { return _mm_abs_epi32(a); }
    static T eor(T a, T b) { return _mm_xor_si128(a, b); }
    static T mulhi(T x, T k) {  // 64-bit products of the even and of the odd lanes, >> 31
        const T even = _mm_srli_epi64(_mm_mul_epu32(x, k), 31);
        const T odd = _mm_slli_epi64(_mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(x, 32), k), 31), 32);
        return _mm_blend_epi16(even, odd, 0xCC);
    }
    static T minu(T a, T b) { return _mm_min_epu32(a, b); }
    static T sign(T a) { return _mm_srai_epi32(a, 31); }
};

Loop selectSse41(const Op& o) { return select<Sse41>(o); }

}  // namespace
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif

#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
namespace avx2_build {
namespace {
#include "function/intloop_kernels.inc"

struct Avx2 {
    using T = __m256i;
    static constexpr int W = 8;
    static T load(const int32_t* p) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)); }
    static void store(int32_t* p, T v) { _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), v); }
    static T dup(int32_t v) { return _mm256_set1_epi32(v); }
    static T add(T a, T b) { return _mm256_add_epi32(a, b); }
    static T sub(T a, T b) { return _mm256_sub_epi32(a, b); }
    static T mul(T a, T b) { return _mm256_mullo_epi32(a, b); }
    static T neg(T a) { return _mm256_sub_epi32(_mm256_setzero_si256(), a); }
    static T abs(T a) { return _mm256_abs_epi32(a); }
    static T eor(T a, T b) { return _mm256_xor_si256(a, b); }
    static T mulhi(T x, T k) {
        const T even = _mm256_srli_epi64(_mm256_mul_epu32(x, k), 31);
        const T odd = _mm256_slli_epi64(_mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(x, 32), k), 31), 32);
        return _mm256_blend_epi32(even, odd, 0xAA);
    }
    static T minu(T a, T b) { return _mm256_min_epu32(a, b); }
    static T sign(T a) { return _mm256_srai_epi32(a, 31); }
};

Loop selectAvx2(const Op& o) { return select<Avx2>(o); }

}  // namespace
}  // namespace avx2_build
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif

// Outside the regions above: these run on any x86 CPU.
Kernel sse41Kernel() { return &selectSse41; }
Kernel avx2Kernel() { return &avx2_build::selectAvx2; }

}  // namespace leyenda::intloop
#endif
