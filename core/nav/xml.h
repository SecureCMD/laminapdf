// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A small XML reader and the escaping to write XML, for XFDF (ISO 19444-1). Documents with a document type
// declaration are refused: no DTD, no entities but the five predefined ones and character references.
#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace leyenda {

struct XmlNode {
    std::string name;   // as written, with any prefix
    std::vector<std::pair<std::string, std::string>> attrs;  // values unescaped
    std::vector<XmlNode> kids;
    std::string text;   // the character data directly inside it, unescaped and joined
    std::string_view inner;  // its content as written (into the parsed input)

    std::string_view local() const;  // the name without its prefix
    // An attribute by local name (any prefix but "xmlns"); null when absent.
    const std::string* attr(std::string_view localName) const;
    // The first child of that local name; null when none.
    const XmlNode* child(std::string_view localName) const;
};

struct XmlLimits {
    size_t maxDepth = 256;
    size_t maxNodes = size_t(1) << 22;
};

// Parses a document into its root element; false (with 'error' set) when it is not well-formed, is too deep or
// large, or declares a document type. The input must outlive the nodes' 'inner'.
bool parseXml(std::string_view in, XmlNode& root, std::string& error, const XmlLimits& limits = {});

// Appends text escaped for character data or (attr) for an attribute value in double quotes. Characters XML 1.0
// does not allow, and bytes that are not UTF-8, become U+FFFD.
void xmlEscape(std::string& out, std::string_view text, bool attr = false);

}  // namespace leyenda
