// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Page images kept on disk between runs, per document.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace leyenda::capi {

class DiskCache {
public:
    DiskCache(const std::string& dirUtf8, uint64_t limit);
    ~DiskCache();
    DiskCache(const DiskCache&) = delete;
    DiskCache& operator=(const DiskCache&) = delete;

    // Reads the image stored under (doc, kind, key) into out (width * height * 4 bytes). False when there is
    // none of that size and format, or it cannot be read (then it is removed).
    bool get(const std::string& doc, char kind, uint64_t key, int width, int height, uint32_t format, uint8_t* out);
    // Stores an image, in the background. Dropped when too much is waiting.
    void put(const std::string& doc, char kind, uint64_t key, int width, int height, uint32_t format,
             std::vector<uint8_t> pixels);
    void clear();
    uint64_t usage();
    void flush();  // waits until everything put so far is written
    uint64_t usageNow() const { return usage_.load(); }  // without waiting
    size_t pending();                                    // pixel bytes waiting to be written

private:
    struct Task {
        enum Type { Put, Touch, Remove, Clear } type = Put;
        std::string rel;  // doc/name
        uint64_t key = 0;
        int width = 0, height = 0;
        uint32_t format = 0;
        std::vector<uint8_t> pixels;
    };
    struct Entry {
        uint64_t bytes = 0;
        std::filesystem::file_time_type time;
    };

    std::filesystem::path pathOf(const std::string& rel) const;
    void run();
    void scan();
    void write(Task& t);
    void touch(const std::string& rel);
    void remove(const std::string& rel);
    void clearAll();
    std::vector<std::filesystem::path> documentDirs() const;
    void evict(const std::string& doc);

    std::filesystem::path root_;
    uint64_t limit_;

    std::mutex m_;
    std::condition_variable cv_, idle_;
    std::deque<Task> tasks_;
    size_t waitingBytes_ = 0;
    bool busy_ = false, stop_ = false;
    std::thread thread_;

    // Writer thread only.
    std::map<std::string, Entry> index_;
    uint64_t total_ = 0;
    std::atomic<uint64_t> usage_{0};
};

}  // namespace leyenda::capi
