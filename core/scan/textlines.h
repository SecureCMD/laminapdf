// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Text lines of an image without recognising it: connected components of a local binarisation, grouped into
// lines with their baselines, x-heights and words.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace leyenda::scan {

// Corners in pixels (y down): bottom-left, bottom-right, top-right, top-left of the text, the bottom on the
// baseline's side, turned with the line.
struct Quad {
    float x[4], y[4];
};

struct Line {
    Quad quad;
    float x0, y0, x1, y1;  // the box of its ink
    float a, b;            // baseline: y = a + b x
    float xHeight;         // above the baseline, in pixels
    int firstWord, words;  // in TextLines::words
};

struct Word {
    Quad quad;
    float x0, y0, x1, y1;
    int line;
};

struct TextLines {
    std::vector<Line> lines;  // top to bottom, then left to right
    std::vector<Word> words;  // line by line, left to right
};

// Dark text on a light ground in w x h grey pixels, rows 'stride' bytes apart. Deterministic.
void findTextLines(const uint8_t* grey, int w, int h, size_t stride, TextLines& out);

}  // namespace leyenda::scan
