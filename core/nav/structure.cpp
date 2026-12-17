// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/structure.h"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "nav/nav.h"
#include "syntax/document.h"

namespace lamina {

namespace {

constexpr size_t kMaxElements = 1 << 20;
constexpr size_t kMaxItems = 1 << 22;
constexpr int kMaxDepth = 256;

// Standard structure types of PDF 1.7 and 2.0.
bool standardType(std::string_view s) {
    static const std::unordered_set<std::string_view> k = {
        "Document", "DocumentFragment", "Part", "Art", "Sect", "Div", "Aside", "NonStruct", "BlockQuote",
        "Caption", "TOC", "TOCI", "Index", "Private", "P", "Note", "Code", "Title", "FENote", "H", "H1", "H2", "H3",
        "H4", "H5", "H6", "L", "LI", "Lbl", "LBody", "Table", "TR", "TH", "TD", "THead", "TBody", "TFoot", "Span",
        "Quote", "Reference", "BibEntry", "Link", "Annot", "Ruby", "RB", "RT", "RP", "Warichu", "WT", "WP", "Sub",
        "Em", "Strong", "Figure", "Formula", "Form", "Artifact"};
    return k.count(s) != 0;
}

struct Reader {
    Document& doc;
    Structure& out;
    const Dict* roleMap = nullptr;
    std::unordered_set<const Dict*> seen;

    std::string text(const Dict* d, std::string_view key) {
        const Obj* o = d->get(key);
        return o ? textString(doc.resolve(*o)) : std::string();
    }

    std::string mapRole(const std::string& type) {
        std::string t = type;
        for (int i = 0; i < 8; ++i) {
            if (standardType(t)) return t;
            const Obj* m = roleMap ? roleMap->get(t) : nullptr;  // keys are raw names, as is the type
            if (!m) break;
            const Obj v = doc.resolve(*m);
            if (v.t != ObjType::Name) break;
            t = std::string(v.str());
        }
        return standardType(t) ? t : std::string();
    }

    int pageOf(const Dict* d, int inherited) {
        const Obj* pg = d->get("Pg");
        if (!pg) return inherited;
        const int p = doc.pageIndex(*pg);
        return p >= 0 ? p : inherited;
    }

    void layoutBBox(const Dict* d, StructElement& e) {
        const Obj* a = d->get("A");
        if (!a) return;
        const Obj ao = doc.resolve(*a);
        auto tryDict = [&](const Obj& x) {
            const Dict* ad = doc.dictOf(x);
            const Obj* bb = ad ? ad->get("BBox") : nullptr;
            if (!bb || e.hasBBox) return;
            const Obj bo = doc.resolve(*bb);
            if (bo.t != ObjType::Arr || bo.a->v.size() != 4) return;
            double v[4];
            for (int i = 0; i < 4; ++i) {
                const Obj n = doc.resolve(bo.a->v[size_t(i)]);
                if (!n.isNum() || !std::isfinite(n.num())) return;
                v[i] = n.num();
            }
            e.bbox[0] = std::min(v[0], v[2]), e.bbox[1] = std::min(v[1], v[3]);
            e.bbox[2] = std::max(v[0], v[2]), e.bbox[3] = std::max(v[1], v[3]);
            e.hasBBox = true;
        };
        if (ao.t == ObjType::Arr) {
            for (size_t i = 0; i < ao.a->v.size() && i < 64; ++i) tryDict(ao.a->v[i]);  // revision numbers are skipped
        } else {
            tryDict(ao);
        }
    }

    // Adds an element and, depth first, its descendants; returns its index or -1.
    int element(const Dict* d, int parent, int depth, int page, const std::string& lang) {
        if (depth > kMaxDepth || out.elements.size() >= kMaxElements || !seen.insert(d).second) return -1;
        const int me = int(out.elements.size());
        out.elements.emplace_back();
        {
            StructElement& e = out.elements.back();
            if (const Obj* s = d->get("S")) {
                const Obj so = doc.resolve(*s);
                if (so.t == ObjType::Name) e.type = nameString(so.str());
            }
            e.role = mapRole(e.type);
            e.title = text(d, "T");
            e.alt = text(d, "Alt");
            e.actualText = text(d, "ActualText");
            e.expansion = text(d, "E");
            if (const Obj* id = d->get("ID")) {
                const Obj io = doc.resolve(*id);
                if (io.t == ObjType::Str || io.t == ObjType::HexStr) e.id = textString(io);
            }
            std::string l = text(d, "Lang");
            e.lang = l.empty() ? lang : l;
            e.parent = parent;
            e.depth = depth;
            e.page = pageOf(d, page);
            layoutBBox(d, e);
        }
        // Kids: an integer, a dictionary, or an array of them.
        std::vector<Obj> kids;
        if (const Obj* k = d->get("K")) {
            const Obj ko = doc.resolve(*k);
            if (ko.t == ObjType::Arr) {
                for (const Obj& x : ko.a->v) {
                    if (kids.size() >= kMaxItems) break;
                    kids.push_back(x);
                }
            } else {
                kids.push_back(*k);
            }
        }
        if (out.items.size() + kids.size() > kMaxItems) kids.clear();
        const uint32_t first = uint32_t(out.items.size());
        out.items.resize(out.items.size() + kids.size());
        out.elements[size_t(me)].firstItem = first;
        out.elements[size_t(me)].itemCount = uint32_t(kids.size());
        const int myPage = out.elements[size_t(me)].page;
        const std::string myLang = out.elements[size_t(me)].lang;
        size_t used = 0;
        for (const Obj& raw : kids) {
            const Obj k = doc.resolve(raw);
            StructItem it;
            if (k.isNum()) {
                const double v = k.num();
                if (!(v >= 0 && v < 2147483647.0)) continue;
                it.kind = StructItem::Content;
                it.mcid = int32_t(v);
                it.page = myPage;
            } else if (const Dict* kd = doc.dictOf(k)) {
                const Obj* type = kd->get("Type");
                const bool mcr = (type && type->isName("MCR")) || (!kd->get("S") && kd->get("MCID"));
                const bool objr = (type && type->isName("OBJR")) || (!kd->get("S") && kd->get("Obj"));
                if (mcr) {
                    const Obj m = kd->get("MCID") ? doc.resolve(*kd->get("MCID")) : Obj();
                    if (!m.isNum() || !(m.num() >= 0 && m.num() < 2147483647.0)) continue;
                    it.kind = StructItem::Content;
                    it.mcid = int32_t(m.num());
                    it.page = pageOf(kd, myPage);
                    it.inForm = kd->get("Stm") != nullptr;
                } else if (objr) {
                    const Obj* o = kd->get("Obj");
                    if (!o || o->t != ObjType::Ref) continue;
                    it.kind = StructItem::Object;
                    it.obj = o->ref.num;
                    it.page = pageOf(kd, myPage);
                } else {
                    const int c = element(kd, me, depth + 1, myPage, myLang);
                    if (c < 0) continue;
                    it.kind = StructItem::Element;
                    it.element = c;
                }
            } else {
                continue;
            }
            out.items[first + used++] = it;
        }
        // Skipped kids leave unused slots at the end of the block; they are not listed.
        out.elements[size_t(me)].itemCount = uint32_t(used);
        return me;
    }
};

}  // namespace

Structure readStructure(Document& doc) {
    Structure s;
    const Dict* cat = doc.catalog();
    if (!cat) return s;
    if (const Obj* mi = cat->get("MarkInfo"))
        if (const Dict* md = doc.dictOf(*mi))
            if (const Obj* m = md->get("Marked")) s.marked = doc.resolve(*m).t == ObjType::Bool && doc.resolve(*m).b;
    const Obj* root = cat->get("StructTreeRoot");
    const Dict* rd = root ? doc.dictOf(*root) : nullptr;
    if (!rd) return s;
    Reader r{doc, s, nullptr, {}};
    if (const Obj* rm = rd->get("RoleMap")) r.roleMap = doc.dictOf(*rm);
    std::string lang;
    if (const Obj* l = cat->get("Lang")) lang = textString(doc.resolve(*l));
    r.seen.insert(rd);
    if (const Obj* k = rd->get("K")) {
        const Obj ko = doc.resolve(*k);
        std::vector<Obj> top;
        if (ko.t == ObjType::Arr) top.assign(ko.a->v.begin(), ko.a->v.end());
        else top.push_back(*k);
        for (const Obj& t : top)
            if (const Dict* td = doc.dictOf(doc.resolve(t))) r.element(td, -1, 0, -1, lang);
    }
    return s;
}

}  // namespace lamina
