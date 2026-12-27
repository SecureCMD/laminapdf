#include "font/system_fonts.h"

#include <algorithm>
#include <filesystem>
#include <mutex>

#include <ft2build.h>
#include FT_FREETYPE_H

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>
#endif

namespace leyenda {

std::string normName(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') out += char(c - 'A' + 'a');
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    return out;
}

namespace {
bool endsWith(const std::string& s, const std::string& t) {
    return s.size() > t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0;
}
}  // namespace

FontQuery parseFontName(const std::string& baseName, bool bold, bool italic) {
    FontQuery q;
    q.psKey = normName(baseName);
    q.bold = bold;
    q.italic = italic;
    // The family part: before ",Style" or "-Style"; without either, the name less a style word at its end.
    std::string fam = baseName;
    const size_t comma = fam.find(',');
    const size_t dash = fam.find('-');
    if (comma != std::string::npos) fam.resize(comma);
    else if (dash != std::string::npos) fam.resize(dash);
    else
        for (const char* w : {"BoldItalic", "BoldOblique", "Bold", "Italic", "Oblique", "Regular"})
            if (endsWith(fam, w)) {
                fam.resize(fam.size() - std::string(w).size());
                break;
            }
    // Writers' marks on PostScript names: "ArialMT", "TimesNewRomanPSMT", "TimesNewRomanPS".
    for (const char* w : {"PSMT", "PS", "MT"})
        if (endsWith(fam, w)) {
            fam.resize(fam.size() - std::string(w).size());
            break;
        }
    q.familyKey = normName(fam);
    return q;
}

const SystemFace* pickFace(const std::vector<SystemFace>& faces, const FontQuery& q) {
    if (q.psKey.empty() && q.familyKey.empty()) return nullptr;
    for (const SystemFace& f : faces)
        if (!q.psKey.empty() && normName(f.psName) == q.psKey) return &f;
    for (const SystemFace& f : faces)
        if (!q.familyKey.empty() && normName(f.family) == q.familyKey && f.bold == q.bold && f.italic == q.italic)
            return &f;
    return nullptr;
}

namespace {

// Faces listed once, on first use; the candidates for a query filtered from them.
class ListedSource : public SystemFontSource {
public:
    std::vector<SystemFace> candidates(const FontQuery& q) override {
        std::call_once(once_, [&] { list(faces_); });
        std::vector<SystemFace> out;
        for (const SystemFace& f : faces_)
            if ((!q.psKey.empty() && normName(f.psName) == q.psKey) ||
                (!q.familyKey.empty() && normName(f.family) == q.familyKey))
                out.push_back(f);
        return out;
    }

protected:
    virtual void list(std::vector<SystemFace>& out) = 0;

private:
    std::once_flag once_;
    std::vector<SystemFace> faces_;
};

class FolderSource : public ListedSource {
public:
    explicit FolderSource(std::string dir) : dir_(std::move(dir)) {}

protected:
    void list(std::vector<SystemFace>& out) override {
        namespace fs = std::filesystem;
        FT_Library lib = nullptr;
        if (FT_Init_FreeType(&lib) != 0) return;
        std::error_code ec;
        std::vector<std::string> files;
        const fs::path root(std::u8string(reinterpret_cast<const char8_t*>(dir_.data()), dir_.size()));
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::string ext = it->path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".otc") {
                const std::u8string p = it->path().u8string();
                files.emplace_back(p.begin(), p.end());
            }
        }
        std::sort(files.begin(), files.end());  // the same order on every run
        for (const std::string& path : files) {
            FT_Long count = 1;
            for (FT_Long i = 0; i < count; ++i) {
                FT_Face face = nullptr;
                if (FT_New_Face(lib, path.c_str(), i, &face) != 0) break;
                count = face->num_faces;
                const char* ps = FT_Get_Postscript_Name(face);
                if (ps && face->family_name)
                    out.push_back({path, ps, face->family_name, (face->style_flags & FT_STYLE_FLAG_BOLD) != 0,
                                   (face->style_flags & FT_STYLE_FLAG_ITALIC) != 0});
                FT_Done_Face(face);
            }
        }
        FT_Done_FreeType(lib);
    }

private:
    std::string dir_;
};

#if defined(__APPLE__)
std::string utf8(CFStringRef s) {
    if (!s) return {};
    const CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string out(size_t(n), '\0');
    if (!CFStringGetCString(s, out.data(), n, kCFStringEncodingUTF8)) return {};
    out.resize(std::char_traits<char>::length(out.c_str()));
    return out;
}

class CoreTextSource : public ListedSource {
protected:
    void list(std::vector<SystemFace>& out) override {
        CTFontCollectionRef all = CTFontCollectionCreateFromAvailableFonts(nullptr);
        if (!all) return;
        CFArrayRef ds = CTFontCollectionCreateMatchingFontDescriptors(all);
        CFRelease(all);
        if (!ds) return;
        for (CFIndex i = 0, n = CFArrayGetCount(ds); i < n; ++i) {
            auto d = static_cast<CTFontDescriptorRef>(CFArrayGetValueAtIndex(ds, i));
            SystemFace f;
            if (auto url = static_cast<CFURLRef>(CTFontDescriptorCopyAttribute(d, kCTFontURLAttribute))) {
                char buf[4096];
                if (CFURLGetFileSystemRepresentation(url, true, reinterpret_cast<UInt8*>(buf), sizeof buf)) f.path = buf;
                CFRelease(url);
            }
            if (auto s = static_cast<CFStringRef>(CTFontDescriptorCopyAttribute(d, kCTFontNameAttribute))) {
                f.psName = utf8(s);
                CFRelease(s);
            }
            if (auto s = static_cast<CFStringRef>(CTFontDescriptorCopyAttribute(d, kCTFontFamilyNameAttribute))) {
                f.family = utf8(s);
                CFRelease(s);
            }
            if (auto t = static_cast<CFDictionaryRef>(CTFontDescriptorCopyAttribute(d, kCTFontTraitsAttribute))) {
                if (auto v = static_cast<CFNumberRef>(CFDictionaryGetValue(t, kCTFontSymbolicTrait))) {
                    uint32_t sym = 0;
                    CFNumberGetValue(v, kCFNumberSInt32Type, &sym);
                    f.bold = (sym & kCTFontTraitBold) != 0;
                    f.italic = (sym & kCTFontTraitItalic) != 0;
                }
                CFRelease(t);
            }
            if (!f.path.empty() && !f.psName.empty() && f.psName[0] != '.') out.push_back(std::move(f));  // ".SF..." are private
        }
        CFRelease(ds);
    }
};
#endif

}  // namespace

std::shared_ptr<SystemFontSource> platformFontSource() {
#if defined(__APPLE__)
    static const std::shared_ptr<SystemFontSource> s = std::make_shared<CoreTextSource>();  // listed once a process
    return s;
#else
    return nullptr;
#endif
}

std::shared_ptr<SystemFontSource> folderFontSource(std::string dir) { return std::make_shared<FolderSource>(std::move(dir)); }

}  // namespace leyenda
