// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// ZIP archives (APPNOTE 6.3): a reader with limits for untrusted input, and a writer. Entries are stored or
// deflated; encrypted entries, other methods and archives split over several disks are refused.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace leyenda::zip {

struct Limits {
    size_t maxEntries = 4096;
    size_t maxNameLength = 1024;
    uint64_t maxEntrySize = uint64_t(512) << 20;  // uncompressed bytes of one entry
    uint64_t maxTotalSize = uint64_t(1) << 30;    // uncompressed bytes of all entries
    uint32_t maxRatio = 250;                      // uncompressed to compressed bytes, for entries above
    uint64_t ratioFloor = uint64_t(1) << 20;      // this uncompressed size
};

struct Entry {
    std::string name;       // UTF-8: as stored when flagged so or well-formed, else decoded from code page 437
    uint16_t method = 0;    // 0 stored, 8 deflated
    uint16_t flags = 0;     // general purpose bits as in the central directory
    uint16_t dosTime = 0, dosDate = 0;
    uint32_t crc = 0;
    uint64_t compressedSize = 0, size = 0;
    uint64_t headerOffset = 0;  // the local header
    uint64_t dataOffset = 0;    // the entry's stored bytes
    uint64_t endOffset = 0;     // past its stored bytes and data descriptor
    uint16_t localExtraLength = 0;
    bool directory() const { return !name.empty() && name.back() == '/'; }
};

struct Archive {
    std::vector<Entry> entries;  // in central directory order
    std::string comment;
    bool zip64 = false;

    // The entry of that name; -1 when none.
    int find(std::string_view name) const;
};

// Reads the central directory of 'data' and checks every entry against its local header: names that are
// relative paths without "." or ".." segments, backslashes or drive letters; no duplicates; sizes within the
// limits and the data. The entries, in the order of their local headers, must fill the archive from its first
// byte to the central directory without gaps or overlaps, the central directory must run to its end record,
// and the archive comment must hold no ZIP record signature. False, with 'error' set, when any check fails.
bool read(const uint8_t* data, size_t size, Archive& out, std::string& error, const Limits& limits = {});

// Whether 'n' is a relative path of non-empty segments, none "." or "..", without backslashes, control characters
// or a drive letter.
bool safeName(std::string_view n);
// Whether 's' is well-formed UTF-8 (no overlong forms, surrogates or code points past U+10FFFF).
bool validUtf8(std::string_view s);
// 's' with each byte that does not belong to a well-formed UTF-8 sequence replaced by U+FFFD.
std::string repairUtf8(std::string_view s);

// An entry's bytes, inflated and checked against its size and CRC-32. False, with 'error' set, otherwise.
bool extract(const uint8_t* data, size_t size, const Entry& e, std::string& out, std::string& error);

// Writes an archive, entries in the order added. Names are taken as given.
class Writer {
public:
    // Adds an entry: stored when 'compress' is false, else deflated (stored when that is not smaller).
    void add(std::string_view name, const uint8_t* p, size_t n, bool compress);
    void add(std::string_view name, std::string_view bytes, bool compress) {
        add(name, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), compress);
    }
    // Adds an entry of an archive read with read(), byte for byte: its local header, stored bytes and data
    // descriptor as they are, and in the central directory the same name bytes and flags. With 'rename', only the
    // name changes (UTF-8, flagged as such when it is not ASCII). False when the entry does not lie within 'data'.
    bool copy(const uint8_t* data, size_t size, const Entry& e, std::string_view rename = {});
    // The time and date written for entries added from now on (MS-DOS format); 1980-01-01 00:00 by default.
    void setTime(uint16_t dosTime, uint16_t dosDate) {
        time_ = dosTime;
        date_ = dosDate;
    }
    // The archive with its central directory; empty when it would need ZIP64 (4 GB or 65535 entries). The
    // writer is spent.
    std::string finish();

private:
    struct Written {
        std::string name;  // as stored
        uint16_t flags, version, method, time, date;
        uint32_t crc;
        uint64_t compressedSize, size, offset;
    };
    void put(std::string_view name, uint16_t method, uint32_t crc, uint64_t compressedSize, uint64_t size,
             const uint8_t* stored, size_t storedSize, uint16_t time, uint16_t date);
    std::string out_;
    std::vector<Written> written_;
    uint16_t time_ = 0, date_ = 0x21;
    bool overflow_ = false;
};

}  // namespace leyenda::zip
