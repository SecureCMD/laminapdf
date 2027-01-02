// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Page text: glyphs with Unicode and quads, collected while the page is interpreted, then arranged into
// lines and blocks for extraction, hit testing, selection and search. Lines with right-to-left text hold
// their chars in logical order (see bidi.h).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "displaylist/display_list.h"

namespace leyenda {

// A quadrilateral in page units: bottom-left, bottom-right, top-right, top-left (relative to the text).
struct Quad {
    float p[8];
};

enum TextFlags : uint8_t {
    kTextInvisible = 1,  // render mode 3/7 (an OCR layer, for example)
    kTextSynthetic = 2,  // a space or line break the page did not contain
    // ActualText (ISO 32000-2, 14.9.4): a span's replacement text, recorded where the span begins, and the glyphs
    // drawn in the span, which give it its place and are not read. Both: more of the span's text.
    kTextActual = 4,
    kTextCovered = 8,
};

// Filled by the interpreter. Glyphs land in the display list they were drawn into; a form drawn as an
// instance is recorded once and placed by the instance matrix when the page text is built.
class TextSink {
public:
    struct Glyph {
        Quad q;
        float size;     // font size in page units
        uint32_t u;     // first code point in uni
        uint8_t nu;     // code points (0: unknown)
        uint8_t flags;
        uint16_t ocg;   // optional content index, as in the display list (0: none)
        uint16_t font;  // index into fonts()
        int32_t mcid = -1;  // marked-content id in the page's content (-1: none)
    };
    struct Font {
        std::string name;
        uint8_t style;  // FontProgram::Style bits
    };
    // The index of a font, added on first use ('key' identifies it).
    uint16_t font(const void* key, const std::string& name, uint8_t style);
    const std::vector<Font>& fonts() const { return fonts_; }
    void glyph(uint32_t dl, const Quad& q, float size, const char32_t* u, int nu, uint8_t flags, uint16_t ocg = 0,
               uint16_t font = 0, int32_t mcid = -1);
    // A form's glyphs take the instance's mcid (the ids inside a form are not the page's), and 'flags' (a form
    // drawn inside an ActualText span: kTextCovered).
    void instance(uint32_t dl, uint32_t sub, const Mat& m, uint16_t ocg = 0, int32_t mcid = -1, uint8_t flags = 0);
    // Appends the glyphs 'o' collected in its list 0 (no instances), a piece of the contents drawn in list 'dl',
    // after those of this sink's list 'dl', with o's fonts added here in the order o first used them; 'key' gives the key to add each under.
    // 'o' is kept as it is, not copied.
    template <class KeyOf>
    void appendPiece(uint32_t dl, std::unique_ptr<TextSink> o, KeyOf key) {
        std::vector<uint16_t> fm(o->fonts_.size(), 0);
        std::vector<const void*> keys(o->fonts_.size(), nullptr);
        for (const auto& [k, i] : o->fontIndex_) keys[i] = k;
        for (size_t i = 1; i < o->fonts_.size(); ++i) fm[i] = font(key(keys[i]), o->fonts_[i].name, o->fonts_[i].style);
        appendPiece(dl, std::move(o), std::move(fm));
    }
    // Glyphs of the page in content order, in page space. With 'hidden' (per optional content index - 1),
    // glyphs of hidden content are left out.
    void flatten(std::vector<Glyph>& out, std::vector<char32_t>& uni, const std::vector<uint8_t>* hidden = nullptr) const;
    size_t bytes() const;

private:
    struct Entry {
        uint32_t sub;  // kGlyphs: glyphs [a, a + n); else the instanced list
        uint32_t a, n;
        Mat m;
        uint16_t ocg = 0;  // of an instance
        int32_t mcid = -1;
        uint8_t flags = 0;  // added to the instance's glyphs
    };
    static constexpr uint32_t kGlyphs = UINT32_MAX;
    static constexpr uint32_t kPart = UINT32_MAX - 1;  // the glyphs of parts_[a]
    struct Part {
        std::unique_ptr<TextSink> sink;
        std::vector<uint16_t> fontMap;  // its font indices to this sink's
    };
    std::vector<Part> parts_;
    std::vector<std::vector<Entry>> lists_;
    std::vector<Glyph> glyphs_;
    std::vector<char32_t> uni_;
    std::vector<Font> fonts_{Font{{}, 0}};  // 0: unknown
    std::unordered_map<const void*, uint16_t> fontIndex_;
    void flattenList(uint32_t dl, const Mat& m, int depth, int32_t mcid, uint8_t flags, std::vector<Glyph>& out,
                     std::vector<char32_t>& uni, const std::vector<uint8_t>* hidden,
                     const std::vector<uint16_t>* fontMap = nullptr) const;
    void appendPiece(uint32_t dl, std::unique_ptr<TextSink> o, std::vector<uint16_t> fontMap);
};

struct SearchOptions {
    bool matchCase = false;
    bool diacritics = false;  // false: "e" also finds "é"
    bool wholeWord = false;
};

class TextPage {
public:
    struct Char {
        char32_t u;
        Quad q;
        float size;
        uint32_t line;
        uint8_t flags;
        uint16_t font;  // index into fonts()
        int32_t mcid;   // marked-content id (-1: none)
    };
    enum LineFlags : uint8_t {
        kLineRtl = 1,   // the paragraph runs right to left
        kLineBidi = 2,  // holds right-to-left text: its chars are in logical order, not in their order on the page
    };
    struct Line {
        uint32_t first, count;  // chars, without the break that follows
        uint32_t block;
        uint8_t flags = 0;  // LineFlags
    };
    explicit TextPage(const TextSink& sink, const std::vector<uint8_t>* hidden = nullptr);

    const std::vector<Char>& chars() const { return chars_; }
    const std::vector<Line>& lines() const { return lines_; }
    const std::vector<TextSink::Font>& fonts() const { return fonts_; }
    uint32_t blockCount() const { return blocks_; }
    // Whether most strong characters of block b run right to left.
    bool blockRtl(uint32_t b) const { return b < blockRtl_.size() && blockRtl_[b]; }
    std::string utf8(size_t from, size_t count) const;
    // The char under (x, y), else the nearest within tol page units; -1 when none.
    long hit(double x, double y, double tol) const;
    // The word containing char i: [from, from + count); count 0 when i is not in a word.
    void word(size_t i, size_t& from, size_t& count) const;
    // Quads covering chars [from, from + count): one per line, or one per piece of a line that holds
    // right-to-left text, where a range of chars may cover separate places on the page.
    void selection(size_t from, size_t count, std::vector<Quad>& out) const;
    // Next match at or after char 'start': returns false when none.
    bool search(const std::u32string& query, const SearchOptions& o, size_t start, size_t& matchFrom,
                size_t& matchCount) const;
    // The text around chars [from, from + count) as one line of UTF-8: about 'context' characters on each side,
    // cut at word boundaries and marked with an ellipsis where cut. matchAt and matchLen locate the range in it
    // (bytes).
    std::string snippet(size_t from, size_t count, size_t context, size_t& matchAt, size_t& matchLen) const;
    size_t bytes() const {
        return chars_.capacity() * sizeof(Char) + lines_.capacity() * sizeof(Line) + blockRtl_.capacity();
    }

private:
    std::vector<Char> chars_;
    std::vector<Line> lines_;
    std::vector<TextSink::Font> fonts_;
    std::vector<uint8_t> blockRtl_;  // per block, only on pages with right-to-left text
    uint32_t blocks_ = 0;
};

// Case and diacritic folding used by search (exposed for tests).
char32_t foldCase(char32_t c);
char32_t foldDiacritic(char32_t c);
std::u32string utf8ToUtf32(const char* s, size_t n);
void appendUtf8(std::string& out, char32_t c);

}  // namespace leyenda
