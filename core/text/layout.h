// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The page text as typed blocks: headings with levels, paragraphs, list items, captions, table cells, running
// headers and footers; exported as Markdown or JSON. Tagged pages take kinds from their structure.
#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "text/text.h"

namespace leyenda {

struct LayoutBlock {
    enum Kind : uint8_t { Paragraph, Heading, ListItem, Caption, Header, Footer, TableCell };
    Kind kind = Paragraph;
    int level = 0;               // headings: 1 (largest) to 6
    int table = -1, row = -1, col = -1;  // table cells: the page's table, from 0; a cell may have several blocks
    int32_t element = -1;        // the structure element it belongs to (tagged pages)
    uint32_t first = 0, count = 0;  // chars of the TextPage, without the line breaks that follow
    uint32_t firstLine = 0, lines = 0;
    float bbox[4] = {0, 0, 0, 0};   // page space
    float size = 0;              // the most common font size
    bool bold = false, italic = false;  // most of its characters
    bool rtl = false;            // most of its lines run right to left
};

// What the structure tree says about a marked-content id of the page: its block-level element and kind.
struct LayoutTag {
    int32_t element = -1;
    int8_t kind = -1;   // a LayoutBlock::Kind, or -1 to leave it to the layout
    int8_t level = 0;   // headings: 1 to 6, 0 when the type does not say
    int32_t table = -1, row = -1, col = -1;  // table cells: the table element, row and column
};
using LayoutTags = std::unordered_map<int32_t, LayoutTag>;

class Layout {
public:
    // 'box': the page's crop box; 'rotate': its /Rotate (0, 90, 180, 270), which decides where top and bottom are.
    // 'tags': by marked-content id, for tagged pages.
    Layout(const TextPage& page, const double box[4], int rotate, const LayoutTags* tags = nullptr);
    const std::vector<LayoutBlock>& blocks() const { return blocks_; }
    float bodySize() const { return body_; }
    // The text of chars [first, first + count): lines joined with spaces, words broken at a line end joined.
    std::string text(uint32_t first, uint32_t count) const;
    // The page as Markdown. Running headers and footers are left out unless asked for.
    std::string markdown(bool headersAndFooters = false) const;
    // One block as Markdown (a table cell's own text).
    std::string blockMarkdown(size_t block) const;
    int tableCount() const { return tables_; }
    // A table as a Markdown pipe table, or as plain text (cells joined with " | ", a row per line).
    std::string table(int index, bool markdown) const;
    // The page as JSON: size, and blocks with kind, level, bbox, char range, font size, style, direction and text.
    std::string json(int pageIndex) const;

private:
    const TextPage& tp_;
    double box_[4];
    int rotate_;
    float body_ = 0;
    std::vector<LayoutBlock> blocks_;
    int tables_ = 0;
    std::string styled(uint32_t first, uint32_t count, bool bold, bool italic) const;
};

}  // namespace leyenda
