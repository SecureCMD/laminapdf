// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Bidirectional text: character classes, the implicit part of the Unicode Bidirectional Algorithm (UAX #9) on a
// single line, mirrored brackets, and the compatibility forms of Hebrew and Arabic presentation forms.
//
// Implemented: bidi classes from a compact table (approximate outside the scripts that matter here), weak type
// rules W1-W7, neutral rules N1-N2, implicit levels I1-I2, trailing white space L1, reordering L2, and
// bracket mirroring for L4. Not implemented: explicit embeddings, overrides and isolates (X1-X10; their
// controls are ignored), paired-bracket resolution N0, and paragraph separators inside a line.
#pragma once
#include <cstddef>
#include <cstdint>

namespace leyenda {

enum class Bidi : uint8_t { L, R, AL, EN, ES, ET, AN, CS, NSM, BN, B, S, WS, ON };

Bidi bidiClass(char32_t c);

// A strong right-to-left character (R or AL).
inline bool rtlChar(char32_t c) {
    if (c < 0x590) return false;
    const Bidi b = bidiClass(c);
    return b == Bidi::R || b == Bidi::AL;
}

// The bracket or sign that mirrors c, or c.
char32_t mirrored(char32_t c);

// The compatibility decomposition of a Hebrew or Arabic presentation form (U+FB1D-FDFF, U+FE70-FEFF) into
// out (up to cap code points); 0 when c is not one.
int presentationForm(char32_t c, char32_t* out, int cap);

// Embedding levels of a line at paragraph level 'para' (0 or 1), for classes in logical order.
void bidiLevels(const Bidi* types, size_t n, int para, uint8_t* levels);

// Rule L2 on items with the given levels: order[i] is the item shown at position i. Applied to items in visual
// order, it gives the logical order.
void bidiReorder(const uint8_t* levels, size_t n, uint32_t* order);

}  // namespace leyenda
