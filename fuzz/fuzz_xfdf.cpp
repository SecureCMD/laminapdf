// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// XFDF import: the input, as XFDF, into a two-page document with a form and annotations; exported, imported
// into another, undone.
#include <leyendapdf/leyendapdf.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

// Two pages, a text field, a check box, a list and a highlight named "h".
std::string basePdf() {
    const std::vector<std::string> objs = {
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R] /DA (/Helv 0 Tf 0 g) >> >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 200 200] >>",
        "<< /Type /Page /Parent 2 0 R /Annots [5 0 R 6 0 R 7 0 R 8 0 R] >>",
        "<< /Type /Page /Parent 2 0 R >>",
        "<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /Rect [10 160 190 190] /P 3 0 R >>",
        "<< /Type /Annot /Subtype /Widget /FT /Btn /T (agree) /Rect [10 120 30 140] >>",
        "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 2097152 /T (tags) /Opt [(a) (b) (c)] /Rect [110 40 190 100] >>",
        "<< /Type /Annot /Subtype /Highlight /NM (h) /Rect [10 10 50 20] /QuadPoints [10 20 50 20 10 10 50 10] >>"};
    std::string out = "%PDF-1.7\n";
    std::vector<size_t> offs;
    for (size_t i = 0; i < objs.size(); ++i) {
        offs.push_back(out.size());
        out += std::to_string(i + 1) + " 0 obj\n" + objs[i] + "\nendobj\n";
    }
    const size_t xref = out.size();
    out += "xref\n0 " + std::to_string(objs.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t o : offs) {
        char line[24];
        std::snprintf(line, sizeof line, "%010zu 00000 n \n", o);
        out += line;
    }
    out += "trailer\n<< /Size " + std::to_string(objs.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
           std::to_string(xref) + "\n%%EOF\n";
    return out;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static const std::string pdf = basePdf();
    lp_context* ctx = nullptr;
    if (lp_context_create(nullptr, &ctx) != LP_OK) return 0;
    lp_document* doc = nullptr;
    if (lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &doc) == LP_OK) {
        lp_xfdf_report r;
        lp_xfdf_report_init(&r);
        if (lp_document_import_xfdf(doc, data, size, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, &r) == LP_OK) {
            lp_xfdf* x = nullptr;
            if (lp_document_export_xfdf(doc, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, "f.pdf", &x) == LP_OK) {
                size_t n = 0;
                const char* s = lp_xfdf_data(x, &n);
                lp_document* other = nullptr;
                if (lp_document_open_memory(ctx, pdf.data(), pdf.size(), nullptr, nullptr, nullptr, &other) == LP_OK) {
                    // What it writes it reads.
                    if (lp_document_import_xfdf(other, s, n, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, nullptr) != LP_OK) __builtin_trap();
                    lp_document_close(other);
                }
                lp_xfdf_close(x);
            }
            int page = 0;
            lp_document_undo(doc, &page);
            lp_document_redo(doc, &page);
        }
        lp_document_close(doc);
    }
    lp_context_destroy(ctx);
    return 0;
}
