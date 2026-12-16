/* SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
 * SPDX-License-Identifier: MIT
 *
 * lamina-viewer: a minimal PDF viewer built on the LaminaPDF C API and SDL3.
 *
 *   lamina-viewer [options] [file.pdf]
 *     --page N          start at page N
 *     --size WxH        window size in points
 *     --fit-width       fit the page width instead of the whole page
 *     --zoom F          magnify F times around the centre
 *     --thin            thin lines by coverage
 *     --password P      password for an encrypted document
 *     --screenshot F    save the window as a PNG once the page is rendered, and quit
 *
 * One page at a time; zoom and pan with mouse, keyboard or touch (pinch, drag with inertia, double tap,
 * swipe or edge taps to turn pages, a tap shows the toolbar). The page is rendered on a worker thread
 * into a bitmap the size of the visible part of the page, and while a render is pending the previous one
 * is shown scaled. Press H for the keys.
 */
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <laminapdf/laminapdf.h>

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

typedef struct Job {
    unsigned doc_gen; /* which document the job belongs to */
    int page;
    int page_px;   /* page width in pixels */
    double ox, oy; /* page's top-left corner in window pixels */
    int win_w, win_h;
    int thin_lines;
} Job;

typedef struct Result {
    Job job;
    lp_status status;
    int x, y, w, h; /* rendered rectangle in window pixels, for job's view */
    void* pixels;
    double load_ms, ms; /* load_ms: 0 when the page was already loaded */
    unsigned dropped;
    char error[256];
} Result;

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
static int worker_page_index = -1;

static bool same_job(const Job* a, const Job* b) {
    return a->doc_gen == b->doc_gen && a->page == b->page && a->page_px == b->page_px && a->ox == b->ox &&
           a->oy == b->oy && a->win_w == b->win_w && a->win_h == b->win_h && a->thin_lines == b->thin_lines;
}

static void run_job(lp_document* doc, const Job* j, Result* r) {
    SDL_zerop(r);
    r->job = *j;
    const Uint64 t0 = SDL_GetTicksNS();

    if (!worker_page || worker_page_doc != doc || worker_page_index != j->page) {
        lp_page_close(worker_page);
        worker_page = NULL;
        lp_load_options lo;
        lp_load_options_init(&lo);
        lo.cancel = W.cancel;
        r->status = lp_page_load(doc, j->page, &lo, &worker_page);
        if (r->status != LP_OK) {
            SDL_strlcpy(r->error, lp_error_message(), sizeof r->error);
            return;
        }
        worker_page_doc = doc;
        worker_page_index = j->page;
        r->load_ms = (double)(SDL_GetTicksNS() - t0) / 1e6;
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
    rp.cancel = W.cancel;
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
        } else {
            if (W.has_result) SDL_free(W.result.pixels);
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
typedef enum Input { INPUT_NONE, INPUT_GOTO, INPUT_PASSWORD } Input;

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

    Fit fit;
    double page_px; /* displayed page width in pixels */
    double ox, oy;  /* page's top-left corner in window pixels */
    int thin_lines;
    bool info, help;
    double wheel; /* accumulated wheel steps for page turns */

    Input input;
    char text[128];

    Job requested;
    bool any_requested;

    SDL_Texture* tex;
    Result shown; /* geometry of tex (pixels freed) */
    bool has_shown;

    char message[300];
    Uint64 message_until;

    bool toolbar;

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
} T;

#define TAP_MS 280

static void message(const char* text) {
    SDL_strlcpy(V.message, text, sizeof V.message);
    V.message_until = SDL_GetTicks() + 5000;
}

static void window_px(int* w, int* h) { SDL_GetWindowSizeInPixels(V.window, w, h); }

static double page_h_px(void) { return V.page_px * V.page_h / V.page_w; }

static void clamp_view(void) {
    if (!V.doc || V.page_w <= 0) return;
    int ww, wh;
    window_px(&ww, &wh);
    V.page_px = SDL_clamp(V.page_px, MIN_PAGE_PX, MAX_PAGE_PX);
    const double pw = V.page_px, ph = page_h_px();
    V.ox = pw <= ww ? (ww - pw) / 2 : SDL_clamp(V.ox, ww - pw, 0.0);
    V.oy = ph <= wh ? (wh - ph) / 2 : SDL_clamp(V.oy, wh - ph, 0.0);
}

static void apply_fit(void) {
    if (!V.doc || V.page_w <= 0) return;
    int ww, wh;
    window_px(&ww, &wh);
    if (V.fit == FIT_PAGE) V.page_px = SDL_min((double)ww, wh * V.page_w / V.page_h);
    if (V.fit == FIT_WIDTH) V.page_px = ww;
    clamp_view();
}

/* Zoom by factor f keeping the window point (cx, cy) on the same spot of the page. */
static void zoom_at(double f, double cx, double cy) {
    if (!V.doc) return;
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
    V.ox += dx;
    V.oy += dy;
    clamp_view();
}

static void go_to(int page, bool from_bottom) {
    if (!V.doc) return;
    page = SDL_clamp(page, 0, V.pages - 1);
    lp_page_box box;
    lp_page_box_init(&box);
    if (lp_document_page_box(V.doc, page, &box) != LP_OK) { /* still being read: keep the last size */
        box.x0 = box.y0 = 0, box.x1 = V.page_w > 0 ? V.page_w : 612, box.y1 = V.page_h > 0 ? V.page_h : 792;
    }
    const bool swap = box.rotate == 90 || box.rotate == 270;
    const double w = SDL_fabs(box.x1 - box.x0), h = SDL_fabs(box.y1 - box.y0);
    const double nw = swap ? h : w, nh = swap ? w : h;
    if (V.fit == FIT_NONE && V.page_w > 0) V.page_px *= nw / V.page_w; /* same scale across page sizes */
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
    if (!V.doc) return;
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
    if (V.any_requested && same_job(&j, &V.requested)) return;
    V.requested = j;
    V.any_requested = true;
    worker_request(&j);
}

static void close_document(void) {
    lp_document* old = worker_set_document(NULL);
    lp_document_close(old);
    V.doc = NULL;
    V.any_requested = false;
    V.has_shown = false;
    if (V.tex) SDL_DestroyTexture(V.tex);
    V.tex = NULL;
}

static lp_status open_source(const char* path, const char* password, lp_document** doc, char* err, size_t n) {
    if (SDL_strncmp(path, "content://", 10) == 0) {
        /* Android document URI: SDL opens it as a file descriptor, which the engine maps without copying. */
        SDL_IOStream* io = SDL_IOFromFile(path, "rb");
        if (!io) {
            SDL_strlcpy(err, SDL_GetError(), n);
            return LP_ERR_IO;
        }
        const Sint64 fd = SDL_GetNumberProperty(SDL_GetIOProperties(io), SDL_PROP_IOSTREAM_FILE_DESCRIPTOR_NUMBER, -1);
        const lp_status st = fd >= 0 ? lp_document_open_fd(V.ctx, (int)fd, password, doc) : LP_ERR_IO;
        SDL_strlcpy(err, fd >= 0 ? lp_error_message() : "no file descriptor", n);
        SDL_CloseIO(io);
        return st;
    }
    const lp_status st = lp_document_open_file(V.ctx, path, password, doc);
    SDL_strlcpy(err, lp_error_message(), n);
    return st;
}

static void start_input(Input kind) {
    V.input = kind;
    V.text[0] = 0;
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                          kind == INPUT_GOTO ? SDL_TEXTINPUT_TYPE_NUMBER : SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN);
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
    if (!info.pages_complete) lp_document_complete_pages(doc);
    lp_document_get_info(doc, &info);
    V.pages = info.page_count > 0 ? info.page_count : 1;
    V.fit = FIT_PAGE;
    V.page_w = V.page_h = 0;
    go_to(0, false);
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
        return;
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
typedef enum Button { B_OPEN, B_PREV, B_NEXT, B_GOTO, B_FIT, B_WIDTH, B_THIN, B_INFO, B_SHOT, B_COUNT } Button;
static const char* const button_label[B_COUNT] = {"Open", "<", ">", "Go to", "Fit", "Width", "Thin", "Info", "Shot"};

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
        const bool on = (i == B_THIN && V.thin_lines) || (i == B_INFO && V.info) ||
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

static void draw(void) {
    SDL_SetRenderDrawColor(V.renderer, BACKDROP, 255);
    SDL_RenderClear(V.renderer);
    int ww, wh;
    window_px(&ww, &wh);
    const float scale = ui_scale();

    if (V.doc) {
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
    } else {
#if defined(SDL_PLATFORM_ANDROID) || defined(SDL_PLATFORM_IOS)
        const char* lines[] = {"LaminaPDF viewer", "", "Tap Open to choose a PDF.", ""};
#else
        const char* lines[] = {"LaminaPDF viewer", "", "Drop a PDF here or press O.", "H shows the keys."};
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
        const double zoom = V.page_px / V.page_w / SDL_GetWindowDisplayScale(V.window);
        SDL_snprintf(l0, sizeof l0, "page %d / %d  zoom %.0f%%  %s", V.page + 1, V.pages,
                     zoom * 100, V.fit == FIT_PAGE ? "fit page" : V.fit == FIT_WIDTH ? "fit width" : "");
        lines[n++] = l0;
        if (V.has_shown && V.shown.job.page == V.page) {
            char load[48] = "";
            if (V.shown.load_ms > 0) SDL_snprintf(load, sizeof load, "load %.0f ms  ", V.shown.load_ms);
            SDL_snprintf(l1, sizeof l1, "%srender %.0f ms  %dx%d%s%s", load, V.shown.ms, V.shown.w,
                         V.shown.h, V.thin_lines ? "  thin lines" : "", busy ? "  ..." : "");
        }
        else
            SDL_snprintf(l1, sizeof l1, "%s", busy ? "rendering..." : "");
        lines[n++] = l1;
        if (V.has_shown && V.shown.dropped) lines[n++] = "some content was left out by safety limits";
    }
    if (V.input == INPUT_GOTO) {
        SDL_snprintf(l2, sizeof l2, "Go to page (1-%d): %s_", V.pages, V.text);
        lines[n++] = l2;
    } else if (V.input == INPUT_PASSWORD) {
        char stars[128];
        const size_t len = SDL_min(SDL_strlen(V.text), sizeof stars - 1);
        SDL_memset(stars, '*', len);
        stars[len] = 0;
        SDL_snprintf(l2, sizeof l2, "Password: %s_", stars);
        lines[n++] = l2;
    } else if (V.message[0] && SDL_GetTicks() < V.message_until) {
        SDL_strlcpy(l2, V.message, sizeof l2);
        lines[n++] = l2;
    }
    if (n) draw_text_panel(scale, 8 * scale / 2, 8 * scale / 2, lines, n);

    if (V.toolbar) draw_toolbar();
    if (V.help) {
        static const char* const keys[] = {
            "O, Ctrl+O           open a file (or drop one on the window)",
            "Right, PgDn, Space  next page",
            "Left, PgUp          previous page",
            "Home, End           first, last page",
            "G                   go to page",
            "Wheel, drag, arrows move",
            "Ctrl+wheel, pinch   zoom at the pointer",
            "+  -                zoom in, out",
            "0  W                fit page, fit width",
            "Double click        zoom in here / fit page",
            "T                   thin lines: 1 px / by coverage",
            "I                   page information",
            "S                   save a screenshot to Pictures",
            "R                   reload",
            "F                   full screen",
            "H                   this help",
            "B                   toolbar",
            "Q                   quit",
            "",
            "Touch: pinch to zoom, drag to move, double tap to zoom in / fit,",
            "swipe or tap the side edges to turn pages, tap to show the toolbar.",
        };
        const int nk = (int)(sizeof keys / sizeof keys[0]);
        draw_text_panel(scale, -1, -1, keys, nk);
    }
    if (V.screenshot) {
        SDL_LockMutex(W.lock);
        const bool idle = !W.busy && !W.has_job && !W.has_result;
        SDL_UnlockMutex(W.lock);
        const bool ready = !V.doc || (idle && V.has_shown && same_job(&V.shown.job, &V.requested));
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
        const int p = SDL_atoi(V.text);
        if (p >= 1) go_to(p - 1, false);
    } else if (in == INPUT_PASSWORD) {
        char pw[128];
        SDL_strlcpy(pw, V.text, sizeof pw);
        SDL_memset(V.text, 0, sizeof V.text);
        open_document(V.path, pw);
        SDL_memset(pw, 0, sizeof pw);
    }
}

static void next_screenshot(void) {
    static char name[1100];
#ifdef SDL_PLATFORM_ANDROID
    const char* dir = SDL_GetAndroidExternalStoragePath(); /* readable with adb, no permission needed */
    SDL_snprintf(name, sizeof name, "%s/lamina-viewer-%d.png", dir ? dir : ".", ++V.shot_count);
#else
    const char* dir = SDL_GetUserFolder(SDL_FOLDER_PICTURES);
    SDL_snprintf(name, sizeof name, "%slamina-viewer-%d.png", dir ? dir : "", ++V.shot_count);
#endif
    V.screenshot = name;
}

static void press(int button) {
    switch (button) {
    case B_OPEN: show_open_dialog(); break;
    case B_PREV: go_to(V.page - 1, false); break;
    case B_NEXT: go_to(V.page + 1, false); break;
    case B_GOTO: if (V.doc) start_input(INPUT_GOTO); break;
    case B_FIT: V.fit = FIT_PAGE; apply_fit(); break;
    case B_WIDTH: V.fit = FIT_WIDTH; apply_fit(); break;
    case B_THIN: V.thin_lines = !V.thin_lines; break;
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
        if (k->key == SDLK_BACKSPACE && V.text[0]) V.text[SDL_strlen(V.text) - 1] = 0;
        return true;
    }
    switch (k->key) {
    case SDLK_Q: return false;
    case SDLK_ESCAPE: case SDLK_AC_BACK:
        if (V.help) V.help = false;
        else if (V.toolbar && k->key == SDLK_AC_BACK) V.toolbar = false;
        else return false;
        break;
    case SDLK_B: V.toolbar = !V.toolbar; break;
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
    case SDLK_T: V.thin_lines = !V.thin_lines; break;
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
    default: break;
    }
    return true;
}

static void text_input(const char* s) {
    for (; *s; ++s) {
        if (V.input == INPUT_GOTO && (*s < '0' || *s > '9')) continue;
        const size_t n = SDL_strlen(V.text);
        if (n + 1 < sizeof V.text) V.text[n] = *s, V.text[n + 1] = 0;
    }
}

static void mouse_px(float x, float y, double* px, double* py) {
    const float d = SDL_GetWindowPixelDensity(V.window);
    *px = x * d, *py = y * d;
}

static void wheel(const SDL_MouseWheelEvent* e) {
    double cx, cy;
    mouse_px(e->mouse_x, e->mouse_y, &cx, &cy);
    if (SDL_GetModState() & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) {
        zoom_at(SDL_pow(1.15, e->y), cx, cy);
        return;
    }
    const double step = 48 * SDL_GetWindowPixelDensity(V.window);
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
}

/* Two fingers: the page point first under their midpoint follows the midpoint, scaled by their spread. */
static void pinch_update(void) {
    if (!V.doc) return;
    const double d = SDL_sqrt((T.x[0] - T.x[1]) * (T.x[0] - T.x[1]) + (T.y[0] - T.y[1]) * (T.y[0] - T.y[1]));
    const double mx = (T.x[0] + T.x[1]) / 2, my = (T.y[0] + T.y[1]) / 2;
    V.page_px = SDL_clamp(T.px0 * d / T.d0, MIN_PAGE_PX, MAX_PAGE_PX);
    const double k = V.page_px / T.px0;
    V.ox = mx - (T.mx0 - T.ox0) * k;
    V.oy = my - (T.my0 - T.oy0) * k;
    V.fit = FIT_NONE;
    clamp_view();
}

static bool page_fits_width(void) {
    int ww, wh;
    window_px(&ww, &wh);
    return V.page_px <= ww + 0.5;
}

static void single_tap(double x, double y) {
    int ww, wh;
    window_px(&ww, &wh);
    (void)y;
    if (V.doc && page_fits_width() && x < ww * 0.2) go_to(V.page - 1, false);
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
        T.moved = T.multi = false;
        T.vx = T.vy = 0;
        T.last_move = SDL_GetTicksNS();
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
    if (!T.moved && !T.multi) {
        const int b = toolbar_hit(x, y);
        if (b >= 0) {
            press(b);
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
static void tick(void) {
    const Uint64 now = SDL_GetTicksNS();
    if (T.tap_pending && (now - T.tap_time) / 1000000 >= TAP_MS) {
        T.tap_pending = false;
        single_tap(T.tap_x, T.tap_y);
    }
    if (T.flinging) {
        const double dt = SDL_min(0.05, (double)(now - T.fling_time) / 1e9);
        T.fling_time = now;
        const double ox = V.ox, oy = V.oy;
        pan(T.vx * dt, T.vy * dt);
        if (V.ox == ox) T.vx = 0;
        if (V.oy == oy) T.vy = 0;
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
    bool fit_width = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const bool more = i + 1 < argc;
        if (!SDL_strcmp(a, "--page") && more) start_page = SDL_atoi(argv[++i]);
        else if (!SDL_strcmp(a, "--size") && more) SDL_sscanf(argv[++i], "%dx%d", &win_w, &win_h);
        else if (!SDL_strcmp(a, "--zoom") && more) start_zoom = SDL_atof(argv[++i]);
        else if (!SDL_strcmp(a, "--screenshot") && more) V.screenshot = argv[++i], V.quit_after_shot = true;
        else if (!SDL_strcmp(a, "--fit-width")) fit_width = true;
        else if (!SDL_strcmp(a, "--password") && more) password = argv[++i];
        else if (!SDL_strcmp(a, "--thin")) V.thin_lines = 1;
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
    V.window = SDL_CreateWindow("LaminaPDF", SDL_max(200, win_w), SDL_max(200, win_h), SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    V.renderer = V.window ? SDL_CreateRenderer(V.window, NULL) : NULL;
    if (!V.renderer) {
        SDL_Log("window: %s", SDL_GetError());
        return 1;
    }
    SDL_SetRenderVSync(V.renderer, 1);

    if (lp_context_create(NULL, &V.ctx) != LP_OK) {
        SDL_Log("LaminaPDF: %s", lp_error_message());
        return 1;
    }
    W.lock = SDL_CreateMutex();
    W.cond = SDL_CreateCondition();
    W.event = SDL_RegisterEvents(2);
    V.open_event = W.event + 1;
    lp_cancel_create(&W.cancel);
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
        if (start_zoom > 1) zoom_center(start_zoom);
    }

    bool dragging = false, running = true;
    while (running) {
        SDL_Event e;
        bool got;
        if (T.flinging) {
            got = SDL_PollEvent(&e);
        } else if (T.tap_pending) {
            const Sint64 left = TAP_MS - (Sint64)((SDL_GetTicksNS() - T.tap_time) / 1000000);
            got = SDL_WaitEventTimeout(&e, (Sint32)SDL_max(1, left));
        } else {
            got = SDL_WaitEvent(&e); /* nothing runs while nothing happens */
        }
        int ww, wh;
        window_px(&ww, &wh);
        if (got) do {
            if (e.type == W.event) {
                take_result();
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
                if (b >= 0) press(b);
                else if (e.button.clicks == 2) toggle_zoom_at(cx, cy);
                else dragging = true;
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (e.button.button == SDL_BUTTON_LEFT) dragging = false;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (dragging && V.doc) {
                    const float d = SDL_GetWindowPixelDensity(V.window);
                    pan(e.motion.xrel * d, e.motion.yrel * d);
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
    SDL_LockMutex(W.lock);
    W.quit = true;
    lp_cancel_fire(W.cancel);
    SDL_SignalCondition(W.cond);
    SDL_UnlockMutex(W.lock);
    SDL_WaitThread(W.thread, NULL);
    if (W.has_result) SDL_free(W.result.pixels);
    lp_cancel_destroy(W.cancel);
    lp_context_destroy(V.ctx);
    SDL_DestroyCondition(W.cond);
    SDL_DestroyMutex(W.lock);
    SDL_DestroyRenderer(V.renderer);
    SDL_DestroyWindow(V.window);
    SDL_Quit();
    return 0;
}
