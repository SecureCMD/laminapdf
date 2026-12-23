/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
   SPDX-License-Identifier: MIT */
#include <leyendapdf/leyendapdf.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    lp_context* ctx = NULL;
    if (lp_version() != LEYENDAPDF_VERSION || lp_context_create(NULL, &ctx) != LP_OK) return 1;
    static const char pdf[] = "%PDF-1.7\n1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n"
                              "2 0 obj << /Type /Pages /Kids [3 0 R] /Count 1 >> endobj\n"
                              "3 0 obj << /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] >> endobj\n"
                              "trailer << /Root 1 0 R >>\n%%EOF\n";
    lp_document* doc = NULL;
    lp_document_info info;
    lp_document_info_init(&info);
    if (lp_document_open_memory(ctx, pdf, strlen(pdf), NULL, NULL, NULL, &doc) != LP_OK ||
        lp_document_get_info(doc, &info) != LP_OK || info.page_count != 1)
        return 2;
    lp_document_close(doc);
    lp_context_destroy(ctx);
    printf("LeyendaPDF %s: ok\n", lp_version_string());
    return 0;
}
