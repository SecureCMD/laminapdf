// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Appearance of an ink annotation (ISO 32000-2 12.5.6.13): freehand strokes as a content stream.
#pragma once
#include <string>

namespace leyenda {

struct InkStroke {
    const float* points;  // x, y pairs, page units
    const float* widths;  // optional: one width per point; null = style width
    int count;            // points
};

struct InkStyle {
    float color[3];  // RGB 0..1
    float width;     // page units, > 0
};

struct InkAppearance {
    std::string content;  // content stream drawing all strokes in page units, colour set inside
    double bbox[4];       // x0 y0 x1 y1 covering every mark drawn, never empty
};

// Strokes without widths: smoothed paths stroked with round caps and joins (single points: filled
// dots). Strokes with widths: one filled outline of varying width. No graphics state parameters
// other than colour, line width, caps, joins and dashes are set.
InkAppearance inkAppearance(const InkStroke* strokes, int strokeCount, const InkStyle& style);

}  // namespace leyenda
