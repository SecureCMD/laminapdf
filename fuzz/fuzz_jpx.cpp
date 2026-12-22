// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// JPEG 2000 decoder. The first byte selects the reduction, the decode area and raw samples.
#include <cstddef>
#include <cstdint>

#include "image/jpx.h"

using namespace leyenda;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    const uint8_t sel = data[0];
    ++data;
    --size;
    JpxInfo info;
    jpxInfo(data, size, info);
    const int area[4] = {7, 5, 7 + 61, 5 + 47};
    JpxImage out;
    jpxDecode(data, size, sel & 7, (sel & 8) ? area : nullptr, sel & 16, out);
    return 0;
}
