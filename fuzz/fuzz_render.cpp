// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Rendering fuzzing: interpreter, fonts, images, colour, display-list compaction and the rasterizer.
// The first byte selects the mode: even = the input is a whole PDF file (first pages rendered);
// odd = the rest is a content stream, wrapped in a page whose resources reference later bytes of the input
// as an image, a font program and a form.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "color/color.h"
#include "content/interpreter.h"
#include "nav/structure.h"
#include "scan/clean.h"
#include "scan/textlines.h"
#include "text/chunk.h"
#include "text/layout.h"
#include "text/text.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "raster/looks.h"
#include "raster/raster.h"
#include "syntax/document.h"

#ifndef LEYENDA_FUZZ_FONT_DIR
#define LEYENDA_FUZZ_FONT_DIR "fonts"
#endif

using namespace leyenda;

namespace {

std::string obj(const std::string& body) { return body; }

std::string streamObj(const std::string& dict, const std::string& data) {
    return "<< " + dict + " /Length " + std::to_string(data.size()) + " >>\nstream\n" + data + "\nendstream";
}

// A page around 'content'; 'extra' is fed as an image XObject, an embedded TrueType font and a form.
std::string wrap(const std::string& content, const std::string& extra) {
    std::vector<std::string> o = {
        obj("<< /Type /Catalog /Pages 2 0 R >>"),
        obj("<< /Type /Pages /Kids [3 0 R] /Count 1 >>"),
        obj("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R /Resources << "
            "/XObject << /Im0 5 0 R /Fm0 7 0 R >> /Font << /F0 6 0 R /F1 << /Type /Font /Subtype /Type1 "
            "/BaseFont /Times-Bold >> >> /ExtGState << /G0 << /ca 0.5 /BM /Multiply >> >> "
            "/ColorSpace << /C0 [/Indexed /DeviceRGB 1 <FF000000FF00>] >> "
            "/Shading << /S0 << /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 200 0] "
            "/Function << /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >> >> >> >>"),
        streamObj("", content),
        streamObj("/Type /XObject /Subtype /Image /Width 16 /Height 16 /ColorSpace /DeviceRGB /BitsPerComponent 8 "
                  "/Filter /DCTDecode", extra),
        obj("<< /Type /Font /Subtype /TrueType /BaseFont /Fuzz /FirstChar 32 /LastChar 126 "
            "/FontDescriptor << /Type /FontDescriptor /FontName /Fuzz /Flags 32 /FontFile2 8 0 R >> >>"),
        streamObj("/Type /XObject /Subtype /Form /BBox [0 0 50 50]", content.substr(0, 512)),
        streamObj("", extra),
    };
    std::string out = "%PDF-1.7\n";
    std::vector<size_t> offs;
    for (size_t i = 0; i < o.size(); ++i) {
        offs.push_back(out.size());
        out += std::to_string(i + 1) + " 0 obj\n" + o[i] + "\nendobj\n";
    }
    const size_t xref = out.size();
    out += "xref\n0 " + std::to_string(o.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : offs) {
        char line[24];
        snprintf(line, sizeof line, "%010zu 00000 n \n", off);
        out += line;
    }
    out += "trailer\n<< /Size " + std::to_string(o.size() + 1) + " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) +
           "\n%%EOF\n";
    return out;
}

void renderPages(Document& doc, size_t maxPages, int width) {
    const std::vector<LayoutTags> tags = layoutTags(readStructure(doc), std::min(doc.pageCount(), maxPages));
    FontStore fonts(LEYENDA_FUZZ_FONT_DIR);
    ColorStore color(doc);
    ImageStore images;
    images.color = &color;
    InterpOptions io;
    io.fonts = &fonts;
    io.images = &images;
    io.color = &color;
    const size_t n = std::min(doc.pageCount(), maxPages);
    for (size_t i = 0; i < n; ++i) {
        const Page pg = doc.page(i);
        PageDL pd;
        io.compact = (i & 1) == 0;  // even pages: compacted while interpreting, in small batches
        io.compactBatchPts = 64;
        TextSink sink;
        io.text = &sink;
        interpretPage(doc, pg, pd, io);
        {   // the page text, a hit, a selection and a search over it
            TextPage tp(sink);
            std::vector<Quad> q;
            tp.selection(0, tp.chars().size(), q);
            tp.selection(tp.chars().size() / 3, tp.chars().size() / 3, q);
            (void)tp.hit(10, 10, 5);
            size_t f, k;
            (void)tp.search(U"e a", SearchOptions{}, 0, f, k);
            SearchOptions whole;
            whole.wholeWord = true;
            (void)tp.search(U"abc", whole, tp.chars().size() / 4, f, k);  // letter-spaced words too
            (void)tp.utf8(0, 64);
            size_t at = 0, len = 0;
            (void)tp.snippet(tp.chars().size() / 2, 3, 20, at, len);
            Layout lay(tp, pd.box, pg.rotate, i < tags.size() ? &tags[i] : nullptr);  // blocks, Markdown, JSON
            (void)lay.markdown(true);
            (void)lay.json(int(i));
            for (const LayoutBlock& b : lay.blocks()) (void)lay.text(b.first, b.count);
            for (int ti = 0; ti < lay.tableCount(); ++ti) (void)lay.table(ti, (ti & 1) != 0);
            Chunker::Options co;
            co.sections = (i & 1) != 0;
            co.maxChars = 32;
            co.markdown = i == 0;
            Chunker ch(co, [](const Chunk&) { return true; });
            ch.page(int(i), lay);
            ch.finish();
            (void)pd.mcidAt(uint32_t(i));
        }
        compactDL(pd);
        Viewport vp = fitViewport(pd, pg.rotate, width, i == 1 ? 8.0 : 0.0);
        if (vp.w <= 0 || vp.h <= 0 || size_t(vp.w) * size_t(vp.h) > (1u << 20)) continue;
        std::vector<uint32_t> px(size_t(vp.w) * vp.h, 0xffffffffu);
        PageIndex ix;
        buildIndex(pd, ix);
        RasterOptions ro;
        ro.threads = 1;
        ro.thinFull = (i & 1) == 0;
        rasterize(pd, vp, px.data(), ro, nullptr, &ix);
        {   // fast glyphs, twice: drawn into a small cache, then from it
            GlyphCache cache(64 * 1024);
            RasterOptions rf = ro;
            rf.glyphPhase = GlyphPhase::kQuarter;
            rf.glyphCache = &cache;
            std::vector<uint32_t> fx(px.size(), 0xffffffffu);
            rasterize(pd, vp, fx.data(), rf, nullptr, &ix);
            rf.bandH = 8;
            rasterize(pd, vp, fx.data(), rf, nullptr, &ix);
        }
        {   // the text lines and skew of the page as drawn, as for a scan
            std::vector<uint8_t> grey(px.size());
            for (size_t k = 0; k < px.size(); ++k)
                grey[k] = uint8_t(((px[k] & 0xff) * 77 + (px[k] >> 8 & 0xff) * 150 + (px[k] >> 16 & 0xff) * 29) >> 8);
            scan::TextLines tl;
            scan::findTextLines(grey.data(), vp.w, vp.h, size_t(vp.w), tl);
            (void)scan::skewOf(grey.data(), vp.w, vp.h, size_t(vp.w));
        }
        if (i == 0) {  // the same page in night mode with darker text, then levels and dither
            ColorLook look;
            look.night = true;
            look.paper = 0xf0e0c0;
            look.textDarken = 0.5f;
            const Recolor rc = recolor(pd, look);
            ro.recolor = &rc;
            rasterize(pd, vp, px.data(), ro, nullptr, &ix);
            PanelLook panel;
            const size_t k = pd.paints.size() + pd.shadings.size();
            panel.colorPanel = (k & 1) != 0;
            panel.levels = (k & 2) ? 4 : 0;
            panel.diffusion = (k & 4) != 0;
            panel.contrast = 0.5f;
            panel.originX = 3;
            applyPanel(px.data(), vp.w, vp.h, vp.w, panel);
        }
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2 || size > (1u << 20)) return 0;
    std::string err;
    if ((data[0] & 1) == 0) {
        auto doc = Document::openMemory(data + 1, size - 1, err);
        if (doc) renderPages(*doc, 3, 160);
        return 0;
    }
    // Content stream up to the first 0xFF 0x00 pair; the remainder is the auxiliary data.
    const char* p = reinterpret_cast<const char*>(data + 1);
    std::string body(p, size - 1);
    std::string extra;
    if (size_t cut = body.find(std::string("\xFF\x00", 2)); cut != std::string::npos) {
        extra = body.substr(cut + 2);
        body.resize(cut);
    }
    const std::string pdf = wrap(body, extra);
    auto doc = Document::openMemory(reinterpret_cast<const uint8_t*>(pdf.data()), pdf.size(), err);
    if (doc) renderPages(*doc, 1, 200);
    return 0;
}
