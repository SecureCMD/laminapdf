// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "font/subset.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

namespace leyenda::ttf {
namespace {

constexpr size_t kMaxFont = size_t(64) << 20;

uint16_t u16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
int16_t s16(const uint8_t* p) { return int16_t(u16(p)); }
uint32_t u32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

void put16(std::string& s, uint16_t v) { s += char(v >> 8), s += char(v & 0xff); }
void put32(std::string& s, uint32_t v) { put16(s, uint16_t(v >> 16)), put16(s, uint16_t(v & 0xffff)); }

struct Table {
    uint32_t at = 0, len = 0;
};

// The table directory; false when it is not a TrueType font or a table lies outside the file.
bool tables(const uint8_t* p, size_t n, std::map<std::string, Table>& out) {
    if (n < 12 || n > kMaxFont) return false;
    const uint32_t tag = u32(p);
    if (tag != 0x00010000 && tag != 0x74727565) return false;  // version 1.0 or 'true'
    const uint16_t count = u16(p + 4);
    if (12 + size_t(count) * 16 > n) return false;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* e = p + 12 + size_t(i) * 16;
        Table t{u32(e + 8), u32(e + 12)};
        if (uint64_t(t.at) + t.len > n) return false;
        out[std::string(reinterpret_cast<const char*>(e), 4)] = t;
    }
    return true;
}

uint32_t checksum(const std::string& s, size_t at, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; i += 4) {
        uint32_t v = 0;
        for (size_t k = 0; k < 4; ++k) v = v << 8 | (i + k < len ? uint8_t(s[at + i + k]) : 0);
        sum += v;
    }
    return sum;
}

}  // namespace

bool parse(const uint8_t* p, size_t n, Face& f) {
    std::map<std::string, Table> t;
    if (!p || !tables(p, n, t)) return false;
    for (const char* need : {"head", "hhea", "maxp", "hmtx", "loca", "glyf", "cmap"})
        if (!t.count(need)) return false;
    const Table head = t["head"], hhea = t["hhea"], maxp = t["maxp"];
    if (head.len < 54 || hhea.len < 36 || maxp.len < 6) return false;
    f.data = p, f.size = n;
    f.unitsPerEm = u16(p + head.at + 18);
    if (f.unitsPerEm < 16 || f.unitsPerEm > 16384) return false;
    f.xMin = s16(p + head.at + 36), f.yMin = s16(p + head.at + 38);
    f.xMax = s16(p + head.at + 40), f.yMax = s16(p + head.at + 42);
    f.ascent = s16(p + hhea.at + 4), f.descent = s16(p + hhea.at + 6);
    f.numHMetrics = u16(p + hhea.at + 34);
    f.numGlyphs = u16(p + maxp.at + 4);
    f.hmtxAt = t["hmtx"].at, f.hmtxLen = t["hmtx"].len;
    f.cmapAt = t["cmap"].at, f.cmapLen = t["cmap"].len;
    if (!f.numGlyphs || !f.numHMetrics || f.numHMetrics > f.numGlyphs || size_t(f.numHMetrics) * 4 > f.hmtxLen)
        return false;
    f.capHeight = f.ascent;
    if (auto os2 = t.find("OS/2"); os2 != t.end() && os2->second.len >= 90 && u16(p + os2->second.at) >= 2)
        f.capHeight = s16(p + os2->second.at + 88);
    if (auto post = t.find("post"); post != t.end() && post->second.len >= 8)
        f.italicAngle = float(int32_t(u32(p + post->second.at + 4))) / 65536.f;
    if (auto name = t.find("name"); name != t.end() && name->second.len >= 6) {
        const uint8_t* nt = p + name->second.at;
        const uint16_t count = u16(nt + 2), strings = u16(nt + 4);
        for (uint16_t i = 0; i < count && 6 + size_t(i + 1) * 12 <= name->second.len; ++i) {
            const uint8_t* r = nt + 6 + size_t(i) * 12;
            if (u16(r + 6) != 6) continue;  // PostScript name
            const uint16_t platform = u16(r), len = u16(r + 8), off = u16(r + 10);
            if (size_t(strings) + off + len > name->second.len) continue;
            const uint8_t* sp = nt + strings + off;
            std::string ps;
            for (uint16_t k = platform == 3 ? 1 : 0; k < len; k += platform == 3 ? 2 : 1) {
                const char c = char(sp[k]);
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') ps += c;
            }
            if (!ps.empty()) {
                f.postScriptName = ps.substr(0, 63);
                break;
            }
        }
    }
    return f.glyph(U'A') || f.glyph(U'0') || f.glyph(U' ');
}

uint16_t Face::glyph(char32_t c) const {
    if (!data || cmapLen < 4) return 0;
    const uint8_t* cm = data + cmapAt;
    const uint16_t count = u16(cm + 2);
    uint32_t f4 = 0, f12 = 0;
    for (uint16_t i = 0; i < count && 4 + size_t(i + 1) * 8 <= cmapLen; ++i) {
        const uint8_t* r = cm + 4 + size_t(i) * 8;
        const uint16_t platform = u16(r), encoding = u16(r + 2);
        const uint32_t off = u32(r + 4);
        if (off + 8 > cmapLen) continue;
        const uint16_t format = u16(cm + off);
        if (format == 12 && ((platform == 3 && encoding == 10) || platform == 0)) f12 = off;
        if (format == 4 && ((platform == 3 && (encoding == 1 || encoding == 0)) || platform == 0) && !f4) f4 = off;
    }
    if (f12) {
        const uint8_t* s = cm + f12;
        const uint32_t len = u32(s + 4), groups = f12 + 16 <= cmapLen ? u32(s + 12) : 0;
        if (len <= cmapLen - f12)
            for (uint32_t g = 0; g < groups && 16 + size_t(g + 1) * 12 <= len; ++g) {
                const uint8_t* r = s + 16 + size_t(g) * 12;
                const uint32_t start = u32(r), end = u32(r + 4);
                if (c >= start && c <= end) {
                    const uint32_t gid = u32(r + 8) + (c - start);
                    return gid < numGlyphs ? uint16_t(gid) : 0;
                }
            }
    }
    if (f4 && c <= 0xffff) {
        const uint8_t* s = cm + f4;
        const uint16_t len = u16(s + 2);
        if (len > cmapLen - f4 || len < 14) return 0;
        const uint16_t segs = u16(s + 6) / 2;
        if (16 + size_t(segs) * 8 > len) return 0;
        const uint8_t* ends = s + 14;
        const uint8_t* starts = ends + size_t(segs) * 2 + 2;
        const uint8_t* deltas = starts + size_t(segs) * 2;
        const uint8_t* ranges = deltas + size_t(segs) * 2;
        for (uint16_t i = 0; i < segs; ++i) {
            if (c > u16(ends + i * 2)) continue;
            const uint16_t start = u16(starts + i * 2);
            if (c < start) return 0;
            const uint16_t ro = u16(ranges + i * 2);
            uint32_t gid;
            if (!ro) {
                gid = uint16_t(c + u16(deltas + i * 2));
            } else {
                const size_t at = size_t(ranges + i * 2 - s) + ro + (c - start) * 2;
                if (at + 2 > len) return 0;
                gid = u16(s + at);
                if (gid) gid = uint16_t(gid + u16(deltas + i * 2));
            }
            return gid < numGlyphs ? uint16_t(gid) : 0;
        }
    }
    return 0;
}

uint16_t Face::advance(uint16_t gid) const {
    if (!data || !numHMetrics) return 0;
    const uint16_t i = std::min<uint16_t>(gid, uint16_t(numHMetrics - 1));
    return u16(data + hmtxAt + size_t(i) * 4);
}

std::string subset(const Face& f, const std::set<uint16_t>& want) {
    std::map<std::string, Table> t;
    if (!f.data || !tables(f.data, f.size, t)) return {};
    const uint8_t* p = f.data;
    const Table head = t["head"], loca = t["loca"], glyf = t["glyf"];
    const bool longLoca = s16(p + head.at + 50) == 1;
    const size_t n = f.numGlyphs;
    if (loca.len < (n + 1) * (longLoca ? 4 : 2)) return {};
    auto offset = [&](size_t g) -> uint32_t {
        return longLoca ? u32(p + loca.at + g * 4) : uint32_t(u16(p + loca.at + g * 2)) * 2;
    };
    auto span = [&](size_t g, uint32_t& a, uint32_t& b) {
        a = offset(g), b = offset(g + 1);
        return a <= b && b <= glyf.len;
    };
    // the glyphs kept: those asked for, .notdef, and the components of composite glyphs
    std::vector<uint8_t> keep(n, 0);
    std::vector<uint16_t> todo(want.begin(), want.end());
    todo.push_back(0);
    while (!todo.empty()) {
        const uint16_t g = todo.back();
        todo.pop_back();
        if (g >= n || keep[g]) continue;
        keep[g] = 1;
        uint32_t a, b;
        if (!span(g, a, b) || b - a < 10 || s16(p + glyf.at + a) >= 0) continue;
        const uint8_t* q = p + glyf.at + a + 10;
        const uint8_t* e = p + glyf.at + b;
        for (int guard = 0; guard < 256 && q + 4 <= e; ++guard) {
            const uint16_t flags = u16(q), comp = u16(q + 2);
            todo.push_back(comp);
            q += 4 + ((flags & 1) ? 4 : 2) + ((flags & 8) ? 2 : (flags & 0x40) ? 4 : (flags & 0x80) ? 8 : 0);
            if (!(flags & 0x20)) break;
        }
    }
    std::string newGlyf, newLoca;
    for (size_t g = 0; g < n; ++g) {
        put32(newLoca, uint32_t(newGlyf.size()));
        uint32_t a, b;
        if (keep[g] && span(g, a, b)) {
            newGlyf.append(reinterpret_cast<const char*>(p + glyf.at + a), b - a);
            while (newGlyf.size() % 4) newGlyf += '\0';
        }
    }
    put32(newLoca, uint32_t(newGlyf.size()));
    std::string newHead(reinterpret_cast<const char*>(p + head.at), head.len);
    std::memset(newHead.data() + 8, 0, 4);  // checkSumAdjustment, set below
    newHead[50] = 0, newHead[51] = 1;      // long loca offsets

    std::map<std::string, std::string> out;
    for (const char* name : {"hhea", "maxp", "hmtx", "cvt ", "fpgm", "prep"})
        if (auto it = t.find(name); it != t.end())
            out[name] = std::string(reinterpret_cast<const char*>(p + it->second.at), it->second.len);
    out["head"] = newHead, out["loca"] = newLoca, out["glyf"] = newGlyf;

    std::string font;
    const uint16_t count = uint16_t(out.size());
    uint16_t pow = 1, log = 0;
    while (pow * 2 <= count) pow *= 2, ++log;
    put32(font, 0x00010000);
    put16(font, count);
    put16(font, uint16_t(pow * 16));
    put16(font, log);
    put16(font, uint16_t(count * 16 - pow * 16));
    size_t at = 12 + size_t(count) * 16, headAt = 0;
    std::string body;
    for (const auto& [tag, data] : out) {
        std::string padded = data;
        while (padded.size() % 4) padded += '\0';
        font += tag;
        put32(font, checksum(data, 0, data.size()));
        put32(font, uint32_t(at + body.size()));
        put32(font, uint32_t(data.size()));
        if (tag == "head") headAt = at + body.size();
        body += padded;
    }
    font += body;
    const uint32_t adjust = 0xB1B0AFBA - checksum(font, 0, font.size());
    for (int k = 0; k < 4; ++k) font[headAt + 8 + size_t(k)] = char(adjust >> (24 - 8 * k));
    return font;
}

}  // namespace leyenda::ttf
