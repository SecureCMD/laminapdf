// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The portable and arm64 builds of the integer loop kernel, and the choice among the builds.
#include "function/intloop.h"

#if defined(LEYENDA_CPU_ARM64)
#include <arm_neon.h>
#endif

namespace leyenda::intloop {
namespace {
#include "function/intloop_kernels.inc"

#if defined(LEYENDA_CPU_ARM64)
struct Neon {
    using T = int32x4_t;
    static constexpr int W = 4;
    static T load(const int32_t* p) { return vld1q_s32(p); }
    static void store(int32_t* p, T v) { vst1q_s32(p, v); }
    static T dup(int32_t v) { return vdupq_n_s32(v); }
    static T add(T a, T b) { return vaddq_s32(a, b); }
    static T sub(T a, T b) { return vsubq_s32(a, b); }
    static T mul(T a, T b) { return vmulq_s32(a, b); }
    static T neg(T a) { return vnegq_s32(a); }
    static T abs(T a) { return vabsq_s32(a); }
    static T eor(T a, T b) { return veorq_s32(a, b); }
    static T mulhi(T x, T k) { return vqdmulhq_s32(x, k); }  // (2xk) >> 32: no saturation for x, k >= 0
    static T minu(T a, T b) { return vreinterpretq_s32_u32(vminq_u32(vreinterpretq_u32_s32(a), vreinterpretq_u32_s32(b))); }
    static T sign(T a) { return vshrq_n_s32(a, 31); }
};
#endif

}  // namespace

Kernel scalarKernel() { return &select<S1>; }
#if defined(LEYENDA_CPU_ARM64)
Kernel neonKernel() { return &select<Neon>; }
#else
Kernel neonKernel() { return nullptr; }
#endif
#if !defined(LEYENDA_CPU_X86)
Kernel sse41Kernel() { return nullptr; }
Kernel avx2Kernel() { return nullptr; }
Kernel avx512Kernel() { return nullptr; }
#endif

Kernel kernel(cpu::Level l) {
    switch (l) {
        case cpu::kScalar: return scalarKernel();
        case cpu::kNeon: return neonKernel();
        case cpu::kSse41: return sse41Kernel();
        case cpu::kAvx2: return avx2Kernel();
        case cpu::kAvx512: return avx512Kernel();
    }
    return nullptr;
}

Kernel best() {
    Kernel k = kernel(cpu::pick(cpu::Kernel::kIntloop, cpu::kNeon, cpu::kSse41, cpu::kAvx2, cpu::kAvx512));
    return k ? k : scalarKernel();
}

}  // namespace leyenda::intloop
