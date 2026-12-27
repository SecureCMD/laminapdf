// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/annots.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include "nav/nav.h"
#include "syntax/document.h"

namespace leyenda {

namespace {

constexpr size_t kMaxAnnots = 1 << 16;
constexpr size_t kMaxFiles = 1 << 16;
constexpr size_t kMaxTreeNodes = 1 << 20;
constexpr int kMaxTreeDepth = 64;

std::string text(Document& doc, const Dict* d, const char* key) {
    const Obj* o = d ? d->get(key) : nullptr;
    if (!o) return {};
    const Obj v = doc.resolve(*o);
    if (v.t == ObjType::Name) return nameString(v.str());
    return textString(v);
}

double num(Document& doc, const Obj& o, double def) {
    const Obj v = doc.resolve(o);
    return v.isNum() && std::isfinite(v.num()) ? v.num() : def;
}

}  // namespace

EmbeddedFile fileSpec(Document& doc, const Obj& spec) {
    EmbeddedFile f;
    const Obj v = doc.resolve(spec);
    if (v.t == ObjType::Str || v.t == ObjType::HexStr) {
        f.name = textString(v);
        return f;
    }
    if (v.t != ObjType::Dct) return f;
    const Dict* d = v.d;
    for (const char* k : {"UF", "F", "Unix", "Mac", "DOS"}) {
        f.name = text(doc, d, k);
        if (!f.name.empty()) break;
    }
    f.description = text(doc, d, "Desc");
    const Obj* ef = d->get("EF");
    const Dict* efd = ef ? doc.dictOf(*ef) : nullptr;
    if (efd)
        for (const char* k : {"F", "UF"})
            if (const Obj* s = efd->get(k)) {
                const Obj sv = doc.resolve(*s);
                if (sv.t == ObjType::Strm) {
                    f.stream = sv.s;
                    break;
                }
            }
    if (f.stream) {
        const Dict* sd = f.stream->dict;
        f.mime = text(doc, sd, "Subtype");
        if (const Obj* p = sd->get("Params"))
            if (const Dict* pd = doc.dictOf(*p)) {
                if (const Obj* sz = pd->get("Size")) {
                    const double n = num(doc, *sz, -1);
                    if (n >= 0 && n < 9e15) f.size = int64_t(n);
                }
                f.created = text(doc, pd, "CreationDate");
                f.modified = text(doc, pd, "ModDate");
            }
    }
    return f;
}

std::vector<AnnotInfo> readAnnots(Document& doc, const Dict* page) {
    std::vector<AnnotInfo> out;
    const Obj* an = page ? page->get("Annots") : nullptr;
    const Obj arr = an ? doc.resolve(*an) : Obj();
    if (arr.t != ObjType::Arr) return out;
    std::unordered_map<const Dict*, int> index;
    std::vector<const Dict*> dicts;
    for (const Obj& e : arr.a->v) {
        if (out.size() >= kMaxAnnots) break;
        const Dict* a = doc.dictOf(e);
        if (!a || index.count(a)) continue;
        AnnotInfo x;
        x.type = text(doc, a, "Subtype");
        if (const Obj* r = a->get("Rect")) {
            const Obj ra = doc.resolve(*r);
            if (ra.t == ObjType::Arr && ra.a->v.size() >= 4) {
                for (size_t i = 0; i < 4; ++i) x.rect[i] = num(doc, ra.a->v[i], 0);
                if (x.rect[0] > x.rect[2]) std::swap(x.rect[0], x.rect[2]);
                if (x.rect[1] > x.rect[3]) std::swap(x.rect[1], x.rect[3]);
            }
        }
        x.contents = text(doc, a, "Contents");
        x.author = text(doc, a, "T");
        x.subject = text(doc, a, "Subj");
        x.name = text(doc, a, "NM");
        x.modified = text(doc, a, "M");
        x.created = text(doc, a, "CreationDate");
        x.state = text(doc, a, "State");
        x.stateModel = text(doc, a, "StateModel");
        if (const Obj* rt = a->get("RT")) x.replyGroup = doc.resolve(*rt).isName("Group");
        if (const Obj* f = a->get("F")) x.flags = uint32_t(std::clamp(num(doc, *f, 0), 0.0, 4294967295.0));
        if (const Obj* c = a->get("C")) {
            const Obj ca = doc.resolve(*c);
            if (ca.t == ObjType::Arr) {
                const auto& v = ca.a->v;
                if (v.size() == 1) {
                    const float g = float(std::clamp(num(doc, v[0], 0), 0.0, 1.0));
                    x.color[0] = x.color[1] = x.color[2] = g;
                    x.hasColor = true;
                } else if (v.size() == 3) {
                    for (int i = 0; i < 3; ++i) x.color[i] = float(std::clamp(num(doc, v[size_t(i)], 0), 0.0, 1.0));
                    x.hasColor = true;
                } else if (v.size() == 4) {
                    const double k = std::clamp(num(doc, v[3], 0), 0.0, 1.0);
                    for (int i = 0; i < 3; ++i)
                        x.color[i] = float((1 - std::clamp(num(doc, v[size_t(i)], 0), 0.0, 1.0)) * (1 - k));
                    x.hasColor = true;
                }
            }
        }
        if (const Obj* ca = a->get("CA")) x.opacity = float(std::clamp(num(doc, *ca, 1), 0.0, 1.0));
        if (const Obj* q = a->get("QuadPoints")) {
            const Obj qa = doc.resolve(*q);
            if (qa.t == ObjType::Arr && qa.a->v.size() % 8 == 0 && qa.a->v.size() <= 8 * 4096)
                for (const Obj& v : qa.a->v) x.quads.push_back(num(doc, v, 0));
        }
        {
            auto flat = [&](const Obj& o, int depth, auto& self) -> void {
                const Obj v = doc.resolve(o);
                if (v.t != ObjType::Arr || x.points.size() > 2 * 65536) return;
                if (depth == 0 && !v.a->v.empty() && doc.resolve(v.a->v[0]).t == ObjType::Arr) {
                    for (const Obj& s1 : v.a->v) self(s1, 1, self);
                    return;
                }
                const size_t n = v.a->v.size() & ~size_t(1);
                for (size_t k = 0; k < n; ++k) x.points.push_back(num(doc, v.a->v[k], 0));
            };
            if (const Obj* iw = a->get("LPInkWords")) {
                const Obj words = doc.resolve(*iw);
                if (words.t == ObjType::Arr && words.a->v.size() <= 2 * 65536)
                    for (size_t k = 0; k + 1 < words.a->v.size(); k += 2) {
                        const Obj t = doc.resolve(words.a->v[k]), q = doc.resolve(words.a->v[k + 1]);
                        if ((t.t != ObjType::Str && t.t != ObjType::HexStr) || q.t != ObjType::Arr || q.a->v.size() != 8) continue;
                        x.inkWords.push_back(textString(t));
                        for (const Obj& v : q.a->v) x.inkQuads.push_back(num(doc, v, 0));
                    }
            }
            if (const Obj* src = a->get("LPSrcInk")) x.snapped = doc.dictOf(*src) != nullptr;
            if (const Obj* il = a->get("InkList")) flat(*il, 0, flat);
            else if (const Obj* l = a->get("L")) flat(*l, 1, flat);
            else if (const Obj* vs = a->get("Vertices")) flat(*vs, 1, flat);
        }
        if (const Obj* oc = a->get("OC"))
            if (const Dict* g = doc.dictOf(*oc)) {
                // A membership dictionary: its first group.
                if (const Obj* ocgs = g->get("OCGs")) {
                    const Obj v = doc.resolve(*ocgs);
                    g = v.t == ObjType::Arr ? (v.a->v.empty() ? nullptr : doc.dictOf(v.a->v[0])) : doc.dictOf(*ocgs);
                }
                if (g) x.layer = text(doc, g, "Name");
            }
        if (x.type == "Square")
            if (const Obj* t = a->get(kTapeKey)) x.tape = doc.resolve(*t).t == ObjType::Bool && doc.resolve(*t).b;
        if (x.type == "FileAttachment")
            if (const Obj* fs = a->get("FS")) {
                x.file = fileSpec(doc, *fs);
                x.hasFile = true;
            }
        index.emplace(a, int(out.size()));
        dicts.push_back(a);
        out.push_back(std::move(x));
    }
    // Links between annotations of the page.
    auto indexOf = [&](const Dict* a, const char* key) {
        const Obj* o = a->get(key);
        const Dict* t = o ? doc.dictOf(*o) : nullptr;
        auto it = t ? index.find(t) : index.end();
        return it == index.end() ? -1 : it->second;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        const int irt = indexOf(dicts[i], "IRT");
        if (irt != int(i)) out[i].inReplyTo = irt;
        const int pop = indexOf(dicts[i], "Popup");
        if (pop >= 0 && pop != int(i)) out[i].popup = pop;
        if (out[i].type == "Popup") {
            const int par = indexOf(dicts[i], "Parent");
            if (par != int(i)) out[i].parent = par;
        }
    }
    // Break reply cycles: a reply chain must end at an annotation that replies to nothing.
    for (size_t i = 0; i < out.size(); ++i) {
        size_t steps = 0;
        for (int k = out[i].inReplyTo; k >= 0; k = out[size_t(k)].inReplyTo)
            if (++steps > out.size()) {
                out[i].inReplyTo = -1;
                break;
            }
    }
    return out;
}

std::vector<EmbeddedFile> readAttachments(Document& doc) {
    std::vector<EmbeddedFile> out;
    const Dict* cat = doc.catalog();
    const Obj* names = cat ? cat->get("Names") : nullptr;
    const Dict* nd = names ? doc.dictOf(*names) : nullptr;
    const Obj* tree = nd ? nd->get("EmbeddedFiles") : nullptr;
    if (!tree) return out;
    std::vector<std::pair<Obj, int>> stack{{*tree, 0}};
    std::unordered_set<const Dict*> seen;
    size_t visits = 0;
    while (!stack.empty() && visits++ < kMaxTreeNodes && out.size() < kMaxFiles) {
        auto [o, depth] = stack.back();
        stack.pop_back();
        const Dict* n = doc.dictOf(o);
        if (!n || !seen.insert(n).second) continue;
        if (const Obj* na = n->get("Names")) {
            const Obj a = doc.resolve(*na);
            if (a.t == ObjType::Arr)
                for (size_t i = 0; i + 1 < a.a->v.size() && out.size() < kMaxFiles; i += 2) {
                    EmbeddedFile f = fileSpec(doc, a.a->v[i + 1]);
                    if (f.name.empty()) f.name = textString(doc.resolve(a.a->v[i]));
                    out.push_back(std::move(f));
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

bool readEmbeddedFile(Document& doc, const EmbeddedFile& f, std::vector<uint8_t>& out) {
    out.clear();
    return f.stream && !doc.attachmentsLocked() && doc.decodeEmbedded(f.stream, out);
}

}  // namespace leyenda
