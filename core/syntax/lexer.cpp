// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/lexer.h"

#include <cmath>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

namespace leyenda {

namespace {
const uint8_t* scanLiteral(const uint8_t* p, const uint8_t* end) {
    // p points after '('; returns the closing ')' or end.
    int depth = 1;
    while (p < end) {
        uint8_t c = *p;
        if (c == '\\') {
            p += end - p >= 2 ? 2 : 1;
            continue;
        }
        if (c == '(') ++depth;
        else if (c == ')' && --depth == 0) return p;
        ++p;
    }
    return end;
}

// Elements of the containers being parsed, shared by every nesting level of this thread: a container is
// copied into the arena at its final size, so the arena keeps no outgrown buffers.
thread_local std::vector<Obj> tArrayItems;
thread_local std::vector<std::pair<std::string_view, Obj>> tDictItems;

// Back to empty after the outermost container; a stack grown past this many elements gives its memory back.
constexpr size_t kKeptItems = size_t(1) << 16;
template <class V>
void popItems(V& items, size_t base) {
    items.resize(base);
    if (base == 0 && items.capacity() > kKeptItems) V().swap(items);
}
}  // namespace

void Parser::skipWs() {
    while (p < end) {
        uint8_t c = *p;
        if (isWs(c)) {
            ++p;
        } else if (c == '%') {
            while (p < end && *p != '\n' && *p != '\r') ++p;
        } else {
            break;
        }
    }
}

bool Parser::keyword(std::string_view kw) {
    skipWs();
    if (size_t(end - p) < kw.size()) return false;
    if (memcmp(p, kw.data(), kw.size()) != 0) return false;
    if (p + kw.size() < end && isRegular(p[kw.size()])) return false;
    p += kw.size();
    return true;
}

bool Parser::readInt(int64_t& out) {
    skipWs();
    if (p >= end || !(unsigned(*p - '0') < 10 || *p == '-' || *p == '+')) return false;
    bool isInt;
    parseNumber(p, end, isInt, out);
    return isInt;
}

Obj Parser::parse(int depth) {
    Obj o;
    skipWs();
    if (p >= end || depth > kMaxDepth) return o;
    uint8_t c = *p;
    if (unsigned(c - '0') < 10 || c == '-' || c == '+' || c == '.') {
        bool isInt;
        int64_t iv = 0;
        double v = parseNumber(p, end, isInt, iv);
        if (isInt) {
            if (iv >= 0) {  // "num gen R"
                const uint8_t* save = p;
                Parser q{p, end, mr};
                int64_t gen;
                if (q.readInt(gen) && gen >= 0 && iv <= UINT32_MAX && gen <= UINT32_MAX) {
                    q.skipWs();
                    if (q.p < end && *q.p == 'R' && (q.p + 1 >= end || !isRegular(q.p[1]))) {
                        p = q.p + 1;
                        o.t = ObjType::Ref;
                        o.ref = {uint32_t(iv), uint32_t(gen)};
                        return o;
                    }
                }
                p = save;
            }
            o.t = ObjType::Int;
            o.i = iv;
        } else {
            o.t = ObjType::Real;
            o.r = v;
        }
        return o;
    }
    switch (c) {
        case '/': {
            const uint8_t* s = ++p;
            while (p < end && isRegular(*p)) ++p;
            const std::string_view nm = keptName(s, p, mr);
            o.t = ObjType::Name;
            o.sv = {nm.data(), uint32_t(nm.size())};
            return o;
        }
        case '(': {
            const uint8_t* s = ++p;
            const uint8_t* e = scanLiteral(p, end);
            o.t = ObjType::Str;
            o.sv = {reinterpret_cast<const char*>(s), uint32_t(e - s)};
            p = e < end ? e + 1 : end;
            return o;
        }
        case '<': {
            if (p + 1 < end && p[1] == '<') {
                p += 2;
                auto* d = new (mr->allocate(sizeof(Dict), alignof(Dict))) Dict(mr);
                const size_t base = tDictItems.size();
                for (;;) {
                    skipWs();
                    if (p >= end) break;
                    if (*p == '>') {
                        p += (p + 1 < end && p[1] == '>') ? 2 : 1;
                        break;
                    }
                    if (*p != '/') {  // malformed: skip the token
                        Obj junk = parse(depth + 1);
                        if (junk.isNull() && p < end && !isRegular(*p) && *p != '/' && *p != '>') {
                            ++p;
                        } else if (junk.isNull() && p < end && isRegular(*p)) {
                            while (p < end && isRegular(*p)) ++p;
                        }
                        continue;
                    }
                    const uint8_t* s = ++p;
                    while (p < end && isRegular(*p)) ++p;
                    const std::string_view key = keptName(s, p, mr);
                    Obj val = parse(depth + 1);
                    tDictItems.emplace_back(key, val);
                }
                d->v.assign(tDictItems.begin() + std::ptrdiff_t(base), tDictItems.end());
                popItems(tDictItems, base);
                o.t = ObjType::Dct;
                o.d = d;
                return o;
            }
            const uint8_t* s = ++p;
            while (p < end && *p != '>') ++p;
            o.t = ObjType::HexStr;
            o.sv = {reinterpret_cast<const char*>(s), uint32_t(p - s)};
            if (p < end) ++p;
            return o;
        }
        case '[': {
            ++p;
            auto* a = new (mr->allocate(sizeof(Array), alignof(Array))) Array(mr);
            const size_t base = tArrayItems.size();
            for (;;) {
                skipWs();
                if (p >= end) break;
                if (*p == ']') {
                    ++p;
                    break;
                }
                const uint8_t* before = p;
                Obj v = parse(depth + 1);
                if (p == before) {  // unparseable byte
                    ++p;
                    continue;
                }
                tArrayItems.push_back(v);
            }
            a->v.assign(tArrayItems.begin() + std::ptrdiff_t(base), tArrayItems.end());
            popItems(tArrayItems, base);
            o.t = ObjType::Arr;
            o.a = a;
            return o;
        }
        default:
            break;
    }
    // keyword
    const uint8_t* s = p;
    while (p < end && isRegular(*p)) ++p;
    std::string_view kw(reinterpret_cast<const char*>(s), size_t(p - s));
    if (kw == "true" || kw == "false") {
        o.t = ObjType::Bool;
        o.b = kw == "true";
    } else if (s == p) {
        ++p;  // stray delimiter
    }
    return o;
}

void decodeLiteral(std::string_view raw, std::string& out) {
    out.clear();
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (++i >= raw.size()) break;
        char e = raw[i];
        switch (e) {
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case '\r':
                if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
                break;
            case '\n': break;
            default:
                if (e >= '0' && e <= '7') {
                    int v = e - '0';
                    for (int k = 0; k < 2 && i + 1 < raw.size() && raw[i + 1] >= '0' && raw[i + 1] <= '7'; ++k)
                        v = v * 8 + (raw[++i] - '0');
                    out.push_back(char(v & 0xff));
                } else {
                    out.push_back(e);
                }
        }
    }
}

std::string_view keptName(const uint8_t* s, const uint8_t* e, std::pmr::memory_resource* mr) {
    // Kept in one form: a byte outside ! to ~ as #XX, whether written so or as the byte itself (7.3.5: both are
    // the same name).
    const size_t n = size_t(e - s);
    const uint8_t* h = s;
    while (h < e && *h != '#' && *h < 0x7f) ++h;
    if (h == e) return {reinterpret_cast<const char*>(s), n};
    static constexpr char kHex[] = "0123456789ABCDEF";
    size_t raw = 0;
    for (const uint8_t* q = h; q < e; ++q) raw += *q >= 0x7f;
    char* out = static_cast<char*>(mr->allocate(n + 2 * raw, 1));
    size_t k = size_t(h - s);
    std::memcpy(out, s, k);
    for (const uint8_t* q = h; q < e; ++q) {
        int hi, lo;
        if (*q >= 0x7f) {
            out[k++] = '#';
            out[k++] = kHex[*q >> 4];
            out[k++] = kHex[*q & 15];
            continue;
        }
        if (*q != '#' || e - q < 3 || (hi = hexValue(char(q[1]))) < 0 || (lo = hexValue(char(q[2]))) < 0) {
            out[k++] = char(*q);
            continue;
        }
        const auto c = uint8_t(hi << 4 | lo);
        if (c < 0x21 || c > 0x7e || c == '#' || !isRegular(c)) {
            out[k++] = '#';
            out[k++] = kHex[hi];
            out[k++] = kHex[lo];
        } else {
            out[k++] = char(c);
        }
        q += 2;
    }
    return {out, k};
}

int hexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void decodeHex(std::string_view raw, std::string& out) {
    out.clear();
    out.reserve(raw.size() / 2 + 1);
    int hi = -1;
    for (char c : raw) {
        int v = hexValue(c);
        if (v < 0) continue;
        if (hi < 0) {
            hi = v;
        } else {
            out.push_back(char(hi * 16 + v));
            hi = -1;
        }
    }
    if (hi >= 0) out.push_back(char(hi * 16));
}

}  // namespace leyenda
