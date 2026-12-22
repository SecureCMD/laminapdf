// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/fonts.h"

#include <cmath>

#include "nav/nav.h"
#include "syntax/document.h"

namespace leyenda {

namespace {

constexpr size_t kMaxFonts = 1 << 16;
constexpr size_t kMaxVisits = 1 << 20;
constexpr int kMaxDepth = 32;

std::string nameOf(Document& doc, const Obj* o) {
    if (!o) return {};
    const Obj v = doc.resolve(*o);
    return v.t == ObjType::Name ? nameString(v.str()) : std::string();
}

bool hasSubsetPrefix(const std::string& n) {
    if (n.size() < 8 || n[6] != '+') return false;
    for (size_t i = 0; i < 6; ++i)
        if (n[i] < 'A' || n[i] > 'Z') return false;
    return true;
}

}  // namespace

FontInfo readFont(Document& doc, const Dict* fd) {
    FontInfo f;
    if (!fd) return f;
    const std::string subtype = nameOf(doc, fd->get("Subtype"));
    std::string raw = nameOf(doc, fd->get("BaseFont"));
    const Dict* desc = nullptr;
    if (subtype == "Type0") {
        f.composite = true;
        f.type = FontInfo::Type0;
        const Dict* cid = nullptr;
        if (const Obj* df = fd->get("DescendantFonts")) {
            const Obj arr = doc.resolve(*df);
            if (arr.t == ObjType::Arr && !arr.a->v.empty()) cid = doc.dictOf(arr.a->v[0]);
            else cid = doc.dictOf(arr);  // a dictionary instead of an array
        }
        if (cid) {
            const std::string st = nameOf(doc, cid->get("Subtype"));
            if (st == "CIDFontType0") f.type = FontInfo::CIDType0;
            else if (st == "CIDFontType2") f.type = FontInfo::CIDType2;
            if (const Obj* d = cid->get("FontDescriptor")) desc = doc.dictOf(*d);
            if (raw.empty()) raw = nameOf(doc, cid->get("BaseFont"));
        }
    } else {
        if (subtype == "Type1") f.type = FontInfo::Type1;
        else if (subtype == "MMType1") f.type = FontInfo::MMType1;
        else if (subtype == "TrueType") f.type = FontInfo::TrueType;
        else if (subtype == "Type3") f.type = FontInfo::Type3;
        if (const Obj* d = fd->get("FontDescriptor")) desc = doc.dictOf(*d);
        if (raw.empty() && f.type == FontInfo::Type3) raw = nameOf(doc, fd->get("Name"));
    }
    f.subset = hasSubsetPrefix(raw);
    f.name = f.subset ? raw.substr(7) : raw;
    f.baseName = raw.size() > 7 && raw[6] == '+' ? raw.substr(7) : raw;
    if (desc) {
        if (const Obj* fl = desc->get("Flags")) {
            const double v = doc.resolve(*fl).num();
            f.flags = std::isfinite(v) && v >= -2147483648.0 && v <= 4294967295.0 ? int(int64_t(v)) : 0;
        }
        for (const char* k : {"FontFile", "FontFile2", "FontFile3"}) {
            const Obj* ff = desc->get(k);
            const Obj o = ff ? doc.resolve(*ff) : Obj();
            if (o.t != ObjType::Strm) continue;
            f.embedded = true;
            if (std::string(k) == "FontFile3" && nameOf(doc, o.s->dict->get("Subtype")) == "OpenType")
                f.type = FontInfo::OpenType;
            break;
        }
    }
    if (f.type == FontInfo::Type3) f.embedded = true;
    if (const Obj* e = fd->get("Encoding")) {
        const Obj v = doc.resolve(*e);
        if (v.t == ObjType::Name) {
            f.encoding = nameString(v.str());
        } else if (v.t == ObjType::Strm) {
            f.encoding = nameOf(doc, v.s->dict->get("CMapName"));
            if (f.encoding.empty()) f.encoding = "custom";
        } else if (v.t == ObjType::Dct) {
            const Obj* d = v.d->get("Differences");
            const Obj diff = d ? doc.resolve(*d) : Obj();
            if (diff.t == ObjType::Arr && !diff.a->v.empty()) f.encoding = "custom";
            else f.encoding = nameOf(doc, v.d->get("BaseEncoding"));
        }
    }
    return f;
}

void FontCollector::addPage(const Page& page, int index) {
    resources(page.resources, index, 0);
    const Dict* pd = page.dict;
    const Obj* an = pd ? pd->get("Annots") : nullptr;
    const Obj annots = an ? doc_.resolve(*an) : Obj();
    if (annots.t != ObjType::Arr) return;
    for (const Obj& a : annots.a->v) {
        const Dict* ad = doc_.dictOf(a);
        const Obj* ap = ad ? ad->get("AP") : nullptr;
        const Dict* apd = ap ? doc_.dictOf(*ap) : nullptr;
        if (!apd) continue;
        for (const char* k : {"N", "R", "D"}) {
            const Obj* e = apd->get(k);
            if (!e) continue;
            const Obj v = doc_.resolve(*e);
            if (v.t == ObjType::Strm) content(v, index, 0);
            else if (v.t == ObjType::Dct)  // appearance states
                for (const auto& state : v.d->v) content(state.second, index, 0);
        }
    }
}

void FontCollector::addResources(const Dict* res, int page) { resources(res, page, 0); }

void FontCollector::resources(const Dict* res, int page, int depth) {
    if (!res || depth > kMaxDepth || seen_.size() >= kMaxVisits || !seen_.insert(res).second) return;
    auto each = [&](const char* key, auto&& fn) {
        const Obj* o = res->get(key);
        const Dict* d = o ? doc_.dictOf(*o) : nullptr;
        if (d)
            for (const auto& entry : d->v) fn(entry.second);
    };
    each("Font", [&](const Obj& v) { font(v, page, depth); });
    each("XObject", [&](const Obj& v) { content(v, page, depth + 1); });
    each("Pattern", [&](const Obj& v) { content(v, page, depth + 1); });
    each("ExtGState", [&](const Obj& v) {
        const Dict* gs = doc_.dictOf(v);
        if (!gs) return;
        if (const Obj* fo = gs->get("Font")) {  // [font size]
            const Obj fa = doc_.resolve(*fo);
            if (fa.t == ObjType::Arr && !fa.a->v.empty()) font(fa.a->v[0], page, depth);
        }
        if (const Obj* sm = gs->get("SMask"))
            if (const Dict* smd = doc_.dictOf(*sm))
                if (const Obj* g = smd->get("G")) content(*g, page, depth + 1);
    });
}

void FontCollector::content(const Obj& o, int page, int depth) {
    const Dict* d = doc_.dictOf(o);
    if (!d || depth > kMaxDepth || seen_.size() >= kMaxVisits || !seen_.insert(d).second) return;
    if (const Obj* r = d->get("Resources")) resources(doc_.dictOf(*r), page, depth);
}

void FontCollector::font(const Obj& o, int page, int depth) {
    const Dict* fd = doc_.dictOf(o);
    if (!fd || fonts_.size() >= kMaxFonts || !fontSeen_.insert(fd).second) return;
    fonts_.push_back(readFont(doc_, fd));
    fonts_.back().page = page;
    if (fonts_.back().type == FontInfo::Type3)
        if (const Obj* r = fd->get("Resources")) resources(doc_.dictOf(*r), page, depth + 1);
}

}  // namespace leyenda
