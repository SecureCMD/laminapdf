// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API: the document's fonts, and the form report (XFA, calculation and other scripts).
#include <leyendapdf/leyendapdf.h>

#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "pdf_builder.h"

using namespace leyenda::test;


namespace {

struct Doc {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    std::string bytes;
    Doc(std::string pdf, const char* fontDir) : bytes(std::move(pdf)) {
        lp_context_options o;
        lp_context_options_init(&o);
        o.font_dir = fontDir;
        o.system_fonts = 0;  // the same output on every machine
        lp_context_create(&o, &ctx);
        if (ctx) lp_document_open_memory(ctx, bytes.data(), bytes.size(), nullptr, nullptr, nullptr, &doc);
    }
    ~Doc() {
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
};

struct FontRow {
    std::string name, substitute, encoding;
    int subset, embedded, composite, available, page;
    lp_font_type type;
};

std::vector<FontRow> fontsOf(lp_document* doc, lp_status* status = nullptr) {
    std::vector<FontRow> rows;
    lp_fonts* fonts = nullptr;
    const lp_status s = lp_document_fonts(doc, nullptr, &fonts);
    if (status) *status = s;
    if (s != LP_OK) return rows;
    for (int i = 0; i < lp_fonts_count(fonts); ++i) {
        lp_font f;
        lp_font_init(&f);
        if (lp_fonts_get(fonts, i, &f) != LP_OK) break;
        rows.push_back({f.name, f.substitute, f.encoding, f.subset, f.embedded, f.composite, f.substitute_available,
                        f.page, f.type});
    }
    lp_fonts_close(fonts);
    return rows;
}

// Two pages; fonts in page resources, a form XObject, an annotation appearance, a Type3 font's resources and
// the form's default resources; some shared between pages, some broken.
std::string fontsPdf() {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [] /DR << /Font << /ZaDb 20 0 R /Helv 5 0 R >> >> "
          ">> >>");                                                                                       // 1
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>");                                            // 2
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [9 0 R] "                          // 3
          "/Resources << /Font << /F1 5 0 R /F2 6 0 R /F3 7 0 R >> /XObject << /X 8 0 R >> >> >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "                                          // 4
          "/Resources << /Font << /F1 5 0 R /T3 10 0 R /C 11 0 R /Bad 13 0 R /Bad2 14 0 R /N 42 /R 99 0 R >> "
          "/XObject << /Self 8 0 R /Img 25 0 R >> >> >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>");           // 5
    b.add("<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Arial-BoldMT /FontDescriptor 15 0 R "      // 6
          "/Encoding << /BaseEncoding /WinAnsiEncoding /Differences [32 /space] >> >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /QRSTUV+Minion#20Pro /FontDescriptor 23 0 R "         // 7
          "/Encoding << /BaseEncoding /MacRomanEncoding >> >>");
    b.add(streamObj("/Type /XObject /Subtype /Form /BBox [0 0 10 10] "                                    // 8
                    "/Resources << /Font << /FX 17 0 R >> /XObject << /Again 8 0 R >> >>",
                    ""));
    b.add("<< /Type /Annot /Subtype /FreeText /Rect [0 0 50 20] /AP << /N 18 0 R /D << /On 18 0 R >> >> >>");  // 9
    b.add("<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1 1] /FontMatrix [1 0 0 1 0 0] /CharProcs << >> "  // 10
          "/Encoding << /Differences [0 /a] >> /Resources << /Font << /Inner 21 0 R /Back 10 0 R >> >> >>");
    b.add("<< /Type /Font /Subtype /Type0 /BaseFont /GHIJKL+MSGothic /Encoding /Identity-H "              // 11
          "/DescendantFonts [12 0 R] >>");
    b.add("<< /Type /Font /Subtype /CIDFontType2 /BaseFont /GHIJKL+MSGothic /FontDescriptor 22 0 R >>");  // 12
    b.add("<< /Type /Font /Subtype /Type1 >>");                                                           // 13
    b.add("<< /Type /Font /Subtype 42 /BaseFont 7 /FontDescriptor (x) /Encoding [1 2] "                   // 14
          "/DescendantFonts 3 >>");
    b.add("<< /Type /FontDescriptor /FontName /ABCDEF+Arial-BoldMT /Flags 32 /FontFile2 16 0 R >>");      // 15
    b.add(streamObj("", "not a font program"));                                                          // 16
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");                                        // 17
    b.add(streamObj("/BBox [0 0 50 20] /Resources << /Font << /FA 19 0 R >> >>", ""));                    // 18
    b.add("<< /Type /Font /Subtype /TrueType /BaseFont /Times-Italic /FontDescriptor << /Flags 98 >> >>");  // 19
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >>");                                   // 20
    b.add("<< /Type /Font /Subtype /MMType1 /BaseFont /Ab+Symbol >>");                                    // 21
    b.add("<< /Type /FontDescriptor /FontName /GHIJKL+MSGothic /Flags 4 /FontFile2 16 0 R >>");           // 22
    b.add("<< /Type /FontDescriptor /FontName /QRSTUV+Minion#20Pro /FontFile3 24 0 R >>");                // 23
    b.add(streamObj("/Subtype /OpenType", "otf"));                                                        // 24
    b.add(streamObj("/Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray "          // 25
                    "/BitsPerComponent 8",
                    "\x7f"));
    return b.build();
}

}  // namespace

TEST_CASE("fonts: every font of the document once, with its type, embedding and encoding") {
    Doc d(fontsPdf(), LEYENDA_TEST_FONT_DIR);
    CHECK(d.doc != nullptr);
    lp_status s = LP_ERR_FORMAT;
    const std::vector<FontRow> f = fontsOf(d.doc, &s);
    CHECK_EQ(s, LP_OK);
    CHECK_EQ(f.size(), size_t(11));
    if (f.size() != 11) return;

    // page 1: its resources, then the form XObject's, then the annotation appearance's
    CHECK(f[0].name == "Helvetica" && f[0].type == LP_FONT_TYPE_TYPE1 && !f[0].embedded && !f[0].subset);
    CHECK(f[0].substitute == "texgyreheros-regular" && f[0].available == 1);
    CHECK(f[0].encoding == "WinAnsiEncoding" && f[0].page == 0);

    CHECK(f[1].name == "Arial-BoldMT" && f[1].subset && f[1].embedded && f[1].type == LP_FONT_TYPE_TRUETYPE);
    CHECK(f[1].substitute.empty() && f[1].available == 0 && f[1].encoding == "custom");

    CHECK(f[2].name == "Minion Pro" && f[2].subset && f[2].embedded && f[2].type == LP_FONT_TYPE_OPENTYPE);
    CHECK_EQ(f[2].encoding, std::string("MacRomanEncoding"));

    CHECK(f[3].name == "Courier" && f[3].page == 0 && !f[3].embedded);  // only in a form XObject
    CHECK_EQ(f[3].substitute, std::string("LiberationMono-Regular"));
    CHECK(f[3].encoding.empty());

    CHECK(f[4].name == "Times-Italic" && f[4].page == 0);  // only in an annotation appearance
    CHECK_EQ(f[4].substitute, std::string("texgyretermes-italic"));

    // page 2: Helvetica again is not repeated; the Type3 font, then the font its glyphs use
    CHECK(f[5].type == LP_FONT_TYPE_TYPE3 && f[5].embedded && f[5].name.empty() && f[5].page == 1);
    CHECK(f[5].substitute.empty() && f[5].encoding == "custom");
    CHECK(f[6].name == "Ab+Symbol" && !f[6].subset && f[6].type == LP_FONT_TYPE_MMTYPE1);  // not a subset prefix

    CHECK(f[7].name == "MSGothic" && f[7].subset && f[7].composite && f[7].type == LP_FONT_TYPE_CID_TYPE2);
    CHECK(f[7].embedded && f[7].encoding == "Identity-H");

    // broken dictionaries: listed, without crashing
    CHECK(f[8].name.empty() && f[8].type == LP_FONT_TYPE_TYPE1 && !f[8].embedded);
    CHECK_EQ(f[8].substitute, std::string("texgyreheros-regular"));
    CHECK(f[9].name.empty() && f[9].type == LP_FONT_TYPE_UNKNOWN && !f[9].embedded && f[9].encoding.empty());

    // only in the form's default resources
    CHECK(f[10].name == "ZapfDingbats" && f[10].page == -1);
}

TEST_CASE("fonts: substitutes that are not available, a composite font without a descendant") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
          "/Resources << /Font << /A 4 0 R /B 5 0 R /C 6 0 R >> >> >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-BoldOblique >>");
    b.add("<< /Type /Font /Subtype /Type0 /BaseFont /KozMin /Encoding /UniJIS-UCS2-H >>");
    b.add("<< /Type /Font /Subtype /Type0 /BaseFont /X /Encoding 7 0 R /DescendantFonts [8 0 R] >>");
    b.add(streamObj("/Type /CMap /CMapName /Custom-H", "begincmap endcmap"));
    b.add("<< /Type /Font /Subtype /CIDFontType0 /BaseFont /X /FontDescriptor << /Flags 1 >> >>");
    Doc d(b.build(), nullptr);  // no substitute font directory
    const std::vector<FontRow> f = fontsOf(d.doc);
    CHECK_EQ(f.size(), size_t(3));
    if (f.size() != 3) return;
    CHECK(f[0].substitute == "texgyreheros-bolditalic" && f[0].available == 0);
    CHECK(f[1].type == LP_FONT_TYPE_TYPE0 && f[1].composite && !f[1].embedded && f[1].encoding == "UniJIS-UCS2-H");
    CHECK(f[2].type == LP_FONT_TYPE_CID_TYPE0 && f[2].encoding == "Custom-H");
    CHECK_EQ(f[2].substitute, std::string("LiberationMono-Regular"));  // fixed pitch by its flags
}

TEST_CASE("fonts: installed fonts unless the context turns them off") {
    // Helvetica is installed on Apple systems; elsewhere installed fonts are not looked up yet.
    const std::string pdf = fontsPdf();
    for (int on : {0, 1, 2}) {  // off, on, as the options come
        lp_context_options o;
        lp_context_options_init(&o);
        o.font_dir = LEYENDA_TEST_FONT_DIR;
        if (on < 2) o.system_fonts = on;
        else CHECK_EQ(o.system_fonts, 1);
        lp_context* ctx = nullptr;
        lp_document* doc = nullptr;
        CHECK(lp_context_create(&o, &ctx) == LP_OK);
        CHECK(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK);
        lp_fonts* fonts = nullptr;
        CHECK(lp_document_fonts(doc, nullptr, &fonts) == LP_OK);
        if (!fonts) return;
        bool seen = false;
        for (int i = 0; i < lp_fonts_count(fonts); ++i) {
            lp_font f;
            lp_font_init(&f);
            if (lp_fonts_get(fonts, i, &f) != LP_OK || std::string(f.name) != "Helvetica") continue;
            seen = true;
#if defined(__APPLE__)
            const bool installed = on != 0;
#else
            const bool installed = false;
#endif
            CHECK_EQ(f.substitute_installed, installed ? 1 : 0);
            CHECK(f.substitute_available);
            if (installed) CHECK_EQ(std::string(f.substitute).rfind("Helvetica", 0), size_t(0));
            else CHECK_EQ(std::string(f.substitute), std::string("texgyreheros-regular"));
        }
        CHECK(seen);
        lp_fonts_close(fonts);
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
}

TEST_CASE("fonts: codes WinAnsiEncoding leaves unused show a bullet") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Contents 4 0 R "
          "/Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica "
          "/Encoding /WinAnsiEncoding >> >> >> >>");
    b.add(streamObj("", "BT /F1 16 Tf 2 4 Td <818D8F909D95> Tj ET"));
    Doc d(b.build(), LEYENDA_TEST_FONT_DIR);
    lp_page* page = nullptr;
    CHECK(lp_page_load(d.doc, 0, nullptr, &page) == LP_OK);
    if (!page) return;
    lp_text* t = nullptr;
    CHECK(lp_page_text(page, &t) == LP_OK);
    char buf[64] = {};
    lp_text_utf8(t, 0, lp_text_count(t), buf, sizeof buf);
    CHECK_EQ(std::string(buf), std::string("\u2022\u2022\u2022\u2022\u2022\u2022"));
    lp_text_close(t);
    // Each drawn: a dark dot in the middle of its advance.
    std::vector<uint8_t> px(40 * 20 * 4);
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {1, 0, 0, -1, 0, 20};
    for (int i = 0; i < 6; ++i) rp.matrix[i] = m[i];
    lp_bitmap bm = {px.data(), 40, 20, 40 * 4, LP_RGBA8};
    CHECK(lp_page_render(page, &rp, &bm) == LP_OK);
    int dark = 0;
    for (size_t i = 0; i < px.size(); i += 4) dark += px[i] < 128;
    CHECK(dark >= 6);
    lp_page_close(page);
}

TEST_CASE("fonts: many pages sharing resources, cancellation, arguments and threads") {
    PdfBuilder b;
    const int pages = 300;
    std::string kids;
    for (int i = 0; i < pages; ++i) kids += std::to_string(4 + i) + " 0 R ";
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pages) + " >>");
    b.add("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");  // 3: on every page
    for (int i = 0; i < pages; ++i) {
        const std::string last = i == pages - 1 ? " /L << /Type /Font /Subtype /Type1 /BaseFont /Last >>" : "";
        b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] /Resources << /Font << /F 3 0 R" + last +
              " >> >> >>");
    }
    Doc d(b.build(), nullptr);
    std::vector<FontRow> f = fontsOf(d.doc);
    CHECK_EQ(f.size(), size_t(2));
    if (f.size() == 2) CHECK(f[0].page == 0 && f[1].name == "Last" && f[1].page == pages - 1);

    lp_cancel* cancel = nullptr;
    CHECK_EQ(lp_cancel_create(&cancel), LP_OK);
    lp_cancel_fire(cancel);
    static char sentinel;
    lp_fonts* const untouched = reinterpret_cast<lp_fonts*>(&sentinel);
    lp_fonts* out = untouched;
    CHECK_EQ(lp_document_fonts(d.doc, cancel, &out), LP_ERR_CANCELLED);
    CHECK(out == untouched);
    lp_cancel_reset(cancel);
    out = nullptr;
    CHECK_EQ(lp_document_fonts(d.doc, cancel, &out), LP_OK);
    CHECK_EQ(lp_fonts_count(out), 2);
    lp_font x;
    lp_font_init(&x);
    CHECK_EQ(lp_fonts_get(out, 2, &x), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_fonts_get(out, -1, &x), LP_ERR_ARGUMENT);
    x.size = 4;
    CHECK_EQ(lp_fonts_get(out, 0, &x), LP_ERR_ARGUMENT);
    lp_fonts_close(out);
    lp_cancel_destroy(cancel);
    CHECK_EQ(lp_document_fonts(nullptr, nullptr, &out), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_document_fonts(d.doc, nullptr, nullptr), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_fonts_count(nullptr), 0);
    lp_fonts_close(nullptr);

    // the same document from several threads at once
    std::vector<std::thread> threads;
    std::vector<size_t> counts(4, 0);
    for (size_t t = 0; t < counts.size(); ++t)
        threads.emplace_back([&d, &counts, t] { counts[t] = fontsOf(d.doc).size(); });
    for (std::thread& th : threads) th.join();
    for (size_t c : counts) CHECK_EQ(c, size_t(2));
}

namespace {

lp_form_info formInfo(const std::string& catalogExtra, const std::vector<std::string>& more) {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R " + catalogExtra + " >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>");
    for (const std::string& o : more) b.add(o);
    Doc d(b.build(), nullptr);
    lp_form_info info;
    lp_form_info_init(&info);
    info.xfa = -1;
    if (lp_document_form_info(d.doc, &info) != LP_OK) info.xfa = -2;
    return info;
}

}  // namespace

TEST_CASE("form report: XFA only, hybrid and none") {
    const std::string xfa = streamObj("", "<xdp:xdp/>");
    const std::string field = "<< /FT /Tx /T (a) /Subtype /Widget /Rect [0 0 10 10] /P 3 0 R >>";

    lp_form_info i = formInfo("", {});
    CHECK(i.xfa == LP_XFA_NONE && !i.needs_rendering && !i.has_calculations && !i.has_scripts && i.field_count == 0);

    i = formInfo("/NeedsRendering true /AcroForm << /Fields [5 0 R] /XFA 4 0 R >>", {xfa, field});
    CHECK(i.xfa == LP_XFA_ONLY && i.needs_rendering && i.field_count == 1);

    i = formInfo("/AcroForm << /Fields [] /XFA [(template) 4 0 R] >>", {xfa});
    CHECK(i.xfa == LP_XFA_ONLY && !i.needs_rendering);

    i = formInfo("/AcroForm << /XFA 4 0 R >>", {xfa});  // no /Fields at all
    CHECK_EQ(i.xfa, LP_XFA_ONLY);

    i = formInfo("/NeedsRendering false /AcroForm << /Fields [5 0 R] /XFA [(template) 4 0 R] >>", {xfa, field});
    CHECK(i.xfa == LP_XFA_HYBRID && i.field_count == 1);

    i = formInfo("/AcroForm << /Fields [4 0 R] >>", {field});
    CHECK(i.xfa == LP_XFA_NONE && i.field_count == 1);

    // broken entries
    i = formInfo("/NeedsRendering 1 /AcroForm << /Fields 7 /XFA 12 /CO (x) >>", {});
    CHECK(i.xfa == LP_XFA_NONE && !i.needs_rendering && !i.has_calculations && i.field_count == 0);
    i = formInfo("/AcroForm 5", {});
    CHECK(i.xfa == LP_XFA_NONE && i.field_count == 0);
    i = formInfo("/AcroForm << /Fields [4 0 R 4 0 R] >>", {"<< /T (loop) /Kids [4 0 R] >>"});
    CHECK_EQ(i.xfa, LP_XFA_NONE);

    lp_form_info bad;
    lp_form_info_init(&bad);
    bad.size = 4;
    CHECK_EQ(lp_document_form_info(nullptr, &bad), LP_ERR_ARGUMENT);
}

TEST_CASE("form report: calculation and other scripts, per field") {
    const std::string js = "<< /S /JavaScript /JS (AFSimple_Calculate\\(\"SUM\", [\"a\"]\\);) >>";
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R 5 0 R 6 0 R 7 0 R] >> >>");  // 1
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");                                             // 2
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R 5 0 R 8 0 R 7 0 R] >>");  // 3
    b.add("<< /FT /Tx /T (total) /Subtype /Widget /Rect [0 0 10 10] /AA << /C " + js + " >> >>");  // 4
    b.add("<< /FT /Tx /T (date) /Subtype /Widget /Rect [0 20 10 30] "                               // 5
          "/AA << /F << /S /JavaScript /JS (AFDate_FormatEx\\(\"dd/mm/yyyy\"\\);) >> >> >>");
    b.add("<< /FT /Tx /T (parent) /Kids [8 0 R] >>");                                               // 6
    b.add("<< /FT /Tx /T (plain) /Subtype /Widget /Rect [0 40 10 50] /AA << /K 9 /C (x) >> >>");    // 7
    b.add("<< /Parent 6 0 R /Subtype /Widget /Rect [0 60 10 70] /AA << /V << /JS (1) >> >> >>");     // 8
    Doc d(b.build(), nullptr);

    lp_form_info info;
    lp_form_info_init(&info);
    CHECK_EQ(lp_document_form_info(d.doc, &info), LP_OK);
    CHECK(info.xfa == LP_XFA_NONE && info.has_calculations && info.has_scripts && info.field_count == 4);
    CHECK(!info.has_document_scripts);  // field value scripts only

    lp_form* f = nullptr;
    CHECK_EQ(lp_document_form(d.doc, &f), LP_OK);
    CHECK_EQ(lp_form_count(f), 4);
    lp_field x;
    lp_field_init(&x);
    CHECK(lp_form_get(f, 0, &x) == LP_OK && x.has_calculation && !x.has_scripts);
    CHECK(lp_form_get(f, 1, &x) == LP_OK && !x.has_calculation && x.has_scripts);
    CHECK(lp_form_get(f, 2, &x) == LP_OK && !x.has_calculation && x.has_scripts);  // on its widget
    CHECK(lp_form_get(f, 3, &x) == LP_OK && !x.has_calculation && !x.has_scripts);  // malformed actions
    lp_form_close(f);

    // a calculation order alone
    const lp_form_info co = formInfo("/AcroForm << /Fields [4 0 R] /CO [4 0 R] >>",
                                     {"<< /FT /Tx /T (a) /Subtype /Widget /Rect [0 0 10 10] >>"});
    CHECK(co.has_calculations && !co.has_scripts);
}

namespace {

// Form report of a one-page document whose page has 'pageExtra' and annotations 5.. ('annots'); 4 is free.
lp_form_info pageScripts(const std::string& pageExtra, const std::vector<std::string>& annots) {
    PdfBuilder b;
    std::string refs;
    for (size_t i = 0; i < annots.size(); ++i) refs += std::to_string(5 + i) + " 0 R ";
    b.add("<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [" + refs + "] " + pageExtra + " >>");
    b.add("<< >>");
    for (const std::string& o : annots) b.add(o);
    Doc d(b.build(), nullptr);
    lp_form_info info;
    lp_form_info_init(&info);
    if (lp_document_form_info(d.doc, &info) != LP_OK) info.xfa = -2;
    return info;
}

}  // namespace

TEST_CASE("form report: JavaScript outside field values") {
    const std::string js = "<< /S /JavaScript /JS (app.alert\\(1\\);) >>";
    CHECK(!formInfo("", {}).has_document_scripts);
    // document-level scripts, without a form
    lp_form_info i = formInfo("/Names << /JavaScript << /Names [(init) 4 0 R] >> >>", {js});
    CHECK(i.has_document_scripts && i.xfa == LP_XFA_NONE && i.field_count == 0);
    CHECK(!formInfo("/Names << /JavaScript << /Names [] >> >>", {}).has_document_scripts);
    CHECK(formInfo("/Names << /JavaScript << /Kids [4 0 R] >> >>", {"<< /Names [(a) 5 0 R] >>", js})
              .has_document_scripts);
    // the open action, directly or later in its chain; document actions
    CHECK(formInfo("/OpenAction 4 0 R", {js}).has_document_scripts);
    CHECK(formInfo("/OpenAction << /S /GoTo /D [3 0 R /Fit] /Next [5 0 R 4 0 R] >>",
                   {js, "<< /S /Named /N /NextPage >>"})
              .has_document_scripts);
    CHECK(!formInfo("/OpenAction [3 0 R /Fit]", {}).has_document_scripts);
    CHECK(!formInfo("/OpenAction 4 0 R", {"<< /S /GoTo /D [3 0 R /Fit] /Next 4 0 R >>"}).has_document_scripts);
    CHECK(formInfo("/AA << /WC 4 0 R >>", {js}).has_document_scripts);
    // bookmarks
    CHECK(formInfo("/Outlines << /First 4 0 R /Last 4 0 R >>", {"<< /Title (a) /A " + js + " >>"})
              .has_document_scripts);
    // page actions, a push button, a link, a widget's mouse action; field value actions do not count
    CHECK(pageScripts("/AA << /O " + js + " >>", {}).has_document_scripts);
    CHECK(pageScripts("", {"<< /Subtype /Widget /FT /Btn /Ff 65536 /Rect [0 0 9 9] /A " + js + " >>"})
              .has_document_scripts);
    CHECK(pageScripts("", {"<< /Subtype /Link /Rect [0 0 9 9] /A << /S /URI /URI (x) /Next " + js + " >> >>"})
              .has_document_scripts);
    CHECK(pageScripts("", {"<< /Subtype /Widget /Rect [0 0 9 9] /AA << /U " + js + " >> >>"}).has_document_scripts);
    CHECK(!pageScripts("", {"<< /Subtype /Widget /Rect [0 0 9 9] /AA << /K " + js + " /F " + js + " >> >>"})
               .has_document_scripts);
    CHECK(!pageScripts("", {"<< /Subtype /Link /Rect [0 0 9 9] /A << /S /URI /URI (x) >> >>", "7"})
               .has_document_scripts);
}

namespace {

// ---- signatures --------------------------------------------------------------------------------------

std::string der(uint8_t tag, const std::string& body) {
    std::string out(1, char(tag));
    if (body.size() < 128) {
        out += char(body.size());
    } else {
        std::string len;
        for (size_t n = body.size(); n; n >>= 8) len.insert(len.begin(), char(n & 0xff));
        out += char(0x80 | len.size());
        out += len;
    }
    return out + body;
}
std::string seq(const std::string& b) { return der(0x30, b); }
std::string oid(std::initializer_list<int> bytes) {
    std::string s;
    for (int b : bytes) s += char(b);
    return der(0x06, s);
}
std::string commonName(const std::string& cn) { return seq(der(0x31, seq(oid({0x55, 0x04, 0x03}) + der(0x0c, cn)))); }
std::string certificate(int serial, const std::string& issuer, const std::string& subject) {
    const std::string alg = seq(oid({0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b}));
    const std::string tbs = seq(der(0xa0, der(0x02, "\x02")) + der(0x02, std::string(1, char(serial))) + alg +
                                commonName(issuer) + seq(der(0x17, "260101000000Z") + der(0x17, "300101000000Z")) +
                                commonName(subject) + seq(alg + der(0x03, std::string("\0", 1))));
    return seq(tbs + alg + der(0x03, std::string("\0", 1)));
}
// A CMS SignedData with a CA certificate, the signer's certificate (serial 5) and a signing time.
std::string cms(const std::string& signer, const std::string& utcTime) {
    const std::string alg = seq(oid({0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01}));
    const std::string attrs = der(0xa0, seq(oid({0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x05}) +
                                            der(0x31, der(0x17, utcTime))));
    const std::string si = seq(der(0x02, "\x01") + seq(commonName("Test CA") + der(0x02, "\x05")) + alg + attrs +
                               alg + der(0x04, "sig"));
    const std::string sd = seq(der(0x02, "\x01") + der(0x31, alg) +
                               seq(oid({0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x01})) +
                               der(0xa0, certificate(1, "Test CA", "Test CA") + certificate(5, "Test CA", signer)) +
                               der(0x31, si));
    return seq(oid({0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x02}) + der(0xa0, sd));
}
std::string hex(const std::string& b) {
    static const char* d = "0123456789ABCDEF";
    std::string h;
    for (unsigned char c : b) h += {d[c >> 4], d[c & 15]};
    return h;
}

// A signature dictionary whose byte range is filled in by update().
std::string sigValue(const std::string& extra, const std::string& contents) {
    return "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached " + extra +
           " /ByteRange [0000000000 0000000000 0000000000 0000000000] /Contents <" + hex(contents) + "0000> >>";
}

// Appends an incremental update; a byte range placeholder in it is set to cover the file up to the update's end.
void update(std::string& pdf, const std::vector<std::pair<int, std::string>>& objects, int size) {
    const size_t sx = pdf.rfind("startxref");
    const long prev = std::stol(pdf.substr(sx + 9));
    std::vector<std::pair<int, size_t>> offs;
    for (const auto& [num, body] : objects) {
        offs.emplace_back(num, pdf.size());
        pdf += std::to_string(num) + " 0 obj\n" + body + "\nendobj\n";
    }
    const size_t xref = pdf.size();
    pdf += "xref\n";
    for (const auto& [num, off] : offs) {
        char e[48];
        std::snprintf(e, sizeof e, "%d 1\n%010zu 00000 n \n", num, off);
        pdf += e;
    }
    pdf += "trailer\n<< /Size " + std::to_string(size) + " /Root 1 0 R /Prev " + std::to_string(prev) +
           " >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
    const size_t br = pdf.find("/ByteRange [0000000000", offs.front().second);
    if (br == std::string::npos) return;
    const size_t c0 = pdf.find("/Contents <", br) + 10, c1 = pdf.find('>', c0) + 1;
    char r[64];
    std::snprintf(r, sizeof r, "[%010zu %010zu %010zu %010zu]", size_t(0), c0, c1, pdf.size() - c1);
    pdf.replace(br + 11, 45, r);
}

struct SigRow {
    lp_signature s;
    std::string field, signer, time;
    std::vector<lp_signature_widget> widgets;
};

std::vector<SigRow> signaturesOf(const std::string& pdf, int* revisions = nullptr) {
    std::vector<SigRow> rows;
    Doc d(pdf, nullptr);
    lp_signatures* s = nullptr;
    if (!d.doc || lp_document_signatures(d.doc, &s) != LP_OK) return rows;
    if (revisions) *revisions = lp_signatures_revision_count(s);
    for (int i = 0; i < lp_signatures_count(s); ++i) {
        SigRow r;
        lp_signature_init(&r.s);
        lp_signatures_get(s, i, &r.s);
        r.field = r.s.field_name, r.signer = r.s.signer, r.time = r.s.time;
        for (int k = 0; k < r.s.widget_count; ++k) {
            lp_signature_widget w;
            lp_signature_widget_init(&w);
            lp_signatures_widget(s, i, k, &w);
            r.widgets.push_back(w);
        }
        rows.push_back(std::move(r));
    }
    lp_signatures_close(s);
    return rows;
}

std::string signedBase(const std::string& catalogExtra = "") {
    PdfBuilder b;
    b.add("<< /Type /Catalog /Pages 2 0 R /AcroForm 5 0 R " + catalogExtra + " >>");
    b.add("<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    b.add("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R /Annots [6 0 R 7 0 R] >>");
    b.add(streamObj("", "0 0 m 100 100 l S"));
    b.add("<< /Fields [6 0 R 7 0 R] >>");
    b.add("<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R >>");
    b.add("<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R >>");
    return b.build();
}

}  // namespace

TEST_CASE("signatures: signer from the certificate, a stamp drawn after signing, a widget the form misses") {
    std::string pdf = signedBase();
    update(pdf, {{6, "<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R /V 8 0 R >>"},
                 {8, sigValue("/Reason (Design)", cms("Arquitecta de Prueba", "261218091500Z"))}},
           9);
    int revs = 0;
    auto rows = signaturesOf(pdf, &revs);
    CHECK_EQ(revs, 2);
    CHECK_EQ(rows.size(), 1u);
    if (rows.size() != 1) return;
    CHECK(rows[0].field == "Author");
    CHECK(rows[0].signer == "Arquitecta de Prueba");  // the signer's certificate, not the CA's
    CHECK(rows[0].time == "D:20261218091500Z");
    CHECK_EQ(rows[0].s.kind, LP_SIGNATURE_APPROVAL);
    CHECK(rows[0].s.byte_range_ok && rows[0].s.covers_revision);
    CHECK_EQ(rows[0].s.revision, 1);
    CHECK_EQ(rows[0].s.verdict, LP_SIGNATURE_UNCHANGED);
    CHECK(rows[0].widgets.size() == 1 && rows[0].widgets[0].page == 0 && !rows[0].widgets[0].visible);

    // A field filled in: allowed after an approval signature.
    update(pdf, {{7, "<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R /V (Ana) >>"}}, 9);
    rows = signaturesOf(pdf);
    CHECK(rows.size() == 1 && rows[0].s.changes == LP_SIGNATURE_CHANGED_FORM &&
          rows[0].s.verdict == LP_SIGNATURE_CHANGED_ALLOWED);

    // A stamp drawn into the page content, and a signature whose field only the page lists.
    update(pdf, {{4, streamObj("", "0 0 m 100 100 l S 150 10 40 20 re f")},
                 {3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R "
                     "/Annots [6 0 R 7 0 R 9 0 R] >>"},
                 {9, "<< /FT /Sig /T (Visado) /Subtype /Widget /Rect [150 10 190 30] /P 3 0 R /V 10 0 R >>"},
                 {10, sigValue("/Name (Colegio) /M (D:20261218101500+01'00')", cms("Otro", "261218100000Z"))}},
           11);
    rows = signaturesOf(pdf, &revs);
    CHECK_EQ(revs, 4);
    CHECK_EQ(rows.size(), 2u);
    if (rows.size() != 2) return;
    CHECK(rows[0].s.changes == (LP_SIGNATURE_CHANGED_FORM | LP_SIGNATURE_CHANGED_SIGNATURES | LP_SIGNATURE_CHANGED_CONTENT));
    CHECK_EQ(rows[0].s.verdict, LP_SIGNATURE_CHANGED_NOT_ALLOWED);
    CHECK(rows[1].field == "Visado" && rows[1].s.source == LP_SIGNATURE_FROM_PAGE);
    CHECK(rows[1].signer == "Colegio" && rows[1].time == "D:20261218101500+01'00'");  // as the dictionary says
    CHECK(rows[1].s.revision == 3 && rows[1].s.verdict == LP_SIGNATURE_UNCHANGED);
    CHECK(rows[1].widgets.size() == 1 && rows[1].widgets[0].visible && rows[1].widgets[0].x1 == 190);
}

TEST_CASE("signatures: certification levels, usage rights and damaged byte ranges") {
    // Certification allowing form filling (P 2), then a field filled in, then an annotation added.
    std::string pdf = signedBase("/Perms << /DocMDP 8 0 R /UR3 9 0 R >>");
    const std::string mdp = "/Reference [<< /Type /SigRef /TransformMethod /DocMDP /TransformParams << /P 2 >> >>]";
    update(pdf, {{6, "<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R /V 8 0 R >>"},
                 {8, sigValue(mdp, cms("Autor", "261218091500Z"))},
                 {9, "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /Name (Rights) "
                     "/ByteRange [0 1 2 3] /Contents <00> >>"}},
           10);
    update(pdf, {{7, "<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R /V (Ana) >>"}}, 10);
    auto rows = signaturesOf(pdf);
    CHECK_EQ(rows.size(), 2u);
    if (rows.size() != 2) return;
    CHECK(rows[0].s.kind == LP_SIGNATURE_CERTIFICATION && rows[0].s.mdp_level == 2);
    CHECK(rows[0].s.changes == LP_SIGNATURE_CHANGED_FORM && rows[0].s.verdict == LP_SIGNATURE_CHANGED_ALLOWED);
    CHECK(rows[1].s.kind == LP_SIGNATURE_USAGE_RIGHTS && rows[1].s.source == LP_SIGNATURE_FROM_PERMS);
    CHECK(rows[1].signer == "Rights" && !rows[1].s.byte_range_ok && rows[1].s.revision == -1);

    update(pdf, {{3, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R "
                     "/Annots [6 0 R 7 0 R 10 0 R] >>"},
                 {10, "<< /Type /Annot /Subtype /Text /Rect [0 0 20 20] /Contents (Note) >>"}},
           11);
    rows = signaturesOf(pdf);
    CHECK(!rows.empty() && rows[0].s.changes == (LP_SIGNATURE_CHANGED_FORM | LP_SIGNATURE_CHANGED_ANNOTATIONS) &&
          rows[0].s.verdict == LP_SIGNATURE_CHANGED_NOT_ALLOWED);  // P 2 does not allow annotations

    // An unsigned document has no signatures; an unsigned field is listed last, without a revision.
    CHECK(signaturesOf(signedBase()).size() == 1 && signaturesOf(signedBase())[0].s.is_signed == 0);
}

namespace {

std::vector<lp_revision> revisionsOf(lp_document* d) {
    std::vector<lp_revision> out;
    lp_revisions* r = nullptr;
    if (lp_document_revisions(d, &r) != LP_OK) return out;
    for (int i = 0; i < lp_revisions_count(r); ++i) {
        lp_revision x;
        lp_revision_init(&x);
        lp_revisions_get(r, i, &x);
        out.push_back(x);
    }
    lp_revisions_close(r);
    return out;
}

// The value of the field named 'name'; "?" when there is no such field.
std::string fieldValue(lp_document* d, const char* name) {
    std::string v = "?";
    lp_form* f = nullptr;
    if (lp_document_form(d, &f) != LP_OK) return v;
    for (int i = 0; i < lp_form_count(f); ++i) {
        lp_field x;
        lp_field_init(&x);
        if (lp_form_get(f, i, &x) == LP_OK && std::string(x.name) == name) v = x.value;
    }
    lp_form_close(f);
    return v;
}

}  // namespace

TEST_CASE("revisions: listed oldest first and opened as they were") {
    std::string pdf = signedBase();
    const size_t original = pdf.size();
    update(pdf, {{6, "<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R /V 8 0 R >>"},
                 {8, sigValue("", cms("Autor", "261218091500Z"))}},
           9);
    const size_t signedEnd = pdf.size();
    update(pdf, {{7, "<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R /V (Ana) >>"}}, 9);
    // that update also marks object 9 free
    pdf.insert(pdf.rfind("trailer"), "9 1\n0000000000 00001 f \n");
    pdf += "trailing bytes\n";

    lp_context* ctx = nullptr;
    lp_context_create(nullptr, &ctx);
    lp_document* doc = nullptr;
    CHECK_EQ(lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc), LP_OK);
    const auto revs = revisionsOf(doc);
    CHECK_EQ(revs.size(), 3u);
    if (revs.size() == 3) {
        CHECK(revs[0].length == original && revs[0].objects == 7 && revs[0].freed == 0);
        CHECK(revs[1].length == signedEnd && revs[1].objects == 2 && revs[1].freed == 0);
        CHECK(revs[2].length == pdf.size() - 15 && revs[2].objects == 1 && revs[2].freed == 1);
    }
    CHECK(fieldValue(doc, "Name") == "Ana");

    // What the author signed: the field still empty, the signature there.
    lp_document* atSigned = nullptr;
    CHECK_EQ(lp_document_open_revision(doc, 1, nullptr, &atSigned), LP_OK);
    lp_document* first = nullptr;
    CHECK_EQ(lp_document_open_revision(doc, 0, nullptr, &first), LP_OK);
    lp_document_close(doc);  // the revisions keep the bytes alive
    CHECK(fieldValue(atSigned, "Name") == "");
    CHECK_EQ(revisionsOf(atSigned).size(), 2u);
    lp_signatures* s = nullptr;
    CHECK_EQ(lp_document_signatures(atSigned, &s), LP_OK);
    lp_signature g;
    lp_signature_init(&g);
    CHECK(lp_signatures_get(s, 0, &g) == LP_OK && g.revision == 1 && g.covers_revision &&
          g.verdict == LP_SIGNATURE_UNCHANGED);
    lp_signatures_close(s);
    CHECK(revisionsOf(first).size() == 1 && fieldValue(first, "Name") == "");
    lp_document* none = nullptr;
    CHECK_EQ(lp_document_open_revision(first, 1, nullptr, &none), LP_ERR_ARGUMENT);
    CHECK_EQ(lp_document_open_revision(first, -1, nullptr, &none), LP_ERR_ARGUMENT);
    lp_document_close(atSigned);
    lp_document_close(first);

    // A file whose cross-reference was rebuilt has no revisions.
    std::string broken = signedBase();
    broken.replace(broken.rfind("startxref") + 10, 3, "999");
    lp_document* rebuilt = nullptr;
    CHECK_EQ(lp_document_open_memory(ctx, broken.data(), broken.size(), nullptr, nullptr, nullptr, &rebuilt), LP_OK);
    CHECK(revisionsOf(rebuilt).empty());
    CHECK_EQ(lp_document_open_revision(rebuilt, 0, nullptr, &none), LP_ERR_ARGUMENT);
    lp_document_close(rebuilt);
    lp_context_destroy(ctx);
}
