// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A Flate stream inflated on a helper thread while its reader uses what came before.
#pragma once
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "io/byte_source.h"
#include "cpu/thread_limit.h"
#include "syntax/document.h"
#include "syntax/filters.h"

namespace leyenda {

// A Flate stream inflated on a helper thread, a few pieces ahead of the reader (decoding overlaps its use).
class InflatePipe {
public:
    static constexpr size_t kPiece = size_t(1) << 20;
    // 'data' must stay valid until the pipe is destroyed; 'own' (decrypted data) is kept here for that.
    // 'parallel': a large stream may be inflated on several threads (for readers that keep up with that);
    // 'source', when 'data' lies in it, then gets back the memory of what has been read; 'bytes' as flateParallel's.
    InflatePipe(const uint8_t* data, size_t len, std::vector<uint8_t> own = {}, bool parallel = false,
                const ByteSource* source = nullptr, bool bytes = true)
        : own_(std::move(own)) {
        if (!own_.empty()) data = own_.data(), len = own_.size(), source = nullptr;
        th_ = std::thread([this, data, len, parallel, source, bytes, limit = ThreadLimit::current()] {
            const ThreadLimit keep(limit);
            size_t released = 0;
            std::atomic<size_t> in{0};  // input read for the output so far (decoding threads may set it)
            auto raise = [&in](size_t k) {
                size_t v = in.load(std::memory_order_relaxed);
                while (k > v && !in.compare_exchange_weak(v, k, std::memory_order_relaxed)) {}
            };
            auto consumed = [&released, &raise, data, source](size_t k) {
                raise(k);
                if (!source || k <= released) return;
                source->release(data + released, k - released);
                released = k;
            };
            auto push = [this, &in](FlateBuf&& v) {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stop_ || ready_.size() < 2; });
                if (stop_) return false;
                ready_.push_back({std::move(v), in.load(std::memory_order_relaxed)});
                cv_.notify_all();
                return true;
            };
            if (!parallel || !flateParallel(data, len, push, 0, 0, consumed, bytes))
                flateChunks(
                    data, len, kPiece, [&push](const uint8_t* b, size_t n) { return push(FlateBuf::of(std::vector<uint8_t>(b, b + n))); },
                    raise);
            std::lock_guard<std::mutex> lk(mu_);
            done_ = true;
            cv_.notify_all();
        });
    }
    ~InflatePipe() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            cv_.notify_all();
        }
        th_.join();
    }
    InflatePipe(const InflatePipe&) = delete;
    InflatePipe& operator=(const InflatePipe&) = delete;
    // Up to 'cap' bytes; 0 at the end of the stream.
    size_t read(uint8_t* out, size_t cap) {
        size_t got = 0;
        while (got < cap) {
            if (off_ == cur_.size()) {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return !ready_.empty() || done_; });
                if (ready_.empty()) break;
                cur_ = std::move(ready_.front().data);
                inAt_ = ready_.front().in;
                ready_.pop_front();
                off_ = 0;
                cv_.notify_all();
            }
            const size_t k = std::min(cap - got, cur_.size() - off_);
            memcpy(out + got, cur_.data() + off_, k);
            got += k;
            off_ += k;
        }
        return got;
    }
    // Input bytes read to produce the output read so far (by the reading thread).
    size_t inputAt() const { return inAt_; }
    // Opens a pipe over 's' when it is a plain Flate stream (else null).
    static std::unique_ptr<InflatePipe> open(Document& doc, const Stream* s, bool parallel = false, bool bytes = true) {
        std::vector<uint8_t> dec;
        const uint8_t* data = nullptr;
        size_t len = 0;
        if (!doc.flateSource(s, dec, data, len)) return nullptr;
        return std::make_unique<InflatePipe>(data, len, std::move(dec), parallel, parallel ? &doc.source() : nullptr,
                                             bytes);
    }

private:
    std::vector<uint8_t> own_;
    std::mutex mu_;
    std::condition_variable cv_;
    struct Piece {
        FlateBuf data;
        size_t in = 0;  // input read to produce it
    };
    std::deque<Piece> ready_;
    FlateBuf cur_;
    size_t off_ = 0, inAt_ = 0;
    bool done_ = false, stop_ = false;
    std::thread th_;
};

}  // namespace leyenda
