// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "font/cjk.h"

#include <libdeflate.h>

#include <array>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace leyenda {
namespace {

#include "font/cjk_data.inc"

bool inflate(const unsigned char* in, size_t n, void* out, size_t outN) {
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    if (!d) return false;
    size_t got = 0;
    const bool ok = libdeflate_deflate_decompress(d, in, n, out, outN, &got) == LIBDEFLATE_SUCCESS && got == outN;
    libdeflate_free_decompressor(d);
    return ok;
}

const PredefinedCMap* findCMap(std::string_view name) {
    for (const PredefinedCMap& e : kPredefinedCMaps)
        if (name == e.name) return &e;
    return nullptr;
}

Collection fromOrdering(std::string_view o) {
    if (o == "GB1") return Collection::GB1;
    if (o == "CNS1") return Collection::CNS1;
    if (o == "Japan1") return Collection::Japan1;
    if (o == "Korea1") return Collection::Korea1;
    return Collection::None;
}

std::mutex g_mu;
std::unordered_map<std::string, std::shared_ptr<const CMap>> g_cmaps;

std::shared_ptr<const CMap> load(std::string_view name, int depth) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_cmaps.find(std::string(name));
        if (it != g_cmaps.end()) return it->second;
    }
    const PredefinedCMap* e = findCMap(name);
    if (!e) return nullptr;
    std::vector<uint8_t> text(e->rawSize);
    auto m = std::make_shared<CMap>();
    if (!inflate(e->data, e->size, text.data(), text.size()) || !m->parse(text.data(), text.size())) return nullptr;
    if (!m->useCMap().empty() && depth < 4) m->setParent(load(m->useCMap(), depth + 1));
    std::lock_guard<std::mutex> lk(g_mu);
    return g_cmaps.emplace(std::string(name), std::move(m)).first->second;
}

struct UniTable {
    std::once_flag once;
    std::vector<uint32_t> v;
};
std::array<UniTable, 5> g_uni;

}  // namespace

std::shared_ptr<const CMap> predefinedCMap(std::string_view name) { return load(name, 0); }

Collection collectionOfCMap(std::string_view name) {
    const PredefinedCMap* e = findCMap(name);
    return e ? fromOrdering(e->ordering) : Collection::None;
}

// Text some writers store as its hex digits (encrypted that way, so never decoded on reading).
static std::string unhex(std::string_view s) {
    if (s.empty() || s.size() % 2) return std::string(s);
    std::string r;
    for (size_t i = 0; i < s.size(); i += 2) {
        auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        const int a = v(s[i]), b = v(s[i + 1]);
        if (a < 0 || b < 0) return std::string(s);
        r.push_back(char(a << 4 | b));
    }
    return r;
}

Collection collectionOf(std::string_view registry, std::string_view ordering) {
    if (registry == "Adobe") return fromOrdering(ordering);
    return unhex(registry) == "Adobe" ? fromOrdering(unhex(ordering)) : Collection::None;
}

Collection collectionOfFontName(std::string_view name) {
    if (const size_t plus = name.find('+'); plus == 6) name.remove_prefix(7);  // subset tag
    struct Known { const char* prefix; Collection c; };
    static constexpr Known kKnown[] = {
        {"Ryumin", Collection::Japan1},      {"GothicBBB", Collection::Japan1}, {"HeiseiMin", Collection::Japan1},
        {"HeiseiKakuGo", Collection::Japan1}, {"KozMin", Collection::Japan1},   {"KozGo", Collection::Japan1},
        {"MS-Mincho", Collection::Japan1},   {"MS-Gothic", Collection::Japan1}, {"MS-PMincho", Collection::Japan1},
        {"MS-PGothic", Collection::Japan1},  {"STSong", Collection::GB1},       {"STHeiti", Collection::GB1},
        {"STKaiti", Collection::GB1},        {"AdobeSongStd", Collection::GB1}, {"AdobeHeitiStd", Collection::GB1},
        {"MSung", Collection::CNS1},         {"MHei", Collection::CNS1},        {"AdobeMingStd", Collection::CNS1},
        {"HYSMyeongJo", Collection::Korea1}, {"HYGoThic", Collection::Korea1},  {"AdobeMyungjoStd", Collection::Korea1},
    };
    for (const Known& k : kKnown)
        if (name.substr(0, std::strlen(k.prefix)) == k.prefix) return k.c;
    return Collection::None;
}

char32_t cidUnicode(Collection c, uint32_t cid) {
    if (c == Collection::None) return 0;
    UniTable& t = g_uni[size_t(c)];
    std::call_once(t.once, [&] {
        const char* ord = c == Collection::GB1 ? "GB1" : c == Collection::CNS1 ? "CNS1" : c == Collection::Japan1 ? "Japan1" : "Korea1";
        for (const CidToUnicode& e : kCidToUnicode) {
            if (std::strcmp(e.ordering, ord) != 0) continue;
            std::vector<uint8_t> raw(size_t(e.count) * 4);
            if (!inflate(e.data, e.size, raw.data(), raw.size())) return;
            t.v.resize(e.count);
            uint32_t prev = 0;
            for (size_t i = 0; i < e.count; ++i) {  // deltas: low halves, then high halves
                const uint32_t lo = raw[2 * i] | uint32_t(raw[2 * i + 1]) << 8;
                const size_t h = 2 * size_t(e.count) + 2 * i;
                const uint32_t d = lo | (uint32_t(raw[h]) | uint32_t(raw[h + 1]) << 8) << 16;
                prev += d;
                t.v[i] = prev;
            }
        }
    });
    return cid < t.v.size() ? char32_t(t.v[cid]) : 0;
}

std::vector<FontFile> cjkFontCandidates(Collection c, bool serif, const std::string& fontDir) {
    // Noto CJK collections hold the languages in this order: JP, KR, SC, TC, HK.
    const int noto = c == Collection::Japan1 ? 0 : c == Collection::Korea1 ? 1 : c == Collection::GB1 ? 2 : 3;
    const char* lang = c == Collection::Japan1 ? "JP" : c == Collection::Korea1 ? "KR" : c == Collection::GB1 ? "SC" : "TC";
    const std::string style = serif ? "Serif" : "Sans";
    std::vector<FontFile> out;
    auto dir = [&](const std::string& d) {
        if (d.empty()) return;
        out.push_back({d + "/Noto" + style + lang + "-Regular.otf", 0});
        out.push_back({d + "/Noto" + style + lang + "-Regular.ttf", 0});
        out.push_back({d + "/Noto" + style + "CJK" + std::string(1, char(lang[0] + 32)) + char(lang[1] + 32) + "-Regular.otf", 0});
        out.push_back({d + "/Noto" + style + "CJK-Regular.ttc", noto});
        out.push_back({d + "/Source Han " + style + ".ttc", noto});
    };
    dir(fontDir);
#if defined(__APPLE__)
    if (c == Collection::Japan1) {
        if (serif) out.push_back({"/System/Library/Fonts/\xE3\x83\x92\xE3\x83\xA9\xE3\x82\xAE\xE3\x83\x8E\xE6\x98\x8E\xE6\x9C\x9D ProN.ttc", 0});
        out.push_back({"/System/Library/Fonts/\xE3\x83\x92\xE3\x83\xA9\xE3\x82\xAE\xE3\x83\x8E\xE8\xA7\x92\xE3\x82\xB4\xE3\x82\xB7\xE3\x83\x83\xE3\x82\xAF W3.ttc", 0});
    } else if (c == Collection::GB1) {
        if (serif) out.push_back({"/System/Library/Fonts/Supplemental/Songti.ttc", 0});
        out.push_back({"/System/Library/Fonts/Hiragino Sans GB.ttc", 0});
        out.push_back({"/System/Library/Fonts/STHeiti Light.ttc", 0});
    } else if (c == Collection::CNS1) {
        if (serif) out.push_back({"/System/Library/Fonts/Supplemental/Songti.ttc", 0});
        out.push_back({"/System/Library/Fonts/STHeiti Light.ttc", 0});
    } else {
        if (serif) out.push_back({"/System/Library/Fonts/Supplemental/AppleMyungjo.ttf", 0});
        out.push_back({"/System/Library/Fonts/AppleSDGothicNeo.ttc", 0});
    }
#elif defined(_WIN32)
    const std::string w = "C:/Windows/Fonts/";
    if (c == Collection::Japan1) {
        if (serif) { out.push_back({w + "yumin.ttf", 0}); out.push_back({w + "msmincho.ttc", 0}); }
        out.push_back({w + "YuGothR.ttc", 0}); out.push_back({w + "meiryo.ttc", 0}); out.push_back({w + "msgothic.ttc", 0});
    } else if (c == Collection::GB1) {
        if (serif) out.push_back({w + "simsun.ttc", 0});
        out.push_back({w + "msyh.ttc", 0}); out.push_back({w + "simhei.ttf", 0});
    } else if (c == Collection::CNS1) {
        if (serif) out.push_back({w + "mingliu.ttc", 0});
        out.push_back({w + "msjh.ttc", 0});
    } else {
        if (serif) out.push_back({w + "batang.ttc", 0});
        out.push_back({w + "malgun.ttf", 0}); out.push_back({w + "gulim.ttc", 0});
    }
#else
    // Android, then the usual Linux places.
    dir("/system/fonts");
    for (const char* d : {"/usr/share/fonts/opentype/noto", "/usr/share/fonts/noto-cjk", "/usr/share/fonts/google-noto-cjk",
                          "/usr/share/fonts/noto", "/usr/share/fonts/truetype/noto"})
        dir(d);
#endif
    if (serif) {  // then the sans faces
        for (FontFile& f : cjkFontCandidates(c, false, fontDir)) out.push_back(std::move(f));
    }
    return out;
}

}  // namespace leyenda
