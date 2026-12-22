// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Lexical layer: character classes, numbers, string decoding and the object parser.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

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
double parseNumber(const uint8_t*& p, const uint8_t* end, bool& isInt, int64_t& iv);

// Object parser over [p, end). Containers are allocated in 'mr'; names and strings point into the input,
// which must outlive the parsed objects.
struct Parser {
    const uint8_t* p;
    const uint8_t* end;
    std::pmr::memory_resource* mr;

    static constexpr int kMaxDepth = 64;

    void skipWs();
    Obj parse(int depth = 0);
    bool keyword(std::string_view kw);  // consumes the keyword if it is next
    bool readInt(int64_t& out);
};

// Decodes the raw bytes of a literal string (without the outer parentheses) or a hex string.
void decodeLiteral(std::string_view raw, std::string& out);
void decodeHex(std::string_view raw, std::string& out);
int hexValue(char c);  // -1 if not a hex digit

}  // namespace leyenda
