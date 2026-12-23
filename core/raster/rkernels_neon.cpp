// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The NEON build of the rasterizer kernels: arm64, and 32-bit ARM built with NEON (chosen there only when the
// CPU reports NEON). ARMv7 has no vector float divide (vdivq_f32) and a reciprocal multiply is not bit-exact
// with the portable division, so the masked kernels and the mask block are arm64 only.
#include "raster/rkernels.h"

#include <cstring>

#if defined(LEYENDA_CPU_ARM64) || (defined(LEYENDA_CPU_ARM32) && defined(__ARM_NEON))
#include <arm_neon.h>
#define LEYENDA_RK_NEON 1
#endif

namespace leyenda::rk {

#if defined(LEYENDA_RK_NEON)
namespace {
#include "raster/rkernels_scalar.inc"

// Any lane set? AArch64 has a horizontal max; ARMv7 combines the two halves with a pairwise max.
inline uint32_t anyLane(uint32x4_t v) {
#if defined(LEYENDA_CPU_ARM64)
    return vmaxvq_u32(v);
#else
    const uint32x2_t m = vpmax_u32(vget_low_u32(v), vget_high_u32(v));
    return vget_lane_u32(vpmax_u32(m, m), 0);
#endif
}

// The low byte of each 32-bit lane replicated over the lane's 4 bytes (a 16-entry table lookup: AArch64
// has vqtbl1q_u8, ARMv7 two 8-byte vtbl2_u8 over the same 16-byte table).
inline uint8x16_t spreadLowByte(uint32x4_t ai, uint8x16_t spread) {
#if defined(LEYENDA_CPU_ARM64)
    return vqtbl1q_u8(vreinterpretq_u8_u32(ai), spread);
#else
    const uint8x16_t bytes = vreinterpretq_u8_u32(ai);
    const uint8x8x2_t table = {{vget_low_u8(bytes), vget_high_u8(bytes)}};
    return vcombine_u8(vtbl2_u8(table, vget_low_u8(spread)), vtbl2_u8(table, vget_high_u8(spread)));
#endif
}

// floor(x) for non-negative x (the even-odd winding formula only uses |sum|). AArch64 rounds down in one
// instruction; ARMv7 truncates and converts back, exact below 2^23 where floats are all integral.
inline float32x4_t floorNonNegative(float32x4_t x) {
#if defined(LEYENDA_CPU_ARM64)
    return vrndmq_f32(x);
#else
    const uint32x4_t large = vcgeq_f32(x, vdupq_n_f32(8388608.f));
    const float32x4_t trunc = vcvtq_f32_s32(vcvtq_s32_f32(x));
    return vbslq_f32(large, x, trunc);
#endif
}

// d = (d * (256 - ai) + c * ai) >> 8 per colour channel, alpha forced opaque; every term fits 16 bits.
inline uint8x16_t blend4(uint8x16_t d, uint8x16_t c, uint8x16_t ai) {
    const uint16x8_t k256 = vdupq_n_u16(256);
    uint16x8_t ail = vmovl_u8(vget_low_u8(ai)), aih = vmovl_u8(vget_high_u8(ai));
    uint16x8_t lo = vmulq_u16(vmovl_u8(vget_low_u8(d)), vsubq_u16(k256, ail));
    uint16x8_t hi = vmulq_u16(vmovl_u8(vget_high_u8(d)), vsubq_u16(k256, aih));
    lo = vmlaq_u16(lo, vmovl_u8(vget_low_u8(c)), ail);
    hi = vmlaq_u16(hi, vmovl_u8(vget_high_u8(c)), aih);
    uint8x16_t r = vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8));
    return vorrq_u8(r, vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u)));
}

// Replicates the low byte of each 32-bit lane over the lane's 4 bytes.
const uint8_t kSpread[16] = {0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12};

void spanOpaque(uint32_t* p, int n, uint32_t c, float a) {
    int x = 0;
    if (a < 0.996f) {
        const uint8_t ai = uint8_t(uint32_t(a * 256.f + 0.5f));
        const uint8x16_t cv = vreinterpretq_u8_u32(vdupq_n_u32(c)), av = vdupq_n_u8(ai);
        for (; x + 4 <= n; x += 4)
            vst1q_u32(p + x, vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(vld1q_u32(p + x)), cv, av)));
    }
    spanOpaqueTail(p, x, n, c, a);
}

bool blockOpaque(uint32_t* p, const float* sums, bool eo, uint32_t c, float alpha) {
    const float32x4_t one = vdupq_n_f32(1.f), two = vdupq_n_f32(2.f), half = vdupq_n_f32(0.5f);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), full = vdupq_n_f32(0.996f), al = vdupq_n_f32(alpha);
    const uint8x16_t cv8 = vreinterpretq_u8_u32(vdupq_n_u32(c));
    const uint32x4_t cOpaque = vdupq_n_u32(c | 0xff000000u);
    const uint8x16_t spread = vld1q_u8(kSpread);
    for (int i = 0; i < 16; i += 4) {
        float32x4_t a = vabsq_f32(vld1q_f32(sums + i));
        if (eo) {
            a = vsubq_f32(a, vmulq_f32(two, floorNonNegative(vmulq_f32(a, half))));
            a = vbslq_f32(vcgtq_f32(a, one), vsubq_f32(two, a), a);
        } else {
            a = vminq_f32(one, a);
        }
        const uint32x4_t paint = vcgtq_f32(a, minCov);
        if (anyLane(paint) == 0) continue;
        a = vmulq_f32(a, al);
        const uint32x4_t opaque = vcgeq_f32(a, full);
        const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(a, vdupq_n_f32(256.f)), half));
        const uint8x16_t ai8 = spreadLowByte(ai, spread);
        const uint32x4_t d = vld1q_u32(p + i);
        uint32x4_t r = vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(d), cv8, ai8));
        r = vbslq_u32(opaque, cOpaque, r);
        vst1q_u32(p + i, vbslq_u32(paint, r, d));
    }
    return true;
}

#if defined(LEYENDA_CPU_ARM64)
void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) {
    int x = 0;
    const float32x4_t av = vdupq_n_f32(a), k255 = vdupq_n_f32(255.f), k256 = vdupq_n_f32(256.f);
    const float32x4_t half = vdupq_n_f32(0.5f), full = vdupq_n_f32(0.996f);
    const uint8x16_t cv8 = vreinterpretq_u8_u32(vdupq_n_u32(c));
    const uint32x4_t cOpaque = vdupq_n_u32(c | 0xff000000u);
    const uint8x16_t spread = vld1q_u8(kSpread);
    for (; x + 4 <= n; x += 4) {
        uint32_t m4;
        memcpy(&m4, m + x, 4);
        if (!m4) continue;
        if (m4 == 0xffffffffu && a >= 0.9961f) { vst1q_u32(p + x, cOpaque); continue; }
        const uint32x4_t mi = vmovl_u16(vget_low_u16(vmovl_u8(vcreate_u8(m4))));
        const float32x4_t aa = vdivq_f32(vmulq_f32(av, vcvtq_f32_u32(mi)), k255);
        const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(aa, k256), half));
        const uint32x4_t d = vld1q_u32(p + x);
        uint32x4_t r = vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(d), cv8, vqtbl1q_u8(vreinterpretq_u8_u32(ai), spread)));
        r = vbslq_u32(vcgeq_f32(aa, full), cOpaque, r);
        vst1q_u32(p + x, vbslq_u32(vtstq_u32(mi, mi), r, d));
    }
    spanMaskedTail(p, m, x, n, c, a);
}

bool blockMasked(uint32_t* p, const uint8_t* m, const float* sums, bool eo, uint32_t c, float alpha) {
    const float32x4_t one = vdupq_n_f32(1.f), two = vdupq_n_f32(2.f), half = vdupq_n_f32(0.5f);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), full = vdupq_n_f32(0.996f), al = vdupq_n_f32(alpha);
    const float32x4_t k255 = vdupq_n_f32(255.f), k256 = vdupq_n_f32(256.f);
    const uint8x16_t cv8 = vreinterpretq_u8_u32(vdupq_n_u32(c));
    const uint32x4_t cOpaque = vdupq_n_u32(c | 0xff000000u);
    const uint8x16_t spread = vld1q_u8(kSpread);
    const uint8x16_t m16 = vld1q_u8(m);
    if (vmaxvq_u8(m16) == 0) return true;  // fully clipped out
    const uint16x8_t mlo = vmovl_u8(vget_low_u8(m16)), mhi = vmovl_high_u8(m16);
    const uint32x4_t mq[4] = {vmovl_u16(vget_low_u16(mlo)), vmovl_high_u16(mlo), vmovl_u16(vget_low_u16(mhi)),
                              vmovl_high_u16(mhi)};
    for (int i = 0; i < 16; i += 4) {
        float32x4_t a = vabsq_f32(vld1q_f32(sums + i));
        if (eo) {
            a = vsubq_f32(a, vmulq_f32(two, vrndmq_f32(vmulq_f32(a, half))));
            a = vbslq_f32(vcgtq_f32(a, one), vsubq_f32(two, a), a);
        } else {
            a = vminq_f32(one, a);
        }
        const uint32x4_t paint = vcgtq_f32(a, minCov);
        if (vmaxvq_u32(paint) == 0) continue;
        a = vmulq_f32(vmulq_f32(a, al), vdivq_f32(vcvtq_f32_u32(mq[i / 4]), k255));
        const uint32x4_t ai = vcvtq_u32_f32(vaddq_f32(vmulq_f32(a, k256), half));
        const uint32x4_t d = vld1q_u32(p + i);
        uint32x4_t r = vreinterpretq_u32_u8(blend4(vreinterpretq_u8_u32(d), cv8, vqtbl1q_u8(vreinterpretq_u8_u32(ai), spread)));
        r = vbslq_u32(vcgeq_f32(a, full), cOpaque, r);
        vst1q_u32(p + i, vbslq_u32(paint, r, d));
    }
    return true;
}

// byte = min(1, coverage) * (parent / 255) * 255 rounded as the portable code rounds it on arm64, where the
// compiler fuses its last multiply and the + 0.5; 0 where coverage is at most kMinCov.
bool maskBlock(uint8_t* o, const uint8_t* q, const float* sums, bool eo) {
    const float32x4_t one = vdupq_n_f32(1.f), two = vdupq_n_f32(2.f), half = vdupq_n_f32(0.5f);
    const float32x4_t minCov = vdupq_n_f32(kMinCov), k255 = vdupq_n_f32(255.f);
    uint32x4_t out[4];
    uint32x4_t qv[4];
    if (q) {
        const uint8x16_t q16 = vld1q_u8(q);
        const uint16x8_t lo = vmovl_u8(vget_low_u8(q16)), hi = vmovl_high_u8(q16);
        qv[0] = vmovl_u16(vget_low_u16(lo)); qv[1] = vmovl_high_u16(lo);
        qv[2] = vmovl_u16(vget_low_u16(hi)); qv[3] = vmovl_high_u16(hi);
    }
    for (int i = 0; i < 16; i += 4) {
        float32x4_t a = vabsq_f32(vld1q_f32(sums + i));
        if (eo) {
            a = vsubq_f32(a, vmulq_f32(two, vrndmq_f32(vmulq_f32(a, half))));
            a = vbslq_f32(vcgtq_f32(a, one), vsubq_f32(two, a), a);
        } else {
            a = vminq_f32(one, a);
        }
        const uint32x4_t paint = vcgtq_f32(a, minCov);
        float32x4_t y = vminq_f32(one, a);
        y = q ? vmulq_f32(y, vdivq_f32(vcvtq_f32_u32(qv[i / 4]), k255)) : vmulq_f32(y, one);
        const uint32x4_t u = vcvtq_u32_f32(vfmaq_f32(half, y, k255));
        out[i / 4] = vandq_u32(u, paint);
    }
    const uint16x8_t lo = vcombine_u16(vmovn_u32(out[0]), vmovn_u32(out[1]));
    const uint16x8_t hi = vcombine_u16(vmovn_u32(out[2]), vmovn_u32(out[3]));
    vst1q_u8(o, vcombine_u8(vmovn_u16(lo), vmovn_u16(hi)));
    return true;
}
#else
void spanMasked(uint32_t* p, const uint8_t* m, int n, uint32_t c, float a) { spanMaskedTail(p, m, 0, n, c, a); }
bool blockMasked(uint32_t*, const uint8_t*, const float*, bool, uint32_t, float) { return false; }
bool maskBlock(uint8_t*, const uint8_t*, const float*, bool) { return false; }
#endif

float prefix16(float* row, float s, float* sums) {
    const float32x4_t z = vdupq_n_f32(0.f);
    float32x4_t carry = vdupq_n_f32(s);
    for (int i = 0; i < 16; i += 4) {
        float32x4_t v = vld1q_f32(row + i);
        v = vaddq_f32(v, vextq_f32(z, v, 3));  // a, a+b, b+c, c+d
        v = vaddq_f32(v, vextq_f32(z, v, 2));  // a, a+b, (b+c)+a, (c+d)+(a+b)
        v = vaddq_f32(carry, v);
        vst1q_f32(sums + i, v);
        vst1q_f32(row + i, z);
        carry = vdupq_n_f32(vgetq_lane_f32(v, 3));
    }
    return vgetq_lane_f32(carry, 0);
}

const Kernels kNeon{spanOpaque, blockOpaque, spanMasked, blockMasked, maskBlock, prefix16};

}  // namespace

const Kernels* neonKernels() { return &kNeon; }
#else
const Kernels* neonKernels() { return nullptr; }
#endif

}  // namespace leyenda::rk
