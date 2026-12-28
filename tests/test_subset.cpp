// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// TrueType metrics, character map and subsets for embedded fonts.
#include <fstream>
#include <iterator>
#include <string>

#include "check.h"
#include "font/subset.h"

using namespace leyenda;

#define REQUIRE(cond)                       \
    do {                                    \
        const bool required_ = bool(cond);  \
        CHECK(required_);                   \
        if (!required_) return;             \
    } while (0)

namespace {

std::string readFont(const char* name) {
    std::ifstream f(std::string(LEYENDA_TEST_FONT_DIR) + "/" + name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

uint32_t be32(const std::string& s, size_t at) {
    return uint32_t(uint8_t(s[at])) << 24 | uint32_t(uint8_t(s[at + 1])) << 16 | uint32_t(uint8_t(s[at + 2])) << 8 |
           uint8_t(s[at + 3]);
}

}  // namespace

TEST_CASE("TrueType: metrics and character map of a font file") {
    const std::string file = readFont("LiberationSans-Regular.ttf");
    if (file.empty()) return;  // the substitute fonts are not there
    ttf::Face f;
    CHECK(ttf::parse(reinterpret_cast<const uint8_t*>(file.data()), file.size(), f));
    CHECK(f.unitsPerEm == 2048 && f.postScriptName == "LiberationSans");
    CHECK(f.ascent > 0 && f.descent < 0 && f.capHeight > 1000 && f.capHeight < f.ascent);
    const uint16_t a = f.glyph(U'A');
    CHECK(a != 0 && f.advance(a) == 1366);
    CHECK(f.glyph(U'ñ') != 0 && f.glyph(U'€') != 0);  // n with tilde, euro
    CHECK(f.glyph(U'一') == 0);                               // no CJK
    CHECK(f.advance(f.glyph(U' ')) == 569);
    ttf::Face bad;
    CHECK(!ttf::parse(reinterpret_cast<const uint8_t*>(file.data()), 100, bad));
    CHECK(!ttf::parse(nullptr, 0, bad));
    const std::string otf = readFont("texgyreheros-regular.otf");
    CHECK(otf.empty() || !ttf::parse(reinterpret_cast<const uint8_t*>(otf.data()), otf.size(), bad));  // CFF
}

TEST_CASE("TrueType: a subset keeps the glyphs a text uses, ids unchanged") {
    const std::string file = readFont("LiberationSans-Regular.ttf");
    if (file.empty()) return;
    ttf::Face f;
    REQUIRE(ttf::parse(reinterpret_cast<const uint8_t*>(file.data()), file.size(), f));
    std::set<uint16_t> glyphs;
    for (char32_t c : std::u32string(U"Firmado por Ángela Peña")) glyphs.insert(f.glyph(c));
    const std::string sub = ttf::subset(f, glyphs);
    CHECK(!sub.empty() && sub.size() * 5 < file.size());
    CHECK(be32(sub, 0) == 0x00010000);
    const uint16_t tables = uint16_t(uint8_t(sub[4]) << 8 | uint8_t(sub[5]));
    CHECK(tables >= 6 && tables <= 9);
    // the whole font's checksum, with head's adjustment, is the magic number
    uint32_t sum = 0;
    for (size_t i = 0; i + 3 < sub.size(); i += 4) sum += be32(sub, i);
    CHECK(sum == 0xB1B0AFBA);
    // loca: long offsets, one per glyph and one more; a glyph kept has an outline, one not kept has none
    size_t locaAt = 0, locaLen = 0;
    for (uint16_t i = 0; i < tables; ++i)
        if (sub.compare(12 + i * 16, 4, "loca") == 0) locaAt = be32(sub, 12 + i * 16 + 8), locaLen = be32(sub, 12 + i * 16 + 12);
    REQUIRE(locaLen == (size_t(f.numGlyphs) + 1) * 4);
    auto outline = [&](uint16_t g) { return be32(sub, locaAt + (g + 1) * 4u) - be32(sub, locaAt + g * 4u); };
    CHECK(outline(f.glyph(U'F')) > 0 && outline(f.glyph(U'ñ')) > 0);
    CHECK(outline(f.glyph(U'Z')) == 0 && outline(f.glyph(U'q')) == 0);
    CHECK(ttf::subset(ttf::Face(), glyphs).empty());
}
