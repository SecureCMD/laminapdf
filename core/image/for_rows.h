// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Per-row work on a decoded image split into bands of rows, on threads of their own.
#pragma once
#include <algorithm>
#include <cstdint>
#include <thread>

#include "cpu/fork_join.h"
#include "cpu/thread_limit.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace leyenda {

// Pixels per thread from which rows are split: below it, a thread costs more than it saves.
constexpr int64_t kForRowsMinPx = int64_t(1) << 17;

// Runs f(y0, y1) over rows [0, h) of an image of px pixels, in bands of rows on up to as many threads as the
// machine has (within ThreadLimit), each with at least kForRowsMinPx pixels; below that, f(0, h) on the caller.
// For work where each row depends only on its own input: the result is the same however the rows are split.
// Threads are started for the call (forkJoin), never taken from WorkerPool: decodes run inside its workers.
template <class F>
void forRows(int h, int64_t px, F&& f) {
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
    const int most = ThreadLimit::cap(std::thread::hardware_concurrency() >= 4 ? 2 : 1);
#else
    const int most = ThreadLimit::cap(int(std::clamp(std::thread::hardware_concurrency(), 1u, 64u)));
#endif
    const int n = int(std::clamp<int64_t>(std::min<int64_t>(most, px / kForRowsMinPx), 1, std::max(1, h)));
    if (n <= 1) {
        if (h > 0) f(0, h);
        return;
    }
    forkJoin(n, [&](int t) { f(int(int64_t(h) * t / n), int(int64_t(h) * (t + 1) / n)); });
}

}  // namespace leyenda
