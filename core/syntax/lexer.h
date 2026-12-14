// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Lexical layer: character classes, numbers, string decoding and the object parser.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "syntax/object.h"

namespace lamina {

namespace detail {
// 0 regular, 1 whitespace, 2 delimiter (ISO 32000-2 7.2.3).
constexpr uint8_t classOf(unsigned c) {
    switch (c) {
        case 0: case 9: case 10: case 12: case 13: case 32: return 1;
        case '(': case ')': case '<': case '>': case '[': case ']': case '{': case '}': case '/': case '%': return 2;
        default: return 0;
    }
}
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

}  // namespace lamina
