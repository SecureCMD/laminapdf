// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Rounding to whole numbers and counting bits without leaving the loop: baseline x86-64 has no instruction for either,
// and std::floor, std::ceil and std::popcount are then calls to a library. Same results, for any build.
#pragma once
#include <bit>
#include <climits>
#include <cmath>
#include <cstdint>

namespace leyenda {

#if (defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)) && !defined(__SSE4_1__)
#define LEYENDA_WHOLE_BY_INT 1
#else
#define LEYENDA_WHOLE_BY_INT 0
#endif

// int(std::floor(v)) and int(std::ceil(v)), for a v whose result fits an int.
inline int floorInt(float v) {
#if LEYENDA_WHOLE_BY_INT
    const int i = int(v);
    return i - int(float(i) > v);
#else
    return int(std::floor(v));
#endif
}
inline int ceilInt(float v) {
#if LEYENDA_WHOLE_BY_INT
    const int i = int(v);
    return i + int(float(i) < v);
#else
    return int(std::ceil(v));
#endif
}

// The same for any v: past an int's range its nearest end, and INT_MAX for NaN.
inline int floorIntSat(double v) {
    if (v > -2147483648.0 && v < 2147483647.0) {
#if LEYENDA_WHOLE_BY_INT
        const int i = int(v);
        return i - int(double(i) > v);
#else
        return int(std::floor(v));
#endif
    }
    return v < 0 ? INT_MIN : INT_MAX;
}
inline int ceilIntSat(double v) {
    if (v > -2147483648.0 && v < 2147483647.0) {
#if LEYENDA_WHOLE_BY_INT
        const int i = int(v);
        return i + int(double(i) < v);
#else
        return int(std::ceil(v));
#endif
    }
    return v < 0 ? INT_MIN : INT_MAX;
}

// std::popcount(v).
inline int bitsSet(uint64_t v) {
#if LEYENDA_WHOLE_BY_INT && !defined(__POPCNT__)
    v -= (v >> 1) & 0x5555555555555555ull;
    v = (v & 0x3333333333333333ull) + ((v >> 2) & 0x3333333333333333ull);
    v = (v + (v >> 4)) & 0x0f0f0f0f0f0f0f0full;
    return int((v * 0x0101010101010101ull) >> 56);
#else
    return std::popcount(v);
#endif
}

}  // namespace leyenda
