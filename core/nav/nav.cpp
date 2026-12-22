// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/nav.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

#include "syntax/document.h"
#include "syntax/lexer.h"
#include "text/text.h"

namespace leyenda {

namespace {

constexpr int kMaxTreeDepth = 64;
constexpr size_t kMaxTreeNodes = 1 << 20;
constexpr size_t kMaxOutlineItems = 1 << 20;
constexpr size_t kMaxLinks = 1 << 16;

// PDFDocEncoding where it differs from Latin-1 (0x18-0x1F, 0x80-0xA0); 0 = undefined.
constexpr char16_t kPdfDoc18[8] = {0x02D8, 0x02C7, 0x02C6, 0x02D9, 0x02DD, 0x02DB, 0x02DA, 0x02DC};
constexpr char16_t kPdfDoc80[33] = {0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044, 0x2039,
                                    0x203A, 0x2212, 0x2030, 0x201E, 0x201C, 0x201D, 0x2018, 0x2019, 0x201A,
                                    0x2122, 0xFB01, 0xFB02, 0x0141, 0x0152, 0x0160, 0x0178, 0x017D, 0x0131,
                                    0x0142, 0x0153, 0x0161, 0x017E, 0,      0x20AC};

// The bytes of a string object (escapes and hex decoded), or the raw characters of a name.
std::string bytesOf(const Obj& o) {
    std::string t;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), t);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), t);
    else if (o.t == ObjType::Name) t.assign(o.str());
    return t;
}

double nan() { return std::numeric_limits<double>::quiet_NaN(); }

double numOr(Document& doc, const Array* a, size_t i) {
    if (!a || i >= a->v.size()) return nan();
    const Obj v = doc.resolve(a->v[i]);
    if (!v.isNum()) return nan();
    const double d = v.num();
    return std::isfinite(d) ? d : nan();
}

Fit fitOf(std::string_view n) {
    if (n == "XYZ") return Fit::XYZ;
    if (n == "Fit") return Fit::Page;
    if (n == "FitH") return Fit::H;
    if (n == "FitV") return Fit::V;
    if (n == "FitR") return Fit::R;
    if (n == "FitB") return Fit::B;
    if (n == "FitBH") return Fit::BH;
    if (n == "FitBV") return Fit::BV;
    return Fit::None;
}

// Reads the view part of a destination array (everything after the page).
void destView(Document& doc, const Array* a, Dest& d) {
    const Obj f = a->v.size() > 1 ? doc.resolve(a->v[1]) : Obj();
    d.fit = f.t == ObjType::Name ? fitOf(f.str()) : Fit::None;
    switch (d.fit) {
        case Fit::XYZ:
            d.left = numOr(doc, a, 2);
            d.top = numOr(doc, a, 3);
            d.zoom = numOr(doc, a, 4);
            if (d.zoom == 0) d.zoom = nan();  // 0 means unchanged
            break;
        case Fit::H:
        case Fit::BH: d.top = numOr(doc, a, 2); break;
        case Fit::V:
        case Fit::BV: d.left = numOr(doc, a, 2); break;
        case Fit::R:
            d.left = numOr(doc, a, 2);
            d.bottom = numOr(doc, a, 3);
            d.right = numOr(doc, a, 4);
            d.top = numOr(doc, a, 5);
            break;
        default: break;
    }
}

// Finds 'key' in a name tree. Kids whose /Limits exclude the key are skipped when 'prune'.
bool nameTreeFind(Document& doc, const Obj& root, std::string_view key, bool prune, Obj& out) {
    std::vector<std::pair<Obj, int>> stack{{root, 0}};
    std::unordered_set<const Dict*> seen;
    size_t visits = 0;
    while (!stack.empty() && visits++ < kMaxTreeNodes) {
        auto [o, depth] = stack.back();
        stack.pop_back();
        const Dict* n = doc.dictOf(o);
        if (!n || !seen.insert(n).second) continue;
        if (const Obj* names = n->get("Names")) {
            const Obj na = doc.resolve(*names);
            if (na.t == ObjType::Arr)
                for (size_t i = 0; i + 1 < na.a->v.size(); i += 2)
                    if (bytesOf(doc.resolve(na.a->v[i])) == key) {
                        out = na.a->v[i + 1];
                        return true;
                    }
        }
        if (depth >= kMaxTreeDepth) continue;
        const Obj* kids = n->get("Kids");
        const Obj ka = kids ? doc.resolve(*kids) : Obj();
        if (ka.t != ObjType::Arr) continue;
        for (size_t i = ka.a->v.size(); i-- > 0;) {
            const Obj& kid = ka.a->v[i];
            if (prune)
                if (const Dict* kd = doc.dictOf(kid))
                    if (const Obj* lim = kd->get("Limits")) {
                        const Obj la = doc.resolve(*lim);
                        if (la.t == ObjType::Arr && la.a->v.size() >= 2) {
                            const std::string lo = bytesOf(doc.resolve(la.a->v[0]));
                            const std::string hi = bytesOf(doc.resolve(la.a->v[1]));
                            if (key < std::string_view(lo) || key > std::string_view(hi)) continue;
                        }
                    }
            stack.push_back({kid, depth + 1});
        }
    }
    return false;
}

// All (key, value) pairs of a number tree, in tree order.
std::vector<std::pair<int64_t, Obj>> numberTree(Document& doc, const Obj& root) {
    std::vector<std::pair<int64_t, Obj>> out;
    std::vector<std::pair<Obj, int>> stack{{root, 0}};
    std::unordered_set<const Dict*> seen;
    size_t visits = 0;
    while (!stack.empty() && visits++ < kMaxTreeNodes && out.size() < kMaxTreeNodes) {
        auto [o, depth] = stack.back();
        stack.pop_back();
        const Dict* n = doc.dictOf(o);
        if (!n || !seen.insert(n).second) continue;
        if (const Obj* nums = n->get("Nums")) {
            const Obj na = doc.resolve(*nums);
            if (na.t == ObjType::Arr)
                for (size_t i = 0; i + 1 < na.a->v.size(); i += 2) {
                    const Obj k = doc.resolve(na.a->v[i]);
                    if (k.isNum()) out.push_back({toInt64(k.num()), na.a->v[i + 1]});
                }
        }
        if (depth >= kMaxTreeDepth) continue;
        const Obj* kids = n->get("Kids");
        const Obj ka = kids ? doc.resolve(*kids) : Obj();
        if (ka.t != ObjType::Arr) continue;
        for (size_t i = ka.a->v.size(); i-- > 0;) stack.push_back({ka.a->v[i], depth + 1});
    }
    return out;
}

std::string fileSpec(Document& doc, const Obj& f) {
    const Obj v = doc.resolve(f);
    if (v.t == ObjType::Str || v.t == ObjType::HexStr) return textString(v);
    if (v.t != ObjType::Dct) return {};
    for (const char* k : {"UF", "F", "Unix", "Mac", "DOS"})
        if (const Obj* e = v.d->get(k)) {
            std::string s = textString(doc.resolve(*e));
            if (!s.empty()) return s;
        }
    return {};
}

std::string roman(int n, bool upper) {
    static const struct {
        int v;
        const char* s;
    } kR[] = {{1000, "m"}, {900, "cm"}, {500, "d"}, {400, "cd"}, {100, "c"}, {90, "xc"}, {50, "l"},
              {40, "xl"},  {10, "x"},   {9, "ix"},  {5, "v"},    {4, "iv"},  {1, "i"}};
    std::string s;
    for (const auto& r : kR)
        while (n >= r.v) {
            s += r.s;
            n -= r.v;
        }
    if (upper)
        for (char& c : s) c = char(c - 'a' + 'A');
    return s;
}

}  // namespace

// ---------------------------------------------------------------- text strings

std::string textStringBytes(std::string_view b) {
    std::string out;
    const size_t n = b.size();
    auto u = [&](size_t i) { return uint8_t(b[i]); };
    if (n >= 2 && ((u(0) == 0xFE && u(1) == 0xFF) || (u(0) == 0xFF && u(1) == 0xFE))) {
        const bool le = u(0) == 0xFF;
        bool lang = false;
        for (size_t i = 2; i + 1 < n; i += 2) {
            char32_t c = le ? char32_t(u(i) | u(i + 1) << 8) : char32_t(u(i) << 8 | u(i + 1));
            if (c == 0x1B) {  // language tag between two escapes
                lang = !lang;
                continue;
            }
            if (lang) continue;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
                const char32_t lo = le ? char32_t(u(i + 2) | u(i + 3) << 8) : char32_t(u(i + 2) << 8 | u(i + 3));
                if (lo >= 0xDC00 && lo < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                } else {
                    c = 0xFFFD;
                }
            } else if (c >= 0xD800 && c < 0xE000) {
                c = 0xFFFD;
            }
            appendUtf8(out, c);
        }
        return out;
    }
    if (n >= 3 && u(0) == 0xEF && u(1) == 0xBB && u(2) == 0xBF) {
        for (char32_t c : utf8ToUtf32(b.data() + 3, n - 3)) appendUtf8(out, c);
        return out;
    }
    for (size_t i = 0; i < n; ++i) {
        const uint8_t c = u(i);
        char32_t v = c;
        if (c >= 0x18 && c < 0x20) v = kPdfDoc18[c - 0x18];
        else if (c >= 0x80 && c <= 0xA0) v = kPdfDoc80[c - 0x80];
        if (v == 0) v = 0xFFFD;
        appendUtf8(out, v);
    }
    return out;
}

std::string nameString(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '#' && i + 2 < raw.size() && hexValue(raw[i + 1]) >= 0 && hexValue(raw[i + 2]) >= 0) {
            out += char(hexValue(raw[i + 1]) << 4 | hexValue(raw[i + 2]));
            i += 2;
        } else {
            out += raw[i];
        }
    }
    return out;
}

std::string textString(const Obj& o) {
    if (o.t != ObjType::Str && o.t != ObjType::HexStr) return {};
    return textStringBytes(bytesOf(o));
}

// ---------------------------------------------------------------- destinations and actions

Dest::Dest() : left(nan()), top(nan()), right(nan()), bottom(nan()), zoom(nan()) {}

Dest parseDest(Document& doc, const Obj& in, int depth) {
    Dest d;
    if (depth > 4) return d;
    const Obj o = doc.resolve(in);
    if (o.t == ObjType::Arr) {
        if (o.a->v.empty()) return d;
        d.page = doc.pageIndex(o.a->v[0]);
        destView(doc, o.a, d);
    } else if (o.t == ObjType::Name || o.t == ObjType::Str || o.t == ObjType::HexStr) {
        const std::string key = bytesOf(o);
        Obj v;
        const Dict* cat = doc.catalog();
        bool found = false;
        if (cat && o.t == ObjType::Name)
            if (const Obj* dests = cat->get("Dests"))
                if (const Dict* dd = doc.dictOf(*dests))
                    if (const Obj* e = dd->get(key)) {
                        v = *e;
                        found = true;
                    }
        if (!found && cat)
            if (const Obj* names = cat->get("Names"))
                if (const Dict* nd = doc.dictOf(*names))
                    if (const Obj* tree = nd->get("Dests"))
                        found = nameTreeFind(doc, *tree, key, true, v) || nameTreeFind(doc, *tree, key, false, v);
        if (!found && cat && o.t != ObjType::Name)  // some files use strings as keys of /Dests
            if (const Obj* dests = cat->get("Dests"))
                if (const Dict* dd = doc.dictOf(*dests))
                    if (const Obj* e = dd->get(key)) {
                        v = *e;
                        found = true;
                    }
        if (found) return parseDest(doc, v, depth + 1);
    } else if (o.t == ObjType::Dct) {
        if (const Obj* inner = o.d->get("D")) return parseDest(doc, *inner, depth + 1);
    }
    return d;
}

bool findDest(Document& doc, std::string_view name, Dest& out) {
    // Try the name as a string key, then as a name key.
    Obj s;
    s.t = ObjType::HexStr;
    std::string hex;
    static const char* kHex = "0123456789ABCDEF";
    for (unsigned char c : name) {
        hex += kHex[c >> 4];
        hex += kHex[c & 15];
    }
    s.sv = {hex.data(), uint32_t(hex.size())};
    out = parseDest(doc, s);
    if (out.page >= 0) return true;
    Obj nm;
    nm.t = ObjType::Name;
    nm.sv = {name.data(), uint32_t(name.size())};
    out = parseDest(doc, nm);
    return out.page >= 0;
}

Action parseAction(Document& doc, const Obj& in) {
    Action act;
    const Obj o = doc.resolve(in);
    if (o.t != ObjType::Dct) return act;
    const Dict* a = o.d;
    const Obj* so = a->get("S");
    const Obj s = so ? doc.resolve(*so) : Obj();
    const std::string_view type = s.t == ObjType::Name ? s.str() : std::string_view{};
    auto get = [&](const char* k) {
        const Obj* e = a->get(k);
        return e ? doc.resolve(*e) : Obj();
    };
    if (type == "GoTo") {
        act.kind = ActionKind::GoTo;
        if (const Obj* d = a->get("D")) act.dest = parseDest(doc, *d);
    } else if (type == "URI") {
        act.kind = ActionKind::URI;
        act.uri = bytesOf(get("URI"));
        act.uri.erase(std::remove(act.uri.begin(), act.uri.end(), '\0'), act.uri.end());
    } else if (type == "GoToR") {
        act.kind = ActionKind::GoToR;
        if (const Obj* f = a->get("F")) act.file = fileSpec(doc, *f);
        const Obj d = get("D");
        if (d.t == ObjType::Arr && !d.a->v.empty()) {
            const Obj p = doc.resolve(d.a->v[0]);
            if (p.isNum() && p.num() >= 0 && p.num() < 2147483647.0) act.dest.page = int(p.num());
            destView(doc, d.a, act.dest);
        } else if (d.t == ObjType::Name || d.t == ObjType::Str || d.t == ObjType::HexStr) {
            act.name = bytesOf(d);
        }
        act.newWindow = get("NewWindow").t == ObjType::Bool && get("NewWindow").b;
    } else if (type == "Launch") {
        act.kind = ActionKind::Launch;
        if (const Obj* f = a->get("F")) act.file = fileSpec(doc, *f);
        if (act.file.empty())
            if (const Dict* w = doc.dictOf(get("Win")))
                if (const Obj* f = w->get("F")) act.file = textString(doc.resolve(*f));
        act.newWindow = get("NewWindow").t == ObjType::Bool && get("NewWindow").b;
    } else if (type == "Named") {
        act.kind = ActionKind::Named;
        const Obj n = get("N");
        if (n.t == ObjType::Name) act.name = nameString(n.str());
    } else if (type == "JavaScript") {
        act.kind = ActionKind::JavaScript;
    } else if (!type.empty()) {
        act.kind = ActionKind::Other;
        act.name = nameString(type);
    }
    return act;
}

Action parseTarget(Document& doc, const Dict* holder) {
    if (!holder) return {};
    if (const Obj* d = holder->get("Dest")) {
        Action act;
        act.kind = ActionKind::GoTo;
        act.dest = parseDest(doc, *d);
        return act;
    }
    if (const Obj* a = holder->get("A")) return parseAction(doc, *a);
    return {};
}

// ---------------------------------------------------------------- outline

std::vector<OutlineItem> readOutline(Document& doc) {
    std::vector<OutlineItem> items;
    const Dict* cat = doc.catalog();
    const Obj* ol = cat ? cat->get("Outlines") : nullptr;
    const Dict* root = ol ? doc.dictOf(*ol) : nullptr;
    const Obj* first = root ? root->get("First") : nullptr;
    if (!first) return items;
    struct Frame {
        Obj node;
        int depth, parent, prev;
    };
    std::vector<Frame> stack{{*first, 0, -1, -1}};
    std::unordered_set<const Dict*> seen;
    seen.insert(root);
    while (!stack.empty() && items.size() < kMaxOutlineItems) {
        const Frame f = stack.back();
        stack.pop_back();
        const Dict* n = doc.dictOf(f.node);
        if (!n || !seen.insert(n).second) continue;
        const int k = int(items.size());
        OutlineItem it;
        if (const Obj* t = n->get("Title")) it.title = textString(doc.resolve(*t));
        for (char& c : it.title)
            if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        it.depth = f.depth;
        it.parent = f.parent;
        if (const Obj* c = n->get("Count")) {
            const Obj cv = doc.resolve(*c);
            it.open = cv.isNum() && cv.num() > 0;
        }
        if (const Obj* fl = n->get("F")) {
            const int64_t v = toInt64(doc.resolve(*fl).num());
            it.italic = v & 1;
            it.bold = v & 2;
        }
        if (const Obj* c = n->get("C")) {
            const Obj ca = doc.resolve(*c);
            if (ca.t == ObjType::Arr && ca.a->v.size() == 3)
                for (int i = 0; i < 3; ++i)
                    it.color[i] = float(std::clamp(doc.resolve(ca.a->v[size_t(i)]).num(), 0.0, 1.0));
        }
        it.action = parseTarget(doc, n);
        items.push_back(std::move(it));
        if (f.prev >= 0) items[size_t(f.prev)].next = k;
        if (f.parent >= 0) items[size_t(f.parent)].children++;
        if (const Obj* nx = n->get("Next")) stack.push_back({*nx, f.depth, f.parent, k});
        if (f.depth < 255)
            if (const Obj* ch = n->get("First")) stack.push_back({*ch, f.depth + 1, k, -1});
    }
    return items;
}

// ---------------------------------------------------------------- links

std::vector<Link> readLinks(Document& doc, const Dict* page) {
    std::vector<Link> links;
    const Obj* an = page ? page->get("Annots") : nullptr;
    const Obj arr = an ? doc.resolve(*an) : Obj();
    if (arr.t != ObjType::Arr) return links;
    for (const Obj& e : arr.a->v) {
        if (links.size() >= kMaxLinks) break;
        const Dict* a = doc.dictOf(e);
        if (!a) continue;
        const Obj* st = a->get("Subtype");
        if (!st || !doc.resolve(*st).isName("Link")) continue;
        const Obj* r = a->get("Rect");
        const Obj ra = r ? doc.resolve(*r) : Obj();
        if (ra.t != ObjType::Arr || ra.a->v.size() < 4) continue;
        Link l;
        bool ok = true;
        for (size_t i = 0; i < 4; ++i) {
            l.rect[i] = numOr(doc, ra.a, i);
            ok = ok && !std::isnan(l.rect[i]);
        }
        if (!ok) continue;
        if (l.rect[0] > l.rect[2]) std::swap(l.rect[0], l.rect[2]);
        if (l.rect[1] > l.rect[3]) std::swap(l.rect[1], l.rect[3]);
        if (const Obj* q = a->get("QuadPoints")) {
            const Obj qa = doc.resolve(*q);
            if (qa.t == ObjType::Arr && qa.a->v.size() % 8 == 0 && qa.a->v.size() <= 8 * 1024) {
                for (size_t i = 0; i < qa.a->v.size() && ok; ++i) {
                    const double v = numOr(doc, qa.a, i);
                    ok = !std::isnan(v);
                    l.quads.push_back(v);
                }
                if (!ok) l.quads.clear();
            }
        }
        l.action = parseTarget(doc, a);
        links.push_back(std::move(l));
    }
    return links;
}

// ---------------------------------------------------------------- page labels

PageLabels::PageLabels(Document& doc) {
    const Dict* cat = doc.catalog();
    const Obj* pl = cat ? cat->get("PageLabels") : nullptr;
    if (!pl) return;
    for (auto& [key, val] : numberTree(doc, *pl)) {
        if (key < 0 || key > INT32_MAX) continue;
        const Dict* d = doc.dictOf(val);
        Range r{int(key), 0, {}, 1, Obj()};
        if (d) {
            if (const Obj* s = d->get("S")) {
                const Obj sv = doc.resolve(*s);
                if (sv.t == ObjType::Name && sv.str().size() == 1 && std::string_view("DRrAa").find(sv.str()[0]) != std::string_view::npos)
                    r.style = sv.str()[0];
            }
            if (const Obj* p = d->get("P")) {
                r.prefixObj = doc.resolve(*p);
                r.prefix = textString(r.prefixObj);
            }
            if (const Obj* st = d->get("St")) {
                const Obj sv = doc.resolve(*st);
                if (sv.isNum() && sv.num() >= 1 && sv.num() < 1e9) r.first = int(sv.num());
            }
        }
        ranges_.push_back(std::move(r));
    }
    std::stable_sort(ranges_.begin(), ranges_.end(), [](const Range& a, const Range& b) { return a.start < b.start; });
    // A repeated key: the first one wins.
    ranges_.erase(std::unique(ranges_.begin(), ranges_.end(),
                              [](const Range& a, const Range& b) { return a.start == b.start; }),
                  ranges_.end());
}

bool PageLabels::parts(int page, char& style, Obj& prefix, int64_t& number) const {
    if (ranges_.empty() || page < 0) return false;
    auto it = std::upper_bound(ranges_.begin(), ranges_.end(), page,
                               [](int p, const Range& r) { return p < r.start; });
    if (it == ranges_.begin()) return false;
    const Range& r = *(it - 1);
    style = r.style;
    prefix = r.prefixObj;
    number = int64_t(r.first) + (page - r.start);
    return true;
}

std::string PageLabels::label(int page) const {
    if (ranges_.empty() || page < 0) return {};
    auto it = std::upper_bound(ranges_.begin(), ranges_.end(), page,
                               [](int p, const Range& r) { return p < r.start; });
    if (it == ranges_.begin()) return {};
    const Range& r = *(it - 1);
    const int64_t n = int64_t(r.first) + (page - r.start);
    std::string s = r.prefix;
    switch (r.style) {
        case 'D': s += std::to_string(n); break;
        case 'R':
        case 'r':
            if (n < 5000) s += roman(int(n), r.style == 'R');
            else s += std::to_string(n);
            break;
        case 'A':
        case 'a': {
            const int64_t reps = (n - 1) / 26 + 1;
            if (reps <= 64) s.append(size_t(reps), char((r.style == 'A' ? 'A' : 'a') + (n - 1) % 26));
            else s += std::to_string(n);
            break;
        }
        default: break;
    }
    return s;
}

int PageLabels::find(std::string_view label, int pageCount) const {
    for (int i = 0; i < pageCount; ++i)
        if (this->label(i) == label) return i;
    return -1;
}

// ---------------------------------------------------------------- metadata

std::string infoString(Document& doc, std::string_view key) {
    const Obj& tr = doc.trailer();
    const Obj* info = tr.t == ObjType::Dct ? tr.d->get("Info") : nullptr;
    const Dict* d = info ? doc.dictOf(*info) : nullptr;
    const Obj* v = d ? d->get(key) : nullptr;
    if (!v) return {};
    const Obj o = doc.resolve(*v);
    if (o.t == ObjType::Name) return nameString(o.str());
    return textString(o);
}

std::string xmpMetadata(Document& doc) {
    const Dict* cat = doc.catalog();
    const Obj* m = cat ? cat->get("Metadata") : nullptr;
    const Obj o = m ? doc.resolve(*m) : Obj();
    if (o.t != ObjType::Strm) return {};
    std::vector<uint8_t> out;
    if (!doc.decode(o.s, out, false)) return {};
    return std::string(out.begin(), out.end());
}

}  // namespace leyenda
