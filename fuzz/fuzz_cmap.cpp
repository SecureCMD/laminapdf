// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMap programs: parse, then split and map codes from the same bytes.
#include <cstddef>
#include <cstdint>

#include "font/cmap.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    leyenda::CMap m;
    m.parse(data, size);
    char32_t u[8];
    for (size_t i = 0; i < size;) {
        uint32_t code = 0;
        size_t k = m.next(data + i, size - i, code);
        if (!k) break;
        i += k;
        (void)m.cid(code);
        (void)m.unicode(code, u, 8);
    }
    return 0;
}
