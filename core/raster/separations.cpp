// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "raster/separations.h"

#include <algorithm>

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
    for (int p = 0; p < planes; ++p) {
        out.colors.push_back(ColorStore::plane(doc, *plain, out.spots, p));
        auto is = std::make_unique<ImageStore>();
        is->color = out.colors.back().get();
        out.images.push_back(std::move(is));
        InterpOptions io = base;
        io.color = out.colors.back().get();
        io.images = out.images.back().get();
        io.plainImages = base.images;
        io.text = nullptr;
        if (!interpretPage(doc, page, out.planes[size_t(p)], io)) return false;
        buildIndex(out.planes[size_t(p)], out.index[size_t(p)]);
    }
    if (own) out.colors.push_back(std::move(own));  // kept alive: the planes' soft masks convert through it
    return true;
}

void drawSeparations(const Separations& s, const CmykGrid& toRGB, const Viewport& vp, uint32_t* pixels,
                     const RasterOptions& opt, RasterStats* st) {
    const int w = vp.w, h = vp.h;
    if (w <= 0 || h <= 0) return;
    const size_t n = size_t(w) * size_t(h);
    const size_t planes = s.planes.size();
    std::vector<uint8_t> ink(planes * n);
    std::vector<uint32_t> buf(n);
    RasterOptions ro = opt;
    ro.stride = w;
    ro.recolor = nullptr;
    for (size_t p = 0; p < planes; ++p) {
        std::fill(buf.begin(), buf.end(), 0xffffffffu);  // no ink
        RasterStats ps;
        rasterize(s.planes[p], vp, buf.data(), ro, &ps, &s.index[p]);
        if (st) {
            st->dropped |= ps.dropped;
            st->problems |= ps.problems;
            st->pathsDrawn += ps.pathsDrawn;
            st->glyphsDrawn += ps.glyphsDrawn;
            st->imagesDrawn += ps.imagesDrawn;
        }
        if (ps.cancelled) {
            if (st) st->cancelled = true;
            return;
        }
        uint8_t* to = ink.data() + p * n;
        for (size_t i = 0; i < n; ++i) to[i] = uint8_t(255 - (buf[i] & 0xff));
    }
    const int stride = opt.stride > 0 ? opt.stride : w;
    for (int y = 0; y < h; ++y) {
        uint32_t* row = pixels + size_t(y) * size_t(stride);
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * size_t(w) + size_t(x);
            uint32_t c[4];
            for (int k = 0; k < 4; ++k) c[k] = ink[size_t(k) * n + i];
            for (size_t sp = 4; sp < planes; ++sp) {
                const uint32_t t = ink[sp * n + i];
                if (!t) continue;
                const uint8_t* e = s.spotCmyk[sp - 4].data() + size_t(t) * 4;
                for (int k = 0; k < 4; ++k) c[k] = 255 - ((255 - c[k]) * (255 - e[k]) + 127) / 255;  // inks add up
            }
            const uint32_t rgb = toRGB.toRGBA(c[0], c[1], c[2], c[3]);
            const uint32_t bg = row[x];
            uint32_t o = 0xff000000u;
            for (int k = 0; k < 24; k += 8)
                o |= (((rgb >> k & 0xff) * (bg >> k & 0xff) + 127) / 255) << k;
            row[x] = o;
        }
    }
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
