// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CCITT and JBIG2 decoders. The first bytes select the decoder and its parameters.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "codec/ccitt.h"
#include "codec/jbig2.h"

using namespace leyenda;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 4) return 0;
    const uint8_t sel = data[0], a = data[1], b = data[2], c = data[3];
    data += 4;
    size -= 4;
    std::vector<uint8_t> out;
    if (sel & 1) {
        CcittParams p;
        p.k = int(int8_t(a)) % 8;
        p.columns = 1 + (b | (c & 0x1f) << 8);
        p.rows = b;
        p.encodedByteAlign = c & 0x20;
        p.endOfBlock = !(c & 0x40);
        p.blackIs1 = c & 0x80;
        p.maxRows = 4096;
        ccittDecode(data, size, p, out);
    } else {
        // Optionally split the input into globals and page data.
        size_t g = (sel & 2) ? std::min<size_t>(size, size_t(a) * 4) : 0;
        jbig2Decode(data + g, size - g, g ? data : nullptr, g, 1 + b * 4, 1 + c * 4, out);
    }
    return 0;
}
