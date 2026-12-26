// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The repair report: damage found in a file, and the pages that could be read only in part.
#include <leyendapdf/leyendapdf.h>

#include <atomic>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "fixtures/generated.inc"
#include "pdf_builder.h"
#include "open_options.h"

using namespace leyenda::test;

namespace {

const char* kContent = "BT /F1 12 Tf 10 10 Td (Hi) Tj ET q 20 0 0 20 50 50 cm /Im1 Do Q /X1 Do 0 0 m 10 10 l S\n";

// One page using a font, a form and an image. Objects: 1 catalog, 2 pages, 3 page, 4 contents, 5 font,
// 6 form, 7 image.
PdfBuilder doc(const std::string& content = kContent) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add(
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Resources << /Font << /F1 5 0 R >> "
        "/XObject << /X1 6 0 R /Im1 7 0 R >> >> /Contents 4 0 R >>");
    b.add(streamObj("/Filter /FlateDecode", zlibCompress(content)));
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 0 5 5 re f"));
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8",
                    std::string("\x00\xff\xff\x00", 4)));
    return b;
}

// Rewrites the cross-reference entry of object 'num' (classic table) to 'off'.
void setXrefOffset(std::string& pdf, int num, size_t off) {
    const size_t table = pdf.find("\n", pdf.find("\nxref\n") + 6) + 1;  // after the "0 N" subsection line
    char entry[16];
    std::snprintf(entry, sizeof entry, "%010zu", off);
    pdf.replace(table + size_t(num) * 20, 10, entry);
}

struct Report {
    bool opened = false;
    int pages = 0;
    std::map<int, uint32_t> repairs;  // code -> count
    uint32_t problems = 0;            // all pages, after loading and rendering
    uint32_t count(int code) const {
        auto it = repairs.find(code);
        return it == repairs.end() ? 0 : it->second;
    }
};

std::map<int, uint32_t> repairsOf(lp_document* doc) {
    std::map<int, uint32_t> m;
    const int n = lp_document_repairs(doc, nullptr, 0);
    std::vector<lp_repair> v(size_t(n > 0 ? n : 1));
    const int again = lp_document_repairs(doc, v.data(), n);
    CHECK(again >= n);
    for (int i = 0; i < n; ++i) {
        CHECK(v[size_t(i)].count > 0);
        m[int(v[size_t(i)].code)] = v[size_t(i)].count;
    }
    return m;
}

// Opens the file, loads and renders every page.
Report inspect(const std::string& pdf) {
    Report r;
    lp_context* ctx = nullptr;
    if (lp_context_create(nullptr, &ctx) != LP_OK) return r;
    lp_document* d = nullptr;
    if (lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &d) == LP_OK) {
        r.opened = true;
        lp_document_complete_pages(d);
        lp_document_info info;
        lp_document_info_init(&info);
        lp_document_get_info(d, &info);
        r.pages = info.page_count;
        for (int i = 0; i < info.page_count; ++i) {
            lp_page* page = nullptr;
            if (lp_page_load(d, i, nullptr, &page) != LP_OK) continue;
            std::vector<uint32_t> px(64 * 64);
            lp_bitmap bmp{px.data(), 64, 64, 64 * 4, LP_RGBA8};
            lp_render_params rp;
            lp_render_params_init(&rp);
            lp_page_box box;
            lp_page_box_init(&box);
            lp_page_get_box(page, &box);
            lp_fit_matrix(&box, 64, 1, rp.matrix);
            lp_page_render(page, &rp, &bmp);
            r.problems |= lp_page_problems(page);
            lp_page_close(page);
        }
        r.repairs = repairsOf(d);
        lp_document_close(d);
    }
    lp_context_destroy(ctx);
    return r;
}

// Appends an incremental update holding 'objects' (number, body). Its entries point 'shift' bytes past the
// objects. 'prev' < 0: the previous section is the file's last startxref; otherwise that offset.
void appendUpdate(std::string& pdf, const std::vector<std::pair<int, std::string>>& objects, int size,
                  long shift = 0, long prev = -1) {
    if (prev < 0) {
        const size_t sx = pdf.rfind("startxref");
        prev = std::stol(pdf.substr(sx + 9));
    }
    std::vector<std::pair<int, size_t>> offs;
    for (const auto& [num, body] : objects) {
        offs.emplace_back(num, pdf.size());
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    pdf += "xref\n";
    for (const auto& [num, off] : offs) {
        char e[48];
        std::snprintf(e, sizeof e, "%d 1\n%010zu 00000 n \n", num, size_t(long(off) + shift));
        pdf += e;
    }
    pdf += "trailer\n<< /Size " + std::to_string(size) + " /Root 1 0 R /Prev " + std::to_string(prev) +
           " >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
}

int formFieldCount(const std::string& pdf) {
    lp_context* ctx = nullptr;
    lp_context_create(nullptr, &ctx);
    int n = -1;
    lp_document* d = nullptr;
    if (lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &d) == LP_OK) {
        lp_form* f = nullptr;
        if (lp_document_form(d, &f) == LP_OK) n = lp_form_count(f);
        lp_form_close(f);
        lp_document_close(d);
    }
    lp_context_destroy(ctx);
    return n;
}

}  // namespace

TEST_CASE("repair report: healthy files report nothing") {
    for (const std::string& pdf : {doc().build(), doc().buildCompressed()}) {
        const Report r = inspect(pdf);
        CHECK(r.opened);
        CHECK_EQ(r.pages, 1);
        CHECK(r.repairs.empty());
        CHECK_EQ(r.problems, 0u);
    }
    // Operators inside BX/EX, and operand keywords, are not errors.
    const Report c = inspect(doc(std::string(kContent) + "BX 1 2 foo barbaz EX true pop1 null\n").build());
    CHECK((c.problems & LP_PROBLEM_CONTENT_SYNTAX) != 0);  // pop1 is outside BX/EX
    const Report c2 = inspect(doc(std::string(kContent) + "BX 1 2 foo barbaz EX\n").build());
    CHECK_EQ(c2.problems, 0u);
    CHECK(c2.repairs.empty());
    // An encrypted file: nothing to repair.
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* d = nullptr;
    CHECK(lp_document_open_memory(ctx, kPdfAes256, sizeof kPdfAes256, Password("user"), nullptr, nullptr, &d) == LP_OK);
    lp_page* page = nullptr;
    CHECK(lp_page_load(d, 0, nullptr, &page) == LP_OK);
    CHECK_EQ(lp_page_problems(page), uint32_t(LP_PROBLEM_MISSING_RESOURCE));  // its content names no font it has
    CHECK_EQ(lp_document_repairs(d, nullptr, 0), 0);
    lp_page_close(page);
    lp_document_close(d);
    lp_context_destroy(ctx);
    CHECK_EQ(lp_document_repairs(nullptr, nullptr, 0), 0);
    CHECK_EQ(lp_page_problems(nullptr), 0u);
}

TEST_CASE("repair report: truncated files and missing trailers") {
    const std::string pdf = doc().build();
    // Cut before startxref: the trailer is still there.
    const Report a = inspect(pdf.substr(0, pdf.find("startxref")));
    CHECK(a.opened);
    CHECK_EQ(a.count(LP_REPAIR_TRUNCATED), 1u);
    CHECK_EQ(a.count(LP_REPAIR_XREF_REBUILT), 1u);
    CHECK_EQ(a.count(LP_REPAIR_TRAILER_MISSING), 0u);
    CHECK_EQ(a.problems, 0u);
    // Cut in the middle of the last object: no cross-reference, no trailer, the image's stream unterminated.
    const size_t img = pdf.find("7 0 obj");
    const Report b = inspect(pdf.substr(0, pdf.find("stream\n", img) + 9));
    CHECK(b.opened);
    CHECK_EQ(b.count(LP_REPAIR_TRUNCATED), 1u);
    CHECK_EQ(b.count(LP_REPAIR_XREF_REBUILT), 1u);
    CHECK_EQ(b.count(LP_REPAIR_TRAILER_MISSING), 1u);
    CHECK_EQ(b.count(LP_REPAIR_STREAM_LENGTH), 1u);
    // Only %%EOF missing.
    const Report c = inspect(pdf.substr(0, pdf.rfind("%%EOF")));
    CHECK_EQ(c.count(LP_REPAIR_TRUNCATED), 1u);
    CHECK_EQ(c.count(LP_REPAIR_XREF_REBUILT), 0u);
    // A startxref that points nowhere.
    std::string bad = pdf;
    const size_t sx = bad.rfind("startxref\n") + 10;
    bad.replace(sx, bad.find('\n', sx) - sx, "12");
    const Report e = inspect(bad);
    CHECK_EQ(e.count(LP_REPAIR_XREF_DAMAGED), 1u);
    CHECK_EQ(e.count(LP_REPAIR_XREF_REBUILT), 1u);
    CHECK_EQ(e.count(LP_REPAIR_TRUNCATED), 0u);
}

TEST_CASE("repair report: in the document_info tool") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    auto info = [&](const std::string& pdf) {
        std::string out;
        lp_document* d = nullptr;
        if (lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &d) != LP_OK) return out;
        lp_tool_result* tr = nullptr;
        if (lp_tool_call(d, "document_info", nullptr, nullptr, &tr) == LP_OK) out = lp_tool_result_text(tr);
        lp_tool_result_close(tr);
        lp_document_close(d);
        return out;
    };
    const std::string pdf = doc().build();
    const std::string healthy = info(pdf);
    CHECK(healthy.find("\"pages\":1") != std::string::npos);
    CHECK(healthy.find("repairs") == std::string::npos);
    const std::string cut = info(pdf.substr(0, pdf.find("startxref")));
    CHECK(cut.find(",\"repairs\":{\"xref_rebuilt\":1,\"truncated\":1}}") != std::string::npos);
    lp_context_destroy(ctx);
}

TEST_CASE("repair report: cross-reference entries at wrong offsets, duplicate objects") {
    std::string pdf = doc().build();
    // The font's entry points into the middle of its object: the font is found next to it.
    setXrefOffset(pdf, 5, pdf.find("\n5 0 obj") + 4);
    const Report a = inspect(pdf);
    CHECK(a.opened);
    CHECK_EQ(a.count(LP_REPAIR_XREF_OFFSET), 1u);
    CHECK_EQ(a.count(LP_REPAIR_XREF_REBUILT), 0u);
    CHECK_EQ(a.problems, 0u);
    // The form's entry points at another object.
    std::string other = doc().build();
    setXrefOffset(other, 6, other.find("\n5 0 obj") + 1);
    CHECK_EQ(inspect(other).count(LP_REPAIR_XREF_OFFSET), 1u);
    // Every entry wrong: each object is found by scanning.
    std::string all = doc().build();
    for (int n = 1; n <= 7; ++n) setXrefOffset(all, n, 1);
    const Report b = inspect(all);
    CHECK(b.opened);
    CHECK_EQ(b.count(LP_REPAIR_XREF_REBUILT), 0u);
    CHECK(b.count(LP_REPAIR_XREF_OFFSET) >= 1u);
    CHECK_EQ(b.problems, 0u);
    // No cross-reference and an object written twice.
    std::string twice = doc().build();
    twice.resize(twice.find("xref\n"));
    twice += "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>\nendobj\n";
    const Report c = inspect(twice);
    CHECK(c.opened);
    CHECK_EQ(c.count(LP_REPAIR_DUPLICATE_OBJECT), 1u);
    CHECK_EQ(c.count(LP_REPAIR_TRAILER_MISSING), 1u);
}

TEST_CASE("repair report: objects, streams and object streams") {
    // A wrong /Length.
    {
        PdfBuilder b = doc();
        b.objects[3] = "<< /Filter /FlateDecode /Length 9999 >>\nstream\n" + zlibCompress(kContent) + "\nendstream";
        const Report r = inspect(b.build());
        CHECK_EQ(r.count(LP_REPAIR_STREAM_LENGTH), 1u);
        CHECK_EQ(r.problems, 0u);
    }
    // References to objects that are not in the file.
    {
        PdfBuilder b = doc();
        b.objects[2] =
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Resources << /Font << /F1 5 0 R >> "
            "/XObject << /X1 98 0 R /Im1 7 0 R >> >> /Contents 4 0 R >>";
        const Report r = inspect(b.build());
        CHECK_EQ(r.count(LP_REPAIR_OBJECT_MISSING), 1u);
        CHECK_EQ(r.problems, uint32_t(LP_PROBLEM_MISSING_RESOURCE));
        b.objects[2] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 99 0 R >>";
        const Report c = inspect(b.build());
        CHECK_EQ(c.count(LP_REPAIR_OBJECT_MISSING), 1u);
        CHECK((c.problems & LP_PROBLEM_MISSING_CONTENT) != 0);
    }
    // An object with broken syntax.
    {
        PdfBuilder b = doc();
        b.objects[4] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> ) ]";
        const Report r = inspect(b.build());
        CHECK_EQ(r.count(LP_REPAIR_OBJECT_DAMAGED), 1u);
        CHECK_EQ(r.problems, 0u);
    }
    // An object stream whose header lists fewer objects than /N.
    {
        std::string pdf = doc().buildCompressed();
        const size_t n = pdf.find("/Type /ObjStm /N ") + 17;
        pdf[n] = char(pdf[n] + 1);
        const Report r = inspect(pdf);
        CHECK(r.opened);
        CHECK_EQ(r.count(LP_REPAIR_OBJECT_STREAM), 1u);
    }
    // An unusable encryption dictionary.
    {
        PdfBuilder b = doc();
        b.trailerExtra = "/Encrypt 99 0 R";
        const Report r = inspect(b.build());
        CHECK(r.opened);
        CHECK_EQ(r.count(LP_REPAIR_ENCRYPTION), 1u);
        CHECK_EQ(r.count(LP_REPAIR_OBJECT_MISSING), 1u);
    }
}

TEST_CASE("repair report: damaged compressed data") {
    std::string content;
    for (int i = 0; i < 300; ++i) content += std::to_string(i) + " " + std::to_string(i * 7 % 200) + " m 5 5 l S\n";
    const std::string z = zlibCompress(content);
    // Cut short.
    {
        PdfBuilder b = doc();
        b.objects[3] = streamObj("/Filter /FlateDecode", z.substr(0, z.size() / 2));
        const Report r = inspect(b.build());
        CHECK_EQ(r.count(LP_REPAIR_STREAM_DATA), 1u);
        CHECK((r.problems & LP_PROBLEM_STREAM_DATA) != 0);
    }
    // Invalid deflate data.
    {
        std::string bad = z;
        for (size_t i = 2; i < 12; ++i) bad[i] = '\xff';
        PdfBuilder b = doc();
        b.objects[3] = streamObj("/Filter /FlateDecode", bad);
        const Report r = inspect(b.build());
        CHECK_EQ(r.count(LP_REPAIR_STREAM_DATA), 1u);
        CHECK((r.problems & LP_PROBLEM_STREAM_DATA) != 0);
    }
    // Only the checksum missing or wrong: the data is complete.
    for (const std::string& data : {z.substr(0, z.size() - 4), z.substr(0, z.size() - 1) + char(z.back() ^ 1)}) {
        PdfBuilder b = doc();
        b.objects[3] = streamObj("/Filter /FlateDecode", data);
        const Report r = inspect(b.build());
        CHECK(r.repairs.empty());
        CHECK_EQ(r.problems, 0u);
    }
    // A damaged form XObject.
    {
        PdfBuilder b = doc();
        b.objects[5] = streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Filter /FlateDecode",
                                 z.substr(0, z.size() / 3));
        const Report r = inspect(b.build());
        CHECK_EQ(r.count(LP_REPAIR_STREAM_DATA), 1u);
        CHECK((r.problems & LP_PROBLEM_STREAM_DATA) != 0);
    }
}

TEST_CASE("repair report: page tree") {
    {
        PdfBuilder b = doc();
        b.objects[1] = "<< /Type /Pages /Kids [3 0 R] /Count 2 >>";
        const Report r = inspect(b.build());
        CHECK_EQ(r.pages, 1);
        CHECK_EQ(r.count(LP_REPAIR_PAGE_TREE), 1u);
    }
    {
        PdfBuilder b = doc();
        b.objects[1] = "<< /Type /Pages /Kids [3 0 R 2 0 R 97 0 R] /Count 1 >>";
        const Report r = inspect(b.build());
        CHECK_EQ(r.pages, 1);
        CHECK_EQ(r.count(LP_REPAIR_PAGE_TREE), 2u);  // the cycle and the missing kid
        CHECK_EQ(r.count(LP_REPAIR_OBJECT_MISSING), 1u);
    }
}

// Objects written as given, numbered by the caller, with no cross-reference or trailer.
std::string bareObjects(const std::vector<std::pair<int, std::string>>& objs) {
    std::string out = "%PDF-1.7\n";
    for (const auto& [n, body] : objs) out += std::to_string(n) + " 0 obj\n" + body + "\nendobj\n";
    return out;
}

TEST_CASE("repair report: pages found without a usable page tree") {
    const std::string page = "/Type /Page /MediaBox [0 0 100 100] /Contents 9 0 R";
    {  // the first catalog found leads nowhere; another one does
        const Report r = inspect(bareObjects({{1, "<< /Type /Catalog /Pages 2 0 R >>"},
                                              {2, "<< /Type /Pages /Kids [] /Count 0 >>"},
                                              {3, "<< " + page + " /Parent 4 0 R >>"},
                                              {4, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>"},
                                              {5, "<< /Type /Catalog /Pages 4 0 R >>"},
                                              {9, streamObj("", "0 0 10 10 re f")}}));
        CHECK(r.opened);
        CHECK_EQ(r.pages, 1);
        CHECK_EQ(r.count(LP_REPAIR_PAGE_TREE), 1u);
    }
    {  // no catalog leads to a page: the page objects, in file order
        const Report r = inspect(bareObjects({{1, "<< /Type /Catalog /Pages 2 0 R >>"},
                                              {2, "(not a page tree)"},
                                              {4, "<< " + page + " /Parent 2 0 R >>"},
                                              {3, "<< " + page + " /Parent 2 0 R >>"},
                                              {9, streamObj("", "0 0 10 10 re f")}}));
        CHECK(r.opened);
        CHECK_EQ(r.pages, 2);
        CHECK_EQ(r.count(LP_REPAIR_PAGE_TREE), 2u);  // the unreadable tree, and the pages found without it
    }
    {  // nothing to recover
        const Report r = inspect(bareObjects({{1, "<< /Type /Catalog /Pages 2 0 R >>"}, {2, "[3 0 R]"}}));
        CHECK(!r.opened);
    }
}

TEST_CASE("repair report: object numbers far above the file size") {
    // A small file keeping the numbers of a large document, as extracts do; and a cross-reference
    // subsection beyond any plausible number, which is skipped.
    const char* bodies[] = {"<< /Type /Catalog /Pages 200002 0 R >>", "<< /Type /Pages /Kids [200003 0 R] /Count 1 >>",
                            "<< /Type /Page /Parent 200002 0 R /MediaBox [0 0 100 100] >>"};
    std::string pdf = "%PDF-1.7\n";
    size_t offs[3];
    for (int i = 0; i < 3; ++i) {
        offs[i] = pdf.size();
        pdf += std::to_string(200001 + i) + " 0 obj\n" + bodies[i] + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    pdf += "xref\n0 1\n0000000000 65535 f \n200001 3\n";
    for (size_t o : offs) {
        char e[24];
        std::snprintf(e, sizeof e, "%010zu 00000 n \n", o);
        pdf += e;
    }
    pdf += "40000000 1\n0000000009 00000 n \n";
    pdf += "trailer\n<< /Size 40000001 /Root 200001 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    const Report r = inspect(pdf);
    CHECK(r.opened);
    CHECK_EQ(r.pages, 1);
    CHECK_EQ(r.count(LP_REPAIR_XREF_REBUILT), 0u);
    CHECK_EQ(r.count(LP_REPAIR_XREF_DAMAGED), 1u);
}

TEST_CASE("repair report: long chains of incremental updates") {
    // One field added per update, as when every page of a set gets its own signature.
    const int kUpdates = 150;
    auto build = [&](long shiftEvery) {
        std::string pdf = doc().build();
        std::string fields;
        for (int k = 0; k < kUpdates; ++k) {
            const int num = 8 + k;
            fields += std::to_string(num) + " 0 R ";
            const long shift = shiftEvery && k % shiftEvery == shiftEvery - 1 ? 7 : 0;
            appendUpdate(pdf,
                         {{1, "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [" + fields + "] >> >>"},
                          {num, "<< /FT /Tx /T (f" + std::to_string(k) + ") /V (v) >>"}},
                         num + 1, shift);
        }
        return pdf;
    };
    const std::string chain = build(0);
    const Report r = inspect(chain);
    CHECK(r.opened);
    CHECK_EQ(r.pages, 1);
    CHECK(r.repairs.empty());
    CHECK_EQ(formFieldCount(chain), kUpdates);
    // Some updates written with entries a few bytes off: their objects are found next to the offsets.
    const std::string shifted = build(10);
    const Report s = inspect(shifted);
    CHECK(s.opened);
    CHECK_EQ(s.count(LP_REPAIR_XREF_REBUILT), 0u);
    CHECK_EQ(s.count(LP_REPAIR_XREF_OFFSET), 1u);  // the newest catalog; fields are read by the form below
    CHECK_EQ(formFieldCount(shifted), kUpdates);
    // A section whose /Prev points to itself: the loop is cut.
    std::string loop = doc().build();
    const size_t at = loop.size() + std::string("8 0 obj\n<< /FT /Tx /T (a) >>\nendobj\n").size();
    appendUpdate(loop, {{8, "<< /FT /Tx /T (a) >>"}}, 9, 0, long(at));
    appendUpdate(loop, {{1, "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [8 0 R] >> >>"}}, 9);
    const Report l = inspect(loop);
    CHECK(l.opened);
    CHECK_EQ(l.pages, 1);
    CHECK(l.count(LP_REPAIR_XREF_DAMAGED) >= 1u);
}

TEST_CASE("repair report: pages read in part") {
    // Content syntax: an unknown operator, stray delimiters, operands left without an operator.
    for (const char* bad : {"0 0 m 10 10 lx S\n", "0 0 m 10 10 l } S\n", "0 0 m 10 10 l S 1 2\n"}) {
        const Report r = inspect(doc(std::string(kContent) + bad).build());
        CHECK_EQ(r.problems, uint32_t(LP_PROBLEM_CONTENT_SYNTAX));
        CHECK(r.repairs.empty());
    }
    // Missing resources: font, XObject, graphics state, colour space, shading, pattern.
    for (const char* bad :
         {"BT /F9 12 Tf (x) Tj ET\n", "/X9 Do\n", "/GS9 gs\n", "/CS9 cs\n", "/Sh9 sh\n", "/Pattern cs /P9 scn\n"}) {
        const Report r = inspect(doc(std::string(kContent) + bad).build());
        CHECK_EQ(r.problems, uint32_t(LP_PROBLEM_MISSING_RESOURCE));
        CHECK(r.repairs.empty());
    }
    // Images: unusable dimensions (found when loading), undecodable data (found when drawn).
    {
        PdfBuilder b = doc();
        b.objects[6] = streamObj(
            "/Type /XObject /Subtype /Image /Width 0 /Height 2 /ColorSpace /DeviceGray "
            "/BitsPerComponent 8",
            "abcd");
        CHECK_EQ(inspect(b.build()).problems, uint32_t(LP_PROBLEM_IMAGE));
        b.objects[6] = streamObj(
            "/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray "
            "/BitsPerComponent 8 /Filter /DCTDecode",
            "not a jpeg");
        CHECK_EQ(inspect(b.build()).problems, uint32_t(LP_PROBLEM_IMAGE));
    }
    // An embedded font program that cannot be read.
    {
        PdfBuilder b = doc();
        b.objects[4] = "<< /Type /Font /Subtype /TrueType /BaseFont /Damaged /FontDescriptor 8 0 R >>";
        b.add("<< /Type /FontDescriptor /FontName /Damaged /Flags 32 /FontFile2 9 0 R >>");
        b.add(streamObj("", "this is not a font program"));
        const Report r = inspect(b.build());
        CHECK_EQ(r.problems, uint32_t(LP_PROBLEM_FONT));
        CHECK(r.repairs.empty());
    }
}

TEST_CASE("repair report: counts found by many threads at once") {
    // Pages with damaged content streams and missing forms, loaded twice each from several threads.
    const int kPages = 40;
    std::string content = "/X Do\n";
    for (int i = 0; i < 200; ++i) content += std::to_string(i % 50) + " 0 m 10 " + std::to_string(i) + " l S\n";
    std::string z = zlibCompress(content);
    z.resize(z.size() / 2);
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    std::string kids;
    for (int i = 0; i < kPages; ++i) kids += std::to_string(3 + 2 * i) + " 0 R ";
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(kPages) + " >>");
    for (int i = 0; i < kPages; ++i) {
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 50] /Resources << /XObject << /X " +
              std::to_string(1000 + i) + " 0 R >> >> /Contents " + std::to_string(4 + 2 * i) + " 0 R >>");
        b.add(streamObj("/Filter /FlateDecode", z));
    }
    const std::string pdf = b.build();
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* d = nullptr;
    CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &d) == LP_OK);
    if (!d) return;
    std::atomic<int> next{0}, partly{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 6; ++t)
        th.emplace_back([&] {
            for (int i; (i = next.fetch_add(1)) < 2 * kPages;) {
                lp_page* page = nullptr;
                if (lp_page_load(d, i % kPages, nullptr, &page) != LP_OK) continue;
                if (lp_page_problems(page) & LP_PROBLEM_STREAM_DATA) partly.fetch_add(1);
                lp_repair rep[16];
                CHECK(lp_document_repairs(d, rep, 16) <= 16);
                lp_page_close(page);
            }
        });
    for (auto& x : th) x.join();
    CHECK_EQ(partly.load(), 2 * kPages);
    const std::map<int, uint32_t> m = repairsOf(d);
    CHECK_EQ(m.size(), 2u);
    CHECK(m.count(LP_REPAIR_STREAM_DATA) && m.at(LP_REPAIR_STREAM_DATA) == uint32_t(kPages));
    CHECK(m.count(LP_REPAIR_OBJECT_MISSING) && m.at(LP_REPAIR_OBJECT_MISSING) == uint32_t(kPages));
    lp_document_close(d);
    lp_context_destroy(ctx);
}

TEST_CASE("repair report: a long chain of streams each giving the next as its /Length") {
    // The page's second content stream starts a chain of 60 000 streams whose /Length refers to the next one:
    // reading it must neither recurse once per link nor fail; the lengths are found by scanning.
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents [4 0 R 5 0 R] >>");
    b.add(streamObj("", "0 0 1 rg 10 10 80 80 re f"));
    constexpr int kLinks = 60000;
    for (int k = 0; k < kLinks; ++k)
        b.add("<< /Length " + std::to_string(6 + k) + " 0 R >>\nstream\n0 g\nendstream");
    b.add("3");
    const Report r = inspect(b.build());
    CHECK(r.opened);
    CHECK_EQ(r.pages, 1);
    CHECK(r.count(LP_REPAIR_STREAM_LENGTH) >= 1);

    // A /Length kept as an integer in an object stream is still read, with nothing to repair.
    PdfBuilder c;
    c.add("<< /Type /Catalog /Pages 2 0 R >>");
    c.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    c.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>");
    const std::string ops = "0 0 1 rg 10 10 80 80 re f";
    c.add("<< /Length 5 0 R >>\nstream\n" + ops + "\nendstream");
    c.add(std::to_string(ops.size()));
    const Report s = inspect(c.buildCompressed());
    CHECK(s.opened);
    CHECK_EQ(s.pages, 1);
    CHECK_EQ(s.count(LP_REPAIR_STREAM_LENGTH), 0u);
    CHECK_EQ(s.problems, 0u);
}

TEST_CASE("repair report: hostile files cost time and memory in proportion to their size") {
    const std::string head =
        "%PDF-1.7\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
        "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>\nendobj\n"
        "4 0 obj\n<< /Length 25 >>\nstream\n0 0 1 rg 10 10 80 80 re f\nendstream\nendobj\n";
    {
        // No usable cross-reference and many trailers that never end, before and after the good one: none is
        // read to the end of the file, and the page is found (through that trailer or the catalog).
        std::string pdf = head;
        constexpr int kTrailers = 100000;
        for (int k = 0; k < kTrailers; ++k) pdf += "trailer(\n";
        pdf += "trailer\n<< /Root 1 0 R >>\n";
        for (int k = 0; k < kTrailers; ++k) pdf += "trailer<< /Root (\n";
        const Report r = inspect(pdf);
        CHECK(r.opened);
        CHECK_EQ(r.pages, 1);
        CHECK(r.count(LP_REPAIR_XREF_REBUILT) == 1);
    }
    {
        // Streams without "endstream": each one's data runs to the next, found without scanning the rest of the
        // file each time.
        std::string pdf = head;
        constexpr int kStreams = 30000;
        for (int k = 0; k < kStreams; ++k)
            pdf += std::to_string(5 + k) + " 0 obj << /Length 9 >> stream\nabc\nendobj\n";
        pdf += "trailer\n<< /Root 1 0 R >>\n";
        const Report r = inspect(pdf);
        CHECK(r.opened);
        CHECK_EQ(r.pages, 1);
    }
    {
        // An /Encrypt dictionary whose many entries all refer to one dictionary that does the same, three levels
        // deep: each object is kept once, not once per path to it.
        PdfBuilder b;
        b.add("<< /Type /Catalog /Pages 2 0 R >>");
        b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>");
        constexpr int kKeys = 1000;
        auto fan = [&](const std::string& extra, int to) {
            std::string d = "<< " + extra;
            for (int k = 0; k < kKeys; ++k) d += " /K" + std::to_string(k) + " " + std::to_string(to) + " 0 R";
            return d + " >>";
        };
        b.add(fan("/Filter /Standard /V 1 /R 2 /O <00> /U <00> /P -4", 5));
        b.add(fan("", 6));
        b.add(fan("", 7));
        b.add("<< /A 1 >>");
        b.trailerExtra = "/Encrypt 4 0 R /ID [<00><00>]";
        const Report r = inspect(b.build());
        CHECK(!r.opened);  // the password check fails, quickly
    }
}

TEST_CASE("repair report: the last trailer in the file wins, classic or cross-reference stream") {
    const std::string page = "/Type /Page /MediaBox [0 0 100 100] /Contents 9 0 R";
    const std::vector<std::pair<int, std::string>> objs = {
        {1, "<< /Type /Catalog /Pages 2 0 R >>"},  // one page
        {2, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>"},
        {3, "<< " + page + " /Parent 2 0 R >>"},
        {5, "<< /Type /Catalog /Pages 6 0 R >>"},  // two pages
        {6, "<< /Type /Pages /Kids [7 0 R 8 0 R] /Count 2 >>"},
        {7, "<< " + page + " /Parent 6 0 R >>"},
        {8, "<< " + page + " /Parent 6 0 R >>"},
        {9, streamObj("", "0 0 10 10 re f")}};
    const std::string stream = "20 0 obj\n" + streamObj("/Type /XRef /Size 21 /W [1 2 1] /Root 1 0 R", "") + "\nendobj\n";
    const std::string trailer = "trailer\n<< /Size 21 /Root 5 0 R >>\n";
    {  // an older cross-reference stream, then the classic trailer of a later update
        const Report r = inspect(bareObjects(objs) + stream + trailer + "startxref\n999999\n%%EOF\n");
        CHECK(r.opened);
        CHECK_EQ(r.pages, 2);
    }
    {  // a classic trailer, then the cross-reference stream of a later update
        const Report r = inspect(bareObjects(objs) + trailer + stream + "startxref\n999999\n%%EOF\n");
        CHECK(r.opened);
        CHECK_EQ(r.pages, 1);
    }
}
