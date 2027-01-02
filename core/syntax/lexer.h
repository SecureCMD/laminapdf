// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Lexical layer: character classes, numbers, string decoding and the object parser.
#pragma once
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

#include "cpu/big_stack.h"
#include "syntax/object.h"

namespace leyenda {

namespace detail {
// 0 regular, 1 whitespace, 2 delimiter (ISO 32000-2 7.2.3).
struct ClassTable {
    uint8_t v[256] = {};
    constexpr ClassTable() {
        for (unsigned c : {0u, 9u, 10u, 12u, 13u, 32u}) v[c] = 1;
        for (unsigned char c : {'(', ')', '<', '>', '[', ']', '{', '}', '/', '%'}) v[c] = 2;
    }
};
inline constexpr ClassTable kClass{};
constexpr uint8_t classOf(unsigned c) { return c < 256 ? kClass.v[c] : 0; }
}  // namespace detail

constexpr bool isWs(uint8_t c) { return detail::classOf(c) == 1; }
constexpr bool isDelim(uint8_t c) { return detail::classOf(c) == 2; }
constexpr bool isRegular(uint8_t c) { return detail::classOf(c) == 0; }

// Parses a PDF number at p (advancing it). Integers are returned in 'iv' with isInt set; reals as the
// return value. Repeated signs are tolerated.
inline double parseNumber(const uint8_t*& p, const uint8_t* end, bool& isInt, int64_t& iv) {
    static constexpr double kPow10[19] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8, 1e9,
                                          1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18};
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
        while (p < end && (*p == '.' || unsigned(*p - '0') < 10)) ++p;  // "1.2.3": one malformed number, 1.2
        double v = double(m) / kPow10[frac];
        if (dropped) v *= std::pow(10.0, dropped);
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

// A number token [at, p) as parseNumber read it is malformed: a second point, or other characters run on.
inline bool malformedNumber(const uint8_t* at, const uint8_t* p, const uint8_t* end) {
    if (p < end && isRegular(*p)) return true;
    int dots = 0;
    for (const uint8_t* q = at; q < p; ++q) dots += *q == '.';
    return dots > 1;
}

// Object parser over [p, end). Containers are allocated in 'mr'; names and strings point into the input,
// which must outlive the parsed objects.
struct Parser {
    const uint8_t* p;
    const uint8_t* end;
    std::pmr::memory_resource* mr;

    // Containers nest up to kMaxDepth levels while the thread's stack keeps kStackReserve, looked at from
    // kStackCheckDepth levels on (the parser may run below deeply nested content, on a small thread); where
    // the system does not tell how much stack is left, up to kBlindDepth levels.
    static constexpr int kStackCheckDepth = 16;
    static constexpr int kBlindDepth = 64;
    static constexpr int kMaxDepth = 256;
    static constexpr size_t kStackReserve = size_t(32) * 1024 * kFrameGrowth;
    // Whether a container may open at 'depth'.
    static bool roomAt(int depth) {
        if (depth <= kStackCheckDepth) return true;
        if (depth > kMaxDepth) return false;
        const size_t left = stackLeft();
        return left ? left >= kStackReserve : depth <= kBlindDepth;
    }

    void skipWs();
    Obj parse(int depth = 0);
    bool keyword(std::string_view kw);  // consumes the keyword if it is next
    bool readInt(int64_t& out);
};

// The name whose characters after '/' are [s, e), in the form names are kept in: as written, except that an
// escape of a character that needs none (ISO 32000-2 7.3.5) is that character, a byte past '~' written as itself
// is escaped, and the hex digits of the others are in upper case, so that /I#6d1 is /Im1, as makeName writes it. A
// name with neither '#' nor such a byte is the input itself; otherwise the result is allocated in 'mr'. A '#' not
// followed by two hex digits is kept.
std::string_view keptName(const uint8_t* s, const uint8_t* e, std::pmr::memory_resource* mr);

// Decodes the raw bytes of a literal string (without the outer parentheses) or a hex string.
void decodeLiteral(std::string_view raw, std::string& out);
void decodeHex(std::string_view raw, std::string& out);
int hexValue(char c);  // -1 if not a hex digit

}  // namespace leyenda
