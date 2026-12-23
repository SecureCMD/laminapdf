// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Appearances of markup annotations (ISO 32000-2 12.5.6): text markup, notes, free text, lines, shapes,
// polygons and stamps, as content streams in page units.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace leyenda {

enum class MarkupKind {
    Highlight, Underline, StrikeOut, Squiggly, Note, FreeText, Line, Square, Circle, Polygon, PolyLine, Stamp, Caret,
    File
};

// File attachment icons (/Name): a push pin, a paperclip, a graph, a tag.
enum class FileIcon { PushPin, Paperclip, Graph, Tag };

// Free text intents (/IT): a text box, typewriter text, a callout.
enum class FreeTextIntent { Box, Typewriter, Callout };

enum class LineEnd { None, OpenArrow, ClosedArrow, Circle, Square };

struct MarkupSpec {
    MarkupKind kind = MarkupKind::Highlight;
    std::vector<double> quads;   // text markup: 8 per quad, lower-left, lower-right, upper-right, upper-left
    std::vector<double> points;  // line: 2 points; polygon, polyline: the vertices; note: its top-left corner
    double rect[4] = {0, 0, 0, 0};  // free text, square, circle, stamp: x0 y0 x1 y1
    float color[3] = {0, 0, 0};
    float width = 1;             // lines and borders, page units; 0: none (free text, stamp)
    bool hasFill = false;
    float fill[3] = {1, 1, 1};
    LineEnd lineStart = LineEnd::None, lineEnd = LineEnd::None;
    float fontSize = 12;
    std::string text;            // free text, stamp: the text shown, WinAnsi bytes
    FreeTextIntent intent = FreeTextIntent::Box;  // free text; a callout's line: points = its tip, then a knee
    int align = 0;               // free text: 0 left, 1 centred, 2 right (/Q)
    FileIcon icon = FileIcon::PushPin;  // file attachment: drawn 20 x 20 with points = its top-left corner
};                               // caret: points = left foot, tip, right foot (or else drawn in rect)

// A callout's line: its tip, its knee when given, and where it meets the text box (the middle of the side that
// faces the point before), as x, y pairs. Empty when the spec has no tip.
std::vector<double> calloutLine(const MarkupSpec& spec);

// A caret standing on the right end of a text quad (8 numbers, as MarkupSpec::quads): left foot, tip, right
// foot, in the quad's frame, sized by its height.
std::vector<double> caretAfter(const double* quad);

struct MarkupAppearance {
    std::string content;  // the content stream; text uses the font resource /Helv (Helvetica, WinAnsi)
    double bbox[4];       // covers every mark drawn, never empty
    bool usesFont = false;
};

// False when the spec cannot be drawn (too few points or quads, an empty rectangle, values not finite).
bool markupAppearance(const MarkupSpec& spec, MarkupAppearance& out);

// UTF-8 as WinAnsi bytes; characters WinAnsi lacks become '?'. Line breaks are kept as '\n'.
std::string toWinAnsi(std::string_view utf8);

// The width of WinAnsi text in Helvetica at size 1.
double helveticaWidth(std::string_view winAnsi);

// Text wrapped to lines no wider than 'width' at 'size' (words longer than a line are cut).
std::vector<std::string> wrapHelvetica(std::string_view winAnsi, double size, double width);

}  // namespace leyenda
