// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Standard stream filters (ISO 32000-2 7.4) that are not image codecs. Every decoder tolerates damaged
// input: it returns what could be decoded before the damage.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace lamina {

struct PredictorParams {
    int predictor = 1;
    int colors = 1;
    int bitsPerComponent = 8;
    int columns = 1;
};

// zlib-wrapped deflate. Appends to 'out'. Returns false only if nothing could be decoded.
bool flateDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
void lzwDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, int earlyChange = 1);
void asciiHexDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
void ascii85Decode(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
void runLengthDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
// TIFF predictor 2 and PNG predictors (10-15), in place.
void applyPredictor(std::vector<uint8_t>& data, const PredictorParams& p);

// Row-by-row decoding of a zlib stream without holding the whole output: each complete row of 'rowBytes'
// (after the PNG predictor when p.predictor >= 10) is passed to onRow; onRow returns false to stop.
// Returns the number of rows delivered. TIFF predictor 2 is not handled here (callers decode whole).
size_t flateRows(const uint8_t* in, size_t n, size_t rowBytes, const PredictorParams& p,
                 const std::function<bool(const uint8_t*)>& onRow);
// Decoding of a zlib stream in pieces of up to 'piece' bytes (the last one may be shorter), without holding the
// whole output; onPiece returns false to stop. Damaged data ends the output where it breaks, as flateDecode.
// Returns the number of bytes delivered.
size_t flateChunks(const uint8_t* in, size_t n, size_t piece,
                   const std::function<bool(const uint8_t*, size_t)>& onPiece);
// Undoes the PNG predictor of one row in place: 'row' starts with the row's filter type byte, followed by
// 'rowBytes' bytes; 'prev' holds the previous decoded row (zeros before the first) and receives this one.
void unpredictPngRow(uint8_t* row, uint8_t* prev, size_t rowBytes, size_t bpp);

}  // namespace lamina
