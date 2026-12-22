// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

#include "io/byte_source.h"

namespace leyenda {

namespace {

constexpr uint64_t kBlock = 1024;      // wanted ranges are widened to whole blocks
constexpr uint64_t kJoinGap = 16384;   // and joined across gaps up to this

// Disjoint, non-adjacent ranges [start, end) keyed by start.
using Ranges = std::map<uint64_t, uint64_t>;

void insertRange(Ranges& r, uint64_t a, uint64_t b) {
    if (a >= b) return;
    auto it = r.upper_bound(a);
    if (it != r.begin()) {
        auto prev = std::prev(it);
        if (prev->second >= a) {
            a = prev->first;
            b = std::max(b, prev->second);
            it = r.erase(prev);
        }
    }
    while (it != r.end() && it->first <= b) {
        b = std::max(b, it->second);
        it = r.erase(it);
    }
    r.emplace(a, b);
}

// Whether [a, b) lies inside one range.
bool covers(const Ranges& r, uint64_t a, uint64_t b) {
    auto it = r.upper_bound(a);
    if (it == r.begin()) return false;
    --it;
    return it->first <= a && it->second >= b;
}

}  // namespace

struct PartialSource::State {
    mutable std::mutex mu;
    Ranges have;
    mutable Ranges want;
    uint64_t received = 0;
    std::atomic<bool> complete{false};
};

std::shared_ptr<PartialSource> PartialSource::create(uint64_t size) {
    if (size > uint64_t(SIZE_MAX) - 1) return nullptr;
    std::shared_ptr<PartialSource> s(new PartialSource());
    s->st_ = std::make_unique<State>();
    s->buf_ = static_cast<uint8_t*>(std::calloc(size_t(size) + 1, 1));
    if (!s->buf_) return nullptr;
    s->size_ = size_t(size);
    if (size == 0) s->st_->complete = true;
    return s;
}

PartialSource::~PartialSource() { std::free(buf_); }

bool PartialSource::partial() const { return !st_->complete.load(std::memory_order_acquire); }

bool PartialSource::has(uint64_t off, uint64_t n) const {
    if (off > size_ || n > size_ - off) return false;
    if (n == 0 || !partial()) return true;
    std::lock_guard<std::mutex> lk(st_->mu);
    return covers(st_->have, off, off + n);
}

uint64_t PartialSource::contiguous(uint64_t off) const {
    if (off >= size_) return 0;
    if (!partial()) return size_ - off;
    std::lock_guard<std::mutex> lk(st_->mu);
    auto it = st_->have.upper_bound(off);
    if (it == st_->have.begin()) return 0;
    --it;
    return it->second > off ? it->second - off : 0;
}

void PartialSource::want(uint64_t off, uint64_t n) const {
    if (off >= size_ || n == 0 || !partial()) return;
    const uint64_t end = n > size_ - off ? size_ : off + n;
    const uint64_t a = off / kBlock * kBlock;
    const uint64_t b = std::min<uint64_t>(size_, (end + kBlock - 1) / kBlock * kBlock);
    std::lock_guard<std::mutex> lk(st_->mu);
    insertRange(st_->want, a, b);
}

bool PartialSource::add(uint64_t off, const uint8_t* p, size_t n) {
    if (off > size_ || n > size_ - off) return false;
    if (n == 0) return true;
    std::lock_guard<std::mutex> lk(st_->mu);
    // Only bytes not received yet are written.
    uint64_t at = off;
    const uint64_t end = off + n;
    auto it = st_->have.upper_bound(at);
    if (it != st_->have.begin()) {
        auto prev = std::prev(it);
        if (prev->second > at) at = std::min(end, prev->second);
    }
    while (at < end) {
        uint64_t gapEnd = end;
        if (it != st_->have.end() && it->first < end) gapEnd = it->first;
        if (gapEnd > at) {
            std::memcpy(buf_ + at, p + (at - off), size_t(gapEnd - at));
            st_->received += gapEnd - at;
        }
        if (it == st_->have.end() || it->first >= end) break;
        at = std::min(end, it->second);
        ++it;
    }
    insertRange(st_->have, off, end);
    if (st_->received >= size_) st_->complete.store(true, std::memory_order_release);
    return true;
}

uint64_t PartialSource::received() const {
    std::lock_guard<std::mutex> lk(st_->mu);
    return st_->received;
}

std::vector<std::pair<uint64_t, uint64_t>> PartialSource::wanted() const {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    std::lock_guard<std::mutex> lk(st_->mu);
    if (st_->complete.load(std::memory_order_relaxed)) {
        st_->want.clear();
        return out;
    }
    // What is still missing of each wanted range; ranges now received are forgotten.
    Ranges still;
    for (const auto& [a, b] : st_->want) {
        uint64_t at = a;
        auto it = st_->have.upper_bound(at);
        if (it != st_->have.begin() && std::prev(it)->second > at) at = std::prev(it)->second;
        while (at < b) {
            const uint64_t gapEnd = it != st_->have.end() ? std::min(b, it->first) : b;
            if (gapEnd > at) insertRange(still, at, gapEnd);
            if (it == st_->have.end() || it->first >= b) break;
            at = it->second;
            ++it;
        }
    }
    st_->want = still;
    for (const auto& [a, b] : still) {
        if (!out.empty() && a - (out.back().first + out.back().second) <= kJoinGap)
            out.back().second = b - out.back().first;
        else
            out.emplace_back(a, b - a);
    }
    return out;
}

namespace {

class SharedSource final : public ByteSource {
public:
    explicit SharedSource(std::shared_ptr<const ByteSource> s) : s_(std::move(s)) {}
    const uint8_t* data() const override { return s_->data(); }
    size_t size() const override { return s_->size(); }
    void release(const uint8_t* p, size_t n) const override { s_->release(p, n); }
    bool partial() const override { return s_->partial(); }
    bool has(uint64_t off, uint64_t n) const override { return s_->has(off, n); }
    uint64_t contiguous(uint64_t off) const override { return s_->contiguous(off); }
    void want(uint64_t off, uint64_t n) const override { s_->want(off, n); }

private:
    std::shared_ptr<const ByteSource> s_;
};

}  // namespace

std::unique_ptr<ByteSource> shareSource(std::shared_ptr<const ByteSource> src) {
    return std::make_unique<SharedSource>(std::move(src));
}

}  // namespace leyenda
