// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The copy of a deflate match in the parallel inflate's symbol buffers, with one build per CPU level.
#pragma once
#include <cstddef>
#include <cstdint>

#include "cpu/cpu.h"

namespace leyenda::flatecopy {

// Copies len symbols from d back to q, 8 at a time: the buffer has slack past the end for the last 8. Below 8
// the first 8 repeat the d symbols before q; from there on the copy reads a whole number of periods back.
using CopyFn = void (*)(uint16_t* q, size_t d, size_t len);

// The build of a level (null when this binary has none for it), the portable one, and the one to use.
CopyFn copyKernel(cpu::Level l);
CopyFn portableCopy();
CopyFn bestCopy();

CopyFn neonCopy();
CopyFn sse41Copy();

}  // namespace leyenda::flatecopy
