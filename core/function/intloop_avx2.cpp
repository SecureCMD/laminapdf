// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The x86-64-v3 (AVX2) build of the integer loop kernel; runs only on CPUs that have the instructions (see
// intloop::best). GCC and Clang build it under a target pragma, MSVC with /arch:AVX2 for this file alone
// (core/CMakeLists.txt): nothing here may be called from code that runs on other CPUs but avx2Kernel.
#include "function/intloop.h"

#if defined(LEYENDA_CPU_X86)
#include <immintrin.h>

namespace leyenda::intloop {

#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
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
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif


// Outside the region above: runs on any x86 CPU (under MSVC it is AVX2 code too, but only returns a pointer).
Kernel avx2Kernel() { return &selectAvx2; }

}  // namespace leyenda::intloop
#endif
