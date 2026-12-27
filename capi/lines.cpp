// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Text lines of images (lp_page_lines, lp_grey_lines), on the public API and the core's line finder.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#include "scan/handwriting.h"
#include "scan/textlines.h"

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg);  // sets lp_error_message
bool pageIsScan(const lp_page* page);         // images cover the page (see lp_page_scan_skew)
}
using leyenda::capi::fail;

struct lp_lines {
    std::vector<lp_line> lines;
    std::vector<lp_line_word> words;
};

namespace {

constexpr double kMaxSide = 4096;

// Pixels to the caller's units: x' = a x + c y + e, y' = b x + d y + f.
struct Affine {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    void map(double x, double y, double& ox, double& oy) const { ox = a * x + c * y + e, oy = b * x + d * y + f; }
};

lp_quad quadOf(const leyenda::scan::Quad& q, const Affine& m) {
    lp_quad o;
    m.map(q.x[0], q.y[0], o.x0, o.y0);
    m.map(q.x[1], q.y[1], o.x1, o.y1);
    m.map(q.x[2], q.y[2], o.x2, o.y2);
    m.map(q.x[3], q.y[3], o.x3, o.y3);
    return o;
}

// The box of a pixel box's four corners, mapped.
void boxOf(float x0, float y0, float x1, float y1, const Affine& m, double& ox0, double& oy0, double& ox1, double& oy1) {
    const double X[2] = {x0, x1}, Y[2] = {y0, y1};
    ox0 = oy0 = 1e300, ox1 = oy1 = -1e300;
    for (double x : X)
        for (double y : Y) {
            double u, v;
            m.map(x, y, u, v);
            ox0 = std::min(ox0, u), oy0 = std::min(oy0, v), ox1 = std::max(ox1, u), oy1 = std::max(oy1, v);
        }
}

lp_lines* build(const leyenda::scan::TextLines& t, const Affine& m) {
    auto* out = new lp_lines;
    const double scale = std::sqrt(std::fabs(m.a * m.d - m.b * m.c));  // units per pixel
    out->lines.reserve(t.lines.size());
    for (const leyenda::scan::Line& l : t.lines) {
        lp_line o;
        lp_line_init(&o);
        o.quad = quadOf(l.quad, m);
        boxOf(l.x0, l.y0, l.x1, l.y1, m, o.x0, o.y0, o.x1, o.y1);
        m.map(l.x0, l.a + l.b * l.x0, o.bx0, o.by0);
        m.map(l.x1, l.a + l.b * l.x1, o.bx1, o.by1);
        o.x_height = double(l.xHeight) * scale;
        o.first_word = l.firstWord, o.words = l.words;
        out->lines.push_back(o);
    }
    out->words.reserve(t.words.size());
    for (const leyenda::scan::Word& w : t.words) {
        lp_line_word o;
        lp_line_word_init(&o);
        o.quad = quadOf(w.quad, m);
        boxOf(w.x0, w.y0, w.x1, w.y1, m, o.x0, o.y0, o.x1, o.y1);
        o.line = w.line;
        out->words.push_back(o);
    }
    return out;
}

template <class T>
bool sized(const T* p) {
    return p->size >= sizeof(T);
}

}  // namespace

extern "C" {

void lp_lines_options_init(lp_lines_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 2;
}

void lp_line_init(lp_line* l) {
    if (!l) return;
    std::memset(l, 0, sizeof *l);
    l->size = sizeof *l;
}

void lp_line_word_init(lp_line_word* w) {
    if (!w) return;
    std::memset(w, 0, sizeof *w);
    w->size = sizeof *w;
}

lp_status lp_grey_lines(const uint8_t* grey, int width, int height, size_t stride, lp_lines** out) {
    if (out) *out = nullptr;
    if (!grey || !out || width <= 0 || height <= 0 || stride < size_t(width))
        return fail(LP_ERR_ARGUMENT, "null argument or bad image size");
    try {
        leyenda::scan::TextLines t;
        leyenda::scan::findTextLines(grey, width, height, stride, t);
        *out = build(t, Affine{});
        return LP_OK;
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
}

lp_status lp_page_lines(const lp_page* page, const lp_lines_options* o, lp_lines** out) {
    if (out) *out = nullptr;
    lp_lines_options def;
    lp_lines_options_init(&def);
    if (!o) o = &def;
    if (!page || !out || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    if (!(o->resolution > 0) || !std::isfinite(o->resolution)) return fail(LP_ERR_ARGUMENT, "resolution must be > 0");
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_page_get_box(page, &b) != LP_OK) return fail(LP_ERR_ARGUMENT, "no page box");
    double x0 = o->x0, y0 = o->y0, x1 = o->x1, y1 = o->y1;
    if (!(std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1)))
        return fail(LP_ERR_ARGUMENT, "region must be finite");
    if (x0 == 0 && y0 == 0 && x1 == 0 && y1 == 0) x0 = b.x0, y0 = b.y0, x1 = b.x1, y1 = b.y1;
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    x0 = std::max(x0, b.x0), y0 = std::max(y0, b.y0), x1 = std::min(x1, b.x1), y1 = std::min(y1, b.y1);
    try {
        if (!(x1 > x0 && y1 > y0)) {
            *out = new lp_lines;
            return LP_OK;
        }
        const bool turned = b.rotate % 180 != 0;
        const double across = turned ? y1 - y0 : x1 - x0, down = turned ? x1 - x0 : y1 - y0;
        const double r = std::min(o->resolution, kMaxSide / std::max(across, down));
        const int w = std::max(1, int(std::ceil(across * r)));
        double m[6];
        const int h = lp_region_matrix(&b, x0, y0, x1, y1, w, m);
        if (h <= 0) {
            *out = new lp_lines;
            return LP_OK;
        }
        std::vector<uint32_t> px(size_t(w) * size_t(h), 0xffffffffu);
        lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        std::memcpy(rp.matrix, m, sizeof m);
        rp.cancel = o->cancel;
        if (lp_status st = lp_page_render(page, &rp, &bm); st != LP_OK) return st;
        std::vector<uint8_t> grey(px.size());
        for (size_t i = 0; i < px.size(); ++i) {
            const uint32_t c = px[i];
            grey[i] = uint8_t((299 * (c & 0xff) + 587 * (c >> 8 & 0xff) + 114 * (c >> 16 & 0xff) + 500) / 1000);
        }
        px.clear();
        px.shrink_to_fit();
        leyenda::scan::TextLines t;
        leyenda::scan::findTextLines(grey.data(), w, h, size_t(w), t);
        // the render matrix inverted: pixels back to page units
        const double det = m[0] * m[3] - m[1] * m[2];
        if (!(std::fabs(det) > 0)) return fail(LP_ERR_ARGUMENT, "degenerate region");
        Affine inv;
        inv.a = m[3] / det, inv.b = -m[1] / det, inv.c = -m[2] / det, inv.d = m[0] / det;
        inv.e = -(inv.a * m[4] + inv.c * m[5]), inv.f = -(inv.b * m[4] + inv.d * m[5]);
        *out = build(t, inv);
        return LP_OK;
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
}

void lp_lines_close(lp_lines* l) { delete l; }

int lp_lines_count(const lp_lines* l) { return l ? int(l->lines.size()) : 0; }

int lp_lines_word_count(const lp_lines* l) { return l ? int(l->words.size()) : 0; }

lp_status lp_lines_get(const lp_lines* l, int i, lp_line* out) {
    if (!l || !out || !sized(out) || i < 0 || size_t(i) >= l->lines.size()) return fail(LP_ERR_ARGUMENT, "bad argument");
    const uint32_t size = out->size;
    *out = l->lines[size_t(i)];
    out->size = size;
    return LP_OK;
}

lp_status lp_lines_get_word(const lp_lines* l, int i, lp_line_word* out) {
    if (!l || !out || !sized(out) || i < 0 || size_t(i) >= l->words.size()) return fail(LP_ERR_ARGUMENT, "bad argument");
    const uint32_t size = out->size;
    *out = l->words[size_t(i)];
    out->size = size;
    return LP_OK;
}


// ---- handwriting -------------------------------------------------------------------------------------------------

struct lp_handwriting {
    std::vector<lp_writing_region> r;
};

void lp_handwriting_options_init(lp_handwriting_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 2;
}

void lp_writing_region_init(lp_writing_region* r) {
    if (!r) return;
    std::memset(r, 0, sizeof *r);
    r->size = sizeof *r;
}

lp_status lp_page_handwriting(const lp_page* page, const lp_handwriting_options* o, lp_handwriting** out) {
    if (out) *out = nullptr;
    lp_handwriting_options def;
    lp_handwriting_options_init(&def);
    if (!o) o = &def;
    if (!page || !out || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    if (!(o->resolution > 0) || !std::isfinite(o->resolution)) return fail(LP_ERR_ARGUMENT, "resolution must be > 0");
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_page_get_box(page, &b) != LP_OK) return fail(LP_ERR_ARGUMENT, "no page box");
    try {
        auto* res = new lp_handwriting;
        std::unique_ptr<lp_handwriting> hold(res);
        if (!o->all_pages && !leyenda::capi::pageIsScan(page)) {
            *out = hold.release();
            return LP_OK;
        }
        const bool turned = b.rotate % 180 != 0;
        const double across = turned ? b.y1 - b.y0 : b.x1 - b.x0, down = turned ? b.x1 - b.x0 : b.y1 - b.y0;
        if (across > 0 && down > 0) {
            const double r = std::min(o->resolution, kMaxSide / std::max(across, down));
            const int w = std::max(1, int(std::ceil(across * r)));
            double m[6];
            const int h = lp_region_matrix(&b, b.x0, b.y0, b.x1, b.y1, w, m);
            if (h > 0) {
                std::vector<uint32_t> px(size_t(w) * size_t(h), 0xffffffffu);
                lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
                lp_render_params rp;
                lp_render_params_init(&rp);
                std::memcpy(rp.matrix, m, sizeof m);
                rp.cancel = o->cancel;
                if (lp_status st = lp_page_render(page, &rp, &bm); st != LP_OK) return st;
                // pixels back to page units
                const double det = m[0] * m[3] - m[1] * m[2];
                Affine inv;
                inv.a = m[3] / det, inv.b = -m[1] / det, inv.c = -m[2] / det, inv.d = m[0] / det;
                inv.e = -(inv.a * m[4] + inv.c * m[5]), inv.f = -(inv.b * m[4] + inv.d * m[5]);
                for (const leyenda::scan::InkRegion& ir : leyenda::scan::findInkRegions(px.data(), w, h, w, r)) {
                    lp_writing_region o2;
                    lp_writing_region_init(&o2);
                    boxOf(ir.x0, ir.y0, ir.x1, ir.y1, inv, o2.x0, o2.y0, o2.x1, o2.y1);
                    o2.handwritten = ir.handwritten;
                    o2.confidence = ir.confidence;
                    res->r.push_back(o2);
                }
            }
        }
        *out = hold.release();
        return LP_OK;
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    }
}

void lp_handwriting_close(lp_handwriting* r) { delete r; }

int lp_handwriting_count(const lp_handwriting* r) { return r ? int(r->r.size()) : 0; }

lp_status lp_handwriting_get(const lp_handwriting* r, int i, lp_writing_region* out) {
    if (!r || !out || out->size < sizeof(lp_writing_region) || i < 0 || size_t(i) >= r->r.size())
        return fail(LP_ERR_ARGUMENT, "null argument or index out of range");
    const uint32_t sz = out->size;
    *out = r->r[size_t(i)];
    out->size = sz;
    return LP_OK;
}

}  // extern "C"
