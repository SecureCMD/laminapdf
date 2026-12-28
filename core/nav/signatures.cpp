// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "nav/signatures.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "nav/nav.h"
#include "sign/cms.h"
#include "sign/der.h"
#include "sign/pubkey.h"
#include "sign/tsp.h"
#include "syntax/document.h"
#include "syntax/lexer.h"

namespace leyenda {

namespace {

constexpr size_t kMaxSignatures = 1 << 14;
constexpr size_t kMaxNodes = 1 << 18;
constexpr size_t kMaxWidgets = 1 << 12;
constexpr size_t kMaxChanged = 1 << 20;  // objects classified after a signature
constexpr int kMaxDepth = 64;
constexpr size_t kMaxCertificates = 64;  // per signature

std::string bytes(const Obj& o) {
    std::string t;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), t);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), t);
    return t;
}

// A text string; bytes without a byte order mark that are valid UTF-8 with non-ASCII characters are taken as
// UTF-8 (some signers write names that way).
std::string signerText(const Obj& o) {
    const std::string b = bytes(o);
    if (b.size() >= 2 && ((uint8_t(b[0]) == 0xfe && uint8_t(b[1]) == 0xff) || uint8_t(b[0]) == 0xef))
        return textString(o);  // a byte order mark
    bool high = false;
    for (size_t i = 0; i < b.size();) {
        const auto c = uint8_t(b[i]);
        size_t n = 0;  // continuation bytes
        if (c >= 0xc2 && c <= 0xdf) n = 1;
        else if (c >= 0xe0 && c <= 0xef) n = 2;
        else if (c >= 0xf0 && c <= 0xf4) n = 3;
        else if (c >= 0x80) return textString(o);
        if (i + n >= b.size() && n) return textString(o);
        for (size_t k = 1; k <= n; ++k)
            if ((uint8_t(b[i + k]) & 0xc0) != 0x80) return textString(o);
        high |= n > 0;
        i += n + 1;
    }
    return high ? b : textString(o);
}

// ---- DER (and BER with indefinite lengths), as far as CMS and certificates need it ----------------------

using der::Tlv;

bool readTlv(const uint8_t* p, const uint8_t* e, Tlv& t) { return der::read(p, e, t); }

// The elements inside an element's contents.
std::vector<Tlv> kids(const Tlv& t) {
    std::vector<Tlv> out;
    for (const uint8_t* p = t.v; p < t.ve && out.size() < 4096;) {
        Tlv c;
        if (!der::read(p, t.ve, c)) break;
        out.push_back(c);
        p = c.next;
    }
    return out;
}

bool oidIs(const Tlv& t, std::initializer_list<uint8_t> o) {
    return t.tag == 0x06 && size_t(t.ve - t.v) == o.size() && std::equal(o.begin(), o.end(), t.v);
}

std::string derString(const Tlv& t) {
    if (t.tag == 0x1e) {  // BMPString: UTF-16BE
        std::string u16("\xfe\xff");
        u16.append(reinterpret_cast<const char*>(t.v), size_t(t.ve - t.v));
        return textStringBytes(u16);
    }
    if (t.tag == 0x0c || t.tag == 0x13 || t.tag == 0x16 || t.tag == 0x14)
        return std::string(reinterpret_cast<const char*>(t.v), size_t(t.ve - t.v));
    return {};
}

// The common name of an X.501 name, else its organization.
std::string nameOf(const Tlv& name) {
    std::string cn, org;
    for (const Tlv& set : kids(name))
        for (const Tlv& atv : kids(set)) {
            const auto kv = kids(atv);
            if (kv.size() < 2) continue;
            if (oidIs(kv[0], {0x55, 0x04, 0x03}) && cn.empty()) cn = derString(kv[1]);
            else if (oidIs(kv[0], {0x55, 0x04, 0x0a}) && org.empty()) org = derString(kv[1]);
        }
    return cn.empty() ? org : cn;
}

bool sameBytes(const Tlv& a, const Tlv& b) {
    return a.ve - a.v == b.ve - b.v && std::equal(a.v, a.ve, b.v);
}

// A certificate's issuer, serial number and subject.
struct Cert {
    Tlv issuer, serial, subject;
    bool ok = false;
};

Cert certOf(const Tlv& c) {
    Cert out;
    const auto top = kids(c);
    if (top.empty() || top[0].tag != 0x30) return out;
    auto tbs = kids(top[0]);
    size_t i = !tbs.empty() && tbs[0].tag == 0xa0 ? 1 : 0;  // version
    if (tbs.size() < i + 5) return out;
    out.serial = tbs[i];
    out.issuer = tbs[i + 2];
    out.subject = tbs[i + 4];
    out.ok = out.serial.tag == 0x02 && out.issuer.tag == 0x30 && out.subject.tag == 0x30;
    return out;
}

std::string derTime(const Tlv& t) {
    std::string s(reinterpret_cast<const char*>(t.v), size_t(t.ve - t.v));
    if (t.tag == 0x17 && s.size() >= 12) s = (s[0] < '5' ? "20" : "19") + s;  // UTCTime: two-digit year
    else if (t.tag != 0x18) return {};
    if (s.size() < 14 || !std::all_of(s.begin(), s.begin() + 14, [](char c) { return c >= '0' && c <= '9'; }))
        return {};
    return "D:" + s.substr(0, 14) + "Z";
}

// The signer's name, the signing time and the certificates (the signer's first) of a CMS SignedData
// (ISO 32000-2 12.8.3.3).
void cmsInfo(const std::string& der, std::string& signer, std::string& time, std::vector<std::string>& out) {
    const auto* p = reinterpret_cast<const uint8_t*>(der.data());
    Tlv ci;
    if (!readTlv(p, p + der.size(), ci) || ci.tag != 0x30) return;
    const auto top = kids(ci);
    if (top.size() < 2 || top[1].tag != 0xa0) return;
    const auto inner = kids(top[1]);
    if (inner.empty() || inner[0].tag != 0x30) return;
    const auto sd = kids(inner[0]);
    std::vector<Cert> certs;
    std::vector<std::string> encodings;
    const Tlv* infos = nullptr;
    for (size_t i = 3; i < sd.size(); ++i) {
        if (sd[i].tag == 0xa0)
            for (const Tlv& c : kids(sd[i]))
                if (c.tag == 0x30 && certs.size() < kMaxCertificates)
                    if (Cert x = certOf(c); x.ok) certs.push_back(x), encodings.emplace_back(c.encoding());
        if (sd[i].tag == 0x31) infos = &sd[i];
    }
    out = encodings;
    if (!infos) return;
    const auto si = kids(*infos);
    if (si.empty()) return;
    const auto f = kids(si[0]);
    if (f.size() < 3) return;
    const Cert* who = nullptr;
    if (f[1].tag == 0x30) {  // issuer and serial number
        const auto is = kids(f[1]);
        if (is.size() >= 2)
            for (const Cert& c : certs)
                if (sameBytes(c.serial, is[1]) && sameBytes(c.issuer, is[0])) who = &c;
    }
    if (who && who != &certs[0]) std::swap(out[0], out[size_t(who - certs.data())]);
    if (!who && !certs.empty()) who = &certs[0];
    if (who && signer.empty()) signer = nameOf(who->subject);
    if (time.empty() && f.size() > 3 && f[3].tag == 0xa0)
        for (const Tlv& attr : kids(f[3])) {
            const auto kv = kids(attr);
            if (kv.size() < 2 || !oidIs(kv[0], {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x05})) continue;
            const auto vals = kids(kv[1]);
            if (!vals.empty()) time = derTime(vals[0]);
        }
}

// ---- objects ---------------------------------------------------------------------------------------

bool equalObj(const Obj& a, const Obj& b, int depth = 0) {
    if (depth > kMaxDepth) return false;
    if (a.isNum() && b.isNum()) return a.num() == b.num();
    if (a.t != b.t) return false;
    switch (a.t) {
        case ObjType::Null: return true;
        case ObjType::Bool: return a.b == b.b;
        case ObjType::Name:
        case ObjType::Str:
        case ObjType::HexStr: return a.str() == b.str();
        case ObjType::Ref: return a.ref.num == b.ref.num && a.ref.gen == b.ref.gen;
        case ObjType::Arr:
            if (a.a->v.size() != b.a->v.size()) return false;
            for (size_t i = 0; i < a.a->v.size(); ++i)
                if (!equalObj(a.a->v[i], b.a->v[i], depth + 1)) return false;
            return true;
        case ObjType::Dct: {
            if (a.d->v.size() != b.d->v.size()) return false;
            for (const auto& [k, v] : a.d->v) {
                const Obj* w = b.d->get(k);
                if (!w || !equalObj(v, *w, depth + 1)) return false;
            }
            return true;
        }
        case ObjType::Strm: {
            Obj da, db;
            da.t = db.t = ObjType::Dct;
            da.d = a.s->dict;
            db.d = b.s->dict;
            return a.s->len == b.s->len && (a.s->len == 0 || memcmp(a.s->data, b.s->data, a.s->len) == 0) &&
                   equalObj(da, db, depth + 1);
        }
        default: return false;
    }
}

const Dict* dictIn(const Obj& o) {
    return o.t == ObjType::Dct ? o.d : o.t == ObjType::Strm ? o.s->dict : nullptr;
}

bool typeIs(const Dict* d, std::string_view t) {
    const Obj* v = d ? d->get("Type") : nullptr;
    return v && v->isName(t);
}

// The field a widget or field dictionary belongs to, and its inherited field type.
const Dict* fieldOf(Document& doc, const Dict* w) {
    if (!w) return nullptr;
    if (w->get("T") || w->get("FT")) return w;
    const Obj* p = w->get("Parent");
    return p ? doc.dictOf(*p) : w;
}

std::string fieldType(Document& doc, const Dict* f) {
    for (int i = 0; f && i < kMaxDepth; ++i) {
        if (const Obj* ft = f->get("FT")) {
            const Obj v = doc.resolve(*ft);
            if (v.t == ObjType::Name) return std::string(v.str());
        }
        const Obj* p = f->get("Parent");
        f = p ? doc.dictOf(*p) : nullptr;
    }
    return {};
}

Obj fieldValue(Document& doc, const Dict* f) {
    for (int i = 0; f && i < kMaxDepth; ++i) {
        if (const Obj* v = f->get("V")) return doc.resolve(*v);
        const Obj* p = f->get("Parent");
        f = p ? doc.dictOf(*p) : nullptr;
    }
    return Obj();
}

std::string fieldName(Document& doc, const Dict* f) {
    std::vector<std::string> parts;
    for (int i = 0; f && i < kMaxDepth; ++i) {
        if (const Obj* t = f->get("T")) parts.push_back(textString(doc.resolve(*t)));
        const Obj* p = f->get("Parent");
        f = p ? doc.dictOf(*p) : nullptr;
    }
    std::string n;
    for (size_t i = parts.size(); i-- > 0;) n += (n.empty() ? "" : ".") + parts[i];
    return n;
}

SignatureInfo::Widget widgetOf(Document& doc, const Dict* w, int page) {
    SignatureInfo::Widget x;
    x.page = page;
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
    uint32_t flags = 0;
    if (const Obj* f = w->get("F")) flags = uint32_t(std::clamp(doc.resolve(*f).num(), 0.0, 4294967295.0));
    x.visible = x.rect[2] - x.rect[0] > 0 && x.rect[3] - x.rect[1] > 0 && !(flags & (2u | 32u));
    return x;
}

// What a change to an annotation means: a signature widget, another form widget, or an annotation.
uint32_t annotChange(Document& doc, const Dict* a) {
    const Obj* st = a ? a->get("Subtype") : nullptr;
    if (st && st->isName("Widget"))
        return fieldType(doc, fieldOf(doc, a)) == "Sig" ? kSigChangedSignatures : kSigChangedForm;
    return kSigChangedAnnotations;
}

bool isAnnot(const Dict* d) { return d && d->get("Subtype") && d->get("Rect"); }

bool isSigValue(const Dict* d) {
    return typeIs(d, "Sig") || typeIs(d, "DocTimeStamp") || (d && d->get("ByteRange") && d->get("Contents"));
}

// Classifies the changes made by later revisions to the objects they hold.
class Changes {
public:
    Changes(Document& doc, size_t last) : doc_(doc), last_(last) {
        const Obj& tr = doc.trailer();
        if (tr.t == ObjType::Dct) {
            if (const Obj* r = tr.d->get("Root"); r && r->t == ObjType::Ref) root_ = r->ref.num;
            if (const Obj* i = tr.d->get("Info"); i && i->t == ObjType::Ref) info_ = i->ref.num;
        }
        if (const Dict* cat = doc.catalog()) {
            if (const Obj* af = cat->get("AcroForm"); af && af->t == ObjType::Ref) acro_ = af->ref.num;
            if (const Dict* form = cat->get("AcroForm") ? doc.dictOf(*cat->get("AcroForm")) : nullptr)
                if (const Obj* f = form->get("Fields"); f && f->t == ObjType::Ref) fieldsArray_ = f->ref.num;
            if (const Obj* ds = cat->get("DSS"); ds && ds->t == ObjType::Ref) dss_ = ds->ref.num;
        }
        doc.completePages();
        for (size_t i = 0, n = doc.pageCount(); i < n; ++i) {
            const Dict* pd = doc.page(i).dict;
            if (!pd) continue;
            if (const Obj* c = pd->get("Contents")) {
                if (c->t == ObjType::Ref) content_.insert(c->ref.num);
                const Obj ca = doc.resolve(*c);
                if (ca.t == ObjType::Arr)
                    for (const Obj& e : ca.a->v)
                        if (e.t == ObjType::Ref) content_.insert(e.ref.num);
            }
            const Obj* an = pd->get("Annots");
            if (an && an->t == ObjType::Ref) annotsArrays_.insert(an->ref.num);
            const Obj arr = an ? doc.resolve(*an) : Obj();
            if (arr.t != ObjType::Arr) continue;
            for (const Obj& e : arr.a->v) {
                const Dict* a = doc.dictOf(e);
                const Obj* ap = a ? a->get("AP") : nullptr;
                const Dict* apd = ap ? doc.dictOf(*ap) : nullptr;
                if (!apd) continue;
                const uint32_t kind = annotChange(doc, a);
                for (const auto& kv : apd->v) {
                    if (kv.second.t == ObjType::Ref) appearance_.emplace(kv.second.ref.num, kind);
                    const Obj sv = doc.resolve(kv.second);
                    if (sv.t == ObjType::Dct)
                        for (const auto& st : sv.d->v)
                            if (st.second.t == ObjType::Ref) appearance_.emplace(st.second.ref.num, kind);
                }
            }
        }
    }

    // The changes revisions after 'rev' made.
    uint32_t after(size_t rev) {
        auto it = memo_.find(rev);
        if (it != memo_.end()) return it->second;
        const auto& revs = doc_.revisions();
        std::unordered_set<uint32_t> nums;
        for (size_t r = rev + 1; r < revs.size() && nums.size() < kMaxChanged; ++r)
            for (const auto& e : revs[r].entries) nums.insert(e.num);
        uint32_t bits = 0;
        for (uint32_t n : nums) bits |= object(n, rev);
        memo_[rev] = bits;
        return bits;
    }

private:
    uint32_t object(uint32_t num, size_t rev) {
        const Obj old = doc_.objectAt(num, rev), cur = doc_.objectAt(num, last_);
        const Dict* od = dictIn(old);
        const Dict* cd = dictIn(cur);
        if (cur.isNull()) return od && isAnnot(od) ? annotChange(doc_, od) : 0;  // freed
        if (typeIs(cd, "XRef") || typeIs(cd, "ObjStm") || typeIs(cd, "Metadata") || num == info_) return 0;
        if (old.isNull()) {  // a new object: what refers to it tells, except for these
            if (isSigValue(cd)) return kSigChangedSignatures;
            if (typeIs(cd, "DSS") || typeIs(cd, "VRI")) return kSigChangedDss;
            return 0;
        }
        if (equalObj(old, cur)) return 0;
        if (num == root_) return keys(od, cd, [&](std::string_view k, const Obj*, const Obj*) -> uint32_t {
            if (k == "AcroForm") return acroForm(od, cd);
            if (k == "DSS") return kSigChangedDss;
            if (k == "Perms") return kSigChangedSignatures;
            if (k == "Metadata" || k == "Extensions" || k == "Version") return 0;
            if (k == "Pages") return kSigChangedContent;
            return kSigChangedOther;
        });
        if (num == acro_) return fields(od, cd);
        if (num == dss_ || typeIs(cd, "DSS") || typeIs(cd, "VRI")) return kSigChangedDss;
        if (cur.t == ObjType::Strm) {
            if (content_.count(num)) return kSigChangedContent;
            auto ap = appearance_.find(num);
            if (ap != appearance_.end()) return ap->second;
            const Obj* st = cd ? cd->get("Subtype") : nullptr;
            if (typeIs(cd, "XObject") || (st && (st->isName("Form") || st->isName("Image")))) return kSigChangedContent;
            return kSigChangedOther;
        }
        // a page's /Annots, or the form's /Fields, as an object of its own
        if (cur.t == ObjType::Arr && annotsArrays_.count(num)) return annots(&old, &cur);
        if (cur.t == ObjType::Arr && num == fieldsArray_) return fieldList(&old, &cur);
        if (!cd) return kSigChangedOther;
        if (typeIs(cd, "Page")) return keys(od, cd, [&](std::string_view k, const Obj* a, const Obj* b) -> uint32_t {
            if (k == "Annots") return annots(a, b);
            if (k == "LastModified" || k == "PieceInfo" || k == "Metadata" || k == "StructParents") return 0;
            return kSigChangedContent;
        });
        if (typeIs(cd, "Pages")) return kSigChangedContent;
        if (isSigValue(cd)) return kSigChangedSignatures;
        if (isAnnot(cd)) return annotChange(doc_, cd);
        if (cd->get("FT") || cd->get("T") || cd->get("Kids"))
            return fieldType(doc_, cd) == "Sig" ? kSigChangedSignatures : kSigChangedForm;
        for (const char* t : {"Font", "ExtGState", "Pattern", "Shading", "Encoding", "FontDescriptor"})
            if (typeIs(cd, t)) return kSigChangedContent;
        return kSigChangedOther;
    }

    // Changes of the keys of two versions of a dictionary, as 'what' rates each.
    template <class F>
    uint32_t keys(const Dict* a, const Dict* b, F what) {
        if (!a || !b) return kSigChangedOther;
        uint32_t bits = 0;
        auto one = [&](std::string_view k) {
            const Obj* x = a->get(k);
            const Obj* y = b->get(k);
            if (x && y && equalObj(*x, *y)) return;
            bits |= what(k, x, y);
        };
        for (const auto& kv : a->v) one(kv.first);
        for (const auto& kv : b->v)
            if (!a->get(kv.first)) one(kv.first);
        return bits;
    }

    // A page's /Annots: what was added or removed.
    uint32_t annots(const Obj* a, const Obj* b) {
        const Obj x = a ? doc_.resolve(*a) : Obj(), y = b ? doc_.resolve(*b) : Obj();
        std::unordered_set<uint32_t> before, after;
        auto collect = [&](const Obj& arr, std::unordered_set<uint32_t>& s) {
            if (arr.t == ObjType::Arr)
                for (const Obj& e : arr.a->v)
                    if (e.t == ObjType::Ref) s.insert(e.ref.num);
        };
        collect(x, before);
        collect(y, after);
        uint32_t bits = 0;
        for (uint32_t n : after)
            if (!before.count(n)) bits |= annotChange(doc_, doc_.dictOf(doc_.resolveRef({n, 0})));
        for (uint32_t n : before)
            if (!after.count(n)) bits |= kSigChangedAnnotations;
        if (!bits && !equalObj(x, y)) bits = kSigChangedAnnotations;  // direct annotations
        return bits;
    }

    // The catalog's /AcroForm (direct, in the catalog) or the form dictionary itself.
    uint32_t acroForm(const Dict* oldCat, const Dict* newCat) {
        const Obj* a = oldCat->get("AcroForm");
        const Obj* b = newCat->get("AcroForm");
        if (a && b && a->t == ObjType::Ref && b->t == ObjType::Ref) return 0;  // the form object tells
        return fields(a ? doc_.dictOf(*a) : nullptr, b ? doc_.dictOf(*b) : nullptr);
    }

    uint32_t fields(const Dict* a, const Dict* b) {
        if (!b) return kSigChangedForm;
        if (!a) a = b;
        return keys(a, b, [&](std::string_view k, const Obj* x, const Obj* y) -> uint32_t {
            if (k == "SigFlags") return kSigChangedSignatures;
            if (k != "Fields") return kSigChangedForm;
            return fieldList(x, y);
        });
    }

    // Two versions of /Fields: the fields added, and whether any was removed.
    uint32_t fieldList(const Obj* x, const Obj* y) {
        const Obj xa = x ? doc_.resolve(*x) : Obj(), ya = y ? doc_.resolve(*y) : Obj();
        std::unordered_set<uint32_t> before;
        if (xa.t == ObjType::Arr)
            for (const Obj& e : xa.a->v)
                if (e.t == ObjType::Ref) before.insert(e.ref.num);
        uint32_t bits = 0;
        size_t kept = 0;
        if (ya.t == ObjType::Arr)
            for (const Obj& e : ya.a->v) {
                if (e.t == ObjType::Ref && before.count(e.ref.num)) {
                    ++kept;
                    continue;
                }
                bits |= fieldType(doc_, doc_.dictOf(e)) == "Sig" ? kSigChangedSignatures : kSigChangedForm;
            }
        if (kept < before.size()) bits |= kSigChangedForm;  // fields removed
        return bits ? bits : kSigChangedForm;
    }

    Document& doc_;
    size_t last_;
    uint32_t root_ = 0, info_ = 0, acro_ = 0, dss_ = 0, fieldsArray_ = 0;
    std::unordered_set<uint32_t> annotsArrays_;
    std::unordered_set<uint32_t> content_;
    std::unordered_map<uint32_t, uint32_t> appearance_;
    std::unordered_map<size_t, uint32_t> memo_;
};

uint32_t allowedBy(const SignatureInfo& s) {
    constexpr uint32_t kApproval = kSigChangedForm | kSigChangedAnnotations | kSigChangedSignatures | kSigChangedDss;
    if (s.kind != SignatureInfo::Certification) return kApproval;
    if (s.mdp == 1) return kSigChangedDss;
    if (s.mdp == 2) return kSigChangedForm | kSigChangedSignatures | kSigChangedDss;
    return kApproval;
}

void details(Document& doc, SignatureInfo& s, const Dict* v) {
    auto text = [&](const char* k) {
        const Obj* o = v->get(k);
        return o ? signerText(doc.resolve(*o)) : std::string();
    };
    auto name = [&](const char* k) {
        const Obj* o = v->get(k);
        const Obj r = o ? doc.resolve(*o) : Obj();
        return r.t == ObjType::Name ? nameString(r.str()) : std::string();
    };
    s.isSigned = true;
    s.signer = text("Name");
    s.time = text("M");
    s.reason = text("Reason");
    s.location = text("Location");
    s.contact = text("ContactInfo");
    s.filter = name("Filter");
    s.subFilter = name("SubFilter");
    if (typeIs(v, "DocTimeStamp") || s.subFilter == "ETSI.RFC3161") s.kind = SignatureInfo::Timestamp;
    if (const Obj* ref = v->get("Reference")) {
        const Obj ra = doc.resolve(*ref);
        if (ra.t == ObjType::Arr)
            for (const Obj& e : ra.a->v) {
                const Dict* rd = doc.dictOf(e);
                const Obj* tm = rd ? rd->get("TransformMethod") : nullptr;
                if (!tm || !doc.resolve(*tm).isName("DocMDP")) continue;
                s.kind = SignatureInfo::Certification;
                s.mdp = 2;
                if (const Obj* tp = rd->get("TransformParams"))
                    if (const Dict* tpd = doc.dictOf(*tp))
                        if (const Obj* p = tpd->get("P")) s.mdp = std::clamp(toInt(doc.resolve(*p).num(2)), 1, 3);
            }
    }
    if (s.subFilter == "adbe.x509.rsa_sha1") {
        const Obj c = v->get("Cert") ? doc.resolve(*v->get("Cert")) : Obj();
        const Obj first = c.t == ObjType::Arr && !c.a->v.empty() ? doc.resolve(c.a->v[0]) : c;
        const std::string der = bytes(first);
        Tlv t;
        const auto* p = reinterpret_cast<const uint8_t*>(der.data());
        if (readTlv(p, p + der.size(), t))
            if (Cert x = certOf(t); x.ok) {
                if (s.signer.empty()) s.signer = nameOf(x.subject);
                s.certificates.emplace_back(t.encoding());
            }
        if (c.t == ObjType::Arr)
            for (size_t i = 1; i < c.a->v.size() && s.certificates.size() < kMaxCertificates; ++i)
                if (std::string e = bytes(doc.resolve(c.a->v[i])); !e.empty()) s.certificates.push_back(std::move(e));
    } else if (const Obj* c = v->get("Contents")) {
        const std::string contents = bytes(doc.resolve(*c));
        cmsInfo(contents, s.signer, s.time, s.certificates);
        cms::SignedData sd;
        const auto* cp = reinterpret_cast<const uint8_t*>(contents.data());
        if (s.kind != SignatureInfo::Timestamp && cms::parseSignedData(cp, contents.size(), sd) && !sd.signers.empty())
            if (const cms::Attribute* ts = sd.signers[0].unsignedAttr(cms::oid::kSignatureTimeStamp))
                if (!ts->values.empty()) {
                    s.timestamped = true;
                    cms::SignedData token;
                    if (cms::parseSignedData(ts->values[0].data(), ts->values[0].size(), token))
                        for (const auto& cert : token.certificates)
                            if (s.timestampCertificates.size() < kMaxCertificates)
                                s.timestampCertificates.emplace_back(cert->encoding.begin(), cert->encoding.end());
                }
    }
    // the byte range: from the file start, around the /Contents string, to a revision's end
    const Obj* br = v->get("ByteRange");
    const Obj ba = br ? doc.resolve(*br) : Obj();
    if (ba.t != ObjType::Arr || ba.a->v.size() != 4) return;
    int64_t r[4];
    for (size_t i = 0; i < 4; ++i) {
        const Obj n = doc.resolve(ba.a->v[i]);
        if (n.t != ObjType::Int) return;
        r[i] = n.i;
    }
    const uint64_t size = doc.fileSize();
    const uint8_t* data = doc.source().data();
    s.byteRangeOk = r[0] == 0 && r[1] > 0 && r[2] > r[1] && r[3] >= 0 && uint64_t(r[2]) + uint64_t(r[3]) <= size &&
                    data[r[1]] == '<' && data[r[2] - 1] == '>';
    if (s.byteRangeOk) std::copy(r, r + 4, s.byteRange);
    if (!s.byteRangeOk) return;
    const uint64_t end = uint64_t(r[2]) + uint64_t(r[3]);
    const auto& revs = doc.revisions();
    for (size_t i = 0; i < revs.size(); ++i)
        if (end >= revs[i].eof && end <= revs[i].end) {
            s.revision = int(i);
            s.coversRevision = true;
            break;
        }
}

}  // namespace

SignatureReport readSignatures(Document& doc) {
    SignatureReport rep;
    auto& out = rep.signatures;
    std::unordered_map<const Dict*, size_t> byField;  // field dictionary -> signature
    std::unordered_map<const Dict*, size_t> byValue;  // signature dictionary -> signature
    std::unordered_set<const Dict*> placed;           // widgets found on pages

    // Signature fields of the form.
    std::unordered_map<const Dict*, std::pair<size_t, size_t>> widgetAt;  // widget -> (signature, index)
    const Dict* cat = doc.catalog();
    const Obj* af = cat ? cat->get("AcroForm") : nullptr;
    const Dict* form = af ? doc.dictOf(*af) : nullptr;
    const Obj* fo = form ? form->get("Fields") : nullptr;
    const Obj fields = fo ? doc.resolve(*fo) : Obj();
    if (fields.t == ObjType::Arr) {
        std::vector<std::pair<Obj, int>> stack;
        for (size_t i = fields.a->v.size(); i-- > 0;) stack.push_back({fields.a->v[i], 0});
        std::unordered_set<const Dict*> seen;
        size_t visits = 0;
        while (!stack.empty() && visits++ < kMaxNodes && out.size() < kMaxSignatures) {
            const auto [node, depth] = stack.back();
            stack.pop_back();
            const Dict* n = doc.dictOf(node);
            if (!n || !seen.insert(n).second) continue;
            std::vector<const Dict*> widgets;
            bool terminal = true;
            if (const Obj* k = n->get("Kids")) {
                const Obj ka = doc.resolve(*k);
                if (ka.t == ObjType::Arr)
                    for (size_t i = ka.a->v.size(); i-- > 0;) {
                        const Dict* kd = doc.dictOf(ka.a->v[i]);
                        if (!kd) continue;
                        if (kd->get("T")) {
                            terminal = false;
                            if (depth < kMaxDepth) stack.push_back({ka.a->v[i], depth + 1});
                        } else {
                            widgets.push_back(kd);
                        }
                    }
                std::reverse(widgets.begin(), widgets.end());
            } else {
                widgets.push_back(n);
            }
            if (!terminal && widgets.empty()) continue;
            if (fieldType(doc, n) != "Sig") continue;
            SignatureInfo s;
            s.field = fieldName(doc, n);
            byField[n] = out.size();
            for (const Dict* w : widgets) {
                if (s.widgets.size() >= kMaxWidgets) break;
                int page = -1;
                if (const Obj* p = w->get("P")) page = doc.pageIndex(*p);
                widgetAt[w] = {out.size(), s.widgets.size()};
                s.widgets.push_back(widgetOf(doc, w, page));
            }
            out.push_back(std::move(s));
        }
    }

    // Signature widgets on pages: pages for the form's widgets, and fields the form does not list.
    doc.completePages();
    for (size_t pi = 0, np = doc.pageCount(); pi < np && out.size() < kMaxSignatures; ++pi) {
        const Dict* pd = doc.page(pi).dict;
        const Obj* an = pd ? pd->get("Annots") : nullptr;
        const Obj arr = an ? doc.resolve(*an) : Obj();
        if (arr.t != ObjType::Arr) continue;
        for (const Obj& e : arr.a->v) {
            const Dict* a = doc.dictOf(e);
            const Obj* st = a ? a->get("Subtype") : nullptr;
            if (!st || !st->isName("Widget") || !placed.insert(a).second) continue;
            if (auto w = widgetAt.find(a); w != widgetAt.end()) {
                out[w->second.first].widgets[w->second.second].page = int(pi);
                continue;
            }
            const Dict* f = fieldOf(doc, a);
            if (fieldType(doc, f) != "Sig") continue;
            auto it = byField.find(f);
            if (it == byField.end()) {
                SignatureInfo s;
                s.source = SignatureInfo::PageWidget;
                s.field = fieldName(doc, f);
                it = byField.emplace(f, out.size()).first;
                out.push_back(std::move(s));
            }
            if (out[it->second].widgets.size() < kMaxWidgets) out[it->second].widgets.push_back(widgetOf(doc, a, int(pi)));
        }
    }

    // Values, and the signatures of the catalog's /Perms.
    for (const auto& [f, i] : byField) {
        const Obj v = fieldValue(doc, f);
        if (v.t == ObjType::Dct) {
            details(doc, out[i], v.d);
            byValue.emplace(v.d, i);
        }
    }
    if (const Obj* pe = cat ? cat->get("Perms") : nullptr)
        if (const Dict* pd = doc.dictOf(*pe))
            for (const char* key : {"DocMDP", "UR3", "UR"}) {
                const Obj* r = pd->get(key);
                const Dict* v = r ? doc.dictOf(*r) : nullptr;
                if (!v) continue;
                auto it = byValue.find(v);
                if (it == byValue.end()) {
                    SignatureInfo s;
                    s.source = SignatureInfo::Perms;
                    details(doc, s, v);
                    it = byValue.emplace(v, out.size()).first;
                    out.push_back(std::move(s));
                }
                SignatureInfo& s = out[it->second];
                if (key[0] == 'D') {
                    s.kind = SignatureInfo::Certification;
                    if (!s.mdp) s.mdp = 2;
                } else {
                    s.kind = SignatureInfo::UsageRights;
                }
            }

    // What changed after each signature.
    const auto& revs = doc.revisions();
    rep.revisions = int(revs.size());
    uint32_t certAllowed = ~0u;
    for (const SignatureInfo& s : out)
        if (s.kind == SignatureInfo::Certification && s.isSigned) certAllowed &= allowedBy(s);
    if (!revs.empty()) {
        Changes ch(doc, revs.size() - 1);
        for (SignatureInfo& s : out) {
            if (s.revision < 0) continue;
            s.changes = ch.after(size_t(s.revision));
            uint32_t allowed = allowedBy(s);
            if (s.kind == SignatureInfo::Approval) allowed &= certAllowed;
            s.verdict = !s.changes ? SignatureInfo::Unchanged
                        : (s.changes & ~allowed) ? SignatureInfo::NotAllowed
                                                 : SignatureInfo::Allowed;
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const SignatureInfo& a, const SignatureInfo& b) {
        const int ra = a.revision < 0 ? 1 << 30 : a.revision, rb = b.revision < 0 ? 1 << 30 : b.revision;
        return ra < rb;
    });
    return rep;
}

std::vector<SignatureCheck> checkSignatures(const uint8_t* data, size_t size, const SignatureReport& report) {
    std::vector<SignatureCheck> out(report.signatures.size());
    for (size_t i = 0; i < out.size(); ++i) {
        const SignatureInfo& s = report.signatures[i];
        const int64_t* r = s.byteRange;
        if (!s.isSigned || !s.byteRangeOk || s.subFilter == "adbe.x509.rsa_sha1" ||
            uint64_t(r[2]) + uint64_t(r[3]) > size || r[1] >= r[2])
            continue;
        std::string der;
        decodeHex(std::string_view(reinterpret_cast<const char*>(data) + r[1] + 1, size_t(r[2] - r[1] - 2)), der);
        cms::SignedData sd;
        if (!cms::parseSignedData(reinterpret_cast<const uint8_t*>(der.data()), der.size(), sd) || sd.signers.empty())
            continue;
        const cms::SignerInfo& si = sd.signers[0];
        SignatureCheck& c = out[i];
        auto hashRanges = [&](crypto::Hash::Algorithm a) {
            crypto::Hash h(a);
            h.update(data, size_t(r[1]));
            h.update(data + r[2], size_t(r[3]));
            der::Bytes d(crypto::Hash::size(a));
            h.finish(d.data());
            return d;
        };
        const auto alg = cms::hashOf(si.digestAlgorithm.oid);
        // What the signature value signs: the signed attributes, else the content itself (the byte range, or the
        // SHA-1 of it an adbe.pkcs7.sha1 signature holds).
        der::Bytes signedDigest;
        if (sd.content && sd.contentType == cms::oid::kTstInfo) {
            // a document time-stamp: the token's message imprint is the digest of the byte range
            cms::SignedData token;
            tsp::TstInfo info;
            const auto ia = tsp::parseToken(reinterpret_cast<const uint8_t*>(der.data()), der.size(), token, info)
                                ? cms::hashOf(info.hashOid)
                                : std::nullopt;
            if (ia && info.imprint.size() == crypto::Hash::size(*ia))
                c.digest = hashRanges(*ia) == info.imprint ? Check::Passed : Check::Failed;
            if (alg && si.hasSignedAttrs &&
                si.messageDigest() != cms::digest(*alg, sd.content->data(), sd.content->size()))
                c.digest = Check::Failed;
        } else if (sd.content) {
            if (sd.content->size() == 20)
                c.digest = hashRanges(crypto::Hash::Sha1) == *sd.content ? Check::Passed : Check::Failed;
            if (alg && si.hasSignedAttrs) {
                const der::Bytes md = si.messageDigest();
                if (md != cms::digest(*alg, sd.content->data(), sd.content->size())) c.digest = Check::Failed;
            } else if (alg) {
                signedDigest = cms::digest(*alg, sd.content->data(), sd.content->size());
            }
        } else if (alg) {
            const der::Bytes ranges = hashRanges(*alg);
            if (si.hasSignedAttrs) {
                const der::Bytes md = si.messageDigest();
                if (md.size() == ranges.size()) c.digest = ranges == md ? Check::Passed : Check::Failed;
            } else {
                signedDigest = ranges;  // the value signs the digest itself: checked with it below
            }
        }
        if (!alg) continue;
        if (si.hasSignedAttrs) signedDigest = cms::digest(*alg, si.signedAttrsDer.data(), si.signedAttrsDer.size());
        const auto cert = sd.signerCertificate(si);
        if (!cert) continue;
        const pubkey::Result v = pubkey::verify(cert->keyAlgorithm, cert->publicKey, si.signatureAlgorithm, *alg,
                                                signedDigest.data(), signedDigest.size(), si.signature.data(),
                                                si.signature.size());
        if (v != pubkey::Result::Unsupported) c.value = v == pubkey::Result::Valid ? Check::Passed : Check::Failed;
        // without signed attributes a value that fails does not tell whether the bytes changed
        if (!si.hasSignedAttrs && !sd.content && c.value == Check::Passed) c.digest = Check::Passed;
        crypto::Hash::Algorithm ha;
        der::Bytes h;
        if (si.signingCertificateHash(ha, h))
            c.signingCertificate =
                h == cms::digest(ha, cert->encoding.data(), cert->encoding.size()) ? Check::Passed : Check::Failed;
    }
    return out;
}

}  // namespace leyenda
