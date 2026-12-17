// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The page text as typed blocks: headings with levels, paragraphs, list items, captions, running headers and
// footers; exported as Markdown or JSON.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "text/text.h"

namespace lamina {

struct LayoutBlock {
    enum Kind : uint8_t { Paragraph, Heading, ListItem, Caption, Header, Footer };
    Kind kind = Paragraph;
    int level = 0;               // headings: 1 (largest) to 6
    uint32_t first = 0, count = 0;  // chars of the TextPage, without the line breaks that follow
    uint32_t firstLine = 0, lines = 0;
    float bbox[4] = {0, 0, 0, 0};   // page space
    float size = 0;              // the most common font size
    bool bold = false, italic = false;  // most of its characters
};

class Layout {
public:
    // 'box': the page's crop box; 'rotate': its /Rotate (0, 90, 180, 270), which decides where top and bottom are.
    Layout(const TextPage& page, const double box[4], int rotate);
    const std::vector<LayoutBlock>& blocks() const { return blocks_; }
    float bodySize() const { return body_; }
    // The text of chars [first, first + count): lines joined with spaces, words broken at a line end joined.
    std::string text(uint32_t first, uint32_t count) const;
    // The page as Markdown. Running headers and footers are left out unless asked for.
    std::string markdown(bool headersAndFooters = false) const;
    // One block as Markdown.
    std::string blockMarkdown(size_t block) const;
    // The page as JSON: size, and blocks with kind, level, bbox, char range, font size, style and text.
    std::string json(int pageIndex) const;

private:
    const TextPage& tp_;
    double box_[4];
    int rotate_;
    float body_ = 0;
    std::vector<LayoutBlock> blocks_;
    std::string styled(uint32_t first, uint32_t count, bool bold, bool italic) const;
};

}  // namespace lamina
