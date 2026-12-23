// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Splitting a document's text into pieces for indexing: one per layout block, or one per section (from a
// heading to the next), with the headings above each piece and where it starts and ends.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "text/layout.h"

namespace leyenda {

struct Chunk {
    std::string text;
    std::string headings;  // the headings the piece is under, outermost first, joined with " > "
    int kind = -1;         // by block: the LayoutBlock kind; by section: -1
    int level = 0;         // a heading block's, or by section the opening heading's, nesting level from 1 (0: none)
    int firstPage = 0, lastPage = 0;
    uint32_t firstChar = 0;  // on firstPage
    uint32_t endChar = 0;    // on lastPage, one past the last character
    bool continued = false;  // a section, or a block, cut at maxChars: not its first piece
};

class Chunker {
public:
    struct Options {
        bool sections = false;
        size_t maxChars = 0;  // 0: no limit. Sections are cut between blocks, longer blocks between words
        bool markdown = false;
        bool headersAndFooters = false;
    };
    // 'emit' returns false to stop.
    Chunker(const Options& o, std::function<bool(const Chunk&)> emit) : o_(o), emit_(std::move(emit)) {}
    // Pages in order. Returns false once stopped.
    bool page(int index, const Layout& layout);
    bool finish();

private:
    Options o_;
    std::function<bool(const Chunk&)> emit_;
    bool stopped_ = false;
    // Open headings, outermost first: their weight (font size, more when bold) and text. Levels are per page,
    // so nesting across pages goes by weight.
    std::vector<std::pair<float, std::string>> heads_;
    Chunk cur_;
    bool open_ = false;
    std::string path() const;
    bool flush();
    bool emitPieces(Chunk c);  // a block longer than maxChars in pieces
};

}  // namespace leyenda
