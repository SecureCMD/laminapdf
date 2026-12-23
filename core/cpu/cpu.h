// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CPU features, read once, and the level kernels with several builds are chosen by.
#pragma once

#include <initializer_list>

// The architecture this file is compiled for, whatever the compiler (GCC and Clang name it one way, MSVC
// another; ARM64EC also defines _M_X64 but runs arm64 code).
#if defined(__x86_64__) || defined(__i386__) || ((defined(_M_X64) || defined(_M_IX86)) && !defined(_M_ARM64EC))
#define LEYENDA_CPU_X86 1
#endif
#if defined(__aarch64__)
#define LEYENDA_CPU_ARM64 1
#endif

namespace leyenda::cpu {

// Kernel levels, lowest first. Each kernel with per-CPU builds offers some of them and runs the highest one
// the CPU supports and the limit allows.
enum Level : int {
    kScalar = 0,  // portable code
    kNeon = 1,    // arm64 baseline
    kSse41 = 2,   // x86-64-v2
    kAvx2 = 3,    // x86-64-v3
};

struct Features {
    bool neon = false, sse41 = false, avx2 = false;
};

// The features of the CPU running this process.
const Features& features();
// Whether the CPU supports a level.
bool supports(Level l);
// Caps the level every kernel uses (benchmarks, tests); kAvx2 (the default) means no cap.
void setLimit(Level l);
Level limit();
// The highest level, up to the limit, that the CPU supports, among the ones a kernel offers.
template <class... L>
Level pick(L... offered) {
    Level best = kScalar;
    for (Level l : {offered...})
        if (l > best && l <= limit() && supports(l)) best = l;
    return best;
}

}  // namespace leyenda::cpu
