// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "cpu/cpu.h"

#include <atomic>

#if defined(LEYENDA_CPU_X86) && defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#elif defined(LEYENDA_CPU_X86)
#include <cpuid.h>
#endif

namespace leyenda::cpu {
namespace {

#if defined(LEYENDA_CPU_X86)
// CPUID leaf and subleaf into r = {eax, ebx, ecx, edx}; false when the CPU has no such leaf.
bool cpuid(unsigned leaf, unsigned sub, unsigned r[4]) {
#if defined(_MSC_VER) && !defined(__clang__)
    int v[4];
    __cpuid(v, int(leaf & 0x80000000u));
    if (unsigned(v[0]) < leaf) return false;
    __cpuidex(v, int(leaf), int(sub));
    for (int i = 0; i < 4; ++i) r[i] = unsigned(v[i]);
    return true;
#else
    return __get_cpuid_count(leaf, sub, &r[0], &r[1], &r[2], &r[3]) != 0;
#endif
}

// The low half of XCR0: the register state the OS saves on a context switch.
unsigned xcr0() {
#if defined(_MSC_VER) && !defined(__clang__)
    return unsigned(_xgetbv(0));
#else
    unsigned lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return lo;
#endif
}
#endif

Features detect() {
    Features f;
#if defined(LEYENDA_CPU_ARM64)
    f.neon = true;  // part of the arm64 baseline
#elif defined(LEYENDA_CPU_X86)
    unsigned r[4] = {};
    if (cpuid(1, 0, r)) {
        const unsigned c = r[2];
        f.sse41 = (c >> 19 & 1) != 0;
        // AVX state must be enabled by the OS (OSXSAVE, then XCR0 bits 1 and 2).
        const bool osxsave = (c >> 27 & 1) != 0, avx = (c >> 28 & 1) != 0;
        if (osxsave && avx && (xcr0() & 6) == 6 && cpuid(7, 0, r)) f.avx2 = (r[1] >> 5 & 1) != 0;
    }
#endif
    return f;
}

std::atomic<int> gLimit{kAvx2};

}  // namespace

const Features& features() {
    static const Features f = detect();
    return f;
}

bool supports(Level l) {
    const Features& f = features();
    switch (l) {
        case kScalar: return true;
        case kNeon: return f.neon;
        case kSse41: return f.sse41;
        case kAvx2: return f.avx2 && f.sse41;
    }
    return false;
}

void setLimit(Level l) { gLimit.store(int(l), std::memory_order_relaxed); }
Level limit() { return Level(gLimit.load(std::memory_order_relaxed)); }

}  // namespace leyenda::cpu
