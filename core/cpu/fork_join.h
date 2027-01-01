// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Work split over threads started for it, joined before returning.
#pragma once
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#include "cpu/thread_limit.h"

namespace leyenda {

// Runs f(0) on the caller and f(1) .. f(n - 1) on threads of their own; returns when all have finished. The first
// exception any of them throws (out of memory) is thrown again on the caller once all have finished, rather than
// ending the process. A piece whose thread cannot be started runs on the caller.
template <class F>
void forkJoin(int n, F&& f) {
    if (n <= 1) {
        if (n == 1) f(0);
        return;
    }
    std::mutex mu;
    std::exception_ptr err;
    const int limit = ThreadLimit::current();
    auto guarded = [&](int i) {
        const ThreadLimit keep(limit);
        try {
            f(i);
        } catch (...) {
            std::lock_guard<std::mutex> lk(mu);
            if (!err) err = std::current_exception();
        }
    };
    std::vector<std::thread> ts;
    std::vector<int> left;  // pieces run on the caller
    try {
        ts.reserve(size_t(n - 1));
    } catch (...) {
    }
    for (int i = 1; i < n; ++i) {
        try {
            ts.emplace_back(guarded, i);
        } catch (...) {
            try {
                left.push_back(i);
            } catch (...) {
                guarded(i);
            }
        }
    }
    guarded(0);
    for (int i : left) guarded(i);
    for (auto& t : ts) t.join();
    if (err) std::rethrow_exception(err);
}

}  // namespace leyenda
