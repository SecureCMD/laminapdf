// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The logical structure of a tagged PDF (ISO 32000-2 14.7, 14.8, 14.9).
#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace leyenda {

class Document;

struct StructItem {
    enum Kind : uint8_t { Element, Content, Object };
    Kind kind = Content;
    bool inForm = false;  // Content: marked content of a form XObject (/Stm), not the page's
    int32_t element = -1; // Element: its index
    int32_t page = -1;    // Content, Object: 0-based page, -1 when not known
    int32_t mcid = -1;    // Content
    uint32_t obj = 0;     // Object: the object number (an annotation, for example)
};

struct StructElement {
    std::string type;        // /S as in the file
    std::string role;        // the standard type it maps to through /RoleMap; empty when none
    std::string title, alt, actualText, expansion, id;
    std::string lang;        // own or inherited (the catalog's at the root)
    int parent = -1;
    int depth = 0;
    int page = -1;           // /Pg, own or inherited
    uint32_t firstItem = 0, itemCount = 0;
    bool hasBBox = false;    // layout attribute /BBox (figures, tables)
    double bbox[4] = {0, 0, 0, 0};
};

struct Structure {
    bool marked = false;  // /MarkInfo /Marked
    std::vector<StructElement> elements;  // pre-order
    std::vector<StructItem> items;        // each element's kids in order, contiguous
};

Structure readStructure(Document& doc);

struct LayoutTag;
// Per page (pageCount of them), by marked-content id: the block-level element and the kind of block it makes.
std::vector<std::unordered_map<int32_t, LayoutTag>> layoutTags(const Structure& s, size_t pageCount);

}  // namespace leyenda
