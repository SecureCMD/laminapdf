// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Font programs through FreeType (parsing only; outlines go into our own pipeline).
#include "font/font.h"
#include "font/cff_budget.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <fstream>
#include <unordered_set>

#include "displaylist/display_list.h"
#include "font/cjk.h"
#include "syntax/filters.h"
#include "syntax/lexer.h"

namespace leyenda {

namespace {

// An embedded font program. A TrueType or OpenType program whose only filter is Flate is inflated only as far as
// its tables reach, with a margin (bytes after them are never read; a program can inflate to far more).
bool decodeFontProgram(Document& doc, const Stream* s, std::vector<uint8_t>& out) {
    std::vector<uint8_t> decrypted;
    const uint8_t* data;
    size_t len;
    if (doc.flateSource(s, decrypted, data, len)) {
        // A first look at the program's start tells its kind: any other program is decoded whole, once.
        constexpr size_t kPeek = 4096, kHead = 65536;
        flateDecode(data, len, out, nullptr, kPeek);
        auto u16 = [&](size_t o) { return size_t(out[o]) << 8 | out[o + 1]; };
        auto u32 = [&](size_t o) { return uint64_t(u16(o)) << 16 | u16(o + 2); };
        const bool sfnt = out.size() >= 12 && (u32(0) == 0x00010000 || u32(0) == 0x74727565 || u32(0) == 0x4F54544F);
        if (out.size() < kPeek) return !out.empty();
        if (!sfnt) {
            out.clear();
            return doc.decode(s, out) && !out.empty();
        }
        out.clear();
        flateDecode(data, len, out, nullptr, kHead);
        if (out.size() < kHead) return !out.empty();
        const size_t tables = u16(4), dir = 12 + 16 * tables;
        if (dir > out.size()) {
            out.clear();
            flateDecode(data, len, out, nullptr, dir);
            if (out.size() < dir) return !out.empty();
        }
        uint64_t end = dir;
        for (size_t t = 0; t < tables; ++t) end = std::max(end, u32(12 + 16 * t + 8) + u32(12 + 16 * t + 12));
        // With a margin (tables whose lengths are written short still read what follows them): only a program
        // far longer than its tables is cut.
        const uint64_t limit = std::min<uint64_t>(std::min<uint64_t>(end, kMaxDecoded) * 2 + (1u << 20), kMaxDecoded);
        if (limit > out.size()) {
            out.clear();
            flateDecode(data, len, out, nullptr, size_t(limit));
        }
        return !out.empty();
    }
    return doc.decode(s, out) && !out.empty();
}

}  // namespace

namespace {

#include "font/glyph_order.inc"
#include "font/std14_widths.inc"

// ---------------------------------------------------------------- encodings
// WinAnsiEncoding glyph names for 0x20..0xFF. Codes it leaves unused show a bullet (ISO 32000-2 Annex D.2).
const char* const kWinAnsi[224] = {
    "space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand", "quotesingle", "parenleft",
    "parenright", "asterisk", "plus", "comma", "hyphen", "period", "slash", "zero", "one", "two", "three", "four",
    "five", "six", "seven", "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "at", "A",
    "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X",
    "Y", "Z", "bracketleft", "backslash", "bracketright", "asciicircum", "underscore", "grave", "a", "b", "c", "d",
    "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z",
    "braceleft", "bar", "braceright", "asciitilde", "bullet",
    // 0x80
    "Euro", "bullet", "quotesinglbase", "florin", "quotedblbase", "ellipsis", "dagger", "daggerdbl", "circumflex",
    "perthousand", "Scaron", "guilsinglleft", "OE", "bullet", "Zcaron", "bullet", "bullet", "quoteleft", "quoteright",
    "quotedblleft", "quotedblright", "bullet", "endash", "emdash", "tilde", "trademark", "scaron", "guilsinglright",
    "oe", "bullet", "zcaron", "Ydieresis",
    // 0xA0
    "space", "exclamdown", "cent", "sterling", "currency", "yen", "brokenbar", "section", "dieresis", "copyright",
    "ordfeminine", "guillemotleft", "logicalnot", "hyphen", "registered", "macron", "degree", "plusminus",
    "twosuperior", "threesuperior", "acute", "mu", "paragraph", "periodcentered", "cedilla", "onesuperior",
    "ordmasculine", "guillemotright", "onequarter", "onehalf", "threequarters", "questiondown",
    // 0xC0
    "Agrave", "Aacute", "Acircumflex", "Atilde", "Adieresis", "Aring", "AE", "Ccedilla", "Egrave", "Eacute",
    "Ecircumflex", "Edieresis", "Igrave", "Iacute", "Icircumflex", "Idieresis", "Eth", "Ntilde", "Ograve", "Oacute",
    "Ocircumflex", "Otilde", "Odieresis", "multiply", "Oslash", "Ugrave", "Uacute", "Ucircumflex", "Udieresis",
    "Yacute", "Thorn", "germandbls", "agrave", "aacute", "acircumflex", "atilde", "adieresis", "aring", "ae",
    "ccedilla", "egrave", "eacute", "ecircumflex", "edieresis", "igrave", "iacute", "icircumflex", "idieresis", "eth",
    "ntilde", "ograve", "oacute", "ocircumflex", "otilde", "odieresis", "divide", "oslash", "ugrave", "uacute",
    "ucircumflex", "udieresis", "yacute", "thorn", "ydieresis"};

// cp1252 code -> Unicode for 0x80..0x9F (0 = undefined); other codes map to themselves.
const uint16_t kCp1252[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                              0x2039, 0x0152, 0, 0x017D, 0, 0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013,
                              0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};

uint32_t winAnsiUnicode(uint32_t code) {
    if (code >= 0x80 && code < 0xA0) return kCp1252[code - 0x80];
    if (code == 0x7F) return 0x2022;
    return code;
}

// MacRomanEncoding glyph names for 0x80..0xFF (0x20..0x7E as WinAnsi).
const char* const kMacRoman[128] = {
    "Adieresis", "Aring", "Ccedilla", "Eacute", "Ntilde", "Odieresis", "Udieresis", "aacute", "agrave",
    "acircumflex", "adieresis", "atilde", "aring", "ccedilla", "eacute", "egrave", "ecircumflex", "edieresis",
    "iacute", "igrave", "icircumflex", "idieresis", "ntilde", "oacute", "ograve", "ocircumflex", "odieresis",
    "otilde", "uacute", "ugrave", "ucircumflex", "udieresis", "dagger", "degree", "cent", "sterling", "section",
    "bullet", "paragraph", "germandbls", "registered", "copyright", "trademark", "acute", "dieresis", "notequal",
    "AE", "Oslash", "infinity", "plusminus", "lessequal", "greaterequal", "yen", "mu", "partialdiff", "summation",
    "product", "pi", "integral", "ordfeminine", "ordmasculine", "Omega", "ae", "oslash", "questiondown",
    "exclamdown", "logicalnot", "radical", "florin", "approxequal", "Delta", "guillemotleft", "guillemotright",
    "ellipsis", "space", "Agrave", "Atilde", "Otilde", "OE", "oe", "endash", "emdash", "quotedblleft",
    "quotedblright", "quoteleft", "quoteright", "divide", "lozenge", "ydieresis", "Ydieresis", "fraction",
    "currency", "guilsinglleft", "guilsinglright", "fi", "fl", "daggerdbl", "periodcentered", "quotesinglbase",
    "quotedblbase", "perthousand", "Acircumflex", "Ecircumflex", "Aacute", "Edieresis", "Egrave", "Iacute",
    "Icircumflex", "Idieresis", "Igrave", "Oacute", "Ocircumflex", "apple", "Ograve", "Uacute", "Ucircumflex",
    "Ugrave", "dotlessi", "circumflex", "tilde", "macron", "breve", "dotaccent", "ring", "cedilla", "hungarumlaut",
    "ogonek", "caron",
};

// StandardEncoding: differences from WinAnsi in 0x20..0x7F, and its own upper half.
const char* standardName(uint32_t c) {
    if (c == 0x27) return "quoteright";
    if (c == 0x60) return "quoteleft";
    if (c >= 0x20 && c < 0x7F) return kWinAnsi[c - 0x20];
    static const std::pair<uint8_t, const char*> hi[] = {
        {0xA1, "exclamdown"}, {0xA2, "cent"}, {0xA3, "sterling"}, {0xA4, "fraction"}, {0xA5, "yen"}, {0xA6, "florin"},
        {0xA7, "section"}, {0xA8, "currency"}, {0xA9, "quotesingle"}, {0xAA, "quotedblleft"}, {0xAB, "guillemotleft"},
        {0xAC, "guilsinglleft"}, {0xAD, "guilsinglright"}, {0xAE, "fi"}, {0xAF, "fl"}, {0xB1, "endash"},
        {0xB2, "dagger"}, {0xB3, "daggerdbl"}, {0xB4, "periodcentered"}, {0xB6, "paragraph"}, {0xB7, "bullet"},
        {0xB8, "quotesinglbase"}, {0xB9, "quotedblbase"}, {0xBA, "quotedblright"}, {0xBB, "guillemotright"},
        {0xBC, "ellipsis"}, {0xBD, "perthousand"}, {0xBF, "questiondown"}, {0xC1, "grave"}, {0xC2, "acute"},
        {0xC3, "circumflex"}, {0xC4, "tilde"}, {0xC5, "macron"}, {0xC6, "breve"}, {0xC7, "dotaccent"},
        {0xC8, "dieresis"}, {0xCA, "ring"}, {0xCB, "cedilla"}, {0xCD, "hungarumlaut"}, {0xCE, "ogonek"},
        {0xCF, "caron"}, {0xD0, "emdash"}, {0xE1, "AE"}, {0xE3, "ordfeminine"}, {0xE8, "Lslash"}, {0xE9, "Oslash"},
        {0xEA, "OE"}, {0xEB, "ordmasculine"}, {0xF1, "ae"}, {0xF5, "dotlessi"}, {0xF8, "lslash"}, {0xF9, "oslash"},
        {0xFA, "oe"}, {0xFB, "germandbls"}};
    for (auto& e : hi)
        if (e.first == c) return e.second;
    return "";
}

const char* baseName(int enc, uint32_t c) {
    if (c < 0x20 || c > 0xFF) return "";
    if (enc == 2) return standardName(c);
    if (enc == 3) return c >= 0x80 ? kMacRoman[c - 0x80] : c == 0x7F ? "" : kWinAnsi[c - 0x20];
    return kWinAnsi[c - 0x20];
}

// ZapfDingbats built-in encoding: glyph names of codes 0x21-0xFE (Adobe), "" unused.
const char* const kDingbatNames[0xFE - 0x20] = {
    "a1", "a2", "a202", "a3", "a4", "a5", "a119", "a118", "a117", "a11", "a12", "a13", "a14", "a15", "a16", "a105",
    "a17", "a18", "a19", "a20", "a21", "a22", "a23", "a24", "a25", "a26", "a27", "a28", "a6", "a7", "a8", "a9", "a10",
    "a29", "a30", "a31", "a32", "a33", "a34", "a35", "a36", "a37", "a38", "a39", "a40", "a41", "a42", "a43", "a44",
    "a45", "a46", "a47", "a48", "a49", "a50", "a51", "a52", "a53", "a54", "a55", "a56", "a57", "a58", "a59", "a60",
    "a61", "a62", "a63", "a64", "a65", "a66", "a67", "a68", "a69", "a70", "a71", "a72", "a73", "a74", "a203", "a75",
    "a204", "a76", "a77", "a78", "a79", "a81", "a82", "a83", "a84", "a97", "a98", "a99", "a100", "", "a89", "a90",
    "a93", "a94", "a91", "a92", "a205", "a85", "a206", "a86", "a87", "a88", "a95", "a96", "", "", "", "", "", "", "",
    "", "", "", "", "", "", "", "", "", "", "", "", "a101", "a102", "a103", "a104", "a106", "a107", "a108", "a112",
    "a111", "a110", "a109", "a120", "a121", "a122", "a123", "a124", "a125", "a126", "a127", "a128", "a129", "a130",
    "a131", "a132", "a133", "a134", "a135", "a136", "a137", "a138", "a139", "a140", "a141", "a142", "a143", "a144",
    "a145", "a146", "a147", "a148", "a149", "a150", "a151", "a152", "a153", "a154", "a155", "a156", "a157", "a158",
    "a159", "a160", "a161", "a163", "a164", "a196", "a165", "a192", "a166", "a167", "a168", "a169", "a170", "a171",
    "a172", "a173", "a162", "a174", "a175", "a176", "a177", "a178", "a179", "a193", "a180", "a199", "a181", "a200",
    "a182", "", "a201", "a183", "a184", "a197", "a185", "a194", "a198", "a186", "a195", "a187", "a188", "a189",
    "a190", "a191",
};

// Their advance widths in 1/1000 em (the font's standard metrics), 0 unused.
const uint16_t kDingbatWidths[0xFE - 0x20] = {
    974, 961, 974, 980, 719, 789, 790, 791, 690, 960, 939, 549, 855, 911, 933, 911, 945, 974, 755, 846, 762, 761, 571,
    677, 763, 760, 759, 754, 494, 552, 537, 577, 692, 786, 788, 788, 790, 793, 794, 816, 823, 789, 841, 823, 833, 816,
    831, 923, 744, 723, 749, 790, 792, 695, 776, 768, 792, 759, 707, 708, 682, 701, 826, 815, 789, 789, 707, 687, 696,
    689, 786, 787, 713, 791, 785, 791, 873, 761, 762, 762, 759, 759, 892, 892, 788, 784, 438, 138, 277, 415, 392, 392,
    668, 668, 0, 390, 390, 317, 317, 276, 276, 509, 509, 410, 410, 234, 234, 334, 334, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 732, 544, 544, 910, 667, 760, 760, 776, 595, 694, 626, 788, 788, 788, 788, 788, 788,
    788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788,
    788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 894, 838, 1016, 458, 748, 924, 748, 918, 927, 928, 928,
    834, 873, 828, 924, 924, 917, 930, 931, 463, 883, 836, 836, 867, 867, 696, 696, 874, 0, 874, 760, 946, 771, 865,
    771, 888, 967, 888, 831, 873, 927, 970, 918,
};

// Unicode of a ZapfDingbats code (the Unicode Dingbats block follows the font's order), 0 unused.
char32_t dingbatUnicode(uint32_t c) {
    if (c == 0x20) return 0x20;
    if (c >= 0x21 && c <= 0x7E) {
        switch (c) {
            case 0x25: return 0x260E; case 0x2A: return 0x261B; case 0x2B: return 0x261E; case 0x48: return 0x2605;
            case 0x6C: return 0x25CF; case 0x6E: return 0x25A0; case 0x73: return 0x25B2; case 0x74: return 0x25BC;
            case 0x75: return 0x25C6; case 0x77: return 0x25D7;
        }
        return 0x26E0 + c;
    }
    if (c >= 0x80 && c <= 0x8D) return 0x2768 + (c - 0x80);
    if (c < 0xA1 || c > 0xFE || c == 0xF0) return 0;
    switch (c) {
        case 0xA8: return 0x2663; case 0xA9: return 0x2666; case 0xAA: return 0x2665; case 0xAB: return 0x2660;
        case 0xD5: return 0x2192; case 0xD6: return 0x2194; case 0xD7: return 0x2195;
    }
    if (c >= 0xAC && c <= 0xB5) return 0x2460 + (c - 0xAC);
    return 0x26C0 + c;
}

// Symbol built-in encoding: glyph names of codes 0x21-0xFE (Adobe), "" unused; their Unicode (0 none: the
// Apple logo) and advance widths in 1/1000 em (the font's standard metrics).
const char* const kSymbolNames[0xFE - 0x20] = {
    "exclam", "universal", "numbersign", "existential", "percent", "ampersand", "suchthat", "parenleft", "parenright",
    "asteriskmath", "plus", "comma", "minus", "period", "slash", "zero", "one", "two", "three", "four", "five", "six",
    "seven", "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "congruent", "Alpha",
    "Beta", "Chi", "Delta", "Epsilon", "Phi", "Gamma", "Eta", "Iota", "theta1", "Kappa", "Lambda", "Mu", "Nu",
    "Omicron", "Pi", "Theta", "Rho", "Sigma", "Tau", "Upsilon", "sigma1", "Omega", "Xi", "Psi", "Zeta", "bracketleft",
    "therefore", "bracketright", "perpendicular", "underscore", "radicalex", "alpha", "beta", "chi", "delta",
    "epsilon", "phi", "gamma", "eta", "iota", "phi1", "kappa", "lambda", "mu", "nu", "omicron", "pi", "theta", "rho",
    "sigma", "tau", "upsilon", "omega1", "omega", "xi", "psi", "zeta", "braceleft", "bar", "braceright", "similar",
    "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "", "",
    "", "", "", "", "", "Euro", "Upsilon1", "minute", "lessequal", "fraction", "infinity", "florin", "club",
    "diamond", "heart", "spade", "arrowboth", "arrowleft", "arrowup", "arrowright", "arrowdown", "degree",
    "plusminus", "second", "greaterequal", "multiply", "proportional", "partialdiff", "bullet", "divide", "notequal",
    "equivalence", "approxequal", "ellipsis", "arrowvertex", "arrowhorizex", "carriagereturn", "aleph", "Ifraktur",
    "Rfraktur", "weierstrass", "circlemultiply", "circleplus", "emptyset", "intersection", "union", "propersuperset",
    "reflexsuperset", "notsubset", "propersubset", "reflexsubset", "element", "notelement", "angle", "gradient",
    "registerserif", "copyrightserif", "trademarkserif", "product", "radical", "dotmath", "logicalnot", "logicaland",
    "logicalor", "arrowdblboth", "arrowdblleft", "arrowdblup", "arrowdblright", "arrowdbldown", "lozenge",
    "angleleft", "registersans", "copyrightsans", "trademarksans", "summation", "parenlefttp", "parenleftex",
    "parenleftbt", "bracketlefttp", "bracketleftex", "bracketleftbt", "bracelefttp", "braceleftmid", "braceleftbt",
    "braceex", "apple", "angleright", "integral", "integraltp", "integralex", "integralbt", "parenrighttp",
    "parenrightex", "parenrightbt", "bracketrighttp", "bracketrightex", "bracketrightbt", "bracerighttp",
    "bracerightmid", "bracerightbt",
};
const uint16_t kSymbolUnicode[0xFE - 0x20] = {
    0x0021, 0x2200, 0x0023, 0x2203, 0x0025, 0x0026, 0x220D, 0x0028, 0x0029, 0x2217, 0x002B, 0x002C, 0x2212, 0x002E,
    0x002F, 0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037, 0x0038, 0x0039, 0x003A, 0x003B, 0x003C,
    0x003D, 0x003E, 0x003F, 0x2245, 0x0391, 0x0392, 0x03A7, 0x0394, 0x0395, 0x03A6, 0x0393, 0x0397, 0x0399, 0x03D1,
    0x039A, 0x039B, 0x039C, 0x039D, 0x039F, 0x03A0, 0x0398, 0x03A1, 0x03A3, 0x03A4, 0x03A5, 0x03C2, 0x03A9, 0x039E,
    0x03A8, 0x0396, 0x005B, 0x2234, 0x005D, 0x22A5, 0x005F, 0xF8E5, 0x03B1, 0x03B2, 0x03C7, 0x03B4, 0x03B5, 0x03C6,
    0x03B3, 0x03B7, 0x03B9, 0x03D5, 0x03BA, 0x03BB, 0x03BC, 0x03BD, 0x03BF, 0x03C0, 0x03B8, 0x03C1, 0x03C3, 0x03C4,
    0x03C5, 0x03D6, 0x03C9, 0x03BE, 0x03C8, 0x03B6, 0x007B, 0x007C, 0x007D, 0x223C, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x20AC, 0x03D2, 0x2032, 0x2264, 0x2044, 0x221E, 0x0192, 0x2663, 0x2666, 0x2665, 0x2660, 0x2194, 0x2190,
    0x2191, 0x2192, 0x2193, 0x00B0, 0x00B1, 0x2033, 0x2265, 0x00D7, 0x221D, 0x2202, 0x2022, 0x00F7, 0x2260, 0x2261,
    0x2248, 0x2026, 0x23D0, 0x23AF, 0x21B5, 0x2135, 0x2111, 0x211C, 0x2118, 0x2297, 0x2295, 0x2205, 0x2229, 0x222A,
    0x2283, 0x2287, 0x2284, 0x2282, 0x2286, 0x2208, 0x2209, 0x2220, 0x2207, 0x00AE, 0x00A9, 0x2122, 0x220F, 0x221A,
    0x22C5, 0x00AC, 0x2227, 0x2228, 0x21D4, 0x21D0, 0x21D1, 0x21D2, 0x21D3, 0x25CA, 0x27E8, 0x00AE, 0x00A9, 0x2122,
    0x2211, 0x239B, 0x239C, 0x239D, 0x23A1, 0x23A2, 0x23A3, 0x23A7, 0x23A8, 0x23A9, 0x23AA, 0x0000, 0x27E9, 0x222B,
    0x2320, 0x23AE, 0x2321, 0x239E, 0x239F, 0x23A0, 0x23A4, 0x23A5, 0x23A6, 0x23AB, 0x23AC, 0x23AD,
};
const uint16_t kSymbolWidths[0xFE - 0x20] = {
    333, 713, 500, 549, 833, 778, 439, 333, 333, 500, 549, 250, 549, 250, 278, 500, 500, 500, 500, 500, 500, 500, 500,
    500, 500, 278, 278, 549, 549, 549, 444, 549, 722, 667, 722, 612, 611, 763, 603, 722, 333, 631, 722, 686, 889, 722,
    722, 768, 741, 556, 592, 611, 690, 439, 768, 645, 795, 611, 333, 863, 333, 658, 500, 500, 631, 549, 549, 494, 439,
    521, 411, 603, 329, 603, 549, 549, 576, 521, 549, 549, 521, 549, 603, 439, 576, 713, 686, 493, 686, 494, 480, 200,
    480, 549, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 744,
    620, 247, 549, 167, 713, 500, 753, 753, 753, 753, 1042, 987, 603, 987, 603, 400, 549, 411, 549, 549, 713, 494,
    460, 549, 549, 549, 549, 1000, 603, 1000, 658, 823, 686, 795, 987, 768, 768, 823, 768, 768, 713, 713, 713, 713,
    713, 713, 713, 768, 713, 790, 790, 890, 823, 549, 250, 713, 603, 603, 1042, 987, 603, 987, 603, 494, 329, 790,
    790, 786, 713, 384, 384, 384, 384, 384, 384, 494, 494, 494, 494, 790, 329, 274, 686, 686, 686, 384, 384, 384, 384,
    384, 384, 494, 494, 494,
};

// The vertical extents of the Symbol font's bracket, integral and arrow pieces (codes, then bottom and top in
// 1/1000 em, from its standard metrics): a substitute's pieces are fitted to them, so that stacked they join.
const int16_t kSymbolPieces[][3] = {
    {0xBD, -120, 1010}, {0xE6, -293, 926}, {0xE7, -79, 925}, {0xE8, -293, 926}, {0xE9, -80, 926}, {0xEA, -85, 925},
    {0xEB, -80, 926}, {0xEC, -75, 926}, {0xED, -85, 935}, {0xEE, -70, 926}, {0xEF, -79, 925}, {0xF3, -83, 922},
    {0xF4, -88, 975}, {0xF5, -81, 921}, {0xF6, -293, 926}, {0xF7, -70, 935}, {0xF8, -293, 926}, {0xF9, -80, 926},
    {0xFA, -85, 925}, {0xFB, -80, 926}, {0xFC, -75, 926}, {0xFD, -85, 935}, {0xFE, -70, 926}};

char32_t symbolUnicode(uint32_t c) {
    return c == 0x20 ? 0x20 : c > 0x20 && c < 0xFF ? kSymbolUnicode[c - 0x21] : 0;
}

// Other code points fonts give a character: the Symbol font's angle brackets, and its arrow and radical
// extenders (a horizontal line at the arrows' height, a bar at the radical's top).
char32_t altUnicode(char32_t u, int i) {
    static const char32_t alt[][3] = {{0x27E8, 0x2329, 0x3008}, {0x27E9, 0x232A, 0x3009}, {0x23AF, 0x2500, 0},
                                      {0xF8E5, 0x203E, 0}};
    for (auto& a : alt)
        if (a[0] == u && i < 2) return a[i + 1];
    return 0;
}

// Glyph name -> Unicode (subset of the Adobe Glyph List sufficient for Latin text).
uint32_t nameToUnicode(const std::string& n) {
    static const std::unordered_map<std::string, uint32_t> table = [] {
        std::unordered_map<std::string, uint32_t> t;
        for (uint32_t c = 0x20; c <= 0xFF; ++c)
            if (*kWinAnsi[c - 0x20] && c != 0xA0 && c != 0xAD) t.emplace(kWinAnsi[c - 0x20], winAnsiUnicode(c));
        const std::pair<const char*, uint32_t> extra[] = {
            {"fraction", 0x2044}, {"ff", 0xFB00}, {"fi", 0xFB01}, {"fl", 0xFB02}, {"ffi", 0xFB03}, {"ffl", 0xFB04},
            {"Lslash", 0x141}, {"lslash", 0x142},
            {"dotlessi", 0x131}, {"breve", 0x2D8}, {"dotaccent", 0x2D9}, {"ring", 0x2DA}, {"hungarumlaut", 0x2DD},
            {"ogonek", 0x2DB}, {"caron", 0x2C7}, {"minus", 0x2212}, {"nbspace", 0xA0}, {"sfthyphen", 0xAD},
            {"Delta", 0x394}, {"Omega", 0x3A9}, {"mu1", 0xB5}, {"micro", 0xB5}, {"pi", 0x3C0}, {"approxequal", 0x2248},
            {"lessequal", 0x2264}, {"greaterequal", 0x2265}, {"notequal", 0x2260}, {"infinity", 0x221E},
            {"radical", 0x221A}, {"summation", 0x2211}, {"partialdiff", 0x2202}, {"degree", 0xB0}, {"diameter", 0x2300},
            {"product", 0x220F}, {"integral", 0x222B}, {"lozenge", 0x25CA}, {"apple", 0xF8FF}};
        for (auto& e : extra) t.emplace(e.first, e.second);
        // Latin Extended-A, U+0100 to U+017F in order, and the older names some writers still use.
        static const char* const kExtA[128] = {
            "Amacron", "amacron", "Abreve", "abreve", "Aogonek", "aogonek", "Cacute", "cacute", "Ccircumflex",
            "ccircumflex", "Cdotaccent", "cdotaccent", "Ccaron", "ccaron", "Dcaron", "dcaron", "Dcroat", "dcroat",
            "Emacron", "emacron", "Ebreve", "ebreve", "Edotaccent", "edotaccent", "Eogonek", "eogonek", "Ecaron",
            "ecaron", "Gcircumflex", "gcircumflex", "Gbreve", "gbreve", "Gdotaccent", "gdotaccent", "Gcommaaccent",
            "gcommaaccent", "Hcircumflex", "hcircumflex", "Hbar", "hbar", "Itilde", "itilde", "Imacron", "imacron",
            "Ibreve", "ibreve", "Iogonek", "iogonek", "Idotaccent", "dotlessi", "IJ", "ij", "Jcircumflex",
            "jcircumflex", "Kcommaaccent", "kcommaaccent", "kgreenlandic", "Lacute", "lacute", "Lcommaaccent",
            "lcommaaccent", "Lcaron", "lcaron", "Ldot", "ldot", "Lslash", "lslash", "Nacute", "nacute",
            "Ncommaaccent", "ncommaaccent", "Ncaron", "ncaron", "napostrophe", "Eng", "eng", "Omacron", "omacron",
            "Obreve", "obreve", "Ohungarumlaut", "ohungarumlaut", "OE", "oe", "Racute", "racute", "Rcommaaccent",
            "rcommaaccent", "Rcaron", "rcaron", "Sacute", "sacute", "Scircumflex", "scircumflex", "Scedilla",
            "scedilla", "Scaron", "scaron", "Tcommaaccent", "tcommaaccent", "Tcaron", "tcaron", "Tbar", "tbar",
            "Utilde", "utilde", "Umacron", "umacron", "Ubreve", "ubreve", "Uring", "uring", "Uhungarumlaut",
            "uhungarumlaut", "Uogonek", "uogonek", "Wcircumflex", "wcircumflex", "Ycircumflex", "ycircumflex",
            "Ydieresis", "Zacute", "zacute", "Zdotaccent", "zdotaccent", "Zcaron", "zcaron", "longs"};
        for (uint32_t i = 0; i < 128; ++i) t.emplace(kExtA[i], 0x100 + i);
        const std::pair<const char*, uint32_t> older[] = {
            {"Cdot", 0x10A},      {"cdot", 0x10B},      {"Dslash", 0x110},    {"dmacron", 0x111},
            {"Edot", 0x116},      {"edot", 0x117},      {"Gdot", 0x120},      {"gdot", 0x121},
            {"Gcedilla", 0x122},  {"gcedilla", 0x123},  {"Kcedilla", 0x136},  {"kcedilla", 0x137},
            {"Lcedilla", 0x13B},  {"lcedilla", 0x13C},  {"Ldotaccent", 0x13F}, {"ldotaccent", 0x140},
            {"Ncedilla", 0x145},  {"ncedilla", 0x146},  {"Odblacute", 0x150}, {"odblacute", 0x151},
            {"Rcedilla", 0x156},  {"rcedilla", 0x157},  {"Tcedilla", 0x162},  {"tcedilla", 0x163},
            {"Udblacute", 0x170}, {"udblacute", 0x171}, {"Zdot", 0x17B},      {"zdot", 0x17C}};
        for (auto& e : older) t.emplace(e.first, e.second);
        // Cyrillic as the Adobe Glyph List names it (afii100xx; the names Windows code page 1251 fonts carry).
        static const uint16_t kAfiiUpper[33] = {0x410, 0x411, 0x412, 0x413, 0x414, 0x415, 0x401, 0x416, 0x417,
                                                0x418, 0x419, 0x41A, 0x41B, 0x41C, 0x41D, 0x41E, 0x41F, 0x420,
                                                0x421, 0x422, 0x423, 0x424, 0x425, 0x426, 0x427, 0x428, 0x429,
                                                0x42A, 0x42B, 0x42C, 0x42D, 0x42E, 0x42F};
        static const uint16_t kAfiiOther[13] = {0x490, 0x402, 0x403, 0x404, 0x405, 0x406, 0x407,
                                                0x408, 0x409, 0x40A, 0x40B, 0x40C, 0x40E};
        for (int i = 0; i < 33; ++i) {
            t.emplace("afii" + std::to_string(10017 + i), kAfiiUpper[i]);  // afii10017..10049
            t.emplace("afii" + std::to_string(10065 + i), kAfiiUpper[i] + (i == 6 ? 0x50 : 0x20));  // ..10097
        }
        for (int i = 0; i < 13; ++i) {
            t.emplace("afii" + std::to_string(10050 + i), kAfiiOther[i]);  // afii10050..10062
            t.emplace("afii" + std::to_string(10098 + i), kAfiiOther[i] + (i == 0 ? 1 : 0x50));  // ..10110
        }
        const std::pair<const char*, uint32_t> afii[] = {{"afii10145", 0x40F}, {"afii10193", 0x45F},
                                                         {"afii10146", 0x462}, {"afii10194", 0x463},
                                                         {"afii10147", 0x472}, {"afii10195", 0x473},
                                                         {"afii10148", 0x474}, {"afii10196", 0x475},
                                                         {"afii61352", 0x2116}};
        for (auto& e : afii) t.emplace(e.first, e.second);
        // Greek letters (code page 1253 fonts).
        static const char* const kGreek[25] = {"Alpha", "Beta", "Gamma", "Delta", "Epsilon", "Zeta", "Eta",
                                               "Theta", "Iota", "Kappa", "Lambda", "Mu", "Nu", "Xi", "Omicron",
                                               "Pi", "Rho", nullptr, "Sigma", "Tau", "Upsilon", "Phi", "Chi",
                                               "Psi", "Omega"};
        for (int i = 0; i < 25; ++i)
            if (kGreek[i]) {
                std::string lower = kGreek[i];
                lower[0] = char(tolower(uint8_t(lower[0])));
                t.emplace(kGreek[i], 0x391 + i);
                t.emplace(lower, 0x3B1 + i);
            }
        t.emplace("sigma1", 0x3C2);
        return t;
    }();
    auto it = table.find(n);
    if (it != table.end()) return it->second;
    if (n.size() == 7 && n.compare(0, 3, "uni") == 0) return uint32_t(strtoul(n.c_str() + 3, nullptr, 16));
    if (n.size() >= 5 && n.size() <= 7 && n[0] == 'u') return uint32_t(strtoul(n.c_str() + 1, nullptr, 16));
    return 0;
}

// Glyph names some producers use for plain codes: one to three letters and the code in decimal ("MT111",
// "C65"), or "g"/"G" and two hex digits. Only for text, never for glyph selection.
uint32_t codeNameToUnicode(const std::string& n) {
    size_t i = 0;
    while (i < n.size() && i < 3 && isalpha(uint8_t(n[i]))) ++i;
    if (i == 0 || n.size() - i < 2 || n.size() - i > 3) return 0;
    for (size_t k = i; k < n.size(); ++k)
        if (!isxdigit(uint8_t(n[k]))) return 0;
    bool hex = i == 1 && (n[0] == 'g' || n[0] == 'G') && n.size() == 3;
    if (!hex)
        for (size_t k = i; k < n.size(); ++k)
            if (!isdigit(uint8_t(n[k]))) return 0;
    uint32_t v = uint32_t(strtoul(n.c_str() + i, nullptr, hex ? 16 : 10));
    if (v < 0x20 || v > 0xFF) return 0;
    return winAnsiUnicode(v);
}

// The standard 14 fonts and the names commonly used for them: their substitutes have their metrics.
bool standardFontName(std::string_view n) {
    static constexpr std::string_view kNames[] = {
        "Courier", "Courier-Bold", "Courier-Oblique", "Courier-BoldOblique", "Courier,Bold", "Courier,Italic",
        "Courier,BoldItalic", "CourierNew", "CourierNewPS", "CourierNewPSMT", "CourierNew,Bold", "CourierNew-Bold",
        "CourierNewPS-BoldMT", "CourierNew,Italic", "CourierNew-Italic", "CourierNewPS-ItalicMT",
        "CourierNew,BoldItalic", "CourierNew-BoldItalic", "CourierNewPS-BoldItalicMT", "Helvetica", "Helvetica-Bold",
        "Helvetica-Oblique", "Helvetica-BoldOblique", "Helvetica,Bold", "Helvetica,Italic", "Helvetica,BoldItalic",
        "Helvetica-Italic", "Helvetica-BoldItalic", "Arial", "ArialMT", "Arial,Bold", "Arial-Bold", "Arial-BoldMT",
        "Arial,Italic", "Arial-Italic", "Arial-ItalicMT", "Arial,BoldItalic", "Arial-BoldItalic",
        "Arial-BoldItalicMT", "Times-Roman", "Times-Bold", "Times-Italic", "Times-BoldItalic", "Times", "Times,Bold",
        "Times,Italic", "Times,BoldItalic", "TimesNewRoman", "TimesNewRomanPS", "TimesNewRomanPSMT",
        "TimesNewRoman,Bold", "TimesNewRoman-Bold", "TimesNewRomanPS-Bold", "TimesNewRomanPS-BoldMT",
        "TimesNewRoman,Italic", "TimesNewRoman-Italic", "TimesNewRomanPS-Italic", "TimesNewRomanPS-ItalicMT",
        "TimesNewRoman,BoldItalic", "TimesNewRoman-BoldItalic", "TimesNewRomanPS-BoldItalic",
        "TimesNewRomanPS-BoldItalicMT", "Symbol", "Symbol,Bold", "Symbol,Italic", "Symbol,BoldItalic", "ZapfDingbats"};
    for (std::string_view k : kNames)
        if (n == k) return true;
    return false;
}

std::string stripSubset(std::string_view n) {
    if (n.size() > 7 && n[6] == '+') n.remove_prefix(7);
    return std::string(n);
}

// ---------------------------------------------------------------- outline extraction
struct Decomp {
    GlyphOutline* o;
    float s, sx;  // 1/unitsPerEm, horizontal stretch
    float dx = 0;  // em, added after the stretch
    float sy = 1, dy = 0;  // vertical scale, and em added after it
    float cx = 0, cy = 0;
    bool open = false;
    void pt(float x, float y) { o->pts.push_back(x * s * sx + dx); o->pts.push_back(y * s * sy + dy); }
};

int moveTo(const FT_Vector* p, void* u) {
    auto* d = static_cast<Decomp*>(u);
    if (d->open) d->o->verbs.push_back(uint8_t(Verb::Close));
    d->o->verbs.push_back(uint8_t(Verb::Move));
    d->pt(float(p->x), float(p->y));
    d->cx = float(p->x); d->cy = float(p->y);
    d->open = true;
    return 0;
}
int lineTo(const FT_Vector* p, void* u) {
    auto* d = static_cast<Decomp*>(u);
    d->o->verbs.push_back(uint8_t(Verb::Line));
    d->pt(float(p->x), float(p->y));
    d->cx = float(p->x); d->cy = float(p->y);
    return 0;
}
int conicTo(const FT_Vector* c, const FT_Vector* p, void* u) {
    auto* d = static_cast<Decomp*>(u);
    float x0 = d->cx, y0 = d->cy, qx = float(c->x), qy = float(c->y), x3 = float(p->x), y3 = float(p->y);
    d->o->verbs.push_back(uint8_t(Verb::Cubic));
    d->pt(x0 + 2.f / 3.f * (qx - x0), y0 + 2.f / 3.f * (qy - y0));
    d->pt(x3 + 2.f / 3.f * (qx - x3), y3 + 2.f / 3.f * (qy - y3));
    d->pt(x3, y3);
    d->cx = x3; d->cy = y3;
    return 0;
}
int cubicTo(const FT_Vector* c1, const FT_Vector* c2, const FT_Vector* p, void* u) {
    auto* d = static_cast<Decomp*>(u);
    d->o->verbs.push_back(uint8_t(Verb::Cubic));
    d->pt(float(c1->x), float(c1->y));
    d->pt(float(c2->x), float(c2->y));
    d->pt(float(p->x), float(p->y));
    d->cx = float(p->x); d->cy = float(p->y);
    return 0;
}

}  // namespace

// A standard font whose own encoding is not Latin, drawn without its program from fonts with its characters.
struct BuiltinEncoding {
    const char* const* names;     // glyph names of codes 0x21-0xFE, "" unused
    const uint16_t* widths;       // standard advance widths of codes 0x21-0xFE
    uint16_t spaceWidth;
    char32_t (*unicode)(uint32_t code);
    const char* font;             // substitute, and the one for what it lacks
    const char* fallback;
    const int16_t (*pieces)[3] = nullptr;  // codes whose glyphs fit a vertical extent: code, bottom, top
    int pieceCount = 0;
    // The code of one of its glyph names, 0 when it is not one.
    uint32_t code(const std::string& n) const {
        if (n.empty()) return 0;
        for (uint32_t c = 0x21; c < 0xFF; ++c)
            if (n == names[c - 0x21]) return c;
        return 0;
    }
    char32_t nameUnicode(const std::string& n) const {
        const uint32_t c = code(n);
        return c ? unicode(c) : 0;
    }
    // The vertical extent of a piece's glyph ([bottom, top] in em), or null when the code is not a piece.
    const int16_t* piece(uint32_t c) const {
        for (int i = 0; i < pieceCount; ++i)
            if (uint32_t(pieces[i][0]) == c) return pieces[i];
        return nullptr;
    }
};

namespace {
// The standard advance of a glyph name in one of the Latin standard fonts: tables 0-5 of kStd14Widths
// (Helvetica, Helvetica-Bold, Times-Roman, Times-Bold, Times-Italic, Times-BoldItalic), 6 Courier, 7 and 8
// Helvetica-Narrow and its bold (Helvetica's widths at 82 %); 0 unknown.
float std14Width(int font, const std::string& name) {
    if (name.empty()) return 0;
    const char* const* end = kStd14Names + std::size(kStd14Names);
    const char* const* it =
        std::lower_bound(kStd14Names, end, name, [](const char* a, const std::string& b) { return a < std::string_view(b); });
    if (it == end || name != *it) return 0;
    if (font == 6) return 600.f;
    if (font >= 7) return std::round(float(kStd14Widths[font - 7][it - kStd14Names]) * 0.82f);
    return float(kStd14Widths[font][it - kStd14Names]);
}

// The standard metrics for a substitute's name (as substituteName gives it), -1 for none.
int std14For(const std::string& sub) {
    auto is = [&](const char* p) { return sub.rfind(p, 0) == 0; };
    const bool bold = sub.find("bold") != std::string::npos || sub.find("Bold") != std::string::npos;
    const bool italic = sub.find("italic") != std::string::npos || sub.find("Italic") != std::string::npos;
    if (is("LiberationMono")) return 6;
    if (is("texgyreheroscn")) return bold ? 8 : 7;
    if (is("texgyreheros") || is("LiberationSans")) return bold ? 1 : 0;
    if (is("texgyretermes") || is("LiberationSerif")) return bold ? (italic ? 5 : 3) : (italic ? 4 : 2);
    return -1;
}

const BuiltinEncoding kDingbats{kDingbatNames, kDingbatWidths, 278, dingbatUnicode, "D050000L",
                                "NotoSansSymbols2-Regular"};
const BuiltinEncoding kSymbol{kSymbolNames, kSymbolWidths, 250, symbolUnicode, "LiberationSerif-Regular",
                              "texgyretermes-math", kSymbolPieces, int(std::size(kSymbolPieces))};

// The standard font a font name stands for, when its encoding is its own.
const BuiltinEncoding* builtinFor(const std::string& name) {
    std::string low = name;
    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
    if (low.find("dingbats") != std::string::npos) return &kDingbats;
    if (low.find("symbol") != std::string::npos) return &kSymbol;
    return nullptr;
}

// What to ask the installed fonts for a name that stands for Symbol or ZapfDingbats; nothing for a font that only has
// the word in its name ("ITC Symbol", "Segoe UI Symbol"). They come in one style.
FontQuery builtinQuery(const BuiltinEncoding* b, const std::string& name) {
    FontQuery q = parseFontName(name, false, false);
    const std::string key = b == &kSymbol ? "symbol" : "zapfdingbats";
    if (q.familyKey != key && (b == &kSymbol || q.familyKey != "itc" + key)) return {};
    q.familyKey = key;
    q.psKey = b == &kSymbol ? key : "zapfdingbatsitc";  // as the face itself gives it: settled by its file alone
    return q;
}

// Whether a face is that font: it has the standard glyph names.
bool isBuiltin(const BuiltinEncoding* b, FT_Face f) {
    return FT_HAS_GLYPH_NAMES(f) && FT_Get_Name_Index(f, b == &kSymbol ? "universal" : "a1") != 0;
}
}  // namespace

// ---------------------------------------------------------------- FontProgram
FontProgram::~FontProgram() {
    if (face_) FT_Done_Face(FT_Face(face_));
    if (face2_) FT_Done_Face(FT_Face(face2_));
}

void* FontProgram::faceOf(uint32_t& gid) const {
    if (!(gid & kFallbackGid)) return face_;
    gid &= ~kFallbackGid;
    return face2_;
}

uint32_t FontProgram::cidFor(uint32_t code) const {
    if (!enc_) return code;
    bool found = false;
    const uint32_t cid = enc_->hasCid() ? enc_->cid(code, &found) : code;
    if (found) return cid;
    // bfchar / bfrange in an encoding CMap (ToUnicode syntax, but writers use it there): its two-byte
    // destination is the CID, as other readers take it.
    char32_t u[2];
    if (enc_->hasUnicode() && enc_->unicode(code, u, 2) == 1 && u[0] <= 0xffff) return uint32_t(u[0]);
    return cid;
}

uint32_t FontProgram::gidForCid(uint32_t cid) const {
    if (mapCids_) return cid < cidToGid_.size() ? cidToGid_[cid] : 0;
    return cid;
}

std::unordered_map<uint16_t, uint16_t> verticalForms(FT_Face f);

size_t FontProgram::nextCode(const uint8_t* p, size_t n, uint32_t& code) const {
    if (!cid_ && !enc_) {
        if (!n) return 0;
        code = p[0];
        return 1;
    }
    if (enc_) return enc_->next(p, n, code);
    static const CMap identity = CMap::identity();
    return identity.next(p, n, code);
}

int FontProgram::unicode(uint32_t code, char32_t* out, int cap) const {
    if (cap <= 0) return 0;
    if (int k = toUnicode_.unicode(code, out, cap)) return k;
    if (cid_ && coll_)
        if (char32_t u = cidUnicode(Collection(coll_), cidFor(code))) {
            out[0] = u;
            return 1;
        }
    if (!cid_) {
        if (code < 256 && uni8_[code]) {
            out[0] = uni8_[code];
            return 1;
        }
        return 0;
    }
    if (ucs2_ && code >= 0x20 && !(code >= 0xD800 && code < 0xE000)) {
        out[0] = char32_t(code);
        return 1;
    }
    if (!gidUni_.empty()) {
        auto it = gidUni_.find(gidForCid(cidFor(code)));
        if (it != gidUni_.end()) {
            out[0] = it->second;
            return 1;
        }
    }
    if (cidUni_) {
        const uint32_t cid = cidFor(code);
        if (cid >= 0x20 && !(cid >= 0xD800 && cid < 0xE000)) {
            out[0] = char32_t(cid);
            return 1;
        }
    }
    return 0;
}

// A glyph name as a font program spells it: an encoding's names keep '#' and irregular bytes as #xx, as name
// objects are compared (7.3.5).
static std::string programGlyphName(std::string_view n) {
    std::string out;
    out.reserve(n.size());
    for (size_t i = 0; i < n.size(); ++i) {
        int hi, lo;
        if (n[i] == '#' && i + 2 < n.size() && (hi = hexValue(n[i + 1])) >= 0 && (lo = hexValue(n[i + 2])) >= 0) {
            out.push_back(char(hi << 4 | lo));
            i += 2;
        } else {
            out.push_back(n[i]);
        }
    }
    return out;
}

uint32_t FontProgram::gidFor(uint32_t code) {
    FT_Face f = FT_Face(face_);
    if (cid_ && substituted_) {  // the substitute is a Unicode TrueType font
        char32_t u[2];
        if (unicode(code, u, 2) < 1) return 0;
        FT_Select_Charmap(f, FT_ENCODING_UNICODE);
        const uint32_t g = FT_Get_Char_Index(f, u[0]);
        if (!g && face2_ && FT_Select_Charmap(FT_Face(face2_), FT_ENCODING_UNICODE) == 0)  // what the substitute lacks
            if (FT_UInt g2 = FT_Get_Char_Index(FT_Face(face2_), u[0])) return g2 | kFallbackGid;
        if (!vertical()) return g;
        if (!vertLoaded_) {
            vertLoaded_ = true;
            vert_ = verticalForms(f);
        }
        auto it = vert_.find(uint16_t(g));
        return it != vert_.end() ? it->second : g;
    }
    if (cid_) {
        uint32_t cid = cidFor(code);
        if (mapCids_) return cid < cidToGid_.size() ? cidToGid_[cid] : 0;
        // Identity, or CID-keyed CFF (FreeType maps CID -> GID itself); no font has a glyph past 65535, and
        // those bits mark the fallback face's glyphs
        return cid < kFallbackGid ? cid : 0;
    }
    std::string nm = code < 256 ? programGlyphName(names_[code]) : std::string();
    if (substituted_) {  // our substitute is a Unicode TrueType font
        if (nm == ".notdef") {  // the base encoding's glyph for the code (a space mapped to .notdef still spaces)
            nm = baseName(baseEnc_ ? baseEnc_ : 2, code);
            if (nm.empty()) return 0;
        }
        uint32_t u = 0;
        if (builtin_) {
            if (nm.empty() || (nm == "apple" && installed_.empty())) return 0;  // unused codes; a glyph no free font has
            // a substitute with the standard glyph names (a1, a2...): the glyph of that name
            if (FT_HAS_GLYPH_NAMES(f))
                if (FT_UInt g = FT_Get_Name_Index(f, nm.c_str())) return g;
            u = nm.empty() ? builtin_->unicode(code) : builtin_->nameUnicode(nm);
        }
        if (!u) u = nm.empty() ? winAnsiUnicode(code) : nameToUnicode(nm);
        if (!u) u = code;
        FT_Select_Charmap(f, FT_ENCODING_UNICODE);
        // The pieces of a large bracket or integral all from one font, the second one, so that they line up.
        if (builtin_ && face2_ && builtin_->piece(builtin_->code(nm)) &&
            FT_Select_Charmap(FT_Face(face2_), FT_ENCODING_UNICODE) == 0)
            if (FT_UInt g = FT_Get_Char_Index(FT_Face(face2_), u)) return g | kFallbackGid;
        for (int i = -1; i < 2; ++i) {
            const uint32_t v = i < 0 ? u : altUnicode(u, i);
            if (!v) break;
            if (FT_UInt g = FT_Get_Char_Index(f, v)) return g;
            if (face2_ && FT_Select_Charmap(FT_Face(face2_), FT_ENCODING_UNICODE) == 0)  // what the substitute lacks
                if (FT_UInt g = FT_Get_Char_Index(FT_Face(face2_), v)) return g | kFallbackGid;
        }
        return 0;
    }
    if (truetype_) {
        // PDF 32000-1 §9.6.6.4: (3,1) via glyph names for non-symbolic fonts; (3,0) / (1,0) by code. A Unicode
        // platform table (0,x) stands for (3,1) when there is none: subsets may keep only that one right. A font
        // flagged symbolic that still names an encoding is read through its names too, as the mature readers do:
        // by code, a Mac Roman table gives other glyphs for every code past 127.
        FT_CharMap c31 = nullptr, c30 = nullptr, c10 = nullptr, c0 = nullptr;
        for (int i = 0; i < f->num_charmaps; ++i) {
            FT_CharMap cm = f->charmaps[i];
            if (cm->platform_id == 3 && cm->encoding_id == 1) c31 = cm;
            else if (cm->platform_id == 3 && cm->encoding_id == 0) c30 = cm;
            else if (cm->platform_id == 1 && cm->encoding_id == 0) c10 = cm;
            else if (cm->platform_id == 0 && cm->encoding_id != 5 && cm->encoding_id != 14 && !c0) c0 = cm;
        }
        if (!c31) c31 = c0;
        if (c31 && (!symbolic_ || hasDiff_ || baseEnc_)) {
            uint32_t u = nm.empty() ? winAnsiUnicode(code) : nameToUnicode(nm);
            FT_Set_Charmap(f, c31);
            if (u)
                if (FT_UInt g = FT_Get_Char_Index(f, u)) return g;
            // A glyph name nothing defines (e.g. "g5167", no post table): the code's text from ToUnicode.
            char32_t t[2];
            if (!u && !nm.empty() && toUnicode_.unicode(code, t, 2) == 1)
                if (FT_UInt g = FT_Get_Char_Index(f, t[0])) return g;
        }
        if (c30) {
            FT_Set_Charmap(f, c30);
            for (uint32_t base : {0u, 0xF000u, 0xF100u, 0xF200u})
                if (FT_UInt g = FT_Get_Char_Index(f, base + code)) return g;
        }
        if (c10) {
            FT_Set_Charmap(f, c10);
            if (FT_UInt g = FT_Get_Char_Index(f, code)) return g;
        }
        if (!nm.empty())
            if (FT_UInt g = FT_Get_Name_Index(f, nm.c_str())) return g;
        if (c31) {
            FT_Set_Charmap(f, c31);
            if (FT_UInt g = FT_Get_Char_Index(f, code)) return g;
        }
        // Every look-up above gives 0 for "none" as for glyph 0 itself. A subset may put a real glyph there (a
        // space with no .notdef before it): when glyph 0 bears the code's name, it is the glyph, not the code.
        if (!nm.empty() && nm != ".notdef" && FT_HAS_GLYPH_NAMES(f)) {
            char g0[64] = {};
            if (FT_Get_Glyph_Name(f, 0, g0, sizeof g0) == 0 && nm == g0) return 0;
        }
        return code < uint32_t(f->num_glyphs) ? code : 0;
    }
    // Type 1 / CFF: by glyph name, else the font's built-in encoding. A code the encoding names .notdef draws the
    // font's .notdef, not the glyph the built-in encoding gives that code.
    if (nm == ".notdef") return 0;
    if (!nm.empty())
        if (FT_UInt g = FT_Get_Name_Index(f, nm.c_str())) return g;
    for (FT_Encoding e : {FT_ENCODING_ADOBE_CUSTOM, FT_ENCODING_ADOBE_STANDARD, FT_ENCODING_ADOBE_EXPERT, FT_ENCODING_ADOBE_LATIN_1})
        if (FT_Select_Charmap(f, e) == 0)
            if (FT_UInt g = FT_Get_Char_Index(f, code)) return g;
    return 0;
}

// The glyph substitutions of an OpenType font's 'vert' and 'vrt2' features (single substitutions, also through
// extension lookups): horizontal glyph -> its vertical form.
std::unordered_map<uint16_t, uint16_t> verticalForms(FT_Face f) {
    std::unordered_map<uint16_t, uint16_t> out;
    FT_ULong len = 0;
    if (FT_Load_Sfnt_Table(f, FT_MAKE_TAG('G', 'S', 'U', 'B'), 0, nullptr, &len) != 0 || len < 10) return out;
    std::vector<uint8_t> t(len);
    if (FT_Load_Sfnt_Table(f, FT_MAKE_TAG('G', 'S', 'U', 'B'), 0, t.data(), &len) != 0) return out;
    auto u16 = [&](size_t o) -> uint32_t { return o + 2 <= t.size() ? uint32_t(t[o] << 8 | t[o + 1]) : 0; };
    auto u32 = [&](size_t o) -> uint32_t { return u16(o) << 16 | u16(o + 2); };
    const size_t features = u16(6), lookups = u16(8);
    std::vector<uint32_t> wanted;
    const uint32_t nf = u16(features);
    for (uint32_t i = 0; i < nf && i < 4096; ++i) {
        const size_t r = features + 2 + 6 * size_t(i);
        if (r + 6 > t.size()) break;
        if (std::memcmp(&t[r], "vert", 4) != 0 && std::memcmp(&t[r], "vrt2", 4) != 0) continue;
        const size_t ft = features + u16(r + 4);
        const uint32_t nl = u16(ft + 2);
        for (uint32_t k = 0; k < nl && k < 1024; ++k) wanted.push_back(u16(ft + 4 + 2 * size_t(k)));
    }
    auto coverage = [&](size_t c, auto&& each) {  // each(index, glyph)
        const uint32_t fmt = u16(c);
        if (fmt == 1) {
            const uint32_t n = u16(c + 2);
            for (uint32_t i = 0; i < n && c + 4 + 2 * size_t(i) + 2 <= t.size(); ++i) each(i, u16(c + 4 + 2 * size_t(i)));
        } else if (fmt == 2) {
            const uint32_t n = u16(c + 2);
            for (uint32_t i = 0; i < n; ++i) {
                const size_t r = c + 4 + 6 * size_t(i);
                if (r + 6 > t.size()) break;
                const uint32_t lo = u16(r), hi = u16(r + 2), start = u16(r + 4);
                for (uint32_t g = lo; g <= hi && g - lo < 65536; ++g) each(start + (g - lo), g);
            }
        }
    };
    auto single = [&](size_t st) {
        const uint32_t fmt = u16(st);
        const size_t cov = st + u16(st + 2);
        if (fmt == 1) {
            const uint32_t delta = u16(st + 4);
            coverage(cov, [&](uint32_t, uint32_t g) { out.emplace(uint16_t(g), uint16_t(g + delta)); });
        } else if (fmt == 2) {
            const uint32_t n = u16(st + 4);
            coverage(cov, [&](uint32_t i, uint32_t g) {
                if (i < n) out.emplace(uint16_t(g), uint16_t(u16(st + 6 + 2 * size_t(i))));
            });
        }
    };
    const uint32_t nLookups = u16(lookups);
    for (uint32_t li : wanted) {
        if (li >= nLookups) continue;
        const size_t lk = lookups + u16(lookups + 2 + 2 * size_t(li));
        const uint32_t type = u16(lk), n = u16(lk + 4);
        for (uint32_t k = 0; k < n && k < 1024; ++k) {
            const size_t st = lk + u16(lk + 6 + 2 * size_t(k));
            if (type == 1) single(st);
            else if (type == 7 && u16(st) == 1 && u16(st + 2) == 1) single(st + u32(st + 4));
        }
    }
    return out;
}

namespace {

// Sets the chord fields of an outline from its verbs and points.
void measureChords(GlyphOutline& g) {
    double area = 0, bend = 0;
    double sx = 0, sy = 0, cx = 0, cy = 0;
    bool open = false;
    const auto edge = [&](double x, double y) { area += (y - cy) * (cx + x) * 0.5; cx = x; cy = y; };
    const auto close = [&] {
        if (open) edge(sx, sy);
        open = false;
    };
    const float* p = g.pts.data();
    const float* end = p + g.pts.size();
    for (uint8_t v : g.verbs) {
        const int n = Verb(v) == Verb::Cubic ? 6 : Verb(v) == Verb::Close ? 0 : 2;
        if (p + n > end) return;
        switch (Verb(v)) {
            case Verb::Move: close(); sx = cx = p[0]; sy = cy = p[1]; open = true; break;
            case Verb::Line: edge(p[0], p[1]); break;
            case Verb::Cubic: {
                const double ax = cx - 2.0 * p[0] + p[2], ay = cy - 2.0 * p[1] + p[3];
                const double bx = p[0] - 2.0 * p[2] + p[4], by = p[1] - 2.0 * p[3] + p[5];
                bend = std::max({bend, std::sqrt(ax * ax + ay * ay), std::sqrt(bx * bx + by * by)});
                edge(p[4], p[5]);
                break;
            }
            case Verb::Close: close(); cx = sx; cy = sy; break;
        }
        p += n;
    }
    close();
    g.chordArea = float(area);
    g.curveBend = float(bend);
    g.chordKnown = std::isfinite(g.chordArea) && std::isfinite(g.curveBend);
}

}  // namespace

bool FontProgram::overRun(const void* face, uint32_t gid) const {
    return cff_ && face == face_ && cff_->over(gid, kGlyphRunLimit);
}

void FontProgram::extract(uint32_t gid, float sx, float dx, GlyphOutline& out, const float* fitY) {
    FT_Face f = FT_Face(faceOf(gid));
    if (overRun(f, gid)) return;  // drawn as nothing rather than run
    float upem = f->units_per_EM ? float(f->units_per_EM) : 1000.f;
    if (FT_IS_TRICKY(f) && f->units_per_EM) {
        // Glyphs that their instructions assemble (parts placed by hinting): loaded unscaled they come apart.
        // Hinted at one font unit a pixel instead, in 26.6 units.
        if (FT_Set_Pixel_Sizes(f, f->units_per_EM, f->units_per_EM) != 0 ||
            FT_Load_Glyph(f, gid, FT_LOAD_NO_BITMAP | FT_LOAD_NO_AUTOHINT) != 0)
            return;
        upem *= 64.f;
    } else if (FT_Load_Glyph(f, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0) {
        return;
    }
    if (f->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return;
    FT_Outline_Funcs fn{moveTo, lineTo, conicTo, cubicTo, 0, 0};
    Decomp d{&out, 1.f / upem, sx};
    d.dx = dx;
    if (fitY) {  // the glyph's vertical extent mapped onto [fitY[0], fitY[1]] em
        FT_BBox b;
        FT_Outline_Get_CBox(&f->glyph->outline, &b);
        const float b0 = float(b.yMin) / upem, b1 = float(b.yMax) / upem;
        if (b1 - b0 > 1e-3f) {
            d.sy = (fitY[1] - fitY[0]) / (b1 - b0);
            d.dy = fitY[0] - b0 * d.sy;
        }
    }
    FT_Outline_Decompose(&f->glyph->outline, &fn, &d);
    if (d.open) out.verbs.push_back(uint8_t(Verb::Close));
    if (!out.pts.empty()) {
        out.bbox[0] = out.bbox[2] = out.pts[0];
        out.bbox[1] = out.bbox[3] = out.pts[1];
        for (size_t i = 0; i < out.pts.size(); i += 2) {
            out.bbox[0] = std::min(out.bbox[0], out.pts[i]); out.bbox[2] = std::max(out.bbox[2], out.pts[i]);
            out.bbox[1] = std::min(out.bbox[1], out.pts[i + 1]); out.bbox[3] = std::max(out.bbox[3], out.pts[i + 1]);
        }
    }
    measureChords(out);
}

float FontProgram::advance(uint32_t code) {
    std::lock_guard<std::mutex> lk(mu_);
    if (cid_) return 0;
    if (builtin_ && code < 256) {  // the standard metrics, not the substitute's
        if (names_[code] == "space") return builtin_->spaceWidth;
        if (const uint32_t c = builtin_->code(names_[code])) return builtin_->widths[c - 0x21];
    }
    uint32_t gid = face_ ? gidFor(code) : 0;
    if (!gid && stdWidths_ >= 0) {  // the standard metrics; a code they have no glyph for, .notdef's (their space's) width
        const float w = code < 256 ? std14Width(stdWidths_, names_[code]) : 0;
        return w > 0 ? w : std14Width(stdWidths_, "space");
    }
    if (!face_) return 0;
    FT_Face f = FT_Face(faceOf(gid));  // gid 0, a code with no glyph: .notdef's advance, as other readers give
    if (overRun(f, gid) || FT_Load_Glyph(f, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) != 0 || !f->units_per_EM) return 0;
    return float(f->glyph->metrics.horiAdvance) * 1000.f / float(f->units_per_EM);
}

uint16_t FontProgram::slotFor(uint32_t code, float pdfWidth) {
    if (code < codeSlotN_) {
        uint32_t v = codeSlot_[code].load(std::memory_order_acquire);
        if (v) return uint16_t(v - 1);
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (!face_) return 0;
    if (code < codeSlotN_) {
        uint32_t v = codeSlot_[code].load(std::memory_order_relaxed);
        if (v) return uint16_t(v - 1);
    }
    uint32_t gid = gidFor(code);
    float sx = 1.f, dx = 0.f;
    // Stretched to the PDF's advance width, as other readers do; not a simple font named as a standard one, whose
    // widths are its own (where they differ, the advances follow them and the glyphs keep their shape).
    if (substituted_ && (!standardName_ || cid_) && pdfWidth > 0) {
        uint32_t g = gid;
        FT_Face f = FT_Face(faceOf(g));
        if (FT_Load_Glyph(f, g, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING) == 0 && f->glyph->metrics.horiAdvance > 0) {
            float adv = float(f->glyph->metrics.horiAdvance) * 1000.f / float(f->units_per_EM);
            sx = std::clamp(pdfWidth / adv, 0.5f, 2.f);
            if (coll_ && adv < pdfWidth) {  // a Chinese, Japanese or Korean font: narrow glyphs centred, not widened
                sx = 1.f;
                dx = (pdfWidth - adv) * 0.0005f;
            }
        }
    }
    float fit[2];
    uint32_t piece = 0;  // a piece of a standard font fitted to its extent (the code, in the key)
    if (builtin_ && substituted_ && code < 256 && (installed_.empty() || (gid & kFallbackGid)))
        if (const uint32_t c = builtin_->code(names_[code]))
            if (const int16_t* pc = builtin_->piece(c)) {
                piece = c;
                fit[0] = pc[1] / 1000.f;
                fit[1] = pc[2] / 1000.f;
            }
    uint64_t key = uint64_t(piece) << 52 | uint64_t(gid) << 32 | uint64_t(std::lround(sx * 1000.f) & 0xffff) << 16 |
                   uint64_t(std::lround(dx * 10000.f) & 0xffff);
    uint16_t sl = 0;
    auto it = slots_.find(key);
    if (it != slots_.end()) {
        sl = it->second;
    } else if (const uint32_t n = outlineCount_.load(std::memory_order_relaxed); n < 65535) {
        const uint32_t b = n >> kBlockBits;
        if (!owned_[b]) {
            owned_[b] = std::make_unique<GlyphOutline[]>(kBlock);
            blocks_[b].store(owned_[b].get(), std::memory_order_release);
        }
        if (gid || !substituted_) extract(gid, sx, dx, owned_[b][n & (kBlock - 1)], piece ? fit : nullptr);  // a substitute's .notdef box is not the file's
        outlineCount_.store(n + 1, std::memory_order_release);
        sl = uint16_t(n);
        slots_.emplace(key, sl);
    }
    if (code < codeSlotN_) codeSlot_[code].store(uint32_t(sl) + 1, std::memory_order_release);
    return sl;
}

// ---------------------------------------------------------------- FontStore
FontStore::FontStore(std::string substituteDir) : substituteDir_(std::move(substituteDir)) {
    FT_Library l = nullptr;
    if (FT_Init_FreeType(&l) == 0) lib_ = std::shared_ptr<void>(l, [](void* p) { FT_Done_FreeType(FT_Library(p)); });
}

FontStore::~FontStore() {
    fonts_.clear();
}


std::string FontStore::substituteName(const std::string& baseName, int flags, bool heavy, bool builtin) {
    std::string low = baseName;
    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
    auto has = [&](const char* w) { return low.find(w) != std::string::npos; };
    if (const BuiltinEncoding* b = builtin ? builtinFor(baseName) : nullptr) return b->font;
    const bool mono = has("courier") || has("mono") || (flags & 1);
    const bool serif = !mono && (has("times") || has("roman") || has("serif") || has("georgia") || has("garamond") ||
                                 ((flags & 2) && !has("sans")));
    const bool bold = heavy || (flags & (1 << 18)) || has("bold") || has("black") || has("heavy") || has("impact");
    const bool italic = has("italic") || has("oblique") || (flags & 64);
    if (mono)
        return std::string("LiberationMono-") + (bold && italic ? "BoldItalic" : bold ? "Bold" : italic ? "Italic" : "Regular");
    const bool narrow = !serif && (has("narrow") || has("condensed") || has("cond") || has("impact"));
    return std::string(serif ? "texgyretermes-" : narrow ? "texgyreheroscn-" : "texgyreheros-") +
           (bold && italic ? "bolditalic" : bold ? "bold" : italic ? "italic" : "regular");
}

// The Liberation font of a substitute's style, for a font folder without the preferred one.
static std::string liberationFallback(const std::string& name) {
    const bool serif = name.rfind("texgyretermes-", 0) == 0;
    const size_t dash = name.find('-');
    const std::string st = dash == std::string::npos ? "regular" : name.substr(dash + 1);
    return std::string(serif ? "LiberationSerif-" : "LiberationSans-") +
           (st == "bolditalic" ? "BoldItalic" : st == "bold" ? "Bold" : st == "italic" ? "Italic" : "Regular");
}

const std::shared_ptr<std::vector<uint8_t>>& FontStore::substituteData(const std::string& name) {
    auto& buf = subst_[name];
    if (!buf) {
        buf = std::make_shared<std::vector<uint8_t>>();
        for (const char* ext : {".otf", ".ttf"}) {
            // read whole: through a stream buffer iterator, a byte at a time, a font of a few MB took ~10 ms
            std::ifstream in(substituteDir_ + "/" + name + ext, std::ios::binary | std::ios::ate);
            const std::streamoff n = in ? std::streamoff(in.tellg()) : -1;
            if (n > 0 && in.seekg(0)) {
                buf->resize(size_t(n));
                in.read(reinterpret_cast<char*>(buf->data()), n);
                buf->resize(size_t(in.gcount()));
            }
            if (!buf->empty()) break;
        }
        if (buf->empty() && name.rfind("texgyre", 0) == 0) buf = substituteData(liberationFallback(name));
        if (buf->empty() && name == "D050000L") buf = substituteData("NotoSansSymbols2-Regular");
        if (buf->empty() && name.rfind("NotoSansSymbols2", 0) == 0) buf = substituteData("texgyreheros-regular");
    }
    return buf;
}

void* FontStore::openInstalled(const SystemFace& f) {
    // The face in the file that bears the PostScript name (a collection holds several), with a Unicode map.
    FT_Long count = 1;
    for (FT_Long i = 0; i < count && i < 256; ++i) {
        FT_Face face = nullptr;
        if (FT_New_Face(FT_Library(lib_.get()), f.path.c_str(), i, &face) != 0) return nullptr;
        count = face->num_faces;
        const char* ps = FT_Get_Postscript_Name(face);
        if (ps && f.psName == ps && FT_IS_SCALABLE(face) && FT_Select_Charmap(face, FT_ENCODING_UNICODE) == 0)
            return face;
        FT_Done_Face(face);
    }
    return nullptr;
}

std::string FontStore::installedFor(const std::string& baseName, int flags) {
    if (!system_ || baseName.empty()) return {};
    std::string low = baseName;
    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
    auto has = [&](const char* w) { return low.find(w) != std::string::npos; };
    const bool bold = (flags & (1 << 18)) || has("bold") || has("black") || has("heavy") || has("demi") || has("impact");
    const bool italic = (flags & 64) || has("italic") || has("oblique");
    const BuiltinEncoding* b = builtinFor(baseName);
    const FontQuery q = b ? builtinQuery(b, baseName) : parseFontName(baseName, bold, italic);
    if (q.psKey.empty() && q.familyKey.empty()) return {};
    const std::vector<SystemFace> faces = system_->candidates(q);
    const SystemFace* sf = pickFace(faces, q);
    if (sf && b) {
        std::lock_guard<std::mutex> lk(mu_);
        FT_Face f = FT_Face(openInstalled(*sf));
        const bool is = f && isBuiltin(b, f);
        if (f) FT_Done_Face(f);
        if (!is) return {};
    }
    return sf ? sf->psName : std::string();
}

bool FontStore::hasSubstitute(const std::string& name) {
    std::lock_guard<std::mutex> lk(mu_);
    return !substituteData(name)->empty();
}

size_t FontStore::fontCount() {
    std::lock_guard<std::mutex> lk(mu_);
    return fonts_.size();
}

void FontStore::trim(size_t keepBytes) {
    std::lock_guard<std::mutex> lk(mu_);
    trimLocked(keepBytes);
}

void FontStore::trimLocked(size_t keepBytes) {
    std::vector<std::pair<uint64_t, const Dict*>> unused;
    size_t unusedBytes = 0;
    for (auto& [key, e] : fonts_)
        if (e.font.use_count() == 1) {
            unused.emplace_back(e.lastUse, key);
            unusedBytes += e.bytes;
        }
    std::sort(unused.begin(), unused.end());
    for (auto& [use, key] : unused) {
        if (unusedBytes <= keepBytes) break;
        auto it = fonts_.find(key);
        unusedBytes -= it->second.bytes;
        bytes_ -= it->second.bytes;
        fonts_.erase(it);
    }
}

std::shared_ptr<FontProgram> FontStore::get(Document& doc, const Dict* fd) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = fonts_.find(fd);
    if (it != fonts_.end()) {
        it->second.lastUse = ++clock_;
        return it->second.font;
    }
    if (bytes_ > kUnusedBytes) trimLocked(kUnusedBytes);
    auto fp = std::make_shared<FontProgram>();
    FontProgram& P = *fp;
    const Obj* st = fd->get("Subtype");
    const Dict* desc = nullptr;
    const Dict* cidFont = nullptr;
    if (const Obj* bf = fd->get("BaseFont")) P.name_ = stripSubset(doc.resolve(*bf).str());
    P.standardName_ = standardFontName(P.name_);
    if (st && st->isName("Type0")) {
        P.cid_ = true;
        if (const Obj* df = fd->get("DescendantFonts")) {
            Obj arr = doc.resolve(*df);
            if (arr.t == ObjType::Arr && !arr.a->v.empty()) cidFont = doc.dictOf(arr.a->v[0]);
        }
        if (const Obj* enc = fd->get("Encoding")) {
            Obj e = doc.resolve(*enc);
            if (e.t == ObjType::Strm) {
                // An embedded CMap, and the ones it uses in turn: each named in its program or in its dictionary's
                // /UseCMap (a predefined CMap's name, or another embedded CMap). A chain ends at the first CMap that
                // cannot be read, at one already in it, or after kMaxCMapChain of them.
                constexpr size_t kMaxCMapChain = 1024;
                std::vector<std::shared_ptr<CMap>> chain;
                std::unordered_set<const Stream*> seen;
                for (const Stream* s = e.s; s && chain.size() < kMaxCMapChain && seen.insert(s).second;) {
                    std::vector<uint8_t> b;
                    auto m = std::make_shared<CMap>();
                    if (!doc.decode(s, b) || !m->parse(b.data(), b.size())) break;
                    if (!chain.empty()) chain.back()->setParent(m);
                    chain.push_back(m);
                    const Obj* u = s->dict->get("UseCMap");
                    const Obj uo = u ? doc.resolve(*u) : Obj();
                    s = nullptr;
                    if (uo.t == ObjType::Strm) {
                        s = uo.s;
                    } else {
                        const std::string name = uo.t == ObjType::Name ? std::string(uo.str()) : m->useCMap();
                        if (!name.empty()) {
                            m->setParent(predefinedCMap(name));
                            if (!P.coll_) P.coll_ = uint8_t(collectionOfCMap(name));
                        }
                    }
                }
                if (!chain.empty()) P.enc_ = chain.front();
            } else if (e.isName("Identity-V")) {
                auto m = std::make_shared<CMap>(CMap::identity(true));
                P.enc_ = std::move(m);
            } else if (e.t == ObjType::Name && !e.isName("Identity-H")) {
                const std::string_view n = e.str();
                if (auto m = predefinedCMap(n)) {
                    P.enc_ = std::move(m);
                    P.coll_ = uint8_t(collectionOfCMap(n));
                }
                P.ucs2_ = n.find("UCS2") != n.npos || n.find("UTF16") != n.npos;
            }
        }
        if (cidFont) {
            if (const Obj* fdd = cidFont->get("FontDescriptor")) desc = doc.dictOf(*fdd);
            if (const Obj* s2 = cidFont->get("Subtype")) P.truetype_ = s2->isName("CIDFontType2");
            if (const Dict* si = cidFont->get("CIDSystemInfo") ? doc.dictOf(*cidFont->get("CIDSystemInfo")) : nullptr) {
                auto str = [&](const char* k) { const Obj* o = si->get(k); return o ? doc.resolve(*o).str() : std::string_view(); };
                const Collection c = collectionOf(str("Registry"), str("Ordering"));
                if (c != Collection::None) P.coll_ = uint8_t(c);
            }
            if (const Obj* m = cidFont->get("CIDToGIDMap")) {
                Obj mo = doc.resolve(*m);
                std::vector<uint8_t> b;
                if (mo.t == ObjType::Strm && doc.decode(mo.s, b))
                    for (size_t i = 0; i + 1 < b.size(); i += 2) P.cidToGid_.push_back(uint16_t(b[i] << 8 | b[i + 1]));
            }
        }
    } else {
        P.truetype_ = st && st->isName("TrueType");
        if (const Obj* fdd = fd->get("FontDescriptor")) desc = doc.dictOf(*fdd);
        // Encoding: base + Differences
        if (const Obj* enc = fd->get("Encoding")) {
            Obj e = doc.resolve(*enc);
            auto setBase = [&](const Obj& n) {
                if (n.isName("WinAnsiEncoding")) P.baseEnc_ = 1;
                else if (n.isName("StandardEncoding")) P.baseEnc_ = 2;
                else if (n.isName("MacRomanEncoding")) P.baseEnc_ = 3;
            };
            if (e.t == ObjType::Name) setBase(e);
            else if (const Dict* ed = doc.dictOf(e)) {
                if (const Obj* be = ed->get("BaseEncoding")) setBase(doc.resolve(*be));
                if (const Obj* df = ed->get("Differences")) {
                    Obj d = doc.resolve(*df);
                    if (d.t == ObjType::Arr) {
                        int code = 0;
                        for (auto& x : d.a->v) {
                            Obj v = doc.resolve(x);
                            if (v.isNum()) code = int(std::clamp(v.num(), -1.0, 256.0));
                            else if (v.t == ObjType::Name && code >= 0 && code < 256) { P.names_[code++] = std::string(v.str()); P.hasDiff_ = true; }
                        }
                    }
                }
            }
        }
    }
    int flags = 0;
    const Stream* prog = nullptr;
    bool namesProgram = false;
    if (desc) {
        if (const Obj* f = desc->get("Flags")) flags = int(int64_t(std::clamp(doc.resolve(*f).num(), -2147483648.0, 4294967295.0)));
        for (const char* k : {"FontFile2", "FontFile3", "FontFile"})
            if (const Obj* ff = desc->get(k)) {
                namesProgram = true;
                Obj o = doc.resolve(*ff);
                if (o.t == ObjType::Strm) { prog = o.s; break; }
            }
    }
    P.symbolic_ = (flags & 4) != 0 && (flags & 32) == 0;
    bool heavyStems = false;
    {
        std::string low = P.name_;
        std::transform(low.begin(), low.end(), low.begin(), ::tolower);
        auto has = [&](const char* w) { return low.find(w) != std::string::npos; };
        double weight = 0, angle = 0, stem = 0;
        if (desc) {
            if (const Obj* w = desc->get("FontWeight")) weight = doc.resolve(*w).num();
            if (const Obj* a = desc->get("ItalicAngle")) angle = doc.resolve(*a).num();
            if (const Obj* v = desc->get("StemV")) stem = doc.resolve(*v).num();
        }
        uint8_t sty = 0;
        // Heavy stems (StemV 160 and up at 1000 units; semibold faces stay below) are a bold face whatever the weight
        // says.
        heavyStems = stem >= 160 && stem < 1000;
        if ((flags & (1 << 18)) || weight >= 600 || heavyStems || has("bold") || has("black") || has("heavy") ||
            has("demi") || has("impact"))
            sty |= FontProgram::kBold;
        if ((flags & 64) || (angle != 0 && std::isfinite(angle)) || has("italic") || has("oblique")) sty |= FontProgram::kItalic;
        if ((flags & 1) || has("mono") || has("courier") || has("consol")) sty |= FontProgram::kMono;
        if (((flags & 2) || has("times") || has("serif")) && !has("sans")) sty |= FontProgram::kSerif;
        P.style_ = sty;
    }
    // ZapfDingbats or Symbol without its program: its own encoding, drawn from fonts with its characters. Not a
    // font flagged nonsymbolic with an encoding of its own (e.g. "Segoe UI Symbol" with WinAnsi): that is text.
    const bool latinText = P.baseEnc_ != 0 && (flags & 32) != 0;
    P.builtin_ = !P.cid_ && !prog && !latinText ? builtinFor(P.name_) : nullptr;
    if (P.builtin_) {
        for (uint32_t c = 0x21; c < 0xFF; ++c)
            if (P.names_[c].empty()) P.names_[c] = P.builtin_->names[c - 0x21];
        if (P.names_[0x20].empty()) P.names_[0x20] = "space";
    } else if (!P.cid_) {  // fill names from the base encoding where Differences left gaps
        int be = P.baseEnc_;
        // No base encoding: StandardEncoding for a nonsymbolic TrueType font (9.6.6.4) and for a non-embedded
        // Type 1, whose built-in encoding is that of the Latin standard fonts (9.6.5). The codes it leaves unused
        // draw nothing in a Type 1; a TrueType font finds them by code, as WinAnsi.
        if (be == 0 && !P.symbolic_) be = P.truetype_ || !prog ? 2 : 0;
        if (be)
            for (uint32_t c = 0; c < 256; ++c)
                if (P.names_[c].empty()) {
                    P.names_[c] = baseName(be, c);
                    if (be == 2 && !P.truetype_ && c >= 0x20 && P.names_[c].empty()) P.names_[c] = ".notdef";
                }
    }
    FT_Face face = nullptr;
    if (prog) {
        auto bytes = std::make_shared<std::vector<uint8_t>>();
        if (decodeFontProgram(doc, prog, *bytes)) {
            P.data_ = std::move(bytes);
            FT_New_Memory_Face(FT_Library(lib_.get()), P.data_->data(), FT_Long(P.data_->size()), 0, &face);
            if (face) P.cff_ = cff::Budget::open(P.data_->data(), P.data_->size());
        }
    }
    P.embeddedDamaged_ = namesProgram && !face;
    // The font itself, installed on the device, when the store may use installed fonts.
    if (!face && system_ && !P.name_.empty()) {
        const FontQuery q = P.builtin_ ? builtinQuery(P.builtin_, P.name_)
                                       : parseFontName(P.name_, (P.style_ & FontProgram::kBold) != 0,
                                                       (P.style_ & FontProgram::kItalic) != 0);
        const bool ask = !q.psKey.empty() || !q.familyKey.empty();
        const std::vector<SystemFace> faces = ask ? system_->candidates(q) : std::vector<SystemFace>();
        const SystemFace* sf = pickFace(faces, q);
        if (sf) face = FT_Face(openInstalled(*sf));
        if (face && P.builtin_ && !isBuiltin(P.builtin_, face)) {
            FT_Done_Face(face);
            face = nullptr;
        }
        if (face) {
            P.substituted_ = true;
            P.truetype_ = true;
            P.installed_ = sf->psName;
        }
    }
    // A standard Adobe CJK font named without a collection to go by: the one it is made for.
    if (!face && P.cid_ && !P.coll_) P.coll_ = uint8_t(collectionOfFontName(P.name_));
    if (!face && P.cid_ && P.coll_) {  // a Chinese, Japanese or Korean font from the system
        // The name decides (Latin words, or the ideographs in Shift-JIS, GBK or Big5); the flags only when it does not.
        std::string low = programGlyphName(P.name_);  // its bytes, escaped in the name or not (7.3.5)
        for (char& ch : low)
            if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
        auto any = [&](std::initializer_list<const char*> ws) {
            for (const char* w : ws)
                if (low.find(w) != std::string::npos) return true;
            return false;
        };
        bool serif = (P.style_ & FontProgram::kSerif) != 0;
        if (any({"gothic", "goth", "kaku", "hei", "sans", "gulim", "dotum", "\xBA\xDA", "\x83\x53\x83\x56", "\xB6\xC2"}))
            serif = false;
        else if (any({"mincho", "ming", "song", "sun", "batang", "myeong", "ryumin", "kozmin", "kai", "\xCB\xCE",
                      "\x96\xBE\x92\xA9", "\xA7\xBA", "\xA9\xFA"}))
            serif = true;
        for (const FontFile& f : cjkFontCandidates(Collection(P.coll_), serif, substituteDir_)) {
            if (FT_New_Face(FT_Library(lib_.get()), f.path.c_str(), f.face, &face) != 0) {
                face = nullptr;
                continue;
            }
            if (FT_Select_Charmap(face, FT_ENCODING_UNICODE) == 0) break;
            FT_Done_Face(face);
            face = nullptr;
        }
        if (face) {
            P.substituted_ = true;
            P.truetype_ = true;
        }
    }
    std::string subName;
    if (!face) {  // substitute (non-embedded or unreadable program)
        subName = substituteName(P.name_, flags, heavyStems, !latinText);
        const auto& buf = substituteData(subName);
        if (!buf->empty()) {
            P.data_ = buf;
            FT_New_Memory_Face(FT_Library(lib_.get()), P.data_->data(), FT_Long(P.data_->size()), 0, &face);
            P.substituted_ = true;
            P.truetype_ = true;
        }
    }
    P.face_ = face;
    // The standard fonts' metrics behind a substitute, or with no substitute to be had (no font directory): codes
    // with no glyph advance by them, and with no font at all every code does.
    if (!P.cid_ && (!face || P.substituted_)) P.stdWidths_ = int8_t(std14For(subName));
    if (P.builtin_ && P.substituted_) {  // what the substitute lacks, from its companion
        const auto& b2 = substituteData(P.builtin_->fallback);
        FT_Face f2 = nullptr;
        if (!b2->empty() && FT_New_Memory_Face(FT_Library(lib_.get()), b2->data(), FT_Long(b2->size()), 0, &f2) == 0) {
            P.data2_ = b2;
            P.face2_ = f2;
        }
    } else if (!P.installed_.empty()) {  // what the installed face lacks, from the bundled substitute
        const auto& b2 = substituteData(substituteName(P.name_, flags, heavyStems, false));
        FT_Face f2 = nullptr;
        if (!b2->empty() && FT_New_Memory_Face(FT_Library(lib_.get()), b2->data(), FT_Long(b2->size()), 0, &f2) == 0) {
            P.data2_ = b2;
            P.face2_ = f2;
        }
    } else if (P.substituted_ && subName.rfind("texgyre", 0) == 0) {  // the scripts it lacks (Cyrillic, Greek...)
        const auto& b2 = substituteData(liberationFallback(subName));
        FT_Face f2 = nullptr;
        if (!b2->empty() && b2 != P.data_ &&
            FT_New_Memory_Face(FT_Library(lib_.get()), b2->data(), FT_Long(b2->size()), 0, &f2) == 0) {
            P.data2_ = b2;
            P.face2_ = f2;
        }
    }
    // A CID font's map applies to TrueType programs, and to CFF ones whose glyphs are not keyed by CID (a
    // CID-keyed CFF maps CIDs to glyphs itself). FreeType does that only for a bare CFF: one keyed by CID in an
    // OpenType file takes glyph indices, and its CIDs go through the charset of the program (ISO 32000-2 9.7.4.2).
    const bool charsetMap = P.cid_ && !P.truetype_ && face && P.cidToGid_.empty() && P.cff_ && !FT_IS_CID_KEYED(face) &&
                            !P.cff_->wrappedCidGlyphs().empty();
    if (charsetMap) P.cidToGid_ = P.cff_->wrappedCidGlyphs();
    P.mapCids_ = !P.cidToGid_.empty() && face && (P.truetype_ || !FT_IS_CID_KEYED(face));
    P.lib_ = lib_;
    // ---- text: Unicode and vertical metrics
    if (const Obj* tu = fd->get("ToUnicode")) {
        Obj o = doc.resolve(*tu);
        std::vector<uint8_t> b;
        if (o.t == ObjType::Strm && doc.decode(o.s, b)) P.toUnicode_.parse(b.data(), b.size());
    }
    if (desc) {
        auto num = [&](const char* k, double d) { const Obj* o = desc->get(k); return o ? doc.resolve(*o).num(d) : d; };
        double a = num("Ascent", 0) / 1000.0, d = num("Descent", 0) / 1000.0;
        if (a <= 0.2 || d >= 0) {
            Obj bb = desc->get("FontBBox") ? doc.resolve(*desc->get("FontBBox")) : Obj();
            if (bb.t == ObjType::Arr && bb.a->v.size() >= 4) {
                if (a <= 0.2) a = doc.resolve(bb.a->v[3]).num() / 1000.0;
                if (d >= 0) d = doc.resolve(bb.a->v[1]).num() / 1000.0;
            }
        }
        if (a > 0.2) P.ascent_ = float(std::min(a, 1.2));
        if (d < 0) P.descent_ = float(std::max(d, -0.5));
    }
    auto gidUnicode = [&]() {  // reverse of the face's Unicode cmap: gid -> first code point
        std::unordered_map<uint32_t, char32_t> m;
        if (!face || FT_Select_Charmap(face, FT_ENCODING_UNICODE) != 0) return m;
        FT_UInt g = 0;
        for (FT_ULong u = FT_Get_First_Char(face, &g); g; u = FT_Get_Next_Char(face, u, &g))
            if (u >= 0x20 && !(u >= 0xE000 && u < 0xF900)) m.emplace(g, char32_t(u));  // not private use
        return m;
    };
    if (!P.cid_) {
        bool needGid = false;
        for (uint32_t c = 0; c < 256; ++c) {
            if (P.builtin_) P.uni8_[c] = P.builtin_->nameUnicode(P.names_[c]);
            if (!P.uni8_[c] && !P.names_[c].empty()) P.uni8_[c] = nameToUnicode(P.names_[c]);
            if (!P.uni8_[c] && !P.names_[c].empty()) P.uni8_[c] = codeNameToUnicode(P.names_[c]);
            needGid |= c >= 0x20 && !P.uni8_[c];
        }
        if (needGid && face) {
            auto rev = gidUnicode();
            for (uint32_t c = 0; c < 256; ++c)
                if (!P.uni8_[c]) {
                    uint32_t gid = P.gidFor(c);
                    auto ru = gid ? rev.find(gid) : rev.end();
                    if (ru != rev.end()) P.uni8_[c] = ru->second;
                }
            // A symbolic TrueType program with no encoding and no Unicode table: where the glyph drawn is the one
            // its Macintosh table (1,0) gives, the code is that table's Mac Roman character.
            FT_CharMap mac = nullptr;
            for (int i = 0; P.truetype_ && !P.substituted_ && P.baseEnc_ == 0 && !P.hasDiff_ && i < face->num_charmaps; ++i)
                if (face->charmaps[i]->platform_id == 1 && face->charmaps[i]->encoding_id == 0) mac = face->charmaps[i];
            for (uint32_t c = 0x80; mac && c < 256; ++c)
                if (!P.uni8_[c]) {
                    const uint32_t gid = P.gidFor(c);
                    FT_Set_Charmap(face, mac);
                    if (gid && FT_Get_Char_Index(face, c) == gid) P.uni8_[c] = nameToUnicode(baseName(3, c));
                }
        }
        for (uint32_t c = 0x20; c < 0x7f; ++c)
            if (!P.uni8_[c] && P.names_[c].empty()) P.uni8_[c] = c;  // unknown encoding: ASCII
    } else if (!P.toUnicode_.hasUnicode() && !P.ucs2_ && !P.substituted_) {
        P.gidUni_ = gidUnicode();
    } else if (!P.toUnicode_.hasUnicode() && !P.ucs2_ && P.substituted_ && !P.coll_) {
        // A TrueType font drawn by glyph id and not embedded: the ids are those of the original font, most often
        // a Windows core font. Their glyph order gives the characters for the substitute.
        std::string key;
        for (char ch : P.name_)
            if (std::isalnum(static_cast<unsigned char>(ch))) key += char(std::tolower(static_cast<unsigned char>(ch)));
        auto has = [&](const char* w) { return key.find(w) != std::string::npos; };
        if (has("arialblack") || has("impact")) {
            for (uint16_t g = 3; g < 258; ++g)
                if (const uint32_t u = nameToUnicode(kMacStandardOrder[g])) P.gidUni_.emplace(g, char32_t(u));
        } else {
            // How far each family follows the order; other fonts share only its first 151 glyphs (ASCII and the
            // Mac Roman accented letters) with every order known.
            const size_t n = has("arial") || has("times") || has("courier") ? std::size(kWindowsCoreOrder)
                             : has("verdana") || has("tahoma")              ? 312
                             : has("georgia")                               ? 194
                                                                            : 151;
            for (uint16_t g = 3; g < n; ++g)
                if (kWindowsCoreOrder[g]) P.gidUni_.emplace(g, char32_t(kWindowsCoreOrder[g]));
        }
    }
    // Nothing else gives the characters: some writers key the CIDToGIDMap by the characters themselves. Their
    // map then sends the space and printable code points, not a run from 0, to other glyph ids.
    if (P.cid_ && !charsetMap && !P.coll_ && !P.ucs2_ && !P.toUnicode_.hasUnicode() && P.gidUni_.empty() &&
        P.cidToGid_.size() > 0x20 && P.cidToGid_[0x20] != 0) {
        size_t used = 0, printable = 0, moved = 0;
        for (size_t cid = 1; cid < P.cidToGid_.size(); ++cid) {
            const uint16_t g = P.cidToGid_[cid];
            if (!g) continue;
            ++used;
            printable += cid >= 0x20 && !(cid >= 0xD800 && cid < 0xF900);
            moved += g != cid;
        }
        P.cidUni_ = used > 0 && printable * 10 >= used * 9 && moved * 2 >= used;
    }
    P.codeSlotN_ = P.cid_ ? 65536 : 256;
    P.codeSlot_.reset(new std::atomic<uint32_t>[P.codeSlotN_]);
    for (uint32_t i = 0; i < P.codeSlotN_; ++i) P.codeSlot_[i].store(0, std::memory_order_relaxed);
    Entry e;
    e.bytes = size_t(P.codeSlotN_) * 4 + (16u << 10) + (P.data_ && !P.substituted_ ? 2 * P.data_->size() : 0);
    e.lastUse = ++clock_;
    e.font = fp;
    bytes_ += e.bytes;
    fonts_.emplace(fd, std::move(e));
    return fp;
}

}  // namespace leyenda
