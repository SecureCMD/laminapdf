// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Ink that fits the text: a hand-drawn underline, strike-through or highlight stroke matched to the text line it
// targets and clipped to its words. Pure geometry over lines given in their own frames.
#pragma once

#include <vector>

namespace leyenda::ink {

enum class SnapKind { None, Underline, StrikeOut, Squiggly, Highlight };

// A line of text in its own frame: u along the text from (ox, oy) in direction (dx, dy), v towards the tops of
// the letters along (nx, ny) (unit vectors; the normal is given, not derived, so y-down pixel spaces work), v = 0
// on the baseline. em: the size of the letters (about twice the x-height).
struct SnapLine {
    double ox = 0, oy = 0, dx = 1, dy = 0, nx = 0, ny = 1;
    double em = 1;
    double descent = -0.25, ascent = 0.8;  // v of the letters' bottom and top, in em
    // The pieces along the line (characters or words) in order: u ranges and the word each belongs to (-1: white
    // space, never covered at an end).
    std::vector<double> u0, u1;
    std::vector<int> word;
};

struct SnapOptions {
    bool highlighter = false;  // the tool: a highlighter covers the letters, a pen underlines or strikes them
    double width = 0;          // the pen's width, page units (a pen as wide as half the letters highlights)
    double maxAngle = 10;      // degrees between the stroke and the line
    bool byPiece = false;      // clip to pieces (characters) rather than whole words
};

struct SnapResult {
    SnapKind kind = SnapKind::None;
    int line = -1;
    int first = 0, count = 0;  // the pieces of the line covered
    double margin = 0;         // how clearly the best reading beat the next one, 0..1
};

// pts: x, y pairs of one stroke, in the lines' space.
SnapResult snapStroke(const float* pts, int n, const std::vector<SnapLine>& lines, const SnapOptions& o);

}  // namespace leyenda::ink
