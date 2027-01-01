// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Work run on a thread of its own with a large stack.
#pragma once
#include <cstddef>

namespace leyenda {

// Runs fn(arg) on a new thread whose stack reserves 'bytes', and returns once it has finished. Returns false,
// without running fn, when no such thread can be started. fn must not throw.
bool runOnLargeStack(size_t bytes, void (*fn)(void*), void* arg);

// The bytes of this thread's stack below its caller, 0 where the system does not tell.
size_t stackLeft();

}  // namespace leyenda
