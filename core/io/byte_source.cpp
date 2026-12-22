// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "io/byte_source.h"

#include <atomic>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <new>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace leyenda {

namespace {

class MemorySource final : public ByteSource {
public:
    MemorySource(const uint8_t* d, size_t n) : d_(d), n_(n) {}
    const uint8_t* data() const override { return d_; }
    size_t size() const override { return n_; }

private:
    const uint8_t* d_;
    size_t n_;
};

class OwnedSource final : public ByteSource {
public:
    OwnedSource(std::unique_ptr<uint8_t[]> d, size_t n) : d_(std::move(d)), n_(n) {}
    const uint8_t* data() const override { return d_.get(); }
    size_t size() const override { return n_; }

private:
    std::unique_ptr<uint8_t[]> d_;
    size_t n_;
};

// An empty file cannot be mapped; it is represented by an empty memory source.
const uint8_t kEmpty[1] = {0};

#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

class MappedFile final : public ByteSource {
public:
    MappedFile(HANDLE file, HANDLE mapping, const uint8_t* d, size_t n) : file_(file), mapping_(mapping), d_(d), n_(n) {}
    ~MappedFile() override {
        if (d_ && d_ != kEmpty) UnmapViewOfFile(d_);
        if (mapping_) CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    const uint8_t* data() const override { return d_; }
    size_t size() const override { return n_; }

private:
    HANDLE file_, mapping_;
    const uint8_t* d_;
    size_t n_;
};
#else
class MappedFile final : public ByteSource {
public:
    MappedFile(const uint8_t* d, size_t n, int fd = -1) : d_(d), n_(n), fd_(fd) {}
    ~MappedFile() override {
        if (d_ && d_ != kEmpty) munmap(const_cast<uint8_t*>(d_), n_);
        if (fd_ >= 0) ::close(fd_);
    }
    const uint8_t* data() const override { return d_; }
    size_t size() const override { return n_; }
    void release(const uint8_t* p, size_t n) const override {
        if (!d_ || d_ == kEmpty || p < d_ || n > n_ || size_t(p - d_) > n_ - n) return;
        static const size_t page = size_t(sysconf(_SC_PAGESIZE));
        const uintptr_t lo = (reinterpret_cast<uintptr_t>(p) + page - 1) & ~(page - 1);
        const uintptr_t hi = (reinterpret_cast<uintptr_t>(p) + n) & ~(page - 1);
        if (hi <= lo) return;
#ifdef __APPLE__
        // The same file pages mapped again in place: the process no longer holds them.
        if (fd_ >= 0 && !remapFailed_.load(std::memory_order_relaxed) &&
            mmap(reinterpret_cast<void*>(lo), hi - lo, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd_,
                 off_t(lo - reinterpret_cast<uintptr_t>(d_))) == MAP_FAILED)
            remapFailed_.store(true, std::memory_order_relaxed);  // not tried again
#else
        madvise(reinterpret_cast<void*>(lo), hi - lo, MADV_DONTNEED);  // read-only file pages
#endif
    }

private:
    const uint8_t* d_;
    size_t n_;
    int fd_;
    mutable std::atomic<bool> remapFailed_{false};
};
#endif

}  // namespace

std::unique_ptr<ByteSource> borrowMemory(const uint8_t* data, size_t size) {
    return std::make_unique<MemorySource>(size ? data : kEmpty, size);
}

std::unique_ptr<ByteSource> adoptMemory(std::unique_ptr<uint8_t[]> data, size_t size) {
    if (!size) return std::make_unique<MemorySource>(kEmpty, 0);
    return std::make_unique<OwnedSource>(std::move(data), size);
}

#ifdef _WIN32
std::unique_ptr<ByteSource> mapFile(const std::string& path, std::string& err) {
    HANDLE f = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        err = "cannot open file";
        return nullptr;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart < 0) {
        CloseHandle(f);
        err = "cannot read file size";
        return nullptr;
    }
    if (sz.QuadPart == 0) return std::make_unique<MappedFile>(f, nullptr, kEmpty, 0);
    // A mapped file cannot be truncated by another program while the mapping lasts (a build rewriting the
    // document being viewed): files up to kReadWhole are read into memory and closed instead.
    constexpr LONGLONG kReadWhole = LONGLONG(64) << 20;
    if (sz.QuadPart <= kReadWhole) {
        const size_t n = size_t(sz.QuadPart);
        std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[n]);
        size_t got = 0;
        while (buf && got < n) {
            DWORD r = 0;
            const DWORD want = DWORD(std::min<size_t>(n - got, size_t(1) << 30));
            if (!ReadFile(f, buf.get() + got, want, &r, nullptr) || r == 0) break;
            got += r;
        }
        CloseHandle(f);
        if (!buf || got != n) {
            err = "cannot read file";
            return nullptr;
        }
        return std::make_unique<OwnedSource>(std::move(buf), n);
    }
    HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m) {
        CloseHandle(f);
        err = "cannot map file";
        return nullptr;
    }
    void* v = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    if (!v) {
        CloseHandle(m);
        CloseHandle(f);
        err = "cannot map file";
        return nullptr;
    }
    return std::make_unique<MappedFile>(f, m, static_cast<const uint8_t*>(v), size_t(sz.QuadPart));
}

std::unique_ptr<ByteSource> mapFd(int, std::string& err) {
    err = "file descriptors are not supported on this platform";
    return nullptr;
}
#else
std::unique_ptr<ByteSource> mapFd(int fd, std::string& err) {
    struct stat st {};
    if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 0) {
        err = "cannot read file size";
        return nullptr;
    }
    size_t n = size_t(st.st_size);
    if (n == 0) return std::make_unique<MappedFile>(kEmpty, 0);
    void* m = mmap(nullptr, n, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) {
        err = "cannot map file";
        return nullptr;
    }
#ifdef __APPLE__
    return std::make_unique<MappedFile>(static_cast<const uint8_t*>(m), n, fcntl(fd, F_DUPFD_CLOEXEC, 0));
#else
    return std::make_unique<MappedFile>(static_cast<const uint8_t*>(m), n);
#endif
}

std::unique_ptr<ByteSource> mapFile(const std::string& path, std::string& err) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        err = "cannot open file";
        return nullptr;
    }
    auto s = mapFd(fd, err);
    ::close(fd);  // the mapping keeps the file referenced
    return s;
}
#endif

}  // namespace leyenda
