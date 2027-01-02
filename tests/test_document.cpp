// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <string>
#include <vector>

#include "check.h"
#include "fixtures/generated.inc"
#include "pdf_builder.h"
#include "syntax/document.h"
#include "syntax/filters.h"
#include "syntax/lexer.h"

using namespace leyenda;
using leyenda::test::PdfBuilder;
using leyenda::test::streamObj;
using leyenda::test::zlibCompress;

namespace {

// Keeps its own copy of the bytes, so documents can be opened from temporaries.
class OwnedBytes final : public ByteSource {
public:
    explicit OwnedBytes(std::string s) : s_(std::move(s)) {}
    const uint8_t* data() const override { return reinterpret_cast<const uint8_t*>(s_.data()); }
    size_t size() const override { return s_.size(); }

private:
    std::string s_;
};

std::unique_ptr<Document> openStr(const std::string& s, std::string& err, const std::string& pw = "") {
    return Document::open(std::make_unique<OwnedBytes>(s), err, pw);
}

std::string decodeStr(Document& d, const Obj& o) {
    Obj r = d.resolve(o);
    if (r.t != ObjType::Strm) return "<not a stream>";
    std::vector<uint8_t> out;
    if (!d.decode(r.s, out)) return "<decode failed>";
    return std::string(out.begin(), out.end());
}

std::string text(const Obj& o) {
    std::string out;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), out);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), out);
    return out;
}

Obj refTo(uint32_t num, uint32_t gen) {
    Obj r;
    r.t = ObjType::Ref;
    r.ref = {num, gen};
    return r;
}

PdfBuilder twoPageDoc() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 300 400] /Rotate 90 /Resources 6 0 R >>");
    b.add("<< /Type /Page /Parent 2 0 R /Contents 5 0 R >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /CropBox [10 10 90 90] /Rotate 0 >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress("0 0 m 10 10 l S")));
    b.add("<< /ProcSet [/PDF] >>");
    return b;
}

}  // namespace

TEST_CASE("document: classic xref, page tree inheritance") {
    std::string err;
    auto d = openStr(twoPageDoc().build(), err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK(!d->repaired());
    CHECK(!d->encrypted());
    CHECK_EQ(d->pageCount(), 2u);
    const Page p0 = d->page(0);
    CHECK_EQ(p0.box[2], 300.0);
    CHECK_EQ(p0.rotate, 90);
    CHECK(p0.resources != nullptr);
    const Page p1 = d->page(1);
    CHECK_EQ(p1.box[0], 10.0);
    CHECK_EQ(p1.box[3], 90.0);
    CHECK_EQ(p1.rotate, 0);
    CHECK(decodeStr(*d, *p0.dict->get("Contents")) == "0 0 m 10 10 l S");
}

TEST_CASE("document: object streams and cross-reference streams") {
    std::string err;
    auto d = openStr(twoPageDoc().buildCompressed(), err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK(!d->repaired());
    CHECK_EQ(d->pageCount(), 2u);
    CHECK(decodeStr(*d, *d->page(0).dict->get("Contents")) == "0 0 m 10 10 l S");
}

TEST_CASE("document: object streams with long objects and long white space read as they are") {
    // Inflated as far as needed: a long object before others, white space after an object, and a last object
    // longer than the first stretch inflated.
    PdfBuilder b = twoPageDoc();
    const size_t big = size_t(3) << 20;
    const uint32_t a = uint32_t(b.objects.size() + 1);
    b.objects.push_back("<< /A (" + std::string(big, 'a') + ") >>");
    b.objects.push_back("<< /B 2 >>" + std::string(big, ' '));
    b.objects.push_back("(" + std::string(big, 'c') + ")");
    std::string err;
    auto d = openStr(b.buildCompressed(), err);
    CHECK(d != nullptr);
    if (!d) return;
    const Obj oa = d->resolveRef({a, 0});  // its string points into what was inflated first
    CHECK(oa.t == ObjType::Dct && oa.d->get("A") && oa.d->get("A")->str().size() == big);
    const Obj oc = d->resolveRef({a + 2, 0});
    CHECK(oc.t == ObjType::Str);
    CHECK_EQ(oc.str().size(), big);
    CHECK_EQ(oc.str()[big - 1], 'c');
    const Obj ob = d->resolveRef({a + 1, 0});
    CHECK(ob.t == ObjType::Dct && ob.d->get("B") && ob.d->get("B")->num() == 2);
    const std::string_view sa = oa.d->get("A")->str();  // still readable after the stream was inflated further
    CHECK(sa.size() == big && sa.front() == 'a' && sa.back() == 'a');
    CHECK_EQ(d->repairCount(Repair::ObjectStream), 0u);
    CHECK_EQ(d->pageCount(), 2u);
}

TEST_CASE("document: a long object in an object stream is read up to a fixed length") {
    PdfBuilder b = twoPageDoc();
    const size_t n = size_t(3) << 20;  // 6 MB: under the limit, read whole
    std::string arr = "[";
    for (size_t k = 0; k < n; ++k) arr += "1 ";
    arr += "]";
    const size_t over = kMaxStreamObject + (size_t(4) << 20);
    const uint32_t a = uint32_t(b.objects.size() + 1);
    b.objects.push_back(arr);
    b.objects.push_back("(" + std::string(over, 'c') + ")");
    b.objects.push_back("<< /B 2 >>");
    const std::string pdf = b.buildCompressed();
    std::string err;
    auto d = openStr(pdf, err);
    CHECK(d != nullptr);
    if (!d) return;
    const Obj oa = d->resolveRef({a, 0});
    CHECK(oa.t == ObjType::Arr);
    CHECK_EQ(oa.a->v.size(), n);
    CHECK_EQ(d->repairCount(Repair::ObjectStream), 0u);
    const Obj oc = d->resolveRef({a + 1, 0});  // over the limit: kept as far as read, and counted
    CHECK(oc.t == ObjType::Str);
    CHECK(oc.str().size() < kMaxStreamObject);
    CHECK(oc.str().size() > kMaxStreamObject - 64);
    CHECK(d->repairCount(Repair::ObjectStream) > 0u);
    // The same, whatever was inflated first: here the object after it is read before it.
    auto e = openStr(pdf, err);
    CHECK(e != nullptr);
    if (!e) return;
    const Obj eb = e->resolveRef({a + 2, 0});
    CHECK(eb.t == ObjType::Dct && eb.d->get("B") && eb.d->get("B")->num() == 2);
    const Obj ec = e->resolveRef({a + 1, 0});
    CHECK(ec.t == ObjType::Str);
    CHECK_EQ(ec.str().size(), oc.str().size());
}

TEST_CASE("document: a resource that opens an array is no dictionary") {
    PdfBuilder b = twoPageDoc();
    const uint32_t a = uint32_t(b.objects.size() + 1);
    b.objects.push_back("[ << /CA 0.5 >> << /CA 0.5 >> ]");
    b.objects.push_back("<< /CA 0.5 >>");
    for (const std::string& pdf : {b.build(), b.buildCompressed()}) {
        std::string err;
        auto d = openStr(pdf, err);
        CHECK(d != nullptr);
        if (!d) return;
        Obj ra, rd;
        ra.t = rd.t = ObjType::Ref;
        ra.ref = {a, 0};
        rd.ref = {a + 1, 0};
        CHECK(d->resourceDictOf(ra) == nullptr);
        CHECK(d->resourceDictOf(rd) != nullptr);
        CHECK(d->resolveRef({a, 0}).t == ObjType::Arr);  // still parsed when reached another way
        CHECK(d->resourceDictOf(ra) == nullptr);
    }
}

TEST_CASE("document: incremental update overrides older objects") {
    PdfBuilder b = twoPageDoc();
    std::string base = b.build();
    size_t prevXref = std::stoul(base.substr(base.rfind("startxref") + 10));
    size_t off = base.size();
    std::string upd = "6 0 obj\n<< /Updated true >>\nendobj\n";
    size_t x = base.size() + upd.size();
    char line[32];
    std::snprintf(line, sizeof line, "%010zu 00000 n \n", off);
    upd += "xref\n6 1\n" + std::string(line) + "trailer\n<< /Size 7 /Root 1 0 R /Prev " + std::to_string(prevXref) +
           " >>\nstartxref\n" + std::to_string(x) + "\n%%EOF\n";
    std::string err;
    auto d = openStr(base + upd, err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK(d->page(0).resources->get("Updated") != nullptr);
}

TEST_CASE("document: edits replace and add objects over the file") {
    std::string err;
    auto d = openStr(twoPageDoc().build(), err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK(d->unsavedObjects().empty());
    CHECK_EQ(d->objectGeneration(5), 0);
    CHECK_EQ(d->nextSize(), 7u);
    RefId page0;
    CHECK(d->pageRef(0, page0));
    CHECK_EQ(page0.num, 3u);
    {
        auto lk = d->editLock();
        // A new uncompressed content stream for page 1, and the page's dictionary pointing at it.
        const uint32_t n = d->newObjectNumber();
        CHECK_EQ(n, 7u);
        static const char kData[] = "1 0 0 RG 0 0 m 50 50 l S";
        auto* sd = new (d->arena()->allocate(sizeof(Dict), alignof(Dict))) Dict(d->arena());
        auto* st = new (d->arena()->allocate(sizeof(Stream), alignof(Stream)))
            Stream{sd, reinterpret_cast<const uint8_t*>(kData), sizeof kData - 1};
        Obj so;
        so.t = ObjType::Strm;
        so.s = st;
        d->setObject(n, so);
        const Dict* old = d->dictOf(refTo(3, 0));
        auto* pd = new (d->arena()->allocate(sizeof(Dict), alignof(Dict))) Dict(d->arena());
        for (const auto& kv : old->v)
            if (kv.first != "Contents") pd->v.push_back(kv);
        pd->v.emplace_back("Contents", refTo(n, 0));
        Obj po;
        po.t = ObjType::Dct;
        po.d = pd;
        d->setObject(3, po);
    }
    CHECK(decodeStr(*d, *d->page(0).dict->get("Contents")) == "1 0 0 RG 0 0 m 50 50 l S");
    CHECK(d->page(0).resources != nullptr);  // inherited attributes still apply
    CHECK(decodeStr(*d, refTo(5, 0)) == "0 0 m 10 10 l S");  // the old stream is still there
    const std::vector<uint32_t> unsaved = d->unsavedObjects();
    CHECK(unsaved == std::vector<uint32_t>({3, 7}));
    CHECK_EQ(d->nextSize(), 8u);
    CHECK_EQ(d->newObjectNumber(), 8u);
    d->markSaved();
    CHECK(d->unsavedObjects().empty());
    CHECK_EQ(d->repairCount(Repair::ObjectMissing), 0u);
}

TEST_CASE("document: repair of broken cross-reference data") {
    std::string pdf = twoPageDoc().build();
    // Corrupt every offset in the table.
    size_t x = pdf.find("xref\n");
    for (size_t p = pdf.find(" 00000 n", x); p != std::string::npos; p = pdf.find(" 00000 n", p + 1))
        pdf.replace(p - 10, 10, "0000000001");
    std::string err;
    auto d = openStr(pdf, err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK(d->repairCount(Repair::XrefOffset) > 0);
    CHECK_EQ(d->pageCount(), 2u);
    // No xref and no trailer at all: the catalog is found by scanning.
    std::string bare = twoPageDoc().build();
    bare.resize(bare.find("xref\n"));
    auto d2 = openStr(bare, err);
    CHECK(d2 != nullptr);
    if (d2) CHECK_EQ(d2->pageCount(), 2u);
}

TEST_CASE("document: blanks between the stream keyword and its end of line are not data") {
    const std::string z = zlibCompress("0 0 m 10 10 l S");
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
    const std::string flate = "<< /Filter /FlateDecode /Length " + std::to_string(z.size()) + " >> stream";
    for (const char* eol : {" \r\n", "\t\n", "  \t \r", "\r\n", "\n", "\r"}) b.add(flate + eol + z + "\r\nendstream");  // 4 to 9
    b.add("<< /Length 9999 /Filter /FlateDecode >> stream \r\n" + z + "\r\nendstream");  // 10
    // /Length holds: the data may have the closing keyword in it, and start with blanks or an end of line of its own.
    b.add("<< /Length 18 >> stream \r\n(a endstream b) Tj\nendstream");  // 11
    b.add("<< /Length 5 >> stream \n \n q \nendstream");                 // 12
    std::string err;
    auto d = openStr(b.build(), err);
    CHECK(d != nullptr);
    if (!d) return;
    for (uint32_t n = 4; n <= 10; ++n) CHECK_EQ(decodeStr(*d, refTo(n, 0)), std::string("0 0 m 10 10 l S"));
    CHECK_EQ(decodeStr(*d, refTo(11, 0)), std::string("(a endstream b) Tj"));
    CHECK_EQ(decodeStr(*d, refTo(12, 0)), std::string(" \n q "));
}

TEST_CASE("document: wrong stream length, filter chains, image filters") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
    b.add("<< /Length 9999 >>\nstream\nshort data\nendstream");
    std::string hexOfFlate;
    for (unsigned char c : zlibCompress("chained")) {
        static const char* h = "0123456789abcdef";
        hexOfFlate += h[c >> 4];
        hexOfFlate += h[c & 15];
    }
    b.add(streamObj("/Filter [/ASCIIHexDecode /FlateDecode]", hexOfFlate + ">"));
    b.add(streamObj("/Filter [/ASCIIHexDecode /DCTDecode]", "FFD8FF>"));
    std::string err;
    auto d = openStr(b.build(), err);
    CHECK(d != nullptr);
    if (!d) return;
    Obj r4;
    r4.t = ObjType::Ref;
    r4.ref = {4, 0};
    CHECK(decodeStr(*d, r4) == "short data");
    Obj r5 = r4;
    r5.ref.num = 5;
    CHECK(decodeStr(*d, r5) == "chained");
    Obj r6 = r4;
    r6.ref.num = 6;
    CHECK(decodeStr(*d, r6) == std::string("\xFF\xD8\xFF"));  // left DCT-encoded
    std::vector<uint8_t> out;
    CHECK(!d->decode(d->resolve(r6).s, out, false));
}

TEST_CASE("document: cycles, missing objects, optional content defaults") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R] /D << /OFF [6 0 R] >> >> >>");
    b.add("<< /Type /Pages /Kids [3 0 R 2 0 R 99 0 R] /Count 1 >>");  // a kid pointing back at its parent
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>");
    b.add("7 0 R");
    b.add("<< /Type /OCG /Name (A) >>");
    b.add("<< /Type /OCG /Name (B) >>");
    b.add("4 0 R");
    std::string err;
    auto d = openStr(b.build(), err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK_EQ(d->pageCount(), 1u);
    Obj r;
    r.t = ObjType::Ref;
    r.ref = {4, 0};
    CHECK(d->resolve(r).isNull());  // 4 -> 7 -> 4
    r.ref = {99, 0};
    CHECK(d->resolve(r).isNull());
    CHECK(!d->ocgHiddenByDefault(5));
    CHECK(d->ocgHiddenByDefault(6));
}

TEST_CASE("document: very deep page tree with attributes inherited from far ancestors") {
    // Degenerate tree: node k holds [page k, node k+1]. Deeper than any recursion or depth limit would allow.
    const int n = 20000;
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");  // 1
    // objects 2.. : node k = 2 + 2k, page k = 3 + 2k
    for (int k = 0; k < n; ++k) {
        const int node = 2 + 2 * k, page = 3 + 2 * k;
        std::string kids = std::to_string(page) + " 0 R";
        if (k + 1 < n) kids += " " + std::to_string(node + 2) + " 0 R";
        std::string extra = k == 0 ? " /MediaBox [0 0 200 300] /Rotate 90 /Resources << /Marker 1 >>" : "";
        if (k == n / 2) extra = " /MediaBox [0 0 50 60]";
        b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(n - k) + extra + " >>");
        b.add(k == n - 1 ? "<< /Type /Page /Rotate 180 >>" : "<< /Type /Page >>");
    }
    for (bool compressed : {false, true}) {
        std::string err;
        auto d = openStr(compressed ? b.buildCompressed() : b.build(), err);
        CHECK(d != nullptr);
        if (!d) return;
        CHECK_EQ(d->pageCount(), size_t(n));
        const Page first = d->page(0);
        CHECK_EQ(first.box[3], 300.0);
        CHECK_EQ(first.rotate, 90);
        CHECK(first.resources && first.resources->get("Marker"));
        const Page deep = d->page(size_t(n / 2 + 1));  // below the node that overrides the MediaBox
        CHECK_EQ(deep.box[3], 60.0);
        CHECK_EQ(deep.rotate, 90);
        CHECK(deep.resources && deep.resources->get("Marker"));
        CHECK_EQ(d->page(size_t(n - 1)).rotate, 180);
        CHECK_EQ(d->page(size_t(n - 2)).box[3], 60.0);
        CHECK(d->page(size_t(n)).dict == nullptr);  // out of range
    }
}

TEST_CASE("document: far pages of a large balanced tree, found by the nodes' counts") {
    // 60 000 pages, 40 kids per node; page i is (100 + i % 500) wide. Inherited: MediaBox height, Rotate and
    // Resources from an intermediate node.
    const int n = 60000, fan = 40;
    for (bool lie : {false, true}) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");  // 1
        b.add("");                                   // 2: the root, written last
        std::vector<int> level;
        for (int i = 0; i < n; ++i)
            level.push_back(b.add("<< /Type /Page /MediaBox [0 0 " + std::to_string(100 + i % 500) + " 700] >>"));
        std::vector<int> counts(size_t(n) + 3, 1);
        int depth = 0;
        while (level.size() > size_t(fan)) {
            std::vector<int> up;
            for (size_t i = 0; i < level.size(); i += size_t(fan)) {
                std::string kids;
                int count = 0;
                for (size_t k = i; k < std::min(level.size(), i + size_t(fan)); ++k) {
                    kids += std::to_string(level[k]) + " 0 R ";
                    count += counts[size_t(level[k])];
                }
                const bool marked = depth == 1 && i == size_t(fan) * 20;  // holds pages 32 000 to 33 599
                // a wrong count, far from the root: the jump must notice
                const int written = lie && depth == 1 && i == size_t(fan) * 30 ? count + 1 : count;
                up.push_back(b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(written) +
                                   (marked ? " /Rotate 270 /Resources << /Marker 1 >>" : "") + " >>"));
                counts.push_back(count);
            }
            level = up;
            ++depth;
        }
        std::string kids;
        for (int k : level) kids += std::to_string(k) + " 0 R ";
        b.objects[1] = "<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(n) + " >>";
        std::string err;
        auto d = openStr(b.build(), err);
        CHECK(d != nullptr);
        if (!d) return;
        CHECK_EQ(d->pageCount(), size_t(n));
        const size_t probes[] = {59999, 32000, 33599, 33600, 48001, 15000};
        std::vector<Page> ahead;
        for (size_t i : probes) ahead.push_back(d->page(i));
        for (size_t k = 0; k < std::size(probes); ++k) CHECK_EQ(ahead[k].box[2], double(100 + probes[k] % 500));
        CHECK(ahead[1].rotate == 270 && ahead[2].rotate == 270 && ahead[3].rotate == 0);
        CHECK((ahead[1].resources && ahead[1].resources->get("Marker")));
        CHECK(!ahead[3].resources);
        // The same pages once the walk has indexed them all.
        d->completePages();
        for (size_t k = 0; k < std::size(probes); ++k) {
            const Page w = d->page(probes[k]);
            CHECK(w.dict == ahead[k].dict);
            CHECK_EQ(w.box[2], ahead[k].box[2]);
            CHECK_EQ(w.rotate, ahead[k].rotate);
            CHECK(w.resources == ahead[k].resources);
        }
    }
}

TEST_CASE("document: page resources in all forms, and direct page tree nodes") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");                                             // 1
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 4 /Resources << /Root 1 >> >>");  // 2
    b.add("<< /Type /Page /Resources << /Own 1 >> >>");                                     // 3: direct, in the page
    b.add("<< /Type /Page /Resources 6 0 R >>");                                            // 4: referenced
    b.add("<< /Type /Pages /Kids [7 0 R] /Count 1 >>");                                     // 5
    b.add("<< /Shared 1 >>");                                                               // 6
    b.add("<< /Type /Page >>");                                                             // 7: inherited from 2
    for (bool compressed : {false, true}) {
        std::string err;
        auto d = openStr(compressed ? b.buildCompressed() : b.build(), err);
        CHECK(d != nullptr);
        if (!d) return;
        CHECK_EQ(d->pageCount(), 3u);
        CHECK(d->page(0).resources && d->page(0).resources->get("Own"));
        CHECK(d->page(1).resources && d->page(1).resources->get("Shared"));
        CHECK(d->page(2).resources && d->page(2).resources->get("Root"));
        CHECK(d->page(2).dict && d->page(2).dict->get("Type"));
    }
    // A page node written inline in /Kids (not an indirect object) still counts.
    PdfBuilder c;
    c.add("<< /Type /Catalog /Pages 2 0 R >>");
    c.add("<< /Type /Pages /Kids [3 0 R << /Type /Page /MediaBox [0 0 5 6] >>] /Count 2 /Resources 4 0 R >>");
    c.add("<< /Type /Page >>");
    c.add("<< /Shared 1 >>");
    std::string err;
    auto d = openStr(c.build(), err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK_EQ(d->pageCount(), 2u);
    CHECK_EQ(d->page(1).box[3], 6.0);
    CHECK(d->page(1).resources && d->page(1).resources->get("Shared"));
    CHECK(d->page(0).resources && d->page(0).resources->get("Shared"));
}

TEST_CASE("document: the page tree is walked as far as the pages asked for") {
    // A flat tree of 'n' pages under one node, with the node's /Count as given ('count' < 0: no /Count).
    auto build = [](int n, int count, bool directAtEnd) {
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");  // 1
        std::string kids;
        for (int i = 0; i < n; ++i) kids += std::to_string(3 + i) + " 0 R ";
        if (directAtEnd) kids += "<< /Type /Page /MediaBox [0 0 7 8] >>";
        std::string c = count >= 0 ? " /Count " + std::to_string(count) : "";
        b.add("<< /Type /Pages /Kids [" + kids + "]" + c + " /MediaBox [0 0 100 200] >>");  // 2
        for (int i = 0; i < n; ++i) b.add("<< /Type /Page /MediaBox [0 0 " + std::to_string(10 + i) + " 50] >>");
        return b;
    };
    const int n = 1000;
    for (bool compressed : {false, true}) {
        std::string err;
        auto d = openStr(compressed ? build(n, n, false).buildCompressed() : build(n, n, false).build(), err);
        CHECK(d != nullptr);
        if (!d) return;
        CHECK(!d->pagesComplete());  // opening walks only the start
        CHECK_EQ(d->pageCount(), size_t(n));
        CHECK_EQ(d->page(700).box[2], 710.0);  // far first, then near
        CHECK_EQ(d->page(3).box[2], 13.0);
        CHECK(!d->pagesComplete());
        CHECK_EQ(d->page(size_t(n - 1)).box[2], double(10 + n - 1));
        CHECK(d->page(size_t(n)).dict == nullptr);
        CHECK(d->pagesComplete());
        CHECK_EQ(d->pageCount(), size_t(n));
    }
    {  // /Count larger than the pages there are: the count goes by the file until the walk ends
        std::string err;
        auto d = openStr(build(n, n + 2, false).build(), err);  // still no more than the objects in the file
        CHECK(d != nullptr);
        if (!d) return;
        CHECK_EQ(d->pageCount(), size_t(n + 2));
        CHECK(d->page(size_t(n + 1)).dict == nullptr);
        CHECK(d->pagesComplete());
        CHECK_EQ(d->pageCount(), size_t(n));
    }
    {  // /Count smaller, or missing: every page is still found
        std::string err;
        auto d = openStr(build(n, 10, false).build(), err);
        CHECK(d != nullptr);
        if (!d) return;
        CHECK_EQ(d->page(500).box[2], 510.0);
        d->completePages();
        CHECK_EQ(d->pageCount(), size_t(n));
        auto d2 = openStr(build(n, -1, false).build(), err);
        CHECK(d2 != nullptr);
        if (d2) CHECK_EQ(d2->pageCount(), size_t(n));
    }
    {  // a direct page node met after the walk started: indexed by dictionaries instead, same pages
        std::string err;
        auto d = openStr(build(n, n + 1, true).build(), err);
        CHECK(d != nullptr);
        if (!d) return;
        CHECK_EQ(d->page(5).box[2], 15.0);
        CHECK_EQ(d->page(size_t(n)).box[3], 8.0);
        CHECK_EQ(d->page(size_t(n - 1)).box[2], double(10 + n - 1));
        CHECK_EQ(d->page(5).box[2], 15.0);
        CHECK_EQ(d->pageCount(), size_t(n + 1));
        CHECK(d->pagesComplete());
    }
}

TEST_CASE("document: rejects what is not a PDF") {
    std::string err;
    CHECK(openStr("", err) == nullptr);
    CHECK(openStr("hello world, definitely not a pdf", err) == nullptr);
    std::string noPages = "%PDF-1.4\n1 0 obj\n<< /Type /Catalog >>\nendobj\n";
    CHECK(openStr(noPages, err) == nullptr);
    CHECK(err == "no pages");
}

TEST_CASE("document: cross-reference ranges that overflow") {
    // A cross-reference stream whose /Index first + count is beyond any integer.
    std::string body =
        "<< /Type /XRef /Size 3 /W [1 1 1] /Index [4611686018427388160 4611686020574871296] /Root 2 0 R "
        "/Length 12 >>\nstream\n" + std::string(12, '\0') + "\nendstream";
    std::string pdf = "%PDF-1.5\n";
    const size_t off = pdf.size();
    pdf += "1 0 obj\n" + body + "\nendobj\nstartxref\n" + std::to_string(off) + "\n%%EOF\n";
    std::string err;
    CHECK(openStr(pdf, err) == nullptr);
    // The same in a table.
    std::string t = "%PDF-1.4\n1 0 obj\n<< /Type /Catalog >>\nendobj\n";
    const size_t x = t.size();
    t += "xref\n9223372036854775800 20\n0000000009 00000 n \ntrailer\n<< /Size 2 /Root 1 0 R >>\nstartxref\n" +
         std::to_string(x) + "\n%%EOF\n";
    CHECK(openStr(t, err) == nullptr);
}

TEST_CASE("document: object streams that contain each other") {
    // Object 3 is in object stream 4, and object 4 in object stream 3.
    std::string pdf = "%PDF-1.5\n";
    std::vector<size_t> off(7);
    off[1] = pdf.size();
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    off[2] = pdf.size();
    pdf += "2 0 obj\n<< /Type /Pages /Kids [6 0 R] /Count 1 >>\nendobj\n";
    off[6] = pdf.size();
    pdf += "6 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>\nendobj\n";
    off[5] = pdf.size();
    std::string rows;
    auto row = [&](int t, uint32_t f2, int f3) {
        rows += char(t);
        for (int k = 3; k >= 0; --k) rows += char((f2 >> (8 * k)) & 255);
        rows += char(f3 >> 8), rows += char(f3 & 255);
    };
    row(0, 0, 0), row(1, uint32_t(off[1]), 0), row(1, uint32_t(off[2]), 0), row(2, 4, 0), row(2, 3, 0);
    row(1, uint32_t(off[5]), 0), row(1, uint32_t(off[6]), 0);
    pdf += "5 0 obj\n" + streamObj("/Type /XRef /Size 7 /W [1 4 2] /Root 1 0 R", rows) + "\nendobj\n";
    pdf += "startxref\n" + std::to_string(off[5]) + "\n%%EOF\n";
    std::string err;
    auto d = openStr(pdf, err);
    CHECK(d != nullptr);
    if (!d) return;
    const size_t revs = d->revisions().size();
    CHECK(revs >= 1);
    CHECK(d->objectAt(3, revs - 1).t == ObjType::Null);
    CHECK(d->objectAt(4, revs - 1).t == ObjType::Null);
}

TEST_CASE("document: standard security handler, all revisions") {
    const std::string content(reinterpret_cast<const char*>(kPlainContent), sizeof kPlainContent);
    struct F {
        const unsigned char* data;
        size_t size;
        const char* name;
    } files[] = {
        {kPdfRc4_40, sizeof kPdfRc4_40, "RC4 40"},
        {kPdfRc4_128, sizeof kPdfRc4_128, "RC4 128"},
        {kPdfAes128, sizeof kPdfAes128, "AES 128"},
        {kPdfAes256, sizeof kPdfAes256, "AES 256"},
    };
    for (auto& f : files) {
        std::string err;
        CHECK(Document::openMemory(f.data, f.size, err) == nullptr);
        CHECK(err == "password required");
        CHECK(Document::openMemory(f.data, f.size, err, "wrong") == nullptr);
        for (const char* pw : {"user", "owner"}) {
            auto d = Document::openMemory(f.data, f.size, err, pw);
            CHECK(d != nullptr);
            if (!d) {
                std::fprintf(stderr, "  %s with %s: %s\n", f.name, pw, err.c_str());
                continue;
            }
            CHECK(d->encrypted());
            CHECK(decodeStr(*d, *d->page(0).dict->get("Contents")) == content);
            const Dict* info = d->dictOf(*d->trailer().d->get("Info"));
            CHECK(info && text(*info->get("Title")) == "Synthetic test");
        }
    }
    std::string err;
    auto d = Document::openMemory(kPdfAes256NoUserPw, sizeof kPdfAes256NoUserPw, err);
    CHECK(d != nullptr);
    if (d) CHECK(decodeStr(*d, *d->page(0).dict->get("Contents")) == content);
}

TEST_CASE("document: a cross-reference stream claiming billions of entries inflates no further than they can be") {
    // /Size 2684354560, rows of four bytes, and 64 MB of zeros inflated past the real rows. Only what the file
    // could number is inflated (a few MB), and the excess counts as damaged data.
    std::string pdf = "%PDF-1.5\n";
    std::vector<size_t> off(5);
    off[1] = pdf.size();
    pdf += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    off[2] = pdf.size();
    pdf += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    off[3] = pdf.size();
    pdf += "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >>\nendobj\n";
    off[4] = pdf.size();
    std::string rows;
    auto row = [&](int t, uint32_t f2) { rows += char(t), rows += char(f2 >> 8), rows += char(f2 & 255), rows += char(0); };
    row(0, 0), row(1, uint32_t(off[1])), row(1, uint32_t(off[2])), row(1, uint32_t(off[3])), row(1, uint32_t(off[4]));
    rows += std::string(size_t(64) << 20, '\0');
    pdf += "4 0 obj\n" +
           streamObj("/Type /XRef /Size 2684354560 /W [1 2 1] /Root 1 0 R /Filter /FlateDecode", zlibCompress(rows)) +
           "\nendobj\n";
    pdf += "startxref\n" + std::to_string(off[4]) + "\n%%EOF\n";
    std::string err;
    auto d = openStr(pdf, err);
    CHECK(d != nullptr);
    if (!d) return;
    CHECK(d->pageCount() == 1);
    CHECK(d->repairCount(Repair::StreamData) >= 1);
}
