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
#include "text/layout.h"

namespace leyenda {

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

std::vector<std::unordered_map<int32_t, LayoutTag>> layoutTags(const Structure& s, size_t pageCount) {
    std::vector<std::unordered_map<int32_t, LayoutTag>> out(std::min<size_t>(pageCount, 1u << 24));
    const auto& el = s.elements;
    if (el.empty() || out.empty()) return out;
    auto role = [&](int e) -> const std::string& { return el[size_t(e)].role; };
    // Elements that sit inside a block, and containers that do not make one.
    static const std::unordered_set<std::string_view> inlineRoles = {
        "", "Span", "Link", "Annot", "Em", "Strong", "Quote", "Reference", "BibEntry", "Sub", "Ruby", "RB", "RT", "RP",
        "Warichu", "WT", "WP", "Lbl", "LBody", "Private", "NonStruct"};
    // Tables: rows in order within their table, cells in order within their row.
    std::vector<int32_t> tableOf(el.size(), -1), rowOf(el.size(), -1), colOf(el.size(), -1);
    std::unordered_map<int32_t, int32_t> rowCount, colCount;
    for (size_t i = 0; i < el.size(); ++i) {
        const std::string& r = el[i].role;
        if (r != "TR" && r != "TD" && r != "TH") continue;
        int p = el[i].parent;
        for (int k = 0; k < 8 && p >= 0 && role(p) != "Table"; ++k) p = el[size_t(p)].parent;
        if (p < 0 || role(p) != "Table") continue;
        tableOf[i] = p;
        if (r == "TR") {
            rowOf[i] = rowCount[p]++;
        } else if (const int tr = el[i].parent; tr >= 0 && role(tr) == "TR") {
            rowOf[i] = rowOf[size_t(tr)];
            colOf[i] = colCount[tr]++;
        }
    }
    std::vector<int32_t> blockOf(el.size(), -2);  // -2: not computed
    for (size_t i = 0; i < el.size(); ++i) {
        const StructElement& e = el[i];
        for (uint32_t k = 0; k < e.itemCount; ++k) {
            const StructItem& it = s.items[e.firstItem + k];
            if (it.kind != StructItem::Content || it.inForm || it.page < 0 || size_t(it.page) >= out.size()) continue;
            int32_t& b = blockOf[i];
            if (b == -2) {
                int x = int(i);
                for (int up = 0; up < 32 && inlineRoles.count(role(x)) && el[size_t(x)].parent >= 0; ++up)
                    x = el[size_t(x)].parent;
                b = x;
            }
            LayoutTag t;
            t.element = b;
            const std::string& r = role(b);
            if (r.size() == 2 && r[0] == 'H' && r[1] >= '1' && r[1] <= '6') {
                t.kind = LayoutBlock::Heading;
                t.level = int8_t(r[1] - '0');
            } else if (r == "H" || r == "Title") {
                t.kind = LayoutBlock::Heading;
            } else if (r == "P" || r == "BlockQuote" || r == "Note" || r == "Code" || r == "FENote") {
                t.kind = LayoutBlock::Paragraph;
            } else if (r == "LI") {
                t.kind = LayoutBlock::ListItem;
            } else if (r == "Caption") {
                t.kind = LayoutBlock::Caption;
            } else if ((r == "TD" || r == "TH") && tableOf[size_t(b)] >= 0 && colOf[size_t(b)] >= 0) {
                t.kind = LayoutBlock::TableCell;
                t.table = tableOf[size_t(b)];
                t.row = rowOf[size_t(b)];
                t.col = colOf[size_t(b)];
            }
            out[size_t(it.page)][it.mcid] = t;
        }
    }
    return out;
}

}  // namespace leyenda
