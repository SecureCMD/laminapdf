// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "text/chunk.h"

#include <algorithm>
#include <cstddef>

namespace leyenda {

namespace {

// The byte length of the UTF-8 sequence starting with b.
size_t seqLen(unsigned char b) { return b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4; }

size_t countChars(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

}  // namespace

std::string Chunker::path() const {
    std::string p;
    for (const auto& h : heads_) {
        if (!p.empty()) p += " > ";
        p += h.second;
    }
    return p;
}

bool Chunker::emitPieces(Chunk c) {
    if (!o_.maxChars || countChars(c.text) <= o_.maxChars) return emit_(c) || (stopped_ = true, false);
    // Cut between words, every maxChars characters at most; every piece refers to the whole block.
    const std::string all = std::move(c.text);
    size_t at = 0;
    bool first = true;
    while (at < all.size()) {
        size_t end = at, chars = 0, lastSpace = std::string::npos;
        while (end < all.size() && chars < o_.maxChars) {
            if (all[end] == ' ') lastSpace = end;
            end += seqLen(static_cast<unsigned char>(all[end]));
            ++chars;
        }
        if (end < all.size() && lastSpace != std::string::npos && lastSpace > at) end = lastSpace;
        end = std::min(end, all.size());
        c.text = all.substr(at, end - at);
        c.continued = c.continued || !first;
        first = false;
        if (!emit_(c)) return stopped_ = true, false;
        at = end;
        while (at < all.size() && all[at] == ' ') ++at;
    }
    return true;
}

bool Chunker::flush() {
    if (!open_) return true;
    open_ = false;
    if (cur_.text.empty()) return true;
    return emitPieces(std::move(cur_));
}

bool Chunker::page(int index, const Layout& lay) {
    if (stopped_) return false;
    const auto& blocks = lay.blocks();
    // A table is one unit, from its first cell to its last.
    std::vector<std::pair<uint32_t, uint32_t>> tableSpan(size_t(lay.tableCount()), {UINT32_MAX, 0});
    for (const LayoutBlock& b : blocks)
        if (b.kind == LayoutBlock::TableCell && b.table >= 0 && b.table < lay.tableCount()) {
            auto& sp = tableSpan[size_t(b.table)];
            sp.first = std::min(sp.first, b.first), sp.second = std::max(sp.second, b.first + b.count);
        }
    std::vector<bool> tableDone(tableSpan.size(), false);
    for (size_t i = 0; i < blocks.size(); ++i) {
        LayoutBlock b = blocks[i];
        if (!o_.headersAndFooters && (b.kind == LayoutBlock::Header || b.kind == LayoutBlock::Footer)) continue;
        std::string t;
        if (b.kind == LayoutBlock::TableCell && b.table >= 0 && b.table < lay.tableCount()) {
            if (tableDone[size_t(b.table)]) continue;
            tableDone[size_t(b.table)] = true;
            t = lay.table(b.table, o_.markdown);
            b.first = tableSpan[size_t(b.table)].first;
            b.count = tableSpan[size_t(b.table)].second - b.first;
        } else {
            t = o_.markdown ? lay.blockMarkdown(i) : lay.text(b.first, b.count);
        }
        if (t.empty()) continue;
        const bool heading = b.kind == LayoutBlock::Heading;
        const float weight = b.size + (b.bold ? 0.25f : 0.f);
        if (heading) {
            while (!heads_.empty() && heads_.back().first <= weight + 0.05f) heads_.pop_back();
        }
        const int level = heading ? int(heads_.size()) + 1 : 0;
        if (!o_.sections) {
            Chunk c;
            c.text = std::move(t);
            c.headings = path();
            c.kind = b.kind;
            c.level = level;
            c.firstPage = c.lastPage = index;
            c.firstChar = b.first;
            c.endChar = b.first + b.count;
            if (!emitPieces(std::move(c))) return false;
            if (heading && heads_.size() < 64) heads_.emplace_back(weight, lay.text(b.first, b.count));
            continue;
        }
        if (heading && !flush()) return false;
        const std::string sep = o_.markdown ? "\n\n" : "\n";
        if (open_ && o_.maxChars && countChars(cur_.text) + sep.size() + countChars(t) > o_.maxChars) {
            const std::string headings = cur_.headings;
            const int curLevel = cur_.level;
            if (!flush()) return false;
            cur_ = Chunk{};
            cur_.headings = headings;
            cur_.level = curLevel;
            cur_.continued = true;
            cur_.firstPage = index;
            cur_.firstChar = b.first;
            open_ = true;
        }
        if (!open_) {
            cur_ = Chunk{};
            cur_.headings = path();
            cur_.level = level;
            cur_.firstPage = index;
            cur_.firstChar = b.first;
            open_ = true;
        }
        if (!cur_.text.empty()) cur_.text += sep;
        cur_.text += t;
        cur_.lastPage = index;
        cur_.endChar = b.first + b.count;
        if (heading && heads_.size() < 64) heads_.emplace_back(weight, lay.text(b.first, b.count));
    }
    return !stopped_;
}

bool Chunker::finish() {
    if (stopped_) return false;
    return flush();
}

}  // namespace leyenda
