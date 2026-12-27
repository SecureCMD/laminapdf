// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Scanned pages as clean black and white: background evened, local threshold, specks removed; and the skew of
// their text lines.
#pragma once

#include <cstddef>
#include <cstdint>

namespace leyenda::scan {

// The slope of the text lines in grey pixels (y down), dy/dx, from the lines' baselines weighted by length; 0
// when fewer than three lines say so, or below about 0.05 degrees. At most 0.14 (8 degrees) either way.
double skewOf(const uint8_t* grey, int w, int h, size_t stride);

// Pixels of margin cleanBW needs around the area it writes, at 'scale' pixels per page unit.
int cleanMargin(double scale);

// src: W x H RGBA pixels (rows srcStride pixels apart) holding the area to clean with 'margin' pixels on every
// side; dst: the (W - 2 margin) x (H - 2 margin) area as opaque black or white. The result of a pixel depends
// only on src within cleanMargin(scale) of it, so tiles drawn with that margin join without seams.
// toSrc and box (optional): the matrix from page units to src pixels and the page's box x0, y0, x1, y1: pixels outside
// it (uncovered by turning the page) are white and do not count as paper.
void cleanBW(const uint32_t* src, int W, int H, int srcStride, int margin, double scale, uint32_t* dst, int dstStride,
             const double* toSrc = nullptr, const double* box = nullptr);

}  // namespace leyenda::scan
