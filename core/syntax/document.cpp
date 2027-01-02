// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/document.h"
#include "cpu/thread_limit.h"
#include "syntax/inflate_pipe.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <new>
#include <string_view>
#include <unordered_map>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "codec/ccitt.h"
#include "codec/jbig2.h"
#include "syntax/filters.h"
#include "io/system_pages.h"
#include "syntax/lexer.h"
#include "syntax/progress.h"
#include "syntax/security.h"

namespace leyenda {

// The crop box as shown: its part inside the media box (14.11.2); the media box when they do not overlap.
// A page box as read: any two opposite corners (PDF 7.9.5), lower left first. One with no area, or not finite,
// is ignored: the box keeps what it had (inherited, or the default).
// Returns false when it is ignored.
static bool usableBox(double* b, double* out) {
    if (b[0] > b[2]) std::swap(b[0], b[2]);
    if (b[1] > b[3]) std::swap(b[1], b[3]);
    // Pages beyond the limits of Annex C exist, so only sides far past them (and corners past what a float
    // holds) count as damage.
    constexpr double kMaxSide = 100 * 14400.0, kMaxCorner = 1e9;
    for (int k = 0; k < 4; ++k)
        if (!(std::fabs(b[k]) <= kMaxCorner)) return false;
    if (!(b[2] - b[0] > 0) || !(b[3] - b[1] > 0) || b[2] - b[0] > kMaxSide || b[3] - b[1] > kMaxSide) return false;
    for (int k = 0; k < 4; ++k) out[k] = b[k];
    return true;
}

// Returns false when the crop box lies outside the media box and the media box is used.
static bool cropToMedia(double* box, const double* media) {
    const double x0 = std::max(box[0], media[0]), y0 = std::max(box[1], media[1]);
    const double x1 = std::min(box[2], media[2]), y1 = std::min(box[3], media[3]);
    if (x0 < x1 && y0 < y1) {
        box[0] = x0, box[1] = y0, box[2] = x1, box[3] = y1;
        return true;
    }
    for (int k = 0; k < 4; ++k) box[k] = media[k];
    return false;
}


namespace {

constexpr uint32_t kMaxObjects = 50'000'000;
// Pages indexed when a document is opened; the rest of the page tree is walked as pages are asked for.
constexpr size_t kOpenWalkPages = 64;
// Compressed size from which decodeRows inflates on a helper thread.
constexpr size_t kRowPipeMin = size_t(1) << 20;
// Cross-reference sections followed through /Prev: one per incremental update.
constexpr size_t kMaxXrefSections = 1 << 16;

std::vector<uint8_t> strBytes(const Obj& o) {
    std::string t;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), t);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), t);
    return std::vector<uint8_t>(t.begin(), t.end());
}

bool isDigit(uint8_t c) { return unsigned(c - '0') < 10; }

// Object numbers far beyond the file size are legal but only appear in hostile files; capping them keeps
// the per-object tables proportional to the input.
// The highest object number kept, which bounds the cross-reference's memory. Files extracted from larger
// documents keep their high numbers, hence the floor.
uint32_t objectLimit(size_t fileSize) {
    return uint32_t(std::min<uint64_t>(kMaxObjects, std::max<uint64_t>(uint64_t(fileSize) + 4096, 1u << 18)));
}

// A repair key that is no object number: damage that belongs to no object.
constexpr uint64_t kNoObject = uint64_t(1) << 40;

}  // namespace

Document::Document() : arena_(1 << 20) {}
Document::~Document() = default;

std::unique_ptr<Document> Document::open(std::unique_ptr<ByteSource> source, std::string& err,
                                         const std::string& password, Progress* progress) {
    if (!source) {
        err = "no data";
        return nullptr;
    }
    std::unique_ptr<Document> d(new Document());
    d->source_ = std::move(source);
    d->data_ = d->source_->data();
    d->size_ = d->source_->size();
    d->progress_ = progress;
    const bool ok = d->load(err, password);
    d->progress_ = nullptr;
    if (!ok) return nullptr;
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

void Document::noteRepair(Repair r, uint64_t key) {
    {
        std::lock_guard<std::mutex> lk(repairMu_);
        // The kind in the top byte: keys are object numbers, file offsets or addresses, all below 2^56.
        if (!repairSeen_.insert((uint64_t(r) << 56) ^ key).second) return;
    }
    repairs_[size_t(r)].fetch_add(1, std::memory_order_relaxed);
}

void Document::resetCaches() {
    cache_.clear();
    cached_.clear();
    objstms_.clear();
    objstmIndex_.clear();
}

uint32_t Document::newObjectNumber() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    // never a number in use: objects set since (an update read in, for one) may be beyond the last one given
    nextNum_ = std::max<uint32_t>({nextNum_, uint32_t(xref_.size()), 1});
    if (trailer_.t == ObjType::Dct)
        if (const Obj* sz = trailer_.d->get("Size"); sz && sz->isNum() && sz->num() > nextNum_ && sz->num() < 1e9)
            nextNum_ = uint32_t(sz->num());
    return nextNum_++;
}

void Document::setObject(uint32_t num, const Obj& value) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (num == 0) return;
    if (recording_ && stepNums_.insert(num).second) step_.push_back(capture(num));
    put(num, value);
}

void Document::put(uint32_t num, const Obj& value) {
    if (num >= xref_.size()) xref_.resize(size_t(num) + 1);
    if (cached_.size() < xref_.size()) {
        cached_.resize(xref_.size(), 0);
        cache_.resize((xref_.size() + kCacheBlock - 1) / kCacheBlock);
    }
    XEntry& e = xref_[num];
    if (e.type != 3) {
        replaced_.emplace(num, e);
        e = {0, 0, 3};
    }
    edits_[num] = value;
    if (std::find(unsaved_.begin(), unsaved_.end(), num) == unsaved_.end()) unsaved_.push_back(num);
    cacheSlot(num) = value;
    cached_[num] = 1;
    if (num >= nextNum_) nextNum_ = num + 1;
}

std::vector<uint32_t> Document::unsavedObjects() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    std::vector<uint32_t> v = unsaved_;
    std::sort(v.begin(), v.end());
    return v;
}

void Document::markSaved() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    unsaved_.clear();
    ++saves_;
}

Document::Prior Document::capture(uint32_t num) {
    Prior p;
    p.num = num;
    p.saves = saves_;
    if (auto it = edits_.find(num); it != edits_.end()) {
        p.kind = 0;
        p.value = it->second;
        p.unsaved = std::find(unsaved_.begin(), unsaved_.end(), num) != unsaved_.end();
    } else if (num < xref_.size() && (xref_[num].type == 1 || xref_[num].type == 2)) {
        p.kind = 1;
        p.value = resolveRef(RefId{num, 0});
    } else {
        p.kind = 2;
    }
    return p;
}

void Document::beginStep() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    recording_ = true;
    step_.clear();
    stepNums_.clear();
}

std::vector<Document::Prior> Document::endStep() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    recording_ = false;
    stepNums_.clear();
    return std::move(step_);
}

std::vector<Document::Prior> Document::restore(const std::vector<Prior>& priors) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    std::vector<Prior> now;
    now.reserve(priors.size());
    for (size_t i = priors.size(); i-- > 0;) {
        const Prior& p = priors[i];
        if (p.num == 0) continue;
        now.push_back(capture(p.num));
        if (p.kind == 0 || p.saves != saves_) {
            // An edit's value, or the file was written since: the value goes in the next save, unless it is an
            // edit's value that was saved and the file was not written since.
            put(p.num, p.kind == 2 ? Obj() : p.value);
            if (p.kind == 0 && p.saves == saves_ && !p.unsaved)
                unsaved_.erase(std::remove(unsaved_.begin(), unsaved_.end(), p.num), unsaved_.end());
            continue;
        }
        // As the file has it, or had nothing: the edit is forgotten.
        edits_.erase(p.num);
        unsaved_.erase(std::remove(unsaved_.begin(), unsaved_.end(), p.num), unsaved_.end());
        if (p.num < xref_.size()) {
            auto it = replaced_.find(p.num);
            xref_[p.num] = it != replaced_.end() ? it->second : XEntry{};
            if (it != replaced_.end()) replaced_.erase(it);
            if (p.num < cached_.size()) {
                cacheSlot(p.num) = p.kind == 1 ? p.value : Obj();
                cached_[p.num] = p.kind == 1 ? 1 : 0;
            }
        }
    }
    std::reverse(now.begin(), now.end());
    return now;
}

uint16_t Document::objectGeneration(uint32_t num) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    XEntry e = num < xref_.size() ? xref_[num] : XEntry{};
    if (auto it = replaced_.find(num); it != replaced_.end()) e = it->second;
    if (e.type != 1 || e.off >= size_) return 0;
    const uint8_t* p = data_ + e.off;
    const uint8_t* end = data_ + size_;
    bool isInt;
    int64_t a = 0, g = 0;
    while (p < end && isWs(*p)) ++p;
    parseNumber(p, end, isInt, a);
    while (p < end && isWs(*p)) ++p;
    parseNumber(p, end, isInt, g);
    return a == int64_t(num) && g >= 0 && g <= 65535 ? uint16_t(g) : 0;
}

uint32_t Document::nextSize() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    uint32_t n = std::max<uint32_t>(uint32_t(xref_.size()), nextNum_);
    if (trailer_.t == ObjType::Dct)
        if (const Obj* sz = trailer_.d->get("Size"); sz && sz->isNum() && sz->num() > n && sz->num() < 1e9)
            n = uint32_t(sz->num());
    return n;
}

bool Document::pageRef(size_t i, RefId& out) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    const PageEntry* e = eager_.empty() ? entryFor(i) : nullptr;
    if (!eager_.empty() || !e) return false;
    out = e->page;
    return true;
}

bool Document::load(std::string& err, const std::string& password) {
    sparse_ = source_->partial();
    if (sparse_) {
        // Missing bytes are asked for; the open fails until they arrive.
        prefetchLinearized();
        if (!loadXref(err)) return pending(err);
        for (const XEntry& e : xref_)
            if (e.type == 1) bounds_.push_back(e.off);
        bounds_.push_back(size_);
        std::sort(bounds_.begin(), bounds_.end());
        bounds_.erase(std::unique(bounds_.begin(), bounds_.end()), bounds_.end());
        if (!setupEncryption(password, err)) return misses_ ? pending(err) : false;
        loadPages();
        if (misses_ || pageCount() == 0) return pending(err);
        // What drawing reads from the catalog besides the page tree, and the document's information, labels and
        // viewer preferences.
        if (const Dict* root = catalog()) {
            std::unordered_set<uint32_t> seen;
            if (const Obj* info = trailer_.d->get("Info")) reach(*info, 0, seen);
            for (const char* key : {"ViewerPreferences", "PageLabels", "Metadata"})
                if (const Obj* v = root->get(key)) reach(*v, 0, seen);
            for (const char* key : {"OCProperties", "OutputIntents", "AcroForm"})
                if (const Obj* v = root->get(key)) {
                    if (strcmp(key, "AcroForm") != 0) {
                        reach(*v, 0, seen);
                        continue;
                    }
                    if (const Dict* af = dictOf(*v))  // the fields are reached from the pages' widgets
                        for (const auto& kv : af->v)
                            if (kv.first != "Fields") reach(kv.second, 0, seen);
                }
        }
        if (misses_) return pending(err);
        return true;
    }
    if (!loadXref(err) && !repair()) {
        err = stopped_ ? "cancelled" : "cross-reference table missing and repair failed";
        return false;
    }
    if (!setupEncryption(password, err)) return false;
    loadPages();
    if (pageCount() == 0 && !repaired_) {
        xref_.clear();
        resetCaches();
        if (repair()) {
            if (!security_ && !setupEncryption(password, err)) return false;
            loadPages();
        }
    }
    if (stopped_) {
        err = "cancelled";
        return false;
    }
    if (pageCount() == 0 && repaired_) recoverPages();
    if (pageCount() == 0) {
        err = "no pages";
        return false;
    }
    return true;
}

bool Document::pending(std::string& err) {
    if (!misses_) wantAll();
    err = "the file has not been received yet";
    return false;
}

void Document::want(uint64_t off, uint64_t n) {
    ++misses_;
    source_->want(off, n);
}

// Asks for the first part of a linearized file and its main cross-reference section.
void Document::prefetchLinearized() {
    const uint64_t head = std::min<uint64_t>(size_, 1024);
    if (!source_->has(0, head)) {
        source_->want(0, head);
        return;
    }
    const uint8_t* end = data_ + head;
    const uint8_t* p = data_;
    for (int k = 0; k < 2 && p < end; ++k) {  // the header line and its comment line
        while (p < end && *p != '\n' && *p != '\r') ++p;
        while (p < end && (*p == '\n' || *p == '\r')) ++p;
    }
    Parser ps{p, end, &arena_};
    while (ps.p < end && *ps.p == '%') {
        while (ps.p < end && *ps.p != '\n' && *ps.p != '\r') ++ps.p;
        ps.skipWs();
    }
    int64_t num, gen;
    if (!ps.readInt(num) || !ps.readInt(gen) || !ps.keyword("obj")) return;
    Obj o = ps.parse();
    if (o.t != ObjType::Dct || !o.d->get("Linearized")) return;
    auto num64 = [&](const char* k) -> uint64_t {
        const Obj* v = o.d->get(k);
        return v && v->isNum() && v->num() > 0 ? uint64_t(v->num()) : 0;
    };
    const uint64_t L = num64("L"), E = num64("E"), T = num64("T");
    if (L != size_ || !E || E > size_) return;  // not linearized as the file is now (updated since)
    source_->want(0, E);
    if (T && T < size_) source_->want(T, size_ - T);
}

// Bytes of the object at 'off' run to the next object or section the cross-reference knows.
uint64_t Document::objectEnd(uint64_t off) {
    auto it = std::upper_bound(bounds_.begin(), bounds_.end(), off);
    return it == bounds_.end() ? size_ : *it;
}

// Resolves every object reachable from 'from', without entering page tree nodes, pages other than object
// 'page', or annotations of other pages. Missing objects are asked for.
void Document::reach(const Obj& from, uint32_t page, std::unordered_set<uint32_t>& seen) {
    auto container = [](const Obj& v) {
        return v.t == ObjType::Ref || v.t == ObjType::Dct || v.t == ObjType::Arr;
    };
    std::vector<Obj> stack{from};
    for (size_t budget = size_t(1) << 22; !stack.empty() && budget; --budget) {
        Obj o = stack.back();
        stack.pop_back();
        bool isPage = false;  // object 'page' itself
        if (o.t == ObjType::Ref) {
            if (!seen.insert(o.ref.num).second) continue;
            isPage = page && o.ref.num == page;
            o = resolveRef(o.ref);  // null when missing: asked for
        }
        const Dict* d = o.t == ObjType::Dct ? o.d : o.t == ObjType::Strm ? o.s->dict : nullptr;
        if (d) {
            if (const Obj* type = d->get("Type"); type && (type->isName("Pages") || (type->isName("Page") && !isPage)))
                continue;
            if (const Obj* pg = d->get("P"); pg && pg->t == ObjType::Ref && pg->ref.num != page && d->get("Subtype"))
                continue;  // an annotation of another page
            for (const auto& kv : d->v)
                if (container(kv.second)) stack.push_back(kv.second);
        } else if (o.t == ObjType::Arr) {
            for (const Obj& v : o.a->v)
                if (container(v)) stack.push_back(v);
        }
    }
}

bool Document::requireComplete() {
    if (!incomplete()) return true;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    wantAll();
    return false;
}

bool Document::pageAvailable(size_t i) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (!incomplete()) return true;
    const uint64_t m0 = misses_;
    const PageEntry* e = entryFor(i);
    if (!e) {
        if (misses_ == m0) wantAll();
        return false;
    }
    const PageEntry entry = *e;
    std::unordered_set<uint32_t> seen;
    Obj r;
    r.t = ObjType::Ref;
    r.ref = entry.page;
    reach(r, entry.page.num, seen);
    if (entry.resKind == 1) {
        r.ref = entry.res;
        reach(r, entry.page.num, seen);
    } else if (entry.resKind == 2) {  // a direct /Resources of a tree node
        r.ref = entry.res;
        if (const Dict* holder = dictOf(r))
            if (const Obj* ro = holder->get("Resources")) reach(*ro, entry.page.num, seen);
    }
    return misses_ == m0;
}

// Last resort for a rebuilt file whose catalog leads to no page: another catalog of the file, else the page
// objects found in it, in file order.
bool Document::recoverPages() {
    const Obj* cur = trailer_.t == ObjType::Dct ? trailer_.d->get("Root") : nullptr;
    const uint32_t curRoot = cur && cur->t == ObjType::Ref ? cur->ref.num : 0;
    std::vector<std::pair<uint64_t, uint32_t>> catalogs, pages;  // (file offset, object number)
    for (uint32_t n = 1; n < xref_.size(); ++n) {
        if (xref_[n].type != 1) continue;
        const Obj o = resolveRef({n, 0});
        const Obj* ty = o.t == ObjType::Dct ? o.d->get("Type") : nullptr;
        if (!ty) continue;
        if (ty->isName("Catalog") && n != curRoot && o.d->get("Pages")) catalogs.push_back({xref_[n].off, n});
        else if (ty->isName("Page")) pages.push_back({xref_[n].off, n});
    }
    auto ref = [](uint32_t n) {
        Obj r;
        r.t = ObjType::Ref;
        r.ref = {n, 0};
        return r;
    };
    auto name = [](const char* v) {
        Obj o;
        o.t = ObjType::Name;
        o.sv = {v, uint32_t(std::strlen(v))};
        return o;
    };
    auto newDict = [&] { return new (arena_.allocate(sizeof(Dict), alignof(Dict))) Dict(&arena_); };
    // The trailer with another root; its other entries (encryption, identifiers) stay.
    const Obj oldTrailer = trailer_;
    auto tryRoot = [&](const Obj& root) {
        Dict* t = newDict();
        if (oldTrailer.t == ObjType::Dct)
            for (const auto& kv : oldTrailer.d->v)
                if (kv.first != "Root") t->v.push_back(kv);
        t->v.emplace_back("Root", root);
        trailer_.t = ObjType::Dct;
        trailer_.d = t;
        loadPages();
        return pageCount() > 0;
    };
    std::sort(catalogs.rbegin(), catalogs.rend());  // the latest first
    for (const auto& c : catalogs)
        if (tryRoot(ref(c.second))) {
            noteRepair(Repair::PageTree, kNoObject);
            return true;
        }
    if (!pages.empty()) {
        std::sort(pages.begin(), pages.end());
        auto* kids = new (arena_.allocate(sizeof(Array), alignof(Array))) Array(&arena_);
        for (const auto& pg : pages) kids->v.push_back(ref(pg.second));
        Dict* tree = newDict();
        Obj k;
        k.t = ObjType::Arr;
        k.a = kids;
        Obj count;
        count.t = ObjType::Int;
        count.i = int64_t(pages.size());
        tree->v.emplace_back("Type", name("Pages"));
        tree->v.emplace_back("Kids", k);
        tree->v.emplace_back("Count", count);
        Dict* cat = newDict();
        Obj tr;
        tr.t = ObjType::Dct;
        tr.d = tree;
        cat->v.emplace_back("Type", name("Catalog"));
        cat->v.emplace_back("Pages", tr);
        Obj c;
        c.t = ObjType::Dct;
        c.d = cat;
        if (tryRoot(c)) {
            noteRepair(Repair::PageTree, kNoObject);
            return true;
        }
    }
    trailer_ = oldTrailer;
    loadPages();
    return false;
}

// ---------------------------------------------------------------- cross-reference

bool Document::loadXref(std::string& err) {
    if (size_ < 9) {
        err = "file too small";
        return false;
    }
    const size_t tail = std::min<size_t>(size_, 2048);
    if (incomplete() && !source_->has(size_ - tail, tail)) {
        want(size_ - tail, tail);
        return false;
    }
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
        noteRepair(Repair::Truncated, 0);
        err = "no startxref";
        return false;
    }
    {
        bool eof = false;
        for (const uint8_t* q = found + 9; q + 5 <= data_ + size_ && !eof; ++q) eof = memcmp(q, "%%EOF", 5) == 0;
        if (!eof) noteRepair(Repair::Truncated, 0);
    }
    Parser ps{found + 9, data_ + size_, &arena_};
    int64_t off;
    const bool haveOff = ps.readInt(off) && off > 0 && uint64_t(off) < size_;
    if (haveOff) startXref_ = uint64_t(off);
    if (!haveOff || !loadXrefChain(uint64_t(off)) || trailer_.isNull()) {
        noteRepair(Repair::XrefDamaged, uint64_t(found - data_));
        return false;
    }
    return true;
}

bool Document::loadXrefChain(uint64_t first) {
    std::unordered_set<uint64_t> seen;
    uint64_t off = first;
    for (bool head = true;; head = false) {
        if (off >= size_ || seen.size() >= kMaxXrefSections || !seen.insert(off).second) {
            if (head) return false;
            noteRepair(Repair::XrefDamaged, off);  // out of the file, or a /Prev loop
            break;
        }
        Obj trailer;
        if (!loadXrefSection(off, trailer)) {
            if (head) return false;
            noteRepair(Repair::XrefDamaged, off);
            break;
        }
        if (trailer_.isNull()) trailer_ = trailer;
        const Obj* prev = trailer.d->get("Prev");
        if (!prev || !prev->isNum() || prev->num() <= 0) break;
        off = uint64_t(toInt64(prev->num()));
    }
    return !(incomplete() && misses_);
}

bool Document::loadXrefSection(uint64_t off, Obj& trailer, bool hybridStream) {
    if (off >= size_) return false;
    // Partial sources: read from the bytes received after 'off'; when the section runs past them, more are
    // asked for.
    const uint8_t* e = data_ + size_;
    bool cut = false;
    if (incomplete()) {
        const uint64_t n = source_->contiguous(off);
        if (n == 0) {
            want(off, 65536);
            return false;
        }
        e = data_ + off + n;
        cut = off + n < size_;
    }
    auto more = [&](uint64_t n) {
        want(uint64_t(e - data_), std::max<uint64_t>(n, 65536));
        return false;
    };
    Parser ps{data_ + off, e, &arena_};
    ps.skipWs();
    if (!hybridStream && ps.keyword("xref")) {
        if (cut) {  // a table: its first subsection's entries are 20 bytes each
            Parser peek = ps;
            int64_t first, count;
            if (peek.readInt(first) && peek.readInt(count) && count > 0 &&
                uint64_t(count) < uint64_t(size_) / 20 && size_t(e - peek.p) < size_t(count) * 20 + 32)
                return more(uint64_t(count) * 20 + 4096 - uint64_t(e - peek.p));
        }
        if (!loadXrefTable(ps.p, nullptr, e)) return cut ? more(0) : false;
        const uint8_t* t = nullptr;
        for (const uint8_t* q = ps.p; q + 7 <= e; ++q)
            if (*q == 't' && memcmp(q, "trailer", 7) == 0) {
                t = q + 7;
                break;
            }
        if (!t) return cut ? more(0) : false;
        Parser tp{t, e, &arena_};
        trailer = tp.parse();
        if (cut && tp.p >= e) return more(0);
        if (trailer.t != ObjType::Dct) return false;
        // A hybrid file: the stream adds the entries of this section that the table leaves out.
        if (const Obj* xs = trailer.d->get("XRefStm"); xs && xs->isNum() && xs->num() > 0) {
            Obj ignored;
            if (!loadXrefSection(uint64_t(toInt64(xs->num())), ignored, true))
                noteRepair(Repair::XrefDamaged, uint64_t(toInt64(xs->num())));
        }
        return true;
    }
    int64_t num, gen;
    if (!ps.readInt(num) || !ps.readInt(gen) || !ps.keyword("obj")) return cut ? more(0) : false;
    Obj o = parseIndirectAt(off);
    if (o.t != ObjType::Strm) return false;
    if (!loadXrefStream(o.s)) return false;
    trailer.t = ObjType::Dct;
    trailer.d = o.s->dict;
    return true;
}

bool Document::loadXrefTable(const uint8_t* p, std::vector<RevisionEntry>* rec, const uint8_t* end) {
    if (!end) end = data_ + size_;
    Parser ps{p, end, &arena_};
    for (;;) {
        const uint8_t* save = ps.p;
        int64_t first, count;
        if (!ps.readInt(first) || !ps.readInt(count)) {
            ps.p = save;
            break;
        }
        if (first < 0 || count < 0) return false;
        if (first == 1 && count > 0) {  // "1 n" whose first entry is object 0's: written one off, it starts at 0
            Parser pk = ps;
            pk.skipWs();
            static constexpr char kFree0[] = "0000000000 65535 f";
            if (size_t(end - pk.p) >= sizeof kFree0 - 1 && memcmp(pk.p, kFree0, sizeof kFree0 - 1) == 0) {
                first = 0;
                if (!rec) noteRepair(Repair::XrefDamaged, kNoObject);
            }
        }
        const int64_t limit = objectLimit(size_), last = first < limit ? first + std::min(count, limit - first) : limit;  // entries kept
        if (!rec && int64_t(xref_.size()) < last) xref_.resize(size_t(last));
        for (int64_t k = 0; k < count; ++k) {
            ps.skipWs();
            const uint8_t* q = ps.p;
            if (end - q < 18) return false;
            // "oooooooooo ggggg n" with tolerance for missing padding and extra spaces.
            uint64_t off = 0;
            int digits = 0;
            while (q < end && digits < 10 && isDigit(*q)) {
                off = off * 10 + uint64_t(*q++ - '0');
                ++digits;
            }
            while (q < end && *q == ' ') ++q;
            digits = 0;
            while (q < end && digits < 10 && isDigit(*q)) {  // generation: not needed to locate the object
                ++q;
                ++digits;
            }
            while (q < end && *q == ' ') ++q;
            if (q >= end) return false;
            char kind = char(*q++);
            ps.p = q;
            if (k >= last - first) {
                if (!rec) noteRepair(Repair::XrefDamaged, kNoObject);
                continue;
            }
            if (rec) {
                if (kind == 'n' && off > 0) rec->push_back({uint32_t(first + k), 1, 0, off});
                else if (kind == 'f' && first + k > 0) rec->push_back({uint32_t(first + k), 0, 0, 0});
                continue;
            }
            XEntry& e = xref_[size_t(first + k)];
            if (e.type == 0 && kind == 'n' && off > 0) {  // the newest section wins: it is read first
                e.type = 1;
                e.off = off;
            }
        }
    }
    return true;
}

bool Document::revisionSection(uint64_t off, Obj& trailer, std::vector<RevisionEntry>& rec, bool hybridStream) {
    if (off >= size_) return false;
    Parser ps{data_ + off, data_ + size_, &arena_};
    ps.skipWs();
    if (!hybridStream && ps.keyword("xref")) {
        if (!loadXrefTable(ps.p, &rec)) return false;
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
        if (const Obj* xs = trailer.d->get("XRefStm"); xs && xs->isNum() && xs->num() > 0) {
            Obj ignored;
            revisionSection(uint64_t(toInt64(xs->num())), ignored, rec, true);
        }
        return true;
    }
    int64_t num, gen;
    if (!ps.readInt(num) || !ps.readInt(gen) || !ps.keyword("obj")) return false;
    Obj o = parseIndirectAt(off);
    if (o.t != ObjType::Strm || !loadXrefStream(o.s, &rec)) return false;
    trailer.t = ObjType::Dct;
    trailer.d = o.s->dict;
    return true;
}

const std::vector<Document::Revision>& Document::revisions() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (revisionsBuilt_) return revisions_;
    revisionsBuilt_ = true;
    std::vector<Revision> chain;  // newest first
    std::unordered_set<uint64_t> seen;
    for (uint64_t off = startXref_; off > 0 && off < size_ && chain.size() < kMaxXrefSections && seen.insert(off).second;) {
        Revision r;
        r.xref = off;
        Obj trailer;
        if (!revisionSection(off, trailer, r.entries)) break;
        // The update ends at the first "%%EOF" after its section.
        r.eof = r.end = size_;
        for (const uint8_t* q = data_ + off; q + 5 <= data_ + size_; ++q)
            if (*q == '%' && memcmp(q, "%%EOF", 5) == 0) {
                r.eof = r.end = uint64_t(q + 5 - data_);
                if (r.end < size_ && data_[r.end] == '\r') ++r.end;
                if (r.end < size_ && data_[r.end] == '\n') ++r.end;
                break;
            }
        chain.push_back(std::move(r));
        const Obj* prev = trailer.d->get("Prev");
        if (!prev || !prev->isNum() || prev->num() <= 0) break;
        off = uint64_t(toInt64(prev->num()));
    }
    for (size_t i = chain.size(); i-- > 0;) {
        Revision& r = chain[i];
        // within a section the last entry for a number counts; across sections the newer one
        const auto byNum = [](const RevisionEntry& a, const RevisionEntry& b) { return a.num < b.num; };
        if (!std::is_sorted(r.entries.begin(), r.entries.end(), byNum))
            std::stable_sort(r.entries.begin(), r.entries.end(), byNum);
        size_t n = 0;
        for (size_t k = 0; k < r.entries.size(); ++k) {
            if (n && r.entries[n - 1].num == r.entries[k].num) r.entries[n - 1] = r.entries[k];
            else r.entries[n++] = r.entries[k];
        }
        r.entries.resize(n);
        if (!revisions_.empty() && r.end <= revisions_.back().end) {  // e.g. the first-page section
            Revision& o = revisions_.back();
            std::vector<RevisionEntry> m;
            m.reserve(o.entries.size() + r.entries.size());
            size_t a = 0, b = 0;
            while (a < o.entries.size() || b < r.entries.size()) {
                if (b == r.entries.size() || (a < o.entries.size() && o.entries[a].num < r.entries[b].num)) {
                    m.push_back(o.entries[a++]);
                } else {
                    if (a < o.entries.size() && o.entries[a].num == r.entries[b].num) ++a;
                    m.push_back(r.entries[b++]);
                }
            }
            o.entries.swap(m);
            continue;
        }
        revisions_.push_back(std::move(r));
    }
    return revisions_;
}

Obj Document::objectAt(uint32_t num, size_t rev, bool streamObj) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    const std::vector<Revision>& revs = revisions();
    if (revs.empty()) return Obj();
    for (size_t r = std::min(rev, revs.size() - 1) + 1; r-- > 0;) {
        const auto& es = revs[r].entries;
        auto it = std::lower_bound(es.begin(), es.end(), num,
                                   [](const RevisionEntry& e, uint32_t n) { return e.num < n; });
        if (it == es.end() || it->num != num) continue;
        if (streamObj && it->type != 1) return Obj();  // object streams are not in object streams
        if (it->type == 1) {
            std::pmr::memory_resource* saved = parse_;
            parse_ = &arena_;
            Obj o = parseIndirectAt(it->off, num);
            parse_ = saved;
            return o;
        }
        if (it->type != 2 || it->off > kMaxObjects || it->off == num) return Obj();
        const Obj so = objectAt(uint32_t(it->off), r, true);
        if (so.t != ObjType::Strm) return Obj();
        std::vector<uint8_t> raw;
        decode(so.s, raw);
        int64_t n = 0, first = 0;
        if (const Obj* v = so.s->dict->get("N")) n = toInt64(v->num());
        if (const Obj* v = so.s->dict->get("First")) first = toInt64(v->num());
        // the parsed object points into the data: keep it with the document
        auto* buf = static_cast<uint8_t*>(arena_.allocate(raw.size() + 1, 1));
        if (!raw.empty()) memcpy(buf, raw.data(), raw.size());
        Parser ps{buf, buf + raw.size(), &arena_};
        for (int64_t k = 0; k < n; ++k) {
            int64_t on, of;
            if (!ps.readInt(on) || !ps.readInt(of) || on < 0 || of < 0) break;
            if (uint64_t(on) != num) continue;
            if (first < 0 || uint64_t(first) + uint64_t(of) >= raw.size()) break;
            Parser op{buf + first + of, buf + raw.size(), &arena_};
            return op.parse();
        }
        return Obj();
    }
    return Obj();
}

bool Document::loadXrefStream(const Stream* s, std::vector<RevisionEntry>* rec) {
    std::vector<uint8_t> data;
    const Obj* w = s->dict->get("W");
    if (!w || w->t != ObjType::Arr || w->a->v.size() < 3) return false;
    int ws[3];
    for (int i = 0; i < 3; ++i) {
        double v = w->a->v[size_t(i)].num();
        if (!(v >= 0 && v <= 8)) return false;
        ws[i] = int(v);
    }
    const size_t recLen = size_t(ws[0] + ws[1] + ws[2]);
    if (recLen == 0) return false;
    int64_t size = 0;
    if (const Obj* sz = s->dict->get("Size"); sz && sz->isNum()) size = toInt64(sz->num());
    std::vector<int64_t> index;
    if (const Obj* ix = s->dict->get("Index"); ix && ix->t == ObjType::Arr) {
        for (auto& v : ix->a->v) index.push_back(toInt64(v.num()));
    } else {
        index = {0, size};
    }
    // No more is read than the entries kept can use (a row with a predictor's type byte each): a stream claiming
    // billions of entries inflates no further than the file could number its objects.
    uint64_t entries = 0;
    for (size_t g = 0; g + 1 < index.size(); g += 2)
        if (index[g + 1] > 0) entries += uint64_t(index[g + 1]);
    entries = std::min<uint64_t>(entries, objectLimit(size_));
    if (!decodeWith(s, data, true, nullptr, security_.get(), security_ ? int(security_->streamMethod()) : 0,
                    size_t(entries * (recLen + 1) + 4096)))
        return false;
    size_t pos = 0;
    auto field = [&](int width, uint64_t def) {
        if (width == 0) return def;
        uint64_t v = 0;
        for (int k = 0; k < width; ++k) v = (v << 8) | (pos < data.size() ? data[pos++] : 0);
        return v;
    };
    for (size_t g = 0; g + 1 < index.size(); g += 2) {
        int64_t first = index[g], count = index[g + 1];
        if (first < 0 || count < 0) return false;
        const int64_t limit = objectLimit(size_), last = first < limit ? first + std::min(count, limit - first) : limit;  // entries kept
        if (!rec && int64_t(xref_.size()) < last) xref_.resize(size_t(last));
        for (int64_t k = 0; k < count && pos + recLen <= data.size(); ++k) {
            uint64_t t = field(ws[0], 1), f2 = field(ws[1], 0), f3 = field(ws[2], 0);
            if (k >= last - first) {
                if (!rec) noteRepair(Repair::XrefDamaged, kNoObject);
                continue;
            }
            if (rec) {
                if (t == 0 && first + k > 0) rec->push_back({uint32_t(first + k), 0, 0, 0});
                else if (t == 1 || t == 2) rec->push_back({uint32_t(first + k), uint8_t(t), uint32_t(f3), f2});
                continue;
            }
            XEntry& e = xref_[size_t(first + k)];
            if (e.type != 0) continue;
            if (t == 1) {
                e.type = 1;
                e.off = f2;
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
    noteRepair(Repair::XrefRebuilt, 0);
    xref_.clear();
    trailer_ = Obj();
    const uint8_t* e = data_ + size_;
    // Progress over the bytes of the file, shared by the three passes as their times compare: the object
    // headers 2/7, the trailers 1/7, the objects 4/7.
    const uint64_t scanSpan = size_ / 7 * 2, trailerSpan = size_ / 7, objectSpan = size_ - scanSpan - trailerSpan;
    scanObjects(
        [&](uint32_t num, uint64_t at) {
            if (xref_.size() <= num) xref_.resize(size_t(num) + 1);
            if (xref_[num].type == 1 && xref_[num].off != at) noteRepair(Repair::DuplicateObject, num);
            xref_[num] = {at, 0, 1};
        },
        scanSpan);
    if (stopped_) return false;
    // The last trailer with a root wins: look from the end and stop at the first one. Only a dictionary
    // counts, each parsed within a bounded window, and only so many are tried: unterminated trailers
    // must not cost the square of the file.
    constexpr size_t kBlock = size_t(1) << 20;
    constexpr size_t kTrailerWindow = size_t(1) << 16;
    constexpr int kTrailerTries = 1024;
    int tries = 0;
    uint64_t trailerOff = 0;  // where that trailer is: a cross-reference stream after it replaces it
    for (const uint8_t* q = size_ >= 7 ? e - 7 : data_; size_ >= 7 && tries < kTrailerTries; --q) {
        if ((uint64_t(e - q) & (kBlock - 1)) == 0 &&
            !repairProgress(uint64_t(e - q), size_, scanSpan, trailerSpan))
            return false;
        if (q[0] == 't' && memcmp(q, "trailer", 7) == 0) {
            const uint8_t* p = q + 7;
            while (p < e && isWs(*p)) ++p;
            if (e - p >= 2 && p[0] == '<' && p[1] == '<') {
                ++tries;
                Parser tp{p, size_t(e - p) > kTrailerWindow ? p + kTrailerWindow : e, &arena_};
                Obj t = tp.parse();
                if (t.t == ObjType::Dct && t.d->get("Root")) {
                    trailer_ = t;
                    trailerOff = uint64_t(q - data_);
                    break;
                }
            }
        }
        if (q == data_) break;
    }
    resetCaches();
    {
        // The last in the file wins: a classic trailer, or a cross-reference stream after it.
        uint64_t bestXrefOff = trailer_.isNull() ? 0 : trailerOff + 1;
        const size_t top = xref_.size();
        for (uint32_t n = 1; n < top; ++n) {
            if ((n & 4095) == 0 && !repairProgress(n, top, scanSpan + trailerSpan, objectSpan)) return false;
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
                    if (xref_[on].type == 0) xref_[on] = {n, k, 2};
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
            noteRepair(Repair::TrailerMissing, 0);
            break;
        }
    }
    if (!repairProgress(1, 1, 0, size_)) return false;
    return !trailer_.isNull();
}

bool Document::repairProgress(uint64_t done, uint64_t of, uint64_t from, uint64_t span) {
    if (!progress_) return true;
    if (progress_->cancelled()) {
        stopped_ = true;
        return false;
    }
    const uint64_t at = from + (of ? uint64_t(double(span) * double(std::min(done, of)) / double(of)) : 0);
    progress_->report(kStageRepair, at, size_, done == of && from + span == size_);
    return true;
}

// ---------------------------------------------------------------- objects

void Document::scanObjects(const std::function<void(uint32_t, uint64_t)>& found, uint64_t span) {
    const uint8_t* e = data_ + size_;
    constexpr size_t kBlock = size_t(1) << 20;  // between progress reports
    for (const uint8_t* blk = data_ + 1; blk + 4 < e; blk += kBlock) {
        if (span && !repairProgress(uint64_t(blk - data_), size_, 0, span)) return;
        const uint8_t* lim = size_t(e - blk) > kBlock + 4 ? blk + kBlock : e - 4;
        for (const uint8_t* q = blk; q < lim; ++q) {
            if (q[0] != 'o' || q[1] != 'b' || q[2] != 'j' || isRegular(q[3])) continue;
            const uint8_t* b = q - 1;  // walk back over "num gen "
            while (b > data_ && isWs(*b)) --b;
            while (b > data_ && isDigit(*b)) --b;
            while (b > data_ && isWs(*b)) --b;
            const uint8_t* ns = b;
            while (ns > data_ && isDigit(ns[-1])) --ns;
            if (ns >= b + 1 || !isDigit(*ns)) continue;
            Parser ps{ns, e, &arena_};
            int64_t num, gen;
            if (!ps.readInt(num) || !ps.readInt(gen) || num <= 0 || num > int64_t(objectLimit(size_)) || gen < 0)
                continue;
            found(uint32_t(num), uint64_t(ns - data_));
        }
    }
}

bool Document::objectHeaderAt(uint64_t off, uint32_t num) {
    if (off >= size_) return false;
    if (off > 0 && isDigit(data_[off - 1])) return false;
    Parser ps{data_ + off, data_ + size_, &arena_};
    int64_t n, gen;
    return ps.readInt(n) && ps.readInt(gen) && ps.keyword("obj") && n == int64_t(num);
}

// The object a cross-reference entry misses: the nearest header for it around the entry's offset, else the
// definition nearest to that offset anywhere in the file.
bool Document::relocateObject(uint32_t num, uint64_t off, uint64_t& at) {
    constexpr uint64_t kWindow = 4096;
    const uint64_t lo = off > kWindow ? off - kWindow : 0, hi = std::min<uint64_t>(off + kWindow, size_);
    bool have = false;
    for (uint64_t q = lo; q < hi; ++q)
        if (isDigit(data_[q]) && objectHeaderAt(q, num)) {
            const uint64_t d = q > off ? q - off : off - q;
            if (!have || d < (at > off ? at - off : off - at)) at = q, have = true;
        }
    if (have) return true;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (!scanned_) {
        scanned_ = true;
        scanObjects([&](uint32_t n, uint64_t a) { scanIndex_.emplace_back(n, a); });
        std::sort(scanIndex_.begin(), scanIndex_.end());
    }
    auto it = std::lower_bound(scanIndex_.begin(), scanIndex_.end(), std::make_pair(num, uint64_t(0)));
    for (; it != scanIndex_.end() && it->first == num; ++it) {
        const uint64_t d = it->second > off ? it->second - off : off - it->second;
        if (!have || d < (at > off ? at - off : off - at)) at = it->second, have = true;
    }
    return have;
}

Obj Document::parseIndirectAt(uint64_t off, int64_t expect) {
    // Partial sources: the object's bytes must all be in. Before the cross-reference is known (its own
    // streams), the object is parsed from the bytes received after 'off', and more are asked for when it
    // runs past them.
    const uint8_t* end = data_ + size_;
    bool cut = false;  // 'end' is where the received bytes stop
    if (incomplete() && off < size_) {
        if (!bounds_.empty()) {
            const uint64_t e = objectEnd(off);
            if (!source_->has(off, e - off)) {
                want(off, e - off);
                return Obj();
            }
            end = data_ + e;
            if (expect >= 0 && (expect > int64_t(kMaxObjects) || !objectHeaderAt(off, uint32_t(expect)))) {
                wantAll();
                return Obj();
            }
        } else {
            const uint64_t n = source_->contiguous(off);
            cut = off + n < size_;
            end = data_ + off + n;
            if (n == 0) {
                want(off, 4096);
                return Obj();
            }
        }
    }
    auto more = [&](uint64_t upTo) {  // the object runs past the received bytes
        const uint64_t from = uint64_t(end - data_);
        want(from, std::max<uint64_t>(upTo > from ? upTo - from : 0, 65536));
        return Obj();
    };
    if (expect >= 0 && (expect > int64_t(kMaxObjects) || !objectHeaderAt(off, uint32_t(expect)))) {
        noteRepair(Repair::XrefOffset, uint64_t(expect));
        uint64_t at = 0;
        if (expect > int64_t(kMaxObjects) || !relocateObject(uint32_t(expect), off, at)) return Obj();
        off = at;
    }
    if (off >= size_) return Obj();
    Parser ps{data_ + off, end, parse_};
    int64_t num, gen;
    if (!ps.readInt(num) || !ps.readInt(gen) || !ps.keyword("obj")) return cut ? more(0) : Obj();
    if (num < 0 || num > int64_t(kMaxObjects) || gen < 0 || gen > 65535) return Obj();
    Obj o = ps.parse();
    if (cut && ps.p >= end) return more(0);
    const bool dec = security_ && uint32_t(num) != encryptNum_;
    if (dec) decryptStrings(o, uint32_t(num), uint32_t(gen));
    Parser look = ps;
    if (o.t != ObjType::Dct || !look.keyword("stream")) {
        if (!look.keyword("endobj")) noteRepair(Repair::ObjectDamaged, off);
        return o;
    }
    const uint8_t* q = look.p;
    const uint8_t* eol = q;  // blanks between the keyword and its end of line are not data
    while (eol < ps.end && (*eol == ' ' || *eol == '\t')) ++eol;
    if (eol < ps.end && (*eol == '\r' || *eol == '\n')) q = eol;
    if (q < ps.end && *q == '\r') ++q;
    if (q < ps.end && *q == '\n') ++q;
    size_t len = 0;
    bool lenOk = false;
    if (const Obj* l = o.d->get("Length")) {
        const uint64_t m0 = misses_;
        // A /Length is an integer. Reading the one it refers to may read another stream (an object stream that
        // holds it), whose /Length may refer on: a few levels are allowed, then the length is searched for, so a
        // chain of streams each giving the next as its /Length cannot exhaust the stack.
        static thread_local int lengthDepth = 0;
        Obj lv;
        if (l->t != ObjType::Ref) {
            lv = *l;
        } else if (lengthDepth < 4) {
            ++lengthDepth;
            lv = resolveRef(l->ref);
            --lengthDepth;
        }
        if (misses_ != m0) return Obj();
        if (cut && lv.isNum() && lv.num() >= 0 && lv.num() > double(ps.end - q) &&
            lv.num() <= double(data_ + size_ - q))
            return more(uint64_t(q - data_) + uint64_t(lv.num()) + 64);
        if (lv.isNum() && lv.num() >= 0 && lv.num() <= double(ps.end - q)) {
            len = size_t(lv.num());
            Parser chk{q + len, ps.end, parse_};
            lenOk = chk.keyword("endstream");
        }
    }
    if (!lenOk && cut) return more(0);
    if (!lenOk) {  // wrong or missing /Length: find "endstream"
        noteRepair(Repair::StreamLength, off);
        const uint8_t* e = ps.end;
        const uint8_t* f = nullptr;
        if (q >= data_ && e <= data_ + size_) {
            // In the file: every stream with a damaged length would scan on to the next "endstream", maybe
            // to the end of the file; one pass finds them all.
            if (endstreamsOf_ != size_) {
                endstreams_.clear();
                for (const uint8_t* s = data_; s + 9 <= data_ + size_; ++s)
                    if (*s == 'e' && memcmp(s, "endstream", 9) == 0) endstreams_.push_back(uint64_t(s - data_));
                endstreamsOf_ = size_;
            }
            auto it = std::lower_bound(endstreams_.begin(), endstreams_.end(), uint64_t(q - data_));
            if (it != endstreams_.end() && *it + 9 <= uint64_t(e - data_)) f = data_ + *it;
        } else {
            for (const uint8_t* s = q; s + 9 <= e; ++s)
                if (*s == 'e' && memcmp(s, "endstream", 9) == 0) {
                    f = s;
                    break;
                }
        }
        if (!f) f = e;
        while (f > q && (f[-1] == '\n' || f[-1] == '\r')) --f;
        len = size_t(f - q);
    }
    auto* st = new (parse_->allocate(sizeof(Stream), alignof(Stream))) Stream{o.d, q, len};
    if (dec || lockedParams_) {  // locked attachments need the number for their key
        st->num = uint32_t(num);
        st->gen = uint32_t(gen);
    }
    Obj so;
    so.t = ObjType::Strm;
    so.s = st;
    return so;
}

// How far past the last object's offset an object stream is inflated at first (objects are rarely longer).
constexpr size_t kObjStmTail = size_t(1) << 20;

Document::ObjStm* Document::objStm(uint32_t num) {
    if (objstmIndex_.size() <= num) objstmIndex_.resize(size_t(num) + 1, -1);
    if (objstmIndex_[num] >= 0 && objstms_[size_t(objstmIndex_[num])]) return objstms_[size_t(objstmIndex_[num])].get();
    const uint64_t m0 = misses_;
    Obj o = resolveRef({num, 0});
    if (o.t != ObjType::Strm) {
        if (misses_ == m0) noteRepair(Repair::ObjectStream, num);
        return nullptr;
    }
    const bool pool = walking_ && walkPool_;
    auto os = std::make_unique<ObjStm>(pool ? walkPool_.get() : std::pmr::get_default_resource());
    os->walkPool = pool;
    int64_t n = 0, first = 0;
    if (const Obj* v = o.s->dict->get("N")) n = toInt64(v->num());
    if (const Obj* v = o.s->dict->get("First")) first = toInt64(v->num());
    os->first = first > 0 ? size_t(first) : 0;
    bool damaged = false;
    // Flate: first the offsets (they come before /First), then the objects as far as the last offset reaches.
    const size_t head = std::min<size_t>(os->first, kMaxDecoded - kObjStmTail) + kObjStmTail;
    if (objStmPrefix(*os, o.s, head, &damaged)) {
        Parser ps{os->data.data(), os->data.data() + std::min(os->data.size(), os->first), &arena_};
        uint64_t top = 0;
        for (int64_t k = 0; k < n; ++k) {
            int64_t on, of;
            if (!ps.readInt(on) || !ps.readInt(of) || on < 0 || of < 0) break;
            top = std::max<uint64_t>(top, uint64_t(of));
        }
        const uint64_t want = std::min<uint64_t>(uint64_t(os->first) + top + kObjStmTail, kMaxDecoded);
        if (os->stream && want > os->data.size()) objStmPrefix(*os, o.s, size_t(want), &damaged);
    } else {
        std::vector<uint8_t> raw;
        decode(o.s, raw, true, &damaged);
        os->data.assign(raw.begin(), raw.end());  // exact size: decoders grow by doubling
    }
    if (damaged) noteRepair(Repair::ObjectStream, num);
    Parser ps{os->data.data(), os->data.data() + os->data.size(), &arena_};
    for (int64_t k = 0; k < n; ++k) {
        int64_t on, of;
        if (!ps.readInt(on) || !ps.readInt(of) || on < 0 || of < 0) {
            noteRepair(Repair::ObjectStream, num);
            break;
        }
        os->offs.push_back({uint32_t(on), uint32_t(of)});
    }
    if (objstmIndex_[num] >= 0) {  // released after the page walk and needed again
        objstms_[size_t(objstmIndex_[num])] = std::move(os);
        return objstms_[size_t(objstmIndex_[num])].get();
    }
    objstmIndex_[num] = int32_t(objstms_.size());
    objstms_.push_back(std::move(os));
    return objstms_.back().get();
}

bool Document::objStmPrefix(ObjStm& os, const Stream* src, size_t limit, bool* damaged) {
    std::vector<uint8_t> decrypted, raw;
    const uint8_t* data;
    size_t len;
    if (!flateSource(src, decrypted, data, len)) return false;
    bool cut = false;
    flateDecode(data, len, raw, &cut, limit);
    // At the limit: more may follow (inflating stopped there, which counts as damage only if the rest is).
    const bool more = raw.size() >= limit;
    if (cut && !more && damaged) *damaged = true;
    if (!os.data.empty()) os.retired.push_back(std::move(os.data));
    os.data = std::pmr::vector<uint8_t>(raw.begin(), raw.end(), os.data.get_allocator());
    os.stream = more ? src : nullptr;
    return true;
}

Obj Document::loadObject(uint32_t num) {
    if (num >= xref_.size()) {
        noteRepair(Repair::ObjectMissing, num);
        return Obj();
    }
    const XEntry& e = xref_[num];
    if (e.type == 3) {
        auto it = edits_.find(num);
        return it != edits_.end() ? it->second : Obj();
    }
    if (e.type == 1) return parseIndirectAt(e.off, num);
    if (e.type == 2) {
        if (e.off > kMaxObjects) {
            noteRepair(Repair::XrefOffset, num);
            return Obj();
        }
        ObjStm* os = objStm(uint32_t(e.off));
        if (!os) return Obj();
        uint32_t off = 0;
        const bool found = objStmOffset(*os, num, e.idx, off);
        // Inflated at least a margin past the object's start; an object that runs to the end of that is read
        // again once, from kMaxStreamObject past its start: a long object is parsed twice at most, the first time
        // from a margin, and one still longer is kept as far as it was read.
        auto further = [&](size_t want) {
            want = std::min(want, kMaxDecoded);
            if (!os->stream || want <= os->data.size()) return false;
            bool damaged = false;
            objStmPrefix(*os, os->stream, want, &damaged);
            if (damaged) noteRepair(Repair::ObjectStream, e.off);
            return true;
        };
        if (found && os->first + off < kMaxDecoded - kObjStmTail) further(os->first + off + kObjStmTail);
        if (!found || os->first + off >= os->data.size()) {
            noteRepair(Repair::ObjectStream, e.off);
            return Obj();
        }
        if (parse_ == &arena_) os->pinned = true;
        // Parsed only up to 'cap', whatever other objects had inflated before: the result depends on the stream alone.
        const size_t at = os->first + off;
        const size_t cap = at + std::min(kMaxStreamObject, kMaxDecoded - std::min(at, kMaxDecoded));
        for (bool again = true;; again = false) {
            const size_t stop = std::min(os->data.size(), cap);
            Parser ps{os->data.data() + at, os->data.data() + stop, parse_};
            Obj r = ps.parse();  // objects in object streams are never encrypted individually
            if (ps.p < ps.end) return r;
            if (again && further(cap)) continue;
            if (os->stream || os->data.size() > cap) noteRepair(Repair::ObjectStream, e.off);  // longer than the cap
            return r;
        }
    }
    noteRepair(Repair::ObjectMissing, num);
    return Obj();
}

Obj Document::resolveRef(RefId r) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (cached_.size() < xref_.size()) {
        cached_.resize(xref_.size(), 0);
        cache_.resize((xref_.size() + kCacheBlock - 1) / kCacheBlock);
    }
    if (r.num >= xref_.size()) {
        noteRepair(Repair::ObjectMissing, r.num);
        return Obj();
    }
    if (cached_[r.num] == 1) return cacheSlot(r.num);
    if (cached_[r.num] == 2) return Obj();  // reference cycle
    cached_[r.num] = 2;
    std::pmr::memory_resource* saved = parse_;
    parse_ = &arena_;  // cached objects live as long as the document
    const uint64_t m0 = misses_;
    Obj o = loadObject(r.num);
    parse_ = saved;
    if (misses_ != m0) {  // bytes missing: loaded again once they arrive
        if (r.num < cached_.size()) cached_[r.num] = 0;
        return Obj();
    }
    // Loading may have grown the tables (repair of object streams).
    if (cached_.size() <= r.num) {
        cached_.resize(size_t(r.num) + 1, 0);
        cache_.resize(size_t(r.num) / kCacheBlock + 1);
    }
    cacheSlot(r.num) = o;
    cached_[r.num] = 1;
    return o;
}

Obj Document::resolve(const Obj& o) {
    Obj cur = o;
    for (int i = 0; i < 16 && cur.t == ObjType::Ref; ++i) cur = resolveRef(cur.ref);
    return cur.t == ObjType::Ref ? Obj() : cur;
}

bool Document::objStmOffset(const ObjStm& os, uint32_t num, uint32_t idx, uint32_t& off) {
    if (idx < os.offs.size() && os.offs[idx].first == num) {
        off = os.offs[idx].second;
        return true;
    }
    for (auto& pr : os.offs)
        if (pr.first == num) {
            off = pr.second;
            return true;
        }
    return false;
}

bool Document::opensArray(uint32_t num) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (num < cached_.size() && cached_[num] == 1) return cacheSlot(num).t == ObjType::Arr;
    if (num >= xref_.size()) return false;
    const XEntry& e = xref_[num];
    if (e.type == 1) {
        if (incomplete() || e.off >= size_) return false;
        Parser ps{data_ + e.off, data_ + size_, parse_};
        int64_t n, g;
        if (!ps.readInt(n) || !ps.readInt(g) || !ps.keyword("obj") || n != int64_t(num)) return false;
        ps.skipWs();
        return ps.p < ps.end && *ps.p == '[';
    }
    if (e.type != 2 || e.off > kMaxObjects) return false;
    const uint64_t m0 = misses_;
    ObjStm* os = objStm(uint32_t(e.off));
    uint32_t off = 0;
    if (misses_ != m0 || !os || !objStmOffset(*os, num, e.idx, off)) return false;
    Parser ps{os->data.data() + std::min(os->data.size(), os->first + off), os->data.data() + os->data.size(), parse_};
    ps.skipWs();
    return ps.p < ps.end && *ps.p == '[';
}

const Dict* Document::resourceDictOf(const Obj& o) {
    if (o.t == ObjType::Ref && opensArray(o.ref.num)) return nullptr;
    return dictOf(o);
}

const Dict* Document::dictOf(const Obj& o) {
    Obj r = resolve(o);
    if (r.t == ObjType::Dct) return r.d;
    if (r.t == ObjType::Strm) return r.s->dict;
    return nullptr;
}

const Stream* Document::internSynthetic(std::string_view dictText, std::string_view data) {
    uint64_t h = 1469598103934665603ull ^ 0x5ull;  // FNV-1a, apart from inline images by the seed and a separator
    auto mix = [&](std::string_view v) {
        for (unsigned char ch : v) {
            h ^= ch;
            h *= 1099511628211ull;
        }
        h ^= 0xff;
        h *= 1099511628211ull;
    };
    mix("synthetic");
    mix(dictText);
    mix(data);
    std::lock_guard<std::recursive_mutex> lk(mu_);
    for (auto [it, e] = inline_.equal_range(h); it != e; ++it) {
        const Interned& m = it->second;
        if (m.synthetic && m.dictLen == dictText.size() && m.s->len == data.size() &&
            std::equal(dictText.begin(), dictText.end(), m.dict) && std::equal(data.begin(), data.end(), m.s->data))
            return m.s;
    }
    auto* dcopy = static_cast<uint8_t*>(arena_.allocate(dictText.size() + 1, 1));
    memcpy(dcopy, dictText.data(), dictText.size());
    Parser ps{dcopy, dcopy + dictText.size(), &arena_};
    Obj o = ps.parse();
    if (o.t != ObjType::Dct) return nullptr;
    auto* bytes = static_cast<uint8_t*>(arena_.allocate(data.size() ? data.size() : 1, 1));
    if (!data.empty()) memcpy(bytes, data.data(), data.size());
    auto* st = new (arena_.allocate(sizeof(Stream), alignof(Stream))) Stream{o.d, bytes, data.size()};
    inline_.emplace(h, Interned{st, dcopy, dictText.size(), nullptr, true});
    return st;
}

const Stream* Document::withEntry(const Stream* s, std::string_view key, const Obj* value) {
    if (!s || !s->dict || !value) return s;
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto k = std::make_tuple(s, std::string(key), value);
    if (auto it = withEntry_.find(k); it != withEntry_.end()) return it->second;
    auto* kcopy = static_cast<char*>(arena_.allocate(key.size() ? key.size() : 1, 1));
    if (!key.empty()) memcpy(kcopy, key.data(), key.size());
    const std::string_view kv(kcopy, key.size());
    auto* d = new (arena_.allocate(sizeof(Dict), alignof(Dict))) Dict(&arena_);
    bool set = false;
    for (const auto& e : s->dict->v) {
        if (e.first == key) {
            if (!set) d->v.emplace_back(kv, *value);
            set = true;
        } else {
            d->v.push_back(e);
        }
    }
    if (!set) d->v.emplace_back(kv, *value);
    auto* st = new (arena_.allocate(sizeof(Stream), alignof(Stream))) Stream{d, s->data, s->len, s->num, s->gen};
    withEntry_.emplace(std::move(k), st);
    return st;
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
    const size_t dn = size_t(dictEnd - dictBeg);
    std::lock_guard<std::recursive_mutex> lk(mu_);
    for (auto [it, e] = inline_.equal_range(h); it != e; ++it) {
        const Interned& m = it->second;
        if (!m.synthetic && m.res == res && m.dictLen == dn && m.s->len == len &&
            (!dn || memcmp(m.dict, dictBeg, dn) == 0) && (!len || memcmp(m.s->data, data, len) == 0))
            return m.s;
    }
    static const std::pair<std::string_view, std::string_view> kKeys[] = {
        {"W", "Width"},   {"H", "Height"},      {"BPC", "BitsPerComponent"}, {"CS", "ColorSpace"},
        {"F", "Filter"},  {"DP", "DecodeParms"}, {"IM", "ImageMask"},        {"D", "Decode"},
        {"I", "Interpolate"}, {"L", "Length"}};
    auto* d = new (arena_.allocate(sizeof(Dict), alignof(Dict))) Dict(&arena_);
    // Parsed names and strings point into their input: parse a document-lifetime copy.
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
    inline_.emplace(h, Interned{s, dcopy, dn, res, false});
    return s;
}

// ---------------------------------------------------------------- encryption

struct Document::LockedParams {
    StandardSecurity::Params p;
};

bool Document::setupEncryption(const std::string& password, std::string& err) {
    if (trailer_.t != ObjType::Dct) return true;
    const Obj* eo = trailer_.d->get("Encrypt");
    if (!eo) return true;
    Obj e = resolve(*eo);
    if (e.t != ObjType::Dct) {
        noteRepair(Repair::Encryption, 0);
        return true;
    }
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
        prm.eff = d->get("EFF") ? method("EFF") : prm.stm;
        // The key length is the crypt filter's: AESV2 always 128 bits; for V2 its /Length in bits, or in bytes
        // as some writers put it (a value that times 8 lands in 40-128).
        if (prm.stm == StandardSecurity::AESV2 || prm.str == StandardSecurity::AESV2 || prm.eff == StandardSecurity::AESV2) {
            prm.lengthBits = 128;
        } else if (const Dict* cf = d->get("CF") ? dictOf(*d->get("CF")) : nullptr) {
            const Obj* sf = d->get(prm.stm != StandardSecurity::None ? "StmF" : prm.str != StandardSecurity::None ? "StrF" : "EFF");
            const std::string_view name = sf ? resolve(*sf).str() : std::string_view();
            const Dict* filt = cf->get(name) ? dictOf(*cf->get(name)) : nullptr;
            if (const Obj* l = filt ? filt->get("Length") : nullptr) {
                const int n = toInt(resolve(*l).num(0));
                if (n >= 5 && n <= 16) prm.lengthBits = 8 * n;
                else if (n >= 40 && n <= 128) prm.lengthBits = n;
            } else if (!d->get("Length")) {
                prm.lengthBits = 128;
            }
        }
    } else {
        prm.eff = prm.stm;
    }
    effMethod_ = uint8_t(prm.eff);
    prm.o = bytes("O");
    prm.u = bytes("U");
    prm.oe = bytes("OE");
    prm.ue = bytes("UE");
    prm.p = int32_t(toInt64(num("P", 0)));
    // Kept for writing the file again, as read now (before decryption applies to what is resolved), and
    // copied into the arena: objects parsed so far may point into object streams that are dropped below.
    // An object referred to from several places is copied once: a dictionary whose entries all refer to one
    // that does the same, level after level, must not multiply the copies.
    std::unordered_map<uint64_t, Obj> owned;
    std::function<Obj(const Obj&, int)> own = [&](const Obj& in, int depth) -> Obj {
        if (in.t == ObjType::Ref) {
            const uint64_t key = uint64_t(in.ref.num) << 32 | in.ref.gen;
            if (auto it = owned.find(key); it != owned.end()) return it->second;
            owned[key] = Obj();  // a cycle back to it gets null
            Obj r = own(resolve(in), depth);
            owned[key] = r;
            return r;
        }
        Obj v = in;
        auto copyOf = [&](std::string_view b) {
            char* p = static_cast<char*>(arena_.allocate(b.size() + 1, 1));
            std::memcpy(p, b.data(), b.size());
            p[b.size()] = 0;
            return std::string_view(p, b.size());
        };
        switch (v.t) {
        case ObjType::Name:
        case ObjType::Str:
        case ObjType::HexStr: {
            const std::string_view b = copyOf(v.str());
            v.sv.p = b.data();
            v.sv.n = decltype(v.sv.n)(b.size());
            return v;
        }
        case ObjType::Arr: {
            Array* a = new (arena_.allocate(sizeof(Array), alignof(Array))) Array(&arena_);
            if (depth < 4)
                for (const Obj& x : v.a->v) a->v.push_back(own(x, depth + 1));
            v.a = a;
            return v;
        }
        case ObjType::Dct: {
            Dict* nd = new (arena_.allocate(sizeof(Dict), alignof(Dict))) Dict(&arena_);
            if (depth < 4)
                for (const auto& [k, x] : v.d->v) nd->v.emplace_back(copyOf(k), own(x, depth + 1));
            v.d = nd;
            return v;
        }
        case ObjType::Strm:
            return Obj();
        default:
            return v;
        }
    };
    Obj idArr;
    if (const Obj* io = trailer_.d->get("ID")) {
        Obj ia = resolve(*io);
        if (ia.t == ObjType::Arr && !ia.a->v.empty()) prm.id0 = strBytes(resolve(ia.a->v[0]));
        if (ia.t == ObjType::Arr) idArr = own(ia, 0);
    }
    const Obj kept = own(*eo, 0);
    auto sec = StandardSecurity::open(prm, password);
    if (!sec && prm.v >= 4 && prm.stm == StandardSecurity::None && prm.str == StandardSecurity::None) {
        // Strings and streams left unencrypted (Identity), only the attached files locked: the document opens,
        // its attachments stay closed without the password (unlockAttachments).
        attachmentsLocked_ = true;
        lockedParams_ = std::make_unique<LockedParams>(LockedParams{prm});
        encryptNum_ = eo->t == ObjType::Ref ? eo->ref.num : 0;
        encryptDict_ = kept;
        encryptId_ = idArr;
        resetCaches();  // streams parsed so far lack their object numbers
        return true;
    }
    if (!sec) {
        err = "password required";
        return false;
    }
    security_ = std::move(sec);
    encryptNum_ = eo->t == ObjType::Ref ? eo->ref.num : 0;
    encryptDict_ = kept;
    encryptId_ = idArr;
    // Objects parsed while reading the cross-reference hold raw strings: parse them again.
    resetCaches();
    return true;
}

int32_t Document::permissions() const {
    return security_ && !security_->owner() ? security_->permissions() : -1;
}

Obj Document::encryptForWrite(const Obj& v, uint32_t num, uint16_t gen, bool encrypt) {
    if (!security_) return v;  // the encryption dictionary is never passed here: it is written as it is
    std::pmr::memory_resource* mr = &arena_;
    auto hex = [&](const std::vector<uint8_t>& bytes) {
        static constexpr char kHex[] = "0123456789abcdef";
        char* h = static_cast<char*>(mr->allocate(std::max<size_t>(bytes.size() * 2, 1), 1));
        for (size_t i = 0; i < bytes.size(); ++i) {
            h[2 * i] = kHex[bytes[i] >> 4];
            h[2 * i + 1] = kHex[bytes[i] & 15];
        }
        Obj o;
        o.t = ObjType::HexStr;
        o.sv.p = h;
        o.sv.n = uint32_t(bytes.size() * 2);
        return o;
    };
    std::function<Obj(const Obj&, int)> walk = [&](const Obj& o, int depth) -> Obj {
        if (depth > Parser::kMaxDepth) return Obj();
        switch (o.t) {
            case ObjType::Str:
            case ObjType::HexStr: {
                if (!encrypt) return o;
                const std::vector<uint8_t> plain = strBytes(o);
                std::vector<uint8_t> out;
                security_->encrypt(security_->stringMethod(), num, gen, plain.data(), plain.size(), out);
                return hex(out);
            }
            case ObjType::Arr: {
                auto* a = new (mr->allocate(sizeof(Array), alignof(Array))) Array(mr);
                a->v.reserve(o.a->v.size());
                for (const Obj& e : o.a->v) a->v.push_back(walk(e, depth + 1));
                Obj r;
                r.t = ObjType::Arr;
                r.a = a;
                return r;
            }
            case ObjType::Dct: {
                auto* d = new (mr->allocate(sizeof(Dict), alignof(Dict))) Dict(mr);
                d->v.reserve(o.d->v.size());
                for (const auto& [k, e] : o.d->v) d->v.emplace_back(k, walk(e, depth + 1));
                Obj r;
                r.t = ObjType::Dct;
                r.d = d;
                return r;
            }
            case ObjType::Strm: {
                const Stream* s = o.s;
                Obj dict;
                dict.t = ObjType::Dct;
                dict.d = s->dict;
                dict = walk(dict, depth + 1);
                // Streams the file leaves unencrypted: metadata when it says so, the Identity crypt filter.
                bool clear = false;
                if (const Obj* ty = s->dict->get("Type"))
                    clear = ty->isName("XRef") || (ty->isName("Metadata") && !security_->encryptMetadata());
                if (const Obj* fo = s->dict->get("Filter")) {
                    const Obj f = resolve(*fo);
                    const Obj first = f.t == ObjType::Arr && !f.a->v.empty() ? resolve(f.a->v[0]) : f;
                    if (first.isName("Crypt")) {
                        const Obj* dp = s->dict->get("DecodeParms");
                        Obj p = dp ? resolve(*dp) : Obj();
                        if (p.t == ObjType::Arr) p = p.a->v.empty() ? Obj() : resolve(p.a->v[0]);
                        const Obj* nm = p.t == ObjType::Dct ? p.d->get("Name") : nullptr;
                        clear = clear || !nm || nm->isName("Identity");
                    }
                }
                // The data as it is in the file when it is this object's already.
                if (encrypt && s->num == num && s->gen == gen) {
                    auto* ns = new (mr->allocate(sizeof(Stream), alignof(Stream))) Stream{dict.d, s->data, s->len, num, gen};
                    Obj r;
                    r.t = ObjType::Strm;
                    r.s = ns;
                    return r;
                }
                // attached files have their own method (/EFF)
                const auto m = isEmbeddedFile(s) ? StandardSecurity::Method(effMethod_) : security_->streamMethod();
                std::vector<uint8_t> plain;
                if (s->num != 0 && !clear)
                    security_->decrypt(m, s->num, s->gen, s->data, s->len, plain);
                else
                    plain.assign(s->data, s->data + s->len);
                std::vector<uint8_t> out;
                if (clear || !encrypt) out = std::move(plain);
                else security_->encrypt(m, num, gen, plain.data(), plain.size(), out);
                auto* data = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(out.size(), 1), 1));
                if (!out.empty()) std::memcpy(data, out.data(), out.size());
                const uint32_t sn = encrypt ? num : 0, sg = encrypt ? gen : 0;
                auto* ns = new (mr->allocate(sizeof(Stream), alignof(Stream))) Stream{dict.d, data, out.size(), sn, sg};
                Obj r;
                r.t = ObjType::Strm;
                r.s = ns;
                return r;
            }
            default:
                return o;
        }
    };
    return walk(v, 0);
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
            char* h = static_cast<char*>(parse_->allocate(out.size() * 2 + 1, 1));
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

bool Document::flateSource(const Stream* s, std::vector<uint8_t>& decrypted, const uint8_t*& data, size_t& len) {
    Obj filt = s->dict->get("Filter") ? resolve(*s->dict->get("Filter")) : Obj();
    Obj parms = s->dict->get("DecodeParms") ? resolve(*s->dict->get("DecodeParms")) : Obj();
    // ASCII filters before the Flate one: undone here (they make less than they read).
    std::vector<bool> hex;
    if (filt.t == ObjType::Arr) {
        const size_t n = filt.a->v.size();
        if (n == 0 || n > 4) return false;
        for (size_t i = 0; i + 1 < n; ++i) {
            const Obj f = resolve(filt.a->v[i]);
            if (f.isName("ASCIIHexDecode") || f.isName("AHx")) hex.push_back(true);
            else if (f.isName("ASCII85Decode") || f.isName("A85")) hex.push_back(false);
            else return false;
        }
        parms = parms.t == ObjType::Arr && parms.a->v.size() >= n ? resolve(parms.a->v[n - 1])
                : parms.t == ObjType::Arr                         ? Obj()
                                                                  : (n == 1 ? parms : Obj());
        filt = resolve(filt.a->v[n - 1]);
    }
    if (!filt.isName("FlateDecode") && !filt.isName("Fl")) return false;
    if (parms.t == ObjType::Dct)
        if (const Obj* o = parms.d->get("Predictor"))
            if (resolve(*o).num(1) > 1) return false;
    data = s->data;
    len = s->len;
    if (security_ && s->num != 0) {
        security_->decrypt(security_->streamMethod(), s->num, s->gen, s->data, s->len, decrypted);
        data = decrypted.data();
        len = decrypted.size();
    }
    for (bool h : hex) {
        std::vector<uint8_t> next;
        if (h) asciiHexDecode(data, len, next);
        else ascii85Decode(data, len, next);
        decrypted.swap(next);
        data = decrypted.data();
        len = decrypted.size();
    }
    return true;
}

bool Document::decodeRows(const Stream* s, size_t rowBytes, const std::function<bool(const uint8_t*)>& onRow,
                          size_t& rows, uint32_t fast, const CodedRows* coded) {
    rows = 0;
    if (rowBytes == 0) return false;
    Obj filt = s->dict->get("Filter") ? resolve(*s->dict->get("Filter")) : Obj();
    Obj parms = s->dict->get("DecodeParms") ? resolve(*s->dict->get("DecodeParms")) : Obj();
    // [FlateDecode] RunLengthDecode: the run-length data (inflated whole: it is far smaller than the image)
    // expanded a row at a time.
    {
        bool rl = filt.isName("RunLengthDecode") || filt.isName("RL"), inflate = false;
        if (filt.t == ObjType::Arr && filt.a->v.size() == 2) {
            const Obj a = resolve(filt.a->v[0]), b = resolve(filt.a->v[1]);
            const Obj p0 = parms.t == ObjType::Arr && !parms.a->v.empty() ? resolve(parms.a->v[0]) : Obj();
            const Obj* pr = p0.t == ObjType::Dct ? p0.d->get("Predictor") : nullptr;
            inflate = (a.isName("FlateDecode") || a.isName("Fl")) && (!pr || resolve(*pr).num(1) <= 1);
            rl = inflate && (b.isName("RunLengthDecode") || b.isName("RL"));
        }
        if (rl) {
            std::vector<uint8_t> dec, runs;
            const uint8_t* data = s->data;
            size_t len = s->len;
            if (security_ && s->num != 0) {
                security_->decrypt(security_->streamMethod(), s->num, s->gen, s->data, s->len, dec);
                data = dec.data();
                len = dec.size();
            }
            if (inflate) {
                flateDecode(data, len, runs);
                data = runs.data();
                len = runs.size();
            }
            std::vector<uint8_t> row(rowBytes);
            size_t fill = 0;
            auto put = [&](const uint8_t* src, uint8_t v, size_t k) {  // k bytes, copied from src or all v
                while (k) {
                    const size_t m = std::min(k, rowBytes - fill);
                    if (src) {
                        memcpy(row.data() + fill, src, m);
                        src += m;
                    } else {
                        memset(row.data() + fill, v, m);
                    }
                    fill += m;
                    k -= m;
                    if (fill == rowBytes) {
                        fill = 0;
                        ++rows;
                        if (!onRow(row.data())) return false;
                    }
                }
                return true;
            };
            for (size_t i = 0; i < len;) {
                const int c = data[i++];
                if (c == 128) break;
                if (c < 128) {
                    const size_t k = std::min<size_t>(size_t(c) + 1, len - i);
                    if (!put(data + i, 0, k)) break;
                    i += k;
                } else if (i < len) {
                    if (!put(nullptr, data[i++], size_t(257 - c))) break;
                }
            }
            return true;
        }
    }
    if (filt.t == ObjType::Arr) {
        if (filt.a->v.size() > 1) return false;
        filt = filt.a->v.empty() ? Obj() : resolve(filt.a->v[0]);
        parms = parms.t == ObjType::Arr && !parms.a->v.empty() ? resolve(parms.a->v[0]) : Obj();
    }
    const bool flate = filt.isName("FlateDecode") || filt.isName("Fl");
    if (filt.t != ObjType::Null && !flate) return false;
    PredictorParams pp;
    if (parms.t == ObjType::Dct) {
        auto num = [&](const char* k, double def) {
            const Obj* o = parms.d->get(k);
            return o ? resolve(*o).num(def) : def;
        };
        pp.predictor = toInt(num("Predictor", 1));
        pp.colors = toInt(num("Colors", 1));
        pp.bitsPerComponent = toInt(num("BitsPerComponent", 8));
        pp.columns = toInt(num("Columns", 1));
    }
    if (pp.predictor == 2) return false;
    if (pp.predictor >= 10 &&
        (size_t(pp.colors) * size_t(pp.bitsPerComponent) * size_t(pp.columns) + 7) / 8 != rowBytes)
        return false;
    std::vector<uint8_t> dec;  // decrypted (still compressed) data
    const uint8_t* data = s->data;
    size_t len = s->len;
    if (security_ && s->num != 0) {
        security_->decrypt(security_->streamMethod(), s->num, s->gen, s->data, s->len, dec);
        data = dec.data();
        len = dec.size();
    }
    if (!flate) {
        for (size_t off = 0; off + rowBytes <= len; off += rowBytes) {
            ++rows;
            if (!onRow(data + off)) break;
        }
        return true;
    }
    // Rows handed over as they are coded, for the reader's threads to undo.
    if (coded && pp.predictor >= 10 && pp.colors >= 1 && pp.colors <= 32) {
        const size_t bpp = std::max<size_t>(1, (size_t(pp.colors) * size_t(std::max(pp.bitsPerComponent, 1)) + 7) / 8);
        const size_t unit = rowBytes + 1;
        std::vector<uint8_t> buf(coded->count * unit), above(rowBytes, 0);
        auto hand = [&](size_t n) {
            rows += n;
            const bool more = coded->onRows(buf.data(), n, above.data(), bpp);
            memcpy(above.data(), buf.data() + (n - 1) * unit + 1, rowBytes);
            return more;
        };
        if (len >= kRowPipeMin && !ThreadLimit::alone()) {  // large: inflated on helper threads
            InflatePipe pipe(data, len, std::move(dec), true, source_.get(), (fast & kFastFlateBytes) != 0);
            for (bool more = true; more;) {
                const size_t n = pipe.read(buf.data(), buf.size()) / unit;  // a partial last row is dropped
                more = n == coded->count;
                if (n && !hand(n)) break;
            }
            return true;
        }
        size_t have = 0;
        bool more = true;
        flateChunks(data, len, size_t(1) << 18, [&](const uint8_t* p, size_t n) {
            while (n && more) {
                const size_t k = std::min(n, buf.size() - have);
                memcpy(buf.data() + have, p, k);
                have += k, p += k, n -= k;
                if (have == buf.size()) more = hand(coded->count), have = 0;
            }
            return more;
        });
        if (more && have >= unit) hand(have / unit);
        return true;
    }
    if (len < kRowPipeMin || ThreadLimit::alone()) {
        rows = flateRows(data, len, rowBytes, pp, onRow);
        return true;
    }
    // Large: inflated on a helper thread while the rows are used here.
    const bool png = pp.predictor >= 10;
    size_t bpp = 1;
    if (png) {
        if (pp.colors < 1 || pp.colors > 32) return true;
        bpp = std::max<size_t>(1, (size_t(pp.colors) * size_t(std::max(pp.bitsPerComponent, 1)) + 7) / 8);
    }
    const size_t unit = rowBytes + (png ? 1 : 0);
    InflatePipe pipe(data, len, std::move(dec), true, source_.get(), (fast & kFastFlateBytes) != 0);
    if (!png) {
        std::vector<uint8_t> cur(unit);
        while (pipe.read(cur.data(), unit) == unit) {
            ++rows;
            if (!onRow(cur.data())) break;
        }
        return true;
    }
    // Predicted rows are undone in batches of a few MB, on several threads where the rows allow it.
    const size_t batch = std::max<size_t>(16, (size_t(4) << 20) / unit);
    std::vector<uint8_t> buf(batch * unit), prev(rowBytes, 0);
    PngRows undo(rowBytes, bpp);
    for (bool more = true; more;) {
        const size_t got = pipe.read(buf.data(), buf.size()) / unit;  // a partial last row is dropped, as before
        more = got == batch;
        undo.run(buf.data(), got, prev.data());
        for (size_t r = 0; r < got; ++r) {
            ++rows;
            if (!onRow(buf.data() + r * unit + 1)) return true;
        }
    }
    return true;
}

bool Document::decode(const Stream* s, std::vector<uint8_t>& out, bool stopAtImageFilters, bool* damaged) {
    return decodeWith(s, out, stopAtImageFilters, damaged, security_.get(),
                      security_ ? int(security_->streamMethod()) : 0);
}

bool Document::unlockAttachments(const std::string& password) {
    if (!attachmentsLocked_) return true;
    if (!lockedParams_) return false;
    auto sec = StandardSecurity::open(lockedParams_->p, password);
    if (!sec) return false;
    // Strings and streams are Identity: nothing parsed so far reads differently.
    security_ = std::move(sec);
    attachmentsLocked_ = false;
    return true;
}

void Document::noteFileSpec(const Dict* d) {
    if (!d || (!security_ && !lockedParams_)) return;
    const Obj* ef = d->get("EF");
    if (!ef || ef->t != ObjType::Dct) return;
    std::lock_guard<std::mutex> lk(embeddedMu_);
    for (const auto& kv : ef->d->v)
        if (kv.second.t == ObjType::Ref) embeddedNums_.insert(kv.second.ref.num);
}

bool Document::isEmbeddedFile(const Stream* s) const {
    if (const Obj* ty = s->dict->get("Type"); ty && ty->isName("EmbeddedFile")) return true;
    if (s->num == 0) return false;
    std::lock_guard<std::mutex> lk(embeddedMu_);
    return embeddedNums_.count(s->num) != 0;
}

bool Document::decodeEmbedded(const Stream* s, std::vector<uint8_t>& out) {
    out.clear();
    if (attachmentsLocked_) return false;
    return decodeWith(s, out, false, nullptr, security_.get(), security_ ? int(effMethod_) : 0);
}

bool Document::decodeWith(const Stream* s, std::vector<uint8_t>& out, bool stopAtImageFilters, bool* damaged,
                          const StandardSecurity* sec, int method, size_t limit) {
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
    bool plain = !sec || s->num == 0;
    if (!plain) {
        const Obj* ty = s->dict->get("Type");
        if (ty && ty->isName("XRef")) plain = true;
        if (ty && ty->isName("Metadata") && !sec->encryptMetadata()) plain = true;
        if (!chain.empty() && chain.front().first == "Crypt") {  // per-stream crypt filter: Identity only
            const Dict* pd = chain.front().second;
            const Obj* nm = pd ? pd->get("Name") : nullptr;
            if (!nm || nm->isName("Identity")) plain = true;
        }
    }
    if (plain) cur.assign(s->data, s->data + s->len);
    else sec->decrypt(StandardSecurity::Method(method), s->num, s->gen, s->data, s->len, cur);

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
            bool bad = false;
            flateDecode(cur.data(), cur.size(), next, &bad, limit);
            if (bad) {
                noteRepair(Repair::StreamData, uint64_t(reinterpret_cast<uintptr_t>(s->data)));
                if (damaged) *damaged = true;
            }
            applyPredictor(next, predictor(pd));
        } else if (name == "BrotliDecode" || name == "Br") {
            bool bad = false;
            brotliDecode(cur.data(), cur.size(), next, &bad, limit);
            if (bad) {
                noteRepair(Repair::StreamData, uint64_t(reinterpret_cast<uintptr_t>(s->data)));
                if (damaged) *damaged = true;
            }
            applyPredictor(next, predictor(pd));
        } else if (name == "LZWDecode" || name == "LZW") {
            lzwDecode(cur.data(), cur.size(), next, toInt(num(pd, "EarlyChange", 1)), limit);
            applyPredictor(next, predictor(pd));
        } else if (name == "ASCIIHexDecode" || name == "AHx") {
            asciiHexDecode(cur.data(), cur.size(), next);
        } else if (name == "ASCII85Decode" || name == "A85") {
            ascii85Decode(cur.data(), cur.size(), next);
        } else if (name == "RunLengthDecode" || name == "RL") {
            runLengthDecode(cur.data(), cur.size(), next, limit);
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

struct Document::WalkState {
    struct Frame {
        Obj node;
        RefId res;
        uint8_t resKind;
        const Dict* resDict;  // eager mode
        double box[4];
        int rot;
        double crop[4];  // an inherited CropBox, when hasCrop
        bool hasCrop;
    };
    Obj root;
    std::vector<Frame> stack;
    std::vector<uint8_t> expanded;
    std::unordered_set<const Dict*> expandedDirect;
    // Nodes are parsed here, not cached: nothing outlives a node but references (released every few thousand).
    std::pmr::monotonic_buffer_resource scratch{size_t(1) << 20, systemPages()};
    size_t sinceRelease = 0;
};

void Document::loadPages() {
    index_.clear();
    eager_.clear();
    walk_.reset();
    countHint_ = 0;
    if (walkPool_) keptPools_.push_back(std::move(walkPool_));
    if (trailer_.t != ObjType::Dct) return;
    const Obj* rootRef = trailer_.d->get("Root");
    const Dict* root = rootRef ? dictOf(*rootRef) : nullptr;
    if (!root) return;
    loadOptionalContent(root);
    const Obj* pagesObj = root->get("Pages");
    if (!pagesObj) return;
    if (pagesObj->t != ObjType::Ref) {
        if (incomplete()) return;  // needs the whole file
        walkPagesEager(*pagesObj);
        return;
    }
    // A first part of the tree now (a few ms at most); the rest as pages are asked for.
    walk_ = std::make_unique<WalkState>();
    walk_->root = *pagesObj;
    walkPool_ = std::make_unique<std::pmr::monotonic_buffer_resource>(size_t(16) << 20, systemPages());
    walk_->expanded.assign(xref_.size(), 0);
    walk_->stack.push_back({*pagesObj, {0, 0}, 0, nullptr, {0, 0, 612, 792}, 0, {0, 0, 0, 0}, false});
    {
        std::pmr::memory_resource* saved = parse_;
        parse_ = &walk_->scratch;
        walking_ = true;
        Obj rootObj = scratchResolve(*pagesObj);
        if (rootObj.t == ObjType::Dct)
            if (const Obj* rc = rootObj.d->get("Count"); rc && rc->isNum() && rc->num() > 0 &&
                                                          rc->num() <= double(xref_.size()))
                countHint_ = size_t(rc->num());
        walking_ = false;
        parse_ = saved;
    }
    if (countHint_) index_.reserve(std::min<size_t>(countHint_, size_t(1) << 24));
    if (!incomplete()) walkTo(kOpenWalkPages);
}

size_t Document::pageCount() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (!eager_.empty()) return eager_.size();
    if (walk_ && countHint_ == 0) completePages();  // no /Count to go by
    if (walk_) return std::max(countHint_, index_.size());
    return index_.size();
}

void Document::reindexPages() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    jumped_.clear();
    pageOfRef_.clear();
    pageOfDict_.clear();
    pageMapBuilt_ = false;
    loadPages();
    walkTo(SIZE_MAX);
}

void Document::completePages() {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    walkTo(SIZE_MAX);
}

const Dict* Document::catalog() {
    const Obj* r = trailer_.t == ObjType::Dct ? trailer_.d->get("Root") : nullptr;
    return r ? dictOf(*r) : nullptr;
}

int Document::pageIndex(const Obj& target) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    if (incomplete()) return -1;
    completePages();
    const size_t n = pageCount();
    if (target.isNum()) {
        const double v = target.num();
        return v >= 0 && v < double(n) && v == double(int64_t(v)) ? int(v) : -1;
    }
    if (!pageMapBuilt_) {
        pageMapBuilt_ = true;
        if (!eager_.empty()) {
            for (size_t i = eager_.size(); i-- > 0;)
                if (eager_[i].dict) pageOfDict_[eager_[i].dict] = int(i);
        } else {
            for (size_t i = index_.size(); i-- > 0;) pageOfRef_[index_[i].page.num] = int(i);
        }
    }
    if (target.t == ObjType::Ref && eager_.empty()) {
        auto it = pageOfRef_.find(target.ref.num);
        return it == pageOfRef_.end() ? -1 : it->second;
    }
    const Dict* d = target.t == ObjType::Ref || target.t == ObjType::Dct ? dictOf(target) : nullptr;
    if (!d) return -1;
    if (!eager_.empty()) {
        auto it = pageOfDict_.find(d);
        return it == pageOfDict_.end() ? -1 : it->second;
    }
    return -1;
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
    std::vector<std::pair<uint32_t, bool>> states;
    for (int intent = 0; intent < 3; ++intent) {
        ocAuto_[intent].clear();
        states.clear();
        autoStates(d, intent, states);
        for (const auto& [num, on] : states) ocAuto_[intent][num] = on;
    }
}

bool Document::ocgHidden(uint32_t num, int intent) const {
    if (intent >= 0 && intent < 3) {
        auto it = ocAuto_[intent].find(num);
        if (it != ocAuto_[intent].end()) return !it->second;
    }
    return ocgHiddenByDefault(num);
}

void Document::autoStates(const Dict* config, int intent, std::vector<std::pair<uint32_t, bool>>& out) {
    // Usage categories evaluated: the event names, their usage sub-dictionaries and state keys.
    static constexpr std::string_view kCategory[3] = {"View", "Print", "Export"};
    static constexpr std::string_view kStateKey[3] = {"ViewState", "PrintState", "ExportState"};
    constexpr size_t kMaxEntries = 1 << 16;
    if (!config || intent < 0 || intent > 2) return;
    const Obj* as = config->get("AS");
    const Obj av = as ? resolve(*as) : Obj();
    if (av.t != ObjType::Arr) return;
    size_t budget = kMaxEntries;
    for (const Obj& e : av.a->v) {
        if (budget == 0) break;
        --budget;
        const Dict* u = dictOf(e);
        if (!u) continue;
        const Obj* ev = u->get("Event");
        if (!ev || !resolve(*ev).isName(kCategory[intent])) continue;
        bool cats[3] = {false, false, false};
        auto addCategory = [&](const Obj& n) {
            for (int k = 0; k < 3; ++k)
                if (n.isName(kCategory[k])) cats[k] = true;
        };
        if (const Obj* ca = u->get("Category")) {
            const Obj cv = resolve(*ca);
            if (cv.t == ObjType::Arr) {
                for (const Obj& n : cv.a->v) addCategory(resolve(n));
            } else {
                addCategory(cv);
            }
        }
        if (!cats[0] && !cats[1] && !cats[2]) continue;
        auto apply = [&](const Obj& ref) {
            if (ref.t != ObjType::Ref || budget == 0) return;
            --budget;
            const Dict* g = dictOf(ref);
            const Obj* uo = g ? g->get("Usage") : nullptr;
            const Dict* usage = uo ? dictOf(*uo) : nullptr;
            if (!usage) return;
            bool anyOn = false, anyOff = false;
            for (int k = 0; k < 3; ++k) {
                if (!cats[k]) continue;
                const Obj* so = usage->get(kCategory[k]);
                const Dict* sub = so ? dictOf(*so) : nullptr;
                const Obj* st = sub ? sub->get(kStateKey[k]) : nullptr;
                if (!st) continue;
                const Obj sv = resolve(*st);
                if (sv.isName("OFF")) anyOff = true;
                else if (sv.isName("ON")) anyOn = true;
            }
            if (anyOff) out.emplace_back(ref.ref.num, false);
            else if (anyOn) out.emplace_back(ref.ref.num, true);
        };
        if (const Obj* go = u->get("OCGs")) {
            const Obj gv = resolve(*go);
            if (gv.t == ObjType::Arr) {
                for (const Obj& r : gv.a->v) apply(r);
            } else {
                apply(*go);
            }
        }
    }
}

// A reference resolved without caching: loaded objects go to the current parse resource (the page-walk scratch).
// Objects already cached are returned from the cache.
Obj Document::scratchResolve(const Obj& o) {
    Obj cur = o;
    for (int i = 0; i < 16 && cur.t == ObjType::Ref; ++i) {
        const uint32_t n = cur.ref.num;
        if (n < cached_.size() && cached_[n] == 1) {
            cur = cacheSlot(n);
            continue;
        }
        if (n < cached_.size() && cached_[n] == 2) return Obj();
        cur = loadObject(n);
    }
    return cur.t == ObjType::Ref ? Obj() : cur;
}

Page Document::page(size_t i) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    const PageEntry* ep = eager_.empty() ? entryFor(i) : nullptr;
    if (!eager_.empty()) return i < eager_.size() ? eager_[i] : Page();
    Page pg;
    if (!ep) return pg;
    const PageEntry& e = *ep;
    Obj r;
    r.t = ObjType::Ref;
    r.ref = e.page;
    pg.dict = dictOf(r);
    if (e.resKind == 1) {
        r.ref = e.res;
        pg.resources = dictOf(r);
    } else if (e.resKind == 2) {
        r.ref = e.res;
        if (const Dict* holder = dictOf(r))
            if (const Obj* ro = holder->get("Resources")) pg.resources = dictOf(*ro);
    }
    memcpy(pg.box, e.box, sizeof(e.box));
    pg.rotate = e.rotate;
    return pg;
}

bool Document::pageBox(size_t i, double box[4], int& rotate) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    const PageEntry* e = eager_.empty() ? entryFor(i) : nullptr;
    if (!eager_.empty()) {
        if (i >= eager_.size()) return false;
        memcpy(box, eager_[i].box, sizeof(eager_[i].box));
        rotate = eager_[i].rotate;
        return true;
    }
    if (!e) return false;
    memcpy(box, e->box, sizeof(e->box));
    rotate = e->rotate;
    return true;
}

const Document::PageEntry* Document::entryFor(size_t i) {
    if (i < index_.size()) return &index_[i];
    if (!walk_) return nullptr;
    if (incomplete()) {
        auto it = jumped_.find(i);
        if (it != jumped_.end()) return &it->second;
        if (i >= countHint_) return nullptr;
        const uint64_t m0 = misses_;
        PageEntry e;
        const bool found = jumpTo(i, e);
        walk_->scratch.release();
        walk_->sinceRelease = 0;
        if (misses_ != m0) return nullptr;  // what the page inherits may be among what is missing
        if (!found) {
            wantAll();
            return nullptr;
        }
        if (jumped_.size() >= 4096) jumped_.clear();
        return &(jumped_[i] = e);
    }
    // Very large trees only (a million pages): a page far ahead of the walk is found by the nodes' counts, so
    // that opening at it does not index every page before it. The walk still indexes them when asked to, and
    // its entries are used from then on.
    constexpr size_t kJumpMinPages = 50000, kJumpGap = 10000;
    if (countHint_ >= kJumpMinPages && i < countHint_ && i - index_.size() >= kJumpGap) {
        auto it = jumped_.find(i);
        if (it != jumped_.end()) return &it->second;
        PageEntry e;
        const bool found = jumpTo(i, e);
        walk_->scratch.release();  // entries hold references only
        walk_->sinceRelease = 0;
        if (found) {
            if (jumped_.size() >= 256) jumped_.clear();
            return &(jumped_[i] = e);
        }
    }
    walkTo(i + 1);
    return eager_.empty() && i < index_.size() ? &index_[i] : nullptr;
}

// Down from the root to page i by the kids' /Count, with what pages inherit (as walkRun reads it). Every node on
// the way must be indirect, and its kids' counts must add up to its own; otherwise false (the walk is used).
bool Document::jumpTo(size_t i, PageEntry& out) {
    std::pmr::memory_resource* saved = parse_;
    parse_ = &walk_->scratch;
    walking_ = true;
    struct Restore {
        Document& d;
        std::pmr::memory_resource* saved;
        ~Restore() {
            d.walking_ = false;
            d.parse_ = saved;
        }
    } restore{*this, saved};
    Obj node = walk_->root;
    RefId res{0, 0};
    uint8_t resKind = 0;
    double m[4] = {0, 0, 612, 792}, crop[4] = {0, 0, 0, 0};
    bool hasCrop = false;
    int rot = 0;
    size_t skip = i;
    std::vector<uint32_t> path;
    // Balanced trees are a few levels deep; a degenerate one (a chain of nodes) is left to the walk.
    for (int depth = 0; depth < 64; ++depth) {
        if (node.t != ObjType::Ref || std::find(path.begin(), path.end(), node.ref.num) != path.end()) return false;
        const RefId self = node.ref;
        path.push_back(self.num);
        const Obj no = scratchResolve(node);
        const Dict* d = no.t == ObjType::Dct ? no.d : nullptr;
        if (!d) return false;
        if (const Obj* r = d->get("Resources")) {
            const Obj rv = r->t == ObjType::Ref ? scratchResolve(*r) : *r;
            if (rv.t == ObjType::Dct) {
                if (r->t == ObjType::Ref) {
                    res = r->ref;
                    resKind = 1;
                } else {
                    res = self;
                    resKind = 2;
                }
            }
        }
        // A box that is not four numbers with an area is ignored, and noted.
        auto readBox = [&](const char* key, double* outBox) {
            if (!d->get(key)) return;
            const Obj a = scratchResolve(*d->get(key));
            bool ok = a.t == ObjType::Arr && a.a->v.size() >= 4;
            double b[4];
            for (int k = 0; ok && k < 4; ++k) {
                const Obj& v = a.a->v[size_t(k)];
                const Obj n = v.t == ObjType::Ref ? scratchResolve(v) : v;
                ok = n.isNum();
                b[k] = n.num();
            }
            if (!ok || !usableBox(b, outBox)) noteRepair(Repair::PageBox, self.num);
        };
        readBox("MediaBox", m);
        if (d->get("CropBox")) {  // inherited like MediaBox
            double c[4];
            memcpy(c, crop, sizeof(c));
            readBox("CropBox", c);
            hasCrop = hasCrop || memcmp(c, crop, sizeof(c)) != 0;
            memcpy(crop, c, sizeof(c));
        }
        if (d->get("Rotate")) rot = toInt(scratchResolve(*d->get("Rotate")).num());
        const Obj* kids = d->get("Kids");
        const Obj k = kids ? scratchResolve(*kids) : Obj();
        const Obj* type = d->get("Type");
        const bool typedPage = type && type->isName("Page");
        if (k.t == ObjType::Arr && !typedPage) {
            size_t total = 0, nextSkip = 0;
            Obj next;
            bool found = false;
            for (const Obj& kid : k.a->v) {
                if (kid.t != ObjType::Ref) return false;
                const Obj ko = scratchResolve(kid);
                const Dict* kd = ko.t == ObjType::Dct ? ko.d : nullptr;
                if (!kd) return false;
                const Obj* kt = kd->get("Type");
                size_t count = 1;
                if (kd->get("Kids") && !(kt && kt->isName("Page"))) {
                    const Obj* c = kd->get("Count");
                    const Obj cv = c ? scratchResolve(*c) : Obj();
                    if (!cv.isNum() || !(cv.num() >= 0 && cv.num() <= 1e9)) return false;
                    count = size_t(cv.num());
                } else if (kt && kt->isName("Pages")) {
                    return false;
                }
                if (!found && skip < total + count) {
                    next = kid;
                    nextSkip = skip - total;
                    found = true;
                    // A partial file: the kids after it are not read and the counts are not checked.
                    if (incomplete()) break;
                }
                total += count;
            }
            const Obj* c = d->get("Count");
            const Obj cv = c ? scratchResolve(*c) : Obj();
            if (!found || (!incomplete() && (!cv.isNum() || cv.num() != double(total)))) return false;
            node = next;
            skip = nextSkip;
            continue;
        }
        const bool isPage = typedPage || (!kids && !type) || (type && !type->isName("Pages") && k.t != ObjType::Arr);
        if (!isPage || skip != 0) return false;
        double box[4];
        memcpy(box, hasCrop ? crop : m, sizeof(m));
        if (!cropToMedia(box, m)) noteRepair(Repair::PageBox, self.num);
        out.page = self;
        out.res = res;
        out.resKind = resKind;
        out.rotate = rot;
        memcpy(out.box, box, sizeof(box));
        return true;
    }
    return false;
}

// Iterative depth-first walk in document order. Trees may be arbitrarily deep (a degenerate tree of a million
// levels is valid), so there is no depth limit and no recursion. Each intermediate node is expanded at most once,
// which breaks cycles and ignores subtrees shared between parents; a leaf listed twice stays two pages.
//
// Lazy mode records references only: nodes are parsed into a scratch arena that is released as the walk goes,
// and object streams that no cached object needs are dropped at the end, so the walk does not keep the tree in
// memory. It needs every node to be an indirect object; it returns false otherwise, and the eager mode (pages
// hold resolved dictionaries) is used instead.
void Document::walkPagesEager(const Obj& root) {
    WalkState w;
    w.expanded.assign(xref_.size(), 0);
    w.stack.push_back({root, {0, 0}, 0, nullptr, {0, 0, 612, 792}, 0, {0, 0, 0, 0}, false});
    walkRun(w, false, SIZE_MAX);
}

bool Document::walkTo(size_t until) {
    if (!walk_ || incomplete()) return true;  // a partial file is not walked: pages are found by /Count
    std::pmr::memory_resource* saved = parse_;
    parse_ = &walk_->scratch;
    walking_ = true;
    const bool ok = walkRun(*walk_, true, until);
    walking_ = false;
    parse_ = saved;
    if (!ok) {  // a direct node: index the whole tree by its dictionaries instead
        const Obj root = walk_->root;
        index_.clear();
        keptPools_.push_back(std::move(walkPool_));  // the eager walk reuses what was decoded
        walk_.reset();
        countHint_ = 0;
        walkPagesEager(root);
        return false;
    }
    if (walk_->stack.empty()) {
        if (countHint_ && countHint_ != index_.size()) noteRepair(Repair::PageTree, kNoObject);
        walkFinish();
    }
    return true;
}

void Document::walkFinish() {
    walk_.reset();
    countHint_ = 0;
    // Object streams read only for the walk are dropped; one is decoded again if a page needs it.
    bool poolInUse = false;
    for (auto& os : objstms_) {
        if (!os || !os->walkPool) continue;
        if (os->pinned) poolInUse = true;
        else os.reset();
    }
    if (poolInUse) keptPools_.push_back(std::move(walkPool_));  // cached objects point into it
    walkPool_.reset();
    index_.shrink_to_fit();
}

bool Document::walkRun(WalkState& w, bool lazy, size_t until) {
    auto& stack = w.stack;
    while (!stack.empty() && (!lazy || index_.size() < until)) {
        WalkState::Frame f = std::move(stack.back());
        stack.pop_back();
        if (lazy && f.node.t != ObjType::Ref) return false;
        const RefId self = f.node.t == ObjType::Ref ? f.node.ref : RefId{0, 0};
        Obj nodeObj = lazy ? scratchResolve(f.node) : resolve(f.node);
        const Dict* d = nodeObj.t == ObjType::Dct ? nodeObj.d : nodeObj.t == ObjType::Strm ? nodeObj.s->dict : nullptr;
        if (!d) {
            noteRepair(Repair::PageTree, self.num);
            continue;
        }
        auto get = [&](const Dict* dd, const char* key) { return lazy ? scratchResolve(*dd->get(key)) : resolve(*dd->get(key)); };
        RefId res = f.res;
        uint8_t resKind = f.resKind;
        const Dict* resDict = f.resDict;
        if (const Obj* r = d->get("Resources")) {
            if (lazy) {
                Obj rv = r->t == ObjType::Ref ? scratchResolve(*r) : *r;
                if (rv.t == ObjType::Dct) {
                    if (r->t == ObjType::Ref) {
                        res = r->ref;
                        resKind = 1;
                    } else {
                        res = self;
                        resKind = 2;
                    }
                }
            } else if (const Dict* rd = dictOf(*r)) {
                resDict = rd;
            }
        }
        double m[4] = {f.box[0], f.box[1], f.box[2], f.box[3]};
        // A box that is not four numbers with an area is ignored, and noted.
        const uint64_t boxKey = self.num ? self.num : uint64_t(reinterpret_cast<uintptr_t>(d));
        auto readBox = [&](const char* key, double* outBox) {
            if (!d->get(key)) return;
            Obj a = get(d, key);
            bool ok = a.t == ObjType::Arr && a.a->v.size() >= 4;
            double b[4];
            for (int i = 0; ok && i < 4; ++i) {
                const Obj& v = a.a->v[size_t(i)];
                const Obj n = v.t == ObjType::Ref ? (lazy ? scratchResolve(v) : resolve(v)) : v;
                ok = n.isNum();
                b[i] = n.num();
            }
            if (!ok || !usableBox(b, outBox)) noteRepair(Repair::PageBox, boxKey);
        };
        readBox("MediaBox", m);
        // CropBox is inherited like MediaBox (ISO 32000-1 table 30).
        double crop[4] = {f.crop[0], f.crop[1], f.crop[2], f.crop[3]};
        bool hasCrop = f.hasCrop;
        if (d->get("CropBox")) {
            double c[4];
            memcpy(c, crop, sizeof(c));
            readBox("CropBox", c);
            hasCrop = hasCrop || memcmp(c, crop, sizeof(c)) != 0;  // unchanged: unusable, noted
            memcpy(crop, c, sizeof(c));
        }
        int rot = f.rot;
        if (d->get("Rotate")) rot = toInt(get(d, "Rotate").num());
        const Obj* kids = d->get("Kids");
        Obj k = kids ? get(d, "Kids") : Obj();
        const Obj* type = d->get("Type");
        const bool typedPage = type && type->isName("Page");
        if (k.t == ObjType::Arr && !typedPage) {
            if (f.node.t == ObjType::Ref) {
                if (self.num >= w.expanded.size() || w.expanded[self.num]) {
                    noteRepair(Repair::PageTree, self.num);
                    continue;
                }
                w.expanded[self.num] = 1;
            } else if (!w.expandedDirect.insert(d).second) {
                noteRepair(Repair::PageTree, uint64_t(reinterpret_cast<uintptr_t>(d)));
                continue;
            }
            const auto& v = k.a->v;
            for (size_t i = v.size(); i-- > 0;)
                stack.push_back({v[i], res, resKind, resDict, {m[0], m[1], m[2], m[3]}, rot,
                                 {crop[0], crop[1], crop[2], crop[3]}, hasCrop});
        } else {
            const bool isPage =
                typedPage || (!kids && !type) || (type && !type->isName("Pages") && k.t != ObjType::Arr);
            if (isPage) {
                double box[4];
                memcpy(box, hasCrop ? crop : m, sizeof(m));
                if (!cropToMedia(box, m)) noteRepair(Repair::PageBox, boxKey);
                if (lazy) {
                    PageEntry e;
                    e.page = self;
                    e.res = res;
                    e.resKind = resKind;
                    e.rotate = rot;
                    memcpy(e.box, box, sizeof(box));
                    index_.push_back(e);
                } else {
                    Page pg;
                    pg.dict = d;
                    pg.resources = resDict;
                    memcpy(pg.box, box, sizeof(box));
                    pg.rotate = rot;
                    eager_.push_back(pg);
                }
            }
        }
        if (lazy && ++w.sinceRelease >= 4096) {
            w.scratch.release();
            w.sinceRelease = 0;
        }
    }
    return true;
}

double Document::version() {
    double v = 0;
    const uint8_t* d = source_->data();
    const size_t n = std::min<size_t>(source_->size(), 1024);
    for (size_t i = 0; i + 8 <= n; ++i) {
        if (memcmp(d + i, "%PDF-", 5) != 0) continue;
        if (d[i + 5] >= '1' && d[i + 5] <= '9' && d[i + 6] == '.' && d[i + 7] >= '0' && d[i + 7] <= '9')
            v = (d[i + 5] - '0') + (d[i + 7] - '0') / 10.0;
        break;
    }
    const Obj* r = trailer_.t == ObjType::Dct ? trailer_.d->get("Root") : nullptr;
    if (const Dict* root = r ? dictOf(*r) : nullptr) {
        if (const Obj* ver = root->get("Version")) {
            const Obj nv = resolve(*ver);
            if (nv.t == ObjType::Name) {
                const std::string_view sv = nv.str();
                if (sv.size() == 3 && sv[0] >= '1' && sv[0] <= '9' && sv[1] == '.' && sv[2] >= '0' && sv[2] <= '9')
                    v = std::max(v, (sv[0] - '0') + (sv[2] - '0') / 10.0);
            }
        }
    }
    return v;
}

}  // namespace leyenda
