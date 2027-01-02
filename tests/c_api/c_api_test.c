/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
 * SPDX-License-Identifier: MIT
 * The C API from C99: the header compiles as C, and the calls behave as documented. */
#define _CRT_SECURE_NO_WARNINGS
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L /* fileno */
#endif
#include <leyendapdf/leyendapdf.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../fixtures/sign_pki.inc"

static int g_failed = 0, g_checks = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        ++g_checks;                                                      \
        if (!(c)) {                                                      \
            ++g_failed;                                                  \
            fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
        }                                                                \
    } while (0)

/* ---- a two-page PDF with a correct cross-reference table ---- */

static char g_pdf[4096];
static size_t g_pdfLen = 0;

static void put(const char* s) {
    size_t n = strlen(s);
    memcpy(g_pdf + g_pdfLen, s, n);
    g_pdfLen += n;
}

static void buildPdf(void) {
    /* Page 1: 200 x 100, left half red. Page 2: same box, /Rotate 90, all blue. */
    static const char* objs[] = {
        "<< /Type /Catalog /Pages 2 0 R /Version /2.0 >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 4 0 R >>",
        NULL, /* stream 4 */
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Rotate 90 /Contents 6 0 R >>",
        NULL, /* stream 6 */
    };
    static const char* c4 = "1 0 0 rg 0 0 100 100 re f";
    static const char* c6 = "0 0 1 rg 0 0 200 100 re f";
    size_t offs[7];
    char buf[256];
    int i;
    g_pdfLen = 0;
    put("%PDF-1.7\n");
    for (i = 1; i <= 6; ++i) {
        offs[i] = g_pdfLen;
        snprintf(buf, sizeof buf, "%d 0 obj\n", i);
        put(buf);
        if (objs[i - 1]) {
            put(objs[i - 1]);
        } else {
            const char* c = i == 4 ? c4 : c6;
            snprintf(buf, sizeof buf, "<< /Length %u >>\nstream\n", (unsigned)strlen(c));
            put(buf);
            put(c);
            put("\nendstream");
        }
        put("\nendobj\n");
    }
    {
        size_t xref = g_pdfLen;
        put("xref\n0 7\n0000000000 65535 f \n");
        for (i = 1; i <= 6; ++i) {
            snprintf(buf, sizeof buf, "%010u 00000 n \n", (unsigned)offs[i]);
            put(buf);
        }
        snprintf(buf, sizeof buf, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%u\n%%%%EOF\n", (unsigned)xref);
        put(buf);
    }
}

/* ---- a PDF from object bodies (numbered from 1, no streams), for fonts and forms ---- */

static size_t buildObjects(char* buf, size_t cap, const char* const* objs, int n) {
    size_t len = 0, offs[32] = {0};
    int i;
    len += (size_t)snprintf(buf + len, cap - len, "%%PDF-1.7\n");
    for (i = 0; i < n && i < 32 && len < cap; ++i) {
        offs[i] = len;
        len += (size_t)snprintf(buf + len, cap - len, "%d 0 obj\n%s\nendobj\n", i + 1, objs[i]);
    }
    if (len >= cap) return 0;
    {
        const size_t xref = len;
        len += (size_t)snprintf(buf + len, cap - len, "xref\n0 %d\n0000000000 65535 f \n", n + 1);
        for (i = 0; i < n && len < cap; ++i)
            len += (size_t)snprintf(buf + len, cap - len, "%010u 00000 n \n", (unsigned)offs[i]);
        if (len < cap)
            len += (size_t)snprintf(buf + len, cap - len, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%u\n%%%%EOF\n",
                                    n + 1, (unsigned)xref);
    }
    return len < cap ? len : 0;
}

/* ---- helpers ---- */

static const unsigned char* px(const lp_bitmap* b, int x, int y) {
    return (const unsigned char*)b->pixels + (size_t)y * b->stride + (size_t)x * 4;
}

static int is(const unsigned char* p, int r, int g, int b) {
    return p[0] == r && p[1] == g && p[2] == b && p[3] == 255;
}

static int g_releases = 0, g_closes = 0;
static void onRelease(void* user) {
    (void)user;
    ++g_releases;
}
static void onClose(void* user) {
    (void)user;
    ++g_closes;
}
static size_t readMem(void* user, uint64_t offset, void* dst, size_t n) {
    (void)user;
    if (offset >= g_pdfLen) return 0;
    if (n > g_pdfLen - (size_t)offset) n = g_pdfLen - (size_t)offset;
    if (n > 100) n = 100; /* short reads: the engine must loop */
    memcpy(dst, g_pdf + offset, n);
    return n;
}
/* Progress events: the count, the last one, and whether one went back or changed stage or total. */
static int g_events = 0, g_stage = 0, g_backwards = 0;
static uint64_t g_done = 0, g_total = 0;
static void onProgress(void* user, int stage, uint64_t done, uint64_t total) {
    (void)user;
    if (g_events && (stage != g_stage || total != g_total || done < g_done)) g_backwards = 1;
    ++g_events;
    g_stage = stage;
    g_done = done;
    g_total = total;
}
static void resetProgress(void) {
    g_events = g_stage = g_backwards = 0;
    g_done = g_total = 0;
}

static size_t readFail(void* user, uint64_t offset, void* dst, size_t n) {
    (void)user, (void)offset, (void)dst, (void)n;
    return 0;
}

static lp_status never_called(void* user, const lp_bitmap* image, const char* languages, lp_ocr_sink* sink,
                              lp_cancel* cancel) {
    (void)user, (void)image, (void)languages, (void)sink, (void)cancel;
    return LP_ERR_UNSUPPORTED;
}

/* ---- a ZIP archive of stored entries ---- */

static unsigned char g_zip[8192];
static size_t g_zipLen = 0, g_cdLen = 0;
static unsigned char g_cd[1024];
static int g_zipEntries = 0;

static void le(unsigned char* p, unsigned long v, int n) {
    int i;
    for (i = 0; i < n; ++i) p[i] = (unsigned char)(v >> (8 * i));
}

static unsigned long crc32of(const unsigned char* p, size_t n) {
    unsigned long c = 0xffffffffUL;
    size_t i;
    int k;
    for (i = 0; i < n; ++i) {
        c ^= p[i];
        for (k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320UL & (0UL - (c & 1UL)));
    }
    return c ^ 0xffffffffUL;
}

static void zipAdd(const char* name, const void* data, size_t n) {
    const size_t nl = strlen(name);
    const unsigned long crc = crc32of((const unsigned char*)data, n);
    unsigned char* h = g_zip + g_zipLen;
    unsigned char* c = g_cd + g_cdLen;
    memset(h, 0, 30);
    le(h, 0x04034b50UL, 4);
    le(h + 4, 20, 2);
    le(h + 12, 0x21, 2);
    le(h + 14, crc, 4);
    le(h + 18, (unsigned long)n, 4);
    le(h + 22, (unsigned long)n, 4);
    le(h + 26, (unsigned long)nl, 2);
    memset(c, 0, 46);
    le(c, 0x02014b50UL, 4);
    le(c + 4, 20, 2);
    le(c + 6, 20, 2);
    le(c + 14, 0x21, 2);
    le(c + 16, crc, 4);
    le(c + 20, (unsigned long)n, 4);
    le(c + 24, (unsigned long)n, 4);
    le(c + 28, (unsigned long)nl, 2);
    le(c + 42, (unsigned long)g_zipLen, 4);
    memcpy(c + 46, name, nl);
    g_cdLen += 46 + nl;
    memcpy(h + 30, name, nl);
    memcpy(h + 30 + nl, data, n);
    g_zipLen += 30 + nl + n;
    ++g_zipEntries;
}

static size_t zipFinish(void) {
    unsigned char* e;
    memcpy(g_zip + g_zipLen, g_cd, g_cdLen);
    e = g_zip + g_zipLen + g_cdLen;
    memset(e, 0, 22);
    le(e, 0x06054b50UL, 4);
    le(e + 8, (unsigned long)g_zipEntries, 2);
    le(e + 10, (unsigned long)g_zipEntries, 2);
    le(e + 12, (unsigned long)g_cdLen, 4);
    le(e + 16, (unsigned long)g_zipLen, 4);
    return g_zipLen + g_cdLen + 22;
}

int main(void) {
    lp_context* ctx = NULL;
    lp_document* doc = NULL;
    lp_page* page = NULL;
    lp_context_options co;
    lp_document_info info;
    lp_page_box box;
    lp_render_params rp;
    lp_bitmap bmp;
    unsigned char* mem;
    double m[6];

    buildPdf();
    CHECK(lp_version() == LEYENDAPDF_VERSION);
    CHECK(strcmp(lp_version_string(), LEYENDAPDF_VERSION_STRING) == 0);

    /* context */
    lp_context_options_init(&co);
    co.size = 4;
    CHECK(lp_context_create(&co, &ctx) == LP_ERR_ARGUMENT && ctx == NULL);
    CHECK(strlen(lp_error_message()) > 0);
    lp_context_options_init(&co);
    co.threads = 3;
    CHECK(lp_context_create(&co, &ctx) == LP_OK && ctx != NULL);

    /* errors when opening */
    CHECK(lp_document_open_file(ctx, "/nonexistent/dir/file.pdf", NULL, &doc) == LP_ERR_IO && doc == NULL);
    CHECK(lp_document_open_memory(ctx, "not a pdf at all", 16, NULL, onRelease, NULL, &doc) == LP_ERR_FORMAT);
    CHECK(g_releases == 1); /* released on failure too */
    g_releases = 0;

    /* open from memory; the release callback runs only when the last page is closed */
    CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, onRelease, NULL, &doc) == LP_OK);
    lp_document_info_init(&info);
    CHECK(lp_document_get_info(doc, &info) == LP_OK);
    CHECK(info.page_count == 2);
    CHECK(info.encrypted == 0 && info.repaired == 0 && info.permissions == -1);
    CHECK(info.pdf_version > 1.95 && info.pdf_version < 2.05); /* the catalog's /Version is later */
    CHECK(lp_document_complete_pages(doc) == LP_OK);

    lp_page_box_init(&box);
    CHECK(lp_document_page_box(doc, 2, &box) == LP_ERR_ARGUMENT);
    CHECK(lp_document_page_box(doc, 1, &box) == LP_OK);
    CHECK(box.rotate == 90 && box.x1 == 200 && box.y1 == 100);
    CHECK(lp_fit_height(&box, 100) == 200); /* rotated: 100 wide, 200 tall */
    {
        double fm[6];
        lp_fit_matrix_size(&box, 101, 199, fm); /* each side on its own: (200, 0) lands on (101, 199) */
        CHECK(fm[1] * 200 + fm[3] * 0 + fm[5] == 199.0 && fm[0] * 200 + fm[2] * 0 + fm[4] == 0.0);
        CHECK(fm[2] * 100 + fm[4] == 101.0);
    }
    CHECK(lp_document_page_box(doc, 0, &box) == LP_OK);
    CHECK(box.rotate == 0 && lp_fit_height(&box, 200) == 100);

    CHECK(lp_page_load(doc, 5, NULL, &page) == LP_ERR_ARGUMENT && page == NULL);
    CHECK(lp_page_load(doc, 0, NULL, &page) == LP_OK && page != NULL);
    {   /* a page without text */
        lp_text* text = NULL;
        lp_text_char ch;
        lp_search_options so;
        lp_quad q;
        char buf[8] = "x";
        int mi = -1, mc = -1;
        CHECK(lp_page_text(page, &text) == LP_OK && text != NULL);
        CHECK(lp_text_count(text) == 0);
        lp_text_char_init(&ch);
        CHECK(lp_text_get_char(text, 0, &ch) == LP_ERR_ARGUMENT);
        CHECK(lp_text_utf8(text, 0, 1, buf, sizeof buf) == 0 && buf[0] == 0);
        CHECK(lp_text_hit(text, 50, 50, 100) == -1);
        CHECK(lp_text_selection(text, 0, 1, &q, 1) == 0);
        lp_search_options_init(&so);
        so.whole_word = 1;
        CHECK(lp_text_find(text, "abc", &so, 0, &mi, &mc) == 0);
        CHECK(lp_text_find(NULL, "abc", NULL, 0, &mi, &mc) == 0);
        {   /* ink that fits the text: no text here, so the stroke stays ink */
            const float line[8] = {10, 50, 40, 50.5f, 70, 49.5f, 100, 50};
            lp_ink_snap_options sop;
            lp_ink_snap sn;
            lp_ink_snap_options_init(&sop);
            CHECK(sop.tool == LP_INK_SNAP_PEN && sop.max_angle == 10 && sop.by_char == 0);
            lp_ink_snap_init(&sn);
            CHECK(lp_snap_ink_text(text, line, 4, &sop, &sn) == LP_OK && sn.kind == 0 && sn.quad_count == 0);
            CHECK(lp_snap_ink_text(NULL, line, 4, NULL, &sn) == LP_ERR_ARGUMENT);
            CHECK(lp_snap_ink_text(text, line, 1, NULL, &sn) == LP_ERR_ARGUMENT);
            CHECK(lp_snap_ink_lines(NULL, line, 4, NULL, &sn) == LP_ERR_ARGUMENT);
            CHECK(lp_document_snap_ink(doc, 0, "none", &sn, NULL, 0) == LP_ERR_ARGUMENT);
            CHECK(lp_document_unsnap_ink(doc, 0, "none", NULL, 0) == LP_ERR_ARGUMENT);
            CHECK(lp_annots_snapped(NULL, 0) == 0);
        }
        lp_text_close(text);
        lp_text_close(NULL);
    }
    {   /* navigation and metadata of a document without them */
        lp_outline* toc = NULL;
        lp_links* links = NULL;
        lp_action act;
        lp_link link;
        lp_outline_item item;
        char buf[8] = "x";
        CHECK(lp_document_outline(doc, &toc) == LP_OK && lp_outline_count(toc) == 0);
        lp_outline_item_init(&item);
        CHECK(lp_outline_get(toc, 0, &item) == LP_ERR_ARGUMENT);
        lp_outline_close(toc);
        lp_outline_close(NULL);
        CHECK(lp_page_links(page, &links) == LP_OK && lp_links_count(links) == 0);
        lp_link_init(&link);
        CHECK(lp_links_get(links, 0, &link) == LP_ERR_ARGUMENT);
        CHECK(lp_links_hit(links, 1, 1) == -1);
        lp_links_close(links);
        lp_links_close(NULL);
        lp_action_init(&act);
        CHECK(act.page == -1 && act.kind == LP_ACTION_NONE);
        CHECK(lp_document_find_dest(doc, "x", &act) == LP_ERR_ARGUMENT);
        CHECK(lp_document_page_label(doc, 0, buf, sizeof buf) == 0 && buf[0] == 0);
        CHECK(lp_document_page_from_label(doc, "1") == -1);
        CHECK(lp_document_metadata(doc, "Title", buf, sizeof buf) == 0);
        CHECK(lp_document_xmp(doc, NULL, 0) == 0);
    }
    {   /* structure of an untagged document; images; page structure of its text */
        lp_structure* st = NULL;
        lp_struct_element el;
        lp_page_image im;
        lp_text* tx = NULL;
        lp_text_block blk;
        lp_chunk_options cho;
        CHECK(lp_document_structure(doc, &st) == LP_OK && lp_structure_count(st) == 0 && !lp_structure_marked(st));
        lp_struct_element_init(&el);
        CHECK(lp_structure_get(st, 0, &el) == LP_ERR_ARGUMENT);
        lp_structure_close(st);
        CHECK(lp_page_image_count(page) == 0);
        lp_page_image_init(&im);
        CHECK(lp_page_get_image(page, 0, &im) == LP_ERR_ARGUMENT);
        {   /* object at a point: the red half of page 1, nothing on the right */
            lp_object_info oi;
            lp_object_info_init(&oi);
            CHECK(lp_page_object_at(page, 50, 50, 0, &oi) == LP_OK && oi.kind == LP_OBJECT_PATH);
            CHECK(oi.filled && !oi.stroked && oi.fill_color == 0xffff0000u && oi.layer == NULL && oi.font == NULL);
            CHECK(lp_page_object_at(page, 150, 50, 0, &oi) == LP_OK && oi.kind == LP_OBJECT_NONE);
            CHECK(lp_page_object_at(NULL, 0, 0, 0, &oi) == LP_ERR_ARGUMENT);
        }
        {   /* measurement: no viewports, so page units */
            lp_measure me;
            const double xy[] = {0, 0, 3, 4, 3, 0};
            lp_measure_init(&me);
            CHECK(lp_page_viewport_count(page) == 0 && lp_page_viewport_at(page, 10, 10) == -1);
            CHECK(lp_page_measure_length(page, xy, 2, &me) == LP_OK && me.viewport == -1 && me.value == 5);
            CHECK(lp_page_measure_area(page, xy, 3, &me) == LP_OK && me.value == 6);
        }
        {   /* snapping: the red square's corner and its edge's middle */
            lp_snap sn;
            lp_snap_init(&sn);
            CHECK(lp_page_snap(page, 98, 97, 5, 0, &sn) == LP_OK && sn.kind == LP_SNAP_ENDPOINT && sn.x == 100 && sn.y == 100);
            CHECK(lp_page_snap(page, 101, 52, 5, 0, &sn) == LP_OK && sn.kind == LP_SNAP_MIDPOINT && sn.x == 100 && sn.y == 50);
            CHECK(lp_page_snap(page, 150, 150, 5, 0, &sn) == LP_OK && sn.kind == LP_SNAP_NONE);
        }
        {   /* visual diff: a page against itself */
            lp_diff* df = NULL;
            lp_diff_info di;
            lp_diff_region dr;
            lp_diff_options dopt;
            unsigned char row[1];
            lp_diff_options_init(&dopt);
            dopt.resolution = 0.5;
            CHECK(lp_page_diff(page, page, &dopt, &df) == LP_OK && df != NULL);
            lp_diff_info_init(&di);
            CHECK(lp_diff_get_info(df, &di) == LP_OK && di.regions == 0 && di.pixels == 0 && di.width > 0);
            CHECK(lp_diff_count(df) == 0);
            lp_diff_region_init(&dr);
            CHECK(lp_diff_get(df, 0, &dr) == LP_ERR_ARGUMENT);
            CHECK(lp_diff_mask(df, row, 0) == LP_ERR_ARGUMENT);
            lp_diff_close(df);
            CHECK(lp_page_diff(page, NULL, NULL, &df) == LP_ERR_ARGUMENT && df == NULL);
        }
        {   /* text lines: none on this page (shapes only); three rows of letter-like marks in grey pixels */
            lp_lines* ls = NULL;
            lp_lines_options lo;
            lp_line ln;
            lp_line_word lw;
            static unsigned char img[120 * 400];
            int r, k, x, y;
            lp_lines_options_init(&lo);
            CHECK(lo.resolution == 2);
            CHECK(lp_page_lines(page, &lo, &ls) == LP_OK && ls != NULL && lp_lines_count(ls) == 0);
            lp_lines_close(ls);
            memset(img, 230, sizeof img);
            for (r = 0; r < 3; ++r) /* baselines at rows 30, 65, 100; strokes 2-4 px wide, 12 or 18 high */
                for (k = 0, x = 10; k < 24; ++k) {
                    int h = k % 5 == 1 ? 18 : 12, wd = 2 + k % 3;
                    for (y = 30 + 35 * r - h; y < 30 + 35 * r; ++y) memset(img + y * 400 + x, 20, (size_t)wd);
                    x += wd + (k % 6 == 5 ? 12 : 3); /* a space every sixth mark */
                }
            CHECK(lp_grey_lines(img, 400, 120, 400, &ls) == LP_OK && lp_lines_count(ls) == 3);
            lp_line_init(&ln);
            CHECK(lp_lines_get(ls, 1, &ln) == LP_OK && ln.words == 4 && ln.first_word == 4);
            CHECK(ln.by0 > 64 && ln.by0 < 66 && ln.x_height > 11 && ln.x_height < 13);
            lp_line_word_init(&lw);
            CHECK(lp_lines_word_count(ls) == 12 && lp_lines_get_word(ls, 4, &lw) == LP_OK && lw.line == 1);
            CHECK(lp_lines_get(ls, 3, &ln) == LP_ERR_ARGUMENT);
            lp_lines_close(ls);
            CHECK(lp_grey_lines(img, 400, 120, 100, &ls) == LP_ERR_ARGUMENT && ls == NULL);
        }
        {   /* clean scans: this page is no scan, so nothing changes; options */
            lp_clean_scan_options cs;
            double skew = 1;
            CHECK(lp_page_scan_skew(page, &skew) == LP_OK && skew == 0);
            CHECK(lp_page_scan_skew(page, NULL) == LP_ERR_ARGUMENT);
            lp_clean_scan_options_init(&cs);
            {
                lp_scan_crop_options so;
                double sc[4];
                lp_scan_crop_options_init(&so);
                CHECK(so.resolution == 1.5 && so.margin == 12 && so.min_size == 2);
                CHECK(lp_page_scan_crop(page, NULL, sc) == LP_OK && sc[2] > sc[0] && sc[3] > sc[1]);
                CHECK(lp_document_scan_crops(doc, 0, 1, &so, sc) == LP_OK && sc[2] > sc[0]);
                CHECK(lp_document_scan_crops(doc, 0, 0, &so, sc) == LP_ERR_ARGUMENT);
                CHECK(lp_view_set_crops(NULL, sc, 1) == LP_ERR_ARGUMENT);
            }
            {   /* OCR: this page has text of its own, so the recogniser is not called; options and info */
                lp_ocr_provider op;
                lp_ocr_options oo;
                lp_ocr_info oi;
                lp_ocr_word ow;
                int odone = -1;
                lp_ocr_provider_init(&op);
                lp_ocr_options_init(&oo);
                lp_ocr_info_init(&oi);
                lp_ocr_word_init(&ow);
                CHECK(oo.pages == LP_OCR_SCANS && oo.clean == 1 && ow.confidence < 0);
                CHECK(lp_document_ocr(doc, 0, 1, &op, &oo, &odone) == LP_ERR_ARGUMENT); /* no recogniser */
                op.name = "none";
                op.recognise = never_called;
                CHECK(lp_document_ocr(doc, 0, 1, &op, NULL, &odone) == LP_OK && odone == 0);
                CHECK(lp_document_ocr_info(doc, 0, &oi) == LP_OK && oi.present == 0);
                CHECK(lp_document_remove_ocr(doc, 0) == LP_OK);
                CHECK(lp_ocr_sink_add_word(NULL, &ow) == LP_ERR_ARGUMENT);
            }
            {   /* lasso, transforms, restyle: argument checks */
                const double tri[6] = {0, 0, 10, 0, 0, 10};
                const double ident[6] = {1, 0, 0, 1, 0, 0};
                const char* none[1] = {"none"};
                lp_restyle rs;
                int sel = -1;
                lp_restyle_init(&rs);
                CHECK(rs.width == 1 && rs.opacity == 1 && rs.what == 0);
                CHECK(lp_annots_lasso(NULL, tri, 3, 0, &sel, 1) == 0);
                CHECK(lp_text_lasso(NULL, tri, 3, &sel, 1) == 0);
                CHECK(lp_document_transform_annots(doc, 0, none, 1, ident) == LP_ERR_ARGUMENT);
                CHECK(lp_document_restyle_annots(doc, 0, none, 0, &rs) == LP_ERR_ARGUMENT);
            }
            {   /* erasers: nothing on this page to erase; scribble test */
                const float track[4] = {0, 0, 10, 10};
                const float zig[20] = {0, 0, 40, 1, 0, 2, 40, 3, 0, 4, 40, 5, 0, 6, 40, 7, 0, 8, 40, 9};
                lp_eraser er;
                int changed = -1;
                lp_eraser_init(&er);
                CHECK(er.mode == LP_ERASE_STROKE && er.radius == 4 && er.flags == 0);
                CHECK(lp_document_erase(doc, 0, track, 2, &er, &changed) == LP_OK && changed == 0);
                CHECK(lp_stroke_is_scribble(zig, 10) == 1 && lp_stroke_is_scribble(track, 2) == 0);
            }
            {   /* shapes: a straight stroke is a line, stored as a Line markup */
                const float pts[6] = {10, 10, 50, 30, 90, 50};
                lp_ink_stroke st1;
                lp_shape sh;
                lp_markup mk;
                st1.points = pts, st1.widths = NULL, st1.count = 3;
                lp_shape_init(&sh);
                CHECK(lp_fit_shape(&st1, 1, 0, &sh) == LP_OK && sh.kind == LP_SHAPE_LINE && sh.point_count == 2);
                lp_markup_init(&mk, LP_MARKUP_LINE);
                CHECK(lp_shape_markup(&sh, &mk) == LP_OK && mk.kind == LP_MARKUP_LINE && mk.point_count == 2);
                CHECK(lp_fit_shape(&st1, 0, 0, &sh) == LP_ERR_ARGUMENT);
            }
            {   /* handwriting: options and arguments */
                lp_handwriting_options ho;
                lp_writing_region wr;
                lp_handwriting* hwr = NULL;
                lp_handwriting_options_init(&ho);
                lp_writing_region_init(&wr);
                CHECK(ho.resolution == 2 && ho.all_pages == 0 && wr.handwritten == 0);
                CHECK(lp_page_handwriting(NULL, NULL, &hwr) == LP_ERR_ARGUMENT && hwr == NULL);
                CHECK(lp_handwriting_count(NULL) == 0);
                CHECK(lp_handwriting_get(NULL, 0, &wr) == LP_ERR_ARGUMENT);
                lp_handwriting_close(NULL);
            }
            {   /* handwritten notes: argument checks */
                lp_ink_word iw;
                lp_ink_match imt;
                lp_ink_word_init(&iw);
                lp_ink_match_init(&imt);
                CHECK(iw.text == NULL && imt.annot == 0);
                CHECK(lp_document_set_ink_text(doc, 0, "none", NULL, 0) == LP_ERR_ARGUMENT);
                CHECK(lp_annots_find(NULL, "x", NULL, &imt, 1) == 0);
                CHECK(lp_annots_ink_words(NULL, 0, &iw, 1) == 0);
            }
            CHECK(cs.resolution > 4.16 && cs.resolution < 4.17 && cs.cancel == NULL);
        }
        {   /* content box: the red half */
            lp_content_box_options cb;
            double cbox[4];
            lp_content_box_options_init(&cb);
            CHECK(lp_page_content_box(page, &cb, cbox) == LP_OK);
            CHECK(cbox[0] == 0 && cbox[1] == 0 && cbox[2] == 100 && cbox[3] == 100);
            CHECK(lp_page_content_box(page, NULL, cbox) == LP_OK && cbox[2] == 100);
            cb.threshold = 300;
            CHECK(lp_page_content_box(page, &cb, cbox) == LP_ERR_ARGUMENT);
        }
        if (lp_page_text(page, &tx) == LP_OK) {
            lp_text_block_init(&blk);
            CHECK(lp_text_get_block(tx, lp_text_block_count(tx), &blk) == LP_ERR_ARGUMENT);
            CHECK(lp_text_json(tx, NULL, 0) > 0);
            lp_text_close(tx);
        }
        lp_chunk_options_init(&cho);
        CHECK(cho.mode == LP_CHUNK_BLOCKS && cho.max_chars == 0);
    }
    CHECK(lp_page_dropped(page) == 0);
    lp_document_close(doc); /* the page keeps it alive */
    CHECK(g_releases == 0);

    /* render: RGBA, 200 x 100 with a padded stride whose padding must stay untouched */
    mem = (unsigned char*)malloc(100 * 1000);
    memset(mem, 0xab, 100 * 1000);
    bmp.pixels = mem;
    bmp.width = 200;
    bmp.height = 100;
    bmp.stride = 1000;
    bmp.format = LP_RGBA8;
    lp_render_params_init(&rp);
    lp_fit_matrix(&box, 200, 1.0, rp.matrix);
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 10, 50), 255, 0, 0));
    CHECK(is(px(&bmp, 150, 50), 255, 255, 255));
    CHECK(mem[800] == 0xab && mem[999] == 0xab && mem[99 * 1000 + 800] == 0xab);

    /* night: the white page goes black, red keeps its lightness */
    rp.look = LP_LOOK_NIGHT;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 10, 50), 255, 0, 0));
    CHECK(is(px(&bmp, 150, 50), 0, 0, 0));
    rp.look = 0;

    /* clean scans: a page that is no scan is drawn as usual */
    rp.look = LP_LOOK_CLEAN_SCAN;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 10, 50), 255, 0, 0));
    CHECK(is(px(&bmp, 150, 50), 255, 255, 255));
    rp.look = 8;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_ERR_ARGUMENT);
    rp.look = 0;

    /* BGRA */
    bmp.format = LP_BGRA8_PREMULTIPLIED;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 10, 50), 0, 0, 255));

    /* native */
    bmp.format = LP_PIXEL_NATIVE;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
#if defined(__APPLE__) || defined(_WIN32)
    CHECK(is(px(&bmp, 10, 50), 0, 0, 255));
#else
    CHECK(is(px(&bmp, 10, 50), 255, 0, 0));
#endif

    /* background colour, 0xAARRGGBB */
    bmp.format = LP_RGBA8;
    rp.background = 0xff00ff00u;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 150, 50), 0, 255, 0) && is(px(&bmp, 10, 50), 255, 0, 0));

    /* background alpha 0: the bitmap's pixels are the backdrop (in its own format) */
    {
        int x, y;
        bmp.format = LP_BGRA8;
        for (y = 0; y < 100; ++y)
            for (x = 0; x < 200; ++x) {
                unsigned char* q = mem + (size_t)y * 1000 + (size_t)x * 4;
                q[0] = 200, q[1] = 100, q[2] = 50, q[3] = 255; /* B G R A */
            }
        rp.background = 0;
        CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
        CHECK(px(&bmp, 150, 50)[0] == 200 && px(&bmp, 150, 50)[2] == 50);
        CHECK(is(px(&bmp, 10, 50), 0, 0, 255));
    }

    /* a tile: the right half of the page, through a translated matrix */
    rp.background = 0xffffffffu;
    bmp.format = LP_RGBA8;
    bmp.width = 100;
    memcpy(m, rp.matrix, sizeof m);
    rp.matrix[4] -= 100;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 10, 50), 255, 255, 255) && is(px(&bmp, 90, 10), 255, 255, 255));
    memcpy(rp.matrix, m, sizeof m);
    bmp.width = 200;

    /* single-threaded gives the same */
    rp.threads = 1;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
    CHECK(is(px(&bmp, 10, 50), 255, 0, 0));
    rp.threads = 0;

    /* bad bitmaps and params */
    bmp.stride = 799;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_ERR_ARGUMENT);
    bmp.stride = 400;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_ERR_ARGUMENT); /* narrower than the width */
    bmp.stride = 1000;
    rp.size = 8;
    CHECK(lp_page_render(page, &rp, &bmp) == LP_ERR_ARGUMENT);
    lp_render_params_init(&rp);
    lp_fit_matrix(&box, 200, 1.0, rp.matrix);

    /* cancellation */
    {
        lp_cancel* cancel = NULL;
        lp_load_options lo;
        lp_page* p2 = NULL;
        CHECK(lp_cancel_create(&cancel) == LP_OK);
        lp_cancel_fire(cancel);
        rp.cancel = cancel;
        CHECK(lp_page_render(page, &rp, &bmp) == LP_ERR_CANCELLED);
        lp_cancel_reset(cancel);
        CHECK(lp_page_render(page, &rp, &bmp) == LP_OK);
        rp.cancel = NULL;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &doc) == LP_OK);
        lp_load_options_init(&lo);
        lo.cancel = cancel;
        lp_cancel_fire(cancel);
        CHECK(lp_page_load(doc, 1, &lo, &p2) == LP_ERR_CANCELLED && p2 == NULL);
        lp_cancel_reset(cancel);
        CHECK(lp_page_load(doc, 1, &lo, &p2) == LP_OK);
        /* the rotated page: 100 x 200 portrait, all blue */
        CHECK(lp_page_get_box(p2, &box) == LP_OK && box.rotate == 90);
        bmp.width = 100;
        bmp.height = 200;
        bmp.stride = 400;
        lp_fit_matrix(&box, 100, 1.0, rp.matrix);
        CHECK(lp_page_render(p2, &rp, &bmp) == LP_OK);
        CHECK(is(px(&bmp, 50, 20), 0, 0, 255) && is(px(&bmp, 50, 180), 0, 0, 255));
        lp_page_close(p2);
        lp_document_close(doc);
        lp_cancel_destroy(cancel);
    }

    /* pages arranged and rotated */
    {
        lp_document* d = NULL;
        lp_page_box b0, b1;
        int order[3] = {1, 0, 1};
        int first = 0;
        lp_document_info pi;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        lp_page_box_init(&b0);
        lp_page_box_init(&b1);
        CHECK(lp_document_page_box(d, 0, &b0) == LP_OK && lp_document_page_box(d, 1, &b1) == LP_OK);
        CHECK(lp_document_arrange_pages(d, order, 3) == LP_OK);
        lp_document_info_init(&pi);
        CHECK(lp_document_get_info(d, &pi) == LP_OK && pi.page_count == 3);
        lp_page_box_init(&box);
        CHECK(lp_document_page_box(d, 1, &box) == LP_OK && box.x1 == b0.x1 && box.rotate == b0.rotate);
        CHECK(lp_document_page_box(d, 2, &box) == LP_OK && box.x1 == b1.x1 && box.rotate == b1.rotate);
        CHECK(lp_document_rotate_pages(d, &first, 1, 90) == LP_OK);
        CHECK(lp_document_page_box(d, 0, &box) == LP_OK && box.rotate == (b1.rotate + 90) % 360);
        CHECK(lp_document_rotate_pages(d, &first, 1, 30) == LP_ERR_ARGUMENT);
        CHECK(lp_document_arrange_pages(d, order, 0) == LP_ERR_ARGUMENT);
        CHECK(lp_document_undo_count(d) == 2);
        CHECK(lp_document_undo(d, NULL) == LP_OK && lp_document_undo(d, NULL) == LP_OK);
        CHECK(lp_document_get_info(d, &pi) == LP_OK && pi.page_count == 2);
        lp_document_close(d);
    }

    /* pages inserted: blank, ruled, from another document */
    {
        lp_document* d = NULL;
        lp_document* other = NULL;
        lp_new_page np;
        lp_document_info pi;
        int second = 1;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &other) == LP_OK);
        lp_new_page_init(&np);
        CHECK(np.size == sizeof np && np.template_kind == LP_PAGE_BLANK && np.width > 595 && np.width < 596);
        CHECK(lp_document_insert_blank_pages(d, 0, 1, NULL) == LP_OK);
        np.width = 200, np.height = 300, np.template_kind = LP_PAGE_GRID;
        CHECK(lp_document_insert_blank_pages(d, 3, 2, &np) == LP_OK);
        lp_page_box_init(&box);
        CHECK(lp_document_page_box(d, 4, &box) == LP_OK && box.x1 == 200 && box.y1 == 300 && box.rotate == 0);
        CHECK(lp_document_insert_pages(d, 1, other, &second, 1) == LP_OK);
        CHECK(lp_document_insert_pages(d, 6, other, NULL, 0) == LP_OK);
        lp_document_info_init(&pi);
        CHECK(lp_document_get_info(d, &pi) == LP_OK && pi.page_count == 8);
        np.template_kind = 9;
        CHECK(lp_document_insert_blank_pages(d, 0, 1, &np) == LP_ERR_ARGUMENT);
        CHECK(lp_document_insert_pages(d, 9, other, NULL, 0) == LP_ERR_ARGUMENT);
        CHECK(lp_document_insert_pages(d, 0, d, NULL, 0) == LP_ERR_ARGUMENT);
        CHECK(lp_document_undo_count(d) == 4);
        lp_document_close(other);
        CHECK(lp_document_undo(d, NULL) == LP_OK && lp_document_undo(d, NULL) == LP_OK);
        CHECK(lp_document_get_info(d, &pi) == LP_OK && pi.page_count == 5);
        lp_document_close(d);
    }

    /* stamps and images */
    {
        lp_document* d = NULL;
        lp_markup sm;
        lp_image_stamp is;
        unsigned char rgba[2 * 2 * 4];
        char sid[LP_ANNOT_ID_MAX];
        memset(rgba, 255, sizeof rgba);
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        CHECK(lp_standard_stamp(2) != NULL && strcmp(lp_standard_stamp(2), "NotApproved") == 0);
        CHECK(lp_standard_stamp(14) == NULL && lp_standard_stamp(-1) == NULL);
        CHECK(lp_markup_init_stamp(&sm, "Draft") == 1 && sm.kind == LP_MARKUP_STAMP);
        sm.x0 = 10, sm.y0 = 10, sm.x1 = 110, sm.y1 = 50;
        CHECK(lp_document_add_markup(d, 0, &sm, sid, sizeof sid) == LP_OK);
        CHECK(lp_document_set_annot_rect(d, 0, sid, 20, 20, 220, 100) == LP_OK);
        lp_image_stamp_init(&is);
        is.rgba = rgba, is.width = 2, is.height = 2, is.stride = 8;
        is.x0 = 10, is.y0 = 10, is.x1 = 30, is.y1 = 30;
        CHECK(lp_document_add_image_stamp(d, 0, &is, sid, sizeof sid) == LP_OK);
        is.stride = 4;
        CHECK(lp_document_add_image_stamp(d, 0, &is, sid, sizeof sid) == LP_ERR_ARGUMENT);
        CHECK(lp_document_undo_count(d) == 3);
        lp_document_close(d);
    }

    /* callouts, typewriter text, replaced text */
    {
        lp_document* d = NULL;
        lp_markup ft;
        char rid[LP_ANNOT_ID_MAX];
        const float tip[2] = {10, 10};
        const lp_quad q = {10, 50, 60, 50, 60, 62, 10, 62};
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        lp_markup_init(&ft, LP_MARKUP_FREE_TEXT);
        CHECK(ft.intent == LP_FREE_TEXT_BOX && ft.align == LP_ALIGN_LEFT);
        ft.intent = LP_FREE_TEXT_CALLOUT;
        ft.x0 = 50, ft.y0 = 60, ft.x1 = 150, ft.y1 = 90;
        ft.text = "Callout";
        ft.points = tip, ft.point_count = 1;
        ft.line_start = LP_LINE_END_CLOSED_ARROW;
        ft.align = LP_ALIGN_CENTER;
        CHECK(lp_document_add_markup(d, 0, &ft, rid, sizeof rid) == LP_OK);
        ft.intent = LP_FREE_TEXT_TYPEWRITER;
        CHECK(lp_document_add_markup(d, 0, &ft, rid, sizeof rid) == LP_OK);
        ft.align = 3;
        CHECK(lp_document_add_markup(d, 0, &ft, rid, sizeof rid) == LP_ERR_ARGUMENT);
        lp_markup_init(&ft, LP_MARKUP_REPLACE);
        ft.quads = &q, ft.quad_count = 1;
        ft.text = "replacement";
        CHECK(lp_document_add_markup(d, 0, &ft, rid, sizeof rid) == LP_OK);
        CHECK(lp_document_delete_annot(d, 0, rid) == LP_OK);
        CHECK(lp_document_undo_count(d) == 4);
        lp_document_close(d);
    }

    /* tape, file attachments, notes in layers */
    {
        lp_document* d = NULL;
        lp_markup tp;
        lp_file_annot fa;
        lp_page* pg = NULL;
        lp_annots* an = NULL;
        char tid[LP_ANNOT_ID_MAX], fid[LP_ANNOT_ID_MAX];
        int i, tape = 0, files = 0, layered = 0;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        lp_markup_init(&tp, LP_MARKUP_TAPE);
        tp.x0 = 20, tp.y0 = 20, tp.x1 = 120, tp.y1 = 40;
        CHECK(lp_document_add_markup(d, 0, &tp, tid, sizeof tid) == LP_OK);
        CHECK(lp_document_set_annot_hidden(d, 0, tid, 1) == LP_OK);
        CHECK(lp_document_set_annot_layer(d, 0, tid, "Notes") == LP_OK);
        lp_file_annot_init(&fa);
        fa.x = 150, fa.y = 150;
        fa.data = "abc", fa.data_size = 3;
        fa.file_name = "a.txt";
        fa.icon = LP_FILE_ICON_TAG;
        CHECK(lp_document_add_file_annot(d, 0, &fa, fid, sizeof fid) == LP_OK);
        fa.file_name = "";
        CHECK(lp_document_add_file_annot(d, 0, &fa, fid, sizeof fid) == LP_ERR_ARGUMENT);
        CHECK(lp_document_set_annot_layer(NULL, 0, tid, "Notes") == LP_ERR_ARGUMENT);
        CHECK(lp_page_load(d, 0, NULL, &pg) == LP_OK);
        CHECK(lp_page_annots(pg, &an) == LP_OK);
        for (i = 0; i < lp_annots_count(an); ++i) {
            lp_annot x;
            lp_annot_init(&x);
            CHECK(lp_annots_get(an, i, &x) == LP_OK);
            if (lp_annots_markup_kind(an, i) == LP_MARKUP_TAPE) tape += (x.flags & LP_ANNOT_HIDDEN) != 0;
            if (x.has_file) files += lp_annots_file(an, i, NULL, 0) == 3;
            layered += strcmp(lp_annots_layer(an, i), "Notes") == 0;
        }
        CHECK(tape == 1 && files == 1 && layered == 1);
        CHECK(lp_annots_markup_kind(an, -1) == 0 && strcmp(lp_annots_layer(NULL, 0), "") == 0);
        lp_annots_close(an);
        lp_page_close(pg);
        lp_document_close(d);
    }

    /* outline editing */
    {
        lp_document* d = NULL;
        lp_outline_edit oe;
        lp_outline* ol = NULL;
        int at = -1;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        lp_outline_edit_init(&oe);
        oe.title = "First";
        oe.page = 0;
        CHECK(lp_document_add_outline_item(d, -1, -1, &oe, &at) == LP_OK && at == 0);
        oe.title = "Child";
        oe.page = -1;
        CHECK(lp_document_add_outline_item(d, 0, -1, &oe, &at) == LP_OK && at == 1);
        oe.title = NULL;
        oe.open = 1;
        CHECK(lp_document_set_outline_item(d, 0, &oe) == LP_OK);
        CHECK(lp_document_move_outline_item(d, 1, -1, 0) == LP_OK);
        CHECK(lp_document_move_outline_item(d, 0, 0, -1) == LP_ERR_ARGUMENT);
        CHECK(lp_document_outline(d, &ol) == LP_OK);
        CHECK(lp_outline_count(ol) == 2);
        lp_outline_close(ol);
        CHECK(lp_document_delete_outline_item(d, 0) == LP_OK);
        CHECK(lp_document_delete_outline_item(d, 1) == LP_ERR_ARGUMENT);
        CHECK(lp_document_add_outline_item(NULL, -1, -1, &oe, NULL) == LP_ERR_ARGUMENT);
        lp_document_close(d);
    }

    /* XFDF */
    {
        lp_document* d = NULL;
        lp_document* e = NULL;
        lp_markup mk;
        lp_xfdf* x = NULL;
        lp_xfdf_report rep;
        size_t n = 0;
        const char* s;
        const char* hand = "<xfdf xmlns='http://ns.adobe.com/xfdf/'><annots>"
                           "<square page='0' rect='10,10,40,40' name='sq' color='#0000FF'/>"
                           "<circle page='9' rect='10,10,40,40'/></annots></xfdf>";
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &e) == LP_OK);
        lp_markup_init(&mk, LP_MARKUP_SQUARE);
        mk.x0 = 10, mk.y0 = 10, mk.x1 = 40, mk.y1 = 40;
        mk.contents = "boxed";
        CHECK(lp_document_add_markup(d, 0, &mk, NULL, 0) == LP_OK);
        CHECK(lp_document_export_xfdf(d, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, "c.pdf", &x) == LP_OK);
        s = lp_xfdf_data(x, &n);
        CHECK(n > 0 && strstr(s, "<square ") != NULL && strstr(s, "<contents>boxed</contents>") != NULL);
        lp_xfdf_report_init(&rep);
        CHECK(rep.size == sizeof rep && rep.same_document == -1);
        CHECK(lp_document_import_xfdf(e, s, n, LP_XFDF_ANNOTS, &rep) == LP_OK);
        CHECK(rep.annots_added == 1 && rep.annots_replaced == 0 && rep.annots_skipped == 0);
        lp_xfdf_close(x);
        CHECK(lp_document_import_xfdf(e, hand, strlen(hand), LP_XFDF_ANNOTS, &rep) == LP_OK);
        CHECK(rep.annots_added == 1 && rep.annots_skipped == 1);
        CHECK(lp_document_import_xfdf(e, "<!DOCTYPE x><xfdf/>", 19, LP_XFDF_ANNOTS, NULL) == LP_ERR_FORMAT);
        CHECK(lp_document_export_xfdf(e, 0, NULL, &x) == LP_ERR_ARGUMENT);
        CHECK(lp_xfdf_data(NULL, &n) != NULL && n == 0);
        lp_xfdf_close(NULL);
        lp_document_close(e);
        lp_document_close(d);
    }

    /* margins beyond a page */
    {
        lp_document* d = NULL;
        double mg[4] = {10, 0, 20, 5}, got[4] = {0, 0, 0, 0};
        lp_page_box b0;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &d) == LP_OK);
        lp_page_box_init(&b0);
        CHECK(lp_document_page_box(d, 0, &b0) == LP_OK);
        CHECK(lp_document_set_page_margins(d, 0, mg) == LP_OK);
        CHECK(lp_document_page_margins(d, 0, got) == LP_OK);
        CHECK(got[0] == 10 && got[1] == 0 && got[2] == 20 && got[3] == 5);
        lp_page_box_init(&box);
        CHECK(lp_document_page_box(d, 0, &box) == LP_OK);
        CHECK(box.x1 - box.x0 == b0.x1 - b0.x0 + 30 || box.y1 - box.y0 == b0.y1 - b0.y0 + 30);
        mg[0] = -1;
        CHECK(lp_document_set_page_margins(d, 0, mg) == LP_ERR_ARGUMENT);
        CHECK(lp_document_page_margins(d, 99, got) == LP_ERR_ARGUMENT);
        CHECK(lp_document_undo(d, NULL) == LP_OK);
        CHECK(lp_document_page_margins(d, 0, got) == LP_OK && got[0] == 0 && got[2] == 0);
        lp_document_close(d);
    }

    /* progress */
    {
        lp_open_options oo;
        lp_load_options lo;
        lp_reader r;
        lp_document* d = NULL;
        lp_page* p2 = NULL;
        lp_open_options_init(&oo);
        CHECK(oo.size == sizeof oo && oo.password == NULL && oo.cancel == NULL && oo.progress == NULL);
        oo.progress = onProgress;
        lp_reader_init(&r);
        r.length = g_pdfLen;
        r.read = readMem;
        resetProgress();
        CHECK(lp_document_open_reader(ctx, &r, &oo, &d) == LP_OK);
        CHECK(g_events > 0 && !g_backwards && g_stage == LP_STAGE_READ && g_done == g_pdfLen && g_total == g_pdfLen);
        lp_load_options_init(&lo);
        lo.progress = onProgress;
        resetProgress();
        CHECK(lp_page_load(d, 0, &lo, &p2) == LP_OK);
        CHECK(g_events > 0 && !g_backwards && g_stage == LP_STAGE_CONTENTS && g_total > 0 && g_done == g_total);
        lp_page_close(p2);
        lp_document_close(d);
        d = NULL;
        oo.size = 4;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, &oo, NULL, NULL, &d) == LP_ERR_ARGUMENT && d == NULL);
    }

    /* loading in pieces: the ranges asked for, handed in until the document and its second page are in */
    {
        lp_loader* ld = NULL;
        lp_byte_range need[64];
        int k, rounds = 0;
        size_t n, i;
        lp_status st;
        doc = NULL;
        CHECK(lp_loader_create(ctx, g_pdfLen, &ld) == LP_OK && ld != NULL);
        for (k = 0; k < 2; ++k) {
            for (;;) {
                st = k == 0 ? lp_loader_open(ld, NULL, &doc) : lp_document_page_ready(doc, 1);
                if (st != LP_ERR_PENDING) break;
                n = lp_loader_needed(ld, need, 64);
                if (n == 0 || n > 64 || ++rounds > 32) break;
                for (i = 0; i < n; ++i)
                    CHECK(lp_loader_add(ld, need[i].offset, g_pdf + need[i].offset, (size_t)need[i].length) == LP_OK);
            }
            CHECK(st == LP_OK);
        }
        CHECK(doc != NULL && rounds > 0 && lp_loader_received(ld) <= g_pdfLen);
        CHECK(lp_loader_add(ld, g_pdfLen, "x", 1) == LP_ERR_ARGUMENT);
        lp_loader_destroy(ld);
        if (doc) lp_document_close(doc);
        doc = NULL;
    }

    /* render intents: defaults, and pages without annotations or layers drawn alike for every intent */
    {
        lp_load_options lo;
        lp_page* p2 = NULL;
        lp_layers* layers = NULL;
        int intent;
        lp_load_options_init(&lo);
        CHECK(lo.annotations == LP_ANNOTS_ALL && lo.intent == LP_INTENT_VIEW);
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &doc) == LP_OK);
        lo.intent = 3;
        CHECK(lp_page_load(doc, 0, &lo, &p2) == LP_ERR_ARGUMENT && p2 == NULL);
        lo.intent = -1;
        CHECK(lp_page_load(doc, 0, &lo, &p2) == LP_ERR_ARGUMENT && p2 == NULL);
        CHECK(lp_page_get_box(page, &box) == LP_OK);
        bmp.width = 200;
        bmp.height = 100;
        bmp.stride = 800;
        bmp.format = LP_RGBA8;
        lp_fit_matrix(&box, 200, 1.0, rp.matrix);
        for (intent = LP_INTENT_VIEW; intent <= LP_INTENT_EXPORT; ++intent) {
            lo.intent = intent;
            lo.annotations = intent == LP_INTENT_EXPORT ? LP_ANNOTS_FORMS : LP_ANNOTS_ALL;
            CHECK(lp_page_load(doc, 0, &lo, &p2) == LP_OK && p2 != NULL);
            CHECK(lp_page_render(p2, &rp, &bmp) == LP_OK);
            CHECK(is(px(&bmp, 50, 50), 255, 0, 0) && is(px(&bmp, 150, 50), 255, 255, 255));
            lp_page_close(p2);
            p2 = NULL;
        }
        CHECK(lp_document_layers(doc, &layers) == LP_OK && lp_layers_count(layers) == 0);
        CHECK(lp_layers_apply_intent(layers, LP_INTENT_PRINT) == LP_OK);
        CHECK(lp_layers_apply_intent(layers, 3) == LP_ERR_ARGUMENT);
        CHECK(lp_layers_apply_intent(NULL, LP_INTENT_VIEW) == LP_ERR_ARGUMENT);
        CHECK(lp_layers_apply_config(layers, -1) == LP_OK);
        lp_layers_close(layers);
        lp_document_close(doc);
    }

    lp_page_close(page);
    CHECK(g_releases == 1);

    /* reader: short reads, close called once; a failing reader is closed too */
    {
        lp_reader r;
        lp_reader_init(&r);
        r.length = g_pdfLen;
        r.read = readMem;
        r.close = onClose;
        CHECK(lp_document_open_reader(ctx, &r, NULL, &doc) == LP_OK);
        CHECK(g_closes == 1);
        lp_document_info_init(&info);
        CHECK(lp_document_get_info(doc, &info) == LP_OK && info.page_count == 2);
        lp_document_close(doc);
        r.read = readFail;
        CHECK(lp_document_open_reader(ctx, &r, NULL, &doc) == LP_ERR_IO);
        CHECK(g_closes == 2);
    }

#ifndef _WIN32
    /* descriptor: may be closed right after opening */
    {
        FILE* f = tmpfile();
        CHECK(f != NULL);
        if (f) {
            fwrite(g_pdf, 1, g_pdfLen, f);
            fflush(f);
            CHECK(lp_document_open_fd(ctx, fileno(f), NULL, &doc) == LP_OK);
            fclose(f);
            CHECK(lp_page_load(doc, 0, NULL, &page) == LP_OK);
            bmp.width = 200;
            bmp.height = 100;
            bmp.stride = 800;
            bmp.format = LP_RGBA8;
            lp_document_page_box(doc, 0, &box);
            lp_fit_matrix(&box, 200, 1.0, rp.matrix);
            CHECK(lp_page_render(page, &rp, &bmp) == LP_OK && is(px(&bmp, 10, 50), 255, 0, 0));
            lp_page_close(page);
            lp_document_close(doc);
        }
    }
#endif

    /* fingerprint and agent tools */
    {
        char fp[65];
        lp_tool_result* tr = NULL;
        size_t png = 0;
        const char* mime = NULL;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &doc) == LP_OK);
        CHECK(lp_document_fingerprint(doc, fp) == LP_OK && strlen(fp) == 64);
        CHECK(lp_tools_json(NULL, 0) > 100);
        CHECK(lp_tool_call(doc, "document_info", NULL, NULL, &tr) == LP_OK && !lp_tool_result_is_error(tr));
        CHECK(strstr(lp_tool_result_text(tr), "\"pages\":2") != NULL);
        CHECK(lp_tool_result_image(tr, &png, &mime) == NULL && png == 0 && mime == NULL);
        lp_tool_result_close(tr);
        CHECK(lp_tool_call(doc, "region_image", "{\"page\": 1, \"width\": 32}", NULL, &tr) == LP_OK);
        CHECK(lp_tool_result_image(tr, &png, &mime) != NULL && png > 8 && strcmp(mime, "image/png") == 0);
        lp_tool_result_close(tr);
        CHECK(lp_tool_call(doc, "no_such_tool", NULL, NULL, &tr) == LP_ERR_ARGUMENT && tr == NULL);
        lp_document_close(doc);
    }

    /* fonts: embedded subset, not embedded, Type3, composite, one only in a form XObject's resources */
    {
        static const char* const objs[] = {
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /Resources 12 0 R >>",
            "<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Arial /FontDescriptor 9 0 R >>",
            "<< /Type /Font /Subtype /Type1 /BaseFont /Courier-Bold /Encoding /WinAnsiEncoding >>",
            "<< /Type /Font /Subtype /Type3 /Encoding << /Differences [0 /a] >> /Resources << >> >>",
            "<< /Type /Font /Subtype /Type0 /BaseFont /Gothic /Encoding /Identity-H /DescendantFonts [8 0 R] >>",
            "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /Gothic >>",
            "<< /Type /FontDescriptor /FontFile2 3 0 R /FontFile3 1 0 R >>", /* not streams: not embedded */
            "<< /Type /XObject /Subtype /Form /Resources << /Font << /Z 11 0 R >> >> >>",
            "<< /Type /Font /Subtype /Type1 /BaseFont /Times-Roman >>",
            "<< /Font << /A 4 0 R /B 5 0 R /C 6 0 R /D 7 0 R /A2 4 0 R /Bad 99 >> /XObject << /X 10 0 R >> >>",
        };
        static char fpdf[4096];
        const size_t flen = buildObjects(fpdf, sizeof fpdf, objs, (int)(sizeof objs / sizeof objs[0]));
        lp_fonts* fonts = NULL;
        lp_font font;
        lp_cancel* cancel = NULL;
        lp_context* own = NULL; /* without installed fonts: the substitutes' names are the same on every machine */
        lp_context_options oo;
        lp_context_options_init(&oo);
        oo.system_fonts = 0;
        CHECK(lp_context_create(&oo, &own) == LP_OK);
        CHECK(flen > 0);
        CHECK(lp_document_open_memory(own, fpdf, flen, NULL, NULL, NULL, &doc) == LP_OK);
        CHECK(lp_cancel_create(&cancel) == LP_OK);
        lp_cancel_fire(cancel);
        CHECK(lp_document_fonts(doc, cancel, &fonts) == LP_ERR_CANCELLED && fonts == NULL);
        lp_cancel_destroy(cancel);
        CHECK(lp_document_fonts(doc, NULL, &fonts) == LP_OK);
        CHECK(lp_fonts_count(fonts) == 5);
        lp_font_init(&font);
        CHECK(lp_fonts_get(fonts, 0, &font) == LP_OK);
        CHECK(strcmp(font.name, "Arial") == 0 && font.subset && !font.embedded && font.type == LP_FONT_TYPE_TRUETYPE);
        CHECK(strcmp(font.substitute, "texgyreheros-regular") == 0 && !font.substitute_available);
        CHECK(lp_fonts_get(fonts, 1, &font) == LP_OK);
        CHECK(strcmp(font.name, "Courier-Bold") == 0 && strcmp(font.substitute, "LiberationMono-Bold") == 0);
        CHECK(strcmp(font.encoding, "WinAnsiEncoding") == 0 && font.page == 0);
        CHECK(lp_fonts_get(fonts, 2, &font) == LP_OK);
        CHECK(font.type == LP_FONT_TYPE_TYPE3 && font.embedded && strcmp(font.substitute, "") == 0);
        CHECK(strcmp(font.encoding, "custom") == 0 && strcmp(font.name, "") == 0);
        CHECK(lp_fonts_get(fonts, 3, &font) == LP_OK);
        CHECK(font.type == LP_FONT_TYPE_CID_TYPE0 && font.composite && strcmp(font.encoding, "Identity-H") == 0);
        CHECK(lp_fonts_get(fonts, 4, &font) == LP_OK && strcmp(font.name, "Times-Roman") == 0);
        CHECK(lp_fonts_get(fonts, 5, &font) == LP_ERR_ARGUMENT);
        lp_fonts_close(fonts);
        lp_fonts_close(NULL);
        lp_document_close(doc);
        lp_context_destroy(own);
    }

    /* form report: hybrid XFA with a calculated field */
    {
        static const char* const objs[] = {
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R 5 0 R] /XFA [(template) 6 0 R] >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Annots [4 0 R 5 0 R] >>",
            "<< /FT /Tx /T (a) /Subtype /Widget /Rect [0 0 10 10] /V (1) >>",
            "<< /FT /Tx /T (sum) /Subtype /Widget /Rect [0 20 10 30] /AA << /C << /S /JavaScript /JS (x) >> >> >>",
            "<< >>",
        };
        static char xpdf[4096];
        const size_t xlen = buildObjects(xpdf, sizeof xpdf, objs, (int)(sizeof objs / sizeof objs[0]));
        lp_form_info fi;
        lp_form* form = NULL;
        lp_field field;
        CHECK(lp_document_open_memory(ctx, xpdf, xlen, NULL, NULL, NULL, &doc) == LP_OK);
        lp_form_info_init(&fi);
        CHECK(lp_document_form_info(doc, &fi) == LP_OK);
        CHECK(fi.xfa == LP_XFA_HYBRID && !fi.needs_rendering && fi.has_calculations && !fi.has_scripts);
        CHECK(fi.field_count == 2);
        CHECK(lp_document_form(doc, &form) == LP_OK && lp_form_count(form) == 2);
        lp_field_init(&field);
        CHECK(lp_form_get(form, 0, &field) == LP_OK && !field.has_calculation);
        CHECK(lp_form_get(form, 1, &field) == LP_OK && field.has_calculation && !field.has_scripts);
        lp_form_close(form);
        lp_document_close(doc);
        /* the two-page document has no form */
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &doc) == LP_OK);
        lp_form_info_init(&fi);
        CHECK(lp_document_form_info(doc, &fi) == LP_OK && fi.xfa == LP_XFA_NONE && fi.field_count == 0);
        lp_document_close(doc);
    }

    /* overprint: cyan, then magenta overprinted in mode 1 (blue on press); simulated in PDF/X or when asked */
    {
        static const char* const objs[] = {
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] /Contents 4 0 R "
             "/Resources << /ExtGState << /O << /OP true /op true /OPM 1 >> >> >> >>"),
            "<< /Length 55 >>\nstream\n1 0 0 0 k 0 0 10 10 re f /O gs 0 1 0 0 k 0 0 10 10 re f\nendstream",
        };
        static const char* const pdfx[] = {
            "<< /Type /Catalog /Pages 2 0 R /OutputIntents [<< /Type /OutputIntent /S /GTS_PDFX >>] >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            ("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] /Contents 4 0 R "
             "/Resources << /ExtGState << /O << /OP true /op true /OPM 1 >> >> >> >>"),
            "<< /Length 55 >>\nstream\n1 0 0 0 k 0 0 10 10 re f /O gs 0 1 0 0 k 0 0 10 10 re f\nendstream",
        };
        static char opdf[2048], xopdf[2048];
        const size_t olen = buildObjects(opdf, sizeof opdf, objs, 4);
        const size_t xolen = buildObjects(xopdf, sizeof xopdf, pdfx, 4);
        unsigned char opx[10 * 10 * 4];
        lp_bitmap ob;
        lp_render_params orp;
        lp_page* op = NULL;
        lp_page_box obox;
        ob.pixels = opx;
        ob.width = ob.height = 10;
        ob.stride = 40;
        ob.format = LP_RGBA8;
        lp_render_params_init(&orp);
        lp_page_box_init(&obox);
        CHECK(orp.overprint == LP_OVERPRINT_AUTO);
        CHECK(lp_document_open_memory(ctx, opdf, olen, NULL, NULL, NULL, &doc) == LP_OK);
        CHECK(lp_page_load(doc, 0, NULL, &op) == LP_OK);
        CHECK(lp_page_get_box(op, &obox) == LP_OK);
        lp_fit_matrix(&obox, 10, 1.0, orp.matrix);
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK); /* not PDF/X: as drawn without simulation */
        CHECK(opx[5 * 40 + 20] > 200 && opx[5 * 40 + 22] > 100);  /* magenta */
        orp.overprint = LP_OVERPRINT_ON;
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK);
        CHECK(opx[5 * 40 + 20] < 100 && opx[5 * 40 + 22] > 100); /* cyan and magenta: blue */
        orp.overprint = LP_OVERPRINT_OFF;
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK);
        CHECK(opx[5 * 40 + 20] > 200);
        orp.overprint = 3;
        CHECK(lp_page_render(op, &orp, &ob) == LP_ERR_ARGUMENT);
        orp.overprint = LP_OVERPRINT_OFF;
        CHECK(orp.jpx_decode == LP_JPX_DECODE_AUTO);
        orp.jpx_decode = LP_JPX_DECODE_STRICT;
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK);
        orp.jpx_decode = 2;
        CHECK(lp_page_render(op, &orp, &ob) == LP_ERR_ARGUMENT);
        orp.jpx_decode = LP_JPX_DECODE_AUTO;
        CHECK(orp.glyphs == LP_GLYPHS_EXACT);
        orp.glyphs = LP_GLYPHS_FAST;
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK);
        orp.glyphs = 2;
        CHECK(lp_page_render(op, &orp, &ob) == LP_ERR_ARGUMENT);
        orp.glyphs = LP_GLYPHS_EXACT;
        CHECK(orp.thin_lines == LP_THIN_LINES_OPAQUE);
        orp.thin_lines = LP_THIN_LINES_BALANCED;
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK);
        orp.thin_lines = 3;
        CHECK(lp_page_render(op, &orp, &ob) == LP_ERR_ARGUMENT);
        orp.thin_lines = LP_THIN_LINES_OPAQUE;
        lp_page_close(op);
        lp_document_close(doc);
        CHECK(lp_document_open_memory(ctx, xopdf, xolen, NULL, NULL, NULL, &doc) == LP_OK);
        CHECK(lp_page_load(doc, 0, NULL, &op) == LP_OK);
        orp.overprint = LP_OVERPRINT_AUTO;
        CHECK(lp_page_render(op, &orp, &ob) == LP_OK); /* PDF/X: simulated */
        CHECK(opx[5 * 40 + 20] < 100 && opx[5 * 40 + 22] > 100);
        lp_page_close(op);
        lp_document_close(doc);
    }

    /* repair report: nothing for a sound file; a file cut before its cross-reference, with an unknown operator */
    {
        static char damaged[4096];
        lp_repair rep[16];
        size_t cut = 0;
        int n, i, rebuilt = 0, trailer = 0;
        char* op;
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &doc) == LP_OK);
        CHECK(lp_document_repairs(doc, rep, 16) == 0);
        CHECK(lp_page_load(doc, 0, NULL, &page) == LP_OK);
        CHECK(lp_page_problems(page) == 0);
        lp_page_close(page);
        lp_document_close(doc);
        CHECK(lp_document_repairs(NULL, rep, 16) == 0 && lp_page_problems(NULL) == 0);

        memcpy(damaged, g_pdf, g_pdfLen);
        while (cut + 5 < g_pdfLen && memcmp(damaged + cut, "xref\n", 5) != 0) ++cut;
        op = strstr(damaged, " rg ");
        CHECK(op != NULL);
        if (op) memcpy(op, " zz ", 4);
        CHECK(lp_document_open_memory(ctx, damaged, cut, NULL, NULL, NULL, &doc) == LP_OK);
        n = lp_document_repairs(doc, NULL, 0);
        CHECK(n >= 2 && n <= 16);
        CHECK(lp_document_repairs(doc, rep, 1) == n);
        CHECK(lp_document_repairs(doc, rep, 16) == n);
        for (i = 0; i < n && i < 16; ++i) {
            CHECK(rep[i].count > 0);
            rebuilt += rep[i].code == LP_REPAIR_XREF_REBUILT;
            trailer += rep[i].code == LP_REPAIR_TRAILER_MISSING;
        }
        CHECK(rebuilt == 1 && trailer == 1);
        CHECK(lp_page_load(doc, 0, NULL, &page) == LP_OK);
        CHECK(lp_page_problems(page) == LP_PROBLEM_CONTENT_SYNTAX);
        CHECK(lp_page_dropped(page) == 0);
        lp_page_close(page);
        lp_document_close(doc);
    }

    /* markup annotations added in C */
    {
        lp_document* mdoc = NULL;
        lp_page* mpage = NULL;
        lp_annots* annots = NULL;
        lp_markup mk;
        lp_quad q = {10, 10, 50, 10, 50, 20, 10, 20};
        float pt[2] = {60, 60};
        char id[LP_ANNOT_ID_MAX];
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &mdoc) == LP_OK);
        lp_markup_init(&mk, LP_MARKUP_HIGHLIGHT);
        mk.quads = &q;
        mk.quad_count = 1;
        mk.contents = "c99";
        CHECK(lp_document_add_markup(mdoc, 0, &mk, id, sizeof id) == LP_OK);
        CHECK(strncmp(id, "lp-", 3) == 0);
        lp_markup_init(&mk, LP_MARKUP_NOTE);
        mk.points = pt;
        mk.point_count = 1;
        CHECK(lp_document_add_markup(mdoc, 0, &mk, id, sizeof id) == LP_OK);
        CHECK(lp_document_set_annot_contents(mdoc, 0, id, "changed") == LP_OK);
        {
            const char* vals[1] = {"x"};
            CHECK(lp_document_set_field(mdoc, "none", "x") == LP_ERR_ARGUMENT); /* no form */
            CHECK(lp_document_set_field_values(mdoc, "none", vals, 1) == LP_ERR_ARGUMENT);
        }
        CHECK(lp_document_undo_count(mdoc) == 3);
        CHECK(lp_document_undo(mdoc, NULL) == LP_OK);
        CHECK(lp_document_redo(mdoc, NULL) == LP_OK);
        CHECK(lp_document_save_copy(mdoc, NULL, LP_SAVE_DECRYPT) == LP_ERR_ARGUMENT);
        CHECK(lp_page_load(mdoc, 0, NULL, &mpage) == LP_OK);
        CHECK(lp_page_annots(mpage, &annots) == LP_OK);
        CHECK(lp_annots_count(annots) >= 2);
        lp_annots_close(annots);
        lp_page_close(mpage);
        lp_document_close(mdoc);
    }

    /* signing in two steps: prepared, stored, resumed and written */
    {
        lp_document* sdoc = NULL;
        lp_document* again = NULL;
        lp_signatures* sigs = NULL;
        lp_sign_session* ses = NULL;
        lp_sign_session* back = NULL;
        lp_sign_options so;
        const void* chain[1];
        size_t sizes[1];
        unsigned char rs[64];
        unsigned char* stored;
        int64_t n;
        const char* out = "c99-signed.pdf";
        lp_certificate* cert = NULL;
        lp_certificate_info ci;
        lp_certificate_info_init(&ci);
        CHECK(ci.size == sizeof ci && ci.key_type == -1);
        CHECK(lp_certificate_open(kPkiLeaf, sizeof kPkiLeaf, &cert) == LP_OK && cert != NULL);
        CHECK(lp_certificate_get_info(cert, &ci) == LP_OK);
        CHECK(strcmp(ci.tax_id, "12345678Z") == 0 && strcmp(ci.given_name, "Ana") == 0);
        CHECK(ci.key_type == LP_SIGN_ECDSA && ci.key_bits == 256 && ci.qualified && ci.qscd && ci.qc_types == LP_QC_ESIGN);
        CHECK(ci.key_usage == (LP_KEY_USAGE_DIGITAL_SIGNATURE | LP_KEY_USAGE_NON_REPUDIATION) && !ci.is_ca);
        lp_certificate_close(cert);
        CHECK(lp_certificate_open(kPkiLeaf, 10, &cert) == LP_ERR_FORMAT && cert == NULL);
        chain[0] = kPkiRoot;
        sizes[0] = sizeof kPkiRoot;
        memset(rs, 0x31, sizeof rs);
        CHECK(lp_document_open_memory(ctx, g_pdf, g_pdfLen, NULL, NULL, NULL, &sdoc) == LP_OK);
        lp_sign_options_init(&so);
        CHECK(so.size == sizeof so && so.digest == LP_SIGN_SHA256 && so.key_type == LP_SIGN_RSA && so.page == 0);
        CHECK(lp_document_sign_prepare(sdoc, &so, &ses) == LP_ERR_ARGUMENT && ses == NULL); /* no certificate */
        so.certificate = kPkiLeaf;
        so.certificate_size = sizeof kPkiLeaf;
        so.chain = chain;
        so.chain_sizes = sizes;
        so.chain_count = 1;
        so.key_type = LP_SIGN_ECDSA;
        so.reason = "c99";
        so.policy = 9;
        CHECK(lp_document_sign_prepare(sdoc, &so, &ses) == LP_ERR_ARGUMENT); /* unknown policy */
        so.policy = LP_SIGN_POLICY_AGE_1_9;
        CHECK(so.text == NULL && so.font_size == 0 && so.rotation == 0 && so.pages == NULL && so.new_page == 0);
        so.rect[0] = 10, so.rect[1] = 10, so.rect[2] = 90, so.rect[3] = 40;
        so.text = "$$SUBJECTCN$$ $$SIGNDATE=dd/MM/yyyy$$";
        so.mask_tax_ids = 1;
        so.rotation = 30;
        CHECK(lp_document_sign_prepare(sdoc, &so, &ses) == LP_ERR_ARGUMENT); /* rotation */
        so.rotation = 180;
        so.page_count = -1;
        CHECK(lp_document_sign_prepare(sdoc, &so, &ses) == LP_OK && ses != NULL);
        CHECK(lp_sign_session_data(ses, LP_SIGN_DATA_DIGEST, NULL, 0) == 32);
        n = lp_sign_session_data(ses, LP_SIGN_DATA_SESSION, NULL, 0);
        CHECK(n > 0);
        stored = (unsigned char*)malloc((size_t)n);
        CHECK(stored && lp_sign_session_data(ses, LP_SIGN_DATA_SESSION, stored, (size_t)n) == n);
        lp_sign_session_close(ses);
        CHECK(lp_sign_session_load(stored, (size_t)n, &back) == LP_OK && back != NULL);
        free(stored);
        CHECK(lp_sign_session_set_signature(back, rs, sizeof rs, LP_SIGN_ECDSA_RAW) == LP_OK);
        CHECK(lp_sign_session_data(back, LP_SIGN_DATA_SIGNATURE, NULL, 0) > 0);
        CHECK(lp_sign_session_write(back, sdoc, out) == LP_OK);
        lp_sign_session_close(back);
        lp_sign_session_close(NULL);
        lp_document_close(sdoc);
        CHECK(lp_document_open_file(ctx, out, NULL, &again) == LP_OK);
        CHECK(again && lp_document_signatures(again, &sigs) == LP_OK && lp_signatures_count(sigs) == 1);
        {
            /* the bytes hold; the value given is not a signature of them */
            lp_signature sg;
            lp_sign_check sc;
            lp_signature_init(&sg);
            CHECK(sg.digest == LP_CHECK_NOT_DONE && sg.value == LP_CHECK_NOT_DONE);
            CHECK(lp_signatures_get(sigs, 0, &sg) == LP_OK);
            CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_FAILED && sg.signing_certificate == LP_CHECK_PASSED);
            lp_sign_check_init(&sc);
            CHECK(sc.first_value_failure == -1 && sc.value_failures == 0);
            CHECK(lp_document_sign_check(again, &sc) == LP_OK);
            CHECK(sc.value_failures == 1 && sc.first_value_failure == 0 && sc.values_unchecked == 0);
        }
        lp_signatures_close(sigs);
        {
            /* validation data: the signer needs its status, the root does not */
            lp_validation* val = NULL;
            lp_validation_need need;
            lp_timestamp_options tso;
            lp_sign_session* tss = NULL;
            unsigned char ocspReq[512];
            int64_t qn;
            CHECK(lp_document_validation_begin(again, &val) == LP_OK && val != NULL);
            CHECK(lp_validation_certificate_count(val) == 2 && lp_validation_need_count(val) == 1);
            lp_validation_need_init(&need);
            CHECK(lp_validation_get_need(val, 0, &need) == LP_OK && need.kind == LP_NEED_REVOCATION);
            CHECK(strcmp(need.ocsp_url, "http://ocsp.example.test") == 0 && need.certificate >= 0);
            qn = lp_validation_request(val, 0, ocspReq, sizeof ocspReq);
            CHECK(qn > 0 && qn <= (int64_t)sizeof ocspReq && ocspReq[0] == 0x30);
            CHECK(lp_validation_add(val, "x", 1) == LP_ERR_FORMAT);
            lp_validation_close(val);
            lp_validation_close(NULL);
            lp_timestamp_options_init(&tso);
            CHECK(tso.size == sizeof tso && tso.digest == LP_SIGN_SHA256 && tso.reserve == 0);
            CHECK(lp_document_timestamp_prepare(again, &tso, &tss) == LP_OK && tss != NULL);
            CHECK(lp_sign_session_data(tss, LP_SIGN_DATA_DIGEST, NULL, 0) == -1);
            CHECK(lp_sign_session_data(tss, LP_SIGN_DATA_TIMESTAMP_REQUEST, NULL, 0) > 0);
            CHECK(lp_sign_session_set_timestamp(tss, "x", 1) == LP_ERR_FORMAT);
            lp_sign_session_close(tss);
        }
        lp_document_close(again);
        remove(out);
    }

    /* a signature container: ASiC-S with a CAdES signature over its one data object */
    {
        static const char mt[] = "application/vnd.etsi.asic-s+zip";
        lp_asic* asic = NULL;
        lp_asic_info ai;
        lp_asic_object ao;
        lp_asic_signature as;
        unsigned char back[64];
        size_t zn;
        zipAdd("mimetype", mt, sizeof mt - 1);
        zipAdd("content.txt", kPkiContent, sizeof kPkiContent);
        zipAdd("META-INF/signature.p7s", kPkiCmsCades, sizeof kPkiCmsCades);
        zn = zipFinish();
        CHECK(lp_asic_open_memory(ctx, g_zip, 10, NULL, &asic) == LP_ERR_FORMAT && asic == NULL);
        CHECK(lp_asic_open_memory(ctx, NULL, 0, NULL, &asic) == LP_ERR_FORMAT);
        CHECK(lp_asic_open_memory(ctx, g_zip, zn, "content.asics", &asic) == LP_OK && asic != NULL);
        lp_asic_info_init(&ai);
        CHECK(ai.size == sizeof ai && ai.main_object == -1);
        CHECK(lp_asic_get_info(asic, &ai) == LP_OK && ai.kind == LP_ASIC_S && strcmp(ai.mime_type, mt) == 0);
        CHECK(ai.object_count == 1 && ai.signature_count == 1 && ai.manifest_count == 0 && ai.main_object == 0);
        CHECK(strcmp(ai.problems, "") == 0);
        lp_asic_object_init(&ao);
        CHECK(lp_asic_object_get(asic, 0, &ao) == LP_OK && strcmp(ao.name, "content.txt") == 0);
        CHECK(ao.length == sizeof kPkiContent && strcmp(ao.mime_type, "text/plain") == 0 && ao.signature_count == 1);
        CHECK(lp_asic_object_data(asic, 0, back, sizeof back) == (int64_t)sizeof kPkiContent);
        CHECK(memcmp(back, kPkiContent, sizeof kPkiContent) == 0);
        lp_asic_signature_init(&as);
        CHECK(as.size == sizeof as && as.manifest == -1 && as.counter_signature_of == -1);
        CHECK(lp_asic_signature_get(asic, 0, &as) == LP_OK && as.format == LP_ASIC_CADES && as.counter_signature_of == -1);
        CHECK(as.digest == LP_CHECK_PASSED && as.value == LP_CHECK_PASSED && as.signing_certificate == LP_CHECK_PASSED);
        CHECK(as.references == LP_CHECK_NOT_DONE && as.level == LP_ASIC_LEVEL_B_B && as.cover_count == 1);
        CHECK(strcmp(as.name, "META-INF/signature.p7s") == 0 && strcmp(as.digest_algorithm, "SHA-256") == 0);
        CHECK(lp_asic_signature_covers(asic, 0, 0) == 0 && lp_asic_signature_covers(asic, 0, 1) == -1);
        CHECK(lp_asic_signature_certificate(asic, 0, 0, NULL, 0) == (int64_t)sizeof kPkiLeaf);
        CHECK(lp_asic_signature_get(asic, 1, &as) == LP_ERR_ARGUMENT);
        CHECK(lp_asic_manifest_count(asic) == 0);
        lp_asic_close(asic);
        lp_asic_close(NULL);
    }

    /* a container made and signed in steps, then given an archive time-stamp */
    {
        lp_asic_file files[2];
        lp_asic* made = NULL;
        lp_asic* signed1 = NULL;
        lp_asic* stamped = NULL;
        lp_asic_sign_options so;
        lp_asic_timestamp_options to;
        lp_asic_sign_session* ss = NULL;
        lp_asic_sign_session* resumed = NULL;
        lp_asic_signature as;
        lp_validation* v = NULL;
        unsigned char rs[64];
        unsigned char* buf;
        int64_t n;
        lp_asic_file_init(&files[0]);
        lp_asic_file_init(&files[1]);
        CHECK(files[0].size == sizeof files[0] && files[0].name == NULL);
        files[0].name = "content.txt";
        files[0].data = kPkiContent;
        files[0].length = sizeof kPkiContent;
        files[1].name = "content.txt";
        files[1].data = "x";
        files[1].length = 1;
        CHECK(lp_asic_create(ctx, LP_ASIC_E, files, 2, 0, &made) == LP_ERR_ARGUMENT && made == NULL);
        CHECK(lp_asic_create(ctx, LP_ASIC_S, files, 2, 0, &made) == LP_ERR_ARGUMENT);
        CHECK(lp_asic_create(NULL, LP_ASIC_E, files, 1, 0, &made) == LP_ERR_ARGUMENT);
        files[1].name = "more.txt";
        CHECK(lp_asic_create(ctx, LP_ASIC_E, files, 2, 1798761600, &made) == LP_OK && made != NULL);
        CHECK(lp_asic_data(made, NULL, 0) > 100 && lp_asic_data(NULL, NULL, 0) == -1);
        CHECK(lp_asic_signature_count(made) == 0 && lp_asic_object_count(made) == 2);

        lp_asic_sign_options_init(&so);
        CHECK(so.size == sizeof so && so.digest == LP_SIGN_SHA256 && so.key_type == LP_SIGN_RSA && so.time == 0);
        so.key_type = LP_SIGN_ECDSA;
        CHECK(lp_asic_sign_prepare(made, &so, &ss) == LP_ERR_ARGUMENT && ss == NULL);  /* no certificate */
        so.certificate = kPkiLeaf;
        so.certificate_size = sizeof kPkiLeaf;
        so.commitment = LP_COMMITMENT_CREATION;
        so.locality = "Sevilla";
        CHECK(lp_asic_sign_prepare(made, &so, &ss) == LP_OK && ss != NULL);
        CHECK(lp_asic_sign_session_data(ss, LP_SIGN_DATA_ATTRIBUTES, NULL, 0) > 100);
        CHECK(lp_asic_sign_session_data(ss, LP_SIGN_DATA_DIGEST, NULL, 0) == 32);
        CHECK(lp_asic_sign_session_data(ss, LP_SIGN_DATA_DIGEST_INFO, NULL, 0) == -1);
        CHECK(lp_asic_sign_session_data(ss, LP_SIGN_DATA_MANIFEST, NULL, 0) > 100);
        CHECK(lp_asic_sign_session_data(NULL, LP_SIGN_DATA_MANIFEST, NULL, 0) == -1);
        n = lp_asic_sign_session_data(ss, LP_SIGN_DATA_SESSION, NULL, 0);
        buf = (unsigned char*)malloc((size_t)n);
        CHECK(buf != NULL && lp_asic_sign_session_data(ss, LP_SIGN_DATA_SESSION, buf, (size_t)n) == n);
        lp_asic_sign_session_close(ss);
        CHECK(lp_asic_sign_session_load(buf, (size_t)n - 1, &resumed) == LP_ERR_FORMAT && resumed == NULL);
        CHECK(lp_asic_sign_session_load(buf, (size_t)n, &resumed) == LP_OK && resumed != NULL);
        free(buf);
        memset(rs, 0x42, sizeof rs);
        CHECK(lp_asic_sign_session_write(resumed, made, &signed1) == LP_ERR_ARGUMENT);
        CHECK(lp_asic_sign_session_set_signature(resumed, rs, sizeof rs, LP_SIGN_ECDSA_RAW) == LP_OK);
        CHECK(lp_asic_sign_session_data(resumed, LP_SIGN_DATA_TIMESTAMP_REQUEST, NULL, 0) > 0);
        CHECK(lp_asic_sign_session_set_timestamp(resumed, "x", 1) == LP_ERR_FORMAT);
        CHECK(lp_asic_sign_session_write(resumed, made, &signed1) == LP_OK && signed1 != NULL);
        lp_asic_sign_session_close(resumed);
        lp_asic_sign_session_close(NULL);
        lp_asic_signature_init(&as);
        CHECK(lp_asic_signature_get(signed1, 0, &as) == LP_OK && as.level == LP_ASIC_LEVEL_B_B);
        CHECK(as.digest == LP_CHECK_PASSED && as.references == LP_CHECK_PASSED && as.cover_count == 2);
        CHECK(strcmp(as.name, "META-INF/signature001.p7s") == 0);
        CHECK(lp_asic_validation_begin(signed1, &v) == LP_OK && v != NULL);
        CHECK(lp_validation_need_count(v) == 2);  /* the signer's issuer and revocation status */
        CHECK(lp_asic_validation_apply(v, signed1, 0, &stamped) == LP_ERR_ARGUMENT && stamped == NULL);
        lp_validation_close(v);

        lp_asic_timestamp_options_init(&to);
        CHECK(to.size == sizeof to && to.digest == LP_SIGN_SHA256 && to.policy == NULL);
        CHECK(lp_asic_timestamp_prepare(made, &to, &ss) == LP_ERR_ARGUMENT);  /* nothing signed */
        CHECK(lp_asic_timestamp_prepare(signed1, &to, &ss) == LP_OK && ss != NULL);
        CHECK(lp_asic_sign_session_data(ss, LP_SIGN_DATA_DIGEST, NULL, 0) == -1);
        CHECK(lp_asic_sign_session_data(ss, LP_SIGN_DATA_TIMESTAMP_REQUEST, NULL, 0) > 0);
        CHECK(lp_asic_sign_session_set_signature(ss, rs, sizeof rs, LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
        CHECK(lp_asic_sign_session_write(ss, signed1, &stamped) == LP_ERR_ARGUMENT);
        lp_asic_sign_session_close(ss);
        lp_asic_close(signed1);
        lp_asic_close(made);
    }

    /* trimming with nothing cached, and closing NULL handles, are harmless */
    lp_context_trim(ctx, 0);
    lp_document_close(NULL);
    lp_page_close(NULL);
    lp_cancel_destroy(NULL);
    lp_context_destroy(ctx);

    free(mem);
    printf("c_api: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
