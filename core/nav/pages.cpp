// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/pages.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <unordered_set>

#include "nav/nav.h"
#include "syntax/document.h"
#include "syntax/writer.h"

namespace leyenda {

namespace {

constexpr int kMaxDepth = 64;
// Page attributes a page inherits from its ancestors (7.7.3.4).
constexpr const char* kInherited[] = {"Resources", "MediaBox", "CropBox", "Rotate"};

struct Node {
    RefId ref{0, 0};
    const Dict* dict = nullptr;
    uint32_t parent = 0;    // the parent node's number; 0 for the root
    std::vector<Obj> kids;  // references to pages and nodes
    bool dirty = false;
};

// The page tree by reference: its nodes, the parent of each page, and the pages in order.
struct Tree {
    uint32_t root = 0;
    std::unordered_map<uint32_t, Node> nodes;
    std::unordered_map<uint32_t, uint32_t> parentOf;  // page -> node
    std::vector<RefId> pages;
};

bool isNode(Document& doc, const Dict* d) {
    const Obj* type = d->get("Type");
    if (type && type->isName("Page")) return false;
    const Obj* kids = d->get("Kids");
    return kids && doc.resolve(*kids).t == ObjType::Arr;
}

bool readTree(Document& doc, Tree& t, std::string& err) {
    err = "the page tree cannot be edited";
    const Dict* cat = doc.catalog();
    const Obj* root = cat ? cat->get("Pages") : nullptr;
    if (!root || root->t != ObjType::Ref) return false;
    t.root = root->ref.num;
    struct Frame {
        RefId ref;
        uint32_t parent;
        int depth;
    };
    // Frames of pages have depth -1; the stack gives pages and nodes back in document order.
    std::vector<Frame> stack{{root->ref, 0, 0}};
    while (!stack.empty()) {
        const Frame f = stack.back();
        stack.pop_back();
        if (f.depth == -1) {
            if (!t.parentOf.emplace(f.ref.num, f.parent).second) return false;  // listed twice
            t.pages.push_back(f.ref);
            continue;
        }
        const Dict* d = doc.dictOf(makeRef(f.ref.num, f.ref.gen));
        if (!d || f.depth > kMaxDepth || t.nodes.count(f.ref.num) || !isNode(doc, d)) return false;
        Node& n = t.nodes[f.ref.num];
        n.ref = f.ref;
        n.dict = d;
        n.parent = f.parent;
        const Obj ka = doc.resolve(*d->get("Kids"));
        for (const Obj& k : ka.a->v)
            if (k.t != ObjType::Ref) return false;
        n.kids.assign(ka.a->v.begin(), ka.a->v.end());
        for (size_t i = n.kids.size(); i-- > 0;) {
            const Obj& k = n.kids[i];
            const Dict* kd = doc.dictOf(k);
            if (!kd) return false;
            stack.push_back({k.ref, f.ref.num, isNode(doc, kd) ? f.depth + 1 : -1});
        }
    }
    doc.completePages();
    if (t.pages.size() != doc.pageCount()) return false;
    for (size_t i = 0; i < t.pages.size(); ++i) {
        RefId r;
        if (!doc.pageRef(i, r) || r.num != t.pages[i].num) return false;
    }
    err.clear();
    return true;
}

// Positions (into 'seq') of a longest strictly increasing subsequence.
std::vector<size_t> longestIncreasing(const std::vector<int>& seq) {
    std::vector<size_t> tails, prev(seq.size(), SIZE_MAX);
    for (size_t i = 0; i < seq.size(); ++i) {
        auto it = std::lower_bound(tails.begin(), tails.end(), seq[i],
                                   [&](size_t a, int v) { return seq[a] < v; });
        if (it != tails.begin()) prev[i] = *(it - 1);
        if (it == tails.end()) tails.push_back(i);
        else *it = i;
    }
    std::vector<size_t> out;
    for (size_t i = tails.empty() ? SIZE_MAX : tails.back(); i != SIZE_MAX; i = prev[i]) out.push_back(i);
    std::reverse(out.begin(), out.end());
    return out;
}

Dict* copyOf(Document& doc, const Dict* d) {
    Dict* c = newDict(doc.arena());
    c->v.assign(d->v.begin(), d->v.end());
    return c;
}

void erase(Dict& d, std::string_view key) {
    d.v.erase(std::remove_if(d.v.begin(), d.v.end(), [&](const auto& e) { return e.first == key; }), d.v.end());
}

bool sameObj(const Obj& a, const Obj& b) {
    if (a.t != b.t) return false;
    switch (a.t) {
        case ObjType::Null: return true;
        case ObjType::Str:
        case ObjType::HexStr:
        case ObjType::Name: return a.str() == b.str();
        default: return false;
    }
}

// Page dictionaries being rewritten: copies made on first change, published at the end.
class PageEdits {
public:
    explicit PageEdits(Document& doc) : doc_(doc) {}
    Dict& page(RefId r) {
        auto it = dicts_.find(r.num);
        if (it != dicts_.end()) return *it->second;
        Dict* c = copyOf(doc_, doc_.dictOf(makeRef(r.num, r.gen)));
        dicts_.emplace(r.num, c);
        return *c;
    }
    void add(uint32_t num, Dict* d) { dicts_[num] = d; }
    bool has(uint32_t num) const { return dicts_.count(num) != 0; }
    void publish() {
        for (auto& [num, d] : dicts_) doc_.setObject(num, makeDict(d));
    }

private:
    Document& doc_;
    std::unordered_map<uint32_t, Dict*> dicts_;
};

// Whether an annotation or outline item leads to a deleted page.
bool leadsTo(Document& doc, const Dict* holder, const std::vector<char>& deleted) {
    const Action a = parseTarget(doc, holder);
    return a.kind == ActionKind::GoTo && a.dest.page >= 0 && size_t(a.dest.page) < deleted.size() &&
           deleted[size_t(a.dest.page)];
}

bool isSubtype(const Dict* d, const char* subtype) {
    const Obj* s = d ? d->get("Subtype") : nullptr;
    return s && s->isName(subtype);
}

// The annotations of a page copied for a copy of the page at 'to': widgets (form fields) and links to deleted
// pages are left out; popups and replies among the copied ones point to the copies.
Obj copyAnnots(Document& doc, const Dict* page, RefId to, const std::vector<char>& deleted) {
    const Obj* a = page->get("Annots");
    const Obj av = a ? doc.resolve(*a) : Obj();
    if (av.t != ObjType::Arr) return Obj();
    std::pmr::memory_resource* mr = doc.arena();
    std::unordered_map<uint32_t, uint32_t> renum;
    std::vector<std::pair<Obj, const Dict*>> kept;
    for (const Obj& e : av.a->v) {
        const Dict* d = doc.dictOf(e);
        if (!d || isSubtype(d, "Widget") || (isSubtype(d, "Link") && leadsTo(doc, d, deleted))) continue;
        if (e.t == ObjType::Ref && !renum.count(e.ref.num)) renum.emplace(e.ref.num, doc.newObjectNumber());
        kept.push_back({e, d});
    }
    Array* out = newArray(mr);
    for (const auto& [e, d] : kept) {
        Dict* c = copyOf(doc, d);
        dictSet(*c, "P", makeRef(to.num, to.gen));
        for (const char* key : {"Popup", "Parent", "IRT"}) {
            const Obj* v = c->get(key);
            if (!v) continue;
            auto it = v->t == ObjType::Ref ? renum.find(v->ref.num) : renum.end();
            if (it != renum.end()) dictSet(*c, key, makeRef(it->second, 0));
            else erase(*c, key);
        }
        if (e.t == ObjType::Ref) {
            const uint32_t n = renum[e.ref.num];
            if (std::any_of(out->v.begin(), out->v.end(),
                            [&](const Obj& o) { return o.t == ObjType::Ref && o.ref.num == n; }))
                continue;  // listed twice
            doc.setObject(n, makeDict(c));
            out->v.push_back(makeRef(n, 0));
        } else {
            out->v.push_back(makeDict(c));
        }
    }
    return out->v.empty() ? Obj() : makeArray(out);
}

// Links on 'page' that lead to deleted pages are taken off it. True when one was.
bool dropDeadLinks(Document& doc, RefId ref, const std::vector<char>& deleted, PageEdits& edits) {
    const Dict* page = doc.dictOf(makeRef(ref.num, ref.gen));
    const Obj* a = page ? page->get("Annots") : nullptr;
    const Obj av = a ? doc.resolve(*a) : Obj();
    if (av.t != ObjType::Arr) return false;
    Array* keep = newArray(doc.arena());
    for (const Obj& e : av.a->v) {
        const Dict* d = doc.dictOf(e);
        if (d && isSubtype(d, "Link") && leadsTo(doc, d, deleted)) continue;
        keep->v.push_back(e);
    }
    if (keep->v.size() == av.a->v.size()) return false;
    if (a->t == ObjType::Ref) doc.setObject(a->ref.num, makeArray(keep));
    else dictSet(edits.page(ref), "Annots", makeArray(keep));
    return true;
}

// Outline items that lead to deleted pages lose their target; they stay, with their children.
void dropDeadOutline(Document& doc, const std::vector<char>& deleted) {
    const Dict* cat = doc.catalog();
    const Obj* ol = cat ? cat->get("Outlines") : nullptr;
    const Dict* root = ol ? doc.dictOf(*ol) : nullptr;
    const Obj* first = root ? root->get("First") : nullptr;
    if (!first) return;
    std::vector<Obj> stack{*first};
    std::unordered_set<uint32_t> seen;
    while (!stack.empty() && seen.size() < (size_t(1) << 20)) {
        const Obj item = stack.back();
        stack.pop_back();
        if (item.t != ObjType::Ref || !seen.insert(item.ref.num).second) continue;
        const Dict* d = doc.dictOf(item);
        if (!d) continue;
        if (const Obj* n = d->get("Next")) stack.push_back(*n);
        if (const Obj* f = d->get("First")) stack.push_back(*f);
        if (!leadsTo(doc, d, deleted)) continue;
        Dict* c = copyOf(doc, d);
        erase(*c, "Dest");
        erase(*c, "A");
        doc.setObject(item.ref.num, makeDict(c));
    }
}

// /PageLabels for the pages in their new order, each keeping its label.
// Page labels for the pages in 'order'; indices from 'n' on are new pages, which continue the numbering of the
// page before them (decimal from 1 at the start).
Obj relabel(Document& doc, const std::vector<int>& order, size_t n) {
    PageLabels labels(doc);
    if (labels.empty()) return Obj();
    std::pmr::memory_resource* mr = doc.arena();
    Array* nums = newArray(mr);
    char style = 0;
    Obj prefix;
    int64_t number = 0;
    bool had = false;
    for (size_t k = 0; k < order.size(); ++k) {
        char s = 0;
        Obj p;
        int64_t v = 0;
        bool has;
        if (size_t(order[k]) < n) {
            has = labels.parts(order[k], s, p, v);
        } else if (k > 0) {
            has = had, s = style, p = prefix, v = number + 1;
        } else {
            has = true, s = 'D', v = 1;
        }
        const bool same = k > 0 && has == had && s == style && sameObj(p, prefix) && (s == 0 || v == number + 1);
        style = s;
        prefix = p;
        number = v;
        had = has;
        if (same) continue;
        Dict* r = newDict(mr);
        if (has && s) dictSet(*r, "S", makeName(std::string_view(&s, 1), mr));
        if (has && p.t != ObjType::Null) dictSet(*r, "P", p);
        if (has && s && v != 1 && v > 0) dictSet(*r, "St", makeInt(v));
        nums->v.push_back(makeInt(int64_t(k)));
        nums->v.push_back(makeDict(r));
    }
    Dict* tree = newDict(mr);
    dictSet(*tree, "Nums", makeArray(nums));
    return makeDict(tree);
}

// The value 'key' has on the nodes from 'node' up, or null.
const Obj* inherited(const Tree& t, uint32_t node, const char* key) {
    for (uint32_t n = node; n;) {
        auto it = t.nodes.find(n);
        if (it == t.nodes.end()) return nullptr;
        if (const Obj* v = it->second.dict->get(key)) return v;
        n = it->second.parent;
    }
    return nullptr;
}

// A page that goes from node 'from' to node 'to' keeps what it inherited: written into the page itself, or,
// where it inherited nothing and the new node would give it something, the default (7.7.3.3).
void materialize(Document& doc, Dict& page, const Tree& t, uint32_t from, uint32_t to) {
    for (const char* key : kInherited) {
        if (page.get(key)) continue;
        if (const Obj* v = inherited(t, from, key)) {
            dictSet(page, key, *v);
            continue;
        }
        if (!inherited(t, to, key)) continue;
        if (std::string_view(key) == "Rotate") dictSet(page, key, makeInt(0));
        else if (std::string_view(key) == "Resources") dictSet(page, key, makeDict(newDict(doc.arena())));
        else if (std::string_view(key) == "CropBox")
            if (const Obj* m = page.get("MediaBox")) dictSet(page, key, *m);  // a crop box is the media box
    }
}

}  // namespace

namespace {

// A new page to place: its object number and its dictionary (without /Parent), set when it is placed.
struct Fresh {
    uint32_t num;
    Dict* dict;
};

// arrangePages, where indices from the page count on stand for 'fresh' pages. 'tree' is read already.
bool arrange(Document& doc, Tree& t, const std::vector<int>& order, const std::vector<Fresh>& fresh,
             ArrangeResult& result, std::string& err) {
    result.changed.clear();
    const size_t n = t.pages.size();
    if (order.empty()) {
        err = "a document needs a page";
        return false;
    }
    for (int i : order)
        if (i < 0 || size_t(i) >= n + fresh.size()) {
            err = "page index out of range";
            return false;
        }
    bool same = order.size() == n;
    for (size_t k = 0; same && k < n; ++k) same = order[k] == int(k);
    if (same) return true;

    std::pmr::memory_resource* mr = doc.arena();
    // Which places keep a page itself (its first place) and which get a copy; which pages are deleted.
    std::vector<char> deleted(n, 1), copy(order.size(), 0), isNew(order.size(), 0);
    for (size_t k = 0; k < order.size(); ++k) {
        if (size_t(order[k]) >= n) isNew[k] = 1;
        else if (deleted[size_t(order[k])]) deleted[size_t(order[k])] = 0;
        else copy[k] = 1;
    }
    const bool deletes = std::find(deleted.begin(), deleted.end(), 1) != deleted.end();

    // Targets that lead to deleted pages, found while the old pages are still indexed.
    PageEdits edits(doc);
    std::unordered_set<uint32_t> relinked;  // pages that lost links
    Obj openAction;
    bool dropOpen = false;
    if (deletes) {
        for (size_t i = 0; i < n; ++i)
            if (!deleted[i] && dropDeadLinks(doc, t.pages[i], deleted, edits)) relinked.insert(t.pages[i].num);
        dropDeadOutline(doc, deleted);
        if (const Dict* cat = doc.catalog())
            if (const Obj* oa = cat->get("OpenAction")) {
                const Obj v = doc.resolve(*oa);
                Dest d;
                if (v.t == ObjType::Arr) d = parseDest(doc, v);
                else if (v.t == ObjType::Dct) d = parseAction(doc, v).dest;
                dropOpen = d.page >= 0 && size_t(d.page) < n && deleted[size_t(d.page)];
            }
    }
    const Obj labels = relabel(doc, order, n);

    // The page at each new place: the page itself or a new copy.
    std::vector<RefId> placed(order.size());
    for (size_t k = 0; k < order.size(); ++k)
        placed[k] = isNew[k] ? RefId{fresh[size_t(order[k]) - n].num, 0}
                    : copy[k] ? RefId{doc.newObjectNumber(), 0}
                              : t.pages[size_t(order[k])];
    // The pages that keep their place among themselves stay in their nodes; the others are taken out and put
    // back after the page before them.
    std::vector<int> firsts;
    std::vector<size_t> firstAt;
    for (size_t k = 0; k < order.size(); ++k)
        if (!copy[k] && !isNew[k]) {
            firsts.push_back(order[k]);
            firstAt.push_back(k);
        }
    if (firsts.empty()) {
        err = "a document keeps one of its pages";
        return false;
    }
    std::vector<char> stays(order.size(), 0);
    for (size_t i : longestIncreasing(firsts)) stays[firstAt[i]] = 1;
    const std::unordered_map<uint32_t, uint32_t> oldParent = t.parentOf;
    auto takeOut = [&](RefId r) {
        Node& node = t.nodes[t.parentOf[r.num]];
        auto it = std::find_if(node.kids.begin(), node.kids.end(),
                               [&](const Obj& o) { return o.ref.num == r.num; });
        if (it != node.kids.end()) node.kids.erase(it);
        node.dirty = true;
        t.parentOf.erase(r.num);
    };
    for (size_t i = 0; i < n; ++i)
        if (deleted[i]) takeOut(t.pages[i]);
    for (size_t k = 0; k < order.size(); ++k)
        if (!copy[k] && !isNew[k] && !stays[k]) takeOut(placed[k]);
    size_t firstStay = 0;
    while (!stays[firstStay]) ++firstStay;
    for (size_t k = 0; k < order.size(); ++k) {
        if (stays[k]) continue;
        // After the page before it, or before the first page that stays.
        const RefId anchor = k > 0 ? placed[k - 1] : placed[firstStay];
        const uint32_t into = t.parentOf.at(anchor.num);
        Node& node = t.nodes[into];
        auto it = std::find_if(node.kids.begin(), node.kids.end(),
                               [&](const Obj& o) { return o.ref.num == anchor.num; });
        if (k > 0) ++it;
        node.kids.insert(it, makeRef(placed[k].num, placed[k].gen));
        node.dirty = true;
        t.parentOf[placed[k].num] = into;
    }

    // Nodes left empty go; the counts are made again.
    std::unordered_map<uint32_t, int64_t> counts;
    auto count = [&](auto& self, uint32_t num) -> int64_t {
        Node& node = t.nodes[num];
        int64_t c = 0;
        for (auto it = node.kids.begin(); it != node.kids.end();) {
            auto sub = t.nodes.find(it->ref.num);
            if (sub == t.nodes.end()) {
                ++c;
                ++it;
                continue;
            }
            const int64_t k = self(self, it->ref.num);
            if (k == 0) {
                it = node.kids.erase(it);
                node.dirty = true;
                continue;
            }
            c += k;
            ++it;
        }
        counts[num] = c;
        const Obj* old = node.dict->get("Count");
        const Obj ov = old ? doc.resolve(*old) : Obj();
        if (!ov.isNum() || int64_t(ov.num()) != c) node.dirty = true;
        return c;
    };
    count(count, t.root);
    for (auto& [num, node] : t.nodes) {
        if (!node.dirty || (counts[num] == 0 && num != t.root)) continue;  // unchanged, or no longer in the tree
        Dict* d = copyOf(doc, node.dict);
        Array* kids = newArray(mr);
        kids->v.assign(node.kids.begin(), node.kids.end());
        dictSet(*d, "Kids", makeArray(kids));
        dictSet(*d, "Count", makeInt(counts[num]));
        doc.setObject(num, makeDict(d));
    }

    // Pages in another node carry what they inherited; copies are new pages.
    for (size_t k = 0; k < order.size(); ++k) {
        const RefId r = placed[k];
        const uint32_t parent = t.parentOf.at(r.num);
        if (isNew[k]) {
            Dict* d = fresh[size_t(order[k]) - n].dict;
            materialize(doc, *d, t, 0, parent);
            dictSet(*d, "Parent", makeRef(t.nodes[parent].ref.num, t.nodes[parent].ref.gen));
            edits.add(r.num, d);
            continue;
        }
        const RefId src = t.pages[size_t(order[k])];
        const uint32_t from = oldParent.at(src.num);
        if (copy[k]) {
            const Dict* sd = doc.dictOf(makeRef(src.num, src.gen));
            Dict* c = copyOf(doc, sd);
            materialize(doc, *c, t, from, parent);
            dictSet(*c, "Parent", makeRef(t.nodes[parent].ref.num, t.nodes[parent].ref.gen));
            erase(*c, "StructParents");
            erase(*c, "B");
            const Obj annots = copyAnnots(doc, sd, r, deleted);
            if (annots.t == ObjType::Null) erase(*c, "Annots");
            else dictSet(*c, "Annots", annots);
            edits.add(r.num, c);
        } else if (parent != from) {
            Dict& d = edits.page(r);
            materialize(doc, d, t, from, parent);
            dictSet(d, "Parent", makeRef(t.nodes[parent].ref.num, t.nodes[parent].ref.gen));
        }
    }
    edits.publish();

    if (dropOpen || labels.t != ObjType::Null) {
        const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
        if (rootRef && rootRef->t == ObjType::Ref) {
            Dict* cat = copyOf(doc, doc.catalog());
            if (dropOpen) erase(*cat, "OpenAction");
            if (labels.t != ObjType::Null) dictSet(*cat, "PageLabels", labels);
            doc.setObject(rootRef->ref.num, makeDict(cat));
        }
    }

    doc.reindexPages();
    if (doc.pageCount() != order.size()) {
        err = "the page tree could not be rewritten";
        return false;
    }
    for (size_t k = 0; k < order.size(); ++k)
        if (k >= n || placed[k].num != t.pages[k].num || relinked.count(placed[k].num))
            result.changed.push_back(int(k));
    return true;
}

// The order that puts 'count' new pages at 'at'.
std::vector<int> insertion(size_t n, size_t at, size_t count) {
    std::vector<int> order;
    order.reserve(n + count);
    for (size_t i = 0; i < at; ++i) order.push_back(int(i));
    for (size_t j = 0; j < count; ++j) order.push_back(int(n + j));
    for (size_t i = at; i < n; ++i) order.push_back(int(i));
    return order;
}

// ---- templates

void num(std::string& out, double v) {
    char b[32];
    const long long c = std::llround(v * 100);  // hundredths of a point, written without the locale
    std::snprintf(b, sizeof b, "%s%lld.%02lld ", c < 0 ? "-" : "", std::llabs(c) / 100, std::llabs(c) % 100);
    out += b;
}

// The content of a ruled page: lines across, a square grid, or dots on a square grid, in light ink.
std::string templateContent(PageTemplate kind, double w, double h, double sp) {
    std::string c = "q\n";
    // The grid is centred on the page; lines across start two rules below the top.
    const double ox = std::fmod(w, sp) / 2, oy = std::fmod(h, sp) / 2;
    if (kind == PageTemplate::Lined) {
        c += "0.69 0.77 0.87 RG 0.5 w\n";
        for (double y = h - 2 * sp; y >= sp * 0.99; y -= sp) {
            num(c, 0), num(c, y), c += "m ", num(c, w), num(c, y), c += "l\n";
        }
        c += "S\n";
    } else if (kind == PageTemplate::Grid) {
        c += "0.78 0.83 0.9 RG 0.4 w\n";
        for (double x = ox; x <= w; x += sp) num(c, x), num(c, 0), c += "m ", num(c, x), num(c, h), c += "l\n";
        for (double y = oy; y <= h; y += sp) num(c, 0), num(c, y), c += "m ", num(c, w), num(c, y), c += "l\n";
        c += "S\n";
    } else if (kind == PageTemplate::Dotted) {
        // Round caps on lines of no length draw dots (8.5.3.2).
        c += "0.55 0.6 0.67 RG 1.4 w 1 J\n";
        for (double y = oy + (oy < sp / 2 ? sp : 0); y <= h - sp / 2; y += sp)
            for (double x = ox + (ox < sp / 2 ? sp : 0); x <= w - sp / 2; x += sp)
                num(c, x), num(c, y), c += "m ", num(c, x), num(c, y), c += "l\n";
        c += "S\n";
    }
    c += "Q\n";
    return c;
}

// A FlateDecode stream of 'data' in the document's arena.
Obj flateStream(Document& doc, const std::string& data) {
    std::pmr::memory_resource* mr = doc.arena();
    uLongf zn = compressBound(uLong(data.size()));
    auto* z = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(zn, 1), 1));
    Dict* d = newDict(mr);
    if (compress2(z, &zn, reinterpret_cast<const Bytef*>(data.data()), uLong(data.size()), 9) == Z_OK) {
        dictSet(*d, "Filter", makeName("FlateDecode", mr));
        return makeStream(d, z, zn, mr);
    }
    auto* raw = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(data.size(), 1), 1));
    std::memcpy(raw, data.data(), data.size());
    return makeStream(d, raw, data.size(), mr);
}

// ---- pages from another document

Obj destArray(const Dest& d, RefId page, std::pmr::memory_resource* mr) {
    Array* a = newArray(mr);
    a->v.push_back(makeRef(page.num, page.gen));
    auto n = [&](double v) { a->v.push_back(v == v ? makeReal(v) : Obj()); };
    switch (d.fit) {
        case Fit::Page: a->v.push_back(makeName("Fit", mr)); break;
        case Fit::H: a->v.push_back(makeName("FitH", mr)), n(d.top); break;
        case Fit::V: a->v.push_back(makeName("FitV", mr)), n(d.left); break;
        case Fit::R: a->v.push_back(makeName("FitR", mr)), n(d.left), n(d.bottom), n(d.right), n(d.top); break;
        case Fit::B: a->v.push_back(makeName("FitB", mr)); break;
        case Fit::BH: a->v.push_back(makeName("FitBH", mr)), n(d.top); break;
        case Fit::BV: a->v.push_back(makeName("FitBV", mr)), n(d.left); break;
        default: a->v.push_back(makeName("XYZ", mr)), n(d.left), n(d.top), n(d.zoom); break;
    }
    return makeArray(a);
}

// Objects of 'src' copied into 'dst' under new numbers: bytes copied, strings as they are (held decrypted),
// stream data decrypted. References to pages lead to their copies, or to null when not copied; page tree
// nodes are not followed.
class Importer {
public:
    Importer(Document& dst, Document& src) : dst_(dst), src_(src), mr_(dst.arena()) {}

    std::unordered_map<uint32_t, RefId> pages;  // source page -> its copy
    std::unordered_set<uint32_t> annots;        // source annotations that are copied

    // A reference to the copy of source object 'r', made later by run().
    Obj ref(RefId r) {
        auto p = pages.find(r.num);
        if (p != pages.end()) return makeRef(p->second.num, p->second.gen);
        auto it = renum_.find(r.num);
        if (it != renum_.end()) return makeRef(it->second, 0);
        const Dict* d = src_.dictOf(makeRef(r.num, r.gen));
        if (d) {
            const Obj* type = d->get("Type");
            if (type && (type->isName("Page") || type->isName("Pages"))) return Obj();
            if (d->get("Kids") && d->get("Count")) return Obj();  // a page tree node without /Type
            if (d->get("Subtype") && src_.resolve(makeRef(r.num, r.gen)).t == ObjType::Dct &&
                (d->get("Rect") && d->get("P")) && !annots.count(r.num))
                return Obj();  // another page's annotation
        }
        const uint32_t num = dst_.newObjectNumber();
        renum_.emplace(r.num, num);
        queue_.push_back({r, num});
        return makeRef(num, 0);
    }

    Obj copy(const Obj& v, int depth = 0) {
        if (depth > kMaxDepth * 4) return Obj();
        switch (v.t) {
            case ObjType::Ref: return ref(v.ref);
            case ObjType::Name:
            case ObjType::Str:
            case ObjType::HexStr: {
                Obj o = v;
                o.sv = bytes(v.sv.p, v.sv.n);
                return o;
            }
            case ObjType::Arr: {
                Array* a = newArray(mr_);
                a->v.reserve(v.a->v.size());
                for (const Obj& e : v.a->v) a->v.push_back(copy(e, depth + 1));
                return makeArray(a);
            }
            case ObjType::Dct: return makeDict(copyDict(v.d, depth));
            case ObjType::Strm: {
                const Obj plain = src_.encryptForWrite(v, 0, 0, false);  // data decrypted
                Dict* d = copyDict(plain.s->dict, depth);
                dropCrypt(*d);
                StrRef data = bytes(reinterpret_cast<const char*>(plain.s->data), plain.s->len);
                return makeStream(d, reinterpret_cast<const uint8_t*>(data.p), data.n, mr_);
            }
            default: return v;
        }
    }

    Dict* copyDict(const Dict* d, int depth) {
        src_.noteFileSpec(d);
        Dict* c = newDict(mr_);
        c->v.reserve(d->v.size());
        for (const auto& [k, e] : d->v) {
            const StrRef key = bytes(k.data(), uint32_t(k.size()));
            c->v.emplace_back(std::string_view(key.p, key.n), copy(e, depth + 1));
        }
        return c;
    }

    // A number for the copy of 'r' that the caller makes itself.
    uint32_t claim(RefId r) {
        auto it = renum_.find(r.num);
        if (it != renum_.end()) return it->second;
        const uint32_t num = dst_.newObjectNumber();
        renum_.emplace(r.num, num);
        return num;
    }

    // The number of the copy of source object 'num', if it was copied.
    bool copied(uint32_t num, uint32_t& out) const {
        auto it = renum_.find(num);
        if (it == renum_.end()) return false;
        out = it->second;
        return true;
    }

    // A dictionary key (or name), its bytes as they are.
    std::string_view key(std::string_view k) {
        const StrRef b = bytes(k.data(), uint32_t(k.size()));
        return {b.p, b.n};
    }

    // The objects referred to so far, copied (and those they refer to).
    void run() {
        while (!queue_.empty()) {
            const auto [r, num] = queue_.front();
            queue_.pop_front();
            dst_.setObject(num, copy(src_.resolve(makeRef(r.num, r.gen))));
        }
    }

private:
    StrRef bytes(const char* p, uint32_t n) {
        char* b = static_cast<char*>(mr_->allocate(std::max<size_t>(n, 1), 1));
        if (n) std::memcpy(b, p, n);
        return {b, n};
    }
    // A stream's data is decrypted: a Crypt filter first in its chain goes.
    void dropCrypt(Dict& d) {
        const Obj* f = d.get("Filter");
        if (!f) return;
        if (f->isName("Crypt")) {
            erase(d, "Filter");
            erase(d, "DecodeParms");
            return;
        }
        if (f->t != ObjType::Arr || f->a->v.empty() || !f->a->v[0].isName("Crypt")) return;
        Array* a = newArray(mr_);
        a->v.assign(f->a->v.begin() + 1, f->a->v.end());
        dictSet(d, "Filter", makeArray(a));
        if (const Obj* p = d.get("DecodeParms"); p && p->t == ObjType::Arr && !p->a->v.empty()) {
            Array* b = newArray(mr_);
            b->v.assign(p->a->v.begin() + 1, p->a->v.end());
            dictSet(d, "DecodeParms", makeArray(b));
        }
    }

    Document& dst_;
    Document& src_;
    std::pmr::memory_resource* mr_;
    std::unordered_map<uint32_t, uint32_t> renum_;
    std::deque<std::pair<RefId, uint32_t>> queue_;
};

// An /Order array of 'src' with only the groups that were copied, as copies; labels of emptied sub-lists go.
Obj filterOrder(const Obj& order, Document& src, const Importer& im, std::pmr::memory_resource* mr, int depth) {
    const Obj o = src.resolve(order);
    if (o.t != ObjType::Arr || depth > kMaxDepth) return Obj();
    Array* a = newArray(mr);
    bool groups = false;
    for (const Obj& e : o.a->v) {
        uint32_t num;
        if (e.t == ObjType::Ref && src.resolve(e).t == ObjType::Dct) {
            if (im.copied(e.ref.num, num)) a->v.push_back(makeRef(num, 0)), groups = true;
        } else if (e.t == ObjType::Ref || e.t == ObjType::Arr) {
            const Obj sub = filterOrder(e, src, im, mr, depth + 1);
            if (sub.t == ObjType::Arr) a->v.push_back(sub), groups = true;
        } else if (e.t == ObjType::Str || e.t == ObjType::HexStr) {
            Obj c = e;
            char* b = static_cast<char*>(mr->allocate(std::max<size_t>(e.sv.n, 1), 1));
            if (e.sv.n) std::memcpy(b, e.sv.p, e.sv.n);
            c.sv = {b, e.sv.n};
            a->v.push_back(c);
        }
    }
    return groups ? makeArray(a) : Obj();
}

// The optional content groups that came with copied pages join the document's: listed, ordered after its own,
// and off when they were off by default in the other document.
void mergeLayers(Document& doc, Document& src, const Importer& im) {
    const Dict* scat = src.catalog();
    const Dict* socp = scat && scat->get("OCProperties") ? src.dictOf(*scat->get("OCProperties")) : nullptr;
    const Obj* sgroups = socp ? socp->get("OCGs") : nullptr;
    const Obj sg = sgroups ? src.resolve(*sgroups) : Obj();
    if (sg.t != ObjType::Arr) return;
    std::pmr::memory_resource* mr = doc.arena();
    const Dict* sd = socp->get("D") ? src.dictOf(*socp->get("D")) : nullptr;
    auto listed = [&](const Dict* d, const char* key, uint32_t num) {
        const Obj* v = d ? d->get(key) : nullptr;
        const Obj a = v ? src.resolve(*v) : Obj();
        if (a.t == ObjType::Arr)
            for (const Obj& e : a.a->v)
                if (e.t == ObjType::Ref && e.ref.num == num) return true;
        return false;
    };
    const Obj* sbase = sd ? sd->get("BaseState") : nullptr;
    const bool srcBaseOff = sbase && src.resolve(*sbase).isName("OFF");
    std::vector<Obj> groups, off, on;
    for (const Obj& e : sg.a->v) {
        uint32_t num;
        if (e.t != ObjType::Ref || !im.copied(e.ref.num, num)) continue;
        groups.push_back(makeRef(num, 0));
        const bool hidden = srcBaseOff ? !listed(sd, "ON", e.ref.num) : listed(sd, "OFF", e.ref.num);
        (hidden ? off : on).push_back(makeRef(num, 0));
    }
    if (groups.empty()) return;

    const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
    const Dict* cat = doc.catalog();
    if (!rootRef || rootRef->t != ObjType::Ref || !cat) return;
    const Obj* ocpv = cat->get("OCProperties");
    const Dict* ocp = ocpv ? doc.dictOf(*ocpv) : nullptr;
    Dict* nocp = ocp ? copyOf(doc, ocp) : newDict(mr);
    auto append = [&](Dict& d, const char* key, const std::vector<Obj>& add) {
        Array* a = newArray(mr);
        if (const Obj* v = d.get(key)) {
            const Obj old = doc.resolve(*v);
            if (old.t == ObjType::Arr) a->v.assign(old.a->v.begin(), old.a->v.end());
        }
        a->v.insert(a->v.end(), add.begin(), add.end());
        dictSet(d, key, makeArray(a));
    };
    append(*nocp, "OCGs", groups);
    const Obj* dv = nocp->get("D");
    const Dict* dd = dv ? doc.dictOf(*dv) : nullptr;
    Dict* nd = dd ? copyOf(doc, dd) : newDict(mr);
    const Obj* base = nd->get("BaseState");
    const bool baseOff = base && doc.resolve(*base).isName("OFF");
    if (baseOff && !on.empty()) append(*nd, "ON", on);
    if (!baseOff && !off.empty()) append(*nd, "OFF", off);
    if (!dd || nd->get("Order")) {  // a configuration without /Order lists no layers: it stays so
        const Obj* so = sd ? sd->get("Order") : nullptr;
        const Obj order = so ? filterOrder(*so, src, im, mr, 0) : Obj();
        std::vector<Obj> add = groups;
        if (order.t == ObjType::Arr) add.assign(order.a->v.begin(), order.a->v.end());
        append(*nd, "Order", add);
    }
    // The configuration and the properties are written where they are: in place, or as their own objects.
    if (dv && dv->t == ObjType::Ref) doc.setObject(dv->ref.num, makeDict(nd));
    else dictSet(*nocp, "D", makeDict(nd));
    if (ocpv && ocpv->t == ObjType::Ref) {
        doc.setObject(ocpv->ref.num, makeDict(nocp));
    } else {
        Dict* c = copyOf(doc, cat);
        dictSet(*c, "OCProperties", makeDict(nocp));
        doc.setObject(rootRef->ref.num, makeDict(c));
    }
}

// What source page 'i' (reference 'r') inherits, read up its /Parent chain.
const Obj* inheritedFrom(Document& src, const Dict* page, const char* key) {
    const Dict* d = page;
    for (int depth = 0; d && depth <= kMaxDepth; ++depth) {
        if (const Obj* v = d->get(key)) return v;
        const Obj* parent = d->get("Parent");
        d = parent ? src.dictOf(*parent) : nullptr;
    }
    return nullptr;
}

}  // namespace

bool arrangePages(Document& doc, const std::vector<int>& order, ArrangeResult& result, std::string& err) {
    Tree t;
    if (!readTree(doc, t, err)) return false;
    return arrange(doc, t, order, {}, result, err);
}

bool insertBlankPages(Document& doc, int at, int count, const NewPage& page, ArrangeResult& result,
                      std::string& err) {
    Tree t;
    if (!readTree(doc, t, err)) return false;
    const size_t n = t.pages.size();
    const double w = page.width, h = page.height;
    if (at < 0 || size_t(at) > n || count < 1 || count > 10000) {
        err = at < 0 || size_t(at) > n ? "page index out of range" : "the number of pages is out of range";
        return false;
    }
    if (!(w >= 3 && w <= 14400 && h >= 3 && h <= 14400)) {  // the limits of Annex C
        err = "the page size is out of range";
        return false;
    }
    double sp = page.spacing;
    if (sp <= 0) sp = page.kind == PageTemplate::Lined ? 24 : 14.1732;  // 24 pt rules, a 5 mm grid
    if (page.kind != PageTemplate::Blank && !(sp >= 2 && sp <= std::min(w, h))) {
        err = "the spacing is out of range";
        return false;
    }
    std::pmr::memory_resource* mr = doc.arena();
    Obj content;
    if (page.kind != PageTemplate::Blank) {
        content = makeRef(doc.newObjectNumber(), 0);  // one content stream for all of them
        doc.setObject(content.ref.num, flateStream(doc, templateContent(page.kind, w, h, sp)));
    }
    std::vector<Fresh> fresh;
    for (int j = 0; j < count; ++j) {
        Dict* d = newDict(mr);
        dictSet(*d, "Type", makeName("Page", mr));
        Array* box = newArray(mr);
        for (double v : {0.0, 0.0, w, h}) box->v.push_back(v == std::floor(v) ? makeInt(int64_t(v)) : makeReal(v));
        dictSet(*d, "MediaBox", makeArray(box));
        dictSet(*d, "Resources", makeDict(newDict(mr)));
        if (content.t == ObjType::Ref) dictSet(*d, "Contents", content);
        fresh.push_back({doc.newObjectNumber(), d});
    }
    return arrange(doc, t, insertion(n, size_t(at), fresh.size()), fresh, result, err);
}

bool insertPages(Document& doc, int at, Document& src, const std::vector<int>& pages, ArrangeResult& result,
                 std::string& err) {
    if (&src == &doc) {
        err = "the pages come from the document itself";
        return false;
    }
    Tree t;
    if (!readTree(doc, t, err)) return false;
    const size_t n = t.pages.size();
    if (at < 0 || size_t(at) > n) {
        err = "page index out of range";
        return false;
    }
    src.completePages();
    const size_t sn = src.pageCount();
    if (pages.empty()) {
        err = "no pages to insert";
        return false;
    }
    std::vector<RefId> refs;
    std::vector<const Dict*> dicts;
    for (int i : pages) {
        RefId r;
        const Dict* d = nullptr;
        if (i < 0 || size_t(i) >= sn) {
            err = "page index out of range";
            return false;
        }
        if (!src.pageRef(size_t(i), r) || !(d = src.dictOf(makeRef(r.num, r.gen)))) {
            err = "a page of the other document is not an indirect object";
            return false;
        }
        refs.push_back(r);
        dicts.push_back(d);
    }

    Importer im(doc, src);
    std::vector<Fresh> fresh;
    // Each listed page gets a copy (a page listed twice, two); links and popups lead to the first copy.
    for (size_t j = 0; j < refs.size(); ++j) {
        fresh.push_back({doc.newObjectNumber(), nullptr});
        im.pages.emplace(refs[j].num, RefId{fresh.back().num, 0});
    }
    // The annotations copied: not widgets, and links only within the pages copied.
    std::pmr::memory_resource* mr = doc.arena();
    std::vector<std::vector<std::pair<Obj, Obj>>> keptAnnots(refs.size());  // source annotation, its /Dest
    for (size_t j = 0; j < refs.size(); ++j) {
        if (im.pages.at(refs[j].num).num != fresh[j].num) continue;  // a page listed again: no annotations
        const Obj* a = dicts[j]->get("Annots");
        const Obj av = a ? src.resolve(*a) : Obj();
        if (av.t != ObjType::Arr) continue;
        for (const Obj& e : av.a->v) {
            const Dict* d = src.dictOf(e);
            if (!d || isSubtype(d, "Widget")) continue;
            Obj dest;
            if (isSubtype(d, "Link")) {
                const Action act = parseTarget(src, d);
                if (act.kind == ActionKind::GoTo) {
                    RefId target{0, 0};
                    if (act.dest.page < 0 || !src.pageRef(size_t(act.dest.page), target)) continue;
                    auto it = im.pages.find(target.num);
                    if (it == im.pages.end()) continue;
                    dest = destArray(act.dest, it->second, mr);
                }
            }
            if (e.t == ObjType::Ref && !im.annots.insert(e.ref.num).second) continue;  // listed twice
            keptAnnots[j].push_back({e, dest});
        }
    }
    // Their numbers first, so that popups and replies among them lead to their copies.
    for (const auto& kept : keptAnnots)
        for (const auto& [e, dest] : kept)
            if (e.t == ObjType::Ref) im.claim(e.ref);
    for (size_t j = 0; j < refs.size(); ++j) {
        const Dict* sd = dicts[j];
        Dict* d = newDict(mr);
        for (const auto& [k, v] : sd->v) {
            if (k == "Parent" || k == "Annots" || k == "StructParents" || k == "B" || k == "Thumb") continue;
            d->v.emplace_back(im.key(k), im.copy(v));
        }
        for (const char* key : kInherited)
            if (!d->get(key))
                if (const Obj* v = inheritedFrom(src, sd, key)) dictSet(*d, key, im.copy(*v));
        if (!d->get("Resources")) dictSet(*d, "Resources", makeDict(newDict(mr)));
        // The other document's output intents go with its pages (a page's own apply to it, 14.11.5).
        if (const Dict* scat = src.catalog(); scat && !d->get("OutputIntents"))
            if (const Obj* oi = scat->get("OutputIntents")) dictSet(*d, "OutputIntents", im.copy(*oi));
        if (!d->get("MediaBox")) {  // a damaged page: Letter (as the reader takes it)
            Array* box = newArray(mr);
            for (int v : {0, 0, 612, 792}) box->v.push_back(makeInt(v));
            dictSet(*d, "MediaBox", makeArray(box));
        }
        Array* annots = newArray(mr);
        for (const auto& [e, dest] : keptAnnots[j]) {
            const Dict* ad = src.dictOf(e);
            Dict* c = newDict(mr);
            for (const auto& [k, v] : ad->v) {
                if (k == "StructParent") continue;
                if (dest.t != ObjType::Null && (k == "Dest" || k == "A")) continue;
                c->v.emplace_back(im.key(k), k == "P" ? makeRef(fresh[j].num, 0) : im.copy(v));
            }
            if (dest.t != ObjType::Null) dictSet(*c, "Dest", dest);
            if (e.t == ObjType::Ref) {
                const uint32_t num = im.claim(e.ref);
                doc.setObject(num, makeDict(c));
                annots->v.push_back(makeRef(num, 0));
            } else {
                annots->v.push_back(makeDict(c));
            }
        }
        if (!annots->v.empty()) dictSet(*d, "Annots", makeArray(annots));
        fresh[j].dict = d;
    }
    im.run();
    mergeLayers(doc, src, im);
    return arrange(doc, t, insertion(n, size_t(at), fresh.size()), fresh, result, err);
}

namespace {

constexpr const char* kPiece = "LeyendaPDF";  // our entry in /PieceInfo (14.5)

bool readBox(Document& doc, const Obj* v, double b[4]) {
    const Obj a = v ? doc.resolve(*v) : Obj();
    if (a.t != ObjType::Arr || a.a->v.size() != 4) return false;
    for (size_t i = 0; i < 4; ++i) {
        const Obj e = doc.resolve(a.a->v[i]);
        if (!e.isNum()) return false;
        b[i] = e.num();
    }
    if (b[0] > b[2]) std::swap(b[0], b[2]);
    if (b[1] > b[3]) std::swap(b[1], b[3]);
    return true;
}

Obj boxObj(const double b[4], std::pmr::memory_resource* mr) {
    Array* a = newArray(mr);
    for (int i = 0; i < 4; ++i) {
        const double v = std::round(b[i] * 1000) / 1000;
        a->v.push_back(v == std::floor(v) && std::fabs(v) < 1e9 ? makeInt(int64_t(v)) : makeReal(v));
    }
    return makeArray(a);
}

// Our private dictionary in the page's /PieceInfo, or null.
const Dict* privateData(Document& doc, const Dict* page) {
    const Dict* pi = page->get("PieceInfo") ? doc.dictOf(*page->get("PieceInfo")) : nullptr;
    const Dict* ours = pi && pi->get(kPiece) ? doc.dictOf(*pi->get(kPiece)) : nullptr;
    return ours && ours->get("Private") ? doc.dictOf(*ours->get("Private")) : nullptr;
}

// Margins (shown left, top, right, bottom) as growth of the unrotated box: x0, y0, x1, y1 outwards.
void toBoxSides(const double m[4], int rotate, double g[4]) {
    const double l = m[0], t = m[1], r = m[2], b = m[3];
    switch (((rotate % 360) + 360) % 360) {
        case 90: g[0] = t, g[1] = l, g[2] = b, g[3] = r; break;   // shown top is the box's left
        case 180: g[0] = r, g[1] = t, g[2] = l, g[3] = b; break;
        case 270: g[0] = b, g[1] = r, g[2] = t, g[3] = l; break;  // shown top is the box's right
        default: g[0] = l, g[1] = b, g[2] = r, g[3] = t; break;
    }
}

}  // namespace

bool pageMargins(Document& doc, int page, double margins[4]) {
    for (int i = 0; i < 4; ++i) margins[i] = 0;
    RefId r;
    doc.completePages();
    if (page < 0 || size_t(page) >= doc.pageCount() || !doc.pageRef(size_t(page), r)) return false;
    const Dict* d = doc.dictOf(makeRef(r.num, r.gen));
    const Dict* priv = d ? privateData(doc, d) : nullptr;
    double orig[4], now[4], box[4];
    int rotate = 0;
    if (!priv || !readBox(doc, priv->get("Crop"), orig)) return true;
    doc.pageBox(size_t(page), box, rotate);
    now[0] = std::min(box[0], box[2]), now[1] = std::min(box[1], box[3]);
    now[2] = std::max(box[0], box[2]), now[3] = std::max(box[1], box[3]);
    const double g[4] = {orig[0] - now[0], orig[1] - now[1], now[2] - orig[2], now[3] - orig[3]};
    // Back from box sides to the sides as shown: the inverse of toBoxSides.
    switch (((rotate % 360) + 360) % 360) {
        case 90: margins[0] = g[1], margins[1] = g[0], margins[2] = g[3], margins[3] = g[2]; break;
        case 180: margins[0] = g[2], margins[1] = g[1], margins[2] = g[0], margins[3] = g[3]; break;
        case 270: margins[0] = g[3], margins[1] = g[2], margins[2] = g[1], margins[3] = g[0]; break;
        default: margins[0] = g[0], margins[1] = g[3], margins[2] = g[2], margins[3] = g[1]; break;
    }
    for (int i = 0; i < 4; ++i) margins[i] = std::max(0.0, std::round(margins[i] * 1000) / 1000);
    return true;
}

bool setPageMargins(Document& doc, int page, const double margins[4], const std::string& date, std::string& err) {
    doc.completePages();
    RefId r;
    if (page < 0 || size_t(page) >= doc.pageCount()) {
        err = "page index out of range";
        return false;
    }
    for (int i = 0; i < 4; ++i)
        if (!(margins[i] >= 0 && margins[i] <= 14400)) {
            err = "a margin is out of range";
            return false;
        }
    if (!doc.pageRef(size_t(page), r)) {
        err = "the page is not an indirect object";
        return false;
    }
    const Dict* d = doc.dictOf(makeRef(r.num, r.gen));
    if (!d) {
        err = "the page is not an indirect object";
        return false;
    }
    std::pmr::memory_resource* mr = doc.arena();
    PageEdits edits(doc);
    Dict& pd = edits.page(r);

    // The page as it was before any margins: from our private data, else as it is now.
    const Dict* priv = privateData(doc, d);
    double media[4], crop[4];
    const Obj* ownMedia = nullptr;
    const Obj* ownCrop = nullptr;
    const Obj* ownTrim = nullptr;
    if (priv) {
        ownMedia = priv->get("MediaBox"), ownCrop = priv->get("CropBox"), ownTrim = priv->get("TrimBox");
        if (!readBox(doc, priv->get("Media"), media) || !readBox(doc, priv->get("Crop"), crop)) priv = nullptr;
    }
    if (!priv) {
        ownMedia = d->get("MediaBox"), ownCrop = d->get("CropBox"), ownTrim = d->get("TrimBox");
        if (!readBox(doc, inheritedFrom(doc, d, "MediaBox"), media)) media[0] = media[1] = 0, media[2] = 612, media[3] = 792;
        int rotate = 0;
        double box[4];
        doc.pageBox(size_t(page), box, rotate);  // the crop box within the media box
        crop[0] = std::min(box[0], box[2]), crop[1] = std::min(box[1], box[3]);
        crop[2] = std::max(box[0], box[2]), crop[3] = std::max(box[1], box[3]);
    }
    int rotate = 0;
    {
        double box[4];
        doc.pageBox(size_t(page), box, rotate);
    }
    double g[4];
    toBoxSides(margins, rotate, g);
    const bool none = g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0;
    const double nc[4] = {crop[0] - g[0], crop[1] - g[1], crop[2] + g[2], crop[3] + g[3]};
    if (nc[2] - nc[0] > 14400 || nc[3] - nc[1] > 14400) {
        err = "the page would be larger than 14400 points";
        return false;
    }

    auto restore = [&](const char* key, const Obj* v) {
        if (v) dictSet(pd, key, *v);
        else erase(pd, key);
    };
    // /PieceInfo without our entry; none when it is left empty.
    Dict* pieces = nullptr;
    if (const Dict* pi = d->get("PieceInfo") ? doc.dictOf(*d->get("PieceInfo")) : nullptr) {
        pieces = newDict(mr);
        for (const auto& kv : pi->v)
            if (kv.first != kPiece) pieces->v.push_back(kv);
    }
    if (none) {
        if (!privateData(doc, d)) return true;  // no margins, none asked
        restore("MediaBox", ownMedia);
        restore("CropBox", ownCrop);
        restore("TrimBox", ownTrim);
        if (pieces && !pieces->v.empty()) dictSet(pd, "PieceInfo", makeDict(pieces));
        else erase(pd, "PieceInfo");
    } else {
        const double nm[4] = {std::min(media[0], nc[0]), std::min(media[1], nc[1]), std::max(media[2], nc[2]),
                              std::max(media[3], nc[3])};
        dictSet(pd, "MediaBox", boxObj(nm, mr));
        dictSet(pd, "CropBox", boxObj(nc, mr));
        if (!ownTrim) dictSet(pd, "TrimBox", boxObj(crop, mr));  // the trim box defaults to the crop box
        Dict* p = newDict(mr);
        dictSet(*p, "Media", boxObj(media, mr));
        dictSet(*p, "Crop", boxObj(crop, mr));
        if (ownMedia) dictSet(*p, "MediaBox", *ownMedia);
        if (ownCrop) dictSet(*p, "CropBox", *ownCrop);
        if (ownTrim) dictSet(*p, "TrimBox", *ownTrim);
        Dict* ours = newDict(mr);
        dictSet(*ours, "LastModified", makeString(date, mr));
        dictSet(*ours, "Private", makeDict(p));
        if (!pieces) pieces = newDict(mr);
        dictSet(*pieces, kPiece, makeDict(ours));
        dictSet(pd, "PieceInfo", makeDict(pieces));
        dictSet(pd, "LastModified", makeString(date, mr));  // required with /PieceInfo
    }
    edits.publish();
    doc.reindexPages();
    return true;
}

bool rotatePages(Document& doc, const std::vector<int>& pages, int degrees, std::string& err) {
    if (degrees % 90 != 0) {
        err = "the rotation is not a multiple of 90 degrees";
        return false;
    }
    doc.completePages();
    const size_t n = doc.pageCount();
    std::vector<std::pair<RefId, int>> todo;
    std::unordered_set<uint32_t> seen;
    for (int i : pages) {
        if (i < 0 || size_t(i) >= n) {
            err = "page index out of range";
            return false;
        }
        RefId r;
        if (!doc.pageRef(size_t(i), r)) {
            err = "the page is not an indirect object";
            return false;
        }
        if (!seen.insert(r.num).second) continue;
        double box[4];
        int rotate = 0;
        doc.pageBox(size_t(i), box, rotate);
        todo.push_back({r, ((rotate + degrees) % 360 + 360) % 360});
    }
    PageEdits edits(doc);
    for (auto& [r, rot] : todo) dictSet(edits.page(r), "Rotate", makeInt(rot));
    edits.publish();
    doc.reindexPages();
    return true;
}

}  // namespace leyenda
