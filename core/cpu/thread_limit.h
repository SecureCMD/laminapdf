// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// How many threads a call may use, for code far below it that starts threads of its own.
#pragma once
#include <algorithm>

namespace leyenda {

// While one lives, code that asks cap() on this thread, or on those that forkJoin and the raster's pool run for it,
// gets at most n. Within another, the smaller of the two holds. 0: no limit of its own.
class ThreadLimit {
public:
    explicit ThreadLimit(int n) : was_(now_) {
        if (n > 0) now_ = was_ > 0 ? std::min(n, was_) : n;
    }
    ~ThreadLimit() { now_ = was_; }
    ThreadLimit(const ThreadLimit&) = delete;
    ThreadLimit& operator=(const ThreadLimit&) = delete;

    static int current() { return now_; }  // 0: none
    static int cap(int want) { return now_ > 0 ? std::min(want, now_) : want; }

private:
    int was_;
    static inline thread_local int now_ = 0;
};

}  // namespace leyenda
