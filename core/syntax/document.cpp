// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/document.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

#include "codec/ccitt.h"
#include "codec/jbig2.h"
#include "syntax/filters.h"
#include "syntax/lexer.h"
#include "syntax/security.h"

namespace lamina {

namespace {

constexpr uint32_t kMaxObjects = 50'000'000;
constexpr int kMaxXrefChain = 32;

std::vector<uint8_t> strBytes(const Obj& o) {
    std::string t;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), t);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), t);
    return std::vector<uint8_t>(t.begin(), t.end());
}

bool isDigit(uint8_t c) { return unsigned(c - '0') < 10; }

// Object numbers far beyond the file size are legal but only appear in hostile files; capping them keeps
// the per-object tables proportional to the input.
uint32_t objectLimit(size_t fileSize) { return uint32_t(std::min<uint64_t>(kMaxObjects, uint64_t(fileSize) + 4096)); }

}  // namespace

Document::Document() : arena_(1 << 20) {}
Document::~Document() = default;

std::unique_ptr<Document> Document::open(std::unique_ptr<ByteSource> source, std::string& err,
                                         const std::string& password) {
    if (!source) {
        err = "no data";
        return nullptr;
    }
    std::unique_ptr<Document> d(new Document());
    d->source_ = std::move(source);
    d->data_ = d->source_->data();
    d->size_ = d->source_->size();
    if (!d->load(err, password)) return nullptr;
    return d;
}

std::unique_ptr<Document> Document::openFile(const std::string& path, std::string& err, const std::string& password) {
    auto src = mapFile(path, err);
    if (!src) return nullptr;
    return open(std::move(src), err, password);
}

std::unique_ptr<Document> Document::openMemory(const uint8_t* data, size_t size, std::string& err,
                                               const std::string& password) {
    return open(borrowMemory(data, size), err, password);
}

void Document::resetCaches() {
    cache_.clear();
    cached_.clear();
    objstms_.clear();
    objstmIndex_.clear();
}

bool Document::load(std::string& err, const std::string& password) {
    if (!loadXref(err) && !repair()) {
        err = "cross-reference table missing and repair failed";
        return false;
    }
    if (!setupEncryption(password, err)) return false;
    loadPages();
    if (pages_.empty() && !repaired_) {
        xref_.clear();
        resetCaches();
        if (repair()) {
            if (!security_ && !setupEncryption(password, err)) return false;
            loadPages();
        }
    }
    if (pages_.empty()) {
        err = "no pages";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- cross-reference

bool Document::loadXref(std::string& err) {
    if (size_ < 9) {
        err = "file too small";
        return false;
    }
    const size_t tail = std::min<size_t>(size_, 2048);
    const uint8_t* s = data_ + size_ - tail;
    const uint8_t* found = nullptr;
    for (const uint8_t* q = data_ + size_ - 9;; --q) {
        if (memcmp(q, "startxref", 9) == 0) {
            found = q;
            break;
        }
        if (q == s) break;
    }
    if (!found) {
        err = "no startxref";
        return false;
    }
    Parser ps{found + 9, data_ + size_, &arena_};
    int64_t off;
    if (!ps.readInt(off) || off <= 0 || uint64_t(off) >= size_) return false;
    if (!loadXrefAt(uint64_t(off), 0)) return false;
    return !trailer_.isNull();
}

bool Document::loadXrefAt(uint64_t off, int depth) {
    if (depth > kMaxXrefChain || off >= size_) return false;
    Parser ps{data_ + off, data_ + size_, &arena_};
    ps.skipWs();
    Obj trailer;
    if (ps.keyword("xref")) {
        if (!loadXrefTable(ps.p)) return false;
        const uint8_t* e = data_ + size_;
        const uint8_t* t = nullptr;
        for (const uint8_t* q = ps.p; q + 7 <= e; ++q)
            if (*q == 't' && memcmp(q, "trailer", 7) == 0) {
                t = q + 7;
                break;
            }
        if (!t) return false;
        Parser tp{t, e, &arena_};
        trailer = tp.parse();
        if (trailer.t != ObjType::Dct) return false;
        if (const Obj* xs = trailer.d->get("XRefStm"); xs && xs->isNum() && xs->num() > 0)
            loadXrefAt(uint64_t(toInt64(xs->num())), depth + 1);
    } else {
        int64_t num, gen;
        if (!ps.readInt(num) || !ps.readInt(gen) || !ps.keyword("obj")) return false;
        Obj o = parseIndirectAt(off);
        if (o.t != ObjType::Strm) return false;
        if (!loadXrefStream(o.s)) return false;
        trailer.t = ObjType::Dct;
        trailer.d = o.s->dict;
    }
    if (trailer_.isNull()) trailer_ = trailer;
    if (const Obj* prev = trailer.d->get("Prev"); prev && prev->isNum() && prev->num() > 0)
        loadXrefAt(uint64_t(toInt64(prev->num())), depth + 1);
    return true;
}

bool Document::loadXrefTable(const uint8_t* p) {
    Parser ps{p, data_ + size_, &arena_};
    const uint8_t* end = data_ + size_;
    for (;;) {
        const uint8_t* save = ps.p;
        int64_t first, count;
        if (!ps.readInt(first) || !ps.readInt(count)) {
            ps.p = save;
            break;
        }
        if (first < 0 || count < 0 || first + count > int64_t(objectLimit(size_))) return false;
        if (xref_.size() < size_t(first + count)) xref_.resize(size_t(first + count));
        for (int64_t k = 0; k < count; ++k) {
            ps.skipWs();
            const uint8_t* q = ps.p;
            if (end - q < 18) return false;
            // "oooooooooo ggggg n" with tolerance for missing padding and extra spaces.
            uint64_t off = 0;
            uint32_t gen = 0;
            int digits = 0;
            while (q < end && digits < 10 && isDigit(*q)) {
                off = off * 10 + uint64_t(*q++ - '0');
                ++digits;
            }
            while (q < end && *q == ' ') ++q;
            digits = 0;
            while (q < end && digits < 10 && isDigit(*q)) {
                gen = gen * 10 + uint32_t(*q++ - '0');
                ++digits;
            }
            while (q < end && *q == ' ') ++q;
            if (q >= end) return false;
            char kind = char(*q++);
            ps.p = q;
            XEntry& e = xref_[size_t(first + k)];
            if (e.type == 0 && kind == 'n' && off > 0) {  // the newest section wins: it is read first
                e.type = 1;
                e.off = off;
                e.gen = gen;
            }
        }
    }
    return true;
}

bool Document::loadXrefStream(const Stream* s) {
    std::vector<uint8_t> data;
    if (!decode(s, data)) return false;
    const Obj* w = s->dict->get("W");
    if (!w || w->t != ObjType::Arr || w->a->v.size() < 3) return false;
    int ws[3];
    for (int i = 0; i < 3; ++i) {
        double v = w->a->v[size_t(i)].num();
        if (!(v >= 0 && v <= 8)) return false;
        ws[i] = int(v);
    }
    const size_t rec = size_t(ws[0] + ws[1] + ws[2]);
    if (rec == 0) return false;
    int64_t size = 0;
    if (const Obj* sz = s->dict->get("Size"); sz && sz->isNum()) size = toInt64(sz->num());
    std::vector<int64_t> index;
    if (const Obj* ix = s->dict->get("Index"); ix && ix->t == ObjType::Arr) {
        for (auto& v : ix->a->v) index.push_back(toInt64(v.num()));
    } else {
        index = {0, size};
    }
    size_t pos = 0;
    auto field = [&](int width, uint64_t def) {
        if (width == 0) return def;
        uint64_t v = 0;
        for (int k = 0; k < width; ++k) v = (v << 8) | (pos < data.size() ? data[pos++] : 0);
        return v;
    };
    for (size_t g = 0; g + 1 < index.size(); g += 2) {
        int64_t first = index[g], count = index[g + 1];
        if (first < 0 || count < 0 || first + count > int64_t(objectLimit(size_))) return false;
        if (xref_.size() < size_t(first + count)) xref_.resize(size_t(first + count));
        for (int64_t k = 0; k < count && pos + rec <= data.size(); ++k) {
            uint64_t t = field(ws[0], 1), f2 = field(ws[1], 0), f3 = field(ws[2], 0);
            XEntry& e = xref_[size_t(first + k)];
            if (e.type != 0) continue;
            if (t == 1) {
                e.type = 1;
                e.off = f2;
                e.gen = uint32_t(f3);
            } else if (t == 2) {
                e.type = 2;
                e.off = f2;
                e.idx = uint32_t(f3);
            }
        }
    }
    return true;
}

// Rebuilds the cross-reference by scanning for "num gen obj" headers, trailers, object streams and
// cross-reference stream dictionaries.
bool Document::repair() {
    repaired_ = true;
    xref_.clear();
    trailer_ = Obj();
    const uint8_t* e = data_ + size_;
    for (const uint8_t* q = data_; q + 4 < e; ++q) {
        if (q > data_ && q[0] == 'o' && q[1] == 'b' && q[2] == 'j' && !isRegular(q[3])) {
            const uint8_t* b = q - 1;  // walk back over "num gen "
            while (b > data_ && isWs(*b)) --b;
            while (b > data_ && isDigit(*b)) --b;
            while (b > data_ && isWs(*b)) --b;
            const uint8_t* ns = b;
            while (ns > data_ && isDigit(ns[-1])) --ns;
            if (ns >= b + 1 || !isDigit(*ns)) continue;
            Parser ps{ns, e, &arena_};
            int64_t num, gen;
            if (!ps.readInt(num) || !ps.readInt(gen) || num <= 0 || num > int64_t(objectLimit(size_)) || gen < 0) continue;
            if (xref_.size() <= size_t(num)) xref_.resize(size_t(num) + 1);
            xref_[size_t(num)] = {1, uint32_t(gen), uint64_t(ns - data_), 0};
        } else if (q[0] == 't' && q + 7 <= e && memcmp(q, "trailer", 7) == 0) {
            Parser tp{q + 7, e, &arena_};
            Obj t = tp.parse();
            if (t.t == ObjType::Dct && t.d->get("Root")) trailer_ = t;
        }
    }
    resetCaches();
    {
        uint64_t bestXrefOff = 0;
        const size_t top = xref_.size();
        for (uint32_t n = 1; n < top; ++n) {
            if (xref_[n].type != 1) continue;
            Obj o = resolveRef({n, 0});
            if (o.t != ObjType::Strm) continue;
            const Obj* ty = o.s->dict->get("Type");
            if (!ty) continue;
            if (ty->isName("ObjStm")) {
                ObjStm* os = objStm(n);
                if (!os) continue;
                for (uint32_t k = 0; k < os->offs.size(); ++k) {
                    uint32_t on = os->offs[k].first;
                    if (on == 0 || on > objectLimit(size_)) continue;
                    if (xref_.size() <= on) xref_.resize(size_t(on) + 1);
                    if (xref_[on].type == 0) xref_[on] = {2, 0, n, k};
                }
            } else if (ty->isName("XRef") && o.s->dict->get("Root") && xref_[n].off >= bestXrefOff) {
                bestXrefOff = xref_[n].off;
                trailer_.t = ObjType::Dct;
                trailer_.d = o.s->dict;
            }
        }
    }
    if (trailer_.isNull()) {  // no trailer: look for a catalog
        for (uint32_t n = 1; n < xref_.size(); ++n) {
            if (xref_[n].type == 0) continue;
            Obj o = resolveRef({n, 0});
            if (o.t != ObjType::Dct) continue;
            const Obj* ty = o.d->get("Type");
            if (!ty || !ty->isName("Catalog")) continue;
            auto* d = new (arena_.allocate(sizeof(Dict), alignof(Dict))) Dict(&arena_);
            Obj r;
            r.t = ObjType::Ref;
            r.ref = {n, 0};
            d->v.emplace_back("Root", r);
            trailer_.t = ObjType::Dct;
            trailer_.d = d;
            break;
        }
    }
    return !trailer_.isNull();
}

// ---------------------------------------------------------------- objects

Obj Document::parseIndirectAt(uint64_t off) {
    if (off >= size_) return Obj();
    Parser ps{data_ + off, data_ + size_, &arena_};
    int64_t num, gen;
    if (!ps.readInt(num) || !ps.readInt(gen) || !ps.keyword("obj")) return Obj();
    if (num < 0 || num > int64_t(kMaxObjects) || gen < 0 || gen > 65535) return Obj();
    Obj o = ps.parse();
    const bool dec = security_ && uint32_t(num) != encryptNum_;
    if (dec) decryptStrings(o, uint32_t(num), uint32_t(gen));
    if (o.t != ObjType::Dct) return o;
    Parser look = ps;
    if (!look.keyword("stream")) return o;
    const uint8_t* q = look.p;
    if (q < ps.end && *q == '\r') ++q;
    if (q < ps.end && *q == '\n') ++q;
    size_t len = 0;
    bool lenOk = false;
    if (const Obj* l = o.d->get("Length")) {
        Obj lv = l->t == ObjType::Ref ? resolveRef(l->ref) : *l;
        if (lv.isNum() && lv.num() >= 0 && lv.num() <= double(ps.end - q)) {
            len = size_t(lv.num());
            Parser chk{q + len, ps.end, &arena_};
            lenOk = chk.keyword("endstream");
        }
    }
    if (!lenOk) {  // wrong or missing /Length: find "endstream"
        const uint8_t* e = ps.end;
        const uint8_t* f = nullptr;
        for (const uint8_t* s = q; s + 9 <= e; ++s)
            if (*s == 'e' && memcmp(s, "endstream", 9) == 0) {
                f = s;
                break;
            }
        if (!f) f = e;
        while (f > q && (f[-1] == '\n' || f[-1] == '\r')) --f;
        len = size_t(f - q);
    }
    auto* st = new (arena_.allocate(sizeof(Stream), alignof(Stream))) Stream{o.d, q, len};
    if (dec) {
        st->num = uint32_t(num);
        st->gen = uint32_t(gen);
    }
    Obj so;
    so.t = ObjType::Strm;
    so.s = st;
    return so;
}

Document::ObjStm* Document::objStm(uint32_t num) {
    if (objstmIndex_.size() <= num) objstmIndex_.resize(size_t(num) + 1, -1);
    if (objstmIndex_[num] >= 0) return objstms_[size_t(objstmIndex_[num])].get();
    Obj o = resolveRef({num, 0});
    if (o.t != ObjType::Strm) return nullptr;
    auto os = std::make_unique<ObjStm>();
    decode(o.s, os->data);
    int64_t n = 0, first = 0;
    if (const Obj* v = o.s->dict->get("N")) n = toInt64(v->num());
    if (const Obj* v = o.s->dict->get("First")) first = toInt64(v->num());
    os->first = first > 0 ? size_t(first) : 0;
    Parser ps{os->data.data(), os->data.data() + os->data.size(), &arena_};
    for (int64_t k = 0; k < n; ++k) {
        int64_t on, of;
        if (!ps.readInt(on) || !ps.readInt(of) || on < 0 || of < 0) break;
        os->offs.push_back({uint32_t(on), uint32_t(of)});
    }
    objstmIndex_[num] = int32_t(objstms_.size());
    objstms_.push_back(std::move(os));
    return objstms_.back().get();
}

Obj Document::loadObject(uint32_t num) {
    if (num >= xref_.size()) return Obj();
    const XEntry& e = xref_[num];
    if (e.type == 1) return parseIndirectAt(e.off);
    if (e.type == 2) {
        if (e.off > kMaxObjects) return Obj();
        ObjStm* os = objStm(uint32_t(e.off));
        if (!os) return Obj();
        uint32_t off = 0;
        bool found = false;
        if (e.idx < os->offs.size() && os->offs[e.idx].first == num) {
            off = os->offs[e.idx].second;
            found = true;
        } else {
            for (auto& pr : os->offs)
                if (pr.first == num) {
                    off = pr.second;
                    found = true;
                    break;
                }
        }
        if (!found || os->first + off >= os->data.size()) return Obj();
        Parser ps{os->data.data() + os->first + off, os->data.data() + os->data.size(), &arena_};
        return ps.parse();  // objects in object streams are never encrypted individually
    }
    return Obj();
}

Obj Document::resolveRef(RefId r) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (cache_.size() < xref_.size()) {
        cache_.resize(xref_.size());
        cached_.resize(xref_.size(), 0);
    }
    if (r.num >= xref_.size()) return Obj();
    if (cached_[r.num] == 1) return cache_[r.num];
    if (cached_[r.num] == 2) return Obj();  // reference cycle
    cached_[r.num] = 2;
    Obj o = loadObject(r.num);
    // Loading may have grown the tables (repair of object streams).
    if (cache_.size() <= r.num) {
        cache_.resize(size_t(r.num) + 1);
        cached_.resize(size_t(r.num) + 1, 0);
    }
    cache_[r.num] = o;
    cached_[r.num] = 1;
    return o;
}

Obj Document::resolve(const Obj& o) {
    Obj cur = o;
    for (int i = 0; i < 16 && cur.t == ObjType::Ref; ++i) cur = resolveRef(cur.ref);
    return cur.t == ObjType::Ref ? Obj() : cur;
}

const Dict* Document::dictOf(const Obj& o) {
    Obj r = resolve(o);
    if (r.t == ObjType::Dct) return r.d;
    if (r.t == ObjType::Strm) return r.s->dict;
    return nullptr;
}

const Stream* Document::internInline(const uint8_t* dictBeg, const uint8_t* dictEnd, const uint8_t* data, size_t len,
                                     const Dict* res) {
    uint64_t h = 1469598103934665603ull;  // FNV-1a over dictionary, data and resources
    auto mix = [&](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
    };
    mix(dictBeg, size_t(dictEnd - dictBeg));
    mix(data, len);
    uintptr_t rp = reinterpret_cast<uintptr_t>(res);
    mix(reinterpret_cast<const uint8_t*>(&rp), sizeof rp);
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (auto it = inline_.find(h); it != inline_.end()) return it->second;
    static const std::pair<std::string_view, std::string_view> kKeys[] = {
        {"W", "Width"},   {"H", "Height"},      {"BPC", "BitsPerComponent"}, {"CS", "ColorSpace"},
        {"F", "Filter"},  {"DP", "DecodeParms"}, {"IM", "ImageMask"},        {"D", "Decode"},
        {"I", "Interpolate"}, {"L", "Length"}};
    auto* d = new (arena_.allocate(sizeof(Dict), alignof(Dict))) Dict(&arena_);
    // Parsed names and strings point into their input: parse a document-lifetime copy.
    const size_t dn = size_t(dictEnd - dictBeg);
    auto* dcopy = static_cast<uint8_t*>(arena_.allocate(dn ? dn : 1, 1));
    if (dn) memcpy(dcopy, dictBeg, dn);
    Parser ps{dcopy, dcopy + dn, &arena_};
    for (int guard = 0; guard < 64; ++guard) {
        ps.skipWs();
        if (ps.p >= ps.end) break;
        Obj k = ps.parse();
        if (k.t != ObjType::Name) {
            if (k.isNull() && ps.p < ps.end) ++ps.p;
            continue;
        }
        Obj v = ps.parse();
        std::string_view kn = k.str();
        for (auto& [abbr, full] : kKeys)
            if (kn == abbr) {
                kn = full;
                break;
            }
        if (kn == "ColorSpace" && v.t == ObjType::Name && res) {  // named colour space resource
            std::string_view n = v.str();
            bool device = n == "G" || n == "RGB" || n == "CMYK" || n == "I" || n.substr(0, 6) == "Device";
            if (!device)
                if (const Obj* csr = res->get("ColorSpace"))
                    if (const Dict* cd = dictOf(*csr))
                        if (const Obj* e = cd->get(n)) v = resolve(*e);
        }
        d->v.emplace_back(kn, v);
    }
    auto* bytes = static_cast<uint8_t*>(arena_.allocate(len ? len : 1, 1));
    if (len) memcpy(bytes, data, len);
    auto* s = new (arena_.allocate(sizeof(Stream), alignof(Stream))) Stream{d, bytes, len};
    inline_.emplace(h, s);
    return s;
}

// ---------------------------------------------------------------- encryption

bool Document::setupEncryption(const std::string& password, std::string& err) {
    if (trailer_.t != ObjType::Dct) return true;
    const Obj* eo = trailer_.d->get("Encrypt");
    if (!eo) return true;
    Obj e = resolve(*eo);
    if (e.t != ObjType::Dct) return true;
    const Dict* d = e.d;
    auto num = [&](const char* k, double def) {
        const Obj* o = d->get(k);
        return o ? resolve(*o).num(def) : def;
    };
    auto bytes = [&](const char* k) {
        const Obj* o = d->get(k);
        return o ? strBytes(resolve(*o)) : std::vector<uint8_t>();
    };
    if (const Obj* fl = d->get("Filter"); fl && !resolve(*fl).isName("Standard")) {
        err = "unsupported security handler";
        return false;
    }
    StandardSecurity::Params prm;
    prm.v = toInt(num("V", 0));
    prm.r = toInt(num("R", 2));
    prm.lengthBits = toInt(num("Length", 40));
    if (const Obj* em = d->get("EncryptMetadata")) {
        Obj m = resolve(*em);
        if (m.t == ObjType::Bool) prm.encryptMetadata = m.b;
    }
    auto method = [&](const char* key) {
        const Obj* f = d->get(key);
        std::string_view name = f ? resolve(*f).str() : std::string_view("Identity");
        if (name == "Identity") return StandardSecurity::None;
        const Dict* cf = d->get("CF") ? dictOf(*d->get("CF")) : nullptr;
        const Dict* filt = cf && cf->get(name) ? dictOf(*cf->get(name)) : nullptr;
        std::string_view cfm = filt && filt->get("CFM") ? resolve(*filt->get("CFM")).str() : std::string_view("None");
        if (cfm == "V2") return StandardSecurity::RC4;
        if (cfm == "AESV2") return StandardSecurity::AESV2;
        if (cfm == "AESV3") return StandardSecurity::AESV3;
        return StandardSecurity::None;
    };
    if (prm.v >= 4) {
        prm.stm = method("StmF");
        prm.str = method("StrF");
    }
    prm.o = bytes("O");
    prm.u = bytes("U");
    prm.oe = bytes("OE");
    prm.ue = bytes("UE");
    prm.p = int32_t(toInt64(num("P", 0)));
    if (const Obj* io = trailer_.d->get("ID")) {
        Obj ia = resolve(*io);
        if (ia.t == ObjType::Arr && !ia.a->v.empty()) prm.id0 = strBytes(resolve(ia.a->v[0]));
    }
    auto sec = StandardSecurity::open(prm, password);
    if (!sec) {
        err = "password required";
        return false;
    }
    security_ = std::move(sec);
    encryptNum_ = eo->t == ObjType::Ref ? eo->ref.num : 0;
    // Objects parsed while reading the cross-reference hold raw strings: parse them again.
    resetCaches();
    return true;
}

// Strings are decrypted once at load and stored as hex strings in the arena.
void Document::decryptStrings(Obj& o, uint32_t num, uint32_t gen, int depth) {
    if (depth > Parser::kMaxDepth) return;
    switch (o.t) {
        case ObjType::Str:
        case ObjType::HexStr: {
            std::vector<uint8_t> raw = strBytes(o), out;
            security_->decrypt(security_->stringMethod(), num, gen, raw.data(), raw.size(), out);
            static constexpr char kHex[] = "0123456789abcdef";
            char* h = static_cast<char*>(arena_.allocate(out.size() * 2 + 1, 1));
            for (size_t i = 0; i < out.size(); ++i) {
                h[2 * i] = kHex[out[i] >> 4];
                h[2 * i + 1] = kHex[out[i] & 15];
            }
            o.t = ObjType::HexStr;
            o.sv.p = h;
            o.sv.n = uint32_t(out.size() * 2);
            break;
        }
        case ObjType::Arr:
            for (Obj& e : const_cast<Array*>(o.a)->v) decryptStrings(e, num, gen, depth + 1);
            break;
        case ObjType::Dct:
            for (auto& e : const_cast<Dict*>(o.d)->v) decryptStrings(e.second, num, gen, depth + 1);
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------- streams

bool Document::decode(const Stream* s, std::vector<uint8_t>& out, bool stopAtImageFilters) {
    out.clear();
    Obj filt = s->dict->get("Filter") ? resolve(*s->dict->get("Filter")) : Obj();
    Obj parms = s->dict->get("DecodeParms") ? resolve(*s->dict->get("DecodeParms")) : Obj();
    std::vector<std::pair<std::string_view, const Dict*>> chain;
    if (filt.t == ObjType::Name) {
        chain.push_back({filt.str(), parms.t == ObjType::Dct ? parms.d : nullptr});
    } else if (filt.t == ObjType::Arr) {
        for (size_t i = 0; i < filt.a->v.size(); ++i) {
            const Dict* pd = nullptr;
            if (parms.t == ObjType::Arr && i < parms.a->v.size()) pd = dictOf(parms.a->v[i]);
            chain.push_back({resolve(filt.a->v[i]).str(), pd});
        }
    }
    std::vector<uint8_t> cur, next;
    bool plain = !security_ || s->num == 0;
    if (!plain) {
        const Obj* ty = s->dict->get("Type");
        if (ty && ty->isName("XRef")) plain = true;
        if (ty && ty->isName("Metadata") && !security_->encryptMetadata()) plain = true;
        if (!chain.empty() && chain.front().first == "Crypt") {  // per-stream crypt filter: Identity only
            const Dict* pd = chain.front().second;
            const Obj* nm = pd ? pd->get("Name") : nullptr;
            if (!nm || nm->isName("Identity")) plain = true;
        }
    }
    if (plain) cur.assign(s->data, s->data + s->len);
    else security_->decrypt(security_->streamMethod(), s->num, s->gen, s->data, s->len, cur);

    auto num = [&](const Dict* pd, const char* k, double def) {
        const Obj* o = pd ? pd->get(k) : nullptr;
        return o ? resolve(*o).num(def) : def;
    };
    auto predictor = [&](const Dict* pd) {
        PredictorParams p;
        if (!pd) return p;
        p.predictor = toInt(num(pd, "Predictor", 1));
        p.colors = toInt(num(pd, "Colors", 1));
        p.bitsPerComponent = toInt(num(pd, "BitsPerComponent", 8));
        p.columns = toInt(num(pd, "Columns", 1));
        return p;
    };
    for (auto& [name, pd] : chain) {
        if (name == "Crypt") continue;
        next.clear();
        if (name == "FlateDecode" || name == "Fl") {
            flateDecode(cur.data(), cur.size(), next);
            applyPredictor(next, predictor(pd));
        } else if (name == "LZWDecode" || name == "LZW") {
            lzwDecode(cur.data(), cur.size(), next, toInt(num(pd, "EarlyChange", 1)));
            applyPredictor(next, predictor(pd));
        } else if (name == "ASCIIHexDecode" || name == "AHx") {
            asciiHexDecode(cur.data(), cur.size(), next);
        } else if (name == "ASCII85Decode" || name == "A85") {
            ascii85Decode(cur.data(), cur.size(), next);
        } else if (name == "RunLengthDecode" || name == "RL") {
            runLengthDecode(cur.data(), cur.size(), next);
        } else if (name == "CCITTFaxDecode" || name == "CCF") {
            CcittParams cp;
            if (pd) {
                auto flag = [&](const char* k, bool def) {
                    const Obj* o = pd->get(k);
                    if (!o) return def;
                    Obj r = resolve(*o);
                    return r.t == ObjType::Bool ? r.b : def;
                };
                cp.k = toInt(num(pd, "K", 0));
                cp.columns = toInt(num(pd, "Columns", 1728));
                cp.rows = toInt(num(pd, "Rows", 0));
                cp.endOfLine = flag("EndOfLine", false);
                cp.encodedByteAlign = flag("EncodedByteAlign", false);
                cp.endOfBlock = flag("EndOfBlock", true);
                cp.blackIs1 = flag("BlackIs1", false);
            }
            if (const Obj* ho = s->dict->get("Height")) cp.maxRows = toInt(resolve(*ho).num(0));
            if (!ccittDecode(cur.data(), cur.size(), cp, next)) return false;
        } else if (name == "JBIG2Decode") {
            std::vector<uint8_t> glob;
            if (pd)
                if (const Obj* g = pd->get("JBIG2Globals")) {
                    Obj go = resolve(*g);
                    if (go.t == ObjType::Strm && go.s != s) decode(go.s, glob, false);
                }
            auto dim = [&](const char* k) {
                const Obj* o = s->dict->get(k);
                return o ? toInt(resolve(*o).num(0)) : 0;
            };
            if (!jbig2Decode(cur.data(), cur.size(), glob.data(), glob.size(), dim("Width"), dim("Height"), next))
                return false;
        } else {
            if (stopAtImageFilters) break;  // DCT, JPX: returned still encoded
            return false;
        }
        cur.swap(next);
    }
    out.swap(cur);
    return true;
}

// ---------------------------------------------------------------- pages

void Document::loadPages() {
    pages_.clear();
    if (trailer_.t != ObjType::Dct) return;
    const Obj* rootRef = trailer_.d->get("Root");
    const Dict* root = rootRef ? dictOf(*rootRef) : nullptr;
    if (!root) return;
    loadOptionalContent(root);
    const Obj* pagesObj = root->get("Pages");
    if (!pagesObj) return;
    walkPages(*pagesObj);
}

void Document::loadOptionalContent(const Dict* root) {
    ocOff_.clear();
    ocOn_.clear();
    ocBaseOff_ = false;
    const Dict* ocp = root->get("OCProperties") ? dictOf(*root->get("OCProperties")) : nullptr;
    const Dict* d = ocp && ocp->get("D") ? dictOf(*ocp->get("D")) : nullptr;
    if (!d) return;
    if (const Obj* bs = d->get("BaseState")) ocBaseOff_ = resolve(*bs).isName("OFF");
    auto collect = [&](const char* key, std::unordered_set<uint32_t>& out) {
        const Obj* a = d->get(key);
        if (!a) return;
        Obj av = resolve(*a);
        if (av.t != ObjType::Arr) return;
        for (const Obj& e : av.a->v)
            if (e.t == ObjType::Ref) out.insert(e.ref.num);
    };
    collect("OFF", ocOff_);
    collect("ON", ocOn_);
}

// Iterative depth-first walk in document order. Trees may be arbitrarily deep (a degenerate tree of a million
// levels is valid), so there is no depth limit and no recursion. Each intermediate node is expanded at most once,
// which breaks cycles and ignores subtrees shared between parents; a leaf listed twice stays two pages.
void Document::walkPages(const Obj& root) {
    struct Frame {
        Obj node;
        const Dict* res;
        double box[4];
        int rot;
    };
    std::vector<Frame> stack;
    stack.push_back({root, nullptr, {0, 0, 612, 792}, 0});
    std::unordered_set<const Dict*> visited;
    while (!stack.empty()) {
        Frame f = std::move(stack.back());
        stack.pop_back();
        const Dict* d = dictOf(f.node);
        if (!d) continue;
        const Dict* res = f.res;
        if (const Obj* r = d->get("Resources"))
            if (const Dict* rd = dictOf(*r)) res = rd;
        double m[4] = {f.box[0], f.box[1], f.box[2], f.box[3]};
        auto readBox = [&](const char* key, double* outBox) {
            const Obj* b = d->get(key);
            if (!b) return;
            Obj a = resolve(*b);
            if (a.t == ObjType::Arr && a.a->v.size() >= 4)
                for (int i = 0; i < 4; ++i) outBox[i] = resolve(a.a->v[size_t(i)]).num();
        };
        readBox("MediaBox", m);
        int rot = f.rot;
        if (const Obj* ro = d->get("Rotate")) rot = toInt(resolve(*ro).num());
        const Obj* kids = d->get("Kids");
        Obj k = kids ? resolve(*kids) : Obj();
        const Obj* type = d->get("Type");
        const bool typedPage = type && type->isName("Page");
        if (k.t == ObjType::Arr && !typedPage) {
            if (!visited.insert(d).second) continue;
            const auto& v = k.a->v;
            for (size_t i = v.size(); i-- > 0;) stack.push_back({v[i], res, {m[0], m[1], m[2], m[3]}, rot});
            continue;
        }
        const bool isPage = typedPage || (!kids && !type) || (type && !type->isName("Pages") && k.t != ObjType::Arr);
        if (!isPage) continue;
        Page pg;
        pg.dict = d;
        pg.resources = res;
        memcpy(pg.box, m, sizeof(m));
        readBox("CropBox", pg.box);
        pg.rotate = rot;
        pages_.push_back(pg);
    }
}

}  // namespace lamina
