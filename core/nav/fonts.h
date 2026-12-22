// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The fonts a document uses (ISO 32000-2 9.6, 9.7), as data: names, types, embedding and encodings.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

class Document;
struct Page;

struct FontInfo {
    enum Type : uint8_t { Unknown, Type1, MMType1, TrueType, Type3, Type0, CIDType0, CIDType2, OpenType };
    std::string name;        // /BaseFont without a subset prefix ("ABCDEF+"); "" when missing
    std::string baseName;    // the name the engine substitutes by
    bool subset = false;     // the subset prefix is present
    Type type = Unknown;     // Type0: the descendant's type when known
    bool composite = false;  // a Type0 font
    bool embedded = false;   // a font program is present; always for Type3
    std::string encoding;    // the /Encoding name, the CMap name of an embedded CMap, "custom", or ""
    int flags = 0;           // the font descriptor's /Flags
    int page = -1;           // the first page that refers to it; -1 for the form's default resources only
};

// Collects fonts from resource dictionaries, each font object once. Descends into form XObjects,
// tiling patterns, soft masks, Type3 font resources and graphics state fonts.
class FontCollector {
public:
    explicit FontCollector(Document& doc) : doc_(doc) {}
    // The page's resources and its annotations' appearance streams.
    void addPage(const Page& page, int index);
    // A resource dictionary, such as the AcroForm /DR; 'page' is -1 when it belongs to no page.
    void addResources(const Dict* res, int page);
    std::vector<FontInfo>& fonts() { return fonts_; }

private:
    void resources(const Dict* res, int page, int depth);
    void content(const Obj& o, int page, int depth);  // a stream or dictionary with its own /Resources
    void font(const Obj& o, int page, int depth);

    Document& doc_;
    std::unordered_set<const Dict*> seen_;  // resource dictionaries and content streams visited
    std::unordered_set<const Dict*> fontSeen_;
    std::vector<FontInfo> fonts_;
};

// One font dictionary as data.
FontInfo readFont(Document& doc, const Dict* fd);

}  // namespace leyenda
