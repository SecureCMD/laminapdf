// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Stream filters and predictors. The first bytes select the filter and the predictor parameters.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "syntax/filters.h"

using namespace leyenda;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 4) return 0;
    const uint8_t sel = data[0], a = data[1], b = data[2], c = data[3];
    data += 4;
    size -= 4;
    std::vector<uint8_t> out;
    if (sel & 0x40) {
        brotliDecode(data, size, out);
    } else {
        switch (sel % 5) {
            case 0: flateDecode(data, size, out); break;
            case 1: lzwDecode(data, size, out, a & 1); break;
            case 2: asciiHexDecode(data, size, out); break;
            case 3: ascii85Decode(data, size, out); break;
            default: runLengthDecode(data, size, out); break;
        }
    }
    if (sel & 0x80) {
        static const int kBpc[] = {1, 2, 4, 8, 16, 3, 0, 32};
        applyPredictor(out, {a % 16, 1 + b % 8, kBpc[c % 8], 1 + (c * 7 + b)});
    }
    return 0;
}
