// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The x86-64-v4 (AVX-512 F, BW, CD, DQ, VL) build of the integer loop kernel; runs only on CPUs that have the
// instructions and an OS that saves their state (see intloop::best). GCC and Clang build it under a target
// pragma, MSVC with /arch:AVX512 for this file alone (core/CMakeLists.txt): nothing here may be called from
// code that runs on other CPUs but avx512Kernel.
#include "function/intloop.h"

#if defined(LEYENDA_CPU_X86)
#include <immintrin.h>

namespace leyenda::intloop {

#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2,avx512f,avx512bw,avx512cd,avx512dq,avx512vl"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("avx2,avx512f,avx512bw,avx512cd,avx512dq,avx512vl")
#endif
namespace {
#include "function/intloop_kernels.inc"

struct Avx512 {
    using T = __m512i;
    static constexpr int W = 16;
    static T load(const int32_t* p) { return _mm512_loadu_si512(p); }
    static void store(int32_t* p, T v) { _mm512_storeu_si512(p, v); }
    static T dup(int32_t v) { return _mm512_set1_epi32(v); }
    static T add(T a, T b) { return _mm512_add_epi32(a, b); }
    static T sub(T a, T b) { return _mm512_sub_epi32(a, b); }
    static T mul(T a, T b) { return _mm512_mullo_epi32(a, b); }
    static T neg(T a) { return _mm512_sub_epi32(_mm512_setzero_si512(), a); }
    static T abs(T a) { return _mm512_abs_epi32(a); }
    static T eor(T a, T b) { return _mm512_xor_si512(a, b); }
    static T mulhi(T x, T k) {
        const T even = _mm512_srli_epi64(_mm512_mul_epu32(x, k), 31);
        const T odd = _mm512_slli_epi64(_mm512_srli_epi64(_mm512_mul_epu32(_mm512_srli_epi64(x, 32), k), 31), 32);
        return _mm512_mask_blend_epi32(0xAAAA, even, odd);
    }
    static T minu(T a, T b) { return _mm512_min_epu32(a, b); }
    static T sign(T a) { return _mm512_srai_epi32(a, 31); }
};

Loop selectAvx512(const Op& o) { return select<Avx512>(o); }

}  // namespace
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

// Outside the region above: runs on any x86 CPU (under MSVC it is AVX-512 code too, but only returns a pointer).
Kernel avx512Kernel() { return &selectAvx512; }

}  // namespace leyenda::intloop
#endif
