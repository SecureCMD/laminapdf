// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// JBIG2 (ITU-T T.88) decoder for the JBIG2Decode filter: embedded (PDF) organisation, one page.
// Supports generic regions (arithmetic and MMR), generic refinement, symbol dictionaries (incl.
// refinement/aggregation and Huffman collective bitmaps), text regions (arithmetic and Huffman),
// pattern dictionaries and halftone regions, standard and user Huffman tables, striped pages.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace leyenda {

// 'globals' may be null. Output: packed rows of ceil(width / 8) bytes in PDF polarity (0 = black).
// width/height come from the page information segment (fall back to the given ones when absent).
// Returns false if no page could be produced; partial pages are returned on damaged data.
bool jbig2Decode(const uint8_t* data, size_t len, const uint8_t* globals, size_t globalsLen, int width, int height,
                 std::vector<uint8_t>& out);

}  // namespace leyenda
