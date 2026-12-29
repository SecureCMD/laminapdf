// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "io/zip.h"

#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>

namespace leyenda::zip {

namespace {

constexpr uint32_t kLocalSig = 0x04034b50;
constexpr uint32_t kCentralSig = 0x02014b50;
constexpr uint32_t kEndSig = 0x06054b50;
constexpr uint32_t kEnd64Sig = 0x06064b50;
constexpr uint32_t kLocator64Sig = 0x07064b50;
constexpr uint32_t kDescriptorSig = 0x08074b50;
constexpr size_t kEndSize = 22, kLocator64Size = 20, kEnd64Size = 56, kCentralSize = 46, kLocalSize = 30;
constexpr uint16_t kFlagEncrypted = 1, kFlagDescriptor = 8, kFlagStrongEncryption = 64, kFlagUtf8 = 0x800;
constexpr uint32_t k32 = 0xffffffffu;
constexpr uint16_t k16 = 0xffff;

uint16_t u16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t u64(const uint8_t* p) { return uint64_t(u32(p)) | uint64_t(u32(p + 4)) << 32; }

// Whether [off, off + n) lies within 'size' bytes.
bool within(uint64_t off, uint64_t n, uint64_t size) { return off <= size && n <= size - off; }

bool bad(std::string& error, const char* what) {
    error = what;
    return false;
}

// A relative path of non-empty segments, none "." or "..", without backslashes, control characters or a drive.
bool safeName(std::string_view n) {
    if (n.empty() || n.front() == '/') return false;
    if (n.size() >= 2 && n[1] == ':') return false;
    for (const char ch : n)
        if (static_cast<unsigned char>(ch) < 0x20 || ch == '\\' || ch == 0x7f) return false;
    const std::string_view body = n.back() == '/' ? n.substr(0, n.size() - 1) : n;
    if (body.empty()) return false;
    size_t start = 0;
    while (start <= body.size()) {
        size_t end = body.find('/', start);
        if (end == std::string_view::npos) end = body.size();
        const std::string_view seg = body.substr(start, end - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        start = end + 1;
    }
    return true;
}

// The ZIP64 extended information of an extra field: the values whose 32-bit fields were all ones, in order.
bool zip64Extra(const uint8_t* p, size_t n, bool wantSize, bool wantCompressed, bool wantOffset, uint64_t& size,
                uint64_t& compressed, uint64_t& offset) {
    size_t i = 0;
    while (i + 4 <= n) {
        const uint16_t id = u16(p + i), len = u16(p + i + 2);
        if (len > n - i - 4) return false;
        if (id == 1) {
            const uint8_t* q = p + i + 4;
            size_t left = len;
            auto take = [&](bool want, uint64_t& v) {
                if (!want) return true;
                if (left < 8) return false;
                v = u64(q);
                q += 8;
                left -= 8;
                return true;
            };
            return take(wantSize, size) && take(wantCompressed, compressed) && take(wantOffset, offset);
        }
        i += 4 + size_t(len);
    }
    return !wantSize && !wantCompressed && !wantOffset;
}

uint32_t crcOf(const uint8_t* p, size_t n) {
    uLong c = crc32(0L, Z_NULL, 0);
    while (n) {
        const uInt k = uInt(std::min<size_t>(n, size_t(1) << 30));
        c = crc32(c, p, k);
        p += k;
        n -= k;
    }
    return uint32_t(c);
}

}  // namespace

int Archive::find(std::string_view name) const {
    for (size_t i = 0; i < entries.size(); ++i)
        if (entries[i].name == name) return int(i);
    return -1;
}

bool read(const uint8_t* data, size_t size, Archive& out, std::string& error, const Limits& limits) {
    out = Archive();
    if (!data || size < kEndSize) return bad(error, "not a ZIP archive");
    // the end of central directory record: the last one whose comment runs to the end of the data
    const size_t lowest = size > kEndSize + 0xffff ? size - kEndSize - 0xffff : 0;
    size_t end = std::numeric_limits<size_t>::max();
    for (size_t at = size - kEndSize + 1; at-- > lowest;)
        if (u32(data + at) == kEndSig && at + kEndSize + u16(data + at + 20) == size) {
            end = at;
            break;
        }
    if (end == std::numeric_limits<size_t>::max()) return bad(error, "not a ZIP archive: no end of central directory");
    const uint8_t* e = data + end;
    uint64_t count = u16(e + 10), cdSize = u32(e + 12), cdOffset = u32(e + 16);
    if (u16(e + 4) != 0 || u16(e + 6) != 0 || u16(e + 8) != u16(e + 10))
        return bad(error, "ZIP archives over several disks are not supported");
    out.comment.assign(reinterpret_cast<const char*>(e + 22), u16(e + 20));
    uint64_t cdLimit = end;  // the central directory ends before this
    if (count == k16 || cdSize == k32 || cdOffset == k32) {
        if (end < kLocator64Size || u32(e - kLocator64Size) != kLocator64Sig)
            return bad(error, "ZIP64 archive without its end of central directory locator");
        const uint8_t* loc = e - kLocator64Size;
        const uint64_t rec = u64(loc + 8);
        if (u32(loc + 4) != 0 || u32(loc + 16) > 1) return bad(error, "ZIP archives over several disks are not supported");
        if (!within(rec, kEnd64Size, end - kLocator64Size) || u32(data + rec) != kEnd64Sig)
            return bad(error, "damaged ZIP64 end of central directory");
        const uint8_t* r = data + rec;
        if (u32(r + 16) != 0 || u32(r + 20) != 0 || u64(r + 24) != u64(r + 32))
            return bad(error, "ZIP archives over several disks are not supported");
        count = u64(r + 32);
        cdSize = u64(r + 40);
        cdOffset = u64(r + 48);
        cdLimit = rec;
        out.zip64 = true;
    }
    if (count > limits.maxEntries) return bad(error, "too many ZIP entries");
    if (!within(cdOffset, cdSize, cdLimit) || cdOffset + cdSize != cdLimit)
        return bad(error, "the ZIP central directory is not where the archive says");
    // every central directory entry takes at least kCentralSize bytes
    if (count > cdSize / kCentralSize) return bad(error, "the ZIP central directory is too short for its entries");
    out.entries.reserve(size_t(count));
    std::unordered_set<std::string> names;
    uint64_t total = 0;
    uint64_t at = cdOffset;
    for (uint64_t i = 0; i < count; ++i) {
        if (!within(at, kCentralSize, cdOffset + cdSize) || u32(data + at) != kCentralSig)
            return bad(error, "damaged ZIP central directory");
        const uint8_t* c = data + at;
        const uint16_t nameLen = u16(c + 28), extraLen = u16(c + 30), commentLen = u16(c + 32);
        const uint64_t next = at + kCentralSize + nameLen + extraLen + commentLen;
        if (next > cdOffset + cdSize) return bad(error, "damaged ZIP central directory");
        Entry x;
        x.flags = u16(c + 8);
        x.method = u16(c + 10);
        x.dosTime = u16(c + 12);
        x.dosDate = u16(c + 14);
        x.crc = u32(c + 16);
        x.compressedSize = u32(c + 20);
        x.size = u32(c + 24);
        x.headerOffset = u32(c + 42);
        if (u16(c + 34) != 0 && u16(c + 34) != k16) return bad(error, "ZIP archives over several disks are not supported");
        if (nameLen > limits.maxNameLength) return bad(error, "a ZIP entry name is too long");
        x.name.assign(reinterpret_cast<const char*>(c + kCentralSize), nameLen);
        const bool wantSize = x.size == k32, wantCompressed = x.compressedSize == k32, wantOffset = x.headerOffset == k32;
        if ((wantSize || wantCompressed || wantOffset) &&
            !zip64Extra(c + kCentralSize + nameLen, extraLen, wantSize, wantCompressed, wantOffset, x.size,
                        x.compressedSize, x.headerOffset))
            return bad(error, "damaged ZIP64 extra field");
        if (x.flags & (kFlagEncrypted | kFlagStrongEncryption)) return bad(error, "encrypted ZIP entries are not supported");
        if (x.method != 0 && x.method != 8) return bad(error, "a ZIP entry uses a compression method not supported");
        if (!safeName(x.name)) return bad(error, "a ZIP entry name is not a safe relative path");
        if (!names.insert(x.name).second) return bad(error, "two ZIP entries have the same name");
        if (x.directory() && x.size != 0) return bad(error, "a ZIP directory entry has data");
        if (x.method == 0 && x.size != x.compressedSize) return bad(error, "a stored ZIP entry's sizes disagree");
        if (x.size > limits.maxEntrySize) return bad(error, "a ZIP entry is too large");
        if (x.method == 8 && limits.maxRatio && x.size > limits.ratioFloor && x.size / limits.maxRatio > x.compressedSize)
            return bad(error, "a ZIP entry is compressed beyond the ratio allowed");
        total += x.size;
        if (total > limits.maxTotalSize) return bad(error, "the ZIP entries are too large together");
        // the local header: same name, method and flags; sizes and CRC unless a data descriptor follows
        if (!within(x.headerOffset, kLocalSize, cdOffset) || u32(data + x.headerOffset) != kLocalSig)
            return bad(error, "a ZIP entry's local header is missing");
        const uint8_t* l = data + x.headerOffset;
        const uint16_t lflags = u16(l + 6), lmethod = u16(l + 8), lnameLen = u16(l + 26), lextraLen = u16(l + 28);
        if (!within(x.headerOffset + kLocalSize, uint64_t(lnameLen) + lextraLen, cdOffset))
            return bad(error, "a ZIP entry's local header is damaged");
        if (lnameLen != nameLen || std::memcmp(l + kLocalSize, x.name.data(), nameLen) != 0)
            return bad(error, "a ZIP entry's local header names another entry");
        if (lmethod != x.method || (lflags & (kFlagEncrypted | kFlagDescriptor | kFlagStrongEncryption)) !=
                                       (x.flags & (kFlagEncrypted | kFlagDescriptor | kFlagStrongEncryption)))
            return bad(error, "a ZIP entry's local header disagrees with the central directory");
        if (!(x.flags & kFlagDescriptor)) {
            uint64_t lsize = u32(l + 22), lcomp = u32(l + 18), unused = 0;
            const bool ws = lsize == k32, wc = lcomp == k32;
            if ((ws || wc) && !zip64Extra(l + kLocalSize + lnameLen, lextraLen, ws, wc, false, lsize, lcomp, unused))
                return bad(error, "damaged ZIP64 extra field");
            if (u32(l + 14) != x.crc || lsize != x.size || lcomp != x.compressedSize)
                return bad(error, "a ZIP entry's local header disagrees with the central directory");
        }
        x.localExtraLength = lextraLen;
        x.dataOffset = x.headerOffset + kLocalSize + lnameLen + lextraLen;
        if (!within(x.dataOffset, x.compressedSize, cdOffset)) return bad(error, "a ZIP entry's data runs past the archive");
        if (x.flags & kFlagDescriptor) {
            // the data descriptor, with or without its signature: its CRC must be the central directory's
            uint64_t d = x.dataOffset + x.compressedSize;
            if (within(d, 4, cdOffset) && u32(data + d) == kDescriptorSig) d += 4;
            if (!within(d, 4, cdOffset) || u32(data + d) != x.crc)
                return bad(error, "a ZIP entry's data descriptor disagrees with the central directory");
        }
        out.entries.push_back(std::move(x));
        at = next;
    }
    // entries must not share bytes: each one's data ends before the next local header
    std::vector<const Entry*> byOffset;
    byOffset.reserve(out.entries.size());
    for (const Entry& x : out.entries) byOffset.push_back(&x);
    std::sort(byOffset.begin(), byOffset.end(),
              [](const Entry* a, const Entry* b) { return a->headerOffset < b->headerOffset; });
    for (size_t i = 1; i < byOffset.size(); ++i)
        if (byOffset[i - 1]->dataOffset + byOffset[i - 1]->compressedSize > byOffset[i]->headerOffset)
            return bad(error, "ZIP entries overlap");
    return true;
}

bool extract(const uint8_t* data, size_t size, const Entry& e, std::string& out, std::string& error) {
    out.clear();
    if (!within(e.dataOffset, e.compressedSize, size)) return bad(error, "a ZIP entry's data runs past the archive");
    if (e.size > std::numeric_limits<size_t>::max() / 2) return bad(error, "a ZIP entry is too large");
    const uint8_t* p = data + e.dataOffset;
    if (e.method == 0) {
        out.assign(reinterpret_cast<const char*>(p), size_t(e.size));
    } else if (e.method == 8) {
        out.resize(size_t(e.size));
        z_stream zs{};
        if (inflateInit2(&zs, -15) != Z_OK) return bad(error, "inflate failed");
        uint64_t inLeft = e.compressedSize, outLeft = e.size;
        uint8_t* dst = reinterpret_cast<uint8_t*>(out.data());
        int rc = Z_OK;
        uint8_t spare = 0;
        bool spareGiven = false, over = false;
        while (rc == Z_OK) {
            if (zs.avail_in == 0 && inLeft) {
                zs.next_in = const_cast<Bytef*>(p);
                zs.avail_in = uInt(std::min<uint64_t>(inLeft, uint64_t(1) << 30));
                p += zs.avail_in;
                inLeft -= zs.avail_in;
            }
            if (zs.avail_out == 0) {
                if (outLeft) {
                    zs.next_out = dst;
                    zs.avail_out = uInt(std::min<uint64_t>(outLeft, uint64_t(1) << 30));
                    dst += zs.avail_out;
                    outLeft -= zs.avail_out;
                } else if (!spareGiven) {
                    // all the bytes declared are out: the stream must end without another one
                    zs.next_out = &spare;
                    zs.avail_out = 1;
                    spareGiven = true;
                } else {
                    over = true;
                    break;
                }
            }
            const uInt inBefore = zs.avail_in, outBefore = zs.avail_out;
            rc = inflate(&zs, Z_NO_FLUSH);
            if (rc == Z_BUF_ERROR) {
                if (zs.avail_in == inBefore && zs.avail_out == outBefore && !inLeft) break;  // data cut short
                rc = Z_OK;
            }
        }
        const bool ended = rc == Z_STREAM_END;
        const uint64_t produced = zs.total_out;
        inflateEnd(&zs);
        if (!ended || over || produced != e.size) {
            out.clear();
            return bad(error, over || ended ? "a ZIP entry inflates to another size than declared"
                                            : "a ZIP entry's data is damaged");
        }
    } else {
        return bad(error, "a ZIP entry uses a compression method not supported");
    }
    if (crcOf(reinterpret_cast<const uint8_t*>(out.data()), out.size()) != e.crc) {
        out.clear();
        return bad(error, "a ZIP entry's CRC-32 does not match its data");
    }
    return true;
}

// ---- writing ----------------------------------------------------------------------------------------------

namespace {

void put16(std::string& s, uint16_t v) {
    s += char(v & 0xff);
    s += char(v >> 8);
}
void put32(std::string& s, uint32_t v) {
    put16(s, uint16_t(v & 0xffff));
    put16(s, uint16_t(v >> 16));
}
uint16_t nameFlags(std::string_view n) {
    for (const char ch : n)
        if (static_cast<unsigned char>(ch) >= 0x80) return kFlagUtf8;
    return 0;
}

}  // namespace

void Writer::put(std::string_view name, uint16_t method, uint32_t crc, uint64_t compressedSize, uint64_t size,
                 const uint8_t* stored, size_t storedSize, uint16_t time, uint16_t date) {
    if (compressedSize >= k32 || size >= k32 || out_.size() >= k32 || name.size() > k16 || written_.size() >= k16) {
        overflow_ = true;
        return;
    }
    written_.push_back({std::string(name), method, time, date, crc, compressedSize, size, out_.size()});
    put32(out_, kLocalSig);
    put16(out_, 20);
    put16(out_, nameFlags(name));
    put16(out_, method);
    put16(out_, time);
    put16(out_, date);
    put32(out_, crc);
    put32(out_, uint32_t(compressedSize));
    put32(out_, uint32_t(size));
    put16(out_, uint16_t(name.size()));
    put16(out_, 0);
    out_.append(name);
    out_.append(reinterpret_cast<const char*>(stored), storedSize);
}

void Writer::add(std::string_view name, const uint8_t* p, size_t n, bool compress) {
    const uint32_t crc = crcOf(p, n);
    if (compress && n) {
        std::string c;
        z_stream zs{};
        if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
            const uint8_t* in = p;
            size_t inLeft = n;
            uint8_t buf[1 << 15];
            int rc = Z_OK;
            while (rc != Z_STREAM_END) {
                if (zs.avail_in == 0 && inLeft) {
                    zs.next_in = const_cast<Bytef*>(in);
                    zs.avail_in = uInt(std::min<size_t>(inLeft, size_t(1) << 30));
                    in += zs.avail_in;
                    inLeft -= zs.avail_in;
                }
                zs.next_out = buf;
                zs.avail_out = sizeof buf;
                rc = deflate(&zs, inLeft || zs.avail_in ? Z_NO_FLUSH : Z_FINISH);
                if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) break;
                c.append(reinterpret_cast<const char*>(buf), sizeof buf - zs.avail_out);
            }
            deflateEnd(&zs);
            if (rc == Z_STREAM_END && c.size() < n) {
                put(name, 8, crc, c.size(), n, reinterpret_cast<const uint8_t*>(c.data()), c.size(), time_, date_);
                return;
            }
        }
    }
    put(name, 0, crc, n, n, p, n, time_, date_);
}

bool Writer::copy(const uint8_t* data, size_t size, const Entry& e) {
    if (!data || !within(e.dataOffset, e.compressedSize, size)) return false;
    put(e.name, e.method, e.crc, e.compressedSize, e.size, data + e.dataOffset, size_t(e.compressedSize), e.dosTime,
        e.dosDate);
    return true;
}

std::string Writer::finish() {
    const uint64_t cdOffset = out_.size();
    for (const Written& w : written_) {
        put32(out_, kCentralSig);
        put16(out_, 20);
        put16(out_, 20);
        put16(out_, nameFlags(w.name));
        put16(out_, w.method);
        put16(out_, w.time);
        put16(out_, w.date);
        put32(out_, w.crc);
        put32(out_, uint32_t(w.compressedSize));
        put32(out_, uint32_t(w.size));
        put16(out_, uint16_t(w.name.size()));
        put16(out_, 0);  // extra
        put16(out_, 0);  // comment
        put16(out_, 0);  // disk
        put16(out_, 0);  // internal attributes
        put32(out_, 0);  // external attributes
        put32(out_, uint32_t(w.offset));
        out_.append(w.name);
    }
    const uint64_t cdSize = out_.size() - cdOffset;
    if (overflow_ || cdOffset >= k32 || cdSize >= k32 || out_.size() >= k32) {
        out_.clear();
        written_.clear();
        return {};
    }
    put32(out_, kEndSig);
    put16(out_, 0);
    put16(out_, 0);
    put16(out_, uint16_t(written_.size()));
    put16(out_, uint16_t(written_.size()));
    put32(out_, uint32_t(cdSize));
    put32(out_, uint32_t(cdOffset));
    put16(out_, 0);
    written_.clear();
    return std::move(out_);
}

}  // namespace leyenda::zip
