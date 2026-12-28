// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Shapes recognised in hand-drawn ink by geometric fitting: line, arrow, rectangle, ellipse, polygon, polyline.
#pragma once

#include <vector>

namespace leyenda::ink {

enum class Shape { None, Line, Arrow, Rectangle, Ellipse, Polygon, Polyline };

struct FittedShape {
    Shape kind = Shape::None;
    std::vector<double> points;  // x, y pairs: line ends (tail first), vertices (rectangles: 4, ellipses: 32 around)
    double box[4] = {0, 0, 0, 0};  // rectangles and ellipses drawn level: the box; otherwise the points' box
    bool level = false;            // a rectangle or ellipse with its sides along the axes (within 10 degrees)
    bool arrowStart = false, arrowEnd = false;
    double error = 0;              // mean distance of the ink from the shape, as a fraction of its size
};

// strokes: x, y pairs per stroke. tolerance: how far the ink may stray from the shape, as a fraction of its size
// (0: the default 0.06).
FittedShape fitShape(const std::vector<std::vector<double>>& strokes, double tolerance = 0);

}  // namespace leyenda::ink
