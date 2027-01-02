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
    kFastDotCloud = 1u << 1,       // long runs of tiny shapes: dots, short lines, quadrilaterals
    kFastCalculator = 1u << 2,     // calculator functions compiled for many points at once
    kFastLatticeMesh = 1u << 3,    // large lattice-form meshes
    kFastCrossingPath = 1u << 4,   // single paths with very many self-crossing edges
    kFastRepeatedInstance = 1u << 5,  // a form drawn again just as the one before it, once a pass changes nothing
    kFastPointTexel = 1u << 6,     // point-sampled groups: work shared by the points of one texel
    kFastClipRings = 1u << 7,      // chains of nested star-shaped clips around one point, settled with exact areas
    kFastNumbers = 1u << 8,        // ordinary numbers in contents split into tokens on several threads
    kFastShortPaths = 1u << 9,     // short paths encoded by the threads that interpret large contents
    kFastMaskClips = 1u << 10,     // clips above a soft mask pushed by the threads that interpret segments
    kFastScanRuns = 1u << 11,      // runs of paths, fill colours and labels scanned and filled in one loop
    kFastStrokeLattice = 1u << 12, // judged: thin strokes of lattice cell outlines, by their exact coverage
    kFastMarkUnion = 1u << 13,     // runs of tiny marks of one colour drawn as their union, on samples (judged)
    kFastPointQuadrature = 1u << 14, // point-sampled groups evaluated a row of points at a time
    kFastCalcLanes16 = 1u << 15,   // calculator round chains modulo a power of two on 16-bit lanes
    kFastFlateBytes = 1u << 16,    // large Flate streams on several threads: a chunk's rest as plain bytes once
                                   // the 32 KB behind it are known
    kFastImageBox = 1u << 17,      // upright images drawn 8 times smaller or more: an exact box to the pixels (judged)
    kFastReduce = 1u << 18,        // images reduced while decoding: block means without divisions, rows on several threads
    kFastCoverRows = 1u << 19,     // opaque outlines (a rectangle, one wide stroke segment with its caps) that cover the clip's rows
                                   // whole: those rows drawn as the sweep draws them, without their edges
    kFastMeshSplit = 1u << 20,     // triangles of large meshes (types 4 to 7) made on several threads
    kFastRepeatedEdges = 1u << 21, // paths of very many edges that go over the same few: each counted once, weighted
    kFastFormThreads = 1u << 22,   // contents of large forms read on several threads, as the page's are
    kFastAll = 0xffffffffu,
};

}  // namespace leyenda
