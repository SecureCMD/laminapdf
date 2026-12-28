// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// TrueType fonts written into PDFs: metrics and character map read from the font file, and a subset that keeps
// only the outlines a text uses (glyph ids unchanged), for an embedded CIDFontType2.
#pragma once
#include <cstdint>
#include <set>
#include <string>

namespace leyenda::ttf {

struct Face {
    const uint8_t* data = nullptr;  // the font file, kept by the caller
    size_t size = 0;
    uint16_t unitsPerEm = 1000;
    int16_t xMin = 0, yMin = 0, xMax = 0, yMax = 0;
    int16_t ascent = 0, descent = 0, capHeight = 0;
    float italicAngle = 0;
    uint16_t numGlyphs = 0;
    std::string postScriptName;  // letters, digits and '-' only; "" when absent

    // The glyph of a Unicode character, 0 when the font has none.
    uint16_t glyph(char32_t c) const;
    // Advance width in font units.
    uint16_t advance(uint16_t gid) const;

    // tables, offset and length within data; 0 when absent
    uint32_t cmapAt = 0, cmapLen = 0, hmtxAt = 0, hmtxLen = 0;
    uint16_t numHMetrics = 0;
};

// A TrueType font (glyf outlines; not a collection, not CFF); false when it cannot be used.
bool parse(const uint8_t* p, size_t n, Face& out);

// The font with only the outlines of 'glyphs' (with .notdef and the components of composite glyphs); other glyphs
// are left empty, so glyph ids stay as they were. The tables a PDF reader needs (head, hhea, maxp, hmtx, loca,
// glyf, and the hinting tables cvt, fpgm, prep). Empty on damage.
std::string subset(const Face& f, const std::set<uint16_t>& glyphs);

}  // namespace leyenda::ttf
