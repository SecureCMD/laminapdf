// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Font programs: code -> glyph resolution and cached glyph outlines (FreeType for parsing).
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "font/cmap.h"
#include "font/system_fonts.h"
#include "syntax/document.h"

namespace leyenda::cff {
class Budget;
}

namespace leyenda {

// Outline in text space, 1 unit = 1 em (glyph space already divided by unitsPerEm), y up.
struct GlyphOutline {
    std::vector<uint8_t> verbs;  // Verb values
    std::vector<float> pts;      // x,y pairs
    float bbox[4] = {0, 0, 0, 0};
    // For glyphs drawn smaller than a pixel: the outline with each curve as its chord, every subpath closed,
    // gives chordArea, the integral of x dy around it; curveBend is the largest second difference of the
    // control points of its curves (how many pieces flattening makes of them). chordKnown: both are set.
    float chordArea = 0, curveBend = 0;
    bool chordKnown = false;
};

class FontProgram {
public:
    ~FontProgram();
    // Resolves a character code to a glyph slot (outline extracted and cached on first use).
    // pdfWidth (text space units * 1000) is used to stretch substituted glyphs to the PDF metrics.
    uint16_t slotFor(uint32_t code, float pdfWidth);
    static constexpr uint16_t kNoSlot = 65535;  // never a glyph's: its outline is empty
    // Any thread, while other threads add glyphs: a slot's outline never moves or changes once returned.
    const GlyphOutline& outline(uint16_t slot) const {
        static const GlyphOutline empty;
        if (slot >= outlineCount_.load(std::memory_order_acquire)) return empty;
        return blocks_[slot >> kBlockBits].load(std::memory_order_acquire)[slot & (kBlock - 1)];
    }
    bool valid() const { return face_ != nullptr; }
    const std::string& installed() const { return installed_; }  // the installed face drawn with, "" none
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
    // Simple fonts: the glyph name of a code (Encoding, Differences), empty when none.
    const std::string& glyphName(uint32_t code) const {
        static const std::string kNone;
        return !cid_ && code < 256 ? names_[code] : kNone;
    }
    enum Style : uint8_t { kBold = 1, kItalic = 2, kMono = 4, kSerif = 8 };
    uint8_t style() const { return style_; }  // Style bits, from the font descriptor and the font's name
    // Unique among the font programs of the process, never reused: names this one in caches that outlive it.
    uint64_t serial() const { return serial_; }

private:
    friend class FontStore;
    uint32_t gidFor(uint32_t code);
    void extract(uint32_t gid, float sx, float dx, GlyphOutline& out, const float* fitY = nullptr);

    std::shared_ptr<void> lib_;      // FT_Library of the face
    void* face_ = nullptr;           // FT_Face
    void* face2_ = nullptr;          // FT_Face for the glyphs a substitute lacks (glyph ids with kFallbackGid)
    std::shared_ptr<const std::vector<uint8_t>> data2_;
    static constexpr uint32_t kFallbackGid = 0x10000;
    void* faceOf(uint32_t& gid) const;  // the face of a glyph id; clears the fallback bit
    std::shared_ptr<const std::vector<uint8_t>> data_;  // font program bytes (must outlive the face)
    std::shared_ptr<const cff::Budget> cff_;  // an embedded CFF program: the work of each glyph, told before loading
    // The numbers and operators a glyph of an embedded CFF program may run; past them it is not drawn (and has no
    // advance of its own). Real glyphs, subroutines followed, run a few thousand at most; a glyph a hundred
    // thousand empty operations long would take a hundredth of a second to load, for each of thousands.
    static constexpr uint32_t kGlyphRunLimit = 65536;
    bool overRun(const void* face, uint32_t gid) const;
    std::string name_;
    bool cid_ = false, truetype_ = false, symbolic_ = false, substituted_ = false;
    bool standardName_ = false;  // a standard 14 font's name or a common alias: its substitute is not stretched
    std::string installed_;      // drawn with this installed face (PostScript name), "" when not
    int8_t stdWidths_ = -1;      // a substitute or no program at all: the standard metrics behind it (std14Width), -1 none
    bool embeddedDamaged_ = false;
    bool hasDiff_ = false;
    const struct BuiltinEncoding* builtin_ = nullptr;  // ZapfDingbats or Symbol without its program
    bool ucs2_ = false;              // Type0 with a predefined CMap whose codes are UCS-2 / UTF-16 units
    uint8_t coll_ = 0;               // Type0: the Adobe character collection of its CIDs (Collection), 0 none
    std::string names_[256];         // simple fonts: glyph name per code (from Encoding/Differences)
    int baseEnc_ = 0;                // 0 none/builtin, 1 WinAnsi, 2 Standard, 3 MacRoman
    std::vector<uint16_t> cidToGid_; // CIDToGIDMap stream: CIDFontType2, or a CFF program not keyed by CID
    bool mapCids_ = false;           // cidToGid_ applies
    std::shared_ptr<const CMap> enc_;  // Type0: the encoding CMap when embedded (else Identity)
    CMap toUnicode_;
    char32_t uni8_[256] = {};           // simple fonts: Unicode per code without ToUnicode (0 unknown)
    std::unordered_map<uint32_t, char32_t> gidUni_;  // CID fonts without ToUnicode: from the font's cmap
    bool cidUni_ = false;            // CID fonts without ToUnicode or cmap whose CIDToGIDMap is keyed by Unicode
    float ascent_ = 0.8f, descent_ = -0.2f;
    uint8_t style_ = 0;
    const uint64_t serial_ = nextSerial();
    static uint64_t nextSerial() {
        static std::atomic<uint64_t> n{0};
        return n.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    uint32_t gidForCid(uint32_t cid) const;
    std::mutex mu_;
    // code -> slot+1 (0 = unresolved), readable without the lock by any page thread.
    std::unique_ptr<std::atomic<uint32_t>[]> codeSlot_;
    uint32_t codeSlotN_ = 0;
    std::unordered_map<uint64_t, uint16_t> slots_;  // (gid, quantized x-scale and shift) -> slot
    bool vertLoaded_ = false;
    std::unordered_map<uint16_t, uint16_t> vert_;  // substitutes in vertical writing: glyph -> vertical form
    // Outlines in blocks that never move: slots below outlineCount_ are complete. Appended under mu_.
    static constexpr int kBlockBits = 8, kBlock = 1 << kBlockBits;
    std::atomic<GlyphOutline*> blocks_[65536 / kBlock] = {};
    std::unique_ptr<GlyphOutline[]> owned_[65536 / kBlock];
    std::atomic<uint32_t> outlineCount_{0};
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
    // font descriptor's /Flags: a font file name without extension, e.g. "texgyreheros-bold". 'heavy': the
    // descriptor says bold some other way (its weight or its stems).
    // builtin: a Symbol or ZapfDingbats name stands for that font (not for a nonsymbolic font with an encoding).
    static std::string substituteName(const std::string& baseName, int flags, bool heavy = false, bool builtin = true);
    // Whether the substitute font 'name' (from substituteName) can be loaded from the substitute directory.
    bool hasSubstitute(const std::string& name);
    // Installed fonts to try before the substitutes (null: none, the default). Set before the first get().
    void setSystemFonts(std::shared_ptr<SystemFontSource> source) { system_ = std::move(source); }
    bool systemFonts() const { return system_ != nullptr; }
    // The PostScript name of the installed face a non-embedded font is drawn with, "" for none.
    std::string installedFor(const std::string& baseName, int flags);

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
    std::shared_ptr<SystemFontSource> system_;
    void* openInstalled(const SystemFace& f);  // FT_Face of an installed face, null when unusable; under mu_
};

}  // namespace leyenda
