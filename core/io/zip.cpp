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

// Code page 437, bytes 0x80 to 0xff.
constexpr char16_t kCp437[128] = {
    0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec,
    0x00c4, 0x00c5, 0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9, 0x00ff, 0x00d6, 0x00dc, 0x00a2,
    0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba, 0x00bf, 0x2310,
    0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c,
    0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559,
    0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580, 0x03b1, 0x00df,
    0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4, 0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229,
    0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248, 0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2,
    0x25a0, 0x00a0,
};

void putUtf8(std::string& o, uint32_t c) {
    if (c < 0x80) {
        o += char(c);
    } else if (c < 0x800) {
        o += char(0xc0 | (c >> 6));
        o += char(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
        o += char(0xe0 | (c >> 12));
        o += char(0x80 | ((c >> 6) & 0x3f));
        o += char(0x80 | (c & 0x3f));
    } else {
        o += char(0xf0 | (c >> 18));
        o += char(0x80 | ((c >> 12) & 0x3f));
        o += char(0x80 | ((c >> 6) & 0x3f));
        o += char(0x80 | (c & 0x3f));
    }
}

std::string fromCp437(std::string_view s) {
    std::string o;
    o.reserve(s.size() * 2);
    for (const char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        putUtf8(o, b < 0x80 ? b : kCp437[b - 0x80]);
    }
    return o;
}

// The length of the well-formed UTF-8 sequence at s[i]; 0 when there is none.
size_t utf8Length(std::string_view s, size_t i) {
    const auto at = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned b = at(i);
    if (b < 0x80) return 1;
    size_t n;
    unsigned lo = 0x80, hi = 0xbf;  // the allowed range of the second byte
    if (b >= 0xc2 && b <= 0xdf) n = 2;
    else if (b >= 0xe0 && b <= 0xef) {
        n = 3;
        if (b == 0xe0) lo = 0xa0;
        if (b == 0xed) hi = 0x9f;
    } else if (b >= 0xf0 && b <= 0xf4) {
        n = 4;
        if (b == 0xf0) lo = 0x90;
        if (b == 0xf4) hi = 0x8f;
    } else return 0;
    if (s.size() - i < n || at(i + 1) < lo || at(i + 1) > hi) return 0;
    for (size_t k = 2; k < n; ++k)
        if (at(i + k) < 0x80 || at(i + k) > 0xbf) return 0;
    return n;
}

// Whether a ZIP record signature ("PK" and a record type) occurs in 's'.
bool holdsRecordSignature(std::string_view s) {
    for (size_t i = 0; i + 4 <= s.size(); ++i)
        if (s[i] == 'P' && s[i + 1] == 'K' && s[i + 2] >= 1 && s[i + 2] <= 8 && s[i + 3] >= 1 && s[i + 3] <= 8)
            return true;
    return false;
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

bool validUtf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const size_t n = utf8Length(s, i);
        if (!n) return false;
        i += n;
    }
    return true;
}

std::string repairUtf8(std::string_view s) {
    if (validUtf8(s)) return std::string(s);
    std::string o;
    o.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size();) {
        const size_t n = utf8Length(s, i);
        if (n) {
            o.append(s.substr(i, n));
            i += n;
        } else {
            putUtf8(o, 0xfffd);
            ++i;
        }
    }
    return o;
}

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
    if (holdsRecordSignature(out.comment)) return bad(error, "the ZIP archive comment holds a ZIP record");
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
        if (u64(r + 4) > end || rec + 12 + u64(r + 4) != end - kLocator64Size)
            return bad(error, "damaged ZIP64 end of central directory");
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
        const std::string_view rawName(reinterpret_cast<const char*>(c + kCentralSize), nameLen);
        if (x.flags & kFlagUtf8) {
            if (!validUtf8(rawName)) return bad(error, "a ZIP entry name is not valid UTF-8");
            x.name.assign(rawName);
        } else {
            // not flagged: UTF-8 when the bytes are well-formed UTF-8, else code page 437
            x.name = validUtf8(rawName) ? std::string(rawName) : fromCp437(rawName);
        }
        const bool wantSize = x.size == k32, wantCompressed = x.compressedSize == k32, wantOffset = x.headerOffset == k32;
        if ((wantSize || wantCompressed || wantOffset) &&
            !zip64Extra(c + kCentralSize + nameLen, extraLen, wantSize, wantCompressed, wantOffset, x.size,
                        x.compressedSize, x.headerOffset))
            return bad(error, "damaged ZIP64 extra field");
        if (x.flags & (kFlagEncrypted | kFlagStrongEncryption)) return bad(error, "encrypted ZIP entries are not supported");
        if (x.method != 0 && x.method != 8) return bad(error, "a ZIP entry uses a compression method not supported");
        if (!safeName(x.name)) return bad(error, "a ZIP entry name is not a safe relative path");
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
        if (lnameLen != nameLen || std::memcmp(l + kLocalSize, rawName.data(), nameLen) != 0)
            return bad(error, "a ZIP entry's local header names another entry");
        constexpr uint16_t kSame = kFlagEncrypted | kFlagDescriptor | kFlagStrongEncryption | kFlagUtf8;
        if (lmethod != x.method || (lflags & kSame) != (x.flags & kSame))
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
        x.endOffset = x.dataOffset + x.compressedSize;
        if (x.flags & kFlagDescriptor) {
            // the data descriptor, with or without its signature, with 4- or 8-byte sizes: its CRC and sizes
            // must be the central directory's
            const uint64_t d = x.endOffset;
            uint64_t found = 0;
            for (const bool sig : {true, false})
                for (const bool wide : {false, true}) {
                    const uint64_t q = d + (sig ? 4 : 0), len = wide ? 20 : 12;
                    if (found || !within(q, len, cdOffset) || (sig && u32(data + d) != kDescriptorSig)) continue;
                    const uint8_t* dd = data + q;
                    const uint64_t comp = wide ? u64(dd + 4) : u32(dd + 4), full = wide ? u64(dd + 12) : u32(dd + 8);
                    if (u32(dd) == x.crc && comp == x.compressedSize && full == x.size) found = q + len;
                }
            if (!found) return bad(error, "a ZIP entry's data descriptor disagrees with the central directory");
            x.endOffset = found;
        }
        if (!names.insert(x.name).second) return bad(error, "two ZIP entries have the same name");
        out.entries.push_back(std::move(x));
        at = next;
    }
    if (at != cdOffset + cdSize) return bad(error, "the ZIP central directory holds bytes past its entries");
    // the entries in the order of their local headers fill the archive up to the central directory: no bytes
    // before the first, between two or after the last
    std::vector<const Entry*> byOffset;
    byOffset.reserve(out.entries.size());
    for (const Entry& x : out.entries) byOffset.push_back(&x);
    std::sort(byOffset.begin(), byOffset.end(),
              [](const Entry* a, const Entry* b) { return a->headerOffset < b->headerOffset; });
    uint64_t expected = 0;
    for (const Entry* x : byOffset) {
        if (x->headerOffset < expected) return bad(error, "ZIP entries overlap");
        if (x->headerOffset > expected) return bad(error, "the ZIP archive holds bytes outside its entries");
        expected = x->endOffset;
    }
    if (expected != cdOffset) return bad(error, "the ZIP archive holds bytes outside its entries");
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
    written_.push_back(
        {std::string(name), nameFlags(name), 20, method, time, date, crc, compressedSize, size, out_.size()});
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

bool Writer::copy(const uint8_t* data, size_t size, const Entry& e, std::string_view rename) {
    if (!data || e.endOffset < e.dataOffset || e.dataOffset < e.headerOffset + kLocalSize ||
        !within(e.headerOffset, e.endOffset - e.headerOffset, size) || !within(e.dataOffset, e.compressedSize, size) ||
        u32(data + e.headerOffset) != kLocalSig)
        return false;
    const uint8_t* l = data + e.headerOffset;
    const uint16_t nameLen = u16(l + 26);
    if (kLocalSize + uint64_t(nameLen) > e.dataOffset - e.headerOffset) return false;
    const uint64_t n = e.endOffset - e.headerOffset;
    if (e.compressedSize >= k32 || e.size >= k32 || out_.size() + n + rename.size() >= k32 || written_.size() >= k16 ||
        rename.size() >= k16) {
        overflow_ = true;
        return true;
    }
    if (!rename.empty()) {
        // the same entry under another name: the header's fixed part with the new name length, then the rest
        written_.push_back({std::string(rename), uint16_t(e.flags | nameFlags(rename)), u16(l + 4), e.method,
                            e.dosTime, e.dosDate, e.crc, e.compressedSize, e.size, out_.size()});
        out_.append(reinterpret_cast<const char*>(l), 6);
        put16(out_, uint16_t(u16(l + 6) | nameFlags(rename)));
        out_.append(reinterpret_cast<const char*>(l + 8), 18);
        put16(out_, uint16_t(rename.size()));
        out_.append(reinterpret_cast<const char*>(l + 28), 2);
        out_.append(rename);
        out_.append(reinterpret_cast<const char*>(l + kLocalSize + nameLen), size_t(n - kLocalSize - nameLen));
        return true;
    }
    // the local header, data and data descriptor as they are; the central directory with the same name bytes,
    // flags and version needed
    written_.push_back({std::string(reinterpret_cast<const char*>(l + kLocalSize), nameLen), e.flags, u16(l + 4),
                        e.method, e.dosTime, e.dosDate, e.crc, e.compressedSize, e.size, out_.size()});
    out_.append(reinterpret_cast<const char*>(l), size_t(n));
    return true;
}

std::string Writer::finish() {
    const uint64_t cdOffset = out_.size();
    for (const Written& w : written_) {
        put32(out_, kCentralSig);
        put16(out_, 20);
        put16(out_, w.version);
        put16(out_, w.flags);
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
