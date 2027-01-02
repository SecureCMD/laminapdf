#include "font/system_fonts.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <tuple>

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreText/CoreText.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwrite.h>
#elif !defined(__ANDROID__)
#include <dlfcn.h>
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
    const size_t cut = comma != std::string::npos ? comma : dash;
    if (cut != std::string::npos) {
        // Only words of style there: "Helvetica-Narrow" and "Arial-Light" are not faces of Helvetica and Arial.
        std::string style = normName(fam.substr(cut));
        for (bool more = true; more;) {
            more = false;
            for (const char* w : {"bold", "italic", "oblique", "regular", "roman", "normal", "psmt", "ps", "mt"})
                if (style.rfind(w, 0) == 0) {
                    style.erase(0, std::char_traits<char>::length(w));
                    more = true;
                    break;
                }
        }
        if (style.empty()) fam.resize(cut);
    } else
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

// The font files right inside a folder.
void fontFilesIn(const std::string& dir, std::vector<std::string>& files) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root(std::u8string(reinterpret_cast<const char8_t*>(dir.data()), dir.size()));
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".otc") {
            const std::u8string p = it->path().u8string();
            files.emplace_back(p.begin(), p.end());
        }
    }
}

// The faces of a font file, by the names the file gives.
// With 'marks', also what each one is: kPlain when its bold mark agrees with its weight, kVariable when it stands for
// more faces than itself.
constexpr uint8_t kPlain = 1, kVariable = 2;

void facesIn(FT_Library lib, const std::string& path, std::vector<SystemFace>& out, std::vector<uint8_t>* marks = nullptr) {
    FT_Long count = 1;
    for (FT_Long i = 0; i < count; ++i) {
        FT_Face face = nullptr;
        if (FT_New_Face(lib, path.c_str(), i, &face) != 0) break;
        count = face->num_faces;
        const char* ps = FT_Get_Postscript_Name(face);
        if (ps && face->family_name) {
            const bool bold = (face->style_flags & FT_STYLE_FLAG_BOLD) != 0;
            out.push_back({path, ps, face->family_name, bold, (face->style_flags & FT_STYLE_FLAG_ITALIC) != 0});
            if (marks) {
                auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(face, FT_SFNT_OS2));
                const int w = os2 && os2->version != 0xFFFF ? os2->usWeightClass : 0;
                const bool variable = (face->style_flags >> 16) != 0;
                marks->push_back(variable ? kVariable : (bold ? w == 700 : w == 400 || w == 500) ? kPlain : 0);
            }
        }
        FT_Done_Face(face);
    }
}

// Every face in a folder's font files.
void listFolder(const std::string& dir, std::vector<SystemFace>& out) {
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) return;
    std::vector<std::string> files;
    fontFilesIn(dir, files);
    std::sort(files.begin(), files.end());  // the same order on every run
    for (const std::string& path : files) facesIn(lib, path, out);
    FT_Done_FreeType(lib);
}

class FolderSource : public ListedSource {
public:
    explicit FolderSource(std::string dir) : dir_(std::move(dir)) {}

protected:
    void list(std::vector<SystemFace>& out) override { listFolder(dir_, out); }

private:
    std::string dir_;
};

#if defined(__APPLE__) || defined(__ANDROID__)
// Listing every installed font costs a process tens of milliseconds. Most fonts are in a file named after their family,
// so those files are tried first, and the list only when they do not settle it.
class NamedFileSource : public ListedSource {
public:
    // The first 'added' folders hold fonts added to the system's own.
    NamedFileSource(std::vector<std::string> folders, size_t added) : folders_(std::move(folders)), added_(added) {}

    std::vector<SystemFace> candidates(const FontQuery& q) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = byFile_.find({q.psKey, q.familyKey, q.bold, q.italic});
            if (it == byFile_.end()) {
                if (byFile_.size() >= 256) byFile_.clear();
                it = byFile_.emplace(Key{q.psKey, q.familyKey, q.bold, q.italic}, fromFiles(q)).first;
            }
            if (it->second.settled) return it->second.faces;
        }
        return ListedSource::candidates(q);
    }

private:
    using Key = std::tuple<std::string, std::string, bool, bool>;
    static constexpr size_t kMaxFiles = 64, kMaxAkin = 192, kMaxAdded = 64;

protected:
    // Whether the files that hold this name's family are known to be named otherwise.
    virtual bool elsewhere(const std::string&) const { return false; }

private:
    struct Answer {
        bool settled = false;  // false: the list has to say
        std::vector<SystemFace> faces;
    };

    // What the font files say of the query: the one face that answers it, or that none does. Not settled when there
    // is more than one, or a family of other styles than regular, bold and italic (the files' marks do not tell its
    // faces apart as the system does).
    Answer fromFiles(const FontQuery& q) {
        if (q.familyKey.size() < 3 || elsewhere(q.psKey)) return {};
        if (!listed_) {
            listed_ = true;
            for (size_t i = 0; i < folders_.size(); ++i) {
                std::vector<std::string> files;
                fontFilesIn(folders_[i], files);
                for (std::string& f : files) {
                    const size_t slash = f.rfind('/') + 1;
                    std::string key = normName(f.substr(slash, f.rfind('.') - slash));
                    files_.push_back({std::move(key), std::move(f), i < added_});
                }
            }
        }
        // Files named as the family, then those whose name begins with it, and last those that share its first letters
        // ("ArialHB" holds Arial Hebrew).
        std::vector<const std::string*> exact, named, akin, other;
        for (const File& f : files_) {
            if (f.key.compare(0, q.familyKey.size(), q.familyKey) == 0)
                (f.key.size() == q.familyKey.size() ? exact : named).push_back(&f.path);
            else if (f.key.size() >= 3 && f.key.compare(0, 4, q.familyKey, 0, 4) == 0)
                akin.push_back(&f.path);
            else if (f.added)
                other.push_back(&f.path);
        }
        if (exact.size() + named.size() > kMaxFiles || akin.size() > kMaxAkin) return {};
        FT_Library lib = nullptr;
        if (FT_Init_FreeType(&lib) != 0) return {};
        std::vector<SystemFace> faces;
        std::vector<uint8_t> marks;
        Answer out;
        auto byName = [&] {
            for (const SystemFace& f : faces)
                if (normName(f.psName) == q.psKey) out.faces.push_back(f);
            return !out.faces.empty();
        };
        bool classic = true;
        auto byFamily = [&] {
            int styles = 0;  // the styles seen, a bit for each
            for (size_t i = 0; i < faces.size(); ++i) {
                const SystemFace& f = faces[i];
                if (normName(f.family) != q.familyKey) continue;
                const int style = 1 << (int(f.bold) + 2 * int(f.italic));
                classic = classic && marks[i] == kPlain && !(styles & style);
                styles |= style;
                if (f.bold == q.bold && f.italic == q.italic) out.faces.push_back(f);
            }
            if (styles) classic = classic && (styles & 3) == 3;  // regular and bold both there
            return styles != 0;
        };
        for (const std::string* path : exact) facesIn(lib, *path, faces, &marks);
        if (!byName()) {
            for (const std::string* path : named) facesIn(lib, *path, faces, &marks);
            bool found = byName() || byFamily();
            if (!found) {
                for (const std::string* path : akin) facesIn(lib, *path, faces, &marks);
                found = byName();
                // A family in a file of another name, or a style of a variable font: the list tells them apart.
                for (size_t i = 0; i < faces.size() && !found && classic; ++i) {
                    const std::string fam = normName(faces[i].family);
                    classic = fam != q.familyKey && (marks[i] != kVariable || q.psKey.compare(0, fam.size(), fam) != 0);
                }
                found = found || !classic;
            }
            if (!found) {
                // Fonts a user adds may be in files of any name. Few: all are read, once.
                if (other.size() > kMaxAdded) {
                    classic = false;
                } else {
                    if (!addedRead_) {
                        addedRead_ = true;
                        for (const File& f : files_)
                            if (f.added) facesIn(lib, f.path, addedFaces_, &addedMarks_);
                    }
                    faces = addedFaces_;
                    marks = addedMarks_;
                    if (!byName()) byFamily();
                }
            }
        }
        FT_Done_FreeType(lib);
        out.settled = classic && out.faces.size() <= 1;
        if (!out.settled) out.faces.clear();
        return out;
    }

    struct File {
        std::string key, path;  // the file's name, as a key
        bool added;             // in a folder for fonts added to the system's
    };
    const std::vector<std::string> folders_;
    std::mutex mu_;
    bool listed_ = false;
    const size_t added_;
    std::vector<File> files_;
    bool addedRead_ = false;
    std::vector<SystemFace> addedFaces_;  // of every added file, once one is asked for
    std::vector<uint8_t> addedMarks_;
    std::map<Key, Answer> byFile_;
};

#endif

#if defined(__APPLE__)
std::string utf8(CFStringRef s) {
    if (!s) return {};
    const CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    std::string out(size_t(n), '\0');
    if (!CFStringGetCString(s, out.data(), n, kCFStringEncodingUTF8)) return {};
    out.resize(std::char_traits<char>::length(out.c_str()));
    return out;
}

class CoreTextSource : public NamedFileSource {
public:
    CoreTextSource() : NamedFileSource(folders(), 2) {}

private:
    bool elsewhere(const std::string& key) const override {
        for (const char* w : {"diwanmishafi", "gb18030", "granthasangam", "heiti", "hira", "monotypegurmukhi", "pingfang", "stsong"})
            if (key.rfind(w, 0) == 0) return true;
        return false;
    }

    static std::vector<std::string> folders() {
        const char* home = std::getenv("HOME");
        return {std::string(home ? home : "") + "/Library/Fonts", "/Library/Fonts", "/System/Library/Fonts",
                "/System/Library/Fonts/Supplemental"};
    }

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
#elif defined(_WIN32)
std::string utf8(const wchar_t* w, size_t n) {
    if (!n) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, int(n), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(std::max(len, 0)), '\0');
    if (len > 0) WideCharToMultiByte(CP_UTF8, 0, w, int(n), out.data(), len, nullptr, nullptr);
    return out;
}

template <class T>
struct Com {  // releases a COM pointer
    T* p = nullptr;
    ~Com() {
        if (p) p->Release();
    }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// The English (else first) string of a localized list.
std::string firstString(IDWriteLocalizedStrings* s) {
    if (!s || !s->GetCount()) return {};
    UINT32 i = 0;
    BOOL found = FALSE;
    if (FAILED(s->FindLocaleName(L"en-us", &i, &found)) || !found) i = 0;
    UINT32 n = 0;
    if (FAILED(s->GetStringLength(i, &n))) return {};
    std::wstring w(size_t(n) + 1, L'\0');
    if (FAILED(s->GetString(i, w.data(), n + 1))) return {};
    return utf8(w.data(), n);
}

// The families are listed by name once. A query opens those its name could belong to, and the others only when none of
// them has the face: opening every face takes far longer than reading the names.
class DirectWriteSource : public SystemFontSource {
public:
    std::vector<SystemFace> candidates(const FontQuery& q) override {
        std::lock_guard<std::mutex> lk(mu_);
        if (!listed_) {
            listed_ = true;
            list();
        }
        std::vector<SystemFace> out;
        for (const bool rest : {false, true}) {
            for (Family& f : families_) {
                const bool nameMatch = !f.key.empty() && ((!q.psKey.empty() && q.psKey.compare(0, f.key.size(), f.key) == 0) ||
                                                          (!q.familyKey.empty() && f.key == q.familyKey));
                if (nameMatch == rest) continue;
                if (!f.opened) {
                    f.opened = true;
                    open(f);
                }
                for (const SystemFace& face : f.faces)
                    if ((!q.psKey.empty() && normName(face.psName) == q.psKey) ||
                        (!q.familyKey.empty() && normName(face.family) == q.familyKey))
                        out.push_back(face);
            }
            if (pickFace(out, q)) break;
        }
        return out;
    }

private:
    struct Family {
        UINT32 index = 0;
        std::string name, key;
        bool opened = false;
        std::vector<SystemFace> faces;
    };

    void list() {
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(&factory_))))
            return;
        if (FAILED(factory_->GetSystemFontCollection(&fonts_, FALSE))) return;
        for (UINT32 i = 0, nf = fonts_->GetFontFamilyCount(); i < nf; ++i) {
            Com<IDWriteFontFamily> fam;
            if (FAILED(fonts_->GetFontFamily(i, &fam))) continue;
            Com<IDWriteLocalizedStrings> names;
            Family f;
            f.index = i;
            f.name = SUCCEEDED(fam->GetFamilyNames(&names)) ? firstString(names.p) : std::string();
            f.key = normName(f.name);
            families_.push_back(std::move(f));
        }
    }

    void open(Family& family) {
        Com<IDWriteFontFamily> fam;
        if (FAILED(fonts_->GetFontFamily(family.index, &fam))) return;
        for (UINT32 j = 0, n = fam->GetFontCount(); j < n; ++j) {
            Com<IDWriteFont> font;
            if (FAILED(fam->GetFont(j, &font)) || font->GetSimulations() != DWRITE_FONT_SIMULATIONS_NONE) continue;
            SystemFace f;
            f.family = family.name;
            f.bold = font->GetWeight() >= DWRITE_FONT_WEIGHT_SEMI_BOLD;
            f.italic = font->GetStyle() != DWRITE_FONT_STYLE_NORMAL;
            Com<IDWriteLocalizedStrings> ps;
            BOOL has = FALSE;
            if (SUCCEEDED(font->GetInformationalStrings(DWRITE_INFORMATIONAL_STRING_POSTSCRIPT_NAME, &ps, &has)) && has)
                f.psName = firstString(ps.p);
            Com<IDWriteFontFace> face;
            UINT32 files = 1;
            Com<IDWriteFontFile> file;
            if (FAILED(font->CreateFontFace(&face)) || FAILED(face->GetFiles(&files, &file)) || !file) continue;
            const void* key = nullptr;
            UINT32 keySize = 0;
            Com<IDWriteFontFileLoader> loader;
            Com<IDWriteLocalFontFileLoader> local;
            if (FAILED(file->GetReferenceKey(&key, &keySize)) || FAILED(file->GetLoader(&loader)) ||
                FAILED(loader->QueryInterface(__uuidof(IDWriteLocalFontFileLoader), reinterpret_cast<void**>(&local))))
                continue;  // not a file on this machine
            UINT32 len = 0;
            if (FAILED(local->GetFilePathLengthFromKey(key, keySize, &len))) continue;
            std::wstring path(size_t(len) + 1, L'\0');
            if (FAILED(local->GetFilePathFromKey(key, keySize, path.data(), len + 1))) continue;
            f.path = utf8(path.data(), len);
            // FreeType opens files by narrow name: only paths it can read that way.
            const bool ascii = std::all_of(f.path.begin(), f.path.end(), [](char c) { return (unsigned char)c < 0x80; });
            if (ascii && !f.psName.empty()) family.faces.push_back(std::move(f));
        }
    }

    std::mutex mu_;
    bool listed_ = false;
    Com<IDWriteFactory> factory_;
    Com<IDWriteFontCollection> fonts_;
    std::vector<Family> families_;
};
#elif defined(__ANDROID__)
class AndroidSource : public NamedFileSource {
public:
    AndroidSource() : NamedFileSource({kDir}, 0) {}

protected:
    void list(std::vector<SystemFace>& out) override { listFolder(kDir, out); }

private:
    static constexpr const char* kDir = "/system/fonts";
};
#else
// fontconfig, loaded when the program runs: a system without it has no installed fonts to offer.
class FontconfigSource : public ListedSource {
protected:
    void list(std::vector<SystemFace>& out) override {
        void* lib = dlopen("libfontconfig.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) return;
        using Config = void;
        using Pattern = void;
        struct FontSet {
            int nfont, sfont;
            Pattern** fonts;
        };
        using ObjectSet = void;
        auto initLoad = reinterpret_cast<Config* (*)()>(dlsym(lib, "FcInitLoadConfigAndFonts"));
        auto patCreate = reinterpret_cast<Pattern* (*)()>(dlsym(lib, "FcPatternCreate"));
        auto patDestroy = reinterpret_cast<void (*)(Pattern*)>(dlsym(lib, "FcPatternDestroy"));
        auto osBuild = reinterpret_cast<ObjectSet* (*)(const char*, ...)>(dlsym(lib, "FcObjectSetBuild"));
        auto osDestroy = reinterpret_cast<void (*)(ObjectSet*)>(dlsym(lib, "FcObjectSetDestroy"));
        auto fontList = reinterpret_cast<FontSet* (*)(Config*, Pattern*, ObjectSet*)>(dlsym(lib, "FcFontList"));
        auto setDestroy = reinterpret_cast<void (*)(FontSet*)>(dlsym(lib, "FcFontSetDestroy"));
        auto getString = reinterpret_cast<int (*)(const Pattern*, const char*, int, const unsigned char**)>(
            dlsym(lib, "FcPatternGetString"));
        auto getInteger = reinterpret_cast<int (*)(const Pattern*, const char*, int, int*)>(dlsym(lib, "FcPatternGetInteger"));
        auto configDestroy = reinterpret_cast<void (*)(Config*)>(dlsym(lib, "FcConfigDestroy"));
        if (!initLoad || !patCreate || !patDestroy || !osBuild || !osDestroy || !fontList || !setDestroy || !getString ||
            !getInteger || !configDestroy) {
            dlclose(lib);
            return;
        }
        constexpr int kMatch = 0, kWeightSemibold = 180, kSlantRoman = 0;  // fontconfig's values
        Config* cfg = initLoad();
        Pattern* pat = cfg ? patCreate() : nullptr;
        ObjectSet* os = pat ? osBuild("file", "postscriptname", "family", "weight", "slant", static_cast<char*>(nullptr)) : nullptr;
        FontSet* set = os ? fontList(cfg, pat, os) : nullptr;
        for (int i = 0; set && i < set->nfont; ++i) {
            const Pattern* p = set->fonts[i];
            const unsigned char *file = nullptr, *ps = nullptr, *fam = nullptr;
            int weight = 80, slant = kSlantRoman;
            if (getString(p, "file", 0, &file) != kMatch || getString(p, "postscriptname", 0, &ps) != kMatch ||
                getString(p, "family", 0, &fam) != kMatch)
                continue;
            getInteger(p, "weight", 0, &weight);
            getInteger(p, "slant", 0, &slant);
            out.push_back({reinterpret_cast<const char*>(file), reinterpret_cast<const char*>(ps),
                           reinterpret_cast<const char*>(fam), weight >= kWeightSemibold, slant != kSlantRoman});
        }
        if (set) setDestroy(set);
        if (os) osDestroy(os);
        if (pat) patDestroy(pat);
        if (cfg) configDestroy(cfg);
        // The library stays loaded: unloading fontconfig is not safe while others in the process use it.
        std::sort(out.begin(), out.end(), [](const SystemFace& a, const SystemFace& b) { return a.path < b.path; });
    }
};
#endif

}  // namespace

std::shared_ptr<SystemFontSource> platformFontSource() {
    // Listed once a process.
#if defined(__APPLE__)
    static const std::shared_ptr<SystemFontSource> s = std::make_shared<CoreTextSource>();
#elif defined(_WIN32)
    static const std::shared_ptr<SystemFontSource> s = std::make_shared<DirectWriteSource>();
#elif defined(__ANDROID__)
    static const std::shared_ptr<SystemFontSource> s = std::make_shared<AndroidSource>();
#else
    static const std::shared_ptr<SystemFontSource> s = std::make_shared<FontconfigSource>();
#endif
    return s;
}

std::shared_ptr<SystemFontSource> folderFontSource(std::string dir) { return std::make_shared<FolderSource>(std::move(dir)); }

}  // namespace leyenda
