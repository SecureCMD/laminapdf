// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/der.h"

#include <algorithm>
#include <cstdio>

namespace leyenda::der {
namespace {

constexpr int kMaxDepth = 64;

bool readAt(const uint8_t* p, const uint8_t* e, Tlv& t, bool strict, int depth) {
    if (depth > kMaxDepth || p >= e || e - p < 2) return false;
    t.start = p;
    const uint8_t id = *p++;
    if ((id & 0x1f) == 0x1f) {  // high tag number, base 128
        uint32_t n = 0;
        int k = 0;
        while (true) {
            if (p >= e || k == 4) return false;
            const uint8_t b = *p++;
            if (k == 0 && b == 0x80 && strict) return false;  // not the shortest form
            n = n << 7 | (b & 0x7f);
            ++k;
            if (!(b & 0x80)) break;
        }
        if (strict && n < 31) return false;
        if (n > 0xffffff) return false;
        // numbers under 31 written in the long form are the same tags as in the short form
        t.tag = n < 31 ? uint32_t(id & 0xe0) | n : uint32_t(id & 0xe0) << 24 | n;
    } else {
        t.tag = id;
    }
    if (p >= e) return false;
    const uint8_t l = *p++;
    t.indefinite = false;
    if (l == 0x80) {  // indefinite: constructed contents up to an end-of-contents marker
        if (strict || !(id & 0x20)) return false;
        t.v = p;
        t.indefinite = true;
        while (true) {
            if (e - p < 2) return false;
            if (p[0] == 0 && p[1] == 0) {
                t.ve = p;
                t.next = p + 2;
                return true;
            }
            Tlv c;
            if (!readAt(p, e, c, strict, depth + 1)) return false;
            p = c.next;
        }
    }
    size_t len = l;
    if (l & 0x80) {
        const int n = l & 0x7f;
        if (n == 0 || n > 4 || e - p < n) return false;
        if (strict && *p == 0) return false;
        len = 0;
        for (int i = 0; i < n; ++i) len = (len << 8) | *p++;
        if (strict && len < 0x80) return false;
    }
    if (size_t(e - p) < len) return false;
    t.v = p;
    t.ve = p + len;
    t.next = t.ve;
    return true;
}

void appendUtf8(std::string& s, uint32_t c) {
    if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) c = 0xfffd;
    if (c < 0x80) {
        s += char(c);
    } else if (c < 0x800) {
        s += char(0xc0 | c >> 6);
        s += char(0x80 | (c & 0x3f));
    } else if (c < 0x10000) {
        s += char(0xe0 | c >> 12);
        s += char(0x80 | ((c >> 6) & 0x3f));
        s += char(0x80 | (c & 0x3f));
    } else {
        s += char(0xf0 | c >> 18);
        s += char(0x80 | ((c >> 12) & 0x3f));
        s += char(0x80 | ((c >> 6) & 0x3f));
        s += char(0x80 | (c & 0x3f));
    }
}

int digits(const uint8_t* p, int n) {
    int v = 0;
    for (int i = 0; i < n; ++i) {
        if (p[i] < '0' || p[i] > '9') return -1;
        v = v * 10 + (p[i] - '0');
    }
    return v;
}

void canonicalInto(const Tlv& t, Bytes& out, int depth);

}  // namespace

bool read(const uint8_t* p, const uint8_t* e, Tlv& out, bool strict) { return readAt(p, e, out, strict, 0); }
bool read(std::string_view s, Tlv& out, bool strict) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    return readAt(p, p + s.size(), out, strict, 0);
}
bool read(const Bytes& b, Tlv& out, bool strict) { return readAt(b.data(), b.data() + b.size(), out, strict, 0); }

Children::Children(const Tlv& parent, bool strict) : p_(parent.v), e_(parent.ve), strict_(strict) {
    if (!parent.constructed()) {
        ok_ = false;
        p_ = e_;
    }
}

bool Children::next(Tlv& out) {
    if (!ok_ || p_ >= e_) return false;
    if (!readAt(p_, e_, out, strict_, 1)) {
        ok_ = false;
        p_ = e_;
        return false;
    }
    p_ = out.next;
    return true;
}

std::vector<Tlv> children(const Tlv& parent, bool strict) {
    std::vector<Tlv> out;
    Children c(parent, strict);
    Tlv t;
    while (out.size() < 65536 && c.next(t)) out.push_back(t);
    return out;
}

bool toBool(const Tlv& t, bool& out) {
    if (t.tag != kBoolean || t.size() != 1) return false;
    out = *t.v != 0;
    return true;
}

bool toIntBytes(const Tlv& t, std::string_view& out) {
    if ((t.tag != kInteger && t.tag != kEnumerated) || t.size() == 0) return false;
    out = t.contents();
    return true;
}

bool toInt(const Tlv& t, int64_t& out) {
    std::string_view b;
    if (!toIntBytes(t, b)) return false;
    size_t i = 0;
    // sign-extension bytes beyond eight are allowed when redundant
    while (b.size() - i > 8 && (uint8_t(b[i]) == 0 || uint8_t(b[i]) == 0xff) &&
           (uint8_t(b[i + 1]) & 0x80) == (uint8_t(b[i]) & 0x80))
        ++i;
    if (b.size() - i > 8) return false;
    uint64_t v = (uint8_t(b[i]) & 0x80) ? ~uint64_t(0) : 0;
    for (; i < b.size(); ++i) v = v << 8 | uint8_t(b[i]);
    out = int64_t(v);
    return true;
}

bool toOid(const Tlv& t, std::string& dotted) {
    if (t.tag != kOid || t.size() == 0 || t.size() > 128) return false;
    dotted.clear();
    uint64_t v = 0;
    bool first = true;
    for (const uint8_t* p = t.v; p < t.ve; ++p) {
        if (v == 0 && *p == 0x80) return false;  // not the shortest form
        if (v >> 57) return false;
        v = v << 7 | (*p & 0x7f);
        if (*p & 0x80) {
            if (p + 1 == t.ve) return false;
            continue;
        }
        if (first) {
            const uint64_t a = v < 40 ? 0 : v < 80 ? 1 : 2;
            dotted = std::to_string(a) + "." + std::to_string(v - 40 * a);
            first = false;
        } else {
            dotted += "." + std::to_string(v);
        }
        v = 0;
    }
    return true;
}

bool toBits(const Tlv& t, std::string_view& bytes, int& unused) {
    if (t.tag != kBitString || t.size() == 0 || *t.v > 7 || (t.size() == 1 && *t.v != 0)) return false;
    unused = *t.v;
    bytes = std::string_view(reinterpret_cast<const char*>(t.v + 1), t.size() - 1);
    return true;
}

bool toOctets(const Tlv& t, std::string_view& out) {
    if (t.tag != kOctetString) return false;
    out = t.contents();
    return true;
}

bool toText(const Tlv& t, std::string& out) {
    out.clear();
    switch (t.tag) {
        case kUtf8String:
        case kPrintableString:
        case kIa5String:
        case kVisibleString:
            out.assign(reinterpret_cast<const char*>(t.v), t.size());
            return true;
        case kT61String:
            for (const uint8_t* p = t.v; p < t.ve; ++p) appendUtf8(out, *p);
            return true;
        case kBmpString:
            if (t.size() % 2) return false;
            for (const uint8_t* p = t.v; p < t.ve; p += 2) {
                uint32_t c = uint32_t(p[0]) << 8 | p[1];
                if (c >= 0xd800 && c < 0xdc00 && p + 3 < t.ve) {
                    const uint32_t lo = uint32_t(p[2]) << 8 | p[3];
                    if (lo >= 0xdc00 && lo < 0xe000) {
                        c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                        p += 2;
                    }
                }
                appendUtf8(out, c);
            }
            return true;
        case kUniversalString:
            if (t.size() % 4) return false;
            for (const uint8_t* p = t.v; p < t.ve; p += 4)
                appendUtf8(out, uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]);
            return true;
        default: return false;
    }
}

int64_t secondsFromCivil(int y, int m, int d, int hh, int mm, int ss) {
    // days from 1970-01-01 (H. Hinnant's algorithm)
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + hh * 3600 + mm * 60 + ss;
}

void civilFromSeconds(int64_t t, int& year, int& month, int& day, int& hour, int& minute, int& second) {
    int64_t days = t / 86400, rem = t % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    hour = int(rem / 3600);
    minute = int(rem / 60 % 60);
    second = int(rem % 60);
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    day = int(doy - (153 * mp + 2) / 5 + 1);
    month = int(mp < 10 ? mp + 3 : mp - 9);
    year = int(yoe + era * 400 + (month <= 2));
}

bool toTime(const Tlv& t, int64_t& out) {
    const uint8_t* p = t.v;
    const uint8_t* e = t.ve;
    int year;
    if (t.tag == kUtcTime) {
        if (e - p < 10) return false;
        const int yy = digits(p, 2);
        if (yy < 0) return false;
        year = yy < 50 ? 2000 + yy : 1900 + yy;
        p += 2;
    } else if (t.tag == kGeneralizedTime) {
        if (e - p < 10) return false;
        year = digits(p, 4);
        if (year < 0) return false;
        p += 4;
    } else {
        return false;
    }
    if (e - p < 6) return false;
    const int mo = digits(p, 2), d = digits(p + 2, 2), h = digits(p + 4, 2);
    p += 6;
    int mi = 0, s = 0;
    if (e - p >= 2 && p[0] >= '0' && p[0] <= '9') {
        mi = digits(p, 2);
        p += 2;
        if (e - p >= 2 && p[0] >= '0' && p[0] <= '9') {
            s = digits(p, 2);
            p += 2;
        }
    }
    if (p < e && (*p == '.' || *p == ',')) {  // fraction of a second: dropped
        ++p;
        while (p < e && *p >= '0' && *p <= '9') ++p;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60) return false;
    int64_t v = secondsFromCivil(year, mo, d, h, mi, s);
    if (p < e && *p == 'Z') {
        ++p;
    } else if (p < e && (*p == '+' || *p == '-')) {
        if (e - p < 5) return false;
        const int oh = digits(p + 1, 2), om = digits(p + 3, 2);
        if (oh < 0 || om < 0 || oh > 23 || om > 59) return false;
        const int64_t off = oh * 3600 + om * 60;
        v += *p == '+' ? -off : off;
        p += 5;
    }  // no zone: local time, taken as UTC
    if (p != e) return false;
    out = v;
    return true;
}

Bytes oidContents(std::string_view dotted) {
    std::vector<uint64_t> arcs;
    uint64_t v = 0;
    bool any = false;
    for (size_t i = 0; i <= dotted.size(); ++i) {
        if (i == dotted.size() || dotted[i] == '.') {
            if (!any) return {};
            arcs.push_back(v);
            v = 0;
            any = false;
        } else if (dotted[i] >= '0' && dotted[i] <= '9') {
            if (v > (~uint64_t(0) >> 8)) return {};
            v = v * 10 + uint64_t(dotted[i] - '0');
            any = true;
        } else {
            return {};
        }
    }
    if (arcs.size() < 2 || arcs[0] > 2 || (arcs[0] < 2 && arcs[1] >= 40)) return {};
    Bytes out;
    auto put = [&](uint64_t a) {
        uint8_t tmp[10];
        int n = 0;
        do {
            tmp[n++] = uint8_t(a & 0x7f);
            a >>= 7;
        } while (a);
        while (n > 1) out.push_back(uint8_t(tmp[--n] | 0x80));
        out.push_back(tmp[0]);
    };
    put(arcs[0] * 40 + arcs[1]);
    for (size_t i = 2; i < arcs.size(); ++i) put(arcs[i]);
    return out;
}

namespace {

void putLength(Bytes& out, size_t n) {
    if (n < 0x80) {
        out.push_back(uint8_t(n));
        return;
    }
    uint8_t tmp[8];
    int k = 0;
    while (n) {
        tmp[k++] = uint8_t(n);
        n >>= 8;
    }
    out.push_back(uint8_t(0x80 | k));
    while (k) out.push_back(tmp[--k]);
}

void putTag(Bytes& out, uint32_t t) {
    if (t <= 0xff) {
        out.push_back(uint8_t(t));
        return;
    }
    out.push_back(uint8_t((t >> 24) | 0x1f));
    const uint32_t n = t & 0xffffff;
    uint8_t tmp[4];
    int k = 0;
    uint32_t v = n;
    do {
        tmp[k++] = uint8_t(v & 0x7f);
        v >>= 7;
    } while (v);
    while (k > 1) out.push_back(uint8_t(tmp[--k] | 0x80));
    out.push_back(tmp[0]);
}

void canonicalInto(const Tlv& t, Bytes& out, int depth) {
    if (!t.constructed() || depth > kMaxDepth) {
        putTag(out, t.tag);
        putLength(out, t.size());
        out.insert(out.end(), t.v, t.ve);
        return;
    }
    Bytes inner;
    Children c(t);
    Tlv k;
    while (c.next(k)) canonicalInto(k, inner, depth + 1);
    putTag(out, t.tag);
    putLength(out, inner.size());
    out.insert(out.end(), inner.begin(), inner.end());
}

}  // namespace

Bytes canonical(const Tlv& t) {
    Bytes out;
    canonicalInto(t, out, 0);
    return out;
}

// ---- writer -------------------------------------------------------------------------------------------

void Writer::tag(uint32_t t) { putTag(out_, t); }
void Writer::length(size_t n) { putLength(out_, n); }

size_t Writer::begin(uint32_t t) {
    tag(t);
    return out_.size();
}

void Writer::end(size_t mark) {
    Bytes len;
    putLength(len, out_.size() - mark);
    out_.insert(out_.begin() + std::ptrdiff_t(mark), len.begin(), len.end());
}

void Writer::endSetOf(size_t mark) {
    std::vector<Bytes> items;
    const uint8_t* p = out_.data() + mark;
    const uint8_t* e = out_.data() + out_.size();
    while (p < e) {
        Tlv t;
        if (!read(p, e, t)) break;
        items.emplace_back(t.start, t.next);
        p = t.next;
    }
    // by their encodings as octet strings, a shorter one first when it is a prefix
    std::sort(items.begin(), items.end(), [](const Bytes& a, const Bytes& b) {
        const size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; ++i)
            if (a[i] != b[i]) return a[i] < b[i];
        return a.size() < b.size();
    });
    out_.resize(mark);
    for (const Bytes& b : items) out_.insert(out_.end(), b.begin(), b.end());
    end(mark);
}

void Writer::boolean(bool v) {
    tag(kBoolean);
    length(1);
    out_.push_back(v ? 0xff : 0);
}

void Writer::integer(int64_t v) {
    uint8_t tmp[8];
    for (int i = 0; i < 8; ++i) tmp[i] = uint8_t(uint64_t(v) >> (56 - 8 * i));
    int s = 0;
    while (s < 7 && ((tmp[s] == 0 && !(tmp[s + 1] & 0x80)) || (tmp[s] == 0xff && (tmp[s + 1] & 0x80)))) ++s;
    tag(kInteger);
    length(size_t(8 - s));
    out_.insert(out_.end(), tmp + s, tmp + 8);
}

void Writer::integerUnsigned(const uint8_t* p, size_t n) {
    while (n > 1 && *p == 0) {
        ++p;
        --n;
    }
    const bool pad = n == 0 || (*p & 0x80);
    tag(kInteger);
    length(n + (pad ? 1 : 0));
    if (pad) out_.push_back(0);
    out_.insert(out_.end(), p, p + n);
}

void Writer::oid(std::string_view dotted) {
    const Bytes c = oidContents(dotted);
    tag(kOid);
    length(c.size());
    out_.insert(out_.end(), c.begin(), c.end());
}

void Writer::null() {
    tag(kNull);
    length(0);
}

void Writer::octets(const uint8_t* p, size_t n, uint32_t t) {
    tag(t);
    length(n);
    out_.insert(out_.end(), p, p + n);
}

void Writer::bits(const uint8_t* p, size_t n, int unused) {
    tag(kBitString);
    length(n + 1);
    out_.push_back(uint8_t(n ? unused : 0));
    out_.insert(out_.end(), p, p + n);
}

namespace {
std::string timeDigits(int64_t t, bool fourDigitYear) {
    int y, mo, d, h, mi, s;
    civilFromSeconds(t, y, mo, d, h, mi, s);
    char buf[24];
    std::snprintf(buf, sizeof buf, fourDigitYear ? "%04d%02d%02d%02d%02d%02dZ" : "%02d%02d%02d%02d%02d%02dZ",
                  fourDigitYear ? y : y % 100, mo, d, h, mi, s);
    return buf;
}
}  // namespace

void Writer::utcTime(int64_t t) { octets(timeDigits(t, false), kUtcTime); }
void Writer::generalizedTime(int64_t t) { octets(timeDigits(t, true), kGeneralizedTime); }

void Writer::time(int64_t t) {
    int y, mo, d, h, mi, s;
    civilFromSeconds(t, y, mo, d, h, mi, s);
    if (y >= 1950 && y <= 2049) utcTime(t);
    else generalizedTime(t);
}

}  // namespace leyenda::der
