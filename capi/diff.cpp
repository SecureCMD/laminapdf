// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Visual diff of two pages (lp_page_diff), on the public API.
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <vector>

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg);  // sets lp_error_message
}
using leyenda::capi::fail;

struct lp_diff {
    lp_diff_info info{};
    std::vector<lp_diff_region> regions;
    std::vector<uint8_t> mask;
};

namespace {

constexpr int kMaxSide = 8192;

// A page rendered into w x h RGBA pixels, page units scaled by r, its crop box's top left at pixel (sx, sy).
lp_status renderAt(const lp_page* page, const lp_page_box& b, double r, int w, int h, int sx, int sy,
                   lp_cancel* cancel, std::vector<uint32_t>& px) {
    px.assign(size_t(w) * size_t(h), 0xffffffffu);
    lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {r, 0, 0, -r, -b.x0 * r + sx, b.y1 * r + sy};
    std::memcpy(rp.matrix, m, sizeof m);
    rp.cancel = cancel;
    return lp_page_render(page, &rp, &bm);
}

inline int lum(uint32_t c) {  // 0..255
    return int((299 * (c & 0xff) + 587 * (c >> 8 & 0xff) + 114 * (c >> 16 & 0xff) + 500) / 1000);
}

inline bool near(uint32_t a, uint32_t b, int t) {
    if (a == b) return true;
    for (int k = 0; k < 24; k += 8)
        if (std::abs(int(a >> k & 0xff) - int(b >> k & 0xff)) > t) return false;
    return true;
}

// Grey levels averaged over f x f blocks.
std::vector<uint8_t> shrink(const std::vector<uint32_t>& px, int w, int h, int f, int& sw, int& sh) {
    sw = (w + f - 1) / f, sh = (h + f - 1) / f;
    std::vector<uint32_t> sum(size_t(sw) * size_t(sh), 0), n(size_t(sw) * size_t(sh), 0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y / f) * size_t(sw) + size_t(x / f);
            sum[i] += uint32_t(lum(px[size_t(y) * size_t(w) + size_t(x)]));
            ++n[i];
        }
    std::vector<uint8_t> g(sum.size());
    for (size_t i = 0; i < g.size(); ++i) g[i] = uint8_t(sum[i] / n[i]);
    return g;
}

// Sum of grey differences with b moved by (sx, sy); outside b counts as white.
uint64_t cost(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int w, int h, int sx, int sy,
              uint64_t stop) {
    uint64_t s = 0;
    for (int y = 0; y < h; ++y) {
        const int by = y - sy;
        const uint8_t* ra = a.data() + size_t(y) * size_t(w);
        const uint8_t* rb = by >= 0 && by < h ? b.data() + size_t(by) * size_t(w) : nullptr;
        for (int x = 0; x < w; ++x) {
            const int bx = x - sx;
            const int v = rb && bx >= 0 && bx < w ? rb[bx] : 255;
            s += uint64_t(std::abs(int(ra[x]) - v));
        }
        if (s >= stop) return s;
    }
    return s;
}

// The whole-pixel move of b, within +-S each way, that lines it up best with a (the smallest move among equals).
void bestShift(const std::vector<uint32_t>& pa, const std::vector<uint32_t>& pb, int w, int h, int S, int& sx,
               int& sy) {
    sx = sy = 0;
    const int f = std::max(1, (S + 7) / 8);
    auto search = [&](const std::vector<uint8_t>& ga, const std::vector<uint8_t>& gb, int gw, int gh, int cx, int cy,
                      int range, int limit, int& bx, int& by) {
        uint64_t best = cost(ga, gb, gw, gh, cx, cy, std::numeric_limits<uint64_t>::max());
        bx = cx, by = cy;
        for (int ring = 1; ring <= range; ++ring)
            for (int dy = -ring; dy <= ring; ++dy)
                for (int dx = -ring; dx <= ring; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dy)) != ring) continue;
                    const int x = cx + dx, y = cy + dy;
                    if (std::abs(x) > limit || std::abs(y) > limit) continue;
                    const uint64_t c = cost(ga, gb, gw, gh, x, y, best);
                    if (c < best) best = c, bx = x, by = y;
                }
    };
    int gw, gh;
    if (f > 1) {
        const std::vector<uint8_t> ga = shrink(pa, w, h, f, gw, gh), gb = shrink(pb, w, h, f, gw, gh);
        int cx, cy;
        search(ga, gb, gw, gh, 0, 0, S / f, S / f, cx, cy);
        sx = cx * f, sy = cy * f;
    }
    const std::vector<uint8_t> ga = shrink(pa, w, h, 1, gw, gh), gb = shrink(pb, w, h, 1, gw, gh);
    search(ga, gb, gw, gh, sx, sy, f > 1 ? f : S, S, sx, sy);
}

struct Cell {
    int x0 = std::numeric_limits<int>::max(), y0 = std::numeric_limits<int>::max(), x1 = -1, y1 = -1;
    int n[4] = {0, 0, 0, 0};
};

}  // namespace

extern "C" {

void lp_diff_options_init(lp_diff_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 2;
    o->threshold = 32;
    o->antialias = 1;
    o->merge = 6;
    o->min_pixels = 3;
}

void lp_diff_info_init(lp_diff_info* i) {
    if (!i) return;
    std::memset(i, 0, sizeof *i);
    i->size = sizeof *i;
}

void lp_diff_region_init(lp_diff_region* r) {
    if (!r) return;
    std::memset(r, 0, sizeof *r);
    r->size = sizeof *r;
}

lp_status lp_page_diff(const lp_page* a, const lp_page* b, const lp_diff_options* o, lp_diff** out) {
    lp_diff_options def;
    lp_diff_options_init(&def);
    if (!o) o = &def;
    if (out) *out = nullptr;
    if (!a || !b || !out || o->size < sizeof *o) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    if (!(o->resolution > 0) || !std::isfinite(o->resolution)) return fail(LP_ERR_ARGUMENT, "resolution must be > 0");
    if (o->threshold < 1 || o->threshold > 255) return fail(LP_ERR_ARGUMENT, "threshold is 1-255");
    if (!(o->merge >= 0) || !std::isfinite(o->merge)) return fail(LP_ERR_ARGUMENT, "merge must be >= 0");
    if (o->min_pixels < 0) return fail(LP_ERR_ARGUMENT, "min_pixels must be >= 0");
    if (!(o->max_shift >= 0) || !std::isfinite(o->max_shift)) return fail(LP_ERR_ARGUMENT, "max_shift must be >= 0");
    lp_page_box ba, bb;
    lp_page_box_init(&ba);
    lp_page_box_init(&bb);
    if (lp_page_get_box(a, &ba) != LP_OK || lp_page_get_box(b, &bb) != LP_OK) return LP_ERR_ARGUMENT;
    const double pw = std::max(ba.x1 - ba.x0, bb.x1 - bb.x0), ph = std::max(ba.y1 - ba.y0, bb.y1 - bb.y0);
    try {
        auto d = std::make_unique<lp_diff>();
        lp_diff_info& info = d->info;
        info.size = sizeof info;
        info.x0 = ba.x0, info.y1 = ba.y1;
        if (!(pw > 0 && ph > 0)) {
            *out = d.release();
            return LP_OK;
        }
        const double r = std::min(o->resolution, kMaxSide / std::max(pw, ph));
        const int w = std::max(1, int(std::ceil(pw * r - 1e-9))), h = std::max(1, int(std::ceil(ph * r - 1e-9)));
        info.width = w, info.height = h, info.resolution = r;
        std::vector<uint32_t> pa, pb;
        if (lp_status s = renderAt(a, ba, r, w, h, 0, 0, o->cancel, pa); s != LP_OK) return s;
        if (lp_status s = renderAt(b, bb, r, w, h, 0, 0, o->cancel, pb); s != LP_OK) return s;
        const int S = std::min(int(o->max_shift * r), std::max(w, h) / 4);
        if (S > 0) {
            int sx, sy;
            bestShift(pa, pb, w, h, S, sx, sy);
            if (sx || sy) {
                if (lp_status s = renderAt(b, bb, r, w, h, sx, sy, o->cancel, pb); s != LP_OK) return s;
                info.dx = sx / r, info.dy = -sy / r;
            }
        }
        // pixels
        const int t = o->threshold;
        std::vector<uint8_t>& mask = d->mask;
        mask.assign(size_t(w) * size_t(h), LP_DIFF_SAME);
        // within the range of the other page's pixels around it, per channel
        auto withinAround = [&](uint32_t c, const std::vector<uint32_t>& other, int x, int y) {
            int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
            for (int yy = std::max(0, y - 1); yy <= std::min(h - 1, y + 1); ++yy)
                for (int xx = std::max(0, x - 1); xx <= std::min(w - 1, x + 1); ++xx) {
                    const uint32_t v = other[size_t(yy) * size_t(w) + size_t(xx)];
                    for (int k = 0; k < 3; ++k) {
                        const int ch = int(v >> (8 * k) & 0xff);
                        lo[k] = std::min(lo[k], ch), hi[k] = std::max(hi[k], ch);
                    }
                }
            for (int k = 0; k < 3; ++k) {
                const int ch = int(c >> (8 * k) & 0xff);
                if (ch < lo[k] - t || ch > hi[k] + t) return false;
            }
            return true;
        };
        // the same ink around it: the 3 x 3 means within the threshold
        auto sameAround = [&](int x, int y) {
            int sa[3] = {0, 0, 0}, sb[3] = {0, 0, 0}, n = 0;
            for (int yy = std::max(0, y - 1); yy <= std::min(h - 1, y + 1); ++yy)
                for (int xx = std::max(0, x - 1); xx <= std::min(w - 1, x + 1); ++xx, ++n) {
                    const size_t j = size_t(yy) * size_t(w) + size_t(xx);
                    for (int k = 0; k < 3; ++k) sa[k] += int(pa[j] >> (8 * k) & 0xff), sb[k] += int(pb[j] >> (8 * k) & 0xff);
                }
            for (int k = 0; k < 3; ++k)
                if (std::abs(sa[k] - sb[k]) > t * n) return false;
            return true;
        };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = size_t(y) * size_t(w) + size_t(x);
                const uint32_t ca = pa[i], cb = pb[i];
                if (near(ca, cb, t)) continue;
                if (o->antialias && ((withinAround(ca, pb, x, y) && withinAround(cb, pa, x, y)) || sameAround(x, y))) continue;
                const int la = lum(ca), lb = lum(cb);
                mask[i] = uint8_t(la < lb - t ? LP_DIFF_REMOVED : lb < la - t ? LP_DIFF_ADDED : LP_DIFF_CHANGED);
            }
        // regions: cells about 'merge' wide, joined when they touch
        const int c = std::max(1, int(std::lround(o->merge * r)));
        const int gw = (w + c - 1) / c, gh = (h + c - 1) / c;
        std::vector<Cell> cells(size_t(gw) * size_t(gh));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const uint8_t k = mask[size_t(y) * size_t(w) + size_t(x)];
                if (k == LP_DIFF_SAME) continue;
                Cell& e = cells[size_t(y / c) * size_t(gw) + size_t(x / c)];
                e.x0 = std::min(e.x0, x), e.y0 = std::min(e.y0, y), e.x1 = std::max(e.x1, x), e.y1 = std::max(e.y1, y);
                ++e.n[k];
            }
        std::vector<int> label(cells.size(), -1), stack;
        for (size_t start = 0; start < cells.size(); ++start) {
            if (cells[start].x1 < 0 || label[start] >= 0) continue;
            Cell sum;
            std::vector<size_t> members;
            stack.assign(1, int(start));
            label[start] = 1;
            while (!stack.empty()) {
                const size_t i = size_t(stack.back());
                stack.pop_back();
                members.push_back(i);
                const Cell& e = cells[i];
                sum.x0 = std::min(sum.x0, e.x0), sum.y0 = std::min(sum.y0, e.y0);
                sum.x1 = std::max(sum.x1, e.x1), sum.y1 = std::max(sum.y1, e.y1);
                for (int k = 1; k < 4; ++k) sum.n[k] += e.n[k];
                const int gx = int(i % size_t(gw)), gy = int(i / size_t(gw));
                for (int ny = std::max(0, gy - 1); ny <= std::min(gh - 1, gy + 1); ++ny)
                    for (int nx = std::max(0, gx - 1); nx <= std::min(gw - 1, gx + 1); ++nx) {
                        const size_t j = size_t(ny) * size_t(gw) + size_t(nx);
                        if (cells[j].x1 >= 0 && label[j] < 0) label[j] = 1, stack.push_back(int(j));
                    }
            }
            const int total = sum.n[1] + sum.n[2] + sum.n[3];
            if (total < o->min_pixels) {
                for (size_t i : members) {  // a speck: left out of the mask too
                    const Cell& e = cells[i];
                    for (int y = e.y0; y <= e.y1; ++y)
                        std::memset(mask.data() + size_t(y) * size_t(w) + size_t(e.x0), LP_DIFF_SAME, size_t(e.x1 - e.x0 + 1));
                }
                continue;
            }
            lp_diff_region reg;
            lp_diff_region_init(&reg);
            reg.x0 = ba.x0 + sum.x0 / r, reg.x1 = ba.x0 + (sum.x1 + 1) / r;
            reg.y1 = ba.y1 - sum.y0 / r, reg.y0 = ba.y1 - (sum.y1 + 1) / r;
            reg.pixels = total;
            reg.kind = int64_t(sum.n[LP_DIFF_REMOVED]) * 10 >= int64_t(total) * 9 ? LP_DIFF_REMOVED
                       : int64_t(sum.n[LP_DIFF_ADDED]) * 10 >= int64_t(total) * 9 ? LP_DIFF_ADDED
                                                                                   : LP_DIFF_CHANGED;
            d->regions.push_back(reg);
            info.pixels += total;
        }
        std::stable_sort(d->regions.begin(), d->regions.end(),
                         [](const lp_diff_region& x, const lp_diff_region& y) { return x.pixels > y.pixels; });
        info.regions = int(d->regions.size());
        *out = d.release();
        return LP_OK;
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    } catch (...) {
        return fail(LP_ERR_FORMAT, "internal error");
    }
}

void lp_diff_close(lp_diff* d) { delete d; }

lp_status lp_diff_get_info(const lp_diff* d, lp_diff_info* out) {
    if (!d || !out || out->size < sizeof *out) return fail(LP_ERR_ARGUMENT, "null argument or info size too small");
    const uint32_t size = out->size;
    *out = d->info;
    out->size = size;
    return LP_OK;
}

int lp_diff_count(const lp_diff* d) { return d ? int(d->regions.size()) : 0; }

lp_status lp_diff_get(const lp_diff* d, int index, lp_diff_region* out) {
    if (!d || !out || out->size < sizeof *out) return fail(LP_ERR_ARGUMENT, "null argument or region size too small");
    if (index < 0 || size_t(index) >= d->regions.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const uint32_t size = out->size;
    *out = d->regions[size_t(index)];
    out->size = size;
    return LP_OK;
}

lp_status lp_diff_mask(const lp_diff* d, uint8_t* out, size_t stride) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    const int w = d->info.width, h = d->info.height;
    if (stride < size_t(w)) return fail(LP_ERR_ARGUMENT, "stride smaller than the width");
    for (int y = 0; y < h; ++y) std::memcpy(out + size_t(y) * stride, d->mask.data() + size_t(y) * size_t(w), size_t(w));
    return LP_OK;
}

}  // extern "C"
