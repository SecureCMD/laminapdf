// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "disk_cache.h"
#include "cpu/per_thread.h"

#include <libdeflate.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>
#include <system_error>

namespace fs = std::filesystem;

namespace leyenda::capi {

namespace {

constexpr char kMagic[4] = {'L', 'P', 'T', '1'};
constexpr size_t kHeader = 28;
constexpr size_t kMaxWaiting = size_t(64) << 20;
constexpr uint64_t kScreenPerDocument = uint64_t(48) << 20;
constexpr int kMaxSide = 1 << 14;

void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
void put64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint32_t get32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(p[i]) << (8 * i);
    return v;
}
uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

fs::path utf8Path(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string nameOf(char kind, uint64_t key) {
    static const char hex[] = "0123456789abcdef";
    std::string n(1, kind);
    for (int i = 15; i >= 0; --i) n += hex[(key >> (4 * i)) & 15];
    return n + ".lpt";
}

bool isDocumentDir(const std::string& s) {
    return s.size() == 64 &&
           std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool endsWith(const std::string& s, const char* tail) {
    const size_t n = std::strlen(tail);
    return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

// Each pixel as the difference from the one before it on its row.
void filter(uint8_t* p, int width, int height) {
    const size_t stride = size_t(width) * 4;
    for (int y = 0; y < height; ++y) {
        uint8_t* row = p + size_t(y) * stride;
        for (size_t i = stride; i-- > 4;) row[i] = uint8_t(row[i] - row[i - 4]);
    }
}

void unfilter(uint8_t* p, int width, int height) {
    const size_t stride = size_t(width) * 4;
    for (int y = 0; y < height; ++y) {
        uint8_t* row = p + size_t(y) * stride;
        for (size_t i = 4; i < stride; ++i) row[i] = uint8_t(row[i] + row[i - 4]);
    }
}

struct DecompressorFree {
    void operator()(libdeflate_decompressor* d) const { libdeflate_free_decompressor(d); }
};

}  // namespace

DiskCache::DiskCache(const std::string& dirUtf8, uint64_t limit)
    : root_(utf8Path(dirUtf8) / "leyendapdf-1"), limit_(limit ? limit : uint64_t(1) << 30) {
    busy_ = true;  // until the folder is scanned
    thread_ = std::thread([this] { run(); });
}

DiskCache::~DiskCache() {
    {
        std::lock_guard<std::mutex> lk(m_);
        stop_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

fs::path DiskCache::pathOf(const std::string& rel) const { return root_ / utf8Path(rel); }

bool DiskCache::get(const std::string& doc, char kind, uint64_t key, int width, int height, uint32_t format,
                    uint8_t* out) {
    if (width <= 0 || height <= 0 || width > kMaxSide || height > kMaxSide) return false;
    const std::string rel = doc + "/" + nameOf(kind, key);
    std::ifstream f(pathOf(rel), std::ios::binary);
    if (!f) return false;
    bool ok = false;
    try {
        uint8_t h[kHeader];
        if (f.read(reinterpret_cast<char*>(h), kHeader) && std::memcmp(h, kMagic, 4) == 0 &&
            get32(h + 4) == uint32_t(width) && get32(h + 8) == uint32_t(height) && get32(h + 12) == format &&
            get64(h + 16) == key) {
            const uint32_t n = get32(h + 24);
            const size_t raw = size_t(width) * size_t(height) * 4;
            if (n > 0 && n <= raw + raw / 8 + 1024) {
                std::vector<uint8_t> payload(n);
                if (f.read(reinterpret_cast<char*>(payload.data()), n)) {
                    struct Decompressor {
                        std::unique_ptr<libdeflate_decompressor, DecompressorFree> p{
                            libdeflate_alloc_decompressor()};
                    };
                    auto& d = perThread<Decompressor>([] {}).p;
                    if (d && libdeflate_zlib_decompress(d.get(), payload.data(), n, out, raw, nullptr) ==
                                 LIBDEFLATE_SUCCESS) {
                        unfilter(out, width, height);
                        ok = true;
                    }
                }
            }
        }
    } catch (...) {
        ok = false;
    }
    Task t;
    t.type = ok ? Task::Touch : Task::Remove;
    t.rel = rel;
    {
        std::lock_guard<std::mutex> lk(m_);
        tasks_.push_back(std::move(t));
    }
    cv_.notify_all();
    return ok;
}

void DiskCache::put(const std::string& doc, char kind, uint64_t key, int width, int height, uint32_t format,
                    std::vector<uint8_t> pixels) {
    if (width <= 0 || height <= 0 || width > kMaxSide || height > kMaxSide ||
        pixels.size() != size_t(width) * size_t(height) * 4)
        return;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (waitingBytes_ + pixels.size() > kMaxWaiting) return;
        waitingBytes_ += pixels.size();
        Task t;
        t.type = Task::Put;
        t.rel = doc + "/" + nameOf(kind, key);
        t.key = key;
        t.width = width;
        t.height = height;
        t.format = format;
        t.pixels = std::move(pixels);
        tasks_.push_back(std::move(t));
    }
    cv_.notify_all();
}

void DiskCache::clear() {
    {
        std::lock_guard<std::mutex> lk(m_);
        for (const Task& t : tasks_)
            if (t.type == Task::Put) waitingBytes_ -= t.pixels.size();
        tasks_.clear();
        Task t;
        t.type = Task::Clear;
        tasks_.push_back(std::move(t));
    }
    cv_.notify_all();
    flush();
}

uint64_t DiskCache::usage() {
    flush();
    return usage_.load();
}

size_t DiskCache::pending() {
    std::lock_guard<std::mutex> lk(m_);
    return waitingBytes_;
}

void DiskCache::flush() {
    std::unique_lock<std::mutex> lk(m_);
    idle_.wait(lk, [this] { return tasks_.empty() && !busy_; });
}

void DiskCache::run() {
    scan();
    std::unique_lock<std::mutex> lk(m_);
    for (;;) {
        if (tasks_.empty()) {
            busy_ = false;
            idle_.notify_all();
            if (stop_) return;
            cv_.wait(lk, [this] { return stop_ || !tasks_.empty(); });
            continue;
        }
        busy_ = true;
        Task t = std::move(tasks_.front());
        tasks_.pop_front();
        if (t.type == Task::Put) waitingBytes_ -= t.pixels.size();
        lk.unlock();
        try {
            switch (t.type) {
            case Task::Put: write(t); break;
            case Task::Touch: touch(t.rel); break;
            case Task::Remove: remove(t.rel); break;
            case Task::Clear: clearAll(); break;
            }
        } catch (...) {
        }
        usage_.store(total_);
        lk.lock();
    }
}

void DiskCache::scan() {
    std::error_code ec;
    fs::create_directories(root_, ec);
    for (fs::directory_iterator d(root_, ec), end; !ec && d != end; d.increment(ec)) {
        std::error_code e2;
        if (!d->is_directory(e2)) continue;
        const std::string doc = d->path().filename().string();
        if (!isDocumentDir(doc)) continue;
        for (fs::directory_iterator f(d->path(), e2), fend; !e2 && f != fend; f.increment(e2)) {
            const std::string name = f->path().filename().string();
            std::error_code e3;
            if (endsWith(name, ".tmp")) {
                fs::remove(f->path(), e3);
            } else if (endsWith(name, ".lpt")) {
                Entry e;
                e.bytes = f->file_size(e3);
                if (e3) continue;
                e.time = f->last_write_time(e3);
                if (e3) continue;
                index_[doc + "/" + name] = e;
                total_ += e.bytes;
            }
        }
    }
    usage_.store(total_);
    evict({});
}

void DiskCache::write(Task& t) {
    filter(t.pixels.data(), t.width, t.height);
    struct CompressorFree {
        void operator()(libdeflate_compressor* c) const { libdeflate_free_compressor(c); }
    };
    std::unique_ptr<libdeflate_compressor, CompressorFree> c(libdeflate_alloc_compressor(3));
    if (!c) return;
    const size_t bound = libdeflate_zlib_compress_bound(c.get(), t.pixels.size());
    std::vector<uint8_t> out(kHeader + bound);
    const size_t n = libdeflate_zlib_compress(c.get(), t.pixels.data(), t.pixels.size(), out.data() + kHeader, bound);
    if (n == 0) return;
    std::memcpy(out.data(), kMagic, 4);
    put32(out.data() + 4, uint32_t(t.width));
    put32(out.data() + 8, uint32_t(t.height));
    put32(out.data() + 12, t.format);
    put64(out.data() + 16, t.key);
    put32(out.data() + 24, uint32_t(n));
    out.resize(kHeader + n);

    const fs::path path = pathOf(t.rel);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    static std::atomic<uint64_t> serial{std::random_device{}()};
    fs::path tmp = path;
    tmp += "." + std::to_string(serial.fetch_add(1)) + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
        f.close();
        if (!f) {
            fs::remove(tmp, ec);
            return;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return;
    }
    auto it = index_.find(t.rel);
    if (it != index_.end()) total_ -= it->second.bytes;
    index_[t.rel] = Entry{out.size(), fs::file_time_type::clock::now()};
    total_ += out.size();
    evict(t.rel.substr(0, t.rel.find('/')) + (t.rel[t.rel.find('/') + 1] == 's' ? "/s" : ""));
}

void DiskCache::touch(const std::string& rel) {
    auto it = index_.find(rel);
    const auto now = fs::file_time_type::clock::now();
    if (it == index_.end()) return;
    // The file's time is the age that survives a restart; set it again only now and then.
    if (now - it->second.time > std::chrono::minutes(10)) {
        std::error_code ec;
        fs::last_write_time(pathOf(rel), now, ec);
    }
    it->second.time = now;
}

void DiskCache::remove(const std::string& rel) {
    std::error_code ec;
    fs::remove(pathOf(rel), ec);
    auto it = index_.find(rel);
    if (it == index_.end()) return;
    total_ -= it->second.bytes;
    index_.erase(it);
}

std::vector<fs::path> DiskCache::documentDirs() const {
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator d(root_, ec), end; !ec && d != end; d.increment(ec))
        if (isDocumentDir(d->path().filename().string())) dirs.push_back(d->path());
    return dirs;
}

void DiskCache::clearAll() {
    for (const fs::path& dir : documentDirs()) {
        std::error_code ec;
        std::vector<fs::path> files;
        for (fs::directory_iterator f(dir, ec), fend; !ec && f != fend; f.increment(ec)) {
            const std::string name = f->path().filename().string();
            if (endsWith(name, ".lpt") || endsWith(name, ".tmp")) files.push_back(f->path());
        }
        for (const fs::path& p : files) fs::remove(p, ec);
        fs::remove(dir, ec);  // only when empty
    }
    index_.clear();
    total_ = 0;
}

// The oldest go first: a document's screen tiles beyond their share ("doc/s"), then anything beyond the limit.
void DiskCache::evict(const std::string& screenOf) {
    auto drop = [&](std::vector<std::map<std::string, Entry>::iterator>& v, uint64_t& bytes, uint64_t target) {
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a->second.time < b->second.time; });
        std::vector<std::string> gone;
        for (auto it : v) {
            if (bytes <= target) break;
            bytes -= it->second.bytes;
            gone.push_back(it->first);
        }
        for (const std::string& rel : gone) remove(rel);
    };
    if (endsWith(screenOf, "/s")) {
        std::vector<std::map<std::string, Entry>::iterator> v;
        uint64_t bytes = 0;
        for (auto it = index_.lower_bound(screenOf);
             it != index_.end() && it->first.compare(0, screenOf.size(), screenOf) == 0; ++it) {
            v.push_back(it);
            bytes += it->second.bytes;
        }
        if (bytes > kScreenPerDocument) drop(v, bytes, kScreenPerDocument / 4 * 3);
    }
    if (total_ > limit_) {
        std::vector<std::map<std::string, Entry>::iterator> v;
        for (auto it = index_.begin(); it != index_.end(); ++it) v.push_back(it);
        uint64_t bytes = total_;
        drop(v, bytes, limit_ / 10 * 9);
        for (const fs::path& dir : documentDirs()) {
            std::error_code ec;
            fs::remove(dir, ec);  // only when empty
        }
    }
}

}  // namespace leyenda::capi
