// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CPU features, read once, and the level kernels with several builds are chosen by.
#pragma once

#include <initializer_list>
#include <span>
#include <string>

// The architecture this file is compiled for, whatever the compiler (GCC and Clang name it one way, MSVC
// another; ARM64EC also defines _M_X64 but runs arm64 code).
#if defined(__x86_64__) || defined(__i386__) || ((defined(_M_X64) || defined(_M_IX86)) && !defined(_M_ARM64EC))
#define LEYENDA_CPU_X86 1
#endif
#if defined(__aarch64__)
#define LEYENDA_CPU_ARM64 1
#elif defined(__arm__)
#define LEYENDA_CPU_ARM32 1
#endif

namespace leyenda::cpu {

// Kernel levels, lowest first. Each kernel with per-CPU builds offers some of them and runs the highest one
// the CPU supports and the limit allows.
enum Level : int {
    kScalar = 0,  // portable code
    kNeon = 1,    // arm64 baseline; on 32-bit ARM only when the CPU reports it
    kSse41 = 2,   // x86-64-v2
    kAvx2 = 3,    // x86-64-v3
    kAvx512 = 4,  // x86-64-v4: AVX-512 F, BW, CD, DQ and VL
    kTop = kAvx512,
};

// What the CPU (and, for register state, the OS) offers. The levels above use neon, sse41 and avx2; the rest
// are read for kernels that use them and for choosing among builds per CPU model.
struct Features {
    bool neon = false, sse41 = false, avx2 = false;
    // x86
    bool ssse3 = false, fma = false, bmi2 = false, aes = false, sha = false;
    bool avx512 = false;  // F, BW, CD, DQ and VL, with the OS saving the 512-bit state
    bool vnni = false;    // AVX-VNNI or AVX512-VNNI
    // ARM
    bool rdm = false, dotprod = false, fp16 = false, i8mm = false, sve = false, sve2 = false;
    bool armAes = false, armSha2 = false, crc32 = false;
    // The CPU: x86 vendor string, family and model (CPUID, family and model with their extended parts);
    // ARM main ID register part number of the first core when the OS shows it (0: unknown).
    char vendor[13] = {};
    int family = 0, model = 0;
    unsigned armPart = 0;
};

// One line naming the features found (for logs and tests).
std::string describe(const Features& f);

// The features of the CPU running this process.
const Features& features();
// Whether the CPU supports a level.
bool supports(Level l);
// Caps the level every kernel uses (benchmarks, tests); kTop (the default) means no cap.
void setLimit(Level l);
Level limit();
// The kernels with per-CPU builds, for the per-model table below.
enum class Kernel : int { kRaster, kInflateCopy, kIntloop };

// A CPU model on which a kernel's higher builds measured slower than a lower one: the level it is held to.
// Matches the x86 vendor, family and model range; for ARM, vendor "ARM" and the main ID part number range.
struct ModelCap {
    const char* vendor;
    int family, modelLo, modelHi;
    Kernel kernel;
    Level max;
};
// The level a table holds a kernel to on a CPU (kTop: no entry).
Level capFor(const Features& f, Kernel k, std::span<const ModelCap> table);
// The highest level a kernel may use here: the limit, and this CPU's entry in the built-in table.
Level ceiling(Kernel k);

// The highest level, up to the kernel's ceiling, that the CPU supports, among the ones the kernel offers.
template <class... L>
Level pick(Kernel k, L... offered) {
    const Level top = ceiling(k);
    Level best = kScalar;
    for (Level l : {offered...})
        if (l > best && l <= top && supports(l)) best = l;
    return best;
}

}  // namespace leyenda::cpu
