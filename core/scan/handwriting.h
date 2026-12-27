// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Handwritten and printed regions of a scanned page, told apart by features of the ink: how closely letters sit
// on a straight baseline, how alike their heights are, letters joined into long strokes, ink colour, and ink
// that lies outside any printed line (signatures, margin notes).
#pragma once

#include <cstdint>
#include <vector>

namespace leyenda::scan {

struct InkRegion {
    float x0, y0, x1, y1;  // pixels, y down
    bool handwritten;
    float confidence;      // 0.5-1: how sure the label is
};

// rgba: w x h pixels (rows 'stride' pixels apart), the page drawn at 'scale' pixels per page unit. Regions top to
// bottom. Deterministic.
std::vector<InkRegion> findInkRegions(const uint32_t* rgba, int w, int h, int stride, double scale);

}  // namespace leyenda::scan
