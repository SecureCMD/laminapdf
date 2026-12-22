// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Document navigation (ISO 32000-2 12.3, 12.6): destinations, actions, the outline, link annotations, page
// labels and document metadata.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

class Document;

// A text string (7.9.2.2): UTF-16BE or UTF-8 with a byte order mark, otherwise PDFDocEncoding; as UTF-8.
// Language escapes are removed.
std::string textString(const Obj& o);
std::string textStringBytes(std::string_view bytes);
// A name's characters with #xx escapes decoded.
std::string nameString(std::string_view raw);

enum class Fit : uint8_t { None, XYZ, Page, H, V, R, B, BH, BV };

struct Dest {
    int page = -1;  // 0-based; -1 when not known
    Fit fit = Fit::None;
    // Page coordinates; NaN when the destination leaves them unchanged.
    double left, top, right, bottom, zoom;
    Dest();
};

enum class ActionKind : uint8_t { None, GoTo, URI, GoToR, Launch, Named, JavaScript, Other };

struct Action {
    ActionKind kind = ActionKind::None;
    Dest dest;          // GoTo, GoToR
    std::string uri;    // URI
    std::string file;   // GoToR, Launch
    std::string name;   // Named (NextPage, …); GoToR: a named destination in the other file; Other: the type
    bool newWindow = false;
};

// Parses an explicit destination array, a named destination, or a dictionary with /D.
Dest parseDest(Document& doc, const Obj& d, int depth = 0);
// Looks up a named destination (catalog /Dests or the /Dests name tree). Name bytes as in the file.
bool findDest(Document& doc, std::string_view name, Dest& out);
// An annotation's or outline item's target: /Dest, else /A.
Action parseTarget(Document& doc, const Dict* holder);
Action parseAction(Document& doc, const Obj& a);

struct OutlineItem {
    std::string title;
    int depth = 0;
    int parent = -1;       // index of the parent item; -1 at the top level
    int next = -1;         // index of the next sibling; -1 for the last
    int children = 0;      // direct children
    bool open = false;     // shown expanded
    bool bold = false, italic = false;
    float color[3] = {0, 0, 0};
    Action action;
};

// The outline in pre-order. Cycles and repeated items are cut; at most a million items.
std::vector<OutlineItem> readOutline(Document& doc);

struct Link {
    double rect[4];               // x0 y0 x1 y1 in page space, normalized
    std::vector<double> quads;    // /QuadPoints, 8 numbers per quadrilateral; may be empty
    Action action;
};

std::vector<Link> readLinks(Document& doc, const Dict* page);

// Page labels (12.4.2).
class PageLabels {
public:
    explicit PageLabels(Document& doc);
    bool empty() const { return ranges_.empty(); }
    // The label of a 0-based page; empty when the document defines no labels.
    std::string label(int page) const;
    // The first page with this label, or -1.
    int find(std::string_view label, int pageCount) const;
    // The parts of a page's label: its range's numbering style (D R r A a, or 0 for none), prefix as written
    // (null when none) and number. False when the page has no label.
    bool parts(int page, char& style, Obj& prefix, int64_t& number) const;

private:
    struct Range {
        int start;
        char style;  // D R r A a, or 0
        std::string prefix;
        int first;
        Obj prefixObj;  // as written
    };
    std::vector<Range> ranges_;
};

// A document information entry (/Title, /Author, …) as UTF-8; empty when absent.
std::string infoString(Document& doc, std::string_view key);
// The catalog's XMP metadata stream, decoded; empty when absent.
std::string xmpMetadata(Document& doc);

}  // namespace leyenda
