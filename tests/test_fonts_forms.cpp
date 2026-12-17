// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API: the document's fonts, and the form report (XFA, calculation and other scripts).
#include <laminapdf/laminapdf.h>

#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "pdf_builder.h"

using namespace lamina::test;

#ifndef LAMINA_TEST_FONT_DIR
#define LAMINA_TEST_FONT_DIR "fonts"
#endif

namespace {

struct Doc {
    lp_context* ctx = nullptr;
    lp_document* doc = nullptr;
    std::string bytes;
    Doc(std::string pdf, const char* fontDir) : bytes(std::move(pdf)) {
        lp_context_options o;
        lp_context_options_init(&o);
        o.font_dir = fontDir;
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
    Doc d(fontsPdf(), LAMINA_TEST_FONT_DIR);
    CHECK(d.doc != nullptr);
    lp_status s = LP_ERR_FORMAT;
    const std::vector<FontRow> f = fontsOf(d.doc, &s);
    CHECK_EQ(s, LP_OK);
    CHECK_EQ(f.size(), size_t(11));
    if (f.size() != 11) return;

    // page 1: its resources, then the form XObject's, then the annotation appearance's
    CHECK(f[0].name == "Helvetica" && f[0].type == LP_FONT_TYPE_TYPE1 && !f[0].embedded && !f[0].subset);
    CHECK(f[0].substitute == "LiberationSans-Regular" && f[0].available == 1);
    CHECK(f[0].encoding == "WinAnsiEncoding" && f[0].page == 0);

    CHECK(f[1].name == "Arial-BoldMT" && f[1].subset && f[1].embedded && f[1].type == LP_FONT_TYPE_TRUETYPE);
    CHECK(f[1].substitute.empty() && f[1].available == 0 && f[1].encoding == "custom");

    CHECK(f[2].name == "Minion Pro" && f[2].subset && f[2].embedded && f[2].type == LP_FONT_TYPE_OPENTYPE);
    CHECK_EQ(f[2].encoding, std::string("MacRomanEncoding"));

    CHECK(f[3].name == "Courier" && f[3].page == 0 && !f[3].embedded);  // only in a form XObject
    CHECK_EQ(f[3].substitute, std::string("LiberationMono-Regular"));
    CHECK(f[3].encoding.empty());

    CHECK(f[4].name == "Times-Italic" && f[4].page == 0);  // only in an annotation appearance
    CHECK_EQ(f[4].substitute, std::string("LiberationSerif-Italic"));

    // page 2: Helvetica again is not repeated; the Type3 font, then the font its glyphs use
    CHECK(f[5].type == LP_FONT_TYPE_TYPE3 && f[5].embedded && f[5].name.empty() && f[5].page == 1);
    CHECK(f[5].substitute.empty() && f[5].encoding == "custom");
    CHECK(f[6].name == "Ab+Symbol" && !f[6].subset && f[6].type == LP_FONT_TYPE_MMTYPE1);  // not a subset prefix

    CHECK(f[7].name == "MSGothic" && f[7].subset && f[7].composite && f[7].type == LP_FONT_TYPE_CID_TYPE2);
    CHECK(f[7].embedded && f[7].encoding == "Identity-H");

    // broken dictionaries: listed, without crashing
    CHECK(f[8].name.empty() && f[8].type == LP_FONT_TYPE_TYPE1 && !f[8].embedded);
    CHECK_EQ(f[8].substitute, std::string("LiberationSans-Regular"));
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
    CHECK(f[0].substitute == "LiberationSans-BoldItalic" && f[0].available == 0);
    CHECK(f[1].type == LP_FONT_TYPE_TYPE0 && f[1].composite && !f[1].embedded && f[1].encoding == "UniJIS-UCS2-H");
    CHECK(f[2].type == LP_FONT_TYPE_CID_TYPE0 && f[2].encoding == "Custom-H");
    CHECK_EQ(f[2].substitute, std::string("LiberationMono-Regular"));  // fixed pitch by its flags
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
