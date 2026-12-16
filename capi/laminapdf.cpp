// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API over the engine. No exception crosses it: every entry point catches and maps to lp_status.
#include "laminapdf/laminapdf.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "color/color.h"
#include "content/interpreter.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "io/byte_source.h"
#include "raster/raster.h"
#include "syntax/document.h"

using namespace lamina;

namespace {

thread_local std::string g_error;

lp_status fail(lp_status s, const char* msg) {
    g_error = msg;
    return s;
}

#define LP_GUARD_BEGIN try {
#define LP_GUARD_END                                                    \
    }                                                                   \
    catch (const std::bad_alloc&) {                                     \
        return fail(LP_ERR_MEMORY, "out of memory");                    \
    }                                                                   \
    catch (...) {                                                       \
        return fail(LP_ERR_FORMAT, "internal error");                   \
    }

template <class T>
bool sized(const T* p) {
    return p && p->size >= sizeof(T);
}

}  // namespace

struct lp_context {
    std::atomic<int> refs{1};
    int threads = 1;
    std::string fontDir;
    size_t budget = 0;
    std::mutex mu;
    std::vector<lp_document*> docs;  // open documents, for lp_context_trim
};

struct lp_document {
    std::atomic<int> refs{1};
    lp_context* ctx = nullptr;
    std::unique_ptr<Document> doc;
    std::unique_ptr<FontStore> fonts;
    std::unique_ptr<ColorStore> color;
    std::unique_ptr<ImageStore> images;
    // Shared while pages load or render; exclusive to trim the image cache, which invalidates decoded images.
    std::shared_mutex use;
    void (*release)(void*) = nullptr;
    void* releaseUser = nullptr;
};

struct lp_page {
    lp_document* doc = nullptr;
    Page page;
    PageDL pd;
    PageIndex ix;
    mutable std::atomic<uint32_t> dropped{0};
};

struct lp_cancel {
    std::atomic<bool> fired{false};
};

namespace {

void ctxRelease(lp_context* c) {
    if (c && c->refs.fetch_sub(1) == 1) delete c;
}

void docRelease(lp_document* d) {
    if (!d || d->refs.fetch_sub(1) != 1) return;
    {
        std::lock_guard<std::mutex> lk(d->ctx->mu);
        auto& v = d->ctx->docs;
        v.erase(std::remove(v.begin(), v.end(), d), v.end());
    }
    lp_context* c = d->ctx;
    void (*release)(void*) = d->release;
    void* user = d->releaseUser;
    // The stores reference the document: destroy them first, then the document, then give the bytes back.
    d->images.reset();
    d->color.reset();
    d->fonts.reset();
    d->doc.reset();
    delete d;
    if (release) release(user);
    ctxRelease(c);
}

lp_status openStatus(const std::string& err) {
    if (err.find("password") != std::string::npos) return LP_ERR_PASSWORD;
    if (err.find("unsupported") != std::string::npos) return LP_ERR_UNSUPPORTED;
    return LP_ERR_FORMAT;
}

// Opens a document over 'src'. On failure the release callback is not called here: the caller decides.
lp_status openSource(lp_context* ctx, std::unique_ptr<ByteSource> src, const char* password, lp_document** out) {
    std::string err;
    std::unique_ptr<Document> doc = Document::open(std::move(src), err, password ? password : "");
    if (!doc) return fail(openStatus(err), err.empty() ? "cannot open document" : err.c_str());
    auto d = std::make_unique<lp_document>();
    d->ctx = ctx;
    d->fonts = std::make_unique<FontStore>(ctx->fontDir);
    d->color = std::make_unique<ColorStore>(*doc);
    d->images = std::make_unique<ImageStore>();
    d->images->color = d->color.get();
    d->doc = std::move(doc);
    ctx->refs.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->docs.push_back(d.get());
    }
    *out = d.release();
    return LP_OK;
}

void boxOf(const Page& p, lp_page_box* out) {
    out->x0 = p.box[0];
    out->y0 = p.box[1];
    out->x1 = p.box[2];
    out->y1 = p.box[3];
    out->rotate = ((p.rotate % 360) + 360) % 360 / 90 * 90;
}

bool nativeBgra() {
#if defined(__APPLE__) || defined(_WIN32)
    return true;
#else
    return false;
#endif
}

bool isBgra(lp_pixel_format f) {
    if (f == LP_PIXEL_NATIVE) return nativeBgra();
    return f == LP_BGRA8_PREMULTIPLIED || f == LP_BGRA8;
}

// The engine draws RGBA (R in the low byte) and the page is opaque, so premultiplied and straight alpha are
// the same bytes: formats differ only in the order of R and B.
void swapRB(uint8_t* row, int w) {
    uint32_t* p = reinterpret_cast<uint32_t*>(row);
    for (int x = 0; x < w; ++x) {
        const uint32_t v = p[x];
        p[x] = (v & 0xff00ff00u) | (v & 0xffu) << 16 | (v >> 16 & 0xffu);
    }
}

Viewport fit(const lp_page_box* b, int width, double zoom) {
    PageDL pd;
    pd.box[0] = b->x0, pd.box[1] = b->y0, pd.box[2] = b->x1, pd.box[3] = b->y1;
    return fitViewport(pd, b->rotate, width, zoom);
}

}  // namespace

extern "C" {

uint32_t lp_version(void) { return LAMINAPDF_VERSION; }
const char* lp_version_string(void) { return LAMINAPDF_VERSION_STRING; }
const char* lp_error_message(void) { return g_error.c_str(); }

/* ---- context ---- */

void lp_context_options_init(lp_context_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
}

lp_status lp_context_create(const lp_context_options* o, lp_context** out) {
    if (!out) return fail(LP_ERR_ARGUMENT, "null out");
    if (o && !sized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    LP_GUARD_BEGIN
    auto c = std::make_unique<lp_context>();
    const int cores = int(std::max(1u, std::thread::hardware_concurrency()));
    c->threads = o && o->threads > 0 ? std::min(o->threads, 256) : cores;
    if (o && o->font_dir) c->fontDir = o->font_dir;
    if (o) c->budget = o->cache_budget;
    *out = c.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_context_destroy(lp_context* ctx) { ctxRelease(ctx); }

void lp_context_trim(lp_context* ctx, size_t target) {
    if (!ctx) return;
    try {
        std::vector<lp_document*> docs;
        {
            std::lock_guard<std::mutex> lk(ctx->mu);
            for (lp_document* d : ctx->docs) {
                d->refs.fetch_add(1);
                docs.push_back(d);
            }
        }
        for (lp_document* d : docs) {
            {
                std::unique_lock<std::shared_mutex> lk(d->use);
                d->images->trim(target);
            }
            docRelease(d);
        }
    } catch (...) {
    }
}

/* ---- document ---- */

void lp_reader_init(lp_reader* r) {
    if (!r) return;
    std::memset(r, 0, sizeof *r);
    r->size = sizeof *r;
}

lp_status lp_document_open_file(lp_context* ctx, const char* path, const char* password, lp_document** out) {
    if (!ctx || !path || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    std::string err;
    auto src = mapFile(path, err);
    if (!src) return fail(LP_ERR_IO, err.c_str());
    return openSource(ctx, std::move(src), password, out);
    LP_GUARD_END
}

lp_status lp_document_open_fd(lp_context* ctx, int fd, const char* password, lp_document** out) {
    if (!ctx || fd < 0 || !out) return fail(LP_ERR_ARGUMENT, "null argument or bad descriptor");
    LP_GUARD_BEGIN
    std::string err;
    auto src = mapFd(fd, err);
#ifdef _WIN32
    if (!src) return fail(LP_ERR_UNSUPPORTED, err.c_str());
#else
    if (!src) return fail(LP_ERR_IO, err.c_str());
#endif
    return openSource(ctx, std::move(src), password, out);
    LP_GUARD_END
}

lp_status lp_document_open_memory(lp_context* ctx, const void* data, size_t length, const char* password,
                                  void (*release)(void*), void* user, lp_document** out) {
    if (!ctx || (!data && length) || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    lp_status s = openSource(ctx, borrowMemory(static_cast<const uint8_t*>(data), length), password, out);
    if (s != LP_OK) {
        if (release) release(user);
        return s;
    }
    (*out)->release = release;
    (*out)->releaseUser = user;
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_open_reader(lp_context* ctx, const lp_reader* r, const char* password, lp_document** out) {
    if (!ctx || !sized(r) || !r->read || !out) {
        if (r && r->close) r->close(r->user);
        return fail(LP_ERR_ARGUMENT, "null argument or reader size too small");
    }
    struct Closer {
        const lp_reader* r;
        ~Closer() { if (r->close) r->close(r->user); }
    } closer{r};
    LP_GUARD_BEGIN
    if (r->length > uint64_t(SIZE_MAX)) return fail(LP_ERR_MEMORY, "document larger than memory");
    const size_t n = size_t(r->length);
    std::unique_ptr<uint8_t[]> buf(n ? new uint8_t[n] : nullptr);
    for (size_t at = 0; at < n;) {
        const size_t got = r->read(r->user, at, buf.get() + at, n - at);
        if (got == 0 || got > n - at) return fail(LP_ERR_IO, "reader failed");
        at += got;
    }
    return openSource(ctx, adoptMemory(std::move(buf), n), password, out);
    LP_GUARD_END
}

void lp_document_close(lp_document* doc) { docRelease(doc); }

void lp_document_info_init(lp_document_info* i) {
    if (!i) return;
    std::memset(i, 0, sizeof *i);
    i->size = sizeof *i;
}

lp_status lp_document_get_info(lp_document* d, lp_document_info* out) {
    if (!d || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or info size too small");
    LP_GUARD_BEGIN
    Document& doc = *d->doc;
    out->page_count = int(std::min<size_t>(doc.pageCount(), size_t(INT32_MAX)));
    out->pages_complete = doc.pagesComplete();
    out->encrypted = doc.encrypted();
    out->repaired = doc.repaired();
    out->permissions = -1;
    if (doc.encrypted() && doc.trailer().t == ObjType::Dct) {
        if (const Obj* e = doc.trailer().d->get("Encrypt"))
            if (const Dict* ed = doc.dictOf(*e))
                if (const Obj* p = ed->get("P")) out->permissions = int32_t(int64_t(doc.resolve(*p).num(-1)));
    }
    out->pdf_version = doc.version();
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_complete_pages(lp_document* d) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null document");
    LP_GUARD_BEGIN
    d->doc->completePages();
    return LP_OK;
    LP_GUARD_END
}

void lp_page_box_init(lp_page_box* b) {
    if (!b) return;
    std::memset(b, 0, sizeof *b);
    b->size = sizeof *b;
}

lp_status lp_document_page_box(lp_document* d, int index, lp_page_box* out) {
    if (!d || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or box size too small");
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    const Page p = d->doc->page(size_t(index));
    if (!p.dict) return fail(LP_ERR_FORMAT, "page not found");
    boxOf(p, out);
    return LP_OK;
    LP_GUARD_END
}

/* ---- cancellation ---- */

lp_status lp_cancel_create(lp_cancel** out) {
    if (!out) return fail(LP_ERR_ARGUMENT, "null out");
    LP_GUARD_BEGIN
    *out = new lp_cancel;
    return LP_OK;
    LP_GUARD_END
}
void lp_cancel_fire(lp_cancel* c) {
    if (c) c->fired.store(true);
}
void lp_cancel_reset(lp_cancel* c) {
    if (c) c->fired.store(false);
}
void lp_cancel_destroy(lp_cancel* c) { delete c; }

/* ---- page ---- */

void lp_load_options_init(lp_load_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->annotations = 1;
}

lp_status lp_page_load(lp_document* d, int index, const lp_load_options* o, lp_page** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (o && !sized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    auto pg = std::make_unique<lp_page>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        pg->page = d->doc->page(size_t(index));
        if (!pg->page.dict) return fail(LP_ERR_FORMAT, "page not found");
        InterpOptions io;
        io.fonts = d->fonts.get();
        io.images = d->images.get();
        io.color = d->color.get();
        io.compact = true;
        io.annotations = !o || o->annotations;
        io.cancel = o && o->cancel ? &o->cancel->fired : nullptr;
        if (!interpretPage(*d->doc, pg->page, pg->pd, io)) return fail(LP_ERR_CANCELLED, "cancelled");
        buildIndex(pg->pd, pg->ix);
    }
    pg->dropped.store(pg->pd.dropped);
    d->refs.fetch_add(1);
    pg->doc = d;
    *out = pg.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_page_close(lp_page* page) {
    if (!page) return;
    lp_document* d = page->doc;
    delete page;
    docRelease(d);
}

lp_status lp_page_get_box(const lp_page* page, lp_page_box* out) {
    if (!page || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or box size too small");
    boxOf(page->page, out);
    return LP_OK;
}

uint32_t lp_page_dropped(const lp_page* page) { return page ? page->dropped.load() : 0; }

/* ---- render ---- */

void lp_render_params_init(lp_render_params* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
    p->matrix[0] = p->matrix[3] = 1;
    p->background = 0xffffffffu;
}

void lp_fit_matrix(const lp_page_box* b, int width, double zoom, double m[6]) {
    if (!b || !m || width <= 0) return;
    const Mat v = fit(b, width, zoom).m;
    m[0] = v.a, m[1] = v.b, m[2] = v.c, m[3] = v.d, m[4] = v.e, m[5] = v.f;
}

int lp_fit_height(const lp_page_box* b, int width) {
    if (!b || width <= 0) return 0;
    return std::max(0, fit(b, width, 0).h);
}

lp_status lp_page_render(const lp_page* page, const lp_render_params* p, lp_bitmap* dst) {
    if (!page || !sized(p) || !dst || !dst->pixels) return fail(LP_ERR_ARGUMENT, "null argument or params size too small");
    if (dst->width <= 0 || dst->height <= 0 || dst->stride % 4 != 0 || dst->stride / 4 < size_t(dst->width))
        return fail(LP_ERR_ARGUMENT, "bad bitmap size or stride");
    if (dst->format < LP_PIXEL_NATIVE || dst->format > LP_BGRA8) return fail(LP_ERR_ARGUMENT, "bad pixel format");
    for (double v : p->matrix)
        if (!std::isfinite(v)) return fail(LP_ERR_ARGUMENT, "matrix is not finite");
    LP_GUARD_BEGIN
    lp_document* d = page->doc;
    const bool bgra = isBgra(dst->format);
    const int w = dst->width, h = dst->height;
    uint8_t* base = static_cast<uint8_t*>(dst->pixels);
    if (p->background >> 24) {
        // 0xAARRGGBB -> RGBA bytes; drawn opaque whatever its alpha, as the page is.
        const uint32_t bg = 0xff000000u | (p->background >> 16 & 0xff) | (p->background & 0xff00) |
                            (p->background & 0xff) << 16;
        for (int y = 0; y < h; ++y) std::fill_n(reinterpret_cast<uint32_t*>(base + size_t(y) * dst->stride), w, bg);
    } else if (bgra) {
        for (int y = 0; y < h; ++y) swapRB(base + size_t(y) * dst->stride, w);
    }
    Viewport vp;
    vp.w = w;
    vp.h = h;
    vp.m = Mat{p->matrix[0], p->matrix[1], p->matrix[2], p->matrix[3], p->matrix[4], p->matrix[5]};
    RasterOptions ro;
    ro.threads = p->threads > 0 ? std::min(p->threads, 256) : d->ctx->threads;
    ro.thinFull = p->thin_lines == 0;
    ro.stride = int(dst->stride / 4);
    ro.cancel = p->cancel ? &p->cancel->fired : nullptr;
    RasterStats st;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        rasterize(page->pd, vp, reinterpret_cast<uint32_t*>(base), ro, &st, &page->ix);
    }
    if (bgra)
        for (int y = 0; y < h; ++y) swapRB(base + size_t(y) * dst->stride, w);
    page->dropped.fetch_or(st.dropped);
    if (d->ctx->budget) {
        std::unique_lock<std::shared_mutex> lk(d->use, std::try_to_lock);
        if (lk.owns_lock() && d->images->bytes() > d->ctx->budget) d->images->trim(d->ctx->budget);
    }
    if (st.cancelled) return fail(LP_ERR_CANCELLED, "cancelled");
    return LP_OK;
    LP_GUARD_END
}

}  // extern "C"
