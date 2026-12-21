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

#include "font/cmap.h"
#include "syntax/document.h"

namespace lamina {

// Cached coverage of one glyph for a device 2x2 matrix and a 1/4-px subpixel phase: signed-area sums on a
// small grid (offset x0,y0 from the glyph's integer device origin). Kept as floats so the accumulated
// coverage is bit for bit the same as rasterizing the outline again for aligned phases.
struct GlyphMask {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    std::vector<float> sums;
};

struct GlyphMaskKey {
    uint32_t slot = 0;
    uint32_t m[4] = {0, 0, 0, 0};
    uint8_t phx = 0, phy = 0;
    bool operator==(const GlyphMaskKey& o) const {
        return slot == o.slot && phx == o.phx && phy == o.phy && m[0] == o.m[0] && m[1] == o.m[1] && m[2] == o.m[2] &&
               m[3] == o.m[3];
    }
};

struct GlyphMaskKeyHash {
    size_t operator()(const GlyphMaskKey& k) const noexcept {
        uint64_t h = 0x9e3779b97f4a7c15ull ^ k.slot;
        for (uint32_t x : k.m) {
            h ^= x;
            h *= 0xbf58476d1ce4e5b9ull;
            h ^= h >> 29;
        }
        return size_t(h ^ (uint64_t(k.phx) << 8 | k.phy));
    }
};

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
    // Advance width of a simple font's code in 1/1000 em, from the font program; 0 when unknown.
    float advance(uint32_t code);
    // Type0: splits the next character code off a string by the encoding CMap's codespace (two bytes
    // without one). Simple fonts: one byte.
    size_t nextCode(const uint8_t* p, size_t n, uint32_t& code) const;
    // Unicode of a character code (ToUnicode, then glyph names, then the font's own Unicode cmap); returns the
    // count written to out (up to cap), 0 when unknown. Thread-safe.
    int unicode(uint32_t code, char32_t* out, int cap) const;
    // Ascent and descent in em (from the font descriptor, else defaults).
    float ascent() const { return ascent_; }
    float descent() const { return descent_; }
    bool vertical() const { return enc_ && enc_->vertical(); }
    bool substituted() const { return substituted_; }
    // The font descriptor names an embedded font program that cannot be read.
    bool embeddedDamaged() const { return embeddedDamaged_; }
    const std::string& name() const { return name_; }
    enum Style : uint8_t { kBold = 1, kItalic = 2, kMono = 4, kSerif = 8 };
    uint8_t style() const { return style_; }  // Style bits, from the font descriptor and the font's name
    // Glyph coverage cache: bounded to kGlyphMaskBudget per font (LRU) and dropped by FontStore::trim.
    static constexpr size_t kGlyphMaskBudget = size_t(1) << 20;
    std::shared_ptr<const GlyphMask> findGlyphMask(const GlyphMaskKey& key) const;
    void storeGlyphMask(const GlyphMaskKey& key, std::shared_ptr<GlyphMask> mask) const;
    void trimGlyphMasks() const;

private:
    friend class FontStore;
    uint32_t gidFor(uint32_t code);
    void extract(uint32_t gid, float sx, float dx, GlyphOutline& out);

    std::shared_ptr<void> lib_;      // FT_Library of the face
    void* face_ = nullptr;           // FT_Face
    std::shared_ptr<const std::vector<uint8_t>> data_;  // font program bytes (must outlive the face)
    std::string name_;
    bool cid_ = false, truetype_ = false, symbolic_ = false, substituted_ = false;
    bool embeddedDamaged_ = false;
    bool hasDiff_ = false;
    bool ucs2_ = false;              // Type0 with a predefined CMap whose codes are UCS-2 / UTF-16 units
    uint8_t coll_ = 0;               // Type0: the Adobe character collection of its CIDs (Collection), 0 none
    std::string names_[256];         // simple fonts: glyph name per code (from Encoding/Differences)
    int baseEnc_ = 0;                // 0 none/builtin, 1 WinAnsi, 2 Standard, 3 MacRoman
    std::vector<uint16_t> cidToGid_; // CIDFontType2 with a CIDToGIDMap stream
    std::shared_ptr<const CMap> enc_;  // Type0: the encoding CMap when embedded (else Identity)
    CMap toUnicode_;
    char32_t uni8_[256] = {};           // simple fonts: Unicode per code without ToUnicode (0 unknown)
    std::unordered_map<uint32_t, char32_t> gidUni_;  // CID fonts without ToUnicode: from the font's cmap
    float ascent_ = 0.8f, descent_ = -0.2f;
    uint8_t style_ = 0;
    uint32_t gidForCid(uint32_t cid) const;
    std::mutex mu_;
    // code -> slot+1 (0 = unresolved), readable without the lock by any page thread.
    std::unique_ptr<std::atomic<uint32_t>[]> codeSlot_;
    uint32_t codeSlotN_ = 0;
    std::unordered_map<uint64_t, uint16_t> slots_;  // (gid, quantized x-scale and shift) -> slot
    bool vertLoaded_ = false;
    std::unordered_map<uint16_t, uint16_t> vert_;  // substitutes in vertical writing: glyph -> vertical form
    std::deque<GlyphOutline> outlines_;
    struct GlyphMaskEntry {
        std::shared_ptr<GlyphMask> mask;
        size_t bytes = 0;
        uint64_t stamp = 0;
    };
    mutable std::mutex gmaskMu_;
    mutable std::unordered_map<GlyphMaskKey, GlyphMaskEntry, GlyphMaskKeyHash> gmask_;
    mutable size_t gmaskBytes_ = 0;
    mutable uint64_t gmaskClock_ = 0;
public:
    uint32_t cidFor(uint32_t code) const;  // Type0 only
};

// One per document. Thread-safe.
class FontStore {
public:
    // 'substituteDir': directory of the substitute fonts for non-embedded fonts.
    explicit FontStore(std::string substituteDir = "fonts");
    ~FontStore();
    // The font of a font dictionary; whoever holds it keeps it in memory.
    std::shared_ptr<FontProgram> get(Document& doc, const Dict* fontDict);
    // Fonts nobody else holds are kept up to about kUnusedBytes, least recently used dropped first.
    static constexpr size_t kUnusedBytes = size_t(32) << 20;
    // Drops fonts nobody else holds until those kept take about keepBytes.
    void trim(size_t keepBytes);
    size_t fontCount();
    const std::string& substituteDir() const { return substituteDir_; }
    // The substitute font for a font that is not embedded, by its base name (subset prefix removed) and its
    // font descriptor's /Flags: a font file name without extension, e.g. "LiberationSans-Bold".
    static std::string substituteName(const std::string& baseName, int flags);
    // Whether the substitute font 'name' (from substituteName) can be loaded from the substitute directory.
    bool hasSubstitute(const std::string& name);

private:
    const std::shared_ptr<std::vector<uint8_t>>& substituteData(const std::string& name);  // under mu_
    std::string substituteDir_;
    std::shared_ptr<void> lib_;  // FT_Library, kept until its last font is gone
    std::mutex mu_;
    struct Entry {
        std::shared_ptr<FontProgram> font;
        size_t bytes = 0;
        uint64_t lastUse = 0;
    };
    void trimLocked(size_t keepBytes);  // under mu_
    std::unordered_map<const Dict*, Entry> fonts_;
    size_t bytes_ = 0;  // all fonts kept
    uint64_t clock_ = 0;
    std::unordered_map<std::string, std::shared_ptr<std::vector<uint8_t>>> subst_;
};

}  // namespace lamina
