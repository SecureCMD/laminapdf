// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Handwritten and printed regions of a scanned page: the words of the page's text lines told apart by a small
// trained classifier (core/scan/tinycnn) looking at windows along each word; ink outside any line (signatures,
// margin notes) by the shape and colour of its strokes.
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

struct Line;
struct Word;
// The classifier's view of a word of 'grey' (w x h, rows w bytes apart): 32 x 32 windows, 16 pixels apart along
// the baseline, of the band from 2.5 x-heights above it to 1.5 below scaled to 32 pixels, ink 1 and paper 0
// against the word's own darkest and lightest. Replaces out; returns the number of windows (1024 values each).
int wordWindows(const uint8_t* grey, int w, int h, const Line& line, const Word& word, std::vector<float>& out);

}  // namespace leyenda::scan
