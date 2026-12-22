// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/forms.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include "nav/nav.h"
#include "syntax/document.h"

namespace leyenda {

namespace {

constexpr size_t kMaxFields = 1 << 16;
constexpr size_t kMaxNodes = 1 << 18;
constexpr size_t kMaxWidgets = 1 << 12;
constexpr int kMaxDepth = 64;

struct Inherited {
    std::string ft;
    uint32_t ff = 0;
    Obj v, dv;
    int maxLen = -1;
    std::string da;
    int q = 0;
};

void values(Document& doc, const Obj& o, std::vector<std::string>& out) {
    const Obj v = doc.resolve(o);
    if (v.t == ObjType::Str || v.t == ObjType::HexStr) out.push_back(textString(v));
    else if (v.t == ObjType::Name) out.push_back(nameString(v.str()));
    else if (v.t == ObjType::Arr)
        for (const Obj& e : v.a->v) {
            if (out.size() >= kMaxWidgets) break;
            const Obj ev = doc.resolve(e);
            if (ev.t == ObjType::Str || ev.t == ObjType::HexStr) out.push_back(textString(ev));
            else if (ev.t == ObjType::Name) out.push_back(nameString(ev.str()));
        }
}

// Adds what the additional actions (/AA) of a field or widget dictionary do to 'calc' and 'script'.
void fieldActions(Document& doc, const Dict* d, bool& calc, bool& script) {
    const Obj* aa = d ? d->get("AA") : nullptr;
    const Dict* aad = aa ? doc.dictOf(*aa) : nullptr;
    if (!aad) return;
    if (const Obj* c = aad->get("C"))
        if (doc.dictOf(*c)) calc = true;
    for (const char* k : {"K", "F", "V"}) {
        const Obj* a = aad->get(k);
        const Dict* ad = a ? doc.dictOf(*a) : nullptr;
        if (!ad) continue;
        const Obj* s = ad->get("S");
        if (ad->get("JS") || (s && doc.resolve(*s).isName("JavaScript"))) script = true;
    }
}

// True if 'o' is a JavaScript action, or a chain of actions (/Next) that holds one.
bool scriptAction(Document& doc, const Obj& o, size_t& budget) {
    std::vector<Obj> stack{o};
    std::unordered_set<const Dict*> seen;
    while (!stack.empty() && budget > 0) {
        --budget;
        const Obj v = doc.resolve(stack.back());
        stack.pop_back();
        if (v.t == ObjType::Arr) {
            for (const Obj& e : v.a->v) stack.push_back(e);
            continue;
        }
        const Dict* a = doc.dictOf(v);
        if (!a || !seen.insert(a).second) continue;
        const Obj* s = a->get("S");
        if (a->get("JS") || (s && doc.resolve(*s).isName("JavaScript"))) return true;
        if (const Obj* nx = a->get("Next")) stack.push_back(*nx);
    }
    return false;
}

// True if any action of an additional-actions dictionary (/AA) is JavaScript. The field value actions
// (calculate, keystroke, format, validate) are reported per field instead.
bool scriptActions(Document& doc, const Dict* holder, size_t& budget) {
    const Obj* aa = holder ? holder->get("AA") : nullptr;
    const Dict* aad = aa ? doc.dictOf(*aa) : nullptr;
    if (!aad) return false;
    for (const auto& kv : aad->v) {
        if (kv.first == "C" || kv.first == "K" || kv.first == "F" || kv.first == "V") continue;
        if (scriptAction(doc, kv.second, budget)) return true;
    }
    return false;
}

bool documentScripts(Document& doc) {
    const Dict* cat = doc.catalog();
    if (!cat) return false;
    size_t budget = kMaxNodes;
    if (const Obj* n = cat->get("Names"))
        if (const Dict* nd = doc.dictOf(*n))
            if (const Obj* js = nd->get("JavaScript"))
                if (const Dict* jd = doc.dictOf(*js)) {
                    for (const char* k : {"Names", "Kids"}) {
                        const Obj* e = jd->get(k);
                        const Obj ev = e ? doc.resolve(*e) : Obj();
                        if (ev.t == ObjType::Arr && !ev.a->v.empty()) return true;
                    }
                }
    if (const Obj* oa = cat->get("OpenAction"))
        if (scriptAction(doc, *oa, budget)) return true;
    if (scriptActions(doc, cat, budget)) return true;
    for (const OutlineItem& it : readOutline(doc))
        if (it.action.kind == ActionKind::JavaScript) return true;
    for (size_t i = 0, n = doc.pageCount(); i < n && budget > 0; ++i) {
        const Page pg = doc.page(i);
        if (scriptActions(doc, pg.dict, budget)) return true;
        const Obj* an = pg.dict ? pg.dict->get("Annots") : nullptr;
        const Obj arr = an ? doc.resolve(*an) : Obj();
        if (arr.t != ObjType::Arr) continue;
        for (const Obj& e : arr.a->v) {
            if (budget == 0) break;
            --budget;
            const Dict* a = doc.dictOf(e);
            if (!a) continue;
            if (const Obj* act = a->get("A"))
                if (scriptAction(doc, *act, budget)) return true;
            if (scriptActions(doc, a, budget)) return true;
        }
    }
    return false;
}

const Dict* acroForm(Document& doc) {
    const Dict* cat = doc.catalog();
    const Obj* af = cat ? cat->get("AcroForm") : nullptr;
    return af ? doc.dictOf(*af) : nullptr;
}

}  // namespace

FormInfo readFormInfo(Document& doc) {
    FormInfo info;
    info.hasDocumentScripts = documentScripts(doc);
    const Dict* cat = doc.catalog();
    const Dict* form = acroForm(doc);
    if (!form) return info;
    if (const Obj* nr = cat->get("NeedsRendering")) {
        const Obj v = doc.resolve(*nr);
        info.needsRendering = v.t == ObjType::Bool && v.b;
    }
    if (const Obj* co = form->get("CO")) {
        const Obj v = doc.resolve(*co);
        if (v.t == ObjType::Arr && !v.a->v.empty()) info.hasCalculations = true;
    }
    const Obj* fo = form->get("Fields");
    const Obj fields = fo ? doc.resolve(*fo) : Obj();
    if (fields.t == ObjType::Arr) {
        std::vector<std::pair<Obj, int>> stack;
        for (size_t i = fields.a->v.size(); i-- > 0;) stack.push_back({fields.a->v[i], 0});
        std::unordered_set<const Dict*> seen;
        size_t visits = 0;
        while (!stack.empty() && visits++ < kMaxNodes) {
            const auto [node, depth] = stack.back();
            stack.pop_back();
            const Dict* n = doc.dictOf(node);
            if (!n || !seen.insert(n).second) continue;
            fieldActions(doc, n, info.hasCalculations, info.hasScripts);
            bool terminal = true;
            if (const Obj* k = n->get("Kids")) {
                const Obj ka = doc.resolve(*k);
                if (ka.t == ObjType::Arr)
                    for (const Obj& kid : ka.a->v) {
                        const Dict* kd = doc.dictOf(kid);
                        if (!kd) continue;
                        if (kd->get("T")) {
                            terminal = false;
                            if (depth < kMaxDepth) stack.push_back({kid, depth + 1});
                        } else {
                            fieldActions(doc, kd, info.hasCalculations, info.hasScripts);  // a widget
                        }
                    }
            }
            if (terminal) ++info.fieldCount;
        }
    }
    if (const Obj* x = form->get("XFA")) {
        const Obj v = doc.resolve(*x);
        if (v.t == ObjType::Arr || v.t == ObjType::Strm)
            info.xfa = info.needsRendering || info.fieldCount == 0 ? FormInfo::XfaOnly : FormInfo::Hybrid;
    }
    return info;
}

std::vector<FormField> readForm(Document& doc) {
    std::vector<FormField> out;
    const Dict* form = acroForm(doc);
    const Obj* fo = form ? form->get("Fields") : nullptr;
    const Obj fields = fo ? doc.resolve(*fo) : Obj();
    if (fields.t != ObjType::Arr) return out;

    // Widgets without /P: found through the pages' /Annots, indexed on first need.
    std::unordered_map<const Dict*, int> pageOf;
    bool indexed = false;
    auto widgetPage = [&](const Dict* w) -> int {
        if (const Obj* p = w->get("P")) {
            const int i = doc.pageIndex(*p);
            if (i >= 0) return i;
        }
        if (!indexed) {
            indexed = true;
            doc.completePages();
            const size_t n = doc.pageCount();
            for (size_t i = 0; i < n; ++i) {
                const Dict* pd = doc.page(i).dict;
                const Obj* an = pd ? pd->get("Annots") : nullptr;
                const Obj a = an ? doc.resolve(*an) : Obj();
                if (a.t != ObjType::Arr) continue;
                for (const Obj& e : a.a->v)
                    if (const Dict* ad = doc.dictOf(e)) pageOf.emplace(ad, int(i));
            }
        }
        auto it = pageOf.find(w);
        return it == pageOf.end() ? -1 : it->second;
    };

    auto addWidget = [&](FormField& f, const Dict* w, const Obj& wref) {
        if (f.widgets.size() >= kMaxWidgets) return;
        FormField::Widget x;
        x.ref = wref;
        if (const Obj* r = w->get("Rect")) {
            const Obj ra = doc.resolve(*r);
            if (ra.t == ObjType::Arr && ra.a->v.size() >= 4) {
                for (size_t i = 0; i < 4; ++i) {
                    const double v = doc.resolve(ra.a->v[i]).num();
                    x.rect[i] = std::isfinite(v) ? v : 0;
                }
                if (x.rect[0] > x.rect[2]) std::swap(x.rect[0], x.rect[2]);
                if (x.rect[1] > x.rect[3]) std::swap(x.rect[1], x.rect[3]);
            }
        }
        if (const Obj* ap = w->get("AP"))
            if (const Dict* apd = doc.dictOf(*ap))
                if (const Obj* n = apd->get("N"))
                    if (const Dict* nd = doc.dictOf(*n))
                        for (const auto& [k, v] : nd->v)
                            if (k != "Off") {
                                x.onState = nameString(k);
                                break;
                            }
        if (const Obj* as = w->get("AS")) {
            const Obj a = doc.resolve(*as);
            x.on = a.t == ObjType::Name && !x.onState.empty() && nameString(a.str()) == x.onState;
        }
        x.page = widgetPage(w);
        f.widgets.push_back(std::move(x));
    };

    struct Frame {
        Obj node;
        std::string prefix;
        Inherited inh;
        int depth;
    };
    std::vector<Frame> stack;
    Inherited top;
    if (const Obj* da = form->get("DA")) top.da = textString(doc.resolve(*da));
    if (const Obj* q = form->get("Q")) top.q = int(std::clamp(doc.resolve(*q).num(), 0.0, 2.0));
    for (size_t i = fields.a->v.size(); i-- > 0;) stack.push_back({fields.a->v[i], {}, top, 0});
    std::unordered_set<const Dict*> seen;
    size_t visits = 0;
    while (!stack.empty() && visits++ < kMaxNodes && out.size() < kMaxFields) {
        Frame fr = std::move(stack.back());
        stack.pop_back();
        const Dict* n = doc.dictOf(fr.node);
        if (!n || !seen.insert(n).second) continue;
        Inherited inh = fr.inh;
        if (const Obj* ft = n->get("FT")) {
            const Obj v = doc.resolve(*ft);
            if (v.t == ObjType::Name) inh.ft.assign(v.str());
        }
        if (const Obj* ff = n->get("Ff")) inh.ff = uint32_t(std::clamp(doc.resolve(*ff).num(), 0.0, 4294967295.0));
        if (const Obj* v = n->get("V")) inh.v = *v;
        if (const Obj* da = n->get("DA")) inh.da = textString(doc.resolve(*da));
        if (const Obj* q = n->get("Q")) inh.q = int(std::clamp(doc.resolve(*q).num(), 0.0, 2.0));
        if (const Obj* v = n->get("DV")) inh.dv = *v;
        if (const Obj* m = n->get("MaxLen")) {
            const double v = doc.resolve(*m).num(-1);
            inh.maxLen = v >= 0 && v < 1e9 ? int(v) : -1;
        }
        std::string name = fr.prefix;
        if (const Obj* t = n->get("T")) {
            const std::string part = textString(doc.resolve(*t));
            name = name.empty() ? part : name + "." + part;
        }

        std::vector<std::pair<const Dict*, Obj>> widgets;
        std::vector<Obj> children;
        if (const Obj* k = n->get("Kids")) {
            const Obj ka = doc.resolve(*k);
            if (ka.t == ObjType::Arr)
                for (const Obj& kid : ka.a->v) {
                    const Dict* kd = doc.dictOf(kid);
                    if (!kd) continue;
                    if (kd->get("T")) children.push_back(kid);
                    else if (!seen.count(kd)) widgets.emplace_back(kd, kid);
                }
        } else {
            widgets.emplace_back(n, fr.node);  // a field and its widget in one dictionary
        }
        for (size_t i = children.size(); i-- > 0;)
            if (fr.depth < kMaxDepth) stack.push_back({children[i], name, inh, fr.depth + 1});
        if (!children.empty() && widgets.empty()) continue;  // a non-terminal field

        FormField f;
        f.name = name;
        if (const Obj* tu = n->get("TU")) f.label = textString(doc.resolve(*tu));
        f.flags = inh.ff;
        f.maxLen = inh.maxLen;
        f.ref = fr.node;
        f.da = inh.da;
        f.quadding = inh.q;
        if (inh.ft == "Tx") f.type = FormField::Text;
        else if (inh.ft == "Btn") f.type = inh.ff & (1u << 16) ? FormField::Push : inh.ff & (1u << 15) ? FormField::Radio : FormField::Checkbox;
        else if (inh.ft == "Ch") f.type = inh.ff & (1u << 17) ? FormField::Combo : FormField::List;
        else if (inh.ft == "Sig") f.type = FormField::Signature;
        if (f.type == FormField::Signature) f.isSigned = doc.resolve(inh.v).t == ObjType::Dct;
        else values(doc, inh.v, f.values);
        if (f.type != FormField::Signature) values(doc, inh.dv, f.defaults);
        if (const Obj* opt = n->get("Opt")) {
            const Obj oa = doc.resolve(*opt);
            if (oa.t == ObjType::Arr)
                for (const Obj& e : oa.a->v) {
                    if (f.options.size() >= kMaxWidgets) break;
                    const Obj ev = doc.resolve(e);
                    FormField::Option o;
                    if (ev.t == ObjType::Arr && ev.a->v.size() >= 2) {
                        o.exportValue = textString(doc.resolve(ev.a->v[0]));
                        o.display = textString(doc.resolve(ev.a->v[1]));
                    } else {
                        o.exportValue = o.display = textString(ev);
                    }
                    f.options.push_back(std::move(o));
                }
        }
        fieldActions(doc, n, f.hasCalculation, f.hasScripts);
        for (const auto& [w, wref] : widgets) {
            seen.insert(w);
            addWidget(f, w, wref);
            if (w != n) fieldActions(doc, w, f.hasCalculation, f.hasScripts);
        }
        out.push_back(std::move(f));
    }
    return out;
}

}  // namespace leyenda
