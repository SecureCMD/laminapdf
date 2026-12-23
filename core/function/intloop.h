// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Integer kernels for loops of PostScript calculator functions, with one build per CPU level.
#pragma once
#include <cstdint>

#include "cpu/cpu.h"

namespace leyenda::intloop {

// d = base [+ c] + s, then reduced, on n lanes of int32. Every value fits int32 (the caller proves it).
enum Kind : uint8_t {
    kLoad,  // base = imm
    kCopy,  // base = a
    kMul,   // base = a * b
    kSqr,   // base = a * a
    kMulK,  // base = a * imm
    kAdd,   // base = a + b
    kSub,   // base = a - b
    kNeg,   // base = -a
    kAbs,   // base = |a|
};
enum Mod : uint8_t {
    kNone,
    kLazy,    // x >= 0: some r in [0, 2m) with r = x (mod m)
    kExact,   // x >= 0: x mod m
    kSigned,  // x mod m with the sign of x (the PostScript operator)
};
struct Op {
    Kind kind = kCopy;
    Mod mod = kNone;
    bool c = false;     // adds the lanes of c (kMul, kMulK)
    int32_t imm = 0;
    int32_t m = 2;      // the modulus: 2 <= m <= 2^30
    int32_t magic = 0;  // floor(2^31 / m)
};
// The loop for one instruction, and a build's choice of loop for an instruction (its kind, c and mod).
using Loop = void (*)(const Op& op, int32_t* d, const int32_t* a, const int32_t* b, const int32_t* c, int32_t s, int n);
using Kernel = Loop (*)(const Op& op);

// The kernel of a level (null when this build has none for it) and the one the CPU runs best.
Kernel kernel(cpu::Level l);
Kernel best();

// Per-level builds (each defined only where its instruction set exists).
Kernel scalarKernel();
Kernel neonKernel();
Kernel sse41Kernel();
Kernel avx2Kernel();
Kernel avx512Kernel();

}  // namespace leyenda::intloop
