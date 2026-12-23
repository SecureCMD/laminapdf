// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Read-only views of document bytes.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace leyenda {

// Contiguous, immutable bytes that stay valid for the lifetime of the source.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual const uint8_t* data() const = 0;
    virtual size_t size() const = 0;
    // The bytes [p, p + n) of data() will not be needed again soon: a mapped file gives the memory of their
    // whole pages back to the system (they are read from the file again if used). Other sources keep them.
    virtual void release(const uint8_t* p, size_t n) const {
        (void)p;
        (void)n;
    }
    // Sources whose bytes arrive over time. Bytes not received yet read as zero.
    virtual bool partial() const { return false; }  // some bytes have not been received yet
    virtual bool has(uint64_t off, uint64_t n) const {
        (void)off;
        (void)n;
        return true;
    }
    // How many bytes from 'off' on have been received without a gap.
    virtual uint64_t contiguous(uint64_t off) const { return off < size() ? size() - off : 0; }
    // Asks for the bytes [off, off + n) that have not been received.
    virtual void want(uint64_t off, uint64_t n) const {
        (void)off;
        (void)n;
    }
};

// The bytes of a file of known length, received piece by piece in any order. Thread-safe.
class PartialSource final : public ByteSource {
public:
    // Null when the memory cannot be reserved.
    static std::shared_ptr<PartialSource> create(uint64_t size);
    ~PartialSource() override;
    const uint8_t* data() const override { return buf_; }
    size_t size() const override { return size_; }
    bool partial() const override;
    bool has(uint64_t off, uint64_t n) const override;
    uint64_t contiguous(uint64_t off) const override;
    void want(uint64_t off, uint64_t n) const override;
    // Copies in the bytes of the file at 'off' that have not been received yet. False when out of range.
    bool add(uint64_t off, const uint8_t* p, size_t n);
    uint64_t received() const;
    // The ranges asked for and still missing, merged and in file order, as (offset, length).
    std::vector<std::pair<uint64_t, uint64_t>> wanted() const;

private:
    PartialSource() = default;
    struct State;
    uint8_t* buf_ = nullptr;
    size_t size_ = 0;
    std::unique_ptr<State> st_;
};

// Shares a source with others (documents opened from the same received bytes).
std::unique_ptr<ByteSource> shareSource(std::shared_ptr<const ByteSource> src);

// Memory-maps a file read-only. Returns null and sets 'err' on failure.
std::unique_ptr<ByteSource> mapFile(const std::string& path, std::string& err);

// Memory-maps an open file descriptor read-only (POSIX). The descriptor stays the caller's: the mapping keeps
// the file referenced, so it may be closed after this call. Returns null and sets 'err' on failure, and
// always on Windows.
std::unique_ptr<ByteSource> mapFd(int fd, std::string& err);

// Wraps caller-owned memory, which must outlive the source.
std::unique_ptr<ByteSource> borrowMemory(const uint8_t* data, size_t size);

// Takes ownership of 'data' (size bytes).
std::unique_ptr<ByteSource> adoptMemory(std::unique_ptr<uint8_t[]> data, size_t size);

}  // namespace leyenda
