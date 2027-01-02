// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Work run on a thread of its own with a large stack.
#pragma once
#include <cstddef>

namespace leyenda {

// How many times the stack of an optimized build a level of recursion may take in this one, at most.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(memory_sanitizer) || __has_feature(thread_sanitizer)
#define LEYENDA_SANITIZED_FRAMES 1
#endif
#endif
#if defined(LEYENDA_SANITIZED_FRAMES) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#ifdef __APPLE__
constexpr int kFrameGrowth = 7;  // the threads that draw have 512 KB here, which hold about 50 levels in such a build
#else
constexpr int kFrameGrowth = 16;
#endif
#elif (defined(__GNUC__) || defined(__clang__)) && !defined(__OPTIMIZE__)
constexpr int kFrameGrowth = 4;
#else
constexpr int kFrameGrowth = 1;
#endif

// Runs fn(arg) on a new thread whose stack reserves 'bytes', and returns once it has finished. Returns false,
// without running fn, when no such thread can be started. fn must not throw.
bool runOnLargeStack(size_t bytes, void (*fn)(void*), void* arg);

// The bytes of this thread's stack below its caller, 0 where the system does not tell. Cheap after the first
// call on each thread.
size_t stackLeft();

}  // namespace leyenda
