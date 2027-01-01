// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The work a CFF glyph's charstring asks for: its numbers and operators counted as a Type 2 interpreter would run
// them (subroutine calls followed, hint masks skipped), up to a limit. A glyph made of hundreds of thousands of
// operations that draw nothing would hold up a page for each one; it is told apart before it is loaded.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace leyenda::cff {

class Budget {
public:
    // A CFF font program, bare or in an OpenType file (the 'CFF ' table); null when it is neither or cannot be
    // read. The bytes are kept by the caller.
    static std::unique_ptr<Budget> open(const uint8_t* p, size_t n);
    // Whether glyph 'glyph' runs more than 'limit' numbers and operators. In a bare CFF keyed by CID 'glyph' is a
    // CID, as FreeType takes it; in an OpenType file it is a glyph index. False when the charstring cannot be
    // followed: the font's own loader decides then.
    bool over(uint32_t glyph, uint32_t limit) const;
    // The numbers and operators glyph 'glyph' runs, stopping past 'limit' (limit + 1 then); 0 when it cannot be
    // followed.
    uint32_t count(uint32_t glyph, uint32_t limit) const;
    // The glyph of each CID when the program is keyed by CID and wrapped in an OpenType file, else empty. FreeType
    // maps CIDs itself only in a bare CFF: in the wrapped one the CIDs of the PDF go through this charset.
    const std::vector<uint16_t>& wrappedCidGlyphs() const;

private:
    struct Index {
        uint32_t count = 0, offSize = 0, offsets = 0, data = 0;  // data: the byte before the first object
    };
    struct Item {
        uint32_t at = 0, len = 0;
    };
    const uint8_t* p_ = nullptr;
    size_t n_ = 0;
    Index charStrings_, gsubrs_;
    std::vector<Index> lsubrs_;   // local subroutines: one per Private DICT (one per font DICT when keyed by CID)
    std::vector<uint8_t> fdOf_;   // font DICT of each glyph (keyed by CID), else empty
    std::vector<uint16_t> cidGid_;  // glyph of each CID (keyed by CID), else empty
    bool wrapped_ = false;          // the 'CFF ' table of an OpenType file
    bool readIndex(uint32_t at, Index& ix, uint32_t* end) const;
    bool item(const Index& ix, uint32_t i, Item& out) const;
    bool privateSubrs(uint32_t privSize, uint32_t privAt, Index& out) const;
};

}  // namespace leyenda::cff
