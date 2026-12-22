// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Work run on the GPU when it gives exactly the CPU's result (integer arithmetic).
#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "function/intloop.h"

namespace leyenda::gpu {

// One instruction of an integer loop pass (intloop.h), its operands as slot numbers.
struct IntStep {
    intloop::Op op;
    uint16_t d = 0, a = 0, b = 0, c = 0;
    int32_t keyAt = -1;  // adds keys[keyAt + pass] (-1: none)
    int32_t add = 0;
};
struct IntLoop {
    std::vector<IntStep> steps;
    uint32_t passes = 0;
    const int32_t* keys = nullptr;
    size_t nkeys = 0;
    std::vector<uint16_t> state;                      // the slots holding the state, in order
    std::vector<std::pair<uint16_t, int32_t>> fixed;  // constant slots
    std::vector<std::pair<uint16_t, uint16_t>> next;  // after each pass, slot first takes slot second (all at once)
};

// Whether a GPU can run work here (and is allowed to).
bool available();
// Allows or forbids GPU work; allowed by default.
void setEnabled(bool on);
// Runs the loop on n lanes. st holds state.size() arrays of n values (state k of lane i at st[k * n + i]),
// replaced by the values after the last pass. False when the GPU cannot run it; st is unchanged then.
bool runIntLoop(const IntLoop& loop, int32_t* st, size_t n);

}  // namespace leyenda::gpu
