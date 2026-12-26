// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Chinese, Japanese and Korean text: the predefined CMaps (PDF 32000-1 9.7.5.2), the Unicode of the CIDs of the
// Adobe character collections, and the system fonts that stand in for fonts a file does not embed.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "font/cmap.h"

namespace leyenda {

enum class Collection : uint8_t { None, GB1, CNS1, Japan1, Korea1 };

// A predefined CMap by name, with the CMaps it uses; null when unknown. Thread-safe; each is read once.
std::shared_ptr<const CMap> predefinedCMap(std::string_view name);
// The character collection of a predefined CMap; None when unknown.
Collection collectionOfCMap(std::string_view name);
// The collection a CIDSystemInfo names (Registry Adobe); None for others (such as Identity).
Collection collectionOf(std::string_view registry, std::string_view ordering);
// The collection of the standard Adobe CJK fonts by name (Ryumin-Light, STSong-Light...); None for others.
Collection collectionOfFontName(std::string_view name);
// The Unicode of a CID of a collection; 0 when it has none. Thread-safe.
char32_t cidUnicode(Collection c, uint32_t cid);

// A font file and the face in it.
struct FontFile {
    std::string path;
    int face = 0;
};
// Font files that can stand in for a font of collection c, best first: those in fontDir, then the system's.
// serif: a Mincho / Song / Ming / Myeongjo style rather than a Gothic / Hei / Gothic one.
std::vector<FontFile> cjkFontCandidates(Collection c, bool serif, const std::string& fontDir);

}  // namespace leyenda
