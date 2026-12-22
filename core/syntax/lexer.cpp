// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/lexer.h"

#include <cmath>
#include <cstring>
#include <new>

namespace leyenda {

namespace {
constexpr double kPow10[19] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8, 1e9,
                               1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18};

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
}  // namespace

double parseNumber(const uint8_t*& p, const uint8_t* end, bool& isInt, int64_t& iv) {
    bool neg = false;
    if (p < end && (*p == '-' || *p == '+')) {
        neg = *p == '-';
        ++p;
        while (p < end && (*p == '-' || *p == '+')) ++p;  // tolerate "--5"
    }
    uint64_t m = 0;
    int nd = 0, dropped = 0;  // significant digits kept; integer digits beyond 18 (scale only)
    unsigned d;
    while (p < end && (d = unsigned(*p - '0')) < 10) {
        if (nd < 18) {
            m = m * 10 + d;
            ++nd;
        } else {
            ++dropped;
        }
        ++p;
    }
    if (p < end && *p == '.') {
        ++p;
        int frac = 0;
        while (p < end && (d = unsigned(*p - '0')) < 10) {
            if (nd < 18 && !dropped) {
                m = m * 10 + d;
                ++frac;
                ++nd;
            }
            ++p;
        }
        isInt = false;
        double v = double(m) / kPow10[frac] * std::pow(10.0, dropped);
        return neg ? -v : v;
    }
    if (dropped) {  // too large for an integer: keep the magnitude as a real
        isInt = false;
        double v = double(m) * std::pow(10.0, dropped);
        return neg ? -v : v;
    }
    isInt = true;
    iv = neg ? -int64_t(m) : int64_t(m);
    return double(iv);
}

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
            o.t = ObjType::Name;
            o.sv = {reinterpret_cast<const char*>(s), uint32_t(p - s)};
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
                    std::string_view key(reinterpret_cast<const char*>(s), size_t(p - s));
                    Obj val = parse(depth + 1);
                    d->v.emplace_back(key, val);
                }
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
                a->v.push_back(v);
            }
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
