// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Standard stream filters (ISO 32000-2 7.4) that are not image codecs. Every decoder tolerates damaged
// input: it returns what could be decoded before the damage.
#pragma once
#include <cstddef>
#include <cstdint>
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

}  // namespace lamina
