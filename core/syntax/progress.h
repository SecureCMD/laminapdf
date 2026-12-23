// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Progress of long work: which stage it is in, and how much of the stage is done out of its total, in the
// stage's own units. Reported while the work goes on, at most every kIntervalMs, and once when a stage ends.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace leyenda {

enum : int {
    kStageRead = 1,      // the document's bytes read from a reader: bytes
    kStageRepair = 2,    // a damaged document rebuilt from its objects: bytes of the file
    kStageContents = 3,  // a page's contents interpreted: stored (compressed) bytes of its content streams
};

class Progress {
public:
    using Fn = void (*)(void* user, int stage, uint64_t done, uint64_t total);
    Progress() = default;
    Progress(Fn fn, void* user, const std::atomic<bool>* cancel = nullptr) : fn_(fn), user_(user), cancel_(cancel) {}
    static constexpr int kIntervalMs = 30;

    // Reports when kIntervalMs have passed since the last report, or always with 'force'; never once cancelled.
    void report(int stage, uint64_t done, uint64_t total, bool force = false) {
        if (!fn_ || cancelled()) return;
        const auto now = std::chrono::steady_clock::now();
        if (!force && have_ && now - last_ < std::chrono::milliseconds(kIntervalMs)) return;
        have_ = true;
        last_ = now;
        fn_(user_, stage, std::min(done, total), total);
    }
    bool wanted() const { return fn_ != nullptr; }
    bool cancelled() const { return cancel_ && cancel_->load(std::memory_order_relaxed); }

private:
    Fn fn_ = nullptr;
    void* user_ = nullptr;
    const std::atomic<bool>* cancel_ = nullptr;
    std::chrono::steady_clock::time_point last_{};
    bool have_ = false;
};

// Positions in decoded page contents matched with positions in their stored bytes, recorded as the contents
// are decoded (on any thread): how far reading the decoded contents has got, in stored bytes, whose total is
// known before any is decoded.
class ContentProgress {
public:
    void add(uint64_t decoded, uint64_t stored) {
        std::lock_guard<std::mutex> lk(mu_);
        if (!pts_.empty() && decoded <= pts_.back().first) {
            pts_.back().second = std::max(pts_.back().second, stored);
            return;
        }
        if (!pts_.empty()) stored = std::max(stored, pts_.back().second);
        pts_.emplace_back(decoded, stored);
    }
    // The stored position of decoded position 'at', between the points around it.
    uint64_t stored(uint64_t at) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (pts_.empty()) return 0;
        auto it = std::upper_bound(pts_.begin(), pts_.end(), at,
                                   [](uint64_t v, const std::pair<uint64_t, uint64_t>& p) { return v < p.first; });
        if (it == pts_.begin()) return pts_.front().second;
        if (it == pts_.end()) return pts_.back().second;
        const auto& a = *(it - 1);
        const auto& b = *it;
        const double f = double(at - a.first) / double(b.first - a.first);
        return a.second + uint64_t(f * double(b.second - a.second));
    }

private:
    mutable std::mutex mu_;
    std::vector<std::pair<uint64_t, uint64_t>> pts_;
};

}  // namespace leyenda
