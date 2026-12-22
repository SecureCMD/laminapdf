// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Whole-file fuzzing of the syntax layer: cross-reference loading and repair, decryption, every object,
// every stream's filter chain, the page tree and navigation (outline, links, page labels, metadata), annotations, attachments, form fields, layers and the structure tree.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "function/function.h"
#include "nav/annots.h"
#include "nav/forms.h"
#include "nav/signatures.h"
#include "nav/layers.h"
#include "nav/nav.h"
#include "nav/structure.h"
#include "syntax/document.h"

using namespace leyenda;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::string err;
    auto doc = Document::openMemory(data, size, err);
    if (!doc) doc = Document::openMemory(data, size, err, "user");  // exercise password paths too
    if (!doc) return 0;
    std::vector<uint8_t> out;
    const size_t n = std::min<size_t>(doc->objectCount(), 4096);
    for (uint32_t i = 1; i < n; ++i) {
        Obj o = doc->resolveRef({i, 0});
        if (o.t == ObjType::Strm) {
            doc->decode(o.s, out);
            if (o.s->dict->get("FunctionType")) PdfFunction::parse(*doc, o);
        } else if (o.t == ObjType::Dct && o.d->get("FunctionType")) {
            if (auto f = PdfFunction::parse(*doc, o)) {
                float in[16] = {0.5f}, res[64];
                if (f->nIn <= 16 && f->nOut <= 64) f->eval(in, res);
            }
        }
    }
    readOutline(*doc);
    PageLabels labels(*doc);
    const size_t pages = std::min<size_t>(doc->pageCount(), 64);
    for (size_t i = 0; i < pages; ++i) {
        readLinks(*doc, doc->page(i).dict);
        for (const AnnotInfo& a : readAnnots(*doc, doc->page(i).dict))
            if (a.hasFile) readEmbeddedFile(*doc, a.file, out);
        labels.label(int(i));
    }
    infoString(*doc, "Title");
    xmpMetadata(*doc);
    for (const EmbeddedFile& f : readAttachments(*doc)) readEmbeddedFile(*doc, f, out);
    readForm(*doc);
    readSignatures(*doc);
    if (!doc->repaired()) {  // earlier revisions, opened as a reader would
        const auto& revs = doc->revisions();
        for (size_t i = 0; i + 1 < revs.size() && i < 4; ++i)
            if (auto at = Document::openMemory(data, size_t(revs[i].end), err))
                if (at->pageCount() > 0) readAnnots(*at, at->page(0).dict);
    }
    Layers layers(*doc);
    std::vector<uint8_t> state = layers.defaults();
    for (int i = 0; i < int(layers.configs().size()) && i < 8; ++i) layers.apply(i, state);
    for (int i = 0; i < int(layers.layers().size()) && i < 64; ++i) layers.set(i, true, state);
    Dest d;
    findDest(*doc, "a", d);
    readStructure(*doc);
    return 0;
}
