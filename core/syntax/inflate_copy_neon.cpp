// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The NEON build of the match copy: arm64, and 32-bit ARM built with NEON (chosen there only when the CPU
// reports NEON).
#include "syntax/inflate_copy.h"

#include <cstring>

#if defined(LEYENDA_CPU_ARM64) || (defined(LEYENDA_CPU_ARM32) && defined(__ARM_NEON))
#include <arm_neon.h>
#define LEYENDA_COPY_NEON 1
#endif

namespace leyenda::flatecopy {

#if defined(LEYENDA_COPY_NEON)
namespace {

// For d < 8: byte indices that repeat the d symbols (2 bytes each) over 16 bytes, and the period, a multiple of
// d of at least 8 symbols, the rest of the copy reads back.
const uint8_t kRep[8][16] = {
    {0}, {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1}, {0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3},
    {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 0, 1, 2, 3}, {0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0, 1, 2, 3, 4, 5}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 0, 1}};
const uint8_t kPeriod[8] = {0, 8, 8, 9, 8, 10, 12, 14};

inline uint8x16_t lookup16(uint8x16_t v, uint8x16_t idx) {
#if defined(LEYENDA_CPU_ARM64)
    return vqtbl1q_u8(v, idx);
#else
    const uint8x8x2_t t = {{vget_low_u8(v), vget_high_u8(v)}};
    return vcombine_u8(vtbl2_u8(t, vget_low_u8(idx)), vtbl2_u8(t, vget_high_u8(idx)));
#endif
}

void copyNeon(uint16_t* q, size_t d, size_t len) {
    const uint8x16_t v = vld1q_u8(reinterpret_cast<const uint8_t*>(q - d));
    size_t r = d;
    if (d < 8) {
        vst1q_u8(reinterpret_cast<uint8_t*>(q), lookup16(v, vld1q_u8(kRep[d])));
        r = kPeriod[d];
    } else {
        vst1q_u8(reinterpret_cast<uint8_t*>(q), v);
    }
    for (size_t j = 8; j < len; j += 8) memcpy(q + j, q + j - r, 16);
}

}  // namespace

CopyFn neonCopy() { return &copyNeon; }
#else
CopyFn neonCopy() { return nullptr; }
#endif

}  // namespace leyenda::flatecopy
