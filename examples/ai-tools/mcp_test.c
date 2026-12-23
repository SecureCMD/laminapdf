/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
   SPDX-License-Identifier: MIT */
#if defined(_WIN32)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "mcp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

/* A two-page PDF with a title, an outline entry and text. */
static int write_pdf(const char* path) {
    static const char* objs[] = {
        "<< /Type /Catalog /Pages 2 0 R /Outlines 8 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources << /Font << /F1 7 0 R >> >> >>",
        NULL, /* 4: content of page 1 */
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 6 0 R /Resources << /Font << /F1 7 0 R >> >> >>",
        NULL, /* 6: content of page 2 */
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        "<< /Type /Outlines /First 9 0 R /Last 9 0 R /Count 1 >>",
        "<< /Title (Second part) /Parent 8 0 R /Dest [5 0 R /Fit] >>",
        "<< /Title (Test manual) /Author (Leyenda) >>",
    };
    static const char* streams[] = {
        "BT /F1 12 Tf 20 150 Td (Introduction to the widget) Tj 0 -20 Td (The widget turns the crank.) Tj ET",
        "BT /F1 12 Tf 20 150 Td (Second part about gears) Tj 0 -20 Td (Gears mesh with the widget.) Tj ET",
    };
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    long offs[11];
    fputs("%PDF-1.7\n", f);
    for (int i = 0; i < 10; ++i) {
        offs[i] = ftell(f);
        if (objs[i]) {
            fprintf(f, "%d 0 obj\n%s\nendobj\n", i + 1, objs[i]);
        } else {
            const char* s = streams[i == 3 ? 0 : 1];
            fprintf(f, "%d 0 obj\n<< /Length %d >>\nstream\n%s\nendstream\nendobj\n", i + 1, (int)strlen(s), s);
        }
    }
    const long xref = ftell(f);
    fputs("xref\n0 11\n0000000000 65535 f \n", f);
    for (int i = 0; i < 10; ++i) fprintf(f, "%010ld 00000 n \n", offs[i]);
    fprintf(f, "trailer\n<< /Size 11 /Root 1 0 R /Info 10 0 R >>\nstartxref\n%ld\n%%%%EOF\n", xref);
    return fclose(f) == 0;
}

static char* call(mcp_server* s, const char* msg) {
    char* r = mcp_handle(s, msg, strlen(msg));
    return r;
}

static int has(const char* r, const char* what) { return r && strstr(r, what) != NULL; }

int main(int argc, char** argv) {
    char path[1024];
    snprintf(path, sizeof path, "%s/mcp-test.pdf", argc > 1 ? argv[1] : ".");
    if (!write_pdf(path)) {
        fprintf(stderr, "cannot write %s\n", path);
        return 1;
    }
    const char* paths[] = {path, "no-such-file.pdf"};
    mcp_server* s = mcp_create(paths, 2);
    CHECK(s && mcp_file_count(s) == 1);
    char* r;

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\","
                "\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}");
    CHECK(has(r, "\"id\":1") && has(r, "\"protocolVersion\":\"2025-03-26\"") && has(r, "\"tools\""));
    free(r);
    r = call(s, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    CHECK(r == NULL);
    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":\"a\",\"method\":\"ping\"}");
    CHECK(has(r, "\"id\":\"a\"") && has(r, "\"result\":{}"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}");
    CHECK(has(r, "\"list_documents\"") && has(r, "\"page_text\"") && has(r, "\"search\"") &&
          has(r, "\"page_layout\"") && has(r, "\"region_image\"") && has(r, "\"outline\"") && has(r, "\"chunks\"") &&
          has(r, "\"readOnlyHint\":true"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"list_documents\"}}");
    CHECK(has(r, "mcp-test.pdf") && has(r, "\\\"pages\\\":2") && has(r, "Test manual") && has(r, "\"isError\":false"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"document_info\","
                "\"arguments\":{\"file\":\"mcp-test.pdf\"}}}");
    CHECK(has(r, "\\\"author\\\":\\\"Leyenda\\\"") && has(r, "\\\"outline_items\\\":1"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"outline\",\"arguments\":{}}}");
    CHECK(has(r, "Second part") && has(r, "\\\"page\\\":2"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"page_text\","
                "\"arguments\":{\"page\":1,\"last_page\":2}}}");
    CHECK(has(r, "page 1") && has(r, "turns the crank") && has(r, "page 2") && has(r, "Gears mesh"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{\"name\":\"search\","
                "\"arguments\":{\"query\":\"widget\"}}}");
    CHECK(has(r, "\\\"count\\\":3") && has(r, "**widget**"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{\"name\":\"page_layout\","
                "\"arguments\":{\"page\":2}}}");
    CHECK(has(r, "\\\"blocks\\\"") && has(r, "Gears mesh") && has(r, "\\\"images\\\":[]"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{\"name\":\"region_image\","
                "\"arguments\":{\"page\":1,\"bbox\":[0,100,300,200],\"width\":300}}}");
    CHECK(has(r, "\"type\":\"image\"") && has(r, "\"data\":\"iVBORw0KGgo") && has(r, "300 x 100 pixels"));
    free(r);

    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{\"name\":\"chunks\","
                "\"arguments\":{\"mode\":\"blocks\"}}}");
    CHECK(has(r, "\\\"chunks\\\":[") && has(r, "turns the crank") && has(r, "\"isError\":false"));
    free(r);

    /* errors */
    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"tools/call\",\"params\":{\"name\":\"page_text\","
                "\"arguments\":{\"page\":9}}}");
    CHECK(has(r, "\"isError\":true") && has(r, "from 1 to 2"));
    free(r);
    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"tools/call\",\"params\":{\"name\":\"page_text\","
                "\"arguments\":{\"file\":\"/etc/passwd\",\"page\":1}}}");
    CHECK(has(r, "\"isError\":true") && has(r, "not one of the files"));
    free(r);
    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":13,\"method\":\"tools/call\",\"params\":{\"name\":\"nope\"}}");
    CHECK(has(r, "-32602"));
    free(r);
    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":14,\"method\":\"resources/list\"}");
    CHECK(has(r, "-32601"));
    free(r);
    r = call(s, "{\"jsonrpc\":\"2.0\",\"id\":15,\"method\"");
    CHECK(has(r, "-32700"));
    free(r);
    r = call(s, "[1,2]");
    CHECK(has(r, "-32600"));
    free(r);
    r = call(s, "{\"id\":16,\"method\":\"tools/call\",\"params\":{\"name\":\"search\",\"arguments\":{\"query\":\"\\u00e9\\ud83d\\ude00\"}}}");
    CHECK(has(r, "\\\"count\\\":0") && has(r, "\xc3\xa9\xf0\x9f\x98\x80"));
    free(r);

    mcp_destroy(s);
    remove(path);
    if (failures) fprintf(stderr, "%d failed\n", failures);
    else printf("mcp: all checks passed\n");
    return failures ? 1 : 0;
}
