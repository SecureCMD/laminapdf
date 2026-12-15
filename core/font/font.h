// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Font programs: code -> glyph resolution and cached glyph outlines (FreeType for parsing).
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "syntax/document.h"

namespace lamina {

// Outline in text space, 1 unit = 1 em (glyph space already divided by unitsPerEm), y up.
struct GlyphOutline {
    std::vector<uint8_t> verbs;  // Verb values
    std::vector<float> pts;      // x,y pairs
    float bbox[4] = {0, 0, 0, 0};
};

class FontProgram {
public:
    ~FontProgram();
    // Resolves a character code to a glyph slot (outline extracted and cached on first use).
    // pdfWidth (text space units * 1000) is used to stretch substituted glyphs to the PDF metrics.
    uint16_t slotFor(uint32_t code, float pdfWidth);
    // Read-only after interpretation of the pages that use it (no concurrent append and read).
    const GlyphOutline& outline(uint16_t slot) const {
        static const GlyphOutline empty;
        return slot < outlines_.size() ? outlines_[slot] : empty;
    }
    bool valid() const { return face_ != nullptr; }
    bool substituted() const { return substituted_; }
    const std::string& name() const { return name_; }

private:
    friend class FontStore;
    uint32_t gidFor(uint32_t code);
    void extract(uint32_t gid, float sx, GlyphOutline& out);

    void* face_ = nullptr;           // FT_Face
    std::vector<uint8_t> data_;      // font program bytes (must outlive the face)
    std::string name_;
    bool cid_ = false, truetype_ = false, symbolic_ = false, substituted_ = false;
    bool hasDiff_ = false;
    std::string names_[256];         // simple fonts: glyph name per code (from Encoding/Differences)
    int baseEnc_ = 0;                // 0 none/builtin, 1 WinAnsi, 2 Standard, 3 MacRoman
    std::vector<uint16_t> cidToGid_; // CIDFontType2 with a CIDToGIDMap stream
    std::unordered_map<uint32_t, uint32_t> codeToCid_;  // Type0 with an embedded CMap
    bool identityCmap_ = true;
    std::mutex mu_;
    // code -> slot+1 (0 = unresolved), readable without the lock by any page thread.
    std::unique_ptr<std::atomic<uint32_t>[]> codeSlot_;
    uint32_t codeSlotN_ = 0;
    std::unordered_map<uint64_t, uint16_t> slots_;  // (gid, quantized x-scale) -> slot
    std::deque<GlyphOutline> outlines_;
public:
    uint32_t cidFor(uint32_t code) const;  // Type0 only
};

// One per document. Thread-safe.
class FontStore {
public:
    // 'substituteDir': directory of the substitute fonts for non-embedded fonts.
    explicit FontStore(std::string substituteDir = "fonts");
    ~FontStore();
    FontProgram* get(Document& doc, const Dict* fontDict);
    const std::string& substituteDir() const { return substituteDir_; }

private:
    std::string substituteDir_;
    void* lib_ = nullptr;  // FT_Library
    std::mutex mu_;
    std::unordered_map<const Dict*, std::unique_ptr<FontProgram>> fonts_;
    std::unordered_map<std::string, std::shared_ptr<std::vector<uint8_t>>> subst_;
};

}  // namespace lamina
