/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
 * SPDX-License-Identifier: MIT
 *
 * leyenda-viewer: a minimal PDF viewer built on the LeyendaPDF C API and SDL3.
 *
 *   leyenda-viewer [options] [file.pdf]
 *     --page N          start at page N
 *     --size WxH        window size in points
 *     --fit-width       fit the page width instead of the whole page
 *     --fit-content     fit the page's content, without its margins (one page mode)
 *     --measure X,Y;X,Y;…  measure mode with these points (page units), as Z and clicks do
 *     --snap X,Y        snap mode with the pointer at X,Y (page units), as A and a move of the pointer do
 *     --inspect X,Y     tell what the page draws at X,Y (page units), as a click does in inspect mode (J)
 *     --compare FILE    mark what differs from the same page of FILE: red removed, green added, orange changed
 *     --zoom F          magnify F times around the centre
 *     --thin            thin lines by coverage
 *     --icc FILE        the display's ICC profile: colours converted for it
 *     --ranges MS       read the file as if it were remote: only the byte ranges the engine asks for, each round
 *                       of requests taking MS milliseconds; the requests and bytes are logged
 *     --password P      password for an encrypted document
 *     --outline         show the outline
 *     --layers          show the layers
 *     --screenshot F    save the window as a PNG once the page is rendered, and quit
 *     --continuous      all pages in one column (M switches)
 *     --cache DIR       keep page images in DIR between runs
 *     --diagnostics     continuous, with tile states and the engine's numbers shown (D)
 *     --ink X1,Y1,X2,Y2...  draw a pen stroke on the page (page units) before the screenshot
 *     --mark y|u|x      with --select-all: highlight, underline or strike out the page's text
 *
 * One page at a time; zoom and pan with mouse, keyboard or touch (pinch, drag with inertia, double tap,
 * swipe or edge taps to turn pages, a tap shows the toolbar), links, the outline and layers. The page is rendered on a worker thread
 * into a bitmap the size of the visible part of the page, and while a render is pending the previous one
 * is shown scaled. In continuous mode the pages scroll in one column, drawn from the engine's tiles; D shows
 * their states and the engine's numbers. P draws with a pen or a highlighter; Y, U and X highlight,
 * underline and strike out the selected text; Ctrl+Z and Ctrl+Y undo and redo, Ctrl+S saves the edits.
 * Press H for the keys.
 */
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <leyendapdf/leyendapdf.h>

/* LP_PIXEL_NATIVE is BGRA on Apple platforms and Windows and RGBA elsewhere: pick the texture to match. */
#if defined(__APPLE__) || defined(_WIN32)
#define TEXTURE_FORMAT SDL_PIXELFORMAT_BGRA32
#else
#define TEXTURE_FORMAT SDL_PIXELFORMAT_RGBA32
#endif

#define MIN_PAGE_PX 32.0
#define MAX_PAGE_PX 1048576.0
#define BACKDROP 0x3a, 0x3c, 0x40

/* ------------------------------------------------------------------------------------------------ */
/* Render worker                                                                                     */

/* How pages look: as the file says, night, sepia paper, a 16-grey e-paper panel, scans in clean black and white. */
enum { LOOK_NORMAL, LOOK_NIGHT, LOOK_SEPIA, LOOK_EPAPER, LOOK_CLEAN, LOOK_COUNT };
static const char* const look_names[LOOK_COUNT] = {"normal", "night", "sepia", "epaper", "clean"};

static const char* const night_image_names[3] = {"scans inverted", "all inverted", "kept"};
static const char* const overprint_names[3] = {"automatic (PDF/X)", "on", "off"};

static void set_look(lp_render_params* rp, int look, int night_images, int overprint) {
    rp->night_images = night_images;
    rp->overprint = overprint;
    if (look == LOOK_NIGHT) rp->look = LP_LOOK_NIGHT;
    if (look == LOOK_CLEAN) rp->look = LP_LOOK_CLEAN_SCAN;
    if (look == LOOK_SEPIA) rp->paper = 0xF4ECD8;
    if (look == LOOK_EPAPER) {
        rp->text_darken = 60;
        rp->contrast = 20;
        rp->levels = 16;
    }
}

typedef struct Job {
    unsigned doc_gen; /* which document the job belongs to */
    int page;
    int page_px;   /* page width in pixels */
    double ox, oy; /* page's top-left corner in window pixels */
    int win_w, win_h;
    int thin_lines;
    int look; /* LOOK_* */
    int night_images; /* LP_NIGHT_IMAGES_* */
    int overprint;    /* LP_OVERPRINT_* */
    const lp_layers* layers;
    unsigned layers_gen; /* changes when a layer is turned on or off */
    uint64_t edit_gen;   /* the page's edit generation */
} Job;

typedef struct Result {
    Job job;
    lp_status status;
    int x, y, w, h; /* rendered rectangle in window pixels, for job's view */
    void* pixels;
    double load_ms, ms; /* load_ms: 0 when the page was already loaded */
    unsigned dropped;
    lp_text* text;      /* the page's text, the first time the page is delivered */
    lp_links* links;    /* the page's links, with the text */
    lp_annots* annots;  /* the page's annotations, with the text */
    char error[256];
} Result;

/* The display's colour profile (--icc), set once at start and read by the render threads; NULL for sRGB. */
static lp_display_profile* display_profile;

static struct {
    SDL_Mutex* lock;
    SDL_Condition* cond;
    SDL_Thread* thread;
    lp_cancel* cancel;
    lp_document* doc; /* borrowed; replaced only while the worker is idle */
    bool has_job, busy, quit, has_result;
    Job job;
    Result result;
    Uint32 event;
} W;

static lp_page* worker_page;
static lp_document* worker_page_doc;
static bool ranges_wait(void);
static int worker_page_index = -1;
static bool worker_text_sent; /* the text of worker_page has reached the main thread */

static bool same_job(const Job* a, const Job* b) {
    return a->doc_gen == b->doc_gen && a->page == b->page && a->page_px == b->page_px && a->ox == b->ox &&
           a->oy == b->oy && a->win_w == b->win_w && a->win_h == b->win_h && a->thin_lines == b->thin_lines && a->look == b->look && a->night_images == b->night_images && a->overprint == b->overprint &&
           a->layers == b->layers && a->layers_gen == b->layers_gen && a->edit_gen == b->edit_gen;
}

static void run_job(lp_document* doc, const Job* j, Result* r) {
    SDL_zerop(r);
    r->job = *j;
    const Uint64 t0 = SDL_GetTicksNS();

    if (!worker_page || worker_page_doc != doc || worker_page_index != j->page ||
        lp_page_generation(worker_page) != lp_document_page_generation(doc, j->page)) {
        lp_page_close(worker_page);
        worker_page = NULL;
        lp_load_options lo;
        lp_load_options_init(&lo);
        lo.cancel = W.cancel;
        while (lp_document_page_ready(doc, j->page) == LP_ERR_PENDING && ranges_wait()) {}
        r->status = lp_page_load(doc, j->page, &lo, &worker_page);
        if (r->status != LP_OK) {
            SDL_strlcpy(r->error, lp_error_message(), sizeof r->error);
            return;
        }
        worker_page_doc = doc;
        worker_page_index = j->page;
        worker_text_sent = false;
        r->load_ms = (double)(SDL_GetTicksNS() - t0) / 1e6;
    }
    if (!worker_text_sent) {
        if (lp_page_text(worker_page, &r->text) != LP_OK) r->text = NULL;
        if (lp_page_links(worker_page, &r->links) != LP_OK) r->links = NULL;
        if (lp_page_annots(worker_page, &r->annots) != LP_OK) r->annots = NULL;
    }
    const Uint64 t1 = SDL_GetTicksNS();

    lp_page_box box;
    lp_page_box_init(&box);
    lp_page_get_box(worker_page, &box);
    const int page_h = lp_fit_height(&box, j->page_px);

    /* Only the part of the page inside the window is rendered. */
    const int x0 = SDL_max(0, (int)SDL_floor(j->ox));
    const int y0 = SDL_max(0, (int)SDL_floor(j->oy));
    const int x1 = SDL_min(j->win_w, (int)SDL_ceil(j->ox + j->page_px));
    const int y1 = SDL_min(j->win_h, (int)SDL_ceil(j->oy + page_h));
    r->x = x0, r->y = y0, r->w = x1 - x0, r->h = y1 - y0;
    if (r->w <= 0 || r->h <= 0) {
        r->w = r->h = 0;
        r->status = LP_OK;
        return;
    }
    r->pixels = SDL_malloc((size_t)r->w * (size_t)r->h * 4);
    if (!r->pixels) {
        r->status = LP_ERR_MEMORY;
        SDL_strlcpy(r->error, "out of memory", sizeof r->error);
        return;
    }

    lp_render_params rp;
    lp_render_params_init(&rp);
    lp_fit_matrix(&box, j->page_px, 1.0, rp.matrix); /* the whole page, page_px wide, at (0, 0) */
    rp.matrix[4] += j->ox - x0;                      /* ...moved so that the bitmap is the visible part */
    rp.matrix[5] += j->oy - y0;
    rp.thin_lines = j->thin_lines;
    set_look(&rp, j->look, j->night_images, j->overprint);
    rp.dither_x = x0 - (int)SDL_floor(j->ox);
    rp.dither_y = y0 - (int)SDL_floor(j->oy);
    rp.cancel = W.cancel;
    rp.layers = j->layers;
    rp.display = display_profile;
    lp_bitmap bm = {r->pixels, r->w, r->h, (size_t)r->w * 4, LP_PIXEL_NATIVE};
    r->status = lp_page_render(worker_page, &rp, &bm);
    if (r->status != LP_OK) SDL_strlcpy(r->error, lp_error_message(), sizeof r->error);
    r->dropped = lp_page_dropped(worker_page);
    r->ms = (double)(SDL_GetTicksNS() - t1) / 1e6;
}

static int SDLCALL worker_main(void* unused) {
    (void)unused;
    SDL_LockMutex(W.lock);
    for (;;) {
        while (!W.has_job && !W.quit) SDL_WaitCondition(W.cond, W.lock);
        if (W.quit) break;
        const Job job = W.job;
        lp_document* doc = W.doc;
        W.has_job = false;
        W.busy = true;
        lp_cancel_reset(W.cancel); /* under the lock: a newer request fires it again */
        SDL_UnlockMutex(W.lock);

        Result r;
        run_job(doc, &job, &r);

        SDL_LockMutex(W.lock);
        W.busy = false;
        if (r.status == LP_ERR_CANCELLED) {
            SDL_free(r.pixels);
            lp_text_close(r.text); /* sent with the next result instead */
            lp_links_close(r.links);
            lp_annots_close(r.annots);
        } else {
            if (W.has_result) {
                SDL_free(W.result.pixels);
                if (!r.text && W.result.text && W.result.job.page == r.job.page) {
                    r.text = W.result.text;
                    r.links = W.result.links;
                    r.annots = W.result.annots;
                } else {
                    lp_text_close(W.result.text);
                    lp_links_close(W.result.links);
                    lp_annots_close(W.result.annots);
                }
            }
            if (r.text || r.links || r.annots) worker_text_sent = true;
            W.result = r;
            W.has_result = true;
            SDL_Event e;
            SDL_zero(e);
            e.type = W.event;
            SDL_PushEvent(&e);
        }
        SDL_BroadcastCondition(W.cond);
    }
    lp_page_close(worker_page);
    worker_page = NULL;
    SDL_UnlockMutex(W.lock);
    return 0;
}

/* Replaces the latest request; the one in progress, if any, is cancelled. */
static void worker_request(const Job* j) {
    SDL_LockMutex(W.lock);
    W.job = *j;
    W.has_job = true;
    if (W.busy) lp_cancel_fire(W.cancel);
    SDL_SignalCondition(W.cond);
    SDL_UnlockMutex(W.lock);
}

/* Swaps the document after cancelling and waiting for the worker. Returns the previous one. */
static lp_document* worker_set_document(lp_document* doc) {
    SDL_LockMutex(W.lock);
    W.has_job = false;
    lp_cancel_fire(W.cancel);
    while (W.busy) SDL_WaitCondition(W.cond, W.lock);
    lp_document* old = W.doc;
    W.doc = doc;
    lp_page_close(worker_page); /* safe: the worker is idle */
    worker_page = NULL;
    worker_page_index = -1;
    SDL_UnlockMutex(W.lock);
    return old;
}

/* ------------------------------------------------------------------------------------------------ */
/* Viewer state                                                                                      */

typedef enum Fit { FIT_PAGE, FIT_WIDTH, FIT_NONE } Fit;
typedef enum Input { INPUT_NONE, INPUT_GOTO, INPUT_PASSWORD, INPUT_FIND, INPUT_TEXT } Input;

static struct {
    SDL_Window* window;
    SDL_Renderer* renderer;
    lp_context* ctx;
    Uint32 open_event;

    char path[1024];
    char name[256];
    lp_document* doc;
    unsigned doc_gen;
    int pages;
    int page;
    double page_w, page_h; /* displayed page size in points (rotation applied) */
    lp_page_box box;       /* of the current page */

    lp_text* text;         /* text of page text_page, from the render worker */
    int text_page;
    int sel_page, sel_a, sel_b; /* selection: anchor and moving end, characters; sel_page -1: none */
    bool selecting;
    char query[128];
    int hit_page, hit_index, hit_count; /* current search match; hit_page -1: none */
    bool hit_reveal;                    /* scroll the match into view once its text is here */
    bool select_all_pending;            /* --select-all: once the text is here */
    int mark_pending;                   /* --mark: the LP_MARKUP_* kind to apply to that selection */
    lp_links* links;                    /* links of page text_page */
    lp_annots* annots;                  /* annotations of page text_page */
    bool hand;                          /* the pointer is over a link */

    /* The outline panel. */
    bool toc;
    bool toc_loaded;
    int toc_n;
    lp_outline* outline;
    lp_outline_item* toc_items;
    bool* toc_open;
    int toc_scroll; /* first visible row */

    /* The layer panel (shares the outline panel's place). */
    bool lay;
    lp_layers* layers; /* null until the panel is first shown */
    unsigned layers_gen;
    int lay_scroll;

    Fit fit;
    double page_px; /* displayed page width in pixels */
    double ox, oy;  /* page's top-left corner in window pixels */
    int thin_lines;
    int look;
    int night_images;
    int overprint;
    bool info, help;
    double wheel; /* accumulated wheel steps for page turns */

    Input input;
    char input_text[128];

    Job requested;
    bool any_requested;

    SDL_Texture* tex;
    Result shown; /* geometry of tex (pixels freed) */
    bool has_shown;

    char message[300];
    Uint64 message_until;

    bool toolbar;

    /* Drawing: 0 off, 1 pen, 2 highlighter. The stroke being drawn is in page units. */
    int pen;
    bool drawing;
    float* stroke;
    int stroke_n, stroke_cap; /* points */

    const char* screenshot; /* --screenshot: save and quit when the view is rendered */
    bool quit_after_shot;
    int shot_count;
} V;

/* Touch: one finger pans (with inertia), two fingers pinch, taps and swipes are recognised on release. */
static struct {
    SDL_FingerID id[2];
    double x[2], y[2]; /* window pixels */
    int n;
    bool multi, moved; /* this gesture had two fingers / moved beyond the tap slop */
    double sx, sy;     /* where the gesture started */
    double vx, vy;     /* pan velocity, pixels per second */
    Uint64 last_move;
    double d0, px0, mx0, my0, ox0, oy0; /* pinch start */
    bool tap_pending;
    Uint64 tap_time;
    double tap_x, tap_y;
    bool flinging;
    Uint64 fling_time;
    Uint64 down_time;
    bool long_press; /* the finger is selecting text */
    double toc_drag; /* panel scrolling not yet applied, pixels */
} T;

#define TAP_MS 280
#define LONG_PRESS_MS 500

static void message(const char* text) {
    SDL_strlcpy(V.message, text, sizeof V.message);
    V.message_until = SDL_GetTicks() + 5000;
}

static void window_px(int* w, int* h) { SDL_GetWindowSizeInPixels(V.window, w, h); }

static double page_h_px(void) { return V.page_px * V.page_h / V.page_w; }

/* ------------------------------------------------------------------------------------------------ */
/* Continuous mode: every page in one column, drawn from the engine's tiles (lp_view)                 */

#define PAGE_GAP 8.0 /* points between pages */

static float ui_scale(void);
static void draw_text_panel(float scale, float x, float y, const char* const* lines, int n);
static void go_to(int page, bool from_bottom);
static void clamp_view(void);

typedef struct TexEntry {
    Uint64 id;
    SDL_Texture* tex;
} TexEntry;

static struct {
    bool on;
    lp_view* view;
    double* rects; /* x, y, width, height per page, in points */
    int n;
    double width, height; /* of the whole column */
    double s;             /* window pixels per point */
    double x, y;          /* the point at the window's top-left corner */
    double vx, vy;        /* points per second, while moving */
    Uint64 last_move;     /* SDL_GetTicksNS of the last movement */
    TexEntry* tex;
    int tex_n, tex_cap;
    lp_view_draw* list;
    int list_cap;
    uint32_t state;
    int look, night_images, overprint, thin_lines; /* applied to the view */
    bool overlay;         /* D: tile states and the view's diagnostics */
    Uint32 event;         /* posted by the view when tiles are ready */
    SDL_AtomicInt posted;
    const char* cache_dir;
} C;

static void SDLCALL cont_wake(void* user) {
    (void)user;
    if (SDL_GetAtomicInt(&C.posted)) return;
    SDL_SetAtomicInt(&C.posted, 1);
    SDL_Event e;
    SDL_zero(e);
    e.type = C.event;
    SDL_PushEvent(&e);
}

static void cont_apply_render(void) {
    lp_render_params rp;
    lp_render_params_init(&rp);
    rp.thin_lines = V.thin_lines;
    rp.display = display_profile;
    set_look(&rp, V.look, V.night_images, V.overprint);
    lp_view_set_render(C.view, &rp);
    C.look = V.look;
    C.night_images = V.night_images;
    C.overprint = V.overprint;
    C.thin_lines = V.thin_lines;
}

static void cont_drop_textures(void) {
    for (int i = 0; i < C.tex_n; ++i) SDL_DestroyTexture(C.tex[i].tex);
    C.tex_n = 0;
}

static void cont_destroy(void) {
    if (C.view) lp_view_destroy(C.view);
    C.view = NULL;
    cont_drop_textures();
    SDL_free(C.rects);
    C.rects = NULL;
    C.n = 0;
}

/* The pages one under the other, centred. */
static bool cont_create(void) {
    cont_destroy();
    if (!V.doc) return false;
    C.rects = (double*)SDL_calloc((size_t)V.pages * 4, sizeof(double));
    if (!C.rects) return false;
    C.n = V.pages;
    C.width = 0;
    double y = 0;
    for (int i = 0; i < C.n; ++i) {
        lp_page_box b;
        lp_page_box_init(&b);
        if (lp_document_page_box(V.doc, i, &b) != LP_OK) b.x0 = b.y0 = 0, b.x1 = 612, b.y1 = 792;
        const bool swap = b.rotate == 90 || b.rotate == 270;
        const double w = SDL_fabs(b.x1 - b.x0), h = SDL_fabs(b.y1 - b.y0);
        C.rects[4 * i + 2] = swap ? h : w;
        C.rects[4 * i + 3] = swap ? w : h;
        C.rects[4 * i + 1] = y;
        y += C.rects[4 * i + 3] + PAGE_GAP;
        C.width = SDL_max(C.width, C.rects[4 * i + 2]);
    }
    C.height = y - PAGE_GAP;
    for (int i = 0; i < C.n; ++i) C.rects[4 * i] = (C.width - C.rects[4 * i + 2]) / 2;
    lp_view_options o;
    lp_view_options_init(&o);
    o.wake = cont_wake;
    if (lp_view_create(V.doc, &o, &C.view) != LP_OK) {
        message(lp_error_message());
        cont_destroy();
        return false;
    }
    lp_view_set_layout(C.view, C.rects, C.n);
    cont_apply_render();
    return true;
}

static int cont_page_at(double y) {
    int lo = 0, hi = C.n - 1;
    while (lo < hi) { /* the last page whose top is above y */
        const int mid = (lo + hi + 1) / 2;
        if (C.rects[4 * mid + 1] <= y) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

static void cont_clamp(void) {
    int ww, wh;
    window_px(&ww, &wh);
    const double vw = ww / C.s, vh = wh / C.s;
    C.x = vw >= C.width ? (C.width - vw) / 2 : SDL_clamp(C.x, 0, C.width - vw);
    C.y = vh >= C.height ? (C.height - vh) / 2 : SDL_clamp(C.y, 0, C.height - vh);
    if (C.n) V.page = cont_page_at(C.y + vh / 2);
}

static void cont_moved(double ox, double oy) {
    const Uint64 now = SDL_GetTicksNS();
    const double dt = (double)(now - C.last_move) / 1e9;
    if (dt > 0 && dt < 0.2) {
        C.vx = 0.7 * (C.x - ox) / dt + 0.3 * C.vx;
        C.vy = 0.7 * (C.y - oy) / dt + 0.3 * C.vy;
    } else {
        C.vx = C.vy = 0;
    }
    C.last_move = now;
}

static void cont_pan(double dx, double dy) {
    const double ox = C.x, oy = C.y;
    C.x -= dx / C.s;
    C.y -= dy / C.s;
    cont_clamp();
    cont_moved(ox, oy);
}

static void cont_zoom_at(double f, double cx, double cy) {
    const double px = C.x + cx / C.s, py = C.y + cy / C.s;
    C.s = SDL_clamp(C.s * f, MIN_PAGE_PX / C.width, MAX_PAGE_PX / C.width);
    C.x = px - cx / C.s;
    C.y = py - cy / C.s;
    V.fit = FIT_NONE;
    const double ox = C.x, oy = C.y;
    cont_clamp();
    cont_moved(ox, oy);
}

static void cont_fit(void) {
    int ww, wh;
    window_px(&ww, &wh);
    if (!C.n) return;
    const double* r = &C.rects[4 * V.page]; /* the current page fits */
    const double cy = C.y + wh / C.s / 2;
    if (V.fit == FIT_WIDTH) C.s = ww / r[2];
    else if (V.fit == FIT_PAGE) C.s = SDL_min(ww / r[2], wh / (r[3] + 2 * PAGE_GAP));
    C.x = r[0] + r[2] / 2 - ww / C.s / 2;
    C.y = cy - wh / C.s / 2;
    cont_clamp();
}

static void cont_go_to(int page) {
    page = SDL_clamp(page, 0, C.n - 1);
    C.y = C.rects[4 * page + 1] - PAGE_GAP / 2;
    cont_clamp();
    V.page = page;
}

/* Switches between one page at a time and the continuous column, at the same page and zoom. */
static void cont_toggle(void) {
    if (!V.doc) {
        C.on = !C.on;
        return;
    }
    int ww, wh;
    window_px(&ww, &wh);
    if (!C.on) {
        const int page = V.page;
        const double s = V.page_px / V.page_w;
        if (!cont_create()) return;
        C.on = true;
        C.s = s;
        C.x = -V.ox / s + C.rects[4 * page];
        C.y = C.rects[4 * page + 1] - V.oy / s;
        cont_clamp();
        if (V.fit != FIT_NONE) cont_fit();
        message("Continuous: all pages in one column (M: one page)");
    } else {
        const double s = C.s;
        const int page = V.page;
        const double top = C.rects[4 * page + 1], left = C.rects[4 * page];
        cont_destroy();
        C.on = false;
        go_to(page, false);
        if (V.fit == FIT_NONE) {
            V.page_px = s * V.page_w;
            V.ox = (left - C.x) * s;
            V.oy = (top - C.y) * s;
            clamp_view();
        }
        message("One page at a time (M: continuous)");
    }
}

static SDL_Texture* cont_texture(Uint64 id) {
    for (int i = 0; i < C.tex_n; ++i)
        if (C.tex[i].id == id) return C.tex[i].tex;
    return NULL;
}

/* Takes the finished tiles as textures, drops evicted ones and tells the view where the window is. */
static void cont_update(void) {
    if (!C.view) return;
    if (C.look != V.look || C.night_images != V.night_images || C.overprint != V.overprint || C.thin_lines != V.thin_lines) {
        cont_drop_textures();
        cont_apply_render();
    }
    int ww, wh;
    window_px(&ww, &wh);
    const Uint64 now = SDL_GetTicksNS();
    const bool moving = T.n > 0 || T.flinging || (now - C.last_move) / 1000000 < 120;
    lp_viewport vp;
    lp_viewport_init(&vp);
    vp.x = C.x, vp.y = C.y, vp.width = ww / C.s, vp.height = wh / C.s, vp.scale = C.s;
    if (moving) vp.vx = C.vx, vp.vy = C.vy, vp.flags = LP_VIEWPORT_MOVING;
    lp_view_update(C.view, &vp);
    SDL_SetAtomicInt(&C.posted, 0);
    lp_view_tile t[32];
    for (int n; (n = lp_view_take_ready(C.view, t, 32)) > 0;)
        for (int i = 0; i < n; ++i) {
            SDL_Texture* tex = SDL_CreateTexture(V.renderer, TEXTURE_FORMAT, SDL_TEXTUREACCESS_STATIC,
                                                 t[i].pixel_width, t[i].pixel_height);
            if (tex) {
                SDL_UpdateTexture(tex, NULL, t[i].pixels, (int)t[i].stride);
                if (C.tex_n == C.tex_cap) {
                    const int cap = C.tex_cap ? C.tex_cap * 2 : 256;
                    TexEntry* grown = (TexEntry*)SDL_realloc(C.tex, sizeof(TexEntry) * (size_t)cap);
                    if (!grown) {
                        SDL_DestroyTexture(tex);
                        tex = NULL;
                    } else {
                        C.tex = grown, C.tex_cap = cap;
                    }
                }
                if (tex) {
                    C.tex[C.tex_n].id = t[i].id;
                    C.tex[C.tex_n++].tex = tex;
                }
            }
            lp_view_free_pixels(C.view, t[i].id);
        }
    Uint64 gone[64];
    for (int n; (n = lp_view_take_evicted(C.view, gone, 64)) > 0;)
        for (int k = 0; k < n; ++k)
            for (int i = 0; i < C.tex_n; ++i)
                if (C.tex[i].id == gone[k]) {
                    SDL_DestroyTexture(C.tex[i].tex);
                    C.tex[i] = C.tex[--C.tex_n];
                    break;
                }
}

static void draw_overlay(float scale);

static void cont_draw(void) {
    int ww, wh;
    window_px(&ww, &wh);
    const double vh = wh / C.s;
    for (int i = cont_page_at(C.y); i < C.n && C.rects[4 * i + 1] < C.y + vh; ++i) {
        const SDL_FRect r = {(float)((C.rects[4 * i] - C.x) * C.s), (float)((C.rects[4 * i + 1] - C.y) * C.s),
                             (float)(C.rects[4 * i + 2] * C.s), (float)(C.rects[4 * i + 3] * C.s)};
        SDL_SetRenderDrawColor(V.renderer, 255, 255, 255, 255);
        SDL_RenderFillRect(V.renderer, &r);
    }
    for (;;) {
        const int n = lp_view_draw_list(C.view, C.list, C.list_cap, &C.state);
        if (n <= C.list_cap) {
            for (int i = 0; i < n; ++i) {
                const lp_view_draw* d = &C.list[i];
                SDL_Texture* tex = cont_texture(d->id);
                if (!tex) continue;
                /* Edges rounded to whole pixels so that neighbouring tiles meet without seams. */
                const float x0 = SDL_roundf((float)((d->x - C.x) * C.s)), y0 = SDL_roundf((float)((d->y - C.y) * C.s));
                const float x1 = SDL_roundf((float)((d->x + d->width - C.x) * C.s));
                const float y1 = SDL_roundf((float)((d->y + d->height - C.y) * C.s));
                const SDL_FRect dst = {x0, y0, x1 - x0, y1 - y0};
                SDL_RenderTexture(V.renderer, tex, NULL, &dst);
            }
            break;
        }
        lp_view_draw* grown = (lp_view_draw*)SDL_realloc(C.list, sizeof(lp_view_draw) * (size_t)n);
        if (!grown) break;
        C.list = grown, C.list_cap = n;
    }
    if (C.overlay) draw_overlay(ui_scale());
}

/* Tiles outlined by state (green drawable, yellow ready, orange rendering, blue queued, grey held back),
   and the view's numbers. */
static void draw_overlay(float scale) {
    int n = lp_view_tile_infos(C.view, NULL, 0);
    lp_view_tile_info* info = n > 0 ? (lp_view_tile_info*)SDL_malloc(sizeof *info * (size_t)n) : NULL;
    if (info) n = SDL_min(n, lp_view_tile_infos(C.view, info, n));
    int ww, wh;
    window_px(&ww, &wh);
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    for (int i = 0; info && i < n; ++i) {
        const lp_view_tile_info* t = &info[i];
        static const Uint8 colour[5][3] = {{40, 200, 80}, {230, 210, 40}, {250, 140, 30}, {60, 130, 250}, {150, 150, 150}};
        const Uint8* c = colour[SDL_clamp(t->state, 0, 4)];
        const SDL_FRect r = {(float)((t->x - C.x) * C.s) + 1, (float)((t->y - C.y) * C.s) + 1,
                             (float)(t->width * C.s) - 2, (float)(t->height * C.s) - 2};
        if (r.x > ww || r.y > wh || r.x + r.w < 0 || r.y + r.h < 0) continue;
        SDL_SetRenderDrawColor(V.renderer, c[0], c[1], c[2], t->level == LP_VIEW_PREVIEW ? 90 : 200);
        SDL_RenderRect(V.renderer, &r);
        if (t->from_disk) {
            SDL_SetRenderDrawColor(V.renderer, 200, 60, 220, 160);
            const SDL_FRect m = {r.x + 2, r.y + 2, 6 * scale, 6 * scale};
            SDL_RenderFillRect(V.renderer, &m);
        }
    }
    SDL_free(info);
    lp_view_stats st;
    lp_view_stats_init(&st);
    lp_view_get_stats(C.view, &st);
    char l[8][96];
    int nl = 0;
    SDL_snprintf(l[nl++], sizeof l[0], "level %d  %s%s  updates %lld", st.level,
                 (C.state & LP_VIEW_COMPLETE) ? "complete" : "partial", (C.state & LP_VIEW_BUSY) ? "  busy" : "",
                 (long long)st.updates);
    SDL_snprintf(l[nl++], sizeof l[0], "queue %d: screen %d target %d ahead %d", st.queued, st.queued_by_priority[0],
                 st.queued_by_priority[1], st.queued_by_priority[2]);
    SDL_snprintf(l[nl++], sizeof l[0], "  background %d held %d  rendering %d", st.queued_by_priority[3],
                 st.held_back, st.rendering);
    SDL_snprintf(l[nl++], sizeof l[0], "tiles %d previews %d  %.1f / %.0f MB", st.tiles, st.previews,
                 st.bytes / 1048576.0, st.budget / 1048576.0);
    SDL_snprintf(l[nl++], sizeof l[0], "render %.1f p95 %.1f max %.1f ms", st.render_ms, st.render_ms_p95,
                 st.render_ms_max);
    SDL_snprintf(l[nl++], sizeof l[0], "preview %.1f ms  page load %.1f ms", st.preview_ms, st.page_load_ms);
    SDL_snprintf(l[nl++], sizeof l[0], "rendered %lld cancelled %lld  hits %.0f%%", (long long)st.rendered,
                 (long long)st.cancelled, st.screen_wanted ? 100.0 * st.screen_present / st.screen_wanted : 0.0);
    if (C.cache_dir)
        SDL_snprintf(l[nl++], sizeof l[0], "disk %lld read (%.2f ms) %lld missed %.0f MB", (long long)st.from_disk,
                     st.disk_read_ms, (long long)st.disk_misses, st.disk_usage / 1048576.0);
    const char* lines[8];
    for (int i = 0; i < nl; ++i) lines[i] = l[i];
    draw_text_panel(scale, 8 * scale / 2, wh - (nl * (SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE + 4) + 24) * scale, lines, nl);
}

static void clamp_view(void) {
    if (C.on) {
        if (C.view) cont_clamp();
        return;
    }
    if (!V.doc || V.page_w <= 0) return;
    int ww, wh;
    window_px(&ww, &wh);
    V.page_px = SDL_clamp(V.page_px, MIN_PAGE_PX, MAX_PAGE_PX);
    const double pw = V.page_px, ph = page_h_px();
    V.ox = pw <= ww ? (ww - pw) / 2 : SDL_clamp(V.ox, ww - pw, 0.0);
    V.oy = ph <= wh ? (wh - ph) / 2 : SDL_clamp(V.oy, wh - ph, 0.0);
}

static void apply_fit(void) {
    if (C.on) {
        if (C.view) cont_fit();
        return;
    }
    if (!V.doc || V.page_w <= 0) return;
    int ww, wh;
    window_px(&ww, &wh);
    if (V.fit == FIT_PAGE) V.page_px = SDL_min((double)ww, wh * V.page_w / V.page_h);
    if (V.fit == FIT_WIDTH) V.page_px = ww;
    clamp_view();
}

/* Zoom so that the page's content, without its margins, fills the window's width (one page mode). */
static void fit_content(void) {
    if (!V.doc) return;
    if (C.on) {
        message("Fit content: one page mode only (M)");
        return;
    }
    lp_page* pg = NULL;
    if (lp_page_load(V.doc, V.page, NULL, &pg) != LP_OK) return;
    double cb[4];
    lp_page_box b;
    lp_page_box_init(&b);
    lp_scan_crop_options so; /* scans without the scanner's borders and punch holes */
    lp_scan_crop_options_init(&so);
    so.margin = 0;
    if (lp_page_scan_crop(pg, &so, cb) != LP_OK || lp_page_get_box(pg, &b) != LP_OK || cb[2] <= cb[0]) {
        message("No content on this page");
        lp_page_close(pg);
        return;
    }
    lp_page_close(pg);
    /* the content's corners on the page drawn 1000 px wide, rotated */
    const int fitW = 1000;
    double m[6], x0 = 1e300, y0 = 1e300, x1 = -1e300;
    lp_fit_matrix(&b, fitW, 1, m);
    for (int i = 0; i < 4; ++i) {
        const double x = cb[i & 1 ? 2 : 0], y = cb[i & 2 ? 3 : 1];
        const double px = m[0] * x + m[2] * y + m[4], py = m[1] * x + m[3] * y + m[5];
        x0 = SDL_min(x0, px), x1 = SDL_max(x1, px), y0 = SDL_min(y0, py);
    }
    int ww, wh;
    window_px(&ww, &wh);
    const double pad = 8;
    V.page_px = SDL_clamp(fitW * (ww - 2 * pad) / (x1 - x0), MIN_PAGE_PX, MAX_PAGE_PX);
    const double k = V.page_px / fitW;
    V.ox = pad - x0 * k;
    V.oy = pad - y0 * k;
    V.fit = FIT_NONE;
    clamp_view();
    char text[96];
    SDL_snprintf(text, sizeof text, "Content %.0f x %.0f pt of %.0f x %.0f", cb[2] - cb[0], cb[3] - cb[1], b.x1 - b.x0,
                 b.y1 - b.y0);
    message(text);
}

/* Zoom by factor f keeping the window point (cx, cy) on the same spot of the page. */
static void zoom_at(double f, double cx, double cy) {
    if (!V.doc) return;
    if (C.on) {
        cont_zoom_at(f, cx, cy);
        return;
    }
    const double old = V.page_px;
    V.page_px = SDL_clamp(old * f, MIN_PAGE_PX, MAX_PAGE_PX);
    const double k = V.page_px / old;
    V.ox = cx - (cx - V.ox) * k;
    V.oy = cy - (cy - V.oy) * k;
    V.fit = FIT_NONE;
    clamp_view();
}

static void zoom_center(double f) {
    int ww, wh;
    window_px(&ww, &wh);
    zoom_at(f, ww / 2.0, wh / 2.0);
}

static void pan(double dx, double dy) {
    if (C.on) {
        cont_pan(dx, dy);
        return;
    }
    V.ox += dx;
    V.oy += dy;
    clamp_view();
}

static void go_to(int page, bool from_bottom) {
    if (!V.doc) return;
    if (C.on && C.view) {
        cont_go_to(page);
        return;
    }
    page = SDL_clamp(page, 0, V.pages - 1);
    lp_page_box box;
    lp_page_box_init(&box);
    if (lp_document_page_box(V.doc, page, &box) != LP_OK) { /* still being read: keep the last size */
        box.x0 = box.y0 = 0, box.x1 = V.page_w > 0 ? V.page_w : 612, box.y1 = V.page_h > 0 ? V.page_h : 792;
    }
    V.box = box;
    const bool swap = box.rotate == 90 || box.rotate == 270;
    const double w = SDL_fabs(box.x1 - box.x0), h = SDL_fabs(box.y1 - box.y0);
    const double nw = swap ? h : w, nh = swap ? w : h;
    if (V.fit == FIT_NONE && V.page_w > 0) V.page_px *= nw / V.page_w; /* same scale across page sizes */
    if (page != V.page) V.sel_page = -1, V.selecting = false;
    V.page = page;
    V.page_w = nw > 0 ? nw : 1;
    V.page_h = nh > 0 ? nh : 1;
    if (V.fit != FIT_NONE) apply_fit();
    int ww, wh;
    window_px(&ww, &wh);
    V.oy = from_bottom ? wh - page_h_px() : 0;
    clamp_view();
}

static void request_render(void) {
    if (!V.doc || C.on) return;
    int ww, wh;
    window_px(&ww, &wh);
    Job j;
    SDL_zero(j);
    j.doc_gen = V.doc_gen;
    j.page = V.page;
    j.page_px = (int)SDL_lround(V.page_px);
    j.ox = SDL_round(V.ox);
    j.oy = SDL_round(V.oy);
    j.win_w = ww;
    j.win_h = wh;
    j.thin_lines = V.thin_lines;
    j.look = V.look;
    j.night_images = V.night_images;
    j.overprint = V.overprint;
    j.layers = V.layers;
    j.layers_gen = V.layers_gen;
    j.edit_gen = lp_document_page_generation(V.doc, V.page);
    if (V.any_requested && same_job(&j, &V.requested)) return;
    V.requested = j;
    V.any_requested = true;
    worker_request(&j);
}

/* ------------------------------------------------------------------------------------------------ */
/* Text: selection and search                                                                        */

/* Page units -> window pixels for the current view. */
static void view_matrix(double m[6]) {
    lp_fit_matrix(&V.box, (int)SDL_lround(V.page_px), 1.0, m);
    m[4] += V.ox, m[5] += V.oy;
}

static void to_window(const double m[6], double x, double y, float* wx, float* wy) {
    *wx = (float)(m[0] * x + m[2] * y + m[4]);
    *wy = (float)(m[1] * x + m[3] * y + m[5]);
}

static bool to_page(double wx, double wy, double* x, double* y) {
    double m[6];
    view_matrix(m);
    const double det = m[0] * m[3] - m[1] * m[2];
    if (det == 0) return false;
    const double dx = wx - m[4], dy = wy - m[5];
    *x = (m[3] * dx - m[2] * dy) / det;
    *y = (m[0] * dy - m[1] * dx) / det;
    return true;
}

static bool have_text(void) { return V.doc && !C.on && V.text && V.text_page == V.page; }

/* ------------------------------------------------------------------------------------------------ */
/* Drawing                                                                                           */

static void pen_style(lp_ink_style* st) {
    lp_ink_style_init(st);
    if (V.pen == 3 || V.pen == 4) { /* the lasso's outline, the eraser's track */
        st->color[0] = st->color[1] = st->color[2] = 0.4f;
        st->width = 1, st->opacity = 0.8f;
    } else if (V.pen == 2) {
        st->color[0] = 1, st->color[1] = 0.85f, st->color[2] = 0;
        st->width = 14, st->opacity = 0.45f, st->blend = LP_INK_MULTIPLY;
    } else {
        st->color[0] = 0.1f, st->color[1] = 0.25f, st->color[2] = 0.85f;
        st->width = 2;
    }
}

static void pen_add(double wx, double wy) {
    double x, y;
    if (!to_page(wx, wy, &x, &y)) return;
    if (V.stroke_n == V.stroke_cap) {
        const int cap = V.stroke_cap ? V.stroke_cap * 2 : 256;
        float* p = (float*)SDL_realloc(V.stroke, (size_t)cap * 2 * sizeof(float));
        if (!p) return;
        V.stroke = p, V.stroke_cap = cap;
    }
    V.stroke[2 * V.stroke_n] = (float)x;
    V.stroke[2 * V.stroke_n + 1] = (float)y;
    ++V.stroke_n;
}

/* Adds the stroke in V.stroke to the current page. */
static void pen_commit(void) {
    if (!V.doc || V.stroke_n == 0) return;
    lp_ink_style st;
    pen_style(&st);
    /* A scribble over something erases it instead (the eraser, P, erases by area). */
    if (V.pen == 4 || lp_stroke_is_scribble(V.stroke, V.stroke_n)) {
        lp_eraser e;
        lp_eraser_init(&e);
        e.mode = V.pen == 4 ? LP_ERASE_AREA : LP_ERASE_STROKE;
        e.flags = V.pen == 4 ? 0 : LP_ERASE_ANNOTS;
        e.radius = V.pen == 4 ? 6 : 2;
        int changed = 0;
        if (lp_document_erase(V.doc, V.page, V.stroke, V.stroke_n, &e, &changed) != LP_OK) message(lp_error_message());
        else if (V.pen != 4 && changed == 0) goto draw; /* nothing under the scribble: it is ink after all */
        return;
    }
draw:;
    /* Shift held when the pen lifts: the stroke straightened into the shape it looks like, if any. */
    if (V.pen == 1 && (SDL_GetModState() & SDL_KMOD_SHIFT)) {
        lp_ink_stroke one = {V.stroke, NULL, V.stroke_n};
        lp_shape sh;
        lp_shape_init(&sh);
        if (lp_fit_shape(&one, 1, 0, &sh) == LP_OK && sh.kind != LP_SHAPE_NONE) {
            lp_markup m;
            lp_markup_init(&m, LP_MARKUP_LINE);
            SDL_memcpy(m.color, st.color, sizeof m.color);
            m.width = st.width;
            if (lp_shape_markup(&sh, &m) == LP_OK && lp_document_add_markup(V.doc, V.page, &m, NULL, 0) == LP_OK) return;
        }
    }
    lp_ink_stroke k = {V.stroke, NULL, V.stroke_n};
    char ink[LP_ANNOT_ID_MAX];
    if (lp_document_add_ink(V.doc, V.page, &k, 1, &st, ink, sizeof ink) != LP_OK) {
        char m[300];
        SDL_snprintf(m, sizeof m, "Cannot draw here: %s", lp_error_message());
        message(m);
        return;
    }
    /* A stroke along a line of text becomes an underline, strike-through or highlight of its words (Ctrl+Z: the
       ink again). */
    if (have_text()) {
        lp_ink_snap_options so;
        lp_ink_snap_options_init(&so);
        so.tool = V.pen == 2 ? LP_INK_SNAP_HIGHLIGHTER : LP_INK_SNAP_PEN;
        so.width = st.width;
        lp_ink_snap sn;
        lp_ink_snap_init(&sn);
        if (lp_snap_ink_text(V.text, V.stroke, V.stroke_n, &so, &sn) == LP_OK && sn.kind)
            lp_document_snap_ink(V.doc, V.page, ink, &sn, NULL, 0);
    }
}

static void clear_selection(void);

/* Marks the selected text: LP_MARKUP_HIGHLIGHT, _UNDERLINE, _STRIKEOUT; _REPLACE or _CARET with 'text'. */
static void mark_selection_text(int kind, const char* text) {
    if (!V.doc || V.sel_page != V.page || !have_text()) {
        message("Select some text first (Shift+drag)");
        return;
    }
    const int a = SDL_min(V.sel_a, V.sel_b), n = SDL_abs(V.sel_b - V.sel_a) + 1;
    lp_quad q[256];
    const int count = SDL_min(256, lp_text_selection(V.text, a, n, q, 256));
    if (count <= 0) return;
    lp_markup m;
    lp_markup_init(&m, kind);
    m.quads = q;
    m.quad_count = count;
    m.text = text;
    if (lp_document_add_markup(V.doc, V.page, &m, NULL, 0) != LP_OK) {
        char msg[300];
        SDL_snprintf(msg, sizeof msg, "Cannot mark here: %s", lp_error_message());
        message(msg);
        return;
    }
    clear_selection();
}

static void mark_selection(int kind) { mark_selection_text(kind, NULL); }

/* The last tape laid, and its page. */
static char last_tape[LP_ANNOT_ID_MAX];
static int last_tape_page = -1;
static bool last_tape_hidden, last_tape_layered;

/* Tape over the selection: one strip over the box of all its lines. */
static void tape_selection(void) {
    if (!V.doc || V.sel_page != V.page || !have_text()) {
        message("Select some text first (Shift+drag)");
        return;
    }
    const int a = SDL_min(V.sel_a, V.sel_b), n = SDL_abs(V.sel_b - V.sel_a) + 1;
    lp_quad q[256];
    const int count = SDL_min(256, lp_text_selection(V.text, a, n, q, 256));
    if (count <= 0) return;
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_TAPE);
    m.x0 = m.x1 = q[0].x0, m.y0 = m.y1 = q[0].y0;
    for (int i = 0; i < count; ++i) {
        const double xs[4] = {q[i].x0, q[i].x1, q[i].x2, q[i].x3}, ys[4] = {q[i].y0, q[i].y1, q[i].y2, q[i].y3};
        for (int k = 0; k < 4; ++k) {
            m.x0 = SDL_min(m.x0, xs[k]), m.x1 = SDL_max(m.x1, xs[k]);
            m.y0 = SDL_min(m.y0, ys[k]), m.y1 = SDL_max(m.y1, ys[k]);
        }
    }
    m.x0 -= 2, m.y0 -= 2, m.x1 += 2, m.y1 += 2;
    if (lp_document_add_markup(V.doc, V.page, &m, last_tape, sizeof last_tape) != LP_OK) {
        message("Cannot tape here");
        return;
    }
    last_tape_page = V.page, last_tape_hidden = last_tape_layered = false;
    clear_selection();
}

/* Lifts the last tape, or lays it again; or moves it into the layer "Notes" and out. */
static void last_tape_toggle(bool layer) {
    if (!V.doc || last_tape_page < 0) {
        message("Tape some text first (Shift+P)");
        return;
    }
    lp_status st;
    if (layer) {
        st = lp_document_set_annot_layer(V.doc, last_tape_page, last_tape, last_tape_layered ? NULL : "Notes");
        if (st == LP_OK) last_tape_layered = !last_tape_layered;
        message(last_tape_layered ? "The tape is in the layer Notes" : "The tape is in no layer");
    } else {
        st = lp_document_set_annot_hidden(V.doc, last_tape_page, last_tape, !last_tape_hidden);
        if (st == LP_OK) last_tape_hidden = !last_tape_hidden;
    }
    if (st != LP_OK) message("The tape is gone");
}

/* The selected text attached as a text file, its icon at the page's top-left corner. */
static void attach_selection(void) {
    if (!V.doc || V.sel_page != V.page || !have_text()) {
        message("Select some text first (Shift+drag)");
        return;
    }
    const int a = SDL_min(V.sel_a, V.sel_b), n = SDL_abs(V.sel_b - V.sel_a) + 1;
    const size_t len = lp_text_utf8(V.text, a, n, NULL, 0);
    char* text = (char*)SDL_malloc(len + 1);
    lp_page_box b;
    lp_page_box_init(&b);
    if (!text || lp_document_page_box(V.doc, V.page, &b) != LP_OK) {
        SDL_free(text);
        return;
    }
    lp_text_utf8(V.text, a, n, text, len + 1);
    lp_file_annot f;
    lp_file_annot_init(&f);
    f.x = b.x0 + 4, f.y = b.y1 - 4;
    f.data = text, f.data_size = len;
    f.file_name = "selection.txt";
    f.mime_type = "text/plain";
    f.icon = LP_FILE_ICON_PAPERCLIP;
    message(lp_document_add_file_annot(V.doc, V.page, &f, NULL, 0) == LP_OK ? "Attached" : "Cannot attach here");
    SDL_free(text);
    clear_selection();
}

/* The text markup an INPUT_TEXT is for: LP_MARKUP_REPLACE, LP_MARKUP_CARET, or LP_MARKUP_FREE_TEXT with
   text_intent. */
static int text_kind, text_intent;

/* Free text in the middle of the current page: typewriter text, or a callout pointing at the page's top-left
   quarter. */
static void add_free_text(int intent, const char* text) {
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_document_page_box(V.doc, V.page, &b) != LP_OK) return;
    const double cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2, w = b.x1 - b.x0, h = b.y1 - b.y0;
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    m.intent = intent;
    m.text = text;
    m.x0 = cx - 90, m.y0 = cy - 20, m.x1 = cx + 90, m.y1 = cy + 20;
    float tip[2] = {(float)(b.x0 + w / 4), (float)(b.y1 - h / 4)};
    if (intent == LP_FREE_TEXT_CALLOUT) {
        m.points = tip, m.point_count = 1;
        m.line_start = LP_LINE_END_OPEN_ARROW;
        m.color[0] = 0.8f, m.color[1] = 0.1f, m.color[2] = 0.1f;
        m.width = 1;
        m.has_fill = 1, m.fill[0] = 1, m.fill[1] = 1, m.fill[2] = 0.85f;
    }
    if (lp_document_add_markup(V.doc, V.page, &m, NULL, 0) != LP_OK) {
        char msg[300];
        SDL_snprintf(msg, sizeof msg, "Cannot write here: %s", lp_error_message());
        message(msg);
    }
}

/* Lasso (P, fourth press): the annotations inside the outline drawn, moved with the arrows (Shift: farther),
   turned with , and . (15 degrees about their middle), ink recoloured with /. */
#define LASSO_MAX 64
static char lasso_ids[LASSO_MAX][LP_ANNOT_ID_MAX];
static int lasso_n, lasso_page = -1, lasso_colour;
static double lasso_cx, lasso_cy;

static void lasso_select(void) {
    lasso_n = 0;
    if (!V.doc || V.stroke_n < 3) return;
    lp_page* pg = NULL;
    if (lp_page_load(V.doc, V.page, NULL, &pg) != LP_OK) return;
    lp_annots* a = NULL;
    if (lp_page_annots(pg, &a) == LP_OK) {
        double* poly = (double*)SDL_malloc((size_t)V.stroke_n * 2 * sizeof(double));
        int idx[LASSO_MAX];
        if (poly) {
            for (int i = 0; i < 2 * V.stroke_n; ++i) poly[i] = V.stroke[i];
            const int n = SDL_min(LASSO_MAX, lp_annots_lasso(a, poly, V.stroke_n, 0.5, idx, LASSO_MAX));
            double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
            for (int i = 0; i < n; ++i) {
                lp_annot an;
                lp_annot_init(&an);
                if (lp_annots_get(a, idx[i], &an) != LP_OK || !an.name || !an.name[0]) continue;
                SDL_strlcpy(lasso_ids[lasso_n++], an.name, LP_ANNOT_ID_MAX);
                x0 = SDL_min(x0, an.x0), y0 = SDL_min(y0, an.y0), x1 = SDL_max(x1, an.x1), y1 = SDL_max(y1, an.y1);
            }
            lasso_cx = 0.5 * (x0 + x1), lasso_cy = 0.5 * (y0 + y1);
            SDL_free(poly);
        }
        lp_annots_close(a);
    }
    lp_page_close(pg);
    lasso_page = V.page;
    char m[160];
    SDL_snprintf(m, sizeof m, lasso_n ? "%d selected: arrows move, , . turn, / recolours ink" : "Nothing inside", lasso_n);
    message(m);
}

static void lasso_transform(const double t[6]) {
    const char* ids[LASSO_MAX];
    for (int i = 0; i < lasso_n; ++i) ids[i] = lasso_ids[i];
    if (lp_document_transform_annots(V.doc, V.page, ids, lasso_n, t) != LP_OK) {
        message(lp_error_message());
        return;
    }
    const double x = lasso_cx, y = lasso_cy;
    lasso_cx = t[0] * x + t[2] * y + t[4], lasso_cy = t[1] * x + t[3] * y + t[5];
}

/* Keys for a lasso selection; true when taken. */
static bool lasso_key(const SDL_KeyboardEvent* k) {
    if (V.pen != 3 || lasso_n == 0 || lasso_page != V.page || !V.doc) return false;
    const double step = (k->mod & SDL_KMOD_SHIFT) ? 10 : 2;
    double t[6] = {1, 0, 0, 1, 0, 0};
    switch (k->key) {
    case SDLK_LEFT: t[4] = -step; break;
    case SDLK_RIGHT: t[4] = step; break;
    case SDLK_UP: t[5] = step; break;
    case SDLK_DOWN: t[5] = -step; break;
    case SDLK_COMMA: case SDLK_PERIOD: {
        const double a = (k->key == SDLK_COMMA ? 15 : -15) * SDL_PI_D / 180, c = SDL_cos(a), s = SDL_sin(a);
        t[0] = c, t[1] = s, t[2] = -s, t[3] = c;
        t[4] = lasso_cx - c * lasso_cx + s * lasso_cy, t[5] = lasso_cy - s * lasso_cx - c * lasso_cy;
        break;
    }
    case SDLK_SLASH: {
        static const float colours[3][3] = {{0.85f, 0.1f, 0.1f}, {0.1f, 0.25f, 0.85f}, {0, 0, 0}};
        const char* ids[LASSO_MAX];
        for (int i = 0; i < lasso_n; ++i) ids[i] = lasso_ids[i];
        lp_restyle r;
        lp_restyle_init(&r);
        r.what = LP_RESTYLE_COLOR;
        lasso_colour = (lasso_colour + 1) % 3;
        SDL_memcpy(r.color, colours[lasso_colour], sizeof r.color);
        if (lp_document_restyle_annots(V.doc, V.page, ids, lasso_n, &r) != LP_OK) message(lp_error_message());
        return true;
    }
    default: return false;
    }
    lasso_transform(t);
    return true;
}

static void pen_end(void) {
    V.drawing = false;
    if (V.pen == 3) lasso_select();
    else pen_commit();
    V.stroke_n = 0;
}

static void toc_free(void);
static void toc_toggle(void);

/* After pages were arranged or rotated (or that was undone): the page count, the continuous layout and the
   outline follow; the search starts again. */
static void pages_refresh(void) {
    lp_document_info info;
    lp_document_info_init(&info);
    if (lp_document_get_info(V.doc, &info) != LP_OK) return;
    const int n = info.page_count > 0 ? info.page_count : 1;
    bool same = n == V.pages;
    if (C.view) {
        same = same && C.n == n;
        for (int i = 0; same && i < n; ++i) {
            lp_page_box b;
            lp_page_box_init(&b);
            if (lp_document_page_box(V.doc, i, &b) != LP_OK) continue;
            const bool swap = b.rotate == 90 || b.rotate == 270;
            const double w = SDL_fabs(b.x1 - b.x0), h = SDL_fabs(b.y1 - b.y0);
            same = C.rects[4 * i + 2] == (swap ? h : w) && C.rects[4 * i + 3] == (swap ? w : h);
        }
    }
    if (same) return;
    V.pages = n;
    V.hit_page = -1;
    if (V.toc_loaded) {
        const bool shown = V.toc;
        toc_free();
        if (shown) toc_toggle();
    }
    if (C.view) cont_create();
    V.page = SDL_clamp(V.page, 0, V.pages - 1);
}

static void toc_reload(void);

/* Takes the last edit back (redo: makes it again) and shows its page. */
static void edit_undo(bool redo) {
    if (!V.doc) return;
    int page = -1;
    const lp_status st = redo ? lp_document_redo(V.doc, &page) : lp_document_undo(V.doc, &page);
    if (st != LP_OK) {
        message(redo ? "Nothing to redo" : "Nothing to undo");
        return;
    }
    pages_refresh();
    toc_reload();
    if (page >= 0 && page < V.pages) go_to(page, false);
}

enum { PAGE_ROTATE_CW, PAGE_ROTATE_CCW, PAGE_DUPLICATE, PAGE_DELETE, PAGE_EARLIER, PAGE_LATER, PAGE_EXTRACT,
       PAGE_NEW_BLANK, PAGE_NEW_LINED, PAGE_NEW_GRID, PAGE_NEW_DOTTED, PAGE_MARGIN };

/* An operation on the shown page; the page shown after it is the one operated on. */
/* A stamp in the middle of the current page: the next standard one, or a sticker (a round badge, its corners
   transparent). */
static void add_stamp(bool sticker) {
    static int next = 0;
    if (!V.doc) return;
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_document_page_box(V.doc, V.page, &b) != LP_OK) return;
    const double cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2;
    lp_status st;
    if (sticker) {
        enum { N = 64 };
        static uint8_t px[N * N * 4];
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                const double dx = x + 0.5 - N / 2.0, dy = y + 0.5 - N / 2.0, r = SDL_sqrt(dx * dx + dy * dy);
                uint8_t* p = px + 4 * (y * N + x);
                const bool ring = r > N / 2.0 - 6;
                p[0] = ring ? 200 : 255, p[1] = ring ? 120 : 200, p[2] = ring ? 0 : 40;
                p[3] = (uint8_t)SDL_clamp((N / 2.0 - r) * 255, 0, 255);
            }
        lp_image_stamp is;
        lp_image_stamp_init(&is);
        is.rgba = px, is.width = N, is.height = N, is.stride = N * 4;
        is.x0 = cx - 30, is.y0 = cy - 30, is.x1 = cx + 30, is.y1 = cy + 30;
        is.name = "Sticker";
        st = lp_document_add_image_stamp(V.doc, V.page, &is, NULL, 0);
    } else {
        const char* name = lp_standard_stamp(next++);
        if (!name) next = 1, name = lp_standard_stamp(0);
        lp_markup m;
        lp_markup_init_stamp(&m, name);
        m.x0 = cx - 90, m.y0 = cy - 25, m.x1 = cx + 90, m.y1 = cy + 25;
        st = lp_document_add_markup(V.doc, V.page, &m, NULL, 0);
    }
    if (st != LP_OK) {
        char msg[300];
        SDL_snprintf(msg, sizeof msg, "Cannot stamp here: %s", lp_error_message());
        message(msg);
    }
}

static void page_op(int op) {
    if (!V.doc) return;
    const int p = V.page, n = V.pages;
    int* order = (int*)SDL_malloc(sizeof(int) * (size_t)(n + 1));
    if (!order) return;
    int count = 0, show = p;
    lp_status st = LP_OK;
    switch (op) {
    case PAGE_ROTATE_CW:
    case PAGE_ROTATE_CCW: st = lp_document_rotate_pages(V.doc, &p, 1, op == PAGE_ROTATE_CW ? 90 : -90); break;
    case PAGE_NEW_BLANK:
    case PAGE_NEW_LINED:
    case PAGE_NEW_GRID:
    case PAGE_NEW_DOTTED: {
        /* After the shown page, of its size. */
        lp_page_box b;
        lp_page_box_init(&b);
        lp_new_page np;
        lp_new_page_init(&np);
        if (lp_document_page_box(V.doc, p, &b) == LP_OK) {
            const bool swap = b.rotate == 90 || b.rotate == 270;
            np.width = SDL_fabs(swap ? b.y1 - b.y0 : b.x1 - b.x0);
            np.height = SDL_fabs(swap ? b.x1 - b.x0 : b.y1 - b.y0);
        }
        np.template_kind = op == PAGE_NEW_LINED ? LP_PAGE_LINED : op == PAGE_NEW_GRID ? LP_PAGE_GRID
                         : op == PAGE_NEW_DOTTED ? LP_PAGE_DOTTED : LP_PAGE_BLANK;
        st = lp_document_insert_blank_pages(V.doc, p + 1, 1, &np);
        show = p + 1;
        break;
    }
    case PAGE_MARGIN: {
        /* A margin on the right as shown, a third of the page wide, to write beside it; again: none. */
        double m[4] = {0, 0, 0, 0};
        lp_document_page_margins(V.doc, p, m);
        const bool has = m[0] > 0 || m[1] > 0 || m[2] > 0 || m[3] > 0;
        lp_page_box b;
        lp_page_box_init(&b);
        if (!has && lp_document_page_box(V.doc, p, &b) == LP_OK) {
            const bool swap = b.rotate == 90 || b.rotate == 270;
            m[2] = SDL_floor(SDL_fabs(swap ? b.y1 - b.y0 : b.x1 - b.x0) / 3);
        }
        if (has) m[0] = m[1] = m[2] = m[3] = 0;
        st = lp_document_set_page_margins(V.doc, p, m);
        if (st == LP_OK) message(has ? "Margin removed" : "Margin added on the right");
        break;
    }
    case PAGE_EXTRACT: {
        char out[sizeof V.path + 32];
        const char* dot = SDL_strrchr(V.path, '.');
        const size_t stem = dot ? (size_t)(dot - V.path) : SDL_strlen(V.path);
        SDL_snprintf(out, sizeof out, "%.*s-page-%d.pdf", (int)stem, V.path, p + 1);
        st = lp_document_extract_pages(V.doc, &p, 1, out, 0);
        if (st == LP_OK) {
            char m[sizeof out + 16];
            SDL_snprintf(m, sizeof m, "Saved %s", out);
            message(m);
        }
        break;
    }
    default:
        for (int i = 0; i < n; ++i) {
            if (op == PAGE_DELETE && i == p) continue;
            if (op == PAGE_EARLIER && i == p - 1) order[count++] = p;
            if ((op == PAGE_EARLIER || op == PAGE_LATER) && i == p) continue;
            order[count++] = i;
            if (op == PAGE_DUPLICATE && i == p) order[count++] = p;
            if (op == PAGE_LATER && i == p + 1) order[count++] = p;
        }
        if (op == PAGE_LATER && p + 1 >= n) order[count++] = p;  /* already last */
        if (op == PAGE_EARLIER) show = SDL_max(p - 1, 0);
        if (op == PAGE_LATER) show = SDL_min(p + 1, n - 1);
        if (op == PAGE_DELETE) show = SDL_min(p, n - 2);
        if (op == PAGE_DUPLICATE) show = p + 1;
        st = count > 0 ? lp_document_arrange_pages(V.doc, order, count) : LP_ERR_ARGUMENT;
        break;
    }
    SDL_free(order);
    if (st != LP_OK) {
        char m[300];
        SDL_snprintf(m, sizeof m, "Not done: %s", op == PAGE_DELETE && n == 1 ? "a document needs a page" : lp_error_message());
        message(m);
        return;
    }
    pages_refresh();
    go_to(SDL_clamp(show, 0, V.pages - 1), false);
}

static void pen_toggle(void) {
    V.pen = (V.pen + 1) % 5;
    lasso_n = 0;
    message(V.pen == 1   ? "Pen: drag to draw (P: highlighter)"
            : V.pen == 2 ? "Highlighter: drag to draw (P: lasso)"
            : V.pen == 3 ? "Lasso: draw round annotations to select them (P: eraser)"
            : V.pen == 4 ? "Eraser: drag over ink to erase it (P: off)"
                         : "Drawing off");
}

static void save_edits(void) {
    if (!V.doc) return;
    if (!lp_document_is_dirty(V.doc)) {
        message("Nothing to save");
        return;
    }
    if (SDL_strncmp(V.path, "content://", 10) == 0) {
        message("Saving is not available for this file");
        return;
    }
    if (lp_document_save(V.doc, V.path) != LP_OK) {
        char m[300], copy[sizeof V.path + 16];
        SDL_snprintf(m, sizeof m, "Not saved: %s", lp_error_message());
        /* A damaged file takes no update: the edits go to a copy next to it. */
        const size_t n = SDL_strlen(V.path);
        const bool pdf = n > 4 && SDL_strcasecmp(V.path + n - 4, ".pdf") == 0;
        SDL_snprintf(copy, sizeof copy, "%.*s-copy.pdf", (int)(pdf ? n - 4 : n), V.path);
        if (lp_document_save_copy(V.doc, copy, 0) == LP_OK) SDL_snprintf(m, sizeof m, "Saved as a copy: %s", copy);
        message(m);
        return;
    }
    message("Saved");
}

static void draw_stroke(void) {
    if (!V.drawing || V.stroke_n == 0) return;
    double m[6];
    view_matrix(m);
    lp_ink_style st;
    pen_style(&st);
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(V.renderer, (Uint8)(st.color[0] * 255), (Uint8)(st.color[1] * 255),
                           (Uint8)(st.color[2] * 255), (Uint8)(st.opacity * 255));
    /* The width in pixels, as offset copies of the polyline. */
    const double px = SDL_max(1.0, st.width * SDL_sqrt(SDL_fabs(m[0] * m[3] - m[1] * m[2])));
    const int n = (int)SDL_min(px, 24.0);
    SDL_FPoint* pts = (SDL_FPoint*)SDL_malloc((size_t)V.stroke_n * sizeof(SDL_FPoint));
    if (!pts) return;
    for (int o = 0; o < n; ++o) {
        const float d = (float)(o - (n - 1) / 2.0);
        for (int i = 0; i < V.stroke_n; ++i) {
            to_window(m, V.stroke[2 * i], V.stroke[2 * i + 1], &pts[i].x, &pts[i].y);
            pts[i].x += d * 0.7f, pts[i].y += d * 0.7f;
        }
        if (V.stroke_n == 1) SDL_RenderPoint(V.renderer, pts[0].x, pts[0].y);
        else SDL_RenderLines(V.renderer, pts, V.stroke_n);
    }
    SDL_free(pts);
}

/* The character under a window point, else the nearest one within a finger's width; -1 when none. */
static int char_at(double wx, double wy) {
    double x, y;
    if (!have_text() || !to_page(wx, wy, &x, &y)) return -1;
    const double tol = 24 * SDL_GetWindowPixelDensity(V.window) * V.page_w / V.page_px;
    return lp_text_hit(V.text, x, y, tol);
}

static void clear_selection(void) {
    V.sel_page = -1;
    V.selecting = false;
}

static void select_all(void) {
    if (!have_text() || lp_text_count(V.text) == 0) return;
    V.sel_page = V.page, V.sel_a = 0, V.sel_b = lp_text_count(V.text) - 1;
}

static void copy_selection(void) {
    if (V.sel_page != V.page || !have_text()) return;
    const int a = SDL_min(V.sel_a, V.sel_b), n = SDL_abs(V.sel_b - V.sel_a) + 1;
    const size_t len = lp_text_utf8(V.text, a, n, NULL, 0);
    char* s = (char*)SDL_malloc(len + 1);
    if (!s) return;
    lp_text_utf8(V.text, a, n, s, len + 1);
    SDL_SetClipboardText(s);
    SDL_free(s);
    message("Copied");
}

/* Translucent quads over characters [first, first + count) of the current page. */
static void draw_range(int first, int count, Uint8 r, Uint8 g, Uint8 b, Uint8 a) {
    lp_quad q[64];
    const int n = SDL_min(64, lp_text_selection(V.text, first, count, q, 64));
    double m[6];
    view_matrix(m);
    static const int idx[6] = {0, 1, 2, 0, 2, 3};
    const SDL_FColor c = {r / 255.f, g / 255.f, b / 255.f, a / 255.f};
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    for (int i = 0; i < n; ++i) {
        const double p[8] = {q[i].x0, q[i].y0, q[i].x1, q[i].y1, q[i].x2, q[i].y2, q[i].x3, q[i].y3};
        SDL_Vertex v[4];
        for (int k = 0; k < 4; ++k) {
            SDL_zero(v[k]);
            to_window(m, p[2 * k], p[2 * k + 1], &v[k].position.x, &v[k].position.y);
            v[k].color = c;
        }
        SDL_RenderGeometry(V.renderer, NULL, v, 4, idx, 6);
    }
}

/* Scrolls the current match into view once the page's text is here. */
static void reveal_hit(void) {
    if (!V.hit_reveal || V.hit_page != V.page || !have_text()) return;
    V.hit_reveal = false;
    lp_quad q;
    if (lp_text_selection(V.text, V.hit_index, V.hit_count, &q, 1) < 1) return;
    double m[6];
    view_matrix(m);
    const double p[8] = {q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3};
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int k = 0; k < 4; ++k) {
        float x, y;
        to_window(m, p[2 * k], p[2 * k + 1], &x, &y);
        x0 = SDL_min(x0, x), y0 = SDL_min(y0, y), x1 = SDL_max(x1, x), y1 = SDL_max(y1, y);
    }
    int ww, wh;
    window_px(&ww, &wh);
    const float margin = 40 * SDL_GetWindowPixelDensity(V.window);
    if (x0 >= margin && y0 >= margin && x1 <= ww - margin && y1 <= wh - margin) return;
    pan(ww / 2.0 - (x0 + x1) / 2, wh / 2.0 - (y0 + y1) / 2);
}

/* Document search on its own thread: from a page to the end, then from the start. */
static struct {
    SDL_Thread* thread;
    lp_cancel* cancel;
    lp_document* doc;
    char query[128];
    int start;
    int page, index, count; /* the match; page -1: none */
    Sint32 serial;
    Uint32 event;
} S;

static int SDLCALL found_first(void* user, int page, int index, int count) {
    (void)user;
    S.page = page, S.index = index, S.count = count;
    return 1;
}

static int SDLCALL search_main(void* serial) {
    S.page = -1;
    lp_status st = lp_document_search(S.doc, S.query, NULL, S.start, -1, found_first, NULL, S.cancel);
    if (st == LP_OK && S.page < 0 && S.start > 0)
        st = lp_document_search(S.doc, S.query, NULL, 0, S.start - 1, found_first, NULL, S.cancel);
    if (st != LP_ERR_CANCELLED) {
        SDL_Event e;
        SDL_zero(e);
        e.type = S.event;
        e.user.code = (Sint32)(intptr_t)serial;
        SDL_PushEvent(&e);
    }
    return 0;
}

static void search_stop(void) {
    if (!S.thread) return;
    lp_cancel_fire(S.cancel);
    SDL_WaitThread(S.thread, NULL);
    S.thread = NULL;
    lp_cancel_reset(S.cancel);
}

static void search_pages(int start) {
    search_stop();
    S.doc = V.doc;
    SDL_strlcpy(S.query, V.query, sizeof S.query);
    S.start = start;
    S.serial++;
    S.thread = SDL_CreateThread(search_main, "search", (void*)(intptr_t)S.serial);
    if (S.thread) message("Searching...");
}

static void search_done(Sint32 serial) {
    if (serial != S.serial || !S.thread) return; /* a search that was replaced */
    SDL_WaitThread(S.thread, NULL);
    S.thread = NULL;
    if (S.page < 0) {
        V.hit_page = -1;
        message("No matches");
        return;
    }
    message("");
    V.hit_page = S.page, V.hit_index = S.index, V.hit_count = S.count, V.hit_reveal = true;
    if (S.page != V.page) go_to(S.page, false);
    reveal_hit();
}

/* The match after the current one: on this page if there is one, else on the pages after it. */
static void find_next(void) {
    if (!V.doc || !V.query[0]) return;
    if (!have_text()) {
        search_pages(V.page);
        return;
    }
    int i, n;
    const int from = V.hit_page == V.page ? V.hit_index + 1 : 0;
    if (lp_text_find(V.text, V.query, NULL, from, &i, &n)) {
        V.hit_page = V.page, V.hit_index = i, V.hit_count = n, V.hit_reveal = true;
        reveal_hit();
        return;
    }
    search_pages((V.page + 1) % V.pages);
}

static void toc_free(void) {
    lp_outline_close(V.outline);
    SDL_free(V.toc_items);
    SDL_free(V.toc_open);
    V.outline = NULL, V.toc_items = NULL, V.toc_open = NULL;
    V.toc_n = V.toc_scroll = 0;
    V.toc_loaded = V.toc = false;
}

static void inspect_close(void);

static void close_document(void) {
    inspect_close();
    cont_destroy();
    search_stop();
    toc_free();
    V.lay = false;
    V.lay_scroll = 0;
    lp_text_close(V.text);
    V.text = NULL;
    lp_links_close(V.links);
    V.links = NULL;
    lp_annots_close(V.annots);
    V.annots = NULL;
    V.hit_page = -1;
    V.drawing = false;
    V.stroke_n = 0;
    clear_selection();
    lp_document* old = worker_set_document(NULL);
    lp_layers_close(V.layers); /* the worker is idle */
    V.layers = NULL;
    lp_document_close(old);
    V.doc = NULL;
    V.any_requested = false;
    V.has_shown = false;
    if (V.tex) SDL_DestroyTexture(V.tex);
    V.tex = NULL;
}

/* --ranges: the file served in the byte ranges the engine asks for, by a thread that stands for the network. */
static int ranges_ms = -1;
static lp_loader* ranges_loader;
static void* ranges_bytes;
static size_t ranges_size;
static SDL_AtomicInt ranges_stop;
static SDL_Thread* ranges_net;

static int SDLCALL ranges_thread(void* unused) {
    (void)unused;
    int round = 0, requests = 0;
    while (!SDL_GetAtomicInt(&ranges_stop)) {
        lp_byte_range need[256];
        const size_t n = lp_loader_needed(ranges_loader, need, 256);
        if (n == 0) {
            SDL_Delay(5);
            continue;
        }
        SDL_Delay((Uint32)ranges_ms); /* one round trip for the requests sent together */
        for (size_t i = 0; i < n && i < 256; ++i)
            lp_loader_add(ranges_loader, need[i].offset, (const char*)ranges_bytes + need[i].offset, (size_t)need[i].length);
        requests += (int)(n < 256 ? n : 256);
        SDL_Log("ranges: round %d, %d requests, %.1f of %.1f KB received", ++round, requests,
                lp_loader_received(ranges_loader) / 1024.0, ranges_size / 1024.0);
    }
    return 0;
}

/* Waits for what the last call asked for; false when nothing was asked for. */
static bool ranges_wait(void) {
    if (!ranges_loader || lp_loader_needed(ranges_loader, NULL, 0) == 0) return false;
    while (lp_loader_needed(ranges_loader, NULL, 0) > 0) SDL_Delay(2);
    return true;
}

static lp_status open_ranges(const char* path, const char* password, lp_document** doc) {
    if (!ranges_loader) {
        ranges_bytes = SDL_LoadFile(path, &ranges_size);
        if (!ranges_bytes || lp_loader_create(V.ctx, ranges_size, &ranges_loader) != LP_OK) return LP_ERR_IO;
        ranges_net = SDL_CreateThread(ranges_thread, "ranges", NULL);
    }
    const Uint64 t0 = SDL_GetTicksNS();
    lp_status st;
    while ((st = lp_loader_open(ranges_loader, password, doc)) == LP_ERR_PENDING && ranges_wait()) {}
    if (st == LP_OK) {
        while (lp_document_page_ready(*doc, 0) == LP_ERR_PENDING && ranges_wait()) {}
        SDL_Log("ranges: open and first page in %.0f ms", (SDL_GetTicksNS() - t0) / 1e6);
    }
    return st;
}

static lp_status open_source(const char* path, const char* password, lp_document** doc, char* err, size_t n) {
    lp_open_options oo;
    lp_open_options_init(&oo);
    oo.password = password;
    if (ranges_ms >= 0) {
        const lp_status st = open_ranges(path, password, doc);
        SDL_strlcpy(err, lp_error_message(), n);
        return st;
    }
    if (SDL_strncmp(path, "content://", 10) == 0) {
        /* Android document URI: SDL opens it as a file descriptor, which the engine maps without copying. */
        SDL_IOStream* io = SDL_IOFromFile(path, "rb");
        if (!io) {
            SDL_strlcpy(err, SDL_GetError(), n);
            return LP_ERR_IO;
        }
        const Sint64 fd = SDL_GetNumberProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1);
        const lp_status st = fd >= 0 ? lp_document_open_fd(V.ctx, (int)fd, &oo, doc) : LP_ERR_IO;
        SDL_strlcpy(err, fd >= 0 ? lp_error_message() : "no file descriptor", n);
        SDL_CloseIO(io);
        return st;
    }
    const lp_status st = lp_document_open_file(V.ctx, path, &oo, doc);
    SDL_strlcpy(err, lp_error_message(), n);
    return st;
}

static void start_input(Input kind) {
    V.input = kind;
    V.input_text[0] = 0;
    if (kind == INPUT_FIND) SDL_strlcpy(V.input_text, V.query, sizeof V.input_text);
    const bool text = kind == INPUT_FIND || kind == INPUT_TEXT;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                          kind == INPUT_GOTO   ? SDL_TEXTINPUT_TYPE_NUMBER
                          : text               ? SDL_TEXTINPUT_TYPE_TEXT
                                               : SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN);
    SDL_StartTextInputWithProperties(V.window, props);
    SDL_DestroyProperties(props);
}

static void open_document(const char* path, const char* password) {
    lp_document* doc = NULL;
    char err[256];
    const lp_status st = open_source(path, password, &doc, err, sizeof err);
    if (st == LP_ERR_PASSWORD) {
        if (path != V.path) SDL_strlcpy(V.path, path, sizeof V.path);
        start_input(INPUT_PASSWORD);
        message(password ? "Wrong password" : "This document needs a password");
        return;
    }
    if (st != LP_OK) {
        char m[300];
        SDL_snprintf(m, sizeof m, "Cannot open: %s", err);
        message(m);
        return;
    }
    close_document();
    V.doc = doc;
    V.doc_gen++;
    worker_set_document(doc);
    if (path != V.path) SDL_strlcpy(V.path, path, sizeof V.path);
    const char* slash = SDL_strrchr(V.path, '/');
    const char* bslash = SDL_strrchr(V.path, '\\');
    const char* base = slash > bslash ? slash + 1 : bslash ? bslash + 1 : V.path;
    SDL_strlcpy(V.name, base, sizeof V.name);
    SDL_SetWindowTitle(V.window, V.name);

    lp_document_info info;
    lp_document_info_init(&info);
    lp_document_get_info(doc, &info);
    if (!info.pages_complete && !ranges_loader) lp_document_complete_pages(doc);  /* --ranges: the declared count */
    lp_document_get_info(doc, &info);
    V.pages = info.page_count > 0 ? info.page_count : 1;
    V.fit = FIT_PAGE;
    V.page_w = V.page_h = 0;
    go_to(0, false);
    if (C.on && cont_create()) {
        C.s = V.page_px / V.page_w;
        cont_fit();
        cont_go_to(0);
    }
    message(info.repaired ? "The file was damaged and has been repaired" : "");
}

static void SDLCALL dialog_done(void* userdata, const char* const* files, int filter) {
    (void)userdata, (void)filter;
    if (!files || !files[0]) return;
    SDL_Event e;
    SDL_zero(e);
    e.type = V.open_event;
    e.user.data1 = SDL_strdup(files[0]);
    SDL_PushEvent(&e);
}

static void show_open_dialog(void) {
    static const SDL_DialogFileFilter filters[] = {{"PDF documents", "pdf"}, {"All files", "*"}};
    SDL_ShowOpenFileDialog(dialog_done, NULL, V.window, filters, 2, NULL, false);
}

/* ------------------------------------------------------------------------------------------------ */
/* Drawing                                                                                           */

static void take_result(void) {
    SDL_LockMutex(W.lock);
    Result r = W.result;
    const bool has = W.has_result;
    W.has_result = false;
    SDL_UnlockMutex(W.lock);
    if (!has) return;
    if (r.job.doc_gen != V.doc_gen) {
        SDL_free(r.pixels);
        lp_text_close(r.text);
        lp_links_close(r.links);
        lp_annots_close(r.annots);
        return;
    }
    if (r.text || r.links || r.annots) {
        lp_links_close(V.links);
        V.links = r.links;
        lp_annots_close(V.annots);
        V.annots = r.annots;
    }
    if (r.text) {
        lp_text_close(V.text);
        V.text = r.text;
        V.text_page = r.job.page;
        if (V.select_all_pending && V.text_page == V.page) {
            V.select_all_pending = false;
            select_all();
            if (V.mark_pending) mark_selection(V.mark_pending);
            V.mark_pending = 0;
        }
        reveal_hit();
    }
    if (r.status != LP_OK) {
        char m[300];
        SDL_snprintf(m, sizeof m, "Page %d: %s", r.job.page + 1, r.error);
        message(m);
    } else if (r.w > 0) {
        float tw = 0, th = 0;
        if (V.tex) SDL_GetTextureSize(V.tex, &tw, &th);
        if (!V.tex || (int)tw != r.w || (int)th != r.h) {
            if (V.tex) SDL_DestroyTexture(V.tex);
            V.tex = SDL_CreateTexture(V.renderer, TEXTURE_FORMAT, SDL_TEXTUREACCESS_STATIC, r.w, r.h);
            SDL_SetTextureBlendMode(V.tex, SDL_BLENDMODE_NONE);
        }
        if (V.tex) SDL_UpdateTexture(V.tex, NULL, r.pixels, r.w * 4);
    }
    SDL_free(r.pixels);
    r.pixels = NULL;
    if (r.status == LP_OK) {
        V.shown = r;
        V.has_shown = true;
    }
}

static void text_at(float x, float y, const char* s) { SDL_RenderDebugText(V.renderer, x, y, s); }

static float ui_scale(void) { return SDL_max(1.0f, SDL_roundf(SDL_GetWindowDisplayScale(V.window) * 1.5f)); }

/* Toolbar, for touch screens: a row of buttons along the bottom edge. */
typedef enum Button {
    B_OPEN, B_TOC, B_LAYERS, B_PREV, B_NEXT, B_GOTO, B_FIND, B_COPY, B_FIT, B_WIDTH, B_THIN, B_INFO, B_SHOT, B_COUNT
} Button;
static const char* const button_label[B_COUNT] = {"Open", "Index", "Layers", "<",    ">",    "Go to", "Find",
                                                  "Copy", "Fit",   "Width",  "Thin", "Info", "Shot"};

static SDL_FRect toolbar_rect(void) {
    int ww, wh;
    window_px(&ww, &wh);
    const float h = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * ui_scale() * 4;
    const SDL_FRect r = {0, wh - h, (float)ww, h};
    return r;
}

static int toolbar_hit(double x, double y) {
    if (!V.toolbar) return -1;
    const SDL_FRect r = toolbar_rect();
    if (y < r.y || x < 0 || x >= r.w) return -1;
    return (int)(x / (r.w / B_COUNT));
}

static void draw_toolbar(void) {
    const SDL_FRect r = toolbar_rect();
    const float scale = ui_scale(), ch = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE, bw = r.w / B_COUNT;
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(V.renderer, 0, 0, 0, 200);
    SDL_RenderFillRect(V.renderer, &r);
    SDL_SetRenderDrawColor(V.renderer, 90, 90, 90, 255);
    for (int i = 1; i < B_COUNT; ++i) SDL_RenderLine(V.renderer, i * bw, r.y + r.h / 5, i * bw, r.y + r.h * 4 / 5);
    SDL_SetRenderScale(V.renderer, scale, scale);
    for (int i = 0; i < B_COUNT; ++i) {
        const bool on = (i == B_THIN && V.thin_lines) || (i == B_INFO && V.info) || (i == B_TOC && V.toc) || (i == B_LAYERS && V.lay) ||
                        (i == B_FIT && V.fit == FIT_PAGE) || (i == B_WIDTH && V.fit == FIT_WIDTH);
        if (on) SDL_SetRenderDrawColor(V.renderer, 120, 200, 255, 255);
        else SDL_SetRenderDrawColor(V.renderer, 240, 240, 240, 255);
        const float tw = (float)SDL_strlen(button_label[i]) * ch;
        text_at((i * bw + bw / 2) / scale - tw / 2, (r.y + r.h / 2) / scale - ch / 2, button_label[i]);
    }
    SDL_SetRenderScale(V.renderer, 1, 1);
}

/* A dark panel with lines of text at window pixel (x, y); a negative x or y centres it on that axis. */
static void draw_text_panel(float scale, float x, float y, const char* const* lines, int n) {
    int maxlen = 0;
    for (int i = 0; i < n; ++i) maxlen = SDL_max(maxlen, (int)SDL_strlen(lines[i]));
    const float ch = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
    SDL_SetRenderScale(V.renderer, scale, scale);
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(V.renderer, 0, 0, 0, 190);
    int ww, wh;
    window_px(&ww, &wh);
    SDL_FRect bg = {x / scale, y / scale, maxlen * ch + 2 * ch, n * (ch + 4) + ch};
    if (x < 0) bg.x = SDL_max(0.0f, (ww / scale - bg.w) / 2);
    if (y < 0) bg.y = SDL_max(0.0f, (wh / scale - bg.h) / 2);
    SDL_RenderFillRect(V.renderer, &bg);
    SDL_SetRenderDrawColor(V.renderer, 240, 240, 240, 255);
    for (int i = 0; i < n; ++i) text_at(bg.x + ch, bg.y + ch / 2 + 2 + i * (ch + 4), lines[i]);
    SDL_SetRenderScale(V.renderer, 1, 1);
}

/* ------------------------------------------------------------------------------------------------ */
/* Links and the outline                                                                             */

/* The link under a window point, or -1. */
static int link_at(double wx, double wy) {
    double x, y;
    if (!V.doc || C.on || !V.links || V.text_page != V.page || !to_page(wx, wy, &x, &y)) return -1;
    return lp_links_hit(V.links, x, y);
}

static void follow(const lp_action* a) {
    char m[300];
    switch (a->kind) {
    case LP_ACTION_GOTO:
        if (a->page < 0) {
            message("The link's destination is missing");
            break;
        }
        go_to(a->page, false);
        if (!SDL_isnan(a->top) && (a->fit == LP_FIT_XYZ || a->fit == LP_FIT_H || a->fit == LP_FIT_BOX_H ||
                                   a->fit == LP_FIT_RECT)) {
            double mt[6];
            float wx, wy;
            view_matrix(mt);
            to_window(mt, SDL_isnan(a->left) ? V.box.x0 : a->left, a->top, &wx, &wy);
            pan(0, -wy);
        }
        break;
    case LP_ACTION_URI:
        if (a->uri && (!SDL_strncasecmp(a->uri, "http://", 7) || !SDL_strncasecmp(a->uri, "https://", 8) ||
                       !SDL_strncasecmp(a->uri, "mailto:", 7))) {
            SDL_snprintf(m, sizeof m, "Opening %s", a->uri);
            message(m);
            SDL_OpenURL(a->uri);
        } else {
            SDL_snprintf(m, sizeof m, "Not opened: %s", a->uri ? a->uri : "");
            message(m);
        }
        break;
    case LP_ACTION_NAMED:
        if (!a->name) break;
        if (!SDL_strcmp(a->name, "NextPage")) go_to(V.page + 1, false);
        else if (!SDL_strcmp(a->name, "PrevPage")) go_to(V.page - 1, false);
        else if (!SDL_strcmp(a->name, "FirstPage")) go_to(0, false);
        else if (!SDL_strcmp(a->name, "LastPage")) go_to(V.pages - 1, false);
        break;
    case LP_ACTION_REMOTE: case LP_ACTION_LAUNCH:
        SDL_snprintf(m, sizeof m, "Link to another file: %s", a->file ? a->file : "?");
        message(m);
        break;
    case LP_ACTION_JAVASCRIPT: message("Script links are not run"); break;
    default: break;
    }
}

/* A comment under a window point: its author, text and replies go to the message line. */
/* Inspect mode (J): a click tells what the page shows under the pointer. */
static bool inspect_on;
static lp_page* inspect_page;
static lp_document* inspect_doc;
static int inspect_index = -1;
static uint64_t inspect_gen;

static void inspect_close(void) {
    if (inspect_page) lp_page_close(inspect_page);
    inspect_page = NULL;
    inspect_doc = NULL;
    inspect_index = -1;
}

static void inspect_point(double x, double y);

/* The shown page, loaded for queries (inspect, snap). */
static lp_page* query_page(void) {
    const uint64_t gen = lp_document_page_generation(V.doc, V.page);
    if (inspect_doc != V.doc || inspect_index != V.page || inspect_gen != gen) {
        inspect_close();
        if (lp_page_load(V.doc, V.page, NULL, &inspect_page) != LP_OK) return NULL;
        inspect_doc = V.doc, inspect_index = V.page, inspect_gen = gen;
    }
    return inspect_page;
}

/* Snap mode (A): the pointer shows the nearest point of the drawing's lines to snap to. */
static bool snap_on;
static int snap_kind;
static double snap_x, snap_y;

/* wx, wy in window pixels */
static void snap_at(double wx, double wy) {
    double x, y;
    lp_page* pg;
    if (!snap_on || !V.doc || C.on || !to_page(wx, wy, &x, &y) || !(pg = query_page())) return;
    lp_snap sn;
    lp_snap_init(&sn);
    const double radius = 10 * V.page_w / V.page_px; /* 10 window pixels */
    if (lp_page_snap(pg, x, y, radius, 0, &sn) != LP_OK) return;
    if (sn.kind == snap_kind && sn.x == snap_x && sn.y == snap_y) return;
    snap_kind = sn.kind, snap_x = sn.x, snap_y = sn.y;
    static const char* names[] = {"", "endpoint", "intersection", "", "midpoint", "", "", "", "on the line"};
    char m[120];
    if (snap_kind) SDL_snprintf(m, sizeof m, "%s  %.2f, %.2f", names[snap_kind & 15], snap_x, snap_y);
    else SDL_snprintf(m, sizeof m, "%.2f, %.2f", x, y);
    message(m);
}

static void draw_snap(void) {
    if (!snap_on || !snap_kind || !V.doc || C.on) return;
    double m[6];
    view_matrix(m);
    float cx, cy;
    to_window(m, snap_x, snap_y, &cx, &cy);
    const float r = 6 * SDL_GetWindowPixelDensity(V.window);
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(V.renderer, 230, 0, 120, 255);
    for (int w = 0; w < 2; ++w) { /* two pixels thick */
        const float o = (float)w;
        switch (snap_kind) {
            case LP_SNAP_ENDPOINT: {
                const SDL_FRect q = {cx - r - o, cy - r - o, 2 * (r + o), 2 * (r + o)};
                SDL_RenderRect(V.renderer, &q);
                break;
            }
            case LP_SNAP_INTERSECTION:
                SDL_RenderLine(V.renderer, cx - r + o, cy - r, cx + r + o, cy + r);
                SDL_RenderLine(V.renderer, cx - r + o, cy + r, cx + r + o, cy - r);
                break;
            case LP_SNAP_MIDPOINT:
                SDL_RenderLine(V.renderer, cx, cy - r - o, cx + r + o, cy);
                SDL_RenderLine(V.renderer, cx + r + o, cy, cx, cy + r + o);
                SDL_RenderLine(V.renderer, cx, cy + r + o, cx - r - o, cy);
                SDL_RenderLine(V.renderer, cx - r - o, cy, cx, cy - r - o);
                break;
            default:
                SDL_RenderLine(V.renderer, cx - r, cy + o, cx + r, cy + o);
                SDL_RenderLine(V.renderer, cx + o, cy - r, cx + o, cy + r);
                break;
        }
    }
}

/* Measure mode (Z): clicks add points (snapped in snap mode); the message line tells the length and area,
   in the page's scale or on the Earth for maps; Backspace takes the last point away. */
static bool meas_on;
static double meas_pts[2 * 256];
static int meas_n, meas_page = -1;

static void meas_point_text(double x, double y, char* out, size_t n) {
    lp_page* pg = query_page();
    lp_measure_point mp;
    lp_measure_point_init(&mp);
    out[0] = 0;
    if (!pg || lp_page_measure_point(pg, x, y, &mp) != LP_OK) return;
    if (mp.kind == LP_MEASURE_GEO)
        SDL_snprintf(out, n, "%.6f%c %.6f%c", SDL_fabs(mp.lat), mp.lat >= 0 ? 'N' : 'S', SDL_fabs(mp.lon), mp.lon >= 0 ? 'E' : 'W');
    else if (mp.kind == LP_MEASURE_SCALE) {
        lp_page_viewport v;
        lp_page_viewport_init(&v);
        lp_page_viewport_get(pg, mp.viewport, &v);
        SDL_snprintf(out, n, "%.2f, %.2f %s", mp.x, mp.y, v.units);
    } else
        SDL_snprintf(out, n, "%.2f, %.2f pt", x, y);
}

static void meas_show(double px, double py, bool pointer) {
    lp_page* pg = query_page();
    if (!pg) return;
    char m[300], part[120];
    meas_point_text(px, py, m, sizeof m);
    if (!pointer && !m[0]) SDL_strlcpy(m, "measure", sizeof m);
    if (meas_n >= 2) {
        lp_measure me;
        lp_measure_init(&me);
        if (lp_page_measure_length(pg, meas_pts, meas_n, &me) == LP_OK) {
            SDL_snprintf(part, sizeof part, "   length %.3f %s", me.value, me.units);
            SDL_strlcat(m, part, sizeof m);
        }
        if (meas_n >= 3 && lp_page_measure_area(pg, meas_pts, meas_n, &me) == LP_OK) {
            SDL_snprintf(part, sizeof part, "   area %.3f %s", me.value, me.units);
            SDL_strlcat(m, part, sizeof m);
        }
    }
    message(m);
}

/* x, y in page units */
static void meas_add(double x, double y) {
    if (meas_page != V.page) meas_n = 0, meas_page = V.page;
    if (snap_on && snap_kind) x = snap_x, y = snap_y;
    if (meas_n < 256) meas_pts[2 * meas_n] = x, meas_pts[2 * meas_n + 1] = y, ++meas_n;
    meas_show(x, y, false);
}

static bool meas_click(double wx, double wy) {
    double x, y;
    if (!meas_on || !V.doc || C.on || !to_page(wx, wy, &x, &y)) return false;
    meas_add(x, y);
    return true;
}

static void draw_measure(void) {
    if (!meas_on || meas_n == 0 || meas_page != V.page || !V.doc || C.on) return;
    double m[6];
    view_matrix(m);
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(V.renderer, 0, 140, 255, 255);
    const float d = SDL_GetWindowPixelDensity(V.window);
    for (int i = 0; i < meas_n; ++i) {
        float x, y;
        to_window(m, meas_pts[2 * i], meas_pts[2 * i + 1], &x, &y);
        const SDL_FRect q = {x - 3 * d, y - 3 * d, 6 * d, 6 * d};
        SDL_RenderFillRect(V.renderer, &q);
        if (i) {
            float px, py;
            to_window(m, meas_pts[2 * i - 2], meas_pts[2 * i - 1], &px, &py);
            for (int w = -1; w <= 1; ++w) SDL_RenderLine(V.renderer, px + w * 0.5f * d, py, x + w * 0.5f * d, y);
        }
    }
}

/* Compare (--compare): the page's differences from the same page of another document, drawn over it. */
static lp_document* cmp_doc;
static int cmp_page = -1, cmp_n;
static uint64_t cmp_gen;
static lp_diff_region cmp_regions[512];

static void compare_update(void) {
    const uint64_t gen = lp_document_page_generation(V.doc, V.page);
    if (!cmp_doc || (cmp_page == V.page && cmp_gen == gen)) return;
    cmp_page = V.page, cmp_gen = gen, cmp_n = 0;
    lp_page* a = query_page();
    lp_page* b = NULL;
    lp_diff* d = NULL;
    char m[160];
    if (!a || lp_page_load(cmp_doc, V.page, NULL, &b) != LP_OK) {
        message("compare: no such page in the other document");
        return;
    }
    if (lp_page_diff(a, b, NULL, &d) == LP_OK) {
        lp_diff_info info;
        lp_diff_info_init(&info);
        lp_diff_get_info(d, &info);
        cmp_n = SDL_min(lp_diff_count(d), (int)SDL_arraysize(cmp_regions));
        for (int i = 0; i < cmp_n; ++i) {
            lp_diff_region_init(&cmp_regions[i]);
            lp_diff_get(d, i, &cmp_regions[i]);
        }
        SDL_snprintf(m, sizeof m, "compare: %d regions differ (%lld pixels)", info.regions, (long long)info.pixels);
        message(m);
        lp_diff_close(d);
    } else {
        SDL_snprintf(m, sizeof m, "compare: %s", lp_error_message());
        message(m);
    }
    lp_page_close(b);
}

static void draw_compare(void) {
    if (!cmp_doc || !V.doc || C.on) return;
    compare_update();
    if (cmp_page != V.page) return;
    double m[6];
    view_matrix(m);
    static const Uint8 colours[4][3] = {{0, 0, 0}, {220, 30, 30}, {20, 170, 60}, {240, 140, 0}};
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    const float d = SDL_GetWindowPixelDensity(V.window);
    for (int i = 0; i < cmp_n; ++i) {
        const lp_diff_region* g = &cmp_regions[i];
        float x0, y0, x1, y1;
        to_window(m, g->x0, g->y0, &x0, &y0);
        to_window(m, g->x1, g->y1, &x1, &y1);
        const SDL_FRect q = {SDL_min(x0, x1) - 2 * d, SDL_min(y0, y1) - 2 * d, SDL_fabsf(x1 - x0) + 4 * d,
                             SDL_fabsf(y1 - y0) + 4 * d};
        const Uint8* c = colours[g->kind & 3];
        SDL_SetRenderDrawColor(V.renderer, c[0], c[1], c[2], 50);
        SDL_RenderFillRect(V.renderer, &q);
        SDL_SetRenderDrawColor(V.renderer, c[0], c[1], c[2], 255);
        for (int w = 0; w < 2; ++w) {
            const SDL_FRect r = {q.x - (float)w, q.y - (float)w, q.w + 2 * (float)w, q.h + 2 * (float)w};
            SDL_RenderRect(V.renderer, &r);
        }
    }
}

static bool inspect_at(double wx, double wy) {
    double x, y;
    if (!inspect_on || !V.doc || C.on || !to_page(wx, wy, &x, &y)) return false;
    inspect_point(x, y);
    return true;
}

/* x, y in page units */
static void inspect_point(double x, double y) {
    if (!V.doc || C.on) return;
    if (!query_page()) return;
    lp_object_info o;
    lp_object_info_init(&o);
    const double tol = 3 * V.page_w / V.page_px; /* 3 window pixels */
    if (lp_page_object_at(inspect_page, x, y, tol, &o) != LP_OK) return;
    static const char* kinds[] = {"nothing", "path", "text", "image", "shading"};
    char m[300], part[120];
    SDL_snprintf(m, sizeof m, "%s at %.1f, %.1f", kinds[o.kind >= 0 && o.kind <= 4 ? o.kind : 0], x, y);
    if (o.filled) {
        SDL_snprintf(part, sizeof part, "  fill #%06X", (unsigned)(o.fill_color & 0xffffff));
        SDL_strlcat(m, part, sizeof m);
    }
    if (o.stroked) {
        SDL_snprintf(part, sizeof part, "  stroke #%06X %.2f pt", (unsigned)(o.stroke_color & 0xffffff), o.line_width);
        SDL_strlcat(m, part, sizeof m);
    }
    if (o.font) {
        SDL_snprintf(part, sizeof part, "  font %s", o.font);
        SDL_strlcat(m, part, sizeof m);
    }
    if (o.layer) {
        SDL_snprintf(part, sizeof part, "  layer %s", o.layer);
        SDL_strlcat(m, part, sizeof m);
    }
    message(m);
}

static bool show_comment_at(double wx, double wy) {
    double x, y;
    if (!V.doc || C.on || !V.annots || V.text_page != V.page || !to_page(wx, wy, &x, &y)) return false;
    const int n = lp_annots_count(V.annots);
    for (int i = n - 1; i >= 0; --i) {
        lp_annot a;
        lp_annot_init(&a);
        if (lp_annots_get(V.annots, i, &a) != LP_OK) continue;
        if (!a.contents[0] || a.in_reply_to >= 0 || !SDL_strcmp(a.type, "Popup") || !SDL_strcmp(a.type, "Link") ||
            !SDL_strcmp(a.type, "Widget") || (a.flags & (LP_ANNOT_HIDDEN | LP_ANNOT_NO_VIEW)))
            continue;
        if (x < a.x0 || x > a.x1 || y < a.y0 || y > a.y1) continue;
        char m[300];
        int len = SDL_snprintf(m, sizeof m, "%s%s%s", a.author, a.author[0] ? ": " : "", a.contents);
        for (int k = 0; k < n && len < (int)sizeof m; ++k) { /* replies and review states */
            lp_annot r;
            lp_annot_init(&r);
            if (lp_annots_get(V.annots, k, &r) != LP_OK || r.in_reply_to != i) continue;
            if (r.state[0]) len += SDL_snprintf(m + len, sizeof m - (size_t)len, "  [%s: %s]", r.author, r.state);
            else len += SDL_snprintf(m + len, sizeof m - (size_t)len, "  | %s: %s", r.author, r.contents);
        }
        for (char* c = m; *c; ++c)
            if (*c == '\r' || *c == '\n') *c = ' ';
        message(m);
        return true;
    }
    return false;
}

static bool follow_link_at(double wx, double wy) {
    const int i = link_at(wx, wy);
    if (i < 0) return false;
    lp_action a;
    lp_action_init(&a);
    if (lp_links_action(V.links, i, &a) == LP_OK) follow(&a);
    return true;
}

static void toc_load(void) {
    if (V.toc_loaded || !V.doc) return;
    V.toc_loaded = true;
    if (lp_document_outline(V.doc, &V.outline) != LP_OK) return;
    const int n = lp_outline_count(V.outline);
    V.toc_items = (lp_outline_item*)SDL_calloc((size_t)SDL_max(n, 1), sizeof *V.toc_items);
    V.toc_open = (bool*)SDL_calloc((size_t)SDL_max(n, 1), sizeof *V.toc_open);
    if (!V.toc_items || !V.toc_open) return;
    for (int i = 0; i < n; ++i) {
        lp_outline_item_init(&V.toc_items[i]);
        lp_outline_get(V.outline, i, &V.toc_items[i]);
        V.toc_open[i] = V.toc_items[i].open;
    }
    V.toc_n = n;
}

/* The row that stands for the current page: the last item in document order that starts at or before it,
   or its outermost collapsed ancestor when it is hidden. -1 when none. */
static int toc_current(void) {
    int current = -1;
    for (int i = 0; i < V.toc_n; ++i) {
        lp_action a;
        lp_action_init(&a);
        lp_outline_action(V.outline, i, &a);
        if (a.kind == LP_ACTION_GOTO && a.page >= 0 && a.page <= V.page) current = i;
    }
    if (current < 0) return -1;
    int shown = current;
    for (int p = V.toc_items[current].parent; p >= 0; p = V.toc_items[p].parent)
        if (!V.toc_open[p]) shown = p;
    return shown;
}

static int toc_visible_rows(void);
static void toc_scroll(int rows);
static int toc_rows(int* rows, int cap);

static void toc_toggle(void) {
    if (!V.doc) return;
    toc_load();
    if (V.toc_n == 0) {
        message("This document has no outline");
        V.toc = false;
        return;
    }
    V.toc = !V.toc;
    if (!V.toc) return;
    V.lay = false;
    /* Show the current row, a few rows from the top. */
    const int cur = toc_current();
    if (cur < 0) return;
    int* rows = (int*)SDL_malloc(sizeof(int) * (size_t)V.toc_n);
    if (!rows) return;
    const int n = toc_rows(rows, V.toc_n);
    for (int k = 0; k < n; ++k)
        if (rows[k] == cur && (k < V.toc_scroll || k >= V.toc_scroll + toc_visible_rows())) {
            V.toc_scroll = k - 3;
            toc_scroll(0);
        }
    SDL_free(rows);
}

/* The outline read again after an edit, the panel kept as it was. */
static void toc_reload(void) {
    if (!V.toc_loaded) return;
    const bool shown = V.toc;
    const int scroll = V.toc_scroll;
    toc_free();
    toc_load();
    V.toc = shown && V.toc_n > 0;
    V.toc_scroll = scroll;
    if (V.toc) toc_scroll(0);
}

/* The page an outline item goes to; -1 when none. */
static int toc_page(int i) {
    lp_action a;
    lp_action_init(&a);
    return lp_outline_action(V.outline, i, &a) == LP_OK && a.kind == LP_ACTION_GOTO ? a.page : -1;
}

/* The XFDF file next to the document: its name with .xfdf. */
static bool xfdf_path(char* out, size_t n) {
    if (!V.doc || SDL_strncmp(V.path, "content://", 10) == 0) {
        message("No file to put comments next to");
        return false;
    }
    const char* dot = SDL_strrchr(V.path, '.');
    const char* slash = SDL_strrchr(V.path, '/');
    const size_t stem = dot && dot > slash ? (size_t)(dot - V.path) : SDL_strlen(V.path);
    SDL_snprintf(out, n, "%.*s.xfdf", (int)stem, V.path);
    return true;
}

/* Comments and form values written to the XFDF file next to the document. */
static void export_xfdf(void) {
    char path[sizeof V.path + 8], m[sizeof V.path + 40];
    if (!xfdf_path(path, sizeof path)) return;
    const char* slash = SDL_strrchr(V.path, '/');
    lp_xfdf* x = NULL;
    if (lp_document_export_xfdf(V.doc, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, slash ? slash + 1 : V.path, &x) != LP_OK) {
        SDL_snprintf(m, sizeof m, "Not exported: %s", lp_error_message());
        message(m);
        return;
    }
    size_t n = 0;
    const char* data = lp_xfdf_data(x, &n);
    SDL_snprintf(m, sizeof m, SDL_SaveFile(path, data, n) ? "Comments saved to %s" : "Cannot write %s", path);
    lp_xfdf_close(x);
    message(m);
}

/* Comments and form values read from the XFDF file next to the document. */
static void import_xfdf(void) {
    char path[sizeof V.path + 8], m[sizeof V.path + 80];
    if (!xfdf_path(path, sizeof path)) return;
    size_t n = 0;
    void* data = SDL_LoadFile(path, &n);
    if (!data) {
        SDL_snprintf(m, sizeof m, "No %s", path);
        message(m);
        return;
    }
    lp_xfdf_report r;
    lp_xfdf_report_init(&r);
    if (lp_document_import_xfdf(V.doc, data, n, LP_XFDF_ANNOTS | LP_XFDF_FIELDS, &r) == LP_OK)
        SDL_snprintf(m, sizeof m, "Comments: %d added, %d replaced, %d left out; fields: %d set, %d left out",
                     r.annots_added, r.annots_replaced, r.annots_skipped, r.fields_set, r.fields_skipped);
    else
        SDL_snprintf(m, sizeof m, "Not imported: %s", lp_error_message());
    SDL_free(data);
    message(m);
}

/* A bookmark of the current page, at the top level in page order. */
static void bookmark_page(void) {
    if (!V.doc) return;
    toc_load();
    int before = -1;
    for (int i = 0; i < V.toc_n && before < 0; ++i)
        if (V.toc_items[i].parent < 0 && toc_page(i) > V.page) before = i;
    char title[32];
    SDL_snprintf(title, sizeof title, "Page %d", V.page + 1);
    lp_outline_edit e;
    lp_outline_edit_init(&e);
    e.title = title;
    e.page = V.page;
    if (lp_document_add_outline_item(V.doc, -1, before, &e, NULL) != LP_OK) {
        message("Cannot change this document's outline");
        return;
    }
    toc_reload();
    if (!V.toc_loaded) toc_load();
    message("Bookmarked (C shows the outline)");
}

/* Deletes the last outline item that goes to the current page, with its children. */
static void unbookmark_page(void) {
    if (!V.doc) return;
    toc_load();
    int item = -1;
    for (int i = 0; i < V.toc_n; ++i)
        if (toc_page(i) == V.page) item = i;
    if (item < 0) {
        message("No bookmark goes to this page");
        return;
    }
    message(lp_document_delete_outline_item(V.doc, item) == LP_OK ? "Bookmark deleted (Ctrl+Z brings it back)"
                                                                   : "Cannot change this document's outline");
    toc_reload();
}

/* Visible rows: items whose ancestors are all expanded. Fills rows (up to cap, may be NULL when cap is 0);
   returns the count. */
static int toc_rows(int* rows, int cap) {
    int n = 0;
    for (int i = 0; i < V.toc_n;) {
        if (n < cap) rows[n] = i;
        ++n;
        if (V.toc_items[i].child_count > 0 && !V.toc_open[i]) { /* skip the subtree */
            const int d = V.toc_items[i].depth;
            ++i;
            while (i < V.toc_n && V.toc_items[i].depth > d) ++i;
        } else {
            ++i;
        }
    }
    return n;
}

static float toc_row_h(void) { return (SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE + 8) * ui_scale(); }

static SDL_FRect toc_rect(void) {
    int ww, wh;
    window_px(&ww, &wh);
    const float w = SDL_min((float)ww, SDL_max(ww * 0.4f, 32 * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * ui_scale()));
    const SDL_FRect r = {0, 0, w, (float)wh - (V.toolbar ? toolbar_rect().h : 0)};
    return r;
}

static bool in_toc(double x, double y) {
    if (!V.toc) return false;
    const SDL_FRect r = toc_rect();
    return x < r.w && y < r.y + r.h;
}

static int toc_visible_rows(void) { return SDL_max(1, (int)(toc_rect().h / toc_row_h())); }

static void toc_scroll(int rows) {
    const int n = toc_rows(NULL, 0);
    V.toc_scroll = SDL_clamp(V.toc_scroll + rows, 0, SDL_max(0, n - toc_visible_rows()));
}

/* A click in the panel: the marker expands or collapses, the title follows the item. */
static void toc_click(double x, double y) {
    const int vis = toc_visible_rows();
    int* rows = (int*)SDL_malloc(sizeof(int) * (size_t)(V.toc_scroll + vis));
    if (!rows) return;
    const int n = SDL_min(toc_rows(rows, V.toc_scroll + vis), V.toc_scroll + vis);
    const int row = V.toc_scroll + (int)(y / toc_row_h());
    if (row >= n) {
        SDL_free(rows);
        return;
    }
    const int i = rows[row];
    SDL_free(rows);
    const float ch = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * ui_scale();
    const float indent = ch * (1 + 2 * SDL_min(V.toc_items[i].depth, 12));
    if (V.toc_items[i].child_count > 0 && x < indent + 2 * ch) {
        V.toc_open[i] = !V.toc_open[i];
        toc_scroll(0);
        return;
    }
    lp_action a;
    lp_action_init(&a);
    if (lp_outline_action(V.outline, i, &a) == LP_OK) follow(&a);
    int ww, wh;
    window_px(&ww, &wh);
    if (toc_rect().w > ww * 0.6f) V.toc = false; /* narrow window: show the page */
}

static void draw_toc(void) {
    const SDL_FRect r = toc_rect();
    const float scale = ui_scale(), ch = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE, rh = toc_row_h();
    const int vis = toc_visible_rows();
    int* rows = (int*)SDL_malloc(sizeof(int) * (size_t)(V.toc_scroll + vis));
    if (!rows) return;
    const int n = SDL_min(toc_rows(rows, V.toc_scroll + vis), V.toc_scroll + vis);
    const int current = toc_current();
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(V.renderer, 20, 22, 26, 235);
    SDL_RenderFillRect(V.renderer, &r);
    const int maxc = (int)(r.w / (ch * scale)) - 2;
    char line[512];
    for (int k = V.toc_scroll; k < n; ++k) {
        const int i = rows[k];
        const lp_outline_item* it = &V.toc_items[i];
        const float y = (k - V.toc_scroll) * rh;
        if (i == current) {
            const SDL_FRect hl = {0, y, r.w, rh};
            SDL_SetRenderDrawColor(V.renderer, 40, 90, 160, 255);
            SDL_RenderFillRect(V.renderer, &hl);
        }
        const int depth = SDL_min(it->depth, 12);
        SDL_snprintf(line, sizeof line, "%*s%s %s", depth * 2, "", it->child_count ? (V.toc_open[i] ? "-" : "+") : " ",
                     it->title);
        /* Cut to the panel width, at a character boundary. */
        int cut = 0, chars = 0;
        while (line[cut] && chars < maxc) {
            ++cut;
            while (((unsigned char)line[cut] & 0xC0) == 0x80) ++cut;
            ++chars;
        }
        line[cut] = 0;
        SDL_SetRenderScale(V.renderer, scale, scale);
        if (it->bold) SDL_SetRenderDrawColor(V.renderer, 255, 255, 255, 255);
        else SDL_SetRenderDrawColor(V.renderer, 215, 215, 215, 255);
        text_at(ch, (y + (rh - ch * scale) / 2) / scale, line);
        SDL_SetRenderScale(V.renderer, 1, 1);
    }
    SDL_free(rows);
}

static void lay_toggle(void) {
    if (!V.doc) return;
    if (!V.layers && lp_document_layers(V.doc, &V.layers) != LP_OK) V.layers = NULL;
    if (!V.layers || lp_layers_row_count(V.layers) == 0) {
        message("This document has no layers");
        V.lay = false;
        return;
    }
    V.lay = !V.lay;
    if (V.lay) V.toc = false;
}

static bool in_lay(double x, double y) {
    if (!V.lay) return false;
    const SDL_FRect r = toc_rect();
    return x < r.w && y < r.y + r.h;
}

static void lay_scroll(int rows) {
    const int n = lp_layers_row_count(V.layers);
    V.lay_scroll = SDL_clamp(V.lay_scroll + rows, 0, SDL_max(0, n - toc_visible_rows()));
}

/* A click on a layer turns it on or off, unless the document locks it. */
static void lay_click(double x, double y) {
    (void)x;
    const int row = V.lay_scroll + (int)(y / toc_row_h());
    lp_layer_row r;
    lp_layer_row_init(&r);
    if (lp_layers_get_row(V.layers, row, &r) != LP_OK || r.layer < 0) return;
    lp_layer l;
    lp_layer_init(&l);
    lp_layers_get(V.layers, r.layer, &l);
    if (l.locked) {
        message("This layer is locked");
        return;
    }
    lp_layers_set_visible(V.layers, r.layer, !l.visible);
    V.layers_gen++;
}

static void draw_lay(void) {
    const SDL_FRect r = toc_rect();
    const float scale = ui_scale(), ch = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE, rh = toc_row_h();
    const int n = lp_layers_row_count(V.layers), vis = toc_visible_rows();
    SDL_SetRenderDrawBlendMode(V.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(V.renderer, 20, 22, 26, 235);
    SDL_RenderFillRect(V.renderer, &r);
    const int maxc = (int)(r.w / (ch * scale)) - 2;
    char line[512];
    SDL_SetRenderScale(V.renderer, scale, scale);
    for (int k = V.lay_scroll; k < n && k < V.lay_scroll + vis; ++k) {
        lp_layer_row row;
        lp_layer_row_init(&row);
        lp_layers_get_row(V.layers, k, &row);
        const int depth = SDL_min(row.depth, 12);
        if (row.layer >= 0) {
            lp_layer l;
            lp_layer_init(&l);
            lp_layers_get(V.layers, row.layer, &l);
            SDL_snprintf(line, sizeof line, "%*s[%c] %s", depth * 2, "", l.visible ? 'x' : ' ', l.name);
            if (l.locked) SDL_SetRenderDrawColor(V.renderer, 150, 150, 150, 255);
            else SDL_SetRenderDrawColor(V.renderer, 230, 230, 230, 255);
        } else {
            SDL_snprintf(line, sizeof line, "%*s%s", depth * 2, "", row.label);
            SDL_SetRenderDrawColor(V.renderer, 120, 200, 255, 255);
        }
        int cut = 0, chars = 0;
        while (line[cut] && chars < maxc) {
            ++cut;
            while (((unsigned char)line[cut] & 0xC0) == 0x80) ++cut;
            ++chars;
        }
        line[cut] = 0;
        text_at(ch, ((k - V.lay_scroll) * rh + (rh - ch * scale) / 2) / scale, line);
    }
    SDL_SetRenderScale(V.renderer, 1, 1);
}

static void draw(void) {
    SDL_SetRenderDrawColor(V.renderer, BACKDROP, 255);
    SDL_RenderClear(V.renderer);
    int ww, wh;
    window_px(&ww, &wh);
    const float scale = ui_scale();

    if (V.doc && C.on && C.view) {
        cont_update();
        cont_draw();
        if (V.toc) draw_toc();
        if (V.lay) draw_lay();
    } else if (V.doc) {
        const SDL_FRect page = {(float)V.ox, (float)V.oy, (float)V.page_px, (float)page_h_px()};
        SDL_SetRenderDrawColor(V.renderer, 255, 255, 255, 255);
        SDL_RenderFillRect(V.renderer, &page);
        if (V.tex && V.has_shown && V.shown.job.page == V.page) {
            /* The last render, moved and scaled from the view it was made for to the current one. */
            const double k = V.page_px / V.shown.job.page_px;
            const SDL_FRect dst = {(float)(V.ox + (V.shown.x - V.shown.job.ox) * k),
                                   (float)(V.oy + (V.shown.y - V.shown.job.oy) * k), (float)(V.shown.w * k),
                                   (float)(V.shown.h * k)};
            SDL_RenderTexture(V.renderer, V.tex, NULL, &dst);
        }
        if (have_text() && V.hit_page == V.page) draw_range(V.hit_index, V.hit_count, 255, 200, 0, 110);
        if (have_text() && V.sel_page == V.page)
            draw_range(SDL_min(V.sel_a, V.sel_b), SDL_abs(V.sel_b - V.sel_a) + 1, 30, 110, 255, 90);
        draw_stroke();
        draw_measure();
        draw_snap();
        draw_compare();
        if (V.toc) draw_toc();
        if (V.lay) draw_lay();
    } else {
#if defined(SDL_PLATFORM_ANDROID) || defined(SDL_PLATFORM_IOS)
        const char* lines[] = {"LeyendaPDF viewer", "", "Tap Open to choose a PDF.", ""};
#else
        const char* lines[] = {"LeyendaPDF viewer", "", "Drop a PDF here or press O.", "H shows the keys."};
#endif
        draw_text_panel(scale, -1, -1, lines, 4);
    }

    char l0[200], l1[200], l2[320];
    const char* lines[4];
    int n = 0;
    if (V.doc && V.info) {
        SDL_LockMutex(W.lock);
        const bool busy = W.busy || W.has_job;
        SDL_UnlockMutex(W.lock);
        /* 100 %: one point of the page is one point of the screen. */
        const double zoom = (C.on ? C.s : V.page_px / V.page_w) / SDL_GetWindowDisplayScale(V.window);
        char label[64] = "", shown[80] = "";
        char number[16];
        SDL_snprintf(number, sizeof number, "%d", V.page + 1);
        if (lp_document_page_label(V.doc, V.page, label, sizeof label) > 0 && SDL_strcmp(label, number) != 0)
            SDL_snprintf(shown, sizeof shown, " (%s)", label);
        SDL_snprintf(l0, sizeof l0, "page %d%s / %d  zoom %.0f%%  %s", V.page + 1, shown, V.pages,
                     zoom * 100, V.fit == FIT_PAGE ? "fit page" : V.fit == FIT_WIDTH ? "fit width" : "");
        lines[n++] = l0;
        if (C.on) {
            lp_view_stats st;
            lp_view_stats_init(&st);
            lp_view_get_stats(C.view, &st);
            SDL_snprintf(l1, sizeof l1, "continuous  %d tiles  %.0f MB  %.1f ms/tile%s%s", st.tiles + st.previews,
                         st.bytes / 1048576.0, st.render_ms, (C.state & LP_VIEW_BUSY) ? "  ..." : "",
                         C.overlay ? "" : "  (D: diagnostics)");
        } else if (V.has_shown && V.shown.job.page == V.page) {
            char load[48] = "";
            if (V.shown.load_ms > 0) SDL_snprintf(load, sizeof load, "load %.0f ms  ", V.shown.load_ms);
            SDL_snprintf(l1, sizeof l1, "%srender %.0f ms  %dx%d%s%s", load, V.shown.ms, V.shown.w,
                         V.shown.h, V.thin_lines == 1 ? "  thin lines: coverage" : V.thin_lines == 2 ? "  thin lines: balanced" : "", busy ? "  ..." : "");
            if (V.look) SDL_strlcat(l1, V.look == LOOK_NIGHT ? "  night" : V.look == LOOK_SEPIA ? "  sepia" : V.look == LOOK_CLEAN ? "  clean scans" : "  e-paper",
                                    sizeof l1);
        }
        else
            SDL_snprintf(l1, sizeof l1, "%s", busy ? "rendering..." : "");
        lines[n++] = l1;
        if (V.has_shown && V.shown.dropped) lines[n++] = "some content was left out by safety limits";
    }
    if (V.input == INPUT_GOTO) {
        SDL_snprintf(l2, sizeof l2, "Go to page (1-%d): %s_", V.pages, V.input_text);
        lines[n++] = l2;
    } else if (V.input == INPUT_FIND) {
        SDL_snprintf(l2, sizeof l2, "Find: %s_", V.input_text);
        lines[n++] = l2;
    } else if (V.input == INPUT_TEXT) {
        SDL_snprintf(l2, sizeof l2, "%s: %s_",
                     text_kind == LP_MARKUP_REPLACE ? "Replace with"
                     : text_kind == LP_MARKUP_CARET ? "Insert"
                     : text_intent == LP_FREE_TEXT_CALLOUT ? "Callout text" : "Type",
                     V.input_text);
        lines[n++] = l2;
    } else if (V.input == INPUT_PASSWORD) {
        char stars[128];
        const size_t len = SDL_min(SDL_strlen(V.input_text), sizeof stars - 1);
        SDL_memset(stars, '*', len);
        stars[len] = 0;
        SDL_snprintf(l2, sizeof l2, "Password: %s_", stars);
        lines[n++] = l2;
    } else if (V.message[0] && SDL_GetTicks() < V.message_until) {
        SDL_strlcpy(l2, V.message, sizeof l2);
        lines[n++] = l2;
    }
    if (n) draw_text_panel(scale, (V.toc || V.lay ? toc_rect().w : 0) + 8 * scale / 2, 8 * scale / 2, lines, n);

    if (V.toolbar) draw_toolbar();
    if (V.help) {
        static const char* const keys[] = {
            "O, Ctrl+O           open a file (or drop one on the window)",
            "M                   continuous: all pages in one column / one page",
            "D                   continuous: tile states and diagnostics",
            "Right, PgDn, Space  next page",
            "Left, PgUp          previous page",
            "Home, End           first, last page",
            "G                   go to page",
            "C                   outline (contents)",
            "L                   layers",
            "Click a link        follow it; a comment: show it",
            "Ctrl+F, N or F3     find, next match",
            "Shift+drag          select text (Ctrl+A: the whole page)",
            "Ctrl+C              copy the selection",
            "P                   draw: pen, highlighter, lasso, eraser, off (scribble over to erase,",
            "                    Shift as the pen lifts: a line, arrow, rectangle, ellipse or polygon;",
            "                    along a line of text: underline, strike-through, highlight)",
            "Y  U  X             highlight, underline, strike out the selection",
            "Shift+Y, Shift+I    replace the selection, insert text after it (type it, Enter)",
            "Shift+T, Shift+C    typewriter text, a callout, in the middle of the page",
            "Ctrl+Z, Ctrl+Y, ^S  undo, redo, save the edits",
            "Shift+R, Shift+L    turn the page right, left",
            "Shift+D, Shift+Del  duplicate, delete the page",
            "[  ]                move the page earlier, later",
            "Shift+X             save the page as a file next to this one",
            "Shift+N U G O       new page after this one: blank, lined, grid, dotted",
            "Shift+M             a margin to write beside the page / none",
            "Shift+S             a stamp on the page (each time the next standard one)",
            "Shift+K             a sticker on the page",
            "Shift+P             tape over the selection; Shift+H lift it, lay it again",
            "Shift+J             the last tape into the layer Notes / out of it",
            "Shift+A             attach the selection as a text file",
            "Shift+B, Shift+E    bookmark this page, delete its bookmark",
            "Shift+F, Shift+Q    comments and form values to / from name.xfdf next to the file",
            "Wheel, drag, arrows move",
            "Ctrl+wheel, pinch   zoom at the pointer",
            "+  -                zoom in, out",
            "0  W                fit page, fit width",
            "E                   fit the content, without margins",
            "J                   inspect: a click tells what is drawn there",
            "A                   snap: the pointer shows endpoints, crossings, midpoints",
            "Z                   measure: clicks add points; length and area in the page's scale",
            "Double click        zoom in here / fit page",
            "T                   thin lines: 1 px / by coverage",
            "V                   look: normal, night, sepia, e-paper, clean scans",
            "K                   images at night: scans inverted, all inverted, kept",
            "Shift+V             overprint: automatic (PDF/X), on, off",
            "I                   page information",
            "S                   save a screenshot to Pictures",
            "R                   reload",
            "F                   full screen",
            "H                   this help",
            "B                   toolbar",
            "Q                   quit",
            "",
            "Touch: pinch to zoom, drag to move, double tap to zoom in / fit,",
            "swipe or tap the side edges to turn pages, tap to show the toolbar,",
            "press and hold on text to select it, then drag.",
        };
        const int nk = (int)(sizeof keys / sizeof keys[0]);
        draw_text_panel(scale, -1, -1, keys, nk);
    }
    if (V.screenshot) {
        SDL_LockMutex(W.lock);
        const bool idle = !W.busy && !W.has_job && !W.has_result;
        SDL_UnlockMutex(W.lock);
        const bool ready = !V.doc || (C.on ? (C.state & LP_VIEW_COMPLETE) && !(C.state & LP_VIEW_BUSY)
                                           : idle && !S.thread && !V.hit_reveal && !V.select_all_pending &&
                                                 V.has_shown && same_job(&V.shown.job, &V.requested));
        if (ready) {
            SDL_Surface* shot = SDL_RenderReadPixels(V.renderer, NULL);
            if (!shot || !SDL_SavePNG(shot, V.screenshot)) SDL_Log("screenshot: %s", SDL_GetError());
            else if (!V.quit_after_shot) {
                char m[300];
                SDL_snprintf(m, sizeof m, "Saved %s", V.screenshot);
                message(m);
            }
            SDL_DestroySurface(shot);
            V.screenshot = NULL;
            if (V.quit_after_shot) {
                SDL_Event q;
                SDL_zero(q);
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
        }
    }
    SDL_RenderPresent(V.renderer);
}

/* ------------------------------------------------------------------------------------------------ */
/* Input                                                                                             */

static void finish_input(bool accept) {
    const Input in = V.input;
    V.input = INPUT_NONE;
    SDL_StopTextInput(V.window);
    if (!accept) return;
    if (in == INPUT_GOTO) {
        const int p = SDL_atoi(V.input_text);
        if (p >= 1) go_to(p - 1, false);
    } else if (in == INPUT_FIND) {
        if (SDL_strcmp(V.input_text, V.query) != 0) { /* a new query starts on this page */
            SDL_strlcpy(V.query, V.input_text, sizeof V.query);
            V.hit_page = -1;
        }
        find_next();
    } else if (in == INPUT_TEXT) {
        if (text_kind == LP_MARKUP_FREE_TEXT) add_free_text(text_intent, V.input_text);
        else mark_selection_text(text_kind, V.input_text);
    } else if (in == INPUT_PASSWORD) {
        char pw[128];
        SDL_strlcpy(pw, V.input_text, sizeof pw);
        SDL_memset(V.input_text, 0, sizeof V.input_text);
        open_document(V.path, pw);
        SDL_memset(pw, 0, sizeof pw);
    }
}

static void next_screenshot(void) {
    static char name[1100];
#ifdef SDL_PLATFORM_ANDROID
    const char* dir = SDL_GetAndroidExternalStoragePath(); /* readable with adb, no permission needed */
    SDL_snprintf(name, sizeof name, "%s/leyenda-viewer-%d.png", dir ? dir : ".", ++V.shot_count);
#else
    const char* dir = SDL_GetUserFolder(SDL_FOLDER_PICTURES);
    SDL_snprintf(name, sizeof name, "%sleyenda-viewer-%d.png", dir ? dir : "", ++V.shot_count);
#endif
    V.screenshot = name;
}

static void press(int button) {
    switch (button) {
    case B_OPEN: show_open_dialog(); break;
    case B_TOC: toc_toggle(); break;
    case B_LAYERS: lay_toggle(); break;
    case B_PREV: go_to(V.page - 1, false); break;
    case B_NEXT: go_to(V.page + 1, false); break;
    case B_GOTO: if (V.doc) start_input(INPUT_GOTO); break;
    case B_FIND: if (V.doc) start_input(INPUT_FIND); break;
    case B_COPY: copy_selection(); break;
    case B_FIT: V.fit = FIT_PAGE; apply_fit(); break;
    case B_WIDTH: V.fit = FIT_WIDTH; apply_fit(); break;
    case B_THIN: V.thin_lines = (V.thin_lines + 1) % 3; break;
    case B_INFO: V.info = !V.info; break;
    case B_SHOT: next_screenshot(); break;
    default: break;
    }
}

static bool key_down(const SDL_KeyboardEvent* k) {
    int ww, wh;
    window_px(&ww, &wh);
    if (V.input != INPUT_NONE) {
        if (k->key == SDLK_ESCAPE || k->key == SDLK_AC_BACK) finish_input(false);
        if (k->key == SDLK_RETURN || k->key == SDLK_KP_ENTER) finish_input(true);
        if (k->key == SDLK_BACKSPACE && V.input_text[0]) { /* one whole UTF-8 character */
            size_t n = SDL_strlen(V.input_text);
            while (n > 0 && ((unsigned char)V.input_text[--n] & 0xC0) == 0x80) {}
            V.input_text[n] = 0;
        }
        return true;
    }
    const bool cmd = (k->mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    if (cmd && k->key == SDLK_C) copy_selection();
    else if (cmd && k->key == SDLK_A) select_all();
    else if (cmd && k->key == SDLK_F) { if (V.doc) start_input(INPUT_FIND); }
    else if (cmd && k->key == SDLK_O) show_open_dialog();
    else if (cmd && k->key == SDLK_S) save_edits();
    else if (cmd && k->key == SDLK_Z) edit_undo((k->mod & SDL_KMOD_SHIFT) != 0);
    else if (cmd && k->key == SDLK_Y) edit_undo(true);
    if (cmd) return true;
    if (k->mod & SDL_KMOD_SHIFT) {
        int op = -1;
        switch (k->key) {
        case SDLK_R: op = PAGE_ROTATE_CW; break;
        case SDLK_L: op = PAGE_ROTATE_CCW; break;
        case SDLK_D: op = PAGE_DUPLICATE; break;
        case SDLK_DELETE: case SDLK_BACKSPACE: op = PAGE_DELETE; break;
        case SDLK_X: op = PAGE_EXTRACT; break;
        case SDLK_N: op = PAGE_NEW_BLANK; break;
        case SDLK_U: op = PAGE_NEW_LINED; break;
        case SDLK_G: op = PAGE_NEW_GRID; break;
        case SDLK_O: op = PAGE_NEW_DOTTED; break;
        case SDLK_M: op = PAGE_MARGIN; break;
        case SDLK_S: add_stamp(false); return true;
        case SDLK_Y: case SDLK_I: case SDLK_T: case SDLK_C:
            if (!V.doc) return true;
            text_kind = k->key == SDLK_Y ? LP_MARKUP_REPLACE : k->key == SDLK_I ? LP_MARKUP_CARET : LP_MARKUP_FREE_TEXT;
            text_intent = k->key == SDLK_C ? LP_FREE_TEXT_CALLOUT : LP_FREE_TEXT_TYPEWRITER;
            if (text_kind != LP_MARKUP_FREE_TEXT && (V.sel_page != V.page || !have_text())) {
                message("Select some text first (Shift+drag)");
                return true;
            }
            start_input(INPUT_TEXT);
            return true;
        case SDLK_K: add_stamp(true); return true;
        case SDLK_P: tape_selection(); return true;
        case SDLK_H: last_tape_toggle(false); return true;
        case SDLK_J: last_tape_toggle(true); return true;
        case SDLK_A: attach_selection(); return true;
        case SDLK_B: bookmark_page(); return true;
        case SDLK_E: unbookmark_page(); return true;
        case SDLK_F: export_xfdf(); return true;
        case SDLK_Q: import_xfdf(); return true;
        default: break;
        }
        if (op >= 0) {
            page_op(op);
            return true;
        }
    }
    if (lasso_key(k)) return true;
    if (k->key == SDLK_LEFTBRACKET || k->key == SDLK_RIGHTBRACKET) {
        page_op(k->key == SDLK_LEFTBRACKET ? PAGE_EARLIER : PAGE_LATER);
        return true;
    }
    if ((k->mod & SDL_KMOD_SHIFT) && k->key == SDLK_V) {
        V.overprint = (V.overprint + 1) % 3;
        char m[80];
        SDL_snprintf(m, sizeof m, "Overprint: %s", overprint_names[V.overprint]);
        message(m);
        return true;
    }
    switch (k->key) {
    case SDLK_Q: return false;
    case SDLK_F3: case SDLK_N: find_next(); break;
    case SDLK_ESCAPE: case SDLK_AC_BACK:
        if (V.help) V.help = false;
        else if (V.toc) V.toc = false;
        else if (V.lay) V.lay = false;
        else if (V.sel_page >= 0 || V.hit_page >= 0) V.sel_page = V.hit_page = -1;
        else if (V.toolbar && k->key == SDLK_AC_BACK) V.toolbar = false;
        else return false;
        break;
    case SDLK_B: V.toolbar = !V.toolbar; break;
    case SDLK_M: cont_toggle(); break;
    case SDLK_D: if (C.on) C.overlay = !C.overlay; break;
    case SDLK_O: show_open_dialog(); break;
    case SDLK_RIGHT: case SDLK_PAGEDOWN: case SDLK_SPACE: go_to(V.page + 1, false); break;
    case SDLK_LEFT: case SDLK_PAGEUP: go_to(V.page - 1, false); break;
    case SDLK_HOME: go_to(0, false); break;
    case SDLK_END: go_to(V.pages - 1, false); break;
    case SDLK_DOWN: pan(0, -wh / 8.0); break;
    case SDLK_UP: pan(0, wh / 8.0); break;
    case SDLK_EQUALS: case SDLK_PLUS: case SDLK_KP_PLUS: zoom_center(1.25); break;
    case SDLK_MINUS: case SDLK_KP_MINUS: zoom_center(0.8); break;
    case SDLK_0: case SDLK_KP_0: V.fit = FIT_PAGE; apply_fit(); break;
    case SDLK_W: V.fit = FIT_WIDTH; apply_fit(); break;
    case SDLK_T: V.thin_lines = (V.thin_lines + 1) % 3; break;
    case SDLK_V: V.look = (V.look + 1) % LOOK_COUNT; break;
    case SDLK_K: {
        V.night_images = (V.night_images + 1) % 3;
        char m[80];
        SDL_snprintf(m, sizeof m, "Images at night: %s", night_image_names[V.night_images]);
        message(m);
        break;
    }
    case SDLK_I: V.info = !V.info; break;
    case SDLK_S: next_screenshot(); break;
    case SDLK_H: case SDLK_F1: V.help = !V.help; break;
    case SDLK_F: SDL_SetWindowFullscreen(V.window, !(SDL_GetWindowFlags(V.window) & SDL_WINDOW_FULLSCREEN)); break;
    case SDLK_R:
        if (V.doc) {
            const int p = V.page;
            char path[1024];
            SDL_strlcpy(path, V.path, sizeof path);
            open_document(path, NULL);
            if (V.doc) go_to(p, false);
        }
        break;
    case SDLK_G: if (V.doc) start_input(INPUT_GOTO); break;
    case SDLK_C: toc_toggle(); break;
    case SDLK_E: fit_content(); break;
    case SDLK_Z:
        meas_on = !meas_on;
        meas_n = 0;
        message(meas_on ? "Measure: click to add points; Backspace takes the last away (Z: off)" : "Measure off");
        break;
    case SDLK_BACKSPACE:
        if (!meas_on || meas_n == 0) return false;
        --meas_n;
        message(meas_n ? "Point removed" : "No points");
        break;
    case SDLK_A:
        snap_on = !snap_on;
        snap_kind = 0;
        message(snap_on ? "Snap: the pointer shows endpoints, crossings and midpoints of lines (A: off)" : "Snap off");
        break;
    case SDLK_J:
        inspect_on = !inspect_on;
        if (!inspect_on) inspect_close();
        message(inspect_on ? "Inspect: click to see what is drawn there (J: off)" : "Inspect off");
        break;
    case SDLK_L: lay_toggle(); break;
    case SDLK_P: if (V.doc && !C.on) pen_toggle(); break;
    case SDLK_Y: mark_selection(LP_MARKUP_HIGHLIGHT); break;
    case SDLK_U: mark_selection(LP_MARKUP_UNDERLINE); break;
    case SDLK_X: mark_selection(LP_MARKUP_STRIKEOUT); break;
    default: break;
    }
    return true;
}

static void text_input(const char* s) {
    for (; *s; ++s) {
        if (V.input == INPUT_GOTO && (*s < '0' || *s > '9')) continue;
        const size_t n = SDL_strlen(V.input_text);
        if (n + 1 < sizeof V.input_text) V.input_text[n] = *s, V.input_text[n + 1] = 0;
    }
}

static void mouse_px(float x, float y, double* px, double* py) {
    const float d = SDL_GetWindowPixelDensity(V.window);
    *px = x * d, *py = y * d;
}

static void wheel(const SDL_MouseWheelEvent* e) {
    double cx, cy;
    mouse_px(e->mouse_x, e->mouse_y, &cx, &cy);
    if (in_toc(cx, cy)) {
        toc_scroll(e->y > 0 ? -3 : e->y < 0 ? 3 : 0);
        return;
    }
    if (in_lay(cx, cy)) {
        lay_scroll(e->y > 0 ? -3 : e->y < 0 ? 3 : 0);
        return;
    }
    if (SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) {
        zoom_at(SDL_pow(1.15, e->y), cx, cy);
        return;
    }
    const double step = 48 * SDL_GetWindowPixelDensity(V.window);
    if (C.on) {
        pan(e->x * -step, e->y * step);
        return;
    }
    const double before = V.oy;
    pan(e->x * -step, e->y * step);
    /* At the top or bottom edge of the page, keep scrolling to turn the page. */
    if (V.oy == before && e->y != 0) {
        V.wheel += e->y;
        if (V.wheel <= -3 && V.page + 1 < V.pages) {
            go_to(V.page + 1, false);
            V.wheel = 0;
        }
        if (V.wheel >= 3 && V.page > 0) {
            go_to(V.page - 1, true);
            V.wheel = 0;
        }
    } else {
        V.wheel = 0;
    }
}

static void toggle_zoom_at(double cx, double cy) {
    if (!V.doc) return;
    if (V.fit == FIT_PAGE) {
        zoom_at(2.5, cx, cy);
    } else {
        V.fit = FIT_PAGE;
        apply_fit();
    }
}

static bool direct_touch(const SDL_TouchFingerEvent* f) {
    return SDL_GetTouchDeviceType(f->touchID) == SDL_TOUCH_DEVICE_DIRECT;
}

static int finger_index(SDL_FingerID id) {
    for (int i = 0; i < T.n; ++i)
        if (T.id[i] == id) return i;
    return -1;
}

static void pinch_begin(void) {
    T.d0 = SDL_max(1.0, SDL_sqrt((T.x[0] - T.x[1]) * (T.x[0] - T.x[1]) + (T.y[0] - T.y[1]) * (T.y[0] - T.y[1])));
    T.mx0 = (T.x[0] + T.x[1]) / 2, T.my0 = (T.y[0] + T.y[1]) / 2;
    T.px0 = V.page_px, T.ox0 = V.ox, T.oy0 = V.oy;
    if (C.on) T.px0 = C.s, T.ox0 = C.x, T.oy0 = C.y;
}

/* Two fingers: the page point first under their midpoint follows the midpoint, scaled by their spread. */
static void pinch_update(void) {
    if (!V.doc) return;
    const double d = SDL_sqrt((T.x[0] - T.x[1]) * (T.x[0] - T.x[1]) + (T.y[0] - T.y[1]) * (T.y[0] - T.y[1]));
    const double mx = (T.x[0] + T.x[1]) / 2, my = (T.y[0] + T.y[1]) / 2;
    if (C.on) { /* the point first under the midpoint follows it */
        const double ox = C.x, oy = C.y;
        C.s = SDL_clamp(T.px0 * d / T.d0, MIN_PAGE_PX / C.width, MAX_PAGE_PX / C.width);
        C.x = T.ox0 + T.mx0 / T.px0 - mx / C.s;
        C.y = T.oy0 + T.my0 / T.px0 - my / C.s;
        V.fit = FIT_NONE;
        cont_clamp();
        cont_moved(ox, oy);
        return;
    }
    V.page_px = SDL_clamp(T.px0 * d / T.d0, MIN_PAGE_PX, MAX_PAGE_PX);
    const double k = V.page_px / T.px0;
    V.ox = mx - (T.mx0 - T.ox0) * k;
    V.oy = my - (T.my0 - T.oy0) * k;
    V.fit = FIT_NONE;
    clamp_view();
}

static bool page_fits_width(void) {
    if (C.on) return false; /* no page turns: the pages scroll */
    int ww, wh;
    window_px(&ww, &wh);
    return V.page_px <= ww + 0.5;
}

static void single_tap(double x, double y) {
    int ww, wh;
    window_px(&ww, &wh);
    if (in_toc(x, y)) toc_click(x, y);
    else if (in_lay(x, y)) lay_click(x, y);
    else if (inspect_at(x, y) || meas_click(x, y) || follow_link_at(x, y) || show_comment_at(x, y)) {}
    else if (V.doc && page_fits_width() && x < ww * 0.2) go_to(V.page - 1, false);
    else if (V.doc && page_fits_width() && x > ww * 0.8) go_to(V.page + 1, false);
    else V.toolbar = !V.toolbar;
}

static void finger_down(const SDL_TouchFingerEvent* f, int ww, int wh) {
    T.flinging = false;
    if (T.n == 2 || finger_index(f->fingerID) >= 0) return;
    const int i = T.n++;
    T.id[i] = f->fingerID, T.x[i] = f->x * ww, T.y[i] = f->y * wh;
    if (T.n == 1) {
        T.sx = T.x[0], T.sy = T.y[0];
        T.moved = T.multi = T.long_press = false;
        T.toc_drag = 0;
        T.vx = T.vy = 0;
        T.last_move = T.down_time = SDL_GetTicksNS();
    } else {
        T.multi = true;
        pinch_begin();
    }
}

static void finger_motion(const SDL_TouchFingerEvent* f, int ww, int wh) {
    const int i = finger_index(f->fingerID);
    if (i < 0) return;
    const double x = f->x * ww, y = f->y * wh, dx = x - T.x[i], dy = y - T.y[i];
    T.x[i] = x, T.y[i] = y;
    const double slop = 12 * SDL_GetWindowPixelDensity(V.window);
    if (SDL_fabs(x - T.sx) > slop || SDL_fabs(y - T.sy) > slop) T.moved = true;
    if (T.long_press) { /* drag the end of the selection */
        const int c = char_at(x, y);
        if (c >= 0 && V.sel_page == V.page) V.sel_b = c;
        return;
    }
    if (T.n == 1 && (in_toc(T.sx, T.sy) || in_lay(T.sx, T.sy))) { /* scroll the panel */
        if (!T.moved) return;
        T.toc_drag += dy;
        const int rows = (int)(T.toc_drag / toc_row_h());
        if (rows) {
            if (V.toc) toc_scroll(-rows);
            else lay_scroll(-rows);
            T.toc_drag -= rows * toc_row_h();
        }
        return;
    }
    if (T.n == 2) {
        pinch_update();
    } else if (T.moved && V.doc) {
        pan(dx, dy);
        const Uint64 now = SDL_GetTicksNS();
        const double dt = (double)(now - T.last_move) / 1e9;
        if (dt > 0) {
            T.vx = 0.7 * (dx / dt) + 0.3 * T.vx;
            T.vy = 0.7 * (dy / dt) + 0.3 * T.vy;
        }
        T.last_move = now;
    }
}

static void finger_up(const SDL_TouchFingerEvent* f, int ww, int wh) {
    const int i = finger_index(f->fingerID);
    if (i < 0) return;
    const double x = T.x[i], y = T.y[i];
    T.id[i] = T.id[T.n - 1], T.x[i] = T.x[T.n - 1], T.y[i] = T.y[T.n - 1];
    if (--T.n > 0) return; /* back to one finger: it keeps panning from where it is */
    (void)ww, (void)wh;
    const Uint64 now = SDL_GetTicksNS();
    if (T.long_press) {
        T.long_press = V.selecting = false;
        V.toolbar = true; /* for Copy */
        return;
    }
    if (!T.moved && !T.multi) {
        const int b = toolbar_hit(x, y);
        if (b >= 0) {
            press(b);
        } else if (in_toc(x, y) || in_lay(x, y)) {
            T.tap_pending = false;
            if (V.toc) toc_click(x, y);
            else lay_click(x, y);
        } else if (T.tap_pending && (now - T.tap_time) / 1000000 < TAP_MS &&
                   SDL_fabs(x - T.tap_x) < 60 * SDL_GetWindowPixelDensity(V.window) &&
                   SDL_fabs(y - T.tap_y) < 60 * SDL_GetWindowPixelDensity(V.window)) {
            T.tap_pending = false;
            toggle_zoom_at(x, y);
        } else {
            T.tap_pending = true, T.tap_time = now, T.tap_x = x, T.tap_y = y;
        }
        return;
    }
    if (T.multi || !V.doc) return;
    /* A horizontal swipe on a page that fits the width turns the page. */
    const double dx = x - T.sx, dy = y - T.sy;
    int cw, chh;
    window_px(&cw, &chh);
    if (page_fits_width() && SDL_fabs(dx) > cw * 0.12 && SDL_fabs(dx) > 2 * SDL_fabs(dy)) {
        go_to(V.page + (dx < 0 ? 1 : -1), false);
        return;
    }
    /* Otherwise keep moving with the release velocity. */
    const double speed = SDL_sqrt(T.vx * T.vx + T.vy * T.vy);
    if ((now - T.last_move) / 1000000 < 80 && speed > 300) {
        T.flinging = true;
        T.fling_time = now;
    }
}

/* Timed work: a pending single tap once the double-tap window has passed, and inertial scrolling. */
static bool long_press_due(void) {
    return T.n == 1 && !T.moved && !T.multi && !T.long_press && !in_toc(T.sx, T.sy) && !in_lay(T.sx, T.sy);
}

static void tick(void) {
    const Uint64 now = SDL_GetTicksNS();
    if (long_press_due() && (now - T.down_time) / 1000000 >= LONG_PRESS_MS) {
        const int c = char_at(T.x[0], T.y[0]);
        if (c >= 0) { /* select the word under the finger; moving then extends the selection */
            int first = c;
            const int n = lp_text_word(V.text, c, &first);
            V.sel_page = V.page, V.sel_a = n ? first : c, V.sel_b = n ? first + n - 1 : c;
            T.long_press = V.selecting = true;
            T.tap_pending = false;
        }
    }
    if (T.tap_pending && (now - T.tap_time) / 1000000 >= TAP_MS) {
        T.tap_pending = false;
        single_tap(T.tap_x, T.tap_y);
    }
    if (T.flinging) {
        const double dt = SDL_min(0.05, (double)(now - T.fling_time) / 1e9);
        T.fling_time = now;
        const double ox = C.on ? C.x : V.ox, oy = C.on ? C.y : V.oy;
        pan(T.vx * dt, T.vy * dt);
        if ((C.on ? C.x : V.ox) == ox) T.vx = 0;
        if ((C.on ? C.y : V.oy) == oy) T.vy = 0;
        const double decay = SDL_exp(-3.5 * dt);
        T.vx *= decay, T.vy *= decay;
        if (SDL_sqrt(T.vx * T.vx + T.vy * T.vy) < 20) T.flinging = false;
    }
}

int main(int argc, char** argv) {
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); /* touch is handled as touch */
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("SDL_Init: %s", SDL_GetError());
        return 1;
    }
    const char* file = NULL;
    const char* password = NULL;
    int start_page = 1, win_w = 1000, win_h = 1200;
    double start_zoom = 1;
    bool fit_width = false, fit_content_opt = false, show_outline = false, show_layers = false;
    const char* ink = NULL;
    double inspect_x = 0, inspect_y = 0;
    bool inspect_opt = false;
    const char* measure_opt = NULL;
    const char* compare_opt = NULL;
    double snap_opt_x = 0, snap_opt_y = 0;
    bool snap_opt = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const bool more = i + 1 < argc;
        if (!SDL_strcmp(a, "--page") && more) start_page = SDL_atoi(argv[++i]);
        else if (!SDL_strcmp(a, "--size") && more) SDL_sscanf(argv[++i], "%dx%d", &win_w, &win_h);
        else if (!SDL_strcmp(a, "--zoom") && more) start_zoom = SDL_atof(argv[++i]);
        else if (!SDL_strcmp(a, "--ink") && more) ink = argv[++i];
        else if (!SDL_strcmp(a, "--screenshot") && more) V.screenshot = argv[++i], V.quit_after_shot = true;
        else if (!SDL_strcmp(a, "--fit-width")) fit_width = true;
        else if (!SDL_strcmp(a, "--fit-content")) fit_content_opt = true;
        else if (!SDL_strcmp(a, "--measure") && more) measure_opt = argv[++i];
        else if (!SDL_strcmp(a, "--compare") && more) compare_opt = argv[++i];
        else if (!SDL_strcmp(a, "--ranges") && more) {
            ranges_ms = SDL_atoi(argv[++i]);
            if (ranges_ms < 0) ranges_ms = 0;
        }
        else if (!SDL_strcmp(a, "--snap") && more)
            snap_opt = SDL_sscanf(argv[++i], "%lf,%lf", &snap_opt_x, &snap_opt_y) == 2;
        else if (!SDL_strcmp(a, "--inspect") && more)
            inspect_opt = SDL_sscanf(argv[++i], "%lf,%lf", &inspect_x, &inspect_y) == 2;
        else if (!SDL_strcmp(a, "--password") && more) password = argv[++i];
        else if (!SDL_strcmp(a, "--thin")) V.thin_lines = 1;
        else if (!SDL_strcmp(a, "--icc") && more) {
            size_t n = 0;
            void* icc = SDL_LoadFile(argv[++i], &n);
            if (!icc || lp_display_profile_create(icc, n, &display_profile) != LP_OK)
                SDL_Log("--icc: %s", icc ? lp_error_message() : SDL_GetError());
            else
                SDL_Log("display profile: %s%s", lp_display_profile_name(display_profile),
                        lp_display_profile_is_srgb(display_profile) ? " (sRGB)" : "");
            SDL_free(icc);
        }
        else if (!SDL_strcmp(a, "--look") && more) {
            const char* name = argv[++i];
            for (int k = 0; k < LOOK_COUNT; ++k)
                if (!SDL_strcmp(name, look_names[k])) V.look = k;
        }
        else if (!SDL_strcmp(a, "--find") && more) SDL_strlcpy(V.query, argv[++i], sizeof V.query);
        else if (!SDL_strcmp(a, "--select-all")) V.select_all_pending = true;
        else if (!SDL_strcmp(a, "--mark") && more) {
            const char k = argv[++i][0];
            V.mark_pending = k == 'y' ? LP_MARKUP_HIGHLIGHT : k == 'u' ? LP_MARKUP_UNDERLINE : k == 'x' ? LP_MARKUP_STRIKEOUT : 0;
        }
        else if (!SDL_strcmp(a, "--outline")) show_outline = true;
        else if (!SDL_strcmp(a, "--layers")) show_layers = true;
        else if (!SDL_strcmp(a, "--continuous")) C.on = true;
        else if (!SDL_strcmp(a, "--diagnostics")) C.on = C.overlay = true;
        else if (!SDL_strcmp(a, "--cache") && more) C.cache_dir = argv[++i];
        else if (a[0] == '-' && a[1] == '-') {
            SDL_Log("unknown option %s", a);
            return 2;
        } else file = a;
    }

#ifdef SDL_PLATFORM_ANDROID
    /* A file name without a directory goes to the app's external files directory, readable with adb. */
    static char shot_path[1100];
    if (V.screenshot && !SDL_strchr(V.screenshot, '/')) {
        const char* dir = SDL_GetAndroidExternalStoragePath();
        SDL_snprintf(shot_path, sizeof shot_path, "%s/%s", dir ? dir : ".", V.screenshot);
        V.screenshot = shot_path;
    }
#endif
    V.window = SDL_CreateWindow("LeyendaPDF", SDL_max(200, win_w), SDL_max(200, win_h), SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    V.renderer = V.window ? SDL_CreateRenderer(V.window, NULL) : NULL;
    if (!V.renderer) {
        SDL_Log("window: %s", SDL_GetError());
        return 1;
    }
    SDL_SetRenderVSync(V.renderer, 1);

    lp_context_options co;
    lp_context_options_init(&co);
    co.disk_cache_dir = C.cache_dir;
    if (lp_context_create(&co, &V.ctx) != LP_OK) {
        SDL_Log("LeyendaPDF: %s", lp_error_message());
        return 1;
    }
    W.lock = SDL_CreateMutex();
    W.cond = SDL_CreateCondition();
    W.event = SDL_RegisterEvents(4);
    V.open_event = W.event + 1;
    S.event = W.event + 2;
    C.event = W.event + 3;
    lp_cancel_create(&W.cancel);
    lp_cancel_create(&S.cancel);
    V.sel_page = V.hit_page = V.text_page = -1;
    W.thread = SDL_CreateThread(worker_main, "render", NULL);
    V.info = true;
#if defined(SDL_PLATFORM_ANDROID) || defined(SDL_PLATFORM_IOS)
    V.toolbar = true;
#endif

    if (file) open_document(file, password);
    if (V.doc) {
        if (fit_width) {
            V.fit = FIT_WIDTH;
            apply_fit();
        }
        go_to(start_page - 1, false);
        if (fit_content_opt) fit_content();
        lp_open_options cmp_oo;
        lp_open_options_init(&cmp_oo);
        cmp_oo.password = password;
        if (compare_opt && lp_document_open_file(V.ctx, compare_opt, &cmp_oo, &cmp_doc) != LP_OK)
            SDL_Log("--compare: %s", lp_error_message());
        if (measure_opt) {
            meas_on = true;
            const char* q = measure_opt;
            double mx, my;
            int used = 0;
            while (SDL_sscanf(q, "%lf,%lf%n", &mx, &my, &used) == 2) {
                meas_add(mx, my);
                q += used;
                if (*q == ';') ++q;
            }
        }
        if (snap_opt) {
            double m[6];
            float wx, wy;
            view_matrix(m);
            to_window(m, snap_opt_x, snap_opt_y, &wx, &wy);
            snap_on = true;
            snap_at(wx, wy);
        }
        if (inspect_opt) {
            inspect_on = true;
            inspect_point(inspect_x, inspect_y);
        }
        if (start_zoom > 1) zoom_center(start_zoom);
        if (V.query[0]) find_next();
        if (show_outline) toc_toggle();
        if (show_layers) lay_toggle();
        if (ink) {
            V.pen = 1;
            V.stroke_n = 0;
            for (const char* q = ink; *q;) {
                char* end;
                const double x = SDL_strtod(q, &end);
                if (end == q || *end != ',') break;
                const double y = SDL_strtod(end + 1, &end);
                if (V.stroke_n == V.stroke_cap) {
                    const int cap = V.stroke_cap ? V.stroke_cap * 2 : 256;
                    float* np = (float*)SDL_realloc(V.stroke, (size_t)cap * 2 * sizeof(float));
                    if (!np) break;
                    V.stroke = np, V.stroke_cap = cap;
                }
                V.stroke[2 * V.stroke_n] = (float)x, V.stroke[2 * V.stroke_n + 1] = (float)y;
                ++V.stroke_n;
                q = *end == ',' ? end + 1 : end;
            }
            pen_commit();
            V.stroke_n = 0;
            request_render();
        }
    }

    bool dragging = false, running = true, click = false;
    double click_x = 0, click_y = 0;
    SDL_Cursor* hand_cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
    while (running) {
        SDL_Event e;
        bool got;
        if (T.flinging) {
            got = SDL_PollEvent(&e);
        } else if (T.tap_pending) {
            const Sint64 left = TAP_MS - (Sint64)((SDL_GetTicksNS() - T.tap_time) / 1000000);
            got = SDL_WaitEventTimeout(&e, (Sint32)SDL_max(1, left));
        } else if (C.on && (SDL_GetTicksNS() - C.last_move) / 1000000 < 200) {
            got = SDL_WaitEventTimeout(&e, 40); /* to tell the view when the motion has stopped */
        } else if (long_press_due()) {
            const Sint64 left = LONG_PRESS_MS - (Sint64)((SDL_GetTicksNS() - T.down_time) / 1000000);
            got = SDL_WaitEventTimeout(&e, (Sint32)SDL_max(1, left));
        } else {
            got = SDL_WaitEvent(&e); /* nothing runs while nothing happens */
        }
        int ww, wh;
        window_px(&ww, &wh);
        if (got) do {
            if (e.type == W.event) {
                take_result();
            } else if (e.type == S.event) {
                search_done(e.user.code);
            } else if (e.type == V.open_event) {
                open_document((const char*)e.user.data1, NULL);
                SDL_free(e.user.data1);
            }
            switch (e.type) {
            case SDL_EVENT_QUIT: running = false; break;
            case SDL_EVENT_KEY_DOWN: running = key_down(&e.key); break;
            case SDL_EVENT_TEXT_INPUT: text_input(e.text.text); break;
            case SDL_EVENT_DROP_FILE: open_document(e.drop.data, NULL); break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                if (V.doc) {
                    if (V.fit != FIT_NONE) apply_fit();
                    else clamp_view();
                }
                break;
            /* Touch screens only: trackpads arrive as wheel and pinch events. */
            case SDL_EVENT_FINGER_DOWN:
                if (direct_touch(&e.tfinger)) finger_down(&e.tfinger, ww, wh);
                break;
            case SDL_EVENT_FINGER_MOTION:
                if (direct_touch(&e.tfinger)) finger_motion(&e.tfinger, ww, wh);
                break;
            case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED:
                if (direct_touch(&e.tfinger)) finger_up(&e.tfinger, ww, wh);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                if (e.button.which == SDL_TOUCH_MOUSEID || e.button.button != SDL_BUTTON_LEFT) break;
                double cx, cy;
                mouse_px(e.button.x, e.button.y, &cx, &cy);
                const int b = toolbar_hit(cx, cy);
                const int c = (SDL_GetModState() & SDL_KMOD_SHIFT) ? char_at(cx, cy) : -1;
                click_x = cx, click_y = cy, click = false;
                if (b >= 0) press(b);
                else if (in_toc(cx, cy)) toc_click(cx, cy);
                else if (in_lay(cx, cy)) lay_click(cx, cy);
                else if (V.pen && V.doc && !C.on) V.drawing = true, V.stroke_n = 0, pen_add(cx, cy);
                else if (c >= 0) V.sel_page = V.page, V.sel_a = V.sel_b = c, V.selecting = true;
                else if (e.button.clicks == 2) toggle_zoom_at(cx, cy);
                else dragging = click = true, clear_selection();
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.button == SDL_BUTTON_LEFT) {
                    double cx, cy;
                    mouse_px(e.button.x, e.button.y, &cx, &cy);
                    const double slop = 4 * SDL_GetWindowPixelDensity(V.window);
                    if (click && e.button.which != SDL_TOUCH_MOUSEID && SDL_fabs(cx - click_x) <= slop &&
                        SDL_fabs(cy - click_y) <= slop)
                        if (!inspect_at(cx, cy) && !meas_click(cx, cy) && !follow_link_at(cx, cy)) show_comment_at(cx, cy);
                    if (V.drawing) pen_end();
                    dragging = V.selecting = click = false;
                }
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (V.drawing) {
                    double cx, cy;
                    mouse_px(e.motion.x, e.motion.y, &cx, &cy);
                    pen_add(cx, cy);
                } else if (V.selecting && e.motion.which != SDL_TOUCH_MOUSEID) {
                    double cx, cy;
                    mouse_px(e.motion.x, e.motion.y, &cx, &cy);
                    const int c = char_at(cx, cy);
                    if (c >= 0 && V.sel_page == V.page) V.sel_b = c;
                } else if (dragging && V.doc) {
                    const float d = SDL_GetWindowPixelDensity(V.window);
                    pan(e.motion.xrel * d, e.motion.yrel * d);
                } else if (e.motion.which != SDL_TOUCH_MOUSEID) {
                    double cx, cy;
                    mouse_px(e.motion.x, e.motion.y, &cx, &cy);
                    snap_at(cx, cy);
                    if (meas_on && V.doc && !C.on) {
                        double px, py;
                        if (to_page(cx, cy, &px, &py)) meas_show(snap_on && snap_kind ? snap_x : px, snap_on && snap_kind ? snap_y : py, true);
                    }
                    const bool hand = !in_toc(cx, cy) && !in_lay(cx, cy) && link_at(cx, cy) >= 0;
                    if (hand != V.hand) {
                        V.hand = hand;
                        SDL_SetCursor(hand ? hand_cursor : SDL_GetDefaultCursor());
                    }
                }
                break;
            case SDL_EVENT_MOUSE_WHEEL: if (V.doc) wheel(&e.wheel); break;
            case SDL_EVENT_PINCH_UPDATE:
                if (V.doc && T.n == 0) { /* trackpads; touch screens are handled through the fingers */
                    float mx, my;
                    double cx, cy;
                    SDL_GetMouseState(&mx, &my);
                    mouse_px(mx, my, &cx, &cy);
                    zoom_at(e.pinch.scale, cx, cy);
                }
                break;
            default: break;
            }
        } while (running && SDL_PollEvent(&e));
        tick();
        if (T.n < 2) request_render(); /* during a pinch the last render is shown scaled */
        draw();
    }

    close_document();
    SDL_DestroyCursor(hand_cursor);
    SDL_LockMutex(W.lock);
    W.quit = true;
    lp_cancel_fire(W.cancel);
    SDL_SignalCondition(W.cond);
    SDL_UnlockMutex(W.lock);
    SDL_WaitThread(W.thread, NULL);
    if (W.has_result) {
        SDL_free(W.result.pixels);
        lp_text_close(W.result.text);
        lp_links_close(W.result.links);
        lp_annots_close(W.result.annots);
    }
    lp_cancel_destroy(W.cancel);
    lp_cancel_destroy(S.cancel);
    lp_document_close(cmp_doc);
    if (ranges_net) {
        SDL_SetAtomicInt(&ranges_stop, 1);
        SDL_WaitThread(ranges_net, NULL);
    }
    lp_loader_destroy(ranges_loader);
    SDL_free(ranges_bytes);
    lp_display_profile_destroy(display_profile); /* the view, closed with the document, kept its own reference */
    lp_context_destroy(V.ctx);
    SDL_DestroyCondition(W.cond);
    SDL_DestroyMutex(W.lock);
    SDL_DestroyRenderer(V.renderer);
    SDL_DestroyWindow(V.window);
    SDL_Quit();
    return 0;
}
