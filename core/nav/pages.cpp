// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/pages.h"

#include <algorithm>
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
Obj relabel(Document& doc, const std::vector<int>& order) {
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
        int64_t n = 0;
        const bool has = labels.parts(order[k], s, p, n);
        const bool same = k > 0 && has == had && s == style && sameObj(p, prefix) && (s == 0 || n == number + 1);
        style = s;
        prefix = p;
        number = n;
        had = has;
        if (same) continue;
        Dict* r = newDict(mr);
        if (has && s) dictSet(*r, "S", makeName(std::string_view(&s, 1), mr));
        if (has && p.t != ObjType::Null) dictSet(*r, "P", p);
        if (has && s && n != 1 && n > 0) dictSet(*r, "St", makeInt(n));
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

bool arrangePages(Document& doc, const std::vector<int>& order, ArrangeResult& result, std::string& err) {
    result.changed.clear();
    Tree t;
    if (!readTree(doc, t, err)) return false;
    const size_t n = t.pages.size();
    if (order.empty()) {
        err = "a document needs a page";
        return false;
    }
    for (int i : order)
        if (i < 0 || size_t(i) >= n) {
            err = "page index out of range";
            return false;
        }
    bool same = order.size() == n;
    for (size_t k = 0; same && k < n; ++k) same = order[k] == int(k);
    if (same) return true;

    std::pmr::memory_resource* mr = doc.arena();
    // Which places keep a page itself (its first place) and which get a copy; which pages are deleted.
    std::vector<char> deleted(n, 1), copy(order.size(), 0);
    for (size_t k = 0; k < order.size(); ++k) {
        if (deleted[size_t(order[k])]) deleted[size_t(order[k])] = 0;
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
    const Obj labels = relabel(doc, order);

    // The page at each new place: the page itself or a new copy.
    std::vector<RefId> placed(order.size());
    for (size_t k = 0; k < order.size(); ++k)
        placed[k] = copy[k] ? RefId{doc.newObjectNumber(), 0} : t.pages[size_t(order[k])];
    // The pages that keep their place among themselves stay in their nodes; the others are taken out and put
    // back after the page before them.
    std::vector<int> firsts;
    std::vector<size_t> firstAt;
    for (size_t k = 0; k < order.size(); ++k)
        if (!copy[k]) {
            firsts.push_back(order[k]);
            firstAt.push_back(k);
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
        if (!copy[k] && !stays[k]) takeOut(placed[k]);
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
