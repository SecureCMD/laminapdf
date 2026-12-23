// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The portable match copy and the choice among the builds.
#include "syntax/inflate_copy.h"

#include <cstring>

namespace leyenda::flatecopy {
namespace {

void copyPortable(uint16_t* q, size_t d, size_t len) {
    const uint16_t* src = q - d;
    if (d >= 8) {
        for (size_t j = 0; j < len; j += 8) memcpy(q + j, src + j, 16);
    } else {
        for (size_t j = 0; j < len; ++j) q[j] = src[j];
    }
}

}  // namespace

CopyFn portableCopy() { return &copyPortable; }

CopyFn copyKernel(cpu::Level l) {
    switch (l) {
        case cpu::kScalar: return &copyPortable;
        case cpu::kNeon: return neonCopy();
        case cpu::kSse41: return sse41Copy();
        case cpu::kAvx2:
        case cpu::kAvx512: return nullptr;  // 16 bytes at a time: the SSE4.1 build serves these CPUs
    }
    return nullptr;
}

CopyFn bestCopy() {
    for (cpu::Level l : {cpu::kAvx2, cpu::kSse41, cpu::kNeon})
        if (l <= cpu::ceiling(cpu::Kernel::kInflateCopy) && cpu::supports(l))
            if (CopyFn f = copyKernel(l)) return f;
    return &copyPortable;
}

}  // namespace leyenda::flatecopy
