// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The x86-64-v2 build of the match copy (the byte shuffle is SSSE3, part of the level); runs only on CPUs
// that have it.
#include "syntax/inflate_copy.h"

#include <cstring>

#if defined(LEYENDA_CPU_X86)
#include <immintrin.h>
#endif

namespace leyenda::flatecopy {

#if defined(LEYENDA_CPU_X86)
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("sse4.1"))), apply_to = function)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC target("sse4.1")
#endif
namespace {

const uint8_t kRep[8][16] = {
    {0}, {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}, {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3},
    {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3}, {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2, 3, 4, 5}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0, 1}};
const uint8_t kPeriod[8] = {0, 8, 8, 9, 8, 10, 12, 14};

void copySse41(uint16_t* q, size_t d, size_t len) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q - d));
    size_t r = d;
    if (d < 8) {
        const __m128i idx = _mm_loadu_si128(reinterpret_cast<const __m128i*>(kRep[d]));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(q), _mm_shuffle_epi8(v, idx));
        r = kPeriod[d];
    } else {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(q), v);
    }
    for (size_t j = 8; j < len; j += 8) memcpy(q + j, q + j - r, 16);
}

}  // namespace
#if defined(__clang__)
#pragma clang attribute pop
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

CopyFn sse41Copy() { return &copySse41; }
#else
CopyFn sse41Copy() { return nullptr; }
#endif

}  // namespace leyenda::flatecopy
