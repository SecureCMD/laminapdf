// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "raster/separations.h"
#include "cpu/thread_limit.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "cpu/fork_join.h"

namespace leyenda {

bool buildSeparations(Document& doc, const Page& page, const PageDL& pd, const InterpOptions& base, Separations& out) {
    auto spots = std::make_shared<std::vector<std::string>>();
    for (const PageDL::Spot& sp : pd.spots) {
        spots->push_back(sp.name);
        out.spotCmyk.push_back(sp.cmyk);
    }
    out.spots = spots;
    ColorStore* plain = base.color;
    std::unique_ptr<ColorStore> own;
    if (!plain) {
        own = std::make_unique<ColorStore>(doc);
        plain = own.get();
    }
    const int planes = int(std::min<size_t>(4 + spots->size(), ColorStore::kMaxPlanes));
    out.planes.resize(size_t(planes));
    out.index.resize(size_t(planes));
    // Planes differ in what they knock out only when overprint is simulated.
    out.cmyOnce = !base.overprint;
    // Drawn only to blend in the page's CMYK space: that space's inks, converted by its profile.
    if (!base.overprint) out.toRGB = pd.cmykBlendGrid;
    std::vector<int> todo;
    for (int p = 0; p < planes; ++p)
        if (!(out.cmyOnce && (p == 1 || p == 2))) todo.push_back(p);
    // The planes draw the same images: JPX samples are decoded once for all of them.
    const auto share = ImageStore::makeJpxShare(int(todo.size()));
    for (int p = 0; p < planes; ++p) {
        out.colors.push_back(ColorStore::plane(doc, *plain, out.spots, p, out.toRGB, pd.cmykBlendKey));
        auto is = std::make_unique<ImageStore>();
        is->color = out.colors.back().get();
        is->jpxShare = share;
        out.images.push_back(std::move(is));
    }
    // Each plane is interpreted on its own (its own colour and image stores; fonts, the document and the page's
    // images are shared as between pages), so the planes are interpreted at once.
    std::vector<char> ok(todo.size(), 0);
    auto one = [&](size_t i) {
        const int p = todo[i];
        InterpOptions io = base;
        io.color = out.colors[size_t(p)].get();
        io.images = out.images[size_t(p)].get();
        io.plainImages = base.images;
        io.text = nullptr;
        if (!interpretPage(doc, page, out.planes[size_t(p)], io)) return;
        buildIndex(out.planes[size_t(p)], out.index[size_t(p)]);
        ok[i] = 1;
    };
    {
        std::atomic<size_t> next{0};
        auto worker = [&, limit = ThreadLimit::current()] {
            const ThreadLimit keep(limit);
            for (size_t i; (i = next.fetch_add(1)) < todo.size();) one(i);
        };
        const size_t nt = std::min<size_t>(todo.size(), size_t(ThreadLimit::threads(1024)));
        std::vector<std::thread> ts;
        for (size_t t = 1; t < nt; ++t) ts.emplace_back(worker);
        worker();
        for (auto& t : ts) t.join();
    }
    for (char k : ok)
        if (!k) return false;
    if (own) out.colors.push_back(std::move(own));  // kept alive: the planes' soft masks convert through it
    return true;
}

void drawSeparations(const Separations& s, const CmykGrid& toRGB, const Viewport& vp, uint32_t* pixels,
                     const RasterOptions& opt, RasterStats* st) {
    const int w = vp.w, h = vp.h;
    if (w <= 0 || h <= 0) return;
    const size_t n = size_t(w) * size_t(h);
    const size_t planes = s.planes.size();
    // Splits [0, count) across threads, in pieces of at least 'grain'.
    auto parallel = [&](size_t count, size_t grain, auto&& fn) {
        const int nt = int(std::clamp<size_t>(std::min<size_t>(size_t(std::max(1, opt.threads)), count / grain), 1, 64));
        const size_t piece = (count + size_t(nt) - 1) / size_t(nt);
        forkJoin(nt, [&](int t) {
            const size_t a = size_t(t) * piece, b = std::min(count, a + piece);
            if (a < b) fn(a, b);
        });
    };
    // Every byte is written before it is read: no initial fill. When cyan, magenta and yellow are drawn together,
    // the four process inks are read from the rasters themselves (that pass and black's); only spots are copied
    // out, and they are drawn first, while the shared buffer is free.
    const bool fused = s.cmyOnce && planes >= 4;
    const size_t copied = fused ? planes - 4 : planes;
    std::unique_ptr<uint8_t[]> ink(copied ? new uint8_t[copied * n] : nullptr);
    std::unique_ptr<uint32_t[]> buf(new uint32_t[n]);
    std::unique_ptr<uint32_t[]> black(fused ? new uint32_t[n] : nullptr);
    RasterOptions ro = opt;
    ro.stride = w;
    ro.recolor = nullptr;
    ro.background = 0xffffffffu;  // no ink: each plane's bands paint it as they draw
    // The page's backdrop: with RasterOptions::background, that colour (the pixels are not read, and every one is
    // written); else the pixels as they are.
    const bool painted = (opt.background >> 24) != 0;
    const int stride = opt.stride > 0 ? opt.stride : w;
    auto backdrop = [&] {  // cancelled: the backdrop alone, as a cancelled raster leaves it
        if (painted)
            for (int y = 0; y < h; ++y) std::fill_n(pixels + size_t(y) * size_t(stride), w, opt.background);
    };
    std::vector<size_t> order;
    for (size_t p = fused ? 4 : 0; p < planes; ++p) order.push_back(p);
    if (fused)
        for (size_t p = 0; p < 4; ++p) order.push_back(p);
    for (size_t p : order) {
        uint32_t* const b = fused && p == 3 ? black.get() : buf.get();
        RasterStats ps;
        if (!(s.cmyOnce && (p == 1 || p == 2)))  // else: the inks drawn with plane 0, still in buf
            rasterize(s.planes[p], vp, b, ro, &ps, &s.index[p]);
        if (st) {
            st->dropped |= ps.dropped;
            st->problems |= ps.problems;
            st->pathsDrawn += ps.pathsDrawn;
            st->glyphsDrawn += ps.glyphsDrawn;
            st->imagesDrawn += ps.imagesDrawn;
        }
        if (ps.cancelled) {
            if (st) st->cancelled = true;
            backdrop();
            return;
        }
        if (fused && p < 4) continue;  // read in place below
        uint8_t* const to = ink.get() + (fused ? p - 4 : p) * n;
        const int shift = p < 3 ? int(8 * p) : 0;  // cyan, magenta and yellow are drawn together, as RGB
        parallel(n, 1 << 18, [to, b, shift](size_t i0, size_t i1) {
            for (size_t i = i0; i < i1; ++i) to[i] = uint8_t(255 - (b[i] >> shift & 0xff));
        });
    }
    const uint32_t* const cmy = buf.get();
    const uint32_t* const kb = black.get();
    const size_t spot0 = fused ? 0 : 4;  // first spot's copy
    // Inks to the page colour, rows split across threads; runs of one ink combination (most of a page) convert
    // once.
    auto rows = [&](int y0, int y1) {
        uint32_t lastKey = 0, lastRgb = toRGB.toRGBA(0, 0, 0, 0);
        // On a painted backdrop the pixel depends on the inks alone: worked out once for each run of them.
        uint32_t lastOut = 0;
        bool outKnown = false;
        // With only the process inks, read in place, the same two words make the same pixel.
        const bool raw = painted && fused && planes == 4;
        uint32_t lastV = 0, lastK = 0;
        for (int y = y0; y < y1; ++y) {
            uint32_t* row = pixels + size_t(y) * size_t(stride);
            for (int x = 0; x < w; ++x) {
                const size_t i = size_t(y) * size_t(w) + size_t(x);
                if (raw) {
                    const uint32_t v = cmy[i], kv = kb[i];
                    if (outKnown && v == lastV && kv == lastK) {
                        row[x] = lastOut;
                        continue;
                    }
                    lastV = v, lastK = kv;
                }
                uint32_t c[4];
                if (fused) {
                    const uint32_t v = cmy[i];
                    for (int k = 0; k < 3; ++k) c[k] = 255 - (v >> (8 * k) & 0xff);
                    c[3] = 255 - (kb[i] & 0xff);
                } else {
                    for (int k = 0; k < 4; ++k) c[k] = ink[size_t(k) * n + i];
                }
                for (size_t sp = 4; sp < planes; ++sp) {
                    const uint32_t t = ink[(sp - 4 + spot0) * n + i];
                    if (!t) continue;
                    const uint8_t* e = s.spotCmyk[sp - 4].data() + size_t(t) * 4;
                    for (int k = 0; k < 4; ++k) c[k] = 255 - ((255 - c[k]) * (255 - e[k]) + 127) / 255;  // inks add up
                }
                const uint32_t key = c[0] | c[1] << 8 | c[2] << 16 | c[3] << 24;
                if (key != lastKey) {
                    lastKey = key;
                    lastRgb = toRGB.toRGBA(c[0], c[1], c[2], c[3]);
                    outKnown = false;
                }
                if (painted && outKnown) {
                    row[x] = lastOut;
                    continue;
                }
                const uint32_t rgb = lastRgb, bg = painted ? opt.background : row[x];
                uint32_t o = bg | 0xff000000u;  // no ink: the page as it is
                if ((rgb & 0xffffffu) != 0xffffffu) {
                    o = 0xff000000u;
                    for (int k = 0; k < 24; k += 8)
                        o |= (((rgb >> k & 0xff) * (bg >> k & 0xff) + 127) / 255) << k;
                }
                row[x] = o;
                lastOut = o;
                outKnown = true;
            }
        }
    };
    parallel(size_t(h), std::max<size_t>(1, (1u << 18) / size_t(w)), [&](size_t y0, size_t y1) { rows(int(y0), int(y1)); });
}

bool isPdfX(Document& doc) {
    const Dict* cat = doc.catalog();
    const Obj* oi = cat ? cat->get("OutputIntents") : nullptr;
    const Obj a = oi ? doc.resolve(*oi) : Obj();
    if (a.t != ObjType::Arr) return false;
    for (size_t i = 0; i < a.a->v.size() && i < 64; ++i)
        if (const Dict* d = doc.dictOf(a.a->v[i]))
            if (const Obj* sub = d->get("S"))
                if (doc.resolve(*sub).isName("GTS_PDFX")) return true;
    return false;
}

}  // namespace leyenda
