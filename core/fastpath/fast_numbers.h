// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path for the numbers of page contents (kFastNumbers): the ordinary ones are read and checked in one pass.
#pragma once
#include <cstdint>

#include "syntax/lexer.h"

namespace leyenda::fastpath {

// The value of an ordinary number at p: a minus sign or none, up to 15 digits with one point or none, ended by a
// character that ends a token. It is parseNumber's value, in one pass, and p moves past it; false, with p where it
// was, for anything else (parseNumber then decides).
inline bool plainNumber(const uint8_t*& p, const uint8_t* end, double& v) {
    static constexpr double kPow10[16] = {1e0, 1e1, 1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                          1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    if (end - p < 20) return false;
    const uint8_t* q = p;
    const bool neg = *q == '-';
    q += neg;
    const uint8_t* const first = q;
    int64_t m = 0;
    unsigned d;
    while ((d = unsigned(*q - '0')) < 10 && q - first < 16) m = m * 10 + int64_t(d), ++q;
    long digits = q - first;
    if (*q == '.') {
        const uint8_t* const point = ++q;
        while ((d = unsigned(*q - '0')) < 10 && q - first < 17) m = m * 10 + int64_t(d), ++q;
        const long frac = q - point;
        digits += frac;
        if (digits < 1 || digits > 15 || *q == '.' || isRegular(*q)) return false;
        const double u = double(m) / kPow10[frac];
        v = neg ? -u : u;
    } else {
        if (digits < 1 || digits > 15 || isRegular(*q)) return false;
        v = double(neg ? -m : m);
    }
    p = q;
    return true;
}

}  // namespace leyenda::fastpath
