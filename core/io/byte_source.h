// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Read-only views of document bytes.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace lamina {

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
};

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

}  // namespace lamina
