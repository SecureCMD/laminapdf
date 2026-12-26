// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CCITT T.4 / T.6 (fax Group 3 and 4) decoder for the CCITTFaxDecode filter and JBIG2 MMR regions.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace leyenda {

struct CcittParams {
    int k = 0;                  // < 0: pure 2D (G4); 0: 1D (MH); > 0: mixed 1D/2D (G3 2D)
    int columns = 1728;
    int rows = 0;               // hint only (often wrong in real files); decoding runs to EOFB/RTC or data end
    bool endOfLine = false;     // informational: EOLs are accepted whether or not this is set
    bool encodedByteAlign = false;
    bool endOfBlock = true;
    bool blackIs1 = false;      // output polarity
    bool exactRows = false;     // JBIG2 MMR: stop after 'rows' rows (several bitmaps share one stream)
    int maxRows = 0;            // > 0: never produce more rows (the image /Height: extra rows are never shown)
    int maxColumns = 1 << 20;   // wider lines are refused (JBIG2 symbol strips may be wider than a filter's)
};

// Decodes to packed rows of ceil(columns / 8) bytes, MSB first. Black pixels are written as 1 when
// blackIs1, else 0 (the PDF default). Returns false only if nothing could be decoded; damaged data
// yields the rows decoded before the damage. 'rowsOut' receives the number of rows produced.
bool ccittDecode(const uint8_t* data, size_t len, const CcittParams& p, std::vector<uint8_t>& out, int* rowsOut = nullptr,
                 size_t* bytesUsed = nullptr);

}  // namespace leyenda
