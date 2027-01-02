// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// JPXDecode (JPEG 2000) through OpenJPEG: reduced-resolution and region decoding, normalized output.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace leyenda {

struct JpxInfo {
    int w = 0, h = 0;          // full-resolution image size (reference grid)
    int comps = 0;             // components in the codestream
    int levels = 0;            // resolution levels available for reduction (numresolutions - 1)
    bool ycc = false;          // sYCC / e-YCC colour (JP2 colr box)
    int colorComps = 0;        // colour components named by the JP2 colr box (1 gray, 3 RGB/YCC, 4 CMYK), 0 = unknown
    int alpha = -1;            // component index of an alpha channel (JP2 cdef), or -1
    int prec = 8;              // precision of component 0
    int64_t codeBlocks = 0;    // code-blocks and precincts the decoder sets up, about (all resolutions and components)
};

struct JpxImage {
    int w = 0, h = 0;          // decoded size (after reduction / region)
    int comps = 0;             // samples per pixel in 'px' (all codestream components)
    std::vector<uint8_t> px;   // interleaved, 8 bits per sample (precision scaled; 'raw' keeps values)
    JpxInfo info;
};

bool jpxInfo(const uint8_t* data, size_t len, JpxInfo& out);

// Threads a decode started now on this thread would use: no more than the call it serves was given.
int jpxThreads();

// reduce: discard 'reduce' resolution levels (decoded size = ceil(size / 2^reduce)), clamped to what the
// codestream has. area (x0, y0, x1, y1 on the full-resolution grid) or null for the whole image.
// raw: keep sample values as they are (clamped to 0..255) instead of scaling the precision to 8 bits,
// for indexed colour spaces.
bool jpxDecode(const uint8_t* data, size_t len, int reduce, const int* area, bool raw, JpxImage& out);

}  // namespace leyenda
