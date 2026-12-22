// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "cpu/cpu.h"

#include <atomic>

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace leyenda::cpu {
namespace {

Features detect() {
    Features f;
#if defined(__aarch64__)
    f.neon = true;  // part of the arm64 baseline
#elif defined(__x86_64__) || defined(__i386__)
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (__get_cpuid(1, &a, &b, &c, &d)) {
        f.sse41 = (c & bit_SSE4_1) != 0;
        // AVX state must be enabled by the OS (OSXSAVE, then XCR0 bits 1 and 2).
        const bool osxsave = (c & bit_OSXSAVE) != 0, avx = (c & bit_AVX) != 0;
        if (osxsave && avx) {
            unsigned lo = 0, hi = 0;
            __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
            if ((lo & 6) == 6 && __get_cpuid_count(7, 0, &a, &b, &c, &d)) f.avx2 = (b & bit_AVX2) != 0;
        }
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
