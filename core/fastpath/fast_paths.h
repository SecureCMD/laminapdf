// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast paths: each checks a structural pattern and, when the content fits, draws it with its own algorithm;
// otherwise the general path draws it. On what a fast path accepts its output is the same, byte for byte, as the
// general path's, except where marked judged: its pixels are then nearer an exact reference than the general path's. These bits turn them on and off, all together or one by one (to compare and to bisect).
#pragma once
#include <cstdint>

namespace leyenda {

enum FastPath : uint32_t {
    kFastClipChain = 1u << 0,      // long chains of nested clips with fills of the whole open area between them
    kFastDotCloud = 1u << 1,       // runs of zero-length strokes with round caps (dots)
    kFastCalculator = 1u << 2,     // calculator functions compiled for many points at once
    kFastLatticeMesh = 1u << 3,    // large lattice-form meshes
    kFastCrossingPath = 1u << 4,   // single paths with very many self-crossing edges
    // 1u << 5: repeated identical instances (reserved)
    kFastPointTexel = 1u << 6,     // point-sampled groups: work shared by the points of one texel
    kFastClipRings = 1u << 7,      // chains of nested star-shaped clips around one point, settled with exact areas
    kFastAll = 0xffffffffu,
};

}  // namespace leyenda
