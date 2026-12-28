// Fonts installed on the device, for fonts a document names without embedding them.
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace leyenda {

// One installed face: its file, and the names it answers to.
struct SystemFace {
    std::string path;    // the font file (a collection holds several faces: the one named psName)
    std::string psName;  // PostScript name
    std::string family;  // family name, as the font gives it
    bool bold = false, italic = false;
};

// What a non-embedded font's name asks for: "Arial,BoldItalic", "Arial-BoldMT", "TimesNewRomanPS-ItalicMT".
struct FontQuery {
    std::string psKey;      // the whole name, normalized (normName): matched against PostScript names
    std::string familyKey;  // the name without its style part, normalized: matched against family names
    bool bold = false, italic = false;
};
FontQuery parseFontName(const std::string& baseName, bool bold, bool italic);
// Lower case, letters and digits only: "Times New Roman" and "TimesNewRoman" give the same key.
std::string normName(const std::string& s);

// A source of installed faces. Thread-safe.
class SystemFontSource {
public:
    virtual ~SystemFontSource() = default;
    // Installed faces whose PostScript name has key psKey or whose family has key familyKey.
    virtual std::vector<SystemFace> candidates(const FontQuery& q) = 0;
};

// The face to use for a query among candidates: the PostScript name first, then the family with the same
// weight and slant; null when none matches (no "nearest" font: the bundled substitute is better than a wrong face).
const SystemFace* pickFace(const std::vector<SystemFace>& faces, const FontQuery& q);

// This platform's installed fonts (CoreText, DirectWrite, fontconfig, Android); null where there is none.
std::shared_ptr<SystemFontSource> platformFontSource();
// The fonts in one folder, as if installed (tests, and fonts an app ships beside its substitutes).
std::shared_ptr<SystemFontSource> folderFontSource(std::string dir);

}  // namespace leyenda
