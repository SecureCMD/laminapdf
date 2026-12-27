// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/rewrite.h"

#include <cstdio>
#include <functional>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "syntax/document.h"
#include "syntax/writer.h"

namespace leyenda {

namespace {

constexpr int kMaxDepth = 256;

}  // namespace

bool rewriteDocument(Document& doc, const RewriteOptions& o, std::string& out, std::string& err) {
    const Obj& trailer = doc.trailer();
    const Obj* rootRef = trailer.t == ObjType::Dct ? trailer.d->get("Root") : nullptr;
    if (!rootRef || !doc.dictOf(*rootRef)) {
        err = "the document has no catalog";
        return false;
    }
    if (doc.attachmentsLocked()) {  // their data is keyed to object numbers that change here
        err = "the attached files are locked: unlock them first";
        return false;
    }
    std::pmr::memory_resource* mr = doc.arena();
    const bool encrypted = doc.encrypted();
    const bool keepEnc = encrypted && o.keepEncryption;

    // New numbers in the order objects are reached; direct values that stand for objects get one too.
    std::unordered_map<uint32_t, uint32_t> renum;
    std::vector<Obj> values;  // by new number - 1: the value, references still old
    std::vector<uint32_t> oldNum;
    auto number = [&](uint32_t old) -> uint32_t {
        auto [it, added] = renum.emplace(old, uint32_t(values.size() + 1));
        if (added) {
            values.push_back(Obj());
            oldNum.push_back(old);
        }
        return it->second;
    };
    auto direct = [&](const Obj& v) -> uint32_t {
        values.push_back(v);
        oldNum.push_back(0);
        return uint32_t(values.size());
    };
    auto top = [&](const Obj& v) -> uint32_t { return v.t == ObjType::Ref ? number(v.ref.num) : direct(v); };

    // Objects written with another value than the document's: the catalog and the pages when the page tree is
    // rebuilt.
    std::unordered_map<uint32_t, Obj> subst;
    // A page tree that needed repair (loops, wrong counts, unreadable nodes) is written as one node holding the
    // pages found, each with what it inherited.
    constexpr uint32_t kNewPages = 0xFFFFFFF0u;  // stands for the new page tree node until renumbered
    if (doc.repairCount(Repair::PageTree) && rootRef->t == ObjType::Ref) {
        doc.completePages();
        const size_t n = doc.pageCount();
        Array* kids = newArray(mr);
        std::unordered_set<const Dict*> seen;
        uint32_t fresh = kNewPages;  // numbers for pages found without a reference of their own
        for (size_t i = 0; i < n && fresh > kNewPages - (1u << 26); ++i) {
            const Page pg = doc.page(i);
            if (!pg.dict) continue;
            // A page the tree lists again is shown again: a copy of its own.
            RefId ref;
            if (!seen.insert(pg.dict).second || !doc.pageRef(i, ref) || subst.count(ref.num)) ref = RefId{--fresh, 0};
            Dict* d = newDict(mr);
            d->v.assign(pg.dict->v.begin(), pg.dict->v.end());
            dictSet(*d, "Parent", makeRef(kNewPages, 0));
            dictSet(*d, "Type", makeName("Page", mr));
            if (!d->get("Resources") && pg.resources) dictSet(*d, "Resources", makeDict(pg.resources));
            if (!d->get("MediaBox")) {
                Array* b = newArray(mr);
                for (double v : pg.box) b->v.push_back(makeReal(v));
                dictSet(*d, "MediaBox", makeArray(b));
            }
            if (!d->get("Rotate") && pg.rotate) dictSet(*d, "Rotate", makeInt(pg.rotate));
            subst.emplace(ref.num, makeDict(d));
            kids->v.push_back(makeRef(ref.num, 0));
        }
        Dict* node = newDict(mr);
        dictSet(*node, "Type", makeName("Pages", mr));
        dictSet(*node, "Kids", makeArray(kids));
        dictSet(*node, "Count", makeInt(int64_t(kids->v.size())));
        subst.emplace(kNewPages, makeDict(node));
        Dict* cat = newDict(mr);
        const Dict* old = doc.dictOf(*rootRef);
        cat->v.assign(old->v.begin(), old->v.end());
        dictSet(*cat, "Pages", makeRef(kNewPages, 0));
        subst.emplace(rootRef->ref.num, makeDict(cat));
    }

    const uint32_t root = top(*rootRef);
    uint32_t info = 0, enc = 0;
    if (const Obj* i = trailer.d->get("Info"); i && doc.dictOf(*i)) info = top(*i);
    // The encryption dictionary as read to authenticate (an entry may be an indirect string, which reads
    // differently once decryption applies).
    const bool hasEnc = keepEnc && doc.encryptionDict().t == ObjType::Dct;
    if (hasEnc) enc = direct(doc.encryptionDict());

    // Every reference a value holds, numbered.
    std::function<void(const Obj&, int)> collect = [&](const Obj& v, int depth) {
        if (depth > kMaxDepth) return;
        switch (v.t) {
            case ObjType::Ref:
                if (!o.dropped.count(v.ref.num)) number(v.ref.num);
                break;
            case ObjType::Arr:
                for (const Obj& e : v.a->v) collect(e, depth + 1);
                break;
            case ObjType::Dct:
                doc.noteFileSpec(v.d);
                for (const auto& kv : v.d->v) collect(kv.second, depth + 1);
                break;
            case ObjType::Strm: {
                Obj d;
                d.t = ObjType::Dct;
                d.d = v.s->dict;
                collect(d, depth + 1);
                break;
            }
            default:
                break;
        }
    };
    for (size_t i = 0; i < values.size(); ++i) {
        if (oldNum[i] != 0) {
            auto it = subst.find(oldNum[i]);
            values[i] = it != subst.end() ? it->second : doc.resolve(makeRef(oldNum[i], 0));
        }
        if (enc && i + 1 == enc) continue;  // the encryption dictionary holds no references to follow
        collect(values[i], 0);
    }

    // References renumbered (a copy; stream data shared, its origin kept for decryption).
    std::function<Obj(const Obj&, int)> remap = [&](const Obj& v, int depth) -> Obj {
        if (depth > kMaxDepth) return Obj();
        switch (v.t) {
            case ObjType::Ref: {
                auto it = renum.find(v.ref.num);
                return it != renum.end() ? makeRef(it->second, 0) : Obj();
            }
            case ObjType::Arr: {
                Array* a = newArray(mr);
                a->v.reserve(v.a->v.size());
                for (const Obj& e : v.a->v) a->v.push_back(remap(e, depth + 1));
                return makeArray(a);
            }
            case ObjType::Dct: {
                Dict* d = newDict(mr);
                d->v.reserve(v.d->v.size());
                for (const auto& [k, e] : v.d->v) d->v.emplace_back(k, remap(e, depth + 1));
                return makeDict(d);
            }
            case ObjType::Strm: {
                Obj d;
                d.t = ObjType::Dct;
                d.d = v.s->dict;
                const Obj nd = remap(d, depth + 1);
                auto* s = new (mr->allocate(sizeof(Stream), alignof(Stream)))
                    Stream{nd.d, v.s->data, v.s->len, v.s->num, v.s->gen};
                Obj r;
                r.t = ObjType::Strm;
                r.s = s;
                return r;
            }
            default:
                return v;
        }
    };

    double version = doc.version();
    if (!(version >= 1.0 && version < 10)) version = 1.7;
    char head[32];
    std::snprintf(head, sizeof head, "%%PDF-%.1f\n%%\xE2\xE3\xCF\xD3\n", version);
    out = head;
    std::vector<uint64_t> offsets(values.size(), 0);
    for (size_t i = 0; i < values.size(); ++i) {
        const uint32_t num = uint32_t(i + 1);
        Obj v = remap(values[i], 0);
        if (encrypted && !(enc && num == enc)) v = doc.encryptForWrite(v, num, 0, keepEnc);
        offsets[i] = out.size();
        writeIndirect(out, num, 0, v);
    }

    const uint64_t xref = out.size();
    out += "xref\n0 " + std::to_string(values.size() + 1) + "\n0000000000 65535 f \n";
    char line[24];
    for (uint64_t off : offsets) {
        std::snprintf(line, sizeof line, "%010llu 00000 n \n", static_cast<unsigned long long>(off));
        out += line;
    }
    Dict* t = newDict(mr);
    dictSet(*t, "Size", makeInt(int64_t(values.size() + 1)));
    dictSet(*t, "Root", makeRef(root, 0));
    if (info) dictSet(*t, "Info", makeRef(info, 0));
    if (hasEnc) dictSet(*t, "Encrypt", makeRef(enc, 0));
    const Obj* id = trailer.d->get("ID");
    // Encrypted: the /ID read to authenticate (its first element is part of the key).
    const Obj ida = keepEnc ? doc.encryptionId() : id ? doc.resolve(*id) : Obj();
    if (ida.t == ObjType::Arr && ida.a->v.size() >= 2) {
        dictSet(*t, "ID", ida);  // the first element is part of the encryption key
    } else if (!keepEnc) {
        static thread_local std::mt19937_64 rng{std::random_device{}()};
        std::string raw(16, '\0');
        for (char& c : raw) c = char(rng() & 0xff);
        Array* a = newArray(mr);
        a->v.push_back(makeHexString(raw, mr));
        a->v.push_back(makeHexString(raw, mr));
        dictSet(*t, "ID", makeArray(a));
    }
    out += "trailer\n";
    writeValue(out, makeDict(t));
    out += "\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    return true;
}

}  // namespace leyenda
