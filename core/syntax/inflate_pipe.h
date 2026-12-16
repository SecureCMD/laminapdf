// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A Flate stream inflated on a helper thread while its reader uses what came before.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "syntax/document.h"
#include "syntax/filters.h"

namespace lamina {

// A Flate stream inflated on a helper thread, a few pieces ahead of the reader (decoding overlaps its use).
class InflatePipe {
public:
    static constexpr size_t kPiece = size_t(1) << 20;
    // 'data' must stay valid until the pipe is destroyed; 'own' (decrypted data) is kept here for that.
    InflatePipe(const uint8_t* data, size_t len, std::vector<uint8_t> own = {}) : own_(std::move(own)) {
        if (!own_.empty()) data = own_.data(), len = own_.size();
        th_ = std::thread([this, data, len] {
            flateChunks(data, len, kPiece, [this](const uint8_t* b, size_t n) {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stop_ || ready_.size() < 2; });
                if (stop_) return false;
                ready_.emplace_back(b, b + n);
                cv_.notify_all();
                return true;
            });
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
                cur_ = std::move(ready_.front());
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
    // Opens a pipe over 's' when it is a plain Flate stream (else null).
    static std::unique_ptr<InflatePipe> open(Document& doc, const Stream* s) {
        std::vector<uint8_t> dec;
        const uint8_t* data = nullptr;
        size_t len = 0;
        if (!doc.flateSource(s, dec, data, len)) return nullptr;
        return std::make_unique<InflatePipe>(data, len, std::move(dec));
    }

private:
    std::vector<uint8_t> own_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::vector<uint8_t>> ready_;
    std::vector<uint8_t> cur_;
    size_t off_ = 0;
    bool done_ = false, stop_ = false;
    std::thread th_;
};

}  // namespace lamina
