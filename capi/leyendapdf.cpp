// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The C API over the engine. No exception crosses it: every entry point catches and maps to lp_status.
#include "leyendapdf/leyendapdf.h"

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <ctime>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "disk_cache.h"
#include "internal.h"
#include "color/color.h"
#include "content/interpreter.h"
#include "cpu/per_thread.h"
#include "cpu/thread_limit.h"
#include "displaylist/display_list.h"
#include "font/font.h"
#include "image/image.h"
#include "io/byte_source.h"
#include "nav/annots.h"
#include "nav/fonts.h"
#include "nav/forms.h"
#include "nav/ink.h"
#include "nav/fieldap.h"
#include "syntax/rewrite.h"
#include "nav/markup.h"
#include "nav/xml.h"
#include "scan/clean.h"
#include "scan/crop.h"
#include "nav/signatures.h"
#include "nav/layers.h"
#include "nav/structure.h"
#include "nav/nav.h"
#include "nav/shapes.h"
#include "nav/snap.h"
#include "raster/separations.h"
#include "nav/measure.h"
#include "nav/pages.h"
#include "display_profile.h"
#include "raster/raster.h"
#include "raster/looks.h"
#include "sign/cms.h"
#include "sign/der.h"
#include "sign/x509.h"
#include "sign/appearance.h"
#include "sign/certinfo.h"
#include "sign/ocsp.h"
#include "sign/tsp.h"
#include "font/subset.h"
#include "syntax/crypto.h"
#include "syntax/document.h"
#include "syntax/lexer.h"
#include "syntax/progress.h"
#include "syntax/writer.h"
#include "text/chunk.h"
#include "text/layout.h"
#include "text/text.h"

using namespace leyenda;

namespace {

// The last error message of the calling thread.
std::string& lastError() { return perThread<std::string>([] {}); }

lp_status fail(lp_status s, const char* msg) {
    lastError() = msg;
    return s;
}

}  // namespace

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg) { return ::fail(s, msg); }
}  // namespace leyenda::capi

namespace {

#define LP_GUARD_BEGIN try {
// Functions that read beyond one page wait for the whole file of a document opened from a loader.
#define LP_REQUIRE_WHOLE(d)                                                    \
    if (!(d)->doc->requireComplete()) return fail(LP_ERR_PENDING, "the document has not been fully received")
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
    std::string fontsId;  // the substitute fonts as found at creation: names, sizes and times
    bool systemFonts = false;  // lp_context_options.system_fonts
    size_t budget = 0;
    std::mutex mu;
    std::vector<lp_document*> docs;  // open documents, for lp_context_trim
    std::unique_ptr<leyenda::capi::DiskCache> disk;
    leyenda::GlyphCache glyphs;  // drawn glyphs, shared by every render of the context
};

namespace {

// What a file was when it was opened, to tell later whether it changed.
struct FileStamp {
    enum { None, Path, Descriptor } kind = None;
    std::string path;
    int fd = -1;  // a duplicate, kept for the document's life
    uint64_t size = 0, dev = 0, ino = 0;
    int64_t mtime = 0;
};

#ifndef _WIN32
int64_t mtimeOf(const struct stat& st) {
#ifdef __APPLE__
    return int64_t(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
    return int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
}
#endif

// Fills size, mtime and identity from the file now; returns LP_FILE_MISSING, LP_FILE_UNKNOWN or
// LP_FILE_UNCHANGED (read).
int readStamp(const FileStamp& f, FileStamp& now) {
#ifdef _WIN32
    if (f.kind != FileStamp::Path) return LP_FILE_UNKNOWN;
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(std::u8string(reinterpret_cast<const char8_t*>(f.path.data()), f.path.size()));
    if (!fs::exists(p, ec)) return ec ? LP_FILE_UNKNOWN : LP_FILE_MISSING;
    now.size = fs::file_size(p, ec);
    if (ec) return LP_FILE_UNKNOWN;
    now.mtime = int64_t(fs::last_write_time(p, ec).time_since_epoch().count());
    if (ec) return LP_FILE_UNKNOWN;
    return LP_FILE_UNCHANGED;
#else
    struct stat st;
    if (f.kind == FileStamp::Path) {
        if (stat(f.path.c_str(), &st) != 0)
            return errno == ENOENT || errno == ENOTDIR ? LP_FILE_MISSING : LP_FILE_UNKNOWN;
    } else if (f.kind == FileStamp::Descriptor) {
        if (fstat(f.fd, &st) != 0) return LP_FILE_UNKNOWN;
        if (st.st_nlink == 0) return LP_FILE_MISSING;
    } else {
        return LP_FILE_UNKNOWN;
    }
    now.size = uint64_t(st.st_size);
    now.mtime = mtimeOf(st);
    now.dev = uint64_t(st.st_dev);
    now.ino = uint64_t(st.st_ino);
    return LP_FILE_UNCHANGED;
#endif
}

}  // namespace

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
    // Page labels and the structure tree's tags per page, built on first use and again after the pages change
    // (under cacheMu). Replaced ones stay alive with the document: what was handed out may still be in use.
    std::mutex cacheMu;
    std::shared_ptr<const PageLabels> labels;
    std::shared_ptr<const std::vector<LayoutTags>> tags;
    std::vector<std::shared_ptr<const void>> retired;
    std::mutex printMu;
    bool printValid = false;
    char print[65] = {};
    FileStamp file;
    // Edits: the document's generation, one per page, and whether edits are unsaved. The page generations cover
    // the pages known at open, and all pages once pages were rearranged. Their array grows by being replaced:
    // the new one is published before the count, and old ones stay alive (read without a lock).
    std::atomic<uint64_t> gen{0};
    std::atomic<std::atomic<uint64_t>*> pageGen{nullptr};
    std::atomic<size_t> pageGenCount{0};
    size_t pageGenCap = 0;  // under saveMu, after open
    std::vector<std::unique_ptr<std::atomic<uint64_t>[]>> pageGenArrays;
    std::atomic<bool> dirty{false};
    std::atomic<int> pdfx{-1};  // a PDF/X document (-1: not checked yet)
    std::atomic<uint32_t> strict{0};  // LP_STRICT_* bits pages are loaded with
    std::atomic<uint32_t> compat{0};  // LP_COMPAT_* bits pages are loaded with
    std::atomic<size_t> pointBytes{0};  // lp_open_options.point_texture_bytes (0: the engine's default)
    std::atomic<double> pointWork{0};   // lp_open_options.point_work (0: the engine's default)
    // Colour stores of pages with their own /OutputIntents, by the intent's profile stream (null: no CMYK
    // profile there). Kept with the document: the image stores made for them refer to them.
    std::mutex pageColorMu;
    std::map<const void*, std::unique_ptr<ColorStore>> pageColors;
    // Edits that can be taken back, oldest first, and those taken back that can be made again (under saveMu).
    struct Step {
        std::vector<Document::Prior> priors;
        std::vector<int> pages;
        bool tree = false;  // the pages were rearranged or rotated: indexed again when taken back
    };
    std::vector<Step> undo, redo;
    // Saves of this session: the bytes appended after the file as opened, and the newest xref section's offset.
    std::mutex saveMu;
    std::string tail;
    uint64_t lastXref = 0;
    bool xrefStream = false;
    ~lp_document() {
#ifndef _WIN32
        if (file.fd >= 0) close(file.fd);
#endif
    }
};

namespace {

// Page i's generation; null beyond the pages it covers.
std::atomic<uint64_t>* genOf(const lp_document* d, int i) {
    if (i < 0 || size_t(i) >= d->pageGenCount.load(std::memory_order_acquire)) return nullptr;
    return d->pageGen.load(std::memory_order_acquire) + i;
}

// The page generations cover 'n' pages. Pages that newly get one after open start at 1 at least, so that
// they are not taken for what the index showed at open. Under saveMu, or while the document opens.
void setPageCount(lp_document* d, size_t n, bool atOpen = false) {
    if (n > d->pageGenCap) {
        const size_t cap = std::max(n, d->pageGenCap * 2);
        auto grown = std::make_unique<std::atomic<uint64_t>[]>(std::max<size_t>(cap, 1));
        const size_t had = d->pageGenCount.load();
        std::atomic<uint64_t>* old = d->pageGen.load();
        for (size_t i = 0; i < had; ++i) grown[i].store(old[i].load());
        d->pageGen.store(grown.get(), std::memory_order_release);
        d->pageGenArrays.push_back(std::move(grown));
        d->pageGenCap = cap;
    }
    std::atomic<uint64_t>* g = d->pageGen.load();
    if (!atOpen)
        for (size_t i = d->pageGenCount.load(); i < n; ++i) g[i].store(std::max<uint64_t>(g[i].load(), 1));
    d->pageGenCount.store(n, std::memory_order_release);
}

// The object numbers of the pages in order (0 for a page that is not an indirect object).
std::vector<uint32_t> pageNumbers(Document& doc) {
    std::vector<uint32_t> out(doc.pageCount(), 0);
    for (size_t i = 0; i < out.size(); ++i) {
        RefId r;
        if (doc.pageRef(i, r)) out[i] = r.num;
    }
    return out;
}

// After the pages were rearranged: labels and tags are built again when next asked for.
void pagesChanged(lp_document* d) {
    std::lock_guard<std::mutex> ck(d->cacheMu);
    if (d->labels) d->retired.push_back(std::move(d->labels));
    if (d->tags) d->retired.push_back(std::move(d->tags));
    d->labels.reset();
    d->tags.reset();
}

}  // namespace

struct lp_page {
    lp_document* doc = nullptr;
    ColorStore* color = nullptr;   // the document's, or the page's own (its /OutputIntents)
    ImageStore* imageStore = nullptr;  // decoded through 'color'
    int pdfx = -1;                 // the page's own intents are PDF/X (1) or not (0); -1: it has none
    int index = 0;
    int intent = LP_INTENT_VIEW;  // from the load options
    bool annotations = true, formsOnly = false;  // from the load options
    uint32_t strict = 0;          // the document's LP_STRICT_* bits when loaded
    uint32_t compat = 0;          // and its LP_COMPAT_* bits
    uint64_t gen = 0;             // the page's generation when loaded
    Page page;
    PageDL pd;
    PageIndex ix;
    mutable std::atomic<uint32_t> dropped{0};
    mutable std::atomic<uint32_t> problems{0};
    std::unique_ptr<TextSink> sink;  // until the text is built
    std::once_flag textOnce;
    std::shared_ptr<const TextPage> text;
    struct ImageUse {
        Mat m;
        int w, h;
        bool stencil;
        int32_t mcid;
        ImageEntry* entry;  // null when the page has no image store
    };
    std::once_flag imagesOnce;
    std::vector<ImageUse> images;
    std::once_flag scanOnce;
    bool scan = false;  // isScan, once worked out
    std::once_flag skewOnce;
    double skew = 0;  // scanSkew, once worked out
    mutable std::once_flag viewportsOnce;
    mutable std::vector<MeasureViewport> viewports;
    // The paints recoloured for the last look rendered with (shared: a render in flight keeps its own).
    mutable std::mutex lookMu;
    mutable uint64_t lookKey = 0;
    mutable std::shared_ptr<const Recolor> look;
    // The page as separations, made on the first render that simulates overprint.
    mutable std::mutex sepMu;
    mutable std::shared_ptr<const Separations> seps;       // overprint simulated
    mutable std::shared_ptr<const Separations> sepsBlend;  // only for blending in CMYK
};

struct lp_text {
    lp_document* doc = nullptr;  // held for the structure tree
    std::shared_ptr<const TextPage> t;
    double box[4] = {0, 0, 0, 0};
    int rotate = 0;
    int page = 0;
    std::once_flag layoutOnce;
    std::unique_ptr<Layout> layout;
    std::vector<int32_t> blockOf;  // per char: layout block, -1 for none
    ~lp_text();
};

struct lp_outline {
    std::vector<OutlineItem> items;
};

struct lp_links {
    std::vector<Link> links;
};

// Annotations and attachments keep the document alive: their files are read from it on demand.
struct lp_annots {
    lp_document* doc = nullptr;
    std::vector<AnnotInfo> a;
    ~lp_annots();
};

struct lp_structure {
    Structure s;
};

struct lp_attachments {
    lp_document* doc = nullptr;
    std::vector<EmbeddedFile> f;
    ~lp_attachments();
};

struct lp_form {
    std::vector<FormField> f;
};

struct lp_signatures {
    SignatureReport r;
    std::vector<SignatureCheck> checks;  // per signature; empty when the bytes could not be read
};

struct lp_revisions {
    std::vector<lp_revision> r;
};

struct lp_fonts {
    std::vector<FontInfo> f;
    std::vector<std::string> substitute;  // per font
    std::vector<uint8_t> available;       // per font
    std::vector<uint8_t> installed;       // per font: the substitute is an installed font
};

struct lp_layers {
    lp_document* doc = nullptr;  // identity only: a render with layers of another document uses its own
    std::unique_ptr<Layers> l;
    mutable std::mutex mu;
    std::vector<uint8_t> state;  // per layer
    int intent = LP_INTENT_VIEW;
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
    if (err == "cancelled") return LP_ERR_CANCELLED;
    if (err.find("password") != std::string::npos) return LP_ERR_PASSWORD;
    if (err.find("unsupported") != std::string::npos) return LP_ERR_UNSUPPORTED;
    if (err.find("not been received") != std::string::npos) return LP_ERR_PENDING;
    return LP_ERR_FORMAT;
}

// Open options from before 'strict' are taken, as none.
bool openSized(const lp_open_options* o) { return o && o->size >= offsetof(lp_open_options, strict); }
uint32_t strictOf(const lp_open_options* o) {
    return o && o->size >= offsetof(lp_open_options, strict) + sizeof o->strict ? o->strict : 0;
}
// Open options from before 'compat' are taken as none.
uint32_t compatOf(const lp_open_options* o) {
    return o && o->size >= offsetof(lp_open_options, compat) + sizeof o->compat ? o->compat : 0;
}
// Open options from before 'point_texture_bytes' or 'point_work' are taken as the default.
size_t pointBytesOf(const lp_open_options* o) {
    return o && o->size >= offsetof(lp_open_options, point_texture_bytes) + sizeof o->point_texture_bytes ? o->point_texture_bytes : 0;
}
double pointWorkOf(const lp_open_options* o) {
    const double w = o && o->size >= offsetof(lp_open_options, point_work) + sizeof o->point_work ? o->point_work : 0;
    return std::isfinite(w) && w > 0 ? w : 0;
}
bool strictValid(const lp_open_options* o) {
    return (strictOf(o) & ~uint32_t(LP_STRICT_ALL)) == 0 && (compatOf(o) & ~uint32_t(LP_COMPAT_ALL)) == 0;
}

// Progress and cancellation of an open.
Progress progressOf(const lp_open_options* o) {
    if (!o) return Progress();
    return Progress(o->progress, o->progress_user, o->cancel ? &o->cancel->fired : nullptr);
}

// Opens a document over 'src'. On failure the release callback is not called here: the caller decides.
// The first bytes of another document's source; keeps that document alive.
class PrefixSource final : public ByteSource {
public:
    PrefixSource(lp_document* d, size_t n) : d_(d), n_(n) { d_->refs.fetch_add(1); }
    ~PrefixSource() override { docRelease(d_); }
    const uint8_t* data() const override { return d_->doc->source().data(); }
    size_t size() const override { return n_; }
    void release(const uint8_t* p, size_t n) const override { d_->doc->source().release(p, n); }

private:
    lp_document* d_;
    size_t n_;
};

lp_status openSource(lp_context* ctx, std::unique_ptr<ByteSource> src, const char* password, lp_document** out,
                     Progress* progress = nullptr, uint32_t strict = 0, uint32_t compat = 0, size_t pointBytes = 0,
                     double pointWork = 0) {
    std::string err;
    std::unique_ptr<Document> doc = Document::open(std::move(src), err, password ? password : "", progress);
    if (!doc) return fail(openStatus(err), err.empty() ? "cannot open document" : err.c_str());
    auto d = std::make_unique<lp_document>();
    d->ctx = ctx;
    d->fonts = std::make_unique<FontStore>(ctx->fontDir);
    if (ctx->systemFonts) d->fonts->setSystemFonts(platformFontSource());
    d->color = std::make_unique<ColorStore>(*doc);
    d->images = std::make_unique<ImageStore>();
    d->images->color = d->color.get();
    d->doc = std::move(doc);
    d->strict.store(strict);
    d->compat.store(compat);
    d->pointBytes.store(pointBytes);
    d->pointWork.store(pointWork);
    setPageCount(d.get(), d->doc->pageCount(), true);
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

// The images a DL draws, through its form instances, with their matrices to page units.
void collectImages(const PageDL& pd, size_t dl, const Mat& M, int depth, int32_t mcid,
                   std::vector<lp_page::ImageUse>& out) {
    if (depth > 16 || dl >= pd.dls.size() || out.size() >= 65536) return;
    const DL& d = pd.dls[dl];
    for (size_t i = 0; i < d.cmds.size(); ++i) {
        const Cmd& c = d.cmds[i];
        if (pd.hidden(c)) continue;
        const int32_t id = depth ? mcid : pd.mcidAt(uint32_t(i));
        if (c.op == Op::Image && c.a < d.mats.size()) {
            const ImageEntry* e = c.b < pd.images.size() ? pd.images[c.b] : nullptr;
            out.push_back({d.mats[c.a].mul(M), e ? e->nativeW : 0, e ? e->nativeH : 0, (c.flags & kStencil) != 0, id,
                           const_cast<ImageEntry*>(e)});
        } else if (c.op == Op::Instance && c.a < d.mats.size()) {
            collectImages(pd, c.b, d.mats[c.a].mul(M), depth + 1, id, out);
        }
    }
}

const std::vector<lp_page::ImageUse>& imagesOf(const lp_page* cp) {
    lp_page* p = const_cast<lp_page*>(cp);
    std::call_once(p->imagesOnce, [p] {
        try {
            collectImages(p->pd, 0, Mat{}, 0, -1, p->images);
        } catch (...) {
            p->images.clear();
        }
    });
    return p->images;
}

// A picture rather than a scanned page of text: more than a seventh of its pixels in clear colour. Scans of text
// are paper and ink, with hardly any; photographs and illustrations have plenty. Read from a small decode.
bool isPicture(ImageEntry* e) {
    const ImageLevel* l = e ? e->level(0.1f) : nullptr;
    if (!l || l->px.empty()) return false;
    size_t n = 0, coloured = 0;
    const size_t step = std::max<size_t>(1, l->px.size() / 65536);
    for (size_t i = 0; i < l->px.size(); i += step) {
        const uint32_t v = l->px[i];
        if ((v >> 24) < 128) continue;
        const int r = v & 255, g = v >> 8 & 255, b = v >> 16 & 255;
        ++n;
        if (std::max({r, g, b}) - std::min({r, g, b}) > 60) ++coloured;
    }
    return n && coloured * 7 > n;
}

// A scanned page: images (not masks, not pictures) cover at least half of the page. Looks then act on the whole
// page, images included, since the page's text is in them.
bool isScan(const lp_page* cp) {
    lp_page* page = const_cast<lp_page*>(cp);
    std::call_once(page->scanOnce, [page] {
        const double* bx = page->pd.box;
        const double area = (bx[2] - bx[0]) * (bx[3] - bx[1]);
        if (!(area > 0)) return;
        std::vector<std::pair<double, ImageEntry*>> found;
        double all = 0;
        for (const lp_page::ImageUse& u : imagesOf(page)) {
            if (u.stencil) continue;
            const Mat& m = u.m;  // the unit square's corners on the page
            const double xs[4] = {m.e, m.a + m.e, m.c + m.e, m.a + m.c + m.e};
            const double ys[4] = {m.f, m.b + m.f, m.d + m.f, m.b + m.d + m.f};
            const double w =
                std::min(*std::max_element(xs, xs + 4), bx[2]) - std::max(*std::min_element(xs, xs + 4), bx[0]);
            const double h =
                std::min(*std::max_element(ys, ys + 4), bx[3]) - std::max(*std::min_element(ys, ys + 4), bx[1]);
            if (w > 0 && h > 0) found.emplace_back(w * h, u.entry), all += w * h;
        }
        if (all < 0.5 * area) return;
        // Largest first: the fewest small decodes settle it.
        std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::shared_lock<std::shared_mutex> lk(page->doc->use);
        double covered = 0;
        for (const auto& [a, e] : found) {
            if (!isPicture(e)) covered += a;
            else all -= a;
            if (covered >= 0.5 * area) {
                page->scan = true;
                return;
            }
            if (all < 0.5 * area) return;
        }
    });
    return page->scan;
}

// A scan already in black and white: its largest image has one bit per sample. LP_LOOK_CLEAN_SCAN then only
// straightens it; thresholding it again, as drawn smaller, would thicken its strokes.
bool bilevelScan(const lp_page* cp) {
    lp_page* page = const_cast<lp_page*>(cp);
    double best = 0;
    const ImageEntry* e = nullptr;
    for (const lp_page::ImageUse& u : imagesOf(page)) {
        if (u.stencil || !u.entry) continue;
        const double a = std::fabs(u.m.a * u.m.d - u.m.b * u.m.c);
        if (a > best) best = a, e = u.entry;
    }
    return e && e->bilevel;
}

// The slope of a scanned page's text lines as shown (y down, with the page's rotation), worked out once from a
// rendering about 2 pixels per unit.
double scanSkew(const lp_page* cp) {
    lp_page* page = const_cast<lp_page*>(cp);
    std::call_once(page->skewOnce, [page] {
        lp_page_box b;
        lp_page_box_init(&b);
        if (lp_page_get_box(page, &b) != LP_OK) return;
        const bool turned = b.rotate % 180 != 0;
        const double across = turned ? b.y1 - b.y0 : b.x1 - b.x0, down = turned ? b.x1 - b.x0 : b.y1 - b.y0;
        if (!(across > 0 && down > 0)) return;
        const double r = std::min(2.0, 2400 / std::max(across, down));
        const int w = std::max(1, int(std::ceil(across * r)));
        double m[6];
        const int h = lp_region_matrix(&b, b.x0, b.y0, b.x1, b.y1, w, m);
        if (h <= 0) return;
        std::vector<uint32_t> px(size_t(w) * size_t(h), 0xffffffffu);
        lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        std::memcpy(rp.matrix, m, sizeof m);
        if (lp_page_render(page, &rp, &bm) != LP_OK) return;
        std::vector<uint8_t> g(px.size());
        for (size_t i = 0; i < px.size(); ++i) {
            const uint32_t c = px[i];
            g[i] = uint8_t((299 * (c & 0xff) + 587 * (c >> 8 & 0xff) + 114 * (c >> 16 & 0xff) + 500) / 1000);
        }
        page->skew = leyenda::scan::skewOf(g.data(), w, h, size_t(w));
    });
    return page->skew;
}

// ---- what is drawn at a point
struct ObjectHit {
    int kind = LP_OBJECT_NONE;
    const Cmd* cmd = nullptr;
    const DL* dl = nullptr;
    Mat m;              // the DL's coordinates -> page units
    const char* layer = nullptr;
    int32_t mcid = -1;
};

// A path's segments, curves flattened, in the DL's coordinates.
template <class F>
void pathSegments(const DL& d, const Cmd& c, PathScratch& ps, F&& seg) {
    const PathData pd = pathData(d, c, ps);
    const float* p = pd.pts;
    float sx = 0, sy = 0, cx = 0, cy = 0;
    bool open = false;
    for (uint32_t i = 0; i < pd.nv; ++i) {
        switch (Verb(pd.verbs[i])) {
            case Verb::Move:
                if (open) seg(cx, cy, sx, sy);  // fills close their subpaths
                sx = cx = p[0], sy = cy = p[1];
                p += 2;
                open = true;
                break;
            case Verb::Line:
                seg(cx, cy, p[0], p[1]);
                cx = p[0], cy = p[1];
                p += 2;
                break;
            case Verb::Cubic: {
                const float x0 = cx, y0 = cy;
                for (int k = 1; k <= 12; ++k) {
                    const float t = k / 12.f, u = 1 - t;
                    const float x = u * u * u * x0 + 3 * u * u * t * p[0] + 3 * u * t * t * p[2] + t * t * t * p[4];
                    const float y = u * u * u * y0 + 3 * u * u * t * p[1] + 3 * u * t * t * p[3] + t * t * t * p[5];
                    seg(cx, cy, x, y);
                    cx = x, cy = y;
                }
                p += 6;
                break;
            }
            case Verb::Close:
                seg(cx, cy, sx, sy);
                cx = sx, cy = sy;
                open = false;
                break;
        }
    }
    if (open) seg(cx, cy, sx, sy);
}

double segDistance(double px, double py, double x0, double y0, double x1, double y1) {
    const double dx = x1 - x0, dy = y1 - y0, l = dx * dx + dy * dy;
    double t = l > 0 ? ((px - x0) * dx + (py - y0) * dy) / l : 0;
    t = std::clamp(t, 0.0, 1.0);
    return std::hypot(px - (x0 + t * dx), py - (y0 + t * dy));
}

// Inside the path's fill (nonzero or even-odd), or within tol of its outline; strokes: within half the width
// plus tol of the line. The path's own open subpaths are closed for the fill test, as filling does.
bool pathHit(const DL& d, const Cmd& c, PathScratch& ps, double x, double y, double tol, bool fill, bool evenOdd,
             double halfWidth) {
    int wind = 0;
    double near = 1e300;
    // Strokes do not close open subpaths: only segments the path itself draws are measured.
    pathSegments(d, c, ps, [&](float x0, float y0, float x1, float y1) {
        if ((y0 <= y) != (y1 <= y)) {
            const double xc = x0 + (y - y0) / double(y1 - y0) * (x1 - x0);
            if (xc > x) wind += y1 > y0 ? 1 : -1;
        }
        near = std::min(near, segDistance(x, y, x0, y0, x1, y1));
    });
    if (fill && (evenOdd ? (wind & 1) != 0 : wind != 0)) return true;
    if (fill && near <= tol) return true;
    return halfWidth >= 0 && near <= halfWidth + tol;
}

bool invertMat(const Mat& m, Mat& out) {
    const double det = m.a * m.d - m.b * m.c;
    if (!(std::fabs(det) > 1e-300) || !std::isfinite(det)) return false;
    out.a = m.d / det, out.b = -m.b / det, out.c = -m.c / det, out.d = m.a / det;
    out.e = -(out.a * m.e + out.c * m.f), out.f = -(out.b * m.e + out.d * m.f);
    return true;
}

void objectAt(const PageDL& pd, size_t dl, const Mat& M, double px, double py, double tol, int depth,
              const char* layer, int32_t mcid, PathScratch& ps, ObjectHit& hit) {
    if (depth > 16 || dl >= pd.dls.size()) return;
    const DL& d = pd.dls[dl];
    Mat inv;
    if (!invertMat(M, inv)) return;
    const double x = inv.a * px + inv.c * py + inv.e, y = inv.b * px + inv.d * py + inv.f;
    const double k = std::sqrt(std::fabs(M.a * M.d - M.b * M.c));  // DL units -> page units
    if (!(k > 0)) return;
    const double t = tol / k;
    std::vector<bool> clips;  // whether the point is inside each clip pushed in this DL
    auto inside = [&] { return std::find(clips.begin(), clips.end(), false) == clips.end(); };
    for (size_t i = 0; i < d.cmds.size(); ++i) {
        const Cmd& c = d.cmds[i];
        if (c.op == Op::ClipPush) {
            bool in = true;
            if (!(c.flags & kSoftMask)) {
                const Box b = d.box(c);
                in = x >= b[0] - t && x <= b[2] + t && y >= b[1] - t && y <= b[3] + t &&
                     pathHit(d, c, ps, x, y, t, true, (c.flags & kClipEvenOdd) != 0, -1);
            }
            clips.push_back(in);
            continue;
        }
        if (c.op == Op::ClipPop) {
            if (!clips.empty()) clips.pop_back();
            continue;
        }
        if (pd.hidden(c) || !inside()) continue;
        const char* lay = layer;
        if (c.ocg && c.ocg <= pd.ocgNames.size() && !pd.ocgNames[c.ocg - 1].empty()) lay = pd.ocgNames[c.ocg - 1].c_str();
        const int32_t id = depth ? mcid : pd.mcidAt(uint32_t(i));
        const Box b = d.box(c);
        auto inBox = [&](double pad) { return x >= b[0] - pad && x <= b[2] + pad && y >= b[1] - pad && y <= b[3] + pad; };
        auto take = [&](int kind) { hit = {kind, &c, &d, M, lay, id}; };
        switch (c.op) {
            case Op::Path: {
                if (c.paint >= pd.paints.size()) break;
                const Paint& p = pd.paints[c.paint];
                const bool stroke = (c.flags & kStroke) != 0;
                const double half = stroke ? std::max<double>(p.width, 0) * 0.5 * strokeReach(p) : -1;
                if (!inBox(t + std::max(half, 0.0))) break;
                if (pathHit(d, c, ps, x, y, t, (c.flags & kFill) != 0, (c.flags & kEvenOdd) != 0,
                            stroke ? std::max<double>(p.width, 0) * 0.5 : -1))
                    take(LP_OBJECT_PATH);
                break;
            }
            case Op::Glyphs:  // invisible text (a scan's recognised text) shows nothing
                if ((c.flags & (kFill | kStroke)) && inBox(t)) take(LP_OBJECT_TEXT);
                break;
            case Op::Image: {
                if (c.a >= d.mats.size()) break;
                Mat mi;
                if (!invertMat(d.mats[c.a], mi)) break;
                const double u = mi.a * x + mi.c * y + mi.e, v = mi.b * x + mi.d * y + mi.f;
                const double m = d.mats[c.a].scale(), e = m > 0 ? t / m : 0;
                if (u >= -e && u <= 1 + e && v >= -e && v <= 1 + e) take(LP_OBJECT_IMAGE);
                break;
            }
            case Op::Shading:
                if (inBox(t)) take(LP_OBJECT_SHADING);
                break;
            case Op::Instance:
                if (c.a < d.mats.size() && inBox(t))
                    objectAt(pd, c.b, d.mats[c.a].mul(M), px, py, tol, depth + 1, lay, id, ps, hit);
                break;
            default:
                break;
        }
    }
}

// ---- snapping to vector geometry
struct SnapClip {
    const DL* d;
    const Cmd* c;
    Mat inv;  // page units -> the DL's coordinates
    double t; // tolerance in the DL's units
};

struct SnapSeg {
    double x0, y0, x1, y1;
    uint32_t owner;  // which path: pieces of one path meeting at their ends are not intersections
};

struct Snapper {
    double px, py, r;
    unsigned kinds;
    PathScratch ps;      // the path being walked
    PathScratch clipPs;  // clip outlines, tested while a path is being walked
    std::vector<SnapClip> clips;
    std::vector<SnapSeg> segs;
    std::vector<std::vector<SnapClip>> ownerClips;  // each path's clips, for its intersections
    uint32_t owners = 0;
    uint32_t ia = 0, ib = 0;  // the paths of an intersection being offered
    int bestTier = 99;
    double bestDist = 0;
    int bestKind = 0;
    double bx = 0, by = 0;

    bool visible(double x, double y) { return visibleIn(clips, x, y); }
    bool visibleIn(const std::vector<SnapClip>& cl, double x, double y) {
        for (const SnapClip& k : cl) {
            if (!k.c) continue;  // soft masks have no outline
            const double u = k.inv.a * x + k.inv.c * y + k.inv.e, v = k.inv.b * x + k.inv.d * y + k.inv.f;
            if (!pathHit(*k.d, *k.c, clipPs, u, v, k.t, true, (k.c->flags & kClipEvenOdd) != 0, -1)) return false;
        }
        return true;
    }
    // x, y in page units
    void offer(int kind, double x, double y) {
        if (!(kinds & unsigned(kind)) || !std::isfinite(x) || !std::isfinite(y)) return;
        const double dist = std::hypot(x - px, y - py);
        const int tier = kind == LP_SNAP_ENDPOINT || kind == LP_SNAP_INTERSECTION ? 0 : kind == LP_SNAP_MIDPOINT ? 1 : 2;
        if (dist > r || tier > bestTier || (tier == bestTier && dist >= bestDist)) return;
        if (kind == LP_SNAP_INTERSECTION ? !(visibleIn(ownerClips[ia], x, y) && visibleIn(ownerClips[ib], x, y))
                                         : !visible(x, y))
            return;
        bestTier = tier, bestDist = dist, bestKind = kind, bx = x, by = y;
    }
    void walk(const PageDL& pd, size_t dl, const Mat& M, int depth);
    void path(const DL& d, const Cmd& c, const Mat& M);
    void intersections();
};

void Snapper::path(const DL& d, const Cmd& c, const Mat& M) {
    const PathData pd = pathData(d, c, ps);
    const float* p = pd.pts;
    const uint32_t owner = owners++;
    const bool fill = (c.flags & kFill) != 0;
    auto map = [&](double x, double y, double& ox, double& oy) {
        ox = M.a * x + M.c * y + M.e, oy = M.b * x + M.d * y + M.f;
    };
    auto vertex = [&](double x, double y) {
        double u, v;
        map(x, y, u, v);
        offer(LP_SNAP_ENDPOINT, u, v);
    };
    // a straight piece in page units; whole: a segment of the path (its midpoint counts)
    auto piece = [&](double x0, double y0, double x1, double y1, bool whole) {
        double a0, b0, a1, b1;
        map(x0, y0, a0, b0);
        map(x1, y1, a1, b1);
        if (segDistance(px, py, a0, b0, a1, b1) > r) return;
        if (whole) offer(LP_SNAP_MIDPOINT, (a0 + a1) / 2, (b0 + b1) / 2);
        const double dx = a1 - a0, dy = b1 - b0, l = dx * dx + dy * dy;
        const double t = l > 0 ? std::clamp(((px - a0) * dx + (py - b0) * dy) / l, 0.0, 1.0) : 0;
        offer(LP_SNAP_ON_PATH, a0 + t * dx, b0 + t * dy);
        if ((kinds & LP_SNAP_INTERSECTION) && segs.size() < 4096 && l > 0) {
            if (ownerClips.size() <= owner) ownerClips.resize(owner + 1);
            if (ownerClips[owner].empty() && !clips.empty()) ownerClips[owner] = clips;
            segs.push_back({a0, b0, a1, b1, owner});
        }
    };
    double sx = 0, sy = 0, cx = 0, cy = 0;
    bool open = false;
    for (uint32_t i = 0; i < pd.nv; ++i) {
        switch (Verb(pd.verbs[i])) {
            case Verb::Move:
                if (open && fill && (cx != sx || cy != sy)) piece(cx, cy, sx, sy, true);  // fills close it
                sx = cx = p[0], sy = cy = p[1];
                vertex(cx, cy);
                p += 2;
                open = true;
                break;
            case Verb::Line:
                piece(cx, cy, p[0], p[1], true);
                cx = p[0], cy = p[1];
                vertex(cx, cy);
                p += 2;
                break;
            case Verb::Cubic: {
                const double x0 = cx, y0 = cy;
                auto at = [&](double t, double& x, double& y) {
                    const double u = 1 - t;
                    x = u * u * u * x0 + 3 * u * u * t * p[0] + 3 * u * t * t * p[2] + t * t * t * p[4];
                    y = u * u * u * y0 + 3 * u * u * t * p[1] + 3 * u * t * t * p[3] + t * t * t * p[5];
                };
                double mx, my, u, v;
                at(0.5, mx, my);
                map(mx, my, u, v);
                offer(LP_SNAP_MIDPOINT, u, v);
                double lx = x0, ly = y0;
                for (int k = 1; k <= 24; ++k) {
                    double x, y;
                    at(k / 24.0, x, y);
                    piece(lx, ly, x, y, false);
                    lx = x, ly = y;
                }
                cx = p[4], cy = p[5];
                vertex(cx, cy);
                p += 6;
                break;
            }
            case Verb::Close:
                if (cx != sx || cy != sy) piece(cx, cy, sx, sy, true);
                cx = sx, cy = sy;
                open = false;
                break;
        }
    }
    if (open && fill && (cx != sx || cy != sy)) piece(cx, cy, sx, sy, true);
}

void Snapper::walk(const PageDL& pd, size_t dl, const Mat& M, int depth) {
    if (depth > 16 || dl >= pd.dls.size()) return;
    const DL& d = pd.dls[dl];
    Mat inv;
    if (!invertMat(M, inv)) return;
    const double x = inv.a * px + inv.c * py + inv.e, y = inv.b * px + inv.d * py + inv.f;
    const double k = std::sqrt(std::fabs(M.a * M.d - M.b * M.c));
    if (!(k > 0)) return;
    const double t = r / k * 1.5;  // a search box comfortably holding the radius under shear
    const size_t base = clips.size();
    for (size_t i = 0; i < d.cmds.size(); ++i) {
        const Cmd& c = d.cmds[i];
        if (c.op == Op::ClipPush) {
            if (!(c.flags & kSoftMask)) clips.push_back({&d, &c, inv, 1e-3 / k});
            else clips.push_back({nullptr, nullptr, inv, 0});
            continue;
        }
        if (c.op == Op::ClipPop) {
            if (clips.size() > base) clips.pop_back();
            continue;
        }
        if (pd.hidden(c)) continue;
        const Box b = d.box(c);
        if (!(x >= b[0] - t && x <= b[2] + t && y >= b[1] - t && y <= b[3] + t)) continue;
        if (c.op == Op::Path) path(d, c, M);
        else if (c.op == Op::Instance && c.a < d.mats.size()) walk(pd, c.b, d.mats[c.a].mul(M), depth + 1);
    }
    clips.resize(base);
}

void Snapper::intersections() {
    for (size_t i = 0; i < segs.size(); ++i)
        for (size_t j = i + 1; j < segs.size(); ++j) {
            const SnapSeg &a = segs[i], &b = segs[j];
            if (std::max(a.x0, a.x1) < std::min(b.x0, b.x1) || std::max(b.x0, b.x1) < std::min(a.x0, a.x1) ||
                std::max(a.y0, a.y1) < std::min(b.y0, b.y1) || std::max(b.y0, b.y1) < std::min(a.y0, a.y1))
                continue;
            const double rx = a.x1 - a.x0, ry = a.y1 - a.y0, sx = b.x1 - b.x0, sy = b.y1 - b.y0;
            const double den = rx * sy - ry * sx;
            if (std::fabs(den) <= 1e-12 * (rx * rx + ry * ry + sx * sx + sy * sy)) continue;  // parallel
            const double qx = b.x0 - a.x0, qy = b.y0 - a.y0;
            const double ta = (qx * sy - qy * sx) / den, tb = (qx * ry - qy * rx) / den;
            constexpr double e = 1e-9;
            if (ta < -e || ta > 1 + e || tb < -e || tb > 1 + e) continue;
            // pieces of one path joined end to end: a vertex or a curve's joint, not a crossing
            if (a.owner == b.owner && (ta <= e || ta >= 1 - e) && (tb <= e || tb >= 1 - e)) continue;
            ia = a.owner, ib = b.owner;
            offer(LP_SNAP_INTERSECTION, a.x0 + ta * rx, a.y0 + ta * ry);
        }
}

Viewport fit(const lp_page_box* b, int width, double zoom) {
    PageDL pd;
    pd.box[0] = b->x0, pd.box[1] = b->y0, pd.box[2] = b->x1, pd.box[3] = b->y1;
    return fitViewport(pd, b->rotate, width, zoom);
}

}  // namespace

namespace {

const std::vector<MeasureViewport>& pageViewports(const lp_page* pg) {
    std::call_once(pg->viewportsOnce, [pg] {
        std::shared_lock<std::shared_mutex> lk(pg->doc->use);
        pg->viewports = readViewports(*pg->doc->doc, pg->page.dict);
    });
    return pg->viewports;
}

const char* geoLengthLabel(const std::string& u) {
    if (u == "KM") return "km";
    if (u == "FT") return "ft";
    if (u == "USFT") return "ft (US)";
    if (u == "MI") return "mi";
    if (u == "NM") return "nmi";
    return "m";
}

const char* geoAreaLabel(const std::string& u) {
    if (u == "SQKM") return "km\xc2\xb2";
    if (u == "HA") return "ha";
    if (u == "A") return "ac";
    if (u == "SQFT") return "ft\xc2\xb2";
    if (u == "SQMI") return "mi\xc2\xb2";
    return "m\xc2\xb2";
}

bool finitePoints(const double* xy, int n) {
    for (int i = 0; i < 2 * n; ++i)
        if (!std::isfinite(xy[i])) return false;
    return true;
}

// Page point -> latitude, longitude in a geo viewport (inside the area it is valid in).
bool pageGeo(const MeasureViewport& v, double x, double y, double& lat, double& lon) {
    double u, w;
    v.unit(x, y, u, w);
    return v.geo.inBounds(u, w) && v.geo.toGeo(u, w, lat, lon);
}

lp_status measureShape(const lp_page* page, const double* xy, int n, lp_measure* out, bool area) {
    if (!page || !xy || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or measure size too small");
    if (n < (area ? 3 : 1) || !finitePoints(xy, n)) return fail(LP_ERR_ARGUMENT, "too few points or a point not finite");
    const uint32_t size = out->size;
    std::memset(out, 0, size);
    out->size = size;
    out->viewport = -1;
    LP_GUARD_BEGIN
    const std::vector<MeasureViewport>& vps = pageViewports(page);
    const int i = viewportAt(vps, xy[0], xy[1]);
    const MeasureViewport* v = i >= 0 ? &vps[size_t(i)] : nullptr;
    out->viewport = i;
    if (v && v->kind == MeasureViewport::Geo) {
        std::vector<double> ll(size_t(n) * 2);
        bool ok = true;
        for (int k = 0; k < n && ok; ++k) {
            double u, w;
            v->unit(xy[2 * k], xy[2 * k + 1], u, w);  // beyond the map's bounds too: a line may leave the map
            ok = v->geo.toGeo(u, w, ll[2 * size_t(k)], ll[2 * size_t(k) + 1]);
        }
        if (ok) {
            out->kind = LP_MEASURE_GEO;
            if (area) {
                out->value = geodesicArea(ll, v->geo.a, v->geo.f) / areaUnitSquareMetres(v->geo.areaUnit);
                out->units = geoAreaLabel(v->geo.areaUnit);
            } else {
                double d = 0;
                for (int k = 1; k < n; ++k)
                    d += geodesicDistance(ll[2 * size_t(k - 1)], ll[2 * size_t(k - 1) + 1], ll[2 * size_t(k)],
                                          ll[2 * size_t(k) + 1], v->geo.a, v->geo.f);
                out->value = d / lengthUnitMetres(v->geo.lengthUnit);
                out->units = geoLengthLabel(v->geo.lengthUnit);
            }
            return LP_OK;
        }
    }
    // Page units, or a scale: y scaled to x's units first.
    const double ky = v && v->kind == MeasureViewport::Scale && v->y.factor > 0 ? v->y.factor * v->cyx / v->x.factor : 1;
    double value = 0;
    if (area) {
        for (int k = 0; k < n; ++k) {
            const int j = (k + 1) % n;
            value += xy[2 * k] * xy[2 * j + 1] * ky - xy[2 * j] * xy[2 * k + 1] * ky;
        }
        value = std::fabs(value) / 2;
    } else {
        for (int k = 1; k < n; ++k)
            value += std::hypot(xy[2 * k] - xy[2 * k - 2], (xy[2 * k + 1] - xy[2 * k - 1]) * ky);
    }
    if (v && v->kind == MeasureViewport::Scale) {
        out->kind = LP_MEASURE_SCALE;
        out->value = value * (area ? v->area.factor : v->distance.factor);
        out->units = area ? v->area.label.c_str() : v->distance.label.c_str();
    } else {
        out->value = value;
        out->units = area ? "pt\xc2\xb2" : "pt";
    }
    return LP_OK;
    LP_GUARD_END
}

}  // namespace

lp_annots::~lp_annots() { docRelease(doc); }
lp_text::~lp_text() {
    if (doc) docRelease(doc);
}
lp_attachments::~lp_attachments() { docRelease(doc); }

extern "C" {

uint32_t lp_version(void) { return LEYENDAPDF_VERSION; }
const char* lp_version_string(void) { return LEYENDAPDF_VERSION_STRING; }
const char* lp_error_message(void) { return lastError().c_str(); }

/* ---- context ---- */

void lp_context_options_init(lp_context_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->system_fonts = 1;
}

lp_status lp_context_create(const lp_context_options* o, lp_context** out) {
    if (!out) return fail(LP_ERR_ARGUMENT, "null out");
    if (o && !sized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    LP_GUARD_BEGIN
    auto c = std::make_unique<lp_context>();
    const int cores = int(std::max(1u, std::thread::hardware_concurrency()));
    c->threads = o && o->threads > 0 ? std::min(o->threads, 256) : cores;
    if (o && o->font_dir) c->fontDir = o->font_dir;
    c->systemFonts = !o || o->system_fonts != 0;
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        std::vector<std::string> files;
        const std::string dir = c->fontDir.empty() ? std::string("fonts") : c->fontDir;
        const fs::path root(std::u8string(reinterpret_cast<const char8_t*>(dir.data()), dir.size()));
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e1, e2;
            const auto size = it->file_size(e1);
            const auto time = it->last_write_time(e2).time_since_epoch().count();
            const std::u8string name = it->path().filename().u8string();
            files.push_back(std::string(name.begin(), name.end()) + ":" + std::to_string(e1 ? 0 : static_cast<unsigned long long>(size)) + ":" +
                            std::to_string(e2 ? 0 : static_cast<long long>(time)));
        }
        std::sort(files.begin(), files.end());
        for (const std::string& f : files) c->fontsId += f + "\n";
        if (c->systemFonts) c->fontsId += "installed fonts\n";  // pages cached with them are not reused without
    }
    if (o) c->budget = o->cache_budget;
    if (o && o->disk_cache_dir && *o->disk_cache_dir)
        c->disk = std::make_unique<leyenda::capi::DiskCache>(o->disk_cache_dir, o->disk_cache_limit);
    *out = c.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_context_destroy(lp_context* ctx) { ctxRelease(ctx); }

lp_status lp_context_clear_disk_cache(lp_context* ctx) {
    if (!ctx) return fail(LP_ERR_ARGUMENT, "null argument");
    if (!ctx->disk) return fail(LP_ERR_UNSUPPORTED, "the context has no disk cache");
    LP_GUARD_BEGIN
    ctx->disk->clear();
    return LP_OK;
    LP_GUARD_END
}

uint64_t lp_context_disk_cache_usage(lp_context* ctx) {
    if (!ctx || !ctx->disk) return 0;
    try {
        return ctx->disk->usage();
    } catch (...) {
        return 0;
    }
}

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
            d->fonts->trim(target);
            docRelease(d);
        }
        ctx->glyphs.clear();
    } catch (...) {
    }
}

/* ---- document ---- */

void lp_reader_init(lp_reader* r) {
    if (!r) return;
    std::memset(r, 0, sizeof *r);
    r->size = sizeof *r;
}

lp_status lp_document_open_file(lp_context* ctx, const char* path, const lp_open_options* o, lp_document** out) {
    if (!ctx || !path || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (o && !openSized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    if (!strictValid(o)) return fail(LP_ERR_ARGUMENT, "unknown strict or compat bits");
    LP_GUARD_BEGIN
    const char* password = o ? o->password : nullptr;
    Progress pr = progressOf(o);
    if (pr.cancelled()) return fail(LP_ERR_CANCELLED, "cancelled");
    std::string err;
    FileStamp stamp;
    stamp.kind = FileStamp::Path;
    stamp.path = path;
    if (readStamp(stamp, stamp) != LP_FILE_UNCHANGED) stamp.kind = FileStamp::None;
    auto src = mapFile(path, err);
    if (!src) return fail(LP_ERR_IO, err.c_str());
    lp_status s = openSource(ctx, std::move(src), password, out, &pr, strictOf(o), compatOf(o), pointBytesOf(o), pointWorkOf(o));
    if (s == LP_OK) (*out)->file = std::move(stamp);
    return s;
    LP_GUARD_END
}

lp_status lp_document_open_fd(lp_context* ctx, int fd, const lp_open_options* o, lp_document** out) {
    if (!ctx || fd < 0 || !out) return fail(LP_ERR_ARGUMENT, "null argument or bad descriptor");
    if (o && !openSized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    if (!strictValid(o)) return fail(LP_ERR_ARGUMENT, "unknown strict or compat bits");
    LP_GUARD_BEGIN
    const char* password = o ? o->password : nullptr;
    Progress pr = progressOf(o);
    if (pr.cancelled()) return fail(LP_ERR_CANCELLED, "cancelled");
    std::string err;
    auto src = mapFd(fd, err);
#ifdef _WIN32
    if (!src) return fail(LP_ERR_UNSUPPORTED, err.c_str());
#else
    if (!src) return fail(LP_ERR_IO, err.c_str());
#endif
    lp_status s = openSource(ctx, std::move(src), password, out, &pr, strictOf(o), compatOf(o), pointBytesOf(o), pointWorkOf(o));
#ifndef _WIN32
    if (s == LP_OK) {
        FileStamp& f = (*out)->file;
        f.fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        f.kind = FileStamp::Descriptor;
        if (f.fd < 0 || readStamp(f, f) != LP_FILE_UNCHANGED) f.kind = FileStamp::None;
    }
#endif
    return s;
    LP_GUARD_END
}

lp_status lp_document_open_memory(lp_context* ctx, const void* data, size_t length, const lp_open_options* o,
                                  void (*release)(void*), void* user, lp_document** out) {
    if (!ctx || (!data && length) || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (o && !openSized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    if (!strictValid(o)) return fail(LP_ERR_ARGUMENT, "unknown strict or compat bits");
    LP_GUARD_BEGIN
    Progress pr = progressOf(o);
    lp_status s = pr.cancelled() ? fail(LP_ERR_CANCELLED, "cancelled")
                                 : openSource(ctx, borrowMemory(static_cast<const uint8_t*>(data), length),
                                              o ? o->password : nullptr, out, &pr, strictOf(o), compatOf(o), pointBytesOf(o), pointWorkOf(o));
    if (s != LP_OK) {
        if (release) release(user);
        return s;
    }
    (*out)->release = release;
    (*out)->releaseUser = user;
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_open_reader(lp_context* ctx, const lp_reader* r, const lp_open_options* o, lp_document** out) {
    if (!ctx || !sized(r) || !r->read || !out || (o && !openSized(o)) || !strictValid(o)) {
        if (r && r->close) r->close(r->user);
        return fail(LP_ERR_ARGUMENT, "null argument or reader, options size too small or unknown strict or compat bits");
    }
    struct Closer {
        const lp_reader* r;
        ~Closer() { if (r->close) r->close(r->user); }
    } closer{r};
    LP_GUARD_BEGIN
    if (r->length > uint64_t(SIZE_MAX)) return fail(LP_ERR_MEMORY, "document larger than memory");
    const size_t n = size_t(r->length);
    Progress pr = progressOf(o);
    std::unique_ptr<uint8_t[]> buf(n ? new uint8_t[n] : nullptr);
    constexpr size_t kAsk = size_t(4) << 20;  // bytes asked for at a time, between progress reports
    for (size_t at = 0; at < n;) {
        if (pr.cancelled()) return fail(LP_ERR_CANCELLED, "cancelled");
        pr.report(kStageRead, at, n);
        const size_t want = pr.wanted() || (o && o->cancel) ? std::min(kAsk, n - at) : n - at;
        const size_t got = r->read(r->user, at, buf.get() + at, want);
        if (got == 0 || got > want) return fail(LP_ERR_IO, "reader failed");
        at += got;
    }
    if (pr.cancelled()) return fail(LP_ERR_CANCELLED, "cancelled");
    pr.report(kStageRead, n, n, true);
    return openSource(ctx, adoptMemory(std::move(buf), n), o ? o->password : nullptr, out, &pr, strictOf(o), compatOf(o), pointBytesOf(o), pointWorkOf(o));
    LP_GUARD_END
}

void lp_document_close(lp_document* doc) { docRelease(doc); }

lp_status lp_document_set_strict(lp_document* doc, uint32_t bits) {
    if (!doc) return fail(LP_ERR_ARGUMENT, "null document");
    if (bits & ~uint32_t(LP_STRICT_ALL)) return fail(LP_ERR_ARGUMENT, "unknown strict bits");
    doc->strict.store(bits);
    return LP_OK;
}

uint32_t lp_document_strict(const lp_document* doc) { return doc ? doc->strict.load() : 0; }

lp_status lp_document_set_compat(lp_document* doc, uint32_t bits) {
    if (!doc) return fail(LP_ERR_ARGUMENT, "null document");
    if (bits & ~uint32_t(LP_COMPAT_ALL)) return fail(LP_ERR_ARGUMENT, "unknown compat bits");
    doc->compat.store(bits);
    return LP_OK;
}

uint32_t lp_document_compat(const lp_document* doc) { return doc ? doc->compat.load() : 0; }

lp_status lp_document_set_point_limits(lp_document* doc, size_t texture_bytes, double work) {
    if (!doc) return fail(LP_ERR_ARGUMENT, "null document");
    if (!(work >= 0) || !std::isfinite(work)) return fail(LP_ERR_ARGUMENT, "work must be finite and not negative");
    doc->pointBytes.store(texture_bytes);
    doc->pointWork.store(work);
    return LP_OK;
}

struct lp_loader {
    lp_context* ctx = nullptr;
    std::shared_ptr<PartialSource> src;
};

lp_status lp_loader_create(lp_context* ctx, uint64_t length, lp_loader** out) {
    if (!ctx || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    auto l = std::make_unique<lp_loader>();
    l->src = PartialSource::create(length);
    if (!l->src) return fail(LP_ERR_MEMORY, "document larger than memory");
    l->ctx = ctx;
    ctx->refs.fetch_add(1);
    *out = l.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_loader_destroy(lp_loader* l) {
    if (!l) return;
    lp_context* ctx = l->ctx;
    delete l;
    ctxRelease(ctx);
}

lp_status lp_loader_add(lp_loader* l, uint64_t offset, const void* data, size_t count) {
    if (!l || (!data && count)) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    if (!l->src->add(offset, static_cast<const uint8_t*>(data), count))
        return fail(LP_ERR_ARGUMENT, "bytes beyond the end of the file");
    return LP_OK;
    LP_GUARD_END
}

size_t lp_loader_needed(lp_loader* l, lp_byte_range* out, size_t max) {
    if (!l) return 0;
    try {
        const auto w = l->src->wanted();
        for (size_t i = 0; i < w.size() && i < max && out; ++i) out[i] = {w[i].first, w[i].second};
        return w.size();
    } catch (...) {
        return 0;
    }
}

uint64_t lp_loader_received(lp_loader* l) { return l ? l->src->received() : 0; }

lp_status lp_loader_open(lp_loader* l, const char* password, lp_document** out) {
    if (!l || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return openSource(l->ctx, shareSource(l->src), password, out);
    LP_GUARD_END
}

lp_status lp_document_page_ready(lp_document* d, int index) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (!d->doc->pageAvailable(size_t(index))) return fail(LP_ERR_PENDING, "the page has not been received yet");
    return LP_OK;
    LP_GUARD_END
}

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

void lp_viewer_prefs_init(lp_viewer_prefs* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
}

lp_status lp_document_viewer_prefs(lp_document* d, lp_viewer_prefs* out) {
    if (!d || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or prefs size too small");
    LP_GUARD_BEGIN
    const uint32_t size = out->size;
    std::memset(out, 0, sizeof *out);
    out->size = size;
    std::shared_lock<std::shared_mutex> lk(d->use);
    Document& doc = *d->doc;
    const Dict* cat = doc.catalog();
    if (!cat) return LP_OK;
    auto name = [&](const Dict* dict, const char* key) -> std::string {
        const Obj* o = dict ? dict->get(key) : nullptr;
        if (!o) return {};
        const Obj& r = doc.resolve(*o);
        return r.t == ObjType::Name ? std::string(r.str()) : std::string();
    };
    static const std::pair<const char*, int> layouts[] = {
        {"SinglePage", LP_PAGE_LAYOUT_SINGLE_PAGE},        {"OneColumn", LP_PAGE_LAYOUT_ONE_COLUMN},
        {"TwoColumnLeft", LP_PAGE_LAYOUT_TWO_COLUMN_LEFT}, {"TwoColumnRight", LP_PAGE_LAYOUT_TWO_COLUMN_RIGHT},
        {"TwoPageLeft", LP_PAGE_LAYOUT_TWO_PAGE_LEFT},     {"TwoPageRight", LP_PAGE_LAYOUT_TWO_PAGE_RIGHT}};
    static const std::pair<const char*, int> modes[] = {
        {"UseNone", LP_PAGE_MODE_NONE},           {"UseOutlines", LP_PAGE_MODE_OUTLINES},
        {"UseThumbs", LP_PAGE_MODE_THUMBNAILS},   {"FullScreen", LP_PAGE_MODE_FULL_SCREEN},
        {"UseOC", LP_PAGE_MODE_LAYERS},           {"UseAttachments", LP_PAGE_MODE_ATTACHMENTS}};
    const std::string layout = name(cat, "PageLayout"), mode = name(cat, "PageMode");
    for (auto& [n, v] : layouts)
        if (layout == n) out->page_layout = v;
    for (auto& [n, v] : modes)
        if (mode == n) out->page_mode = v;
    const Obj* vp = cat->get("ViewerPreferences");
    const Dict* prefs = vp ? doc.dictOf(*vp) : nullptr;
    if (prefs) {
        out->right_to_left = name(prefs, "Direction") == "R2L";
        auto flag = [&](const char* key) {
            const Obj* o = prefs->get(key);
            if (!o) return 0;
            const Obj& r = doc.resolve(*o);
            return r.t == ObjType::Bool && r.b ? 1 : 0;
        };
        out->display_title = flag("DisplayDocTitle");
        out->fit_window = flag("FitWindow");
        out->hide_toolbar = flag("HideToolbar");
        out->hide_menubar = flag("HideMenubar");
        out->hide_window_ui = flag("HideWindowUI");
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_complete_pages(lp_document* d) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null document");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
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
    Page p;
    if (!d->doc->pageBox(size_t(index), p.box, p.rotate))
        return d->doc->incomplete() ? fail(LP_ERR_PENDING, "the page has not been received yet")
                                    : fail(LP_ERR_FORMAT, "page not found");
    boxOf(p, out);
    return LP_OK;
    LP_GUARD_END
}

/* ---- stored thumbnails ---- */

namespace {

// The page's /Thumb image, or null.
const Stream* thumbOf(lp_document* d, int index) {
    const Page p = d->doc->page(size_t(index));
    if (!p.dict) return nullptr;
    const Obj* t = p.dict->get("Thumb");
    if (!t) return nullptr;
    const Obj o = d->doc->resolve(*t);
    return o.t == ObjType::Strm ? o.s : nullptr;
}

}  // namespace

lp_status lp_document_thumbnail_size(lp_document* d, int index, int* width, int* height) {
    if (!d || !width || !height) return fail(LP_ERR_ARGUMENT, "null argument");
    *width = *height = 0;
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (!d->doc->pageAvailable(size_t(index))) return fail(LP_ERR_PENDING, "the page has not been received yet");
    if (const Stream* s = thumbOf(d, index)) {
        std::shared_lock<std::shared_mutex> lk(d->use);
        const ImageEntry* ie = d->images->get(*d->doc, s);
        if (ie && !ie->unsupported && !ie->stencil) {
            *width = ie->w;
            *height = ie->h;
        }
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_thumbnail(lp_document* d, int index, lp_bitmap* dst) {
    if (!d || !dst || !dst->pixels) return fail(LP_ERR_ARGUMENT, "null argument");
    if (dst->width <= 0 || dst->height <= 0 || dst->stride % 4 != 0 || dst->stride / 4 < size_t(dst->width))
        return fail(LP_ERR_ARGUMENT, "bad bitmap size or stride");
    if (dst->format < LP_PIXEL_NATIVE || dst->format > LP_BGRA8) return fail(LP_ERR_ARGUMENT, "bad pixel format");
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (!d->doc->pageAvailable(size_t(index))) return fail(LP_ERR_PENDING, "the page has not been received yet");
    const Stream* s = thumbOf(d, index);
    if (!s) return fail(LP_ERR_FORMAT, "the page has no thumbnail");
    std::shared_lock<std::shared_mutex> lk(d->use);
    ImageEntry* ie = d->images->get(*d->doc, s);
    if (!ie || ie->unsupported || ie->stencil) return fail(LP_ERR_FORMAT, "unreadable thumbnail");
    const int W = dst->width, H = dst->height;
    float need = std::max(float(W) / float(ie->w), float(H) / float(ie->h));
    while (ie->tiledAt(ie->denomFor(need)) && need > 1.f / 64) need /= 2;
    const ImageLevel* L = ie->level(need);
    if (!L || L->w <= 0 || L->h <= 0 || L->px.size() < size_t(L->w) * size_t(L->h))
        return fail(LP_ERR_FORMAT, "unreadable thumbnail");
    const int lw = L->w, lh = L->h;
    const uint32_t* src = L->px.data();
    const bool bgra = isBgra(dst->format), up = lw <= W && lh <= H;
    uint8_t* base = static_cast<uint8_t*>(dst->pixels);
    for (int y = 0; y < H; ++y) {
        uint32_t* row = reinterpret_cast<uint32_t*>(base + size_t(y) * dst->stride);
        for (int x = 0; x < W; ++x) {
            uint32_t sum[4] = {0, 0, 0, 0};
            uint32_t n = 0;
            if (up) {  // bilinear between sample centres
                const float sx = std::clamp((float(x) + 0.5f) * float(lw) / float(W) - 0.5f, 0.f, float(lw - 1));
                const float sy = std::clamp((float(y) + 0.5f) * float(lh) / float(H) - 0.5f, 0.f, float(lh - 1));
                const int x0 = int(sx), y0 = int(sy), x1 = std::min(x0 + 1, lw - 1), y1 = std::min(y0 + 1, lh - 1);
                const uint32_t fx = uint32_t((sx - float(x0)) * 256), fy = uint32_t((sy - float(y0)) * 256);
                const uint32_t w4[4] = {(256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy};
                const uint32_t q[4] = {src[size_t(y0) * lw + x0], src[size_t(y0) * lw + x1], src[size_t(y1) * lw + x0],
                                       src[size_t(y1) * lw + x1]};
                for (int k = 0; k < 4; ++k)
                    for (int c = 0; c < 4; ++c) sum[c] += (q[k] >> (8 * c) & 0xff) * w4[k];
                n = 65536;
            } else {  // the average of the samples under the pixel
                const int x0 = int(int64_t(x) * lw / W), x1 = std::max(x0 + 1, int(int64_t(x + 1) * lw / W));
                const int y0 = int(int64_t(y) * lh / H), y1 = std::max(y0 + 1, int(int64_t(y + 1) * lh / H));
                for (int yy = y0; yy < y1; ++yy)
                    for (int xx = x0; xx < x1; ++xx) {
                        const uint32_t v = src[size_t(yy) * lw + xx];
                        for (int c = 0; c < 4; ++c) sum[c] += v >> (8 * c) & 0xff;
                    }
                n = uint32_t((x1 - x0) * (y1 - y0));
            }
            const uint32_t a = (sum[3] + n / 2) / n;
            uint32_t out = 0xff000000u;
            for (int c = 0; c < 3; ++c) {  // over white
                const uint32_t v = (sum[c] + n / 2) / n;
                out |= ((v * a + 255 * (255 - a) + 127) / 255) << (8 * c);
            }
            row[x] = out;
        }
        if (bgra) swapRB(reinterpret_cast<uint8_t*>(row), W);
    }
    return LP_OK;
    LP_GUARD_END
}

/* ---- repair report ---- */

static_assert(size_t(LP_REPAIR_PAGE_BOX) == kRepairKinds &&
              LP_REPAIR_XREF_REBUILT == 1 + int(Repair::XrefRebuilt) &&
              LP_REPAIR_STREAM_DATA == 1 + int(Repair::StreamData));
static_assert(uint32_t(LP_PROBLEM_CONTENT_SYNTAX) == kProblemSyntax &&
              uint32_t(LP_PROBLEM_MISSING_RESOURCE) == kProblemResource &&
              uint32_t(LP_PROBLEM_STREAM_DATA) == kProblemStreamData &&
              uint32_t(LP_PROBLEM_MISSING_CONTENT) == kProblemMissingContent &&
              uint32_t(LP_PROBLEM_IMAGE) == kProblemImage && uint32_t(LP_PROBLEM_FONT) == kProblemFont);

int lp_document_repairs(lp_document* d, lp_repair* out, int cap) {
    if (!d) return 0;
    int n = 0;
    for (size_t i = 0; i < kRepairKinds; ++i) {
        const uint32_t count = d->doc->repairCount(Repair(i));
        if (count == 0) continue;
        if (out && n < cap) {
            out[n].code = lp_repair_code(i + 1);
            out[n].count = count;
        }
        ++n;
    }
    return n;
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

void lp_open_options_init(lp_open_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
}

void lp_load_options_init(lp_load_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->annotations = 1;
    o->text = 1;
}

namespace {

// The colour store a page is drawn with: for a page with its own /OutputIntents (ISO 32000-2 14.11.5) one through
// that intent's profile (made once per profile and kept with the document), else the document's. 'pdfx': whether
// the page's own intents are PDF/X, -1 when it has none. Under d->use (shared).
ColorStore* pageColor(lp_document* d, const Page& page, int& pdfx) {
    pdfx = -1;
    const Obj* oi = page.dict ? page.dict->get("OutputIntents") : nullptr;
    if (!oi) return d->color.get();
    const Obj a = d->doc->resolve(*oi);
    if (a.t != ObjType::Arr || a.a->v.empty()) return d->color.get();
    pdfx = ColorStore::hasPdfX(*d->doc, a) ? 1 : 0;
    const void* key = nullptr;
    for (size_t i = 0; i < a.a->v.size() && i < 64 && !key; ++i)
        if (const Dict* e = d->doc->dictOf(a.a->v[i]))
            if (const Obj* ps = e->get("DestOutputProfile")) {
                const Obj r = d->doc->resolve(*ps);
                if (r.t == ObjType::Strm) key = r.s;
            }
    if (!key) return d->color.get();
    std::lock_guard<std::mutex> lk(d->pageColorMu);
    auto it = d->pageColors.find(key);
    if (it == d->pageColors.end()) it = d->pageColors.emplace(key, d->color->forIntents(a)).first;
    return it->second ? it->second.get() : d->color.get();
}

}  // namespace

lp_status lp_page_load(lp_document* d, int index, const lp_load_options* o, lp_page** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (o && !sized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    if (o && (o->intent < LP_INTENT_VIEW || o->intent > LP_INTENT_EXPORT))
        return fail(LP_ERR_ARGUMENT, "unknown intent");
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (!d->doc->pageAvailable(size_t(index))) return fail(LP_ERR_PENDING, "the page has not been received yet");
    auto pg = std::make_unique<lp_page>();
    pg->intent = o ? o->intent : LP_INTENT_VIEW;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        pg->gen = lp_document_page_generation(d, index);
        pg->page = d->doc->page(size_t(index));
        pg->index = index;
        if (!pg->page.dict) return fail(LP_ERR_FORMAT, "page not found");
        pg->color = pageColor(d, pg->page, pg->pdfx);
        pg->imageStore = d->images->withColor(pg->color);
        InterpOptions io;
        io.fonts = d->fonts.get();
        io.images = pg->imageStore;
        io.color = pg->color;
        io.compact = true;
        io.annotations = !o || o->annotations != LP_ANNOTS_NONE;
        io.formsOnly = o && o->annotations == LP_ANNOTS_FORMS;
        io.intent = pg->intent;
        io.strict = d->strict.load();
        pg->strict = io.strict;
        pg->compat = d->compat.load();
        io.defaultColorSpaces = !(pg->compat & LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
        pg->annotations = io.annotations;
        pg->formsOnly = io.formsOnly;
        io.cancel = o && o->cancel ? &o->cancel->fired : nullptr;
        Progress pr(o ? o->progress : nullptr, o ? o->progress_user : nullptr, io.cancel);
        if (pr.wanted()) io.progress = &pr;
        if (!o || o->text) {
            pg->sink = std::make_unique<TextSink>();
            io.text = pg->sink.get();
        }
        if (!interpretPage(*d->doc, pg->page, pg->pd, io)) return fail(LP_ERR_CANCELLED, "cancelled");
        buildIndex(pg->pd, pg->ix);
    }
    pg->dropped.store(pg->pd.dropped);
    pg->problems.store(pg->pd.problems);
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

uint32_t lp_page_problems(const lp_page* page) { return page ? page->problems.load() : 0; }

/* ---- render ---- */

void lp_render_params_init(lp_render_params* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
    p->matrix[0] = p->matrix[3] = 1;
    p->background = 0xffffffffu;
    p->paper = 0xffffffu;
    p->scan_bold = 50;
    p->overprint = LP_OVERPRINT_AUTO;
}

void lp_fit_matrix(const lp_page_box* b, int width, double zoom, double m[6]) {
    if (!b || !m || width <= 0) return;
    const Mat v = fit(b, width, zoom).m;
    m[0] = v.a, m[1] = v.b, m[2] = v.c, m[3] = v.d, m[4] = v.e, m[5] = v.f;
}

void lp_fit_matrix_size(const lp_page_box* b, int width, int height, double m[6]) {
    if (!b || !m || width <= 0 || height <= 0) return;
    const double x0 = std::min(b->x0, b->x1), x1 = std::max(b->x0, b->x1);
    const double y0 = std::min(b->y0, b->y1), y1 = std::max(b->y0, b->y1);
    const double pw = std::max(1e-9, x1 - x0), ph = std::max(1e-9, y1 - y0);
    const int rot = ((b->rotate % 360) + 360) % 360;
    const bool side = rot == 90 || rot == 270;
    const double sx = width / (side ? ph : pw), sy = height / (side ? pw : ph);
    double v[6];
    switch (rot) {
        case 90: v[0] = 0, v[1] = sy, v[2] = sx, v[3] = 0, v[4] = -y0 * sx, v[5] = -x0 * sy; break;
        case 180: v[0] = -sx, v[1] = 0, v[2] = 0, v[3] = sy, v[4] = x1 * sx, v[5] = -y0 * sy; break;
        case 270: v[0] = 0, v[1] = -sy, v[2] = -sx, v[3] = 0, v[4] = y1 * sx, v[5] = x1 * sy; break;
        default: v[0] = sx, v[1] = 0, v[2] = 0, v[3] = -sy, v[4] = -x0 * sx, v[5] = y1 * sy; break;
    }
    std::memcpy(m, v, sizeof v);
}

int lp_region_matrix(const lp_page_box* b, double x0, double y0, double x1, double y1, int width, double m[6]) {
    if (!b || !m || width <= 0) return 0;
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    if (!(x1 > x0 && y1 > y0) || !std::isfinite(x1 - x0) || !std::isfinite(y1 - y0)) return 0;
    lp_page_box unit = *b;  // the page's rotation, at 1 px per unit
    const double pw = std::max(1e-9, std::abs(b->x1 - b->x0)), ph = std::max(1e-9, std::abs(b->y1 - b->y0));
    const bool side = (b->rotate / 90) % 2 != 0;
    const Mat r = fit(&unit, int(std::clamp(std::ceil(side ? ph : pw), 1.0, 1e6)), 0).m;
    double dx0 = 1e300, dy0 = 1e300, dx1 = -1e300, dy1 = -1e300;
    for (double x : {x0, x1})
        for (double y : {y0, y1}) {
            const double u = r.a * x + r.c * y + r.e, v = r.b * x + r.d * y + r.f;
            dx0 = std::min(dx0, u), dx1 = std::max(dx1, u), dy0 = std::min(dy0, v), dy1 = std::max(dy1, v);
        }
    if (!(dx1 > dx0 && dy1 > dy0)) return 0;
    const double s = width / (dx1 - dx0);
    m[0] = r.a * s, m[1] = r.b * s, m[2] = r.c * s, m[3] = r.d * s;
    m[4] = (r.e - dx0) * s, m[5] = (r.f - dy0) * s;
    const double h = std::ceil((dy1 - dy0) * s - 1e-6);
    return h >= 1 && h < 1e7 ? int(h) : 0;
}

void lp_page_image_init(lp_page_image* i) {
    if (!i) return;
    std::memset(i, 0, sizeof *i);
    i->size = sizeof *i;
}

int lp_page_image_count(const lp_page* p) { return p ? int(imagesOf(p).size()) : 0; }

lp_status lp_page_get_image(const lp_page* p, int i, lp_page_image* out) {
    if (!p || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or image size too small");
    const auto& v = imagesOf(p);
    if (i < 0 || size_t(i) >= v.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const lp_page::ImageUse& u = v[size_t(i)];
    const Mat& m = u.m;
    out->matrix[0] = m.a, out->matrix[1] = m.b, out->matrix[2] = m.c;
    out->matrix[3] = m.d, out->matrix[4] = m.e, out->matrix[5] = m.f;
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (double x : {0.0, 1.0})
        for (double y : {0.0, 1.0}) {
            const double u2 = m.a * x + m.c * y + m.e, v2 = m.b * x + m.d * y + m.f;
            x0 = std::min(x0, u2), x1 = std::max(x1, u2), y0 = std::min(y0, v2), y1 = std::max(y1, v2);
        }
    out->x0 = x0, out->y0 = y0, out->x1 = x1, out->y1 = y1;
    out->width = u.w;
    out->height = u.h;
    out->stencil = u.stencil;
    out->mcid = u.mcid;
    return LP_OK;
}

void lp_object_info_init(lp_object_info* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->mcid = -1;
}

lp_status lp_page_object_at(const lp_page* page, double x, double y, double tol, lp_object_info* out) {
    if (!page || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or info size too small");
    if (!std::isfinite(x) || !std::isfinite(y) || !(tol >= 0) || !std::isfinite(tol))
        return fail(LP_ERR_ARGUMENT, "x, y must be finite and tolerance >= 0");
    const uint32_t size = out->size;
    std::memset(out, 0, size);
    out->size = size;
    out->mcid = -1;
    LP_GUARD_BEGIN
    const PageDL& pd = page->pd;
    PathScratch ps;
    ObjectHit hit;
    objectAt(pd, 0, Mat{}, x, y, tol, 0, nullptr, -1, ps, hit);
    if (!hit.cmd) return LP_OK;
    const Cmd& c = *hit.cmd;
    auto argb = [](uint32_t abgr) { return (abgr & 0xff00ff00u) | (abgr & 0xffu) << 16 | (abgr >> 16 & 0xffu); };
    out->kind = hit.kind;
    out->layer = hit.layer;
    out->mcid = hit.mcid;
    const Box b = hit.dl->box(c);
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (int i = 0; i < 4; ++i) {
        const double u = b[i & 1 ? 2 : 0], v = b[i & 2 ? 3 : 1];
        const double px = hit.m.a * u + hit.m.c * v + hit.m.e, py = hit.m.b * u + hit.m.d * v + hit.m.f;
        x0 = std::min(x0, px), x1 = std::max(x1, px), y0 = std::min(y0, py), y1 = std::max(y1, py);
    }
    out->x0 = x0, out->y0 = y0, out->x1 = x1, out->y1 = y1;
    if ((c.op == Op::Path || c.op == Op::Glyphs) && c.paint < pd.paints.size()) {
        const Paint& p = pd.paints[c.paint];
        out->filled = (c.flags & kFill) != 0;
        out->stroked = (c.flags & kStroke) != 0;
        if (out->filled) out->fill_color = argb(p.fill);
        if (out->stroked) {
            out->stroke_color = argb(p.stroke);
            out->line_width = std::max<double>(p.width, 0) * hit.m.scale();
        }
    }
    if (c.op == Op::Glyphs) {
        const size_t f = c.b >> 16;
        if (f < pd.fonts.size() && pd.fonts[f] && !pd.fonts[f]->name().empty()) out->font = pd.fonts[f]->name().c_str();
    }
    return LP_OK;
    LP_GUARD_END
}

void lp_snap_init(lp_snap* s) {
    if (!s) return;
    std::memset(s, 0, sizeof *s);
    s->size = sizeof *s;
}

lp_status lp_page_snap(const lp_page* page, double x, double y, double radius, unsigned kinds, lp_snap* out) {
    if (!page || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or snap size too small");
    if (!std::isfinite(x) || !std::isfinite(y) || !(radius >= 0) || !std::isfinite(radius))
        return fail(LP_ERR_ARGUMENT, "x, y must be finite and radius >= 0");
    const uint32_t size = out->size;
    std::memset(out, 0, size);
    out->size = size;
    LP_GUARD_BEGIN
    Snapper s;
    s.px = x, s.py = y, s.r = radius;
    s.kinds = kinds ? kinds : unsigned(LP_SNAP_ALL);
    s.walk(page->pd, 0, Mat{}, 0);
    s.intersections();
    if (s.bestKind) out->kind = s.bestKind, out->x = s.bx, out->y = s.by, out->distance = s.bestDist;
    return LP_OK;
    LP_GUARD_END
}

void lp_page_viewport_init(lp_page_viewport* v) {
    if (!v) return;
    std::memset(v, 0, sizeof *v);
    v->size = sizeof *v;
}

int lp_page_viewport_count(const lp_page* page) {
    if (!page) return 0;
    try {
        return int(pageViewports(page).size());
    } catch (...) {
        return 0;
    }
}

lp_status lp_page_viewport_get(const lp_page* page, int i, lp_page_viewport* out) {
    if (!page || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or viewport size too small");
    LP_GUARD_BEGIN
    const std::vector<MeasureViewport>& vps = pageViewports(page);
    if (i < 0 || size_t(i) >= vps.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const MeasureViewport& v = vps[size_t(i)];
    const uint32_t size = out->size;
    std::memset(out, 0, size);
    out->size = size;
    out->x0 = std::min(v.bbox[0], v.bbox[2]), out->x1 = std::max(v.bbox[0], v.bbox[2]);
    out->y0 = std::min(v.bbox[1], v.bbox[3]), out->y1 = std::max(v.bbox[1], v.bbox[3]);
    out->name = v.name.c_str();
    out->kind = v.kind == MeasureViewport::Scale ? LP_MEASURE_SCALE : v.kind == MeasureViewport::Geo ? LP_MEASURE_GEO : LP_MEASURE_NONE;
    out->ratio = v.ratio.c_str();
    out->units = "";
    out->length_units = "";
    out->area_units = "";
    if (v.kind == MeasureViewport::Scale) {
        out->units = v.x.label.c_str();
        out->length_units = v.distance.label.c_str();
        out->area_units = v.area.label.c_str();
    } else if (v.kind == MeasureViewport::Geo) {
        out->length_units = geoLengthLabel(v.geo.lengthUnit);
        out->area_units = geoAreaLabel(v.geo.areaUnit);
    }
    out->crs = v.geo.crs.c_str();
    return LP_OK;
    LP_GUARD_END
}

int lp_page_viewport_at(const lp_page* page, double x, double y) {
    if (!page) return -1;
    try {
        return viewportAt(pageViewports(page), x, y);
    } catch (...) {
        return -1;
    }
}

void lp_measure_point_init(lp_measure_point* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
    p->viewport = -1;
}

lp_status lp_page_measure_point(const lp_page* page, double x, double y, lp_measure_point* out) {
    if (!page || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or point size too small");
    if (!std::isfinite(x) || !std::isfinite(y)) return fail(LP_ERR_ARGUMENT, "x, y must be finite");
    const uint32_t size = out->size;
    std::memset(out, 0, size);
    out->size = size;
    out->viewport = -1;
    LP_GUARD_BEGIN
    const std::vector<MeasureViewport>& vps = pageViewports(page);
    const int i = viewportAt(vps, x, y);
    if (i < 0) return LP_OK;
    out->viewport = i;
    const MeasureViewport& v = vps[size_t(i)];
    if (v.kind == MeasureViewport::Scale) {
        out->kind = LP_MEASURE_SCALE;
        out->x = (x - v.origin[0]) * v.x.factor;
        out->y = (y - v.origin[1]) * (v.y.factor > 0 ? v.y.factor : v.x.factor);
    } else if (v.kind == MeasureViewport::Geo && pageGeo(v, x, y, out->lat, out->lon)) {
        out->kind = LP_MEASURE_GEO;
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_page_geo_to_point(const lp_page* page, int viewport, double lat, double lon, double* x, double* y) {
    if (!page || !x || !y || !std::isfinite(lat) || !std::isfinite(lon)) return fail(LP_ERR_ARGUMENT, "null or invalid argument");
    LP_GUARD_BEGIN
    const std::vector<MeasureViewport>& vps = pageViewports(page);
    if (viewport < 0 || size_t(viewport) >= vps.size() || vps[size_t(viewport)].kind != MeasureViewport::Geo)
        return fail(LP_ERR_ARGUMENT, "not a geographic viewport");
    const MeasureViewport& v = vps[size_t(viewport)];
    double u, w;
    if (!v.geo.fromGeo(lat, lon, u, w)) return fail(LP_ERR_ARGUMENT, "the point cannot be placed in this viewport");
    v.page(u, w, *x, *y);
    return LP_OK;
    LP_GUARD_END
}

void lp_measure_init(lp_measure* m) {
    if (!m) return;
    std::memset(m, 0, sizeof *m);
    m->size = sizeof *m;
    m->viewport = -1;
}

lp_status lp_page_measure_length(const lp_page* page, const double* xy, int n, lp_measure* out) {
    return measureShape(page, xy, n, out, false);
}

lp_status lp_page_measure_area(const lp_page* page, const double* xy, int n, lp_measure* out) {
    return measureShape(page, xy, n, out, true);
}

void lp_content_box_options_init(lp_content_box_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 1;
    o->threshold = 24;
    o->min_size = 2;
}

lp_status lp_page_content_box(const lp_page* page, const lp_content_box_options* o, double out[4]) {
    lp_content_box_options def;
    lp_content_box_options_init(&def);
    if (!o) o = &def;
    if (!page || !out || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    if (!(o->resolution > 0) || !std::isfinite(o->resolution)) return fail(LP_ERR_ARGUMENT, "resolution must be > 0");
    if (o->threshold < 1 || o->threshold > 255) return fail(LP_ERR_ARGUMENT, "threshold is 1-255");
    if (!(o->min_size >= 0) || !std::isfinite(o->min_size)) return fail(LP_ERR_ARGUMENT, "min_size must be >= 0");
    out[0] = out[1] = out[2] = out[3] = 0;
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_page_get_box(page, &b) != LP_OK) return LP_ERR_ARGUMENT;
    const double pw = b.x1 - b.x0, ph = b.y1 - b.y0;
    if (!(pw > 0 && ph > 0)) return LP_OK;
    double r = o->resolution;
    constexpr double kMaxSide = 4096;
    r = std::min(r, kMaxSide / std::max(pw, ph));
    const int w = std::max(1, int(std::ceil(pw * r))), h = std::max(1, int(std::ceil(ph * r)));
    LP_GUARD_BEGIN
    std::vector<uint32_t> px(size_t(w) * size_t(h));
    lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    // page units -> pixels, y down, without the page's rotation
    const double m[6] = {r, 0, 0, -r, -b.x0 * r, b.y1 * r};
    std::memcpy(rp.matrix, m, sizeof m);
    rp.cancel = o->cancel;
    if (lp_status st = lp_page_render(page, &rp, &bm); st != LP_OK) return st;
    std::unordered_map<uint32_t, int> edge;
    for (int x = 0; x < w; ++x) ++edge[px[size_t(x)]], ++edge[px[size_t(h - 1) * w + size_t(x)]];
    for (int y = 0; y < h; ++y) ++edge[px[size_t(y) * w]], ++edge[px[size_t(y) * w + size_t(w - 1)]];
    // The background: the colour most common along the edge; of two as common, the lighter.
    auto light = [](uint32_t c) { return int(c & 0xff) + int(c >> 8 & 0xff) + int(c >> 16 & 0xff); };
    uint32_t bg = 0xffffffffu;
    int most = 0;
    for (const auto& [c, n] : edge)
        if (n > most || (n == most && (light(c) > light(bg) || (light(c) == light(bg) && c < bg)))) bg = c, most = n;
    std::vector<int> rows(size_t(h), 0), cols(size_t(w), 0);
    const int t = o->threshold;
    const int minPx = std::max(1, int(std::ceil(o->min_size * r - 1e-9)));
    for (int y = 0; y < h; ++y) {
        const uint32_t* row = px.data() + size_t(y) * w;
        for (int x = 0; x < w; ++x) {
            const uint32_t c = row[x];
            if (c == bg) continue;
            bool ink = false;
            for (int k = 0; k < 24 && !ink; k += 8)
                ink = std::abs(int(c >> k & 0xff) - int(bg >> k & 0xff)) > t;
            if (ink) ++rows[size_t(y)], ++cols[size_t(x)];
        }
    }
    auto first = [&](const std::vector<int>& v) {
        for (size_t i = 0; i < v.size(); ++i)
            if (v[i] >= minPx) return int(i);
        return -1;
    };
    auto last = [&](const std::vector<int>& v) {
        for (size_t i = v.size(); i-- > 0;)
            if (v[i] >= minPx) return int(i);
        return -1;
    };
    const int r0 = first(rows), r1 = last(rows), c0 = first(cols), c1 = last(cols);
    if (r0 < 0 || c0 < 0) return LP_OK;
    out[0] = std::max(b.x0, b.x0 + c0 / r);
    out[2] = std::min(b.x1, b.x0 + (c1 + 1) / r);
    out[1] = std::max(b.y0, b.y1 - (r1 + 1) / r);
    out[3] = std::min(b.y1, b.y1 - r0 / r);
    return LP_OK;
    LP_GUARD_END
}

void lp_scan_crop_options_init(lp_scan_crop_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 1.5;
    o->min_size = 2;
    o->margin = 12;
}

extern "C++" {
namespace {

// The content box of a page in page units (crop box when none, flagged by 'found'), without the margin; and in
// 'limit' how far a margin may reach (the crop box, or short of a punch hole or border level with the content).
lp_status scanContentOf(const lp_page* page, const lp_scan_crop_options* o, double out[4], bool& found,
                        double limit[4]) {
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_page_get_box(page, &b) != LP_OK) return fail(LP_ERR_ARGUMENT, "no page box");
    out[0] = b.x0, out[1] = b.y0, out[2] = b.x1, out[3] = b.y1;
    limit[0] = b.x0, limit[1] = b.y0, limit[2] = b.x1, limit[3] = b.y1;
    found = false;
    if (!isScan(page)) {
        lp_content_box_options co;
        lp_content_box_options_init(&co);
        co.resolution = o->resolution;
        co.min_size = o->min_size;
        co.cancel = o->cancel;
        double c[4];
        if (lp_status st = lp_page_content_box(page, &co, c); st != LP_OK) return st;
        if (c[2] > c[0] && c[3] > c[1]) std::copy(c, c + 4, out), found = true;
        return LP_OK;
    }
    const bool turned = b.rotate % 180 != 0;
    const double across = turned ? b.y1 - b.y0 : b.x1 - b.x0, down = turned ? b.x1 - b.x0 : b.y1 - b.y0;
    if (!(across > 0 && down > 0)) return LP_OK;
    const double r = std::min(o->resolution, 4096 / std::max(across, down));
    const int w = std::max(1, int(std::ceil(across * r)));
    double m[6];
    const int h = lp_region_matrix(&b, b.x0, b.y0, b.x1, b.y1, w, m);
    if (h <= 0) return LP_OK;
    std::vector<uint32_t> px(size_t(w) * size_t(h), 0xffffffffu), bw(px.size());
    lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    std::memcpy(rp.matrix, m, sizeof m);
    rp.cancel = o->cancel;
    if (lp_status st = lp_page_render(page, &rp, &bm); st != LP_OK) return st;
    leyenda::scan::cleanBW(px.data(), w, h, w, 0, r, bw.data(), w);
    std::vector<unsigned char> ink(px.size());
    for (size_t i = 0; i < px.size(); ++i) ink[i] = (bw[i] & 0xff) == 0;
    int box[4], lim[4];
    if (!leyenda::scan::scanContent(ink.data(), w, h, r, o->min_size, box, lim)) return LP_OK;
    // pixels back to page units: the box of the mapped corners
    const double det = m[0] * m[3] - m[1] * m[2];
    if (!(std::fabs(det) > 0)) return LP_OK;
    const double ia = m[3] / det, ib = -m[1] / det, ic = -m[2] / det, id = m[0] / det;
    auto toPage = [&](const int* p, double* q) {
        double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
        for (int k = 0; k < 4; ++k) {
            const double X = (k & 1 ? p[2] : p[0]) - m[4], Y = (k & 2 ? p[3] : p[1]) - m[5];
            const double u = ia * X + ic * Y, v = ib * X + id * Y;
            x0 = std::min(x0, u), y0 = std::min(y0, v), x1 = std::max(x1, u), y1 = std::max(y1, v);
        }
        q[0] = std::max(b.x0, x0), q[1] = std::max(b.y0, y0), q[2] = std::min(b.x1, x1), q[3] = std::min(b.y1, y1);
    };
    toPage(box, out);
    found = out[2] > out[0] && out[3] > out[1];
    if (!found) {
        out[0] = b.x0, out[1] = b.y0, out[2] = b.x1, out[3] = b.y1;
        return LP_OK;
    }
    toPage(lim, limit);
    limit[0] = std::min(limit[0], out[0]), limit[1] = std::min(limit[1], out[1]);
    limit[2] = std::max(limit[2], out[2]), limit[3] = std::max(limit[3], out[3]);
    return LP_OK;
}

bool scanCropValid(const lp_scan_crop_options* o) {
    return o->resolution > 0 && std::isfinite(o->resolution) && o->min_size >= 0 && std::isfinite(o->min_size) &&
           o->margin >= 0 && std::isfinite(o->margin);
}

}  // namespace
}  // extern "C++"

lp_status lp_page_scan_crop(const lp_page* page, const lp_scan_crop_options* o, double out[4]) {
    lp_scan_crop_options def;
    lp_scan_crop_options_init(&def);
    if (!o) o = &def;
    if (!page || !out || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    if (!scanCropValid(o)) return fail(LP_ERR_ARGUMENT, "resolution must be > 0, min_size and margin >= 0");
    LP_GUARD_BEGIN
    bool found = false;
    double lim[4];
    if (lp_status st = scanContentOf(page, o, out, found, lim); st != LP_OK) return st;
    if (found) {
        out[0] = std::max(lim[0], out[0] - o->margin), out[1] = std::max(lim[1], out[1] - o->margin);
        out[2] = std::min(lim[2], out[2] + o->margin), out[3] = std::min(lim[3], out[3] + o->margin);
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_scan_crops(lp_document* d, int first, int count, const lp_scan_crop_options* o, double* out) {
    lp_scan_crop_options def;
    lp_scan_crop_options_init(&def);
    if (!o) o = &def;
    if (!d || !out || count <= 0 || first < 0 || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or empty range");
    if (!scanCropValid(o)) return fail(LP_ERR_ARGUMENT, "resolution must be > 0, min_size and margin >= 0");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    d->doc->completePages();
    if (size_t(first) + size_t(count) > d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page range out of range");
    struct One {
        double c[4], box[4], lim[4];
        bool found;
    };
    std::vector<One> pages(static_cast<size_t>(count));
    double cw = 0, ch = 0;
    for (int i = 0; i < count; ++i) {
        lp_load_options lo;
        lp_load_options_init(&lo);
        lo.text = 0;
        lo.cancel = o->cancel;
        lp_page* pg = nullptr;
        if (lp_status st = lp_page_load(d, first + i, &lo, &pg); st != LP_OK) return st;
        std::unique_ptr<lp_page, void (*)(lp_page*)> hold(pg, lp_page_close);
        One& p = pages[size_t(i)];
        if (lp_status st = scanContentOf(pg, o, p.c, p.found, p.lim); st != LP_OK) return st;
        std::copy(pg->pd.box, pg->pd.box + 4, p.box);
        if (p.found) cw = std::max(cw, p.c[2] - p.c[0]), ch = std::max(ch, p.c[3] - p.c[1]);
    }
    const double W = cw + 2 * o->margin, H = ch + 2 * o->margin;
    for (int i = 0; i < count; ++i) {
        const One& p = pages[size_t(i)];
        double* r = out + 4 * i;
        if (!p.found) {
            std::copy(p.box, p.box + 4, r);
            continue;
        }
        // centred across, tops lined up; moved back inside the crop box, cut only if larger than it
        double x0 = 0.5 * (p.c[0] + p.c[2]) - 0.5 * W, y1 = p.c[3] + o->margin;
        x0 = std::min(x0, p.box[2] - W), x0 = std::max(x0, p.box[0]);
        y1 = std::max(y1, p.box[1] + H), y1 = std::min(y1, p.box[3]);
        // moved off a punch hole or border level with the content, where the box fits beside it
        if (x0 < p.lim[0] && p.lim[0] + W <= p.lim[2]) x0 = p.lim[0];
        else if (x0 + W > p.lim[2] && p.lim[2] - W >= p.lim[0]) x0 = p.lim[2] - W;
        if (y1 > p.lim[3] && p.lim[3] - H >= p.lim[1]) y1 = p.lim[3];
        else if (y1 - H < p.lim[1] && p.lim[1] + H <= p.lim[3]) y1 = p.lim[1] + H;
        r[0] = x0, r[2] = std::min(p.box[2], x0 + W), r[3] = y1, r[1] = std::max(p.box[1], y1 - H);
    }
    return LP_OK;
    LP_GUARD_END
}

int lp_fit_height(const lp_page_box* b, int width) {
    if (!b || width <= 0) return 0;
    return std::max(0, fit(b, width, 0).h);
}

lp_status lp_page_render(const lp_page* page, const lp_render_params* p, lp_bitmap* dst) {
    // Code that starts threads of its own keeps to those of the call. The view's tiles do not come through here.
    const bool ok = page && p && p->size >= offsetof(lp_render_params, max_pixels);
    const ThreadLimit limit(!ok ? 0 : p->threads > 0 ? p->threads : page->doc->ctx->threads);
    return lpPageRender(page, p, dst, 0.f);
}

lp_status lpPageRender(const lp_page* page, const lp_render_params* p, lp_bitmap* dst, float hairline) {
    // Parameters from before max_pixels are taken, without a limit.
    if (!page || !p || p->size < offsetof(lp_render_params, max_pixels) || !dst || !dst->pixels)
        return fail(LP_ERR_ARGUMENT, "null argument or params size too small");
    const uint64_t maxPixels = p->size >= offsetof(lp_render_params, max_pixels) + sizeof p->max_pixels ? p->max_pixels : 0;
    if (dst->width <= 0 || dst->height <= 0 || dst->stride % 4 != 0 || dst->stride / 4 < size_t(dst->width))
        return fail(LP_ERR_ARGUMENT, "bad bitmap size or stride");
    if (dst->format < LP_PIXEL_NATIVE || dst->format > LP_BGRA8) return fail(LP_ERR_ARGUMENT, "bad pixel format");
    if (p->look & ~uint32_t(LP_LOOK_NIGHT | LP_LOOK_COLOR_PANEL | LP_LOOK_CLEAN_SCAN))
        return fail(LP_ERR_ARGUMENT, "unknown look");
    if (p->text_darken < 0 || p->text_darken > 100 || p->contrast < 0 || p->contrast > 100)
        return fail(LP_ERR_ARGUMENT, "text_darken and contrast are 0-100");
    if (p->levels != 0 && (p->levels < 2 || p->levels > 256)) return fail(LP_ERR_ARGUMENT, "levels is 0 or 2-256");
    if (p->dither != LP_DITHER_ORDERED && p->dither != LP_DITHER_DIFFUSION) return fail(LP_ERR_ARGUMENT, "unknown dither");
    if (p->night_images < LP_NIGHT_IMAGES_AUTO || p->night_images > LP_NIGHT_IMAGES_KEEP)
        return fail(LP_ERR_ARGUMENT, "unknown night_images");
    if (p->scan_bold < 0 || p->scan_bold > 100) return fail(LP_ERR_ARGUMENT, "scan_bold is 0-100");
    if (p->overprint < LP_OVERPRINT_AUTO || p->overprint > LP_OVERPRINT_OFF) return fail(LP_ERR_ARGUMENT, "unknown overprint");
    if (p->jpx_decode != LP_JPX_DECODE_AUTO && p->jpx_decode != LP_JPX_DECODE_STRICT) return fail(LP_ERR_ARGUMENT, "unknown jpx_decode");
    if (p->glyphs != LP_GLYPHS_EXACT && p->glyphs != LP_GLYPHS_FAST) return fail(LP_ERR_ARGUMENT, "unknown glyphs");
    if (p->thin_lines < LP_THIN_LINES_OPAQUE || p->thin_lines > LP_THIN_LINES_BALANCED) return fail(LP_ERR_ARGUMENT, "unknown thin_lines");
    for (double v : p->matrix)
        if (!std::isfinite(v)) return fail(LP_ERR_ARGUMENT, "matrix is not finite");
    if (maxPixels && uint64_t(dst->width) * uint64_t(dst->height) > maxPixels)
        return fail(LP_ERR_MEMORY, "bitmap larger than max_pixels");
    LP_GUARD_BEGIN
    lp_document* d = page->doc;
    const bool bgra = isBgra(dst->format);
    const int w = dst->width, h = dst->height;
    uint8_t* base = static_cast<uint8_t*>(dst->pixels);
    ColorLook look;
    look.night = (p->look & LP_LOOK_NIGHT) != 0;
    look.paper = p->paper & 0xffffffu;
    look.textDarken = float(p->text_darken) / 100.f;
    // Clean black and white for scans: drawn straightened, then thresholded with a margin (below).
    const bool cleanScan = (p->look & LP_LOOK_CLEAN_SCAN) && isScan(page);
    const double skew = cleanScan ? scanSkew(page) : 0;
    const bool clean = cleanScan && !bilevelScan(page);
    // Overprint simulated: the page drawn as separations (built on first use, kept with the page).
    // Blending in CMYK also needs them, overprint simulated or not.
    std::shared_ptr<const Separations> seps;
    bool on = false;
    if (page->pd.overprint && p->overprint != LP_OVERPRINT_OFF) {
        on = p->overprint == LP_OVERPRINT_ON;
        if (!on && page->pdfx >= 0) on = page->pdfx == 1;  // the page's own intents decide
        else if (!on) {
            int x = d->pdfx.load();
            if (x < 0) {
                std::shared_lock<std::shared_mutex> lk(d->use);
                x = isPdfX(*d->doc) ? 1 : 0;
                d->pdfx.store(x);
            }
            on = x == 1;
        }
    }
    if (on || (page->pd.cmykBlend && !page->pd.rgbBlend)) {
        std::lock_guard<std::mutex> lk(page->sepMu);
        auto& kept = on ? page->seps : page->sepsBlend;
        if (!kept) {
            auto s = std::make_shared<Separations>();
            InterpOptions io;
            io.overprint = on;
            io.fonts = d->fonts.get();
            io.images = page->imageStore;
            io.color = page->color;
            io.compact = true;
            io.annotations = page->annotations;
            io.formsOnly = page->formsOnly;
            io.intent = page->intent;
            io.strict = page->strict;
            io.defaultColorSpaces = !(page->compat & LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
            io.cancel = p->cancel ? &p->cancel->fired : nullptr;
            std::shared_lock<std::shared_mutex> ul(d->use);
            if (!buildSeparations(*d->doc, page->page, page->pd, io, *s)) return fail(LP_ERR_CANCELLED, "cancelled");
            kept = std::move(s);
        }
        seps = kept;
    }
    // On a scanned page, or when images are inverted too, night and paper act on the finished pixels instead;
    // so do they on separations, which are drawn in their own colours.
    ColorLook whole;
    bool bold = false;
    if (seps && !look.identity()) {
        whole = look;
        whole.textDarken = 0;
        look = ColorLook{};
    }
    if (look.night || (look.paper & 0xffffff) != 0xffffff) {
        const bool scan = p->night_images != LP_NIGHT_IMAGES_KEEP && isScan(page);
        if (scan || p->night_images == LP_NIGHT_IMAGES_INVERT) {
            whole = look;
            whole.textDarken = 0;
            look.night = false;
            look.paper = 0xffffff;
            bold = scan && whole.night && p->scan_bold > 0;
        }
    }
    // The plain way (no scan cleaning or widening) leaves the background to the bands, which paint it as they
    // draw (separations take it as the colour under their inks); the others need it beforehand.
    const bool plain = !clean && !bold;
    uint32_t background = 0;
    if (p->background >> 24) {
        // 0xAARRGGBB -> RGBA bytes; drawn opaque whatever its alpha, as the page is.
        const uint32_t bg = look.map(0xff000000u | (p->background >> 16 & 0xff) | (p->background & 0xff00) |
                                     (p->background & 0xff) << 16);
        if (plain) background = bg;
        else
            for (int y = 0; y < h; ++y) std::fill_n(reinterpret_cast<uint32_t*>(base + size_t(y) * dst->stride), w, bg);
    } else if (bgra) {
        for (int y = 0; y < h; ++y) swapRB(base + size_t(y) * dst->stride, w);
    }
    Viewport vp;
    vp.w = w;
    vp.h = h;
    vp.m = Mat{p->matrix[0], p->matrix[1], p->matrix[2], p->matrix[3], p->matrix[4], p->matrix[5]};
    if (skew != 0) {
        // Turned about the crop box's centre so that the lines run level: a turn by -atan(skew) as shown is one
        // by +atan(skew) in page units, which run the other way up.
        const double* bx = page->pd.box;
        const double cx = 0.5 * (bx[0] + bx[2]), cy = 0.5 * (bx[1] + bx[3]);
        const double ph = std::atan(skew), co = std::cos(ph), si = std::sin(ph);
        const Mat m = vp.m;
        const double tx = cx - co * cx + si * cy, ty = cy - si * cx - co * cy;
        vp.m = Mat{m.a * co + m.c * si, m.b * co + m.d * si, -m.a * si + m.c * co, -m.b * si + m.d * co,
                   m.a * tx + m.c * ty + m.e, m.b * tx + m.d * ty + m.f};
    }
    RasterOptions ro;
    ro.threads = p->threads > 0 ? std::min(p->threads, 256) : d->ctx->threads;
    ro.thinFull = p->thin_lines != LP_THIN_LINES_COVERAGE;
    ro.thinDensity = p->thin_lines == LP_THIN_LINES_BALANCED;
    ro.hairline = hairline;
    ro.strictJpx = p->jpx_decode == LP_JPX_DECODE_STRICT;
    ro.pointGroups = (page->strict & LP_STRICT_POINT_BLEND) != 0 || !(page->compat & LP_COMPAT_POINT_BLEND_MEAN);
    ro.pointBytes = d->pointBytes.load();
    ro.pointWork = d->pointWork.load();
    ro.glyphCache = &d->ctx->glyphs;
    ro.glyphPhase = p->glyphs == LP_GLYPHS_FAST ? GlyphPhase::kQuarter : GlyphPhase::kExact;
    ro.stride = int(dst->stride / 4);
    ro.background = background;
    ro.cancel = p->cancel ? &p->cancel->fired : nullptr;
    std::vector<uint8_t> hidden;
    if (p->layers && p->layers->doc == d && !page->pd.ocgTerms.empty()) {
        std::vector<uint8_t> state;
        {
            std::lock_guard<std::mutex> lk(p->layers->mu);
            state = p->layers->state;
        }
        const Layers& L = *p->layers->l;
        const Document& doc = *d->doc;
        const int intent = page->intent;
        page->pd.ocgState(
            [&](uint32_t num) {
                const int i = L.indexOf(num);
                return i >= 0 && size_t(i) < state.size() ? state[size_t(i)] != 0 : !doc.ocgHidden(num, intent);
            },
            hidden);
        ro.ocgHidden = &hidden;
    }
    std::shared_ptr<const Recolor> recolored;
    if (!look.identity()) {
        std::lock_guard<std::mutex> lk(page->lookMu);
        if (!page->look || page->lookKey != look.key()) {
            page->look = std::make_shared<const Recolor>(recolor(page->pd, look));
            page->lookKey = look.key();
        }
        recolored = page->look;
        ro.recolor = recolored.get();
    }
    RasterStats st;
    if (clean) {
        // Drawn on white with the margin the threshold and the speck test look across, so that tiles agree.
        const double scale = std::sqrt(std::fabs(vp.m.a * vp.m.d - vp.m.b * vp.m.c));
        const int M = leyenda::scan::cleanMargin(scale), W2 = w + 2 * M, H2 = h + 2 * M;
        std::vector<uint32_t> big(size_t(W2) * size_t(H2), 0xffffffffu);
        Viewport vb = vp;
        vb.w = W2;
        vb.h = H2;
        vb.m.e += M;
        vb.m.f += M;
        RasterOptions rb = ro;
        rb.stride = W2;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            if (seps) drawSeparations(*seps, seps->toRGB ? *seps->toRGB : page->color->deviceCmyk(), vb, big.data(), rb, &st);
            else rasterize(page->pd, vb, big.data(), rb, &st, &page->ix);
        }
        if (!st.cancelled)
        {
            const double toSrc[6] = {vb.m.a, vb.m.b, vb.m.c, vb.m.d, vb.m.e, vb.m.f};
            leyenda::scan::cleanBW(big.data(), W2, H2, W2, M, scale, reinterpret_cast<uint32_t*>(base),
                                   int(dst->stride / 4), skew != 0 ? toSrc : nullptr, page->pd.box);
        }
    } else if (bold) {
        // Drawn with a pixel of margin, so that the widening sees the same neighbours in every tile.
        const int W2 = w + 2, H2 = h + 2;
        std::vector<uint32_t> big(size_t(W2) * size_t(H2));
        for (int y = 0; y < H2; ++y) {
            const uint32_t* from =
                reinterpret_cast<const uint32_t*>(base + size_t(std::clamp(y - 1, 0, h - 1)) * dst->stride);
            uint32_t* to = big.data() + size_t(y) * W2;
            to[0] = from[0];
            std::copy(from, from + w, to + 1);
            to[W2 - 1] = from[w - 1];
        }
        Viewport vb = vp;
        vb.w = W2;
        vb.h = H2;
        vb.m.e += 1;
        vb.m.f += 1;
        RasterOptions rb = ro;
        rb.stride = W2;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            if (seps) drawSeparations(*seps, seps->toRGB ? *seps->toRGB : page->color->deviceCmyk(), vb, big.data(), rb, &st);
            else rasterize(page->pd, vb, big.data(), rb, &st, &page->ix);
        }
        if (!st.cancelled)
            widenDark(big.data(), W2, H2, W2, reinterpret_cast<uint32_t*>(base), int(dst->stride / 4),
                      float(p->scan_bold) / 100.f);
    } else {
        std::shared_lock<std::shared_mutex> lk(d->use);
        if (seps) drawSeparations(*seps, seps->toRGB ? *seps->toRGB : page->color->deviceCmyk(), vp, reinterpret_cast<uint32_t*>(base), ro, &st);
        else rasterize(page->pd, vp, reinterpret_cast<uint32_t*>(base), ro, &st, &page->ix);
    }
    PanelLook panel;
    panel.contrast = float(p->contrast) / 100.f;
    panel.colorPanel = (p->look & LP_LOOK_COLOR_PANEL) != 0;
    panel.levels = p->levels;
    panel.diffusion = p->dither == LP_DITHER_DIFFUSION;
    panel.originX = p->dither_x;
    panel.originY = p->dither_y;
    if (!st.cancelled && !whole.identity())
        for (int y = 0; y < h; ++y) {
            uint32_t* row = reinterpret_cast<uint32_t*>(base + size_t(y) * dst->stride);
            for (int x = 0; x < w; ++x) row[x] = whole.map(row[x]);
        }
    if (!st.cancelled && p->display && p->display->t)
        p->display->t->apply(reinterpret_cast<uint32_t*>(base), w, h, int(dst->stride / 4), ro.threads);
    if (!st.cancelled) applyPanel(reinterpret_cast<uint32_t*>(base), w, h, int(dst->stride / 4), panel);
    if (bgra)
        for (int y = 0; y < h; ++y) swapRB(base + size_t(y) * dst->stride, w);
    page->dropped.fetch_or(st.dropped);
    page->problems.fetch_or(st.problems);
    if (d->ctx->budget) {
        std::unique_lock<std::shared_mutex> lk(d->use, std::try_to_lock);
        if (lk.owns_lock() && d->images->bytes() > d->ctx->budget) d->images->trim(d->ctx->budget);
        if (lk.owns_lock() && seps)  // the planes' images share the budget
            for (const auto& is : seps->images)
                if (is->bytes() > d->ctx->budget / seps->images.size()) is->trim(d->ctx->budget / seps->images.size());
    }
    if (st.cancelled) return fail(LP_ERR_CANCELLED, "cancelled");
    return LP_OK;
    LP_GUARD_END
}

extern "C++" {
namespace leyenda::capi {
bool pageIsScan(const lp_page* page) { return isScan(page); }
}  // namespace leyenda::capi
}

lp_status lp_page_scan_skew(const lp_page* page, double* radians) {
    if (!page || !radians) return fail(LP_ERR_ARGUMENT, "null argument");
    *radians = 0;
    LP_GUARD_BEGIN
    if (isScan(page)) *radians = std::atan(scanSkew(page));
    return LP_OK;
    LP_GUARD_END
}

void lp_clean_scan_options_init(lp_clean_scan_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 300.0 / 72;
}

extern "C++" {
namespace {

// One scanned page as a page of a new file: its size as shown, one 1-bit image drawn in strips.
lp_status cleanPageObjects(lp_page* page, double r, lp_cancel* cancel, std::string& pageDict, std::string& content,
                           std::string& image) {
    lp_page_box b;
    lp_page_box_init(&b);
    if (lp_page_get_box(page, &b) != LP_OK) return fail(LP_ERR_ARGUMENT, "no page box");
    const bool turned = b.rotate % 180 != 0;
    const double across = turned ? b.y1 - b.y0 : b.x1 - b.x0, down = turned ? b.x1 - b.x0 : b.y1 - b.y0;
    const int w = std::max(1, int(std::ceil(across * r)));
    double m[6];
    const int h = lp_region_matrix(&b, b.x0, b.y0, b.x1, b.y1, w, m);
    if (h <= 0) return fail(LP_ERR_ARGUMENT, "empty page");
    const size_t rowBytes = (size_t(w) + 7) / 8;
    std::vector<uint8_t> bits(rowBytes * size_t(h), 0);
    constexpr int kStrip = 256;
    std::vector<uint32_t> px(size_t(w) * kStrip);
    for (int y0 = 0; y0 < h; y0 += kStrip) {
        const int sh = std::min(kStrip, h - y0);
        lp_bitmap bm = {px.data(), w, sh, size_t(w) * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        std::memcpy(rp.matrix, m, sizeof m);
        rp.matrix[5] -= y0;
        rp.dither_y = y0;
        rp.look = LP_LOOK_CLEAN_SCAN;
        rp.cancel = cancel;
        if (lp_status st = lp_page_render(page, &rp, &bm); st != LP_OK) return st;
        for (int y = 0; y < sh; ++y) {
            uint8_t* row = bits.data() + size_t(y0 + y) * rowBytes;
            const uint32_t* src = px.data() + size_t(y) * size_t(w);
            for (int x = 0; x < w; ++x)
                if (src[x] & 0x80) row[x >> 3] |= uint8_t(0x80 >> (x & 7));  // 1: white
        }
    }
    struct Free {
        void operator()(libdeflate_compressor* c) const { libdeflate_free_compressor(c); }
    };
    std::unique_ptr<libdeflate_compressor, Free> c(libdeflate_alloc_compressor(9));
    if (!c) throw std::bad_alloc();
    image.resize(libdeflate_zlib_compress_bound(c.get(), bits.size()));
    image.resize(libdeflate_zlib_compress(c.get(), bits.data(), bits.size(), image.data(), image.size()));
    char buf[256];
    std::snprintf(buf, sizeof buf, "q %.4f 0 0 %.4f 0 0 cm /Im0 Do Q", across, down);
    content = buf;
    std::snprintf(buf, sizeof buf,
                  "<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceGray "
                  "/BitsPerComponent 1 /Filter /FlateDecode /Length %zu >>",
                  w, h, image.size());
    pageDict = buf;  // the image's dictionary; the page's is written with it
    std::snprintf(buf, sizeof buf, "%.4f %.4f", across, down);
    pageDict += '\n';
    pageDict += buf;
    return LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_save_clean_scans(lp_document* d, const char* path, const lp_clean_scan_options* o) {
    lp_clean_scan_options def;
    lp_clean_scan_options_init(&def);
    if (!o) o = &def;
    if (!d || !path || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    if (!(o->resolution > 0 && o->resolution <= 600.0 / 72 + 1e-9)) return fail(LP_ERR_ARGUMENT, "resolution is out of range");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    constexpr uint32_t kMayCopy = 1u << 4;
    if (!(uint32_t(d->doc->permissions()) & kMayCopy))
        return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow copying its content");
    d->doc->completePages();
    const int n = int(d->doc->pageCount());
    // The scanned pages first, as a small file of their own.
    std::vector<char> scan(size_t(n), 0);
    std::vector<std::string> objs = {"<< /Type /Catalog /Pages 2 0 R >>", ""};
    std::vector<std::string> streams(2);  // raw stream data per object, "" for none
    std::string kids;
    int pages = 0;
    for (int i = 0; i < n; ++i) {
        lp_page* pg = nullptr;
        lp_load_options lo;
        lp_load_options_init(&lo);
        lo.text = 0;
        if (lp_status st = lp_page_load(d, i, &lo, &pg); st != LP_OK) return st;
        std::unique_ptr<lp_page, void (*)(lp_page*)> hold(pg, lp_page_close);
        if (!isScan(pg)) continue;
        std::string dict, content, image;
        if (lp_status st = cleanPageObjects(pg, o->resolution, o->cancel, dict, content, image); st != LP_OK) return st;
        const size_t nl = dict.find('\n');
        const int num = int(objs.size()) + 1;  // page, content, image
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %s] /Contents %d 0 R "
                      "/Resources << /XObject << /Im0 %d 0 R >> >> >>",
                      dict.substr(nl + 1).c_str(), num + 1, num + 2);
        objs.push_back(buf);
        streams.emplace_back();
        objs.push_back("<< /Length " + std::to_string(content.size()) + " >>");
        streams.push_back(content);
        objs.push_back(dict.substr(0, nl));
        streams.push_back(std::move(image));
        kids += std::to_string(num) + " 0 R ";
        scan[size_t(i)] = 1;
        ++pages;
    }
    if (!pages) return lp_document_save_copy(d, path, 0);
    objs[1] = "<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pages) + " >>";
    auto* file = new std::string("%PDF-1.7\n%\xE2\xE3\xCF\xD3\n");
    std::vector<size_t> at;
    for (size_t k = 0; k < objs.size(); ++k) {
        at.push_back(file->size());
        *file += std::to_string(k + 1) + " 0 obj\n" + objs[k];
        if (!streams[k].empty()) *file += "\nstream\n" + streams[k] + "\nendstream";
        *file += "\nendobj\n";
    }
    const size_t xref = file->size();
    *file += "xref\n0 " + std::to_string(objs.size() + 1) + "\n0000000000 65535 f \n";
    for (size_t off : at) {
        char e[24];
        std::snprintf(e, sizeof e, "%010zu 00000 n \n", off);
        *file += e;
    }
    *file += "trailer\n<< /Size " + std::to_string(objs.size() + 1) + " /Root 1 0 R >>\nstartxref\n" +
             std::to_string(xref) + "\n%%EOF\n";
    lp_document* out = nullptr;
    if (lp_status st = lp_document_open_memory(d->ctx, file->data(), file->size(), nullptr,
                                               [](void* u) { delete static_cast<std::string*>(u); }, file, &out);
        st != LP_OK)
        return st;
    std::unique_ptr<lp_document, void (*)(lp_document*)> hold(out, lp_document_close);
    // The other pages copied in between, run by run.
    int pos = 0;
    for (int i = 0; i < n;) {
        if (scan[size_t(i)]) {
            ++pos, ++i;
            continue;
        }
        std::vector<int> run;
        for (; i < n && !scan[size_t(i)]; ++i) run.push_back(i);
        if (lp_status st = lp_document_insert_pages(out, pos, d, run.data(), int(run.size())); st != LP_OK) return st;
        pos += int(run.size());
    }
    return lp_document_save_copy(out, path, 0);
    LP_GUARD_END
}

/* ---- display profile ---- */

lp_status lp_display_profile_create(const void* icc, size_t size, lp_display_profile** out) {
    if (!icc || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    *out = nullptr;
    LP_GUARD_BEGIN
    std::string err;
    auto t = DisplayTransform::create(static_cast<const uint8_t*>(icc), size, err);
    if (!t) return fail(LP_ERR_ARGUMENT, err.c_str());
    *out = new lp_display_profile{std::move(t)};
    return LP_OK;
    LP_GUARD_END
}

void lp_display_profile_destroy(lp_display_profile* p) { delete p; }

const char* lp_display_profile_name(const lp_display_profile* p) { return p && p->t ? p->t->name().c_str() : ""; }

int lp_display_profile_is_srgb(const lp_display_profile* p) { return p && p->t ? p->t->identity() : 1; }

uint32_t lp_display_color(const lp_display_profile* p, uint32_t rgb) {
    if (!p || !p->t) return rgb & 0xffffff;
    uint32_t px = 0xff000000u | (rgb >> 16 & 0xff) | (rgb & 0xff00) | (rgb & 0xff) << 16;
    p->t->apply(&px, 1, 1, 1);
    return (px & 0xff) << 16 | (px & 0xff00) | (px >> 16 & 0xff);
}

lp_status lp_display_apply(const lp_display_profile* p, lp_bitmap* b) {
    if (!p || !b || !b->pixels) return fail(LP_ERR_ARGUMENT, "null argument");
    if (b->width <= 0 || b->height <= 0 || b->stride % 4 != 0 || b->stride / 4 < size_t(b->width))
        return fail(LP_ERR_ARGUMENT, "bad bitmap size or stride");
    if (b->format < LP_PIXEL_NATIVE || b->format > LP_BGRA8) return fail(LP_ERR_ARGUMENT, "bad pixel format");
    LP_GUARD_BEGIN
    const bool bgra = isBgra(b->format);
    const bool pre = b->format == LP_PIXEL_NATIVE || b->format == LP_RGBA8_PREMULTIPLIED || b->format == LP_BGRA8_PREMULTIPLIED;
    uint8_t* base = static_cast<uint8_t*>(b->pixels);
    if (bgra)
        for (int y = 0; y < b->height; ++y) swapRB(base + size_t(y) * b->stride, b->width);
    p->t->applyAny(reinterpret_cast<uint32_t*>(base), b->width, b->height, int(b->stride / 4), pre);
    if (bgra)
        for (int y = 0; y < b->height; ++y) swapRB(base + size_t(y) * b->stride, b->width);
    return LP_OK;
    LP_GUARD_END
}

/* ---- text ---- */

}  // extern "C"

namespace {

// The structure tree's tags of a page; null when untagged.
const LayoutTags* tagsOf(lp_document* d, int page) {
    std::shared_ptr<const std::vector<LayoutTags>> tags;
    {
        std::lock_guard<std::mutex> ck(d->cacheMu);
        if (!d->tags) {
            auto built = std::make_shared<std::vector<LayoutTags>>();
            try {
                std::shared_lock<std::shared_mutex> lk(d->use);
                const Structure s = readStructure(*d->doc);
                if (!s.elements.empty()) *built = layoutTags(s, d->doc->pageCount());
            } catch (...) {
                built->clear();
            }
            d->tags = std::move(built);
        }
        tags = d->tags;
    }
    // Alive as long as the document: a replaced vector is kept in 'retired'.
    return page >= 0 && size_t(page) < tags->size() && !(*tags)[size_t(page)].empty() ? &(*tags)[size_t(page)] : nullptr;
}

// The page's layout, built on first use; null when it cannot be built.
const Layout* layoutOf(const lp_text* ct) {
    lp_text* t = const_cast<lp_text*>(ct);
    try {
        std::call_once(t->layoutOnce, [t] {
            auto lay = std::make_unique<Layout>(*t->t, t->box, t->rotate, t->doc ? tagsOf(t->doc, t->page) : nullptr);
            t->blockOf.assign(t->t->chars().size(), -1);
            for (size_t b = 0; b < lay->blocks().size(); ++b) {
                const LayoutBlock& lb = lay->blocks()[b];
                for (uint32_t k = lb.first; k < lb.first + lb.count && k < t->blockOf.size(); ++k)
                    t->blockOf[k] = int32_t(b);
            }
            t->layout = std::move(lay);
        });
    } catch (...) {
        return nullptr;
    }
    return t->layout.get();
}

void toQuad(const Quad& q, lp_quad* o) {
    o->x0 = q.p[0], o->y0 = q.p[1], o->x1 = q.p[2], o->y1 = q.p[3];
    o->x2 = q.p[4], o->y2 = q.p[5], o->x3 = q.p[6], o->y3 = q.p[7];
}

// Copies a string out like lp_text_utf8: NUL-terminated, truncated at a character boundary; returns its size.
size_t copyOut(const std::string& s, char* buf, size_t cap) {
    if (buf && cap) {
        size_t n = std::min(s.size(), cap - 1);
        while (n > 0 && n < s.size() && (uint8_t(s[n]) & 0xC0) == 0x80) --n;
        std::memcpy(buf, s.data(), n);
        buf[n] = 0;
    }
    return s.size();
}

void toAction(const Action& a, lp_action* o) {
    static const lp_action_kind kKinds[] = {LP_ACTION_NONE,   LP_ACTION_GOTO,  LP_ACTION_URI,
                                            LP_ACTION_REMOTE, LP_ACTION_LAUNCH, LP_ACTION_NAMED,
                                            LP_ACTION_JAVASCRIPT, LP_ACTION_OTHER};
    static const lp_fit kFits[] = {LP_FIT_NONE, LP_FIT_XYZ,    LP_FIT_PAGE,  LP_FIT_H,    LP_FIT_V,
                                   LP_FIT_RECT, LP_FIT_BOX,    LP_FIT_BOX_H, LP_FIT_BOX_V};
    o->kind = kKinds[size_t(a.kind)];
    o->page = a.dest.page;
    o->fit = kFits[size_t(a.dest.fit)];
    o->left = a.dest.left;
    o->top = a.dest.top;
    o->right = a.dest.right;
    o->bottom = a.dest.bottom;
    o->zoom = a.dest.zoom;
    o->uri = a.uri.empty() ? nullptr : a.uri.c_str();
    o->file = a.file.empty() ? nullptr : a.file.c_str();
    o->name = a.name.empty() ? nullptr : a.name.c_str();
    o->new_window = a.newWindow;
}

// /QuadPoints are written in two orders: upper-left, upper-right, lower-left, lower-right (the common one),
// or counterclockwise from lower-left. The one whose diagonals bisect each other is taken.
void linkQuad(const double* p, lp_quad* o) {
    auto mid = [&](int a, int b, int k) { return (p[2 * a + k] + p[2 * b + k]) / 2; };
    const double z = std::abs(mid(0, 3, 0) - mid(1, 2, 0)) + std::abs(mid(0, 3, 1) - mid(1, 2, 1));
    const double c = std::abs(mid(0, 2, 0) - mid(1, 3, 0)) + std::abs(mid(0, 2, 1) - mid(1, 3, 1));
    static const int kZ[4] = {2, 3, 1, 0}, kC[4] = {0, 1, 2, 3};
    const int* m = c < z ? kC : kZ;
    double* d = &o->x0;
    for (int k = 0; k < 4; ++k) {
        d[2 * k] = p[2 * m[k]];
        d[2 * k + 1] = p[2 * m[k] + 1];
    }
}

bool inQuad(const lp_quad& q, double x, double y) {
    const double* v = &q.x0;
    int pos = 0, neg = 0;
    for (int k = 0; k < 4; ++k) {
        const double ax = v[2 * k], ay = v[2 * k + 1], bx = v[2 * ((k + 1) % 4)], by = v[2 * ((k + 1) % 4) + 1];
        const double cr = (bx - ax) * (y - ay) - (by - ay) * (x - ax);
        if (cr > 0) ++pos;
        else if (cr < 0) ++neg;
    }
    return pos == 0 || neg == 0;
}

int64_t fileData(lp_document* d, const EmbeddedFile& f, void* buf, size_t cap) {
    try {
        std::vector<uint8_t> data;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            if (!readEmbeddedFile(*d->doc, f, data)) return -1;
        }
        if (buf && cap) std::memcpy(buf, data.data(), std::min(cap, data.size()));
        return int64_t(data.size());
    } catch (...) {
        return -1;
    }
}

const PageLabels* labelsOf(lp_document* d) {
    std::lock_guard<std::mutex> ck(d->cacheMu);
    if (!d->labels) {
        std::shared_lock<std::shared_mutex> lk(d->use);
        d->labels = std::make_shared<PageLabels>(*d->doc);
    }
    return d->labels.get();  // alive as long as the document: a replaced one is kept in 'retired'
}

SearchOptions searchOptions(const lp_search_options* o) {
    SearchOptions so;
    if (o) {
        so.matchCase = o->match_case != 0;
        so.diacritics = o->match_diacritics != 0;
        so.wholeWord = o->whole_word != 0;
    }
    return so;
}

bool inRange(const lp_text* t, int i) { return t && i >= 0 && size_t(i) < t->t->chars().size(); }

}  // namespace

extern "C" {

lp_status lp_page_text(lp_page* page, lp_text** out) {
    if (!page || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    std::call_once(page->textOnce, [&] {
        if (!page->sink) return;
        page->text = std::make_shared<const TextPage>(*page->sink, &page->pd.ocgHidden);
        page->sink.reset();
    });
    if (!page->text) return fail(LP_ERR_UNSUPPORTED, "page loaded without text");
    auto t = std::make_unique<lp_text>();
    t->t = page->text;
    std::memcpy(t->box, page->page.box, sizeof t->box);
    t->rotate = page->page.rotate;
    t->page = page->index;
    page->doc->refs.fetch_add(1);
    t->doc = page->doc;
    *out = t.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_text_close(lp_text* t) { delete t; }

int lp_text_count(const lp_text* t) { return t ? int(std::min<size_t>(t->t->chars().size(), INT32_MAX)) : 0; }

void lp_text_char_init(lp_text_char* c) {
    if (!c) return;
    std::memset(c, 0, sizeof *c);
    c->size = sizeof *c;
}

lp_status lp_text_get_char(const lp_text* t, int i, lp_text_char* out) {
    if (!sized(out) || !inRange(t, i)) return fail(LP_ERR_ARGUMENT, "null argument, size too small or index out of range");
    const TextPage::Char& c = t->t->chars()[size_t(i)];
    out->code_point = uint32_t(c.u);
    toQuad(c.q, &out->quad);
    out->font_size = c.size;
    out->line = int(c.line);
    const Layout* lay = layoutOf(t);
    out->block = lay ? t->blockOf[size_t(i)] : -1;
    out->flags = (c.flags & kTextInvisible ? LP_CHAR_INVISIBLE : 0) | (c.flags & kTextSynthetic ? LP_CHAR_SYNTHETIC : 0);
    out->font = c.font;
    out->mcid = c.mcid;
    return LP_OK;
}

size_t lp_text_utf8(const lp_text* t, int i, int count, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!inRange(t, i) || count <= 0) return 0;
    try {
        std::string s = t->t->utf8(size_t(i), size_t(count));
        if (buf && cap) {
            size_t n = std::min(s.size(), cap - 1);
            while (n > 0 && n < s.size() && (uint8_t(s[n]) & 0xC0) == 0x80) --n;  // whole characters only
            std::memcpy(buf, s.data(), n);
            buf[n] = 0;
        }
        return s.size();
    } catch (...) {
        return 0;
    }
}

int lp_text_hit(const lp_text* t, double x, double y, double tol) {
    if (!t || !std::isfinite(x) || !std::isfinite(y)) return -1;
    return int(t->t->hit(x, y, std::isfinite(tol) ? std::max(0.0, tol) : 0.0));
}

int lp_text_word(const lp_text* t, int i, int* first) {
    if (first) *first = i;
    if (!inRange(t, i)) return 0;
    size_t f, n;
    t->t->word(size_t(i), f, n);
    if (first) *first = int(f);
    return int(n);
}

int lp_text_selection(const lp_text* t, int i, int count, lp_quad* quads, int cap) {
    if (!inRange(t, i) || count <= 0) return 0;
    try {
        std::vector<Quad> q;
        t->t->selection(size_t(i), size_t(count), q);
        for (int k = 0; quads && k < cap && size_t(k) < q.size(); ++k) toQuad(q[size_t(k)], &quads[k]);
        return int(q.size());
    } catch (...) {
        return 0;
    }
}

void lp_search_options_init(lp_search_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
}

int lp_text_find(const lp_text* t, const char* query, const lp_search_options* o, int start, int* mi, int* mc) {
    if (!t || !query || (o && !sized(o))) return 0;
    try {
        size_t f, n;
        if (!t->t->search(utf8ToUtf32(query, std::strlen(query)), searchOptions(o), size_t(std::max(0, start)), f, n))
            return 0;
        if (mi) *mi = int(f);
        if (mc) *mc = int(n);
        return 1;
    } catch (...) {
        return 0;
    }
}

}  // extern "C"

namespace {

template <class Found>
lp_status searchPages(lp_document* d, const char* query, const lp_search_options* o, int first, int last,
                      lp_cancel* cancel, Found&& found) {
    if (o && !sized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    LP_GUARD_BEGIN
    const std::u32string q = utf8ToUtf32(query, std::strlen(query));
    const SearchOptions so = searchOptions(o);
    const int n = int(std::min<size_t>(d->doc->pageCount(), INT32_MAX));
    if (last < 0 || last >= n) last = n - 1;
    for (int p = std::max(0, first); p <= last; ++p) {
        if (cancel && cancel->fired.load()) return fail(LP_ERR_CANCELLED, "cancelled");
        TextSink sink;
        PageDL pd;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            Page page = d->doc->page(size_t(p));
            if (!page.dict) continue;
            InterpOptions io;
            io.fonts = d->fonts.get();
            io.images = nullptr;  // text only: images are not decoded
            io.color = d->color.get();
            io.compact = true;
            io.cancel = cancel ? &cancel->fired : nullptr;
            io.text = &sink;
            io.strict = d->strict.load();
            io.defaultColorSpaces = !(d->compat.load() & LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
            if (!interpretPage(*d->doc, page, pd, io)) return fail(LP_ERR_CANCELLED, "cancelled");
        }
        TextPage tp(sink, &pd.ocgHidden);
        size_t at = 0, f, k;
        while (tp.search(q, so, at, f, k)) {
            if (found(p, tp, f, k)) return LP_OK;
            at = f + 1;
        }
    }
    return LP_OK;
    LP_GUARD_END
}

}  // namespace

extern "C" {

lp_status lp_document_search(lp_document* d, const char* query, const lp_search_options* o, int first, int last,
                             lp_search_found found, void* user, lp_cancel* cancel) {
    if (!d || !query || !found) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_REQUIRE_WHOLE(d);
    return searchPages(d, query, o, first, last, cancel, [&](int p, const TextPage&, size_t f, size_t k) {
        return found(user, p, int(f), int(k)) != 0;
    });
}

lp_status lp_document_search_snippets(lp_document* d, const char* query, const lp_search_options* o, int first,
                                      int last, int context, lp_search_snippet_found found, void* user,
                                      lp_cancel* cancel) {
    if (!d || !query || !found) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_REQUIRE_WHOLE(d);
    return searchPages(d, query, o, first, last, cancel, [&](int p, const TextPage& tp, size_t f, size_t k) {
        size_t at = 0, len = 0;
        const std::string s = tp.snippet(f, k, size_t(std::max(0, context)), at, len);
        return found(user, p, int(f), int(k), s.c_str(), int(at), int(len)) != 0;
    });
}




// ---------------------------------------------------------------- navigation

void lp_action_init(lp_action* a) {
    if (!a) return;
    std::memset(a, 0, sizeof *a);
    a->size = sizeof *a;
    a->page = -1;
    a->left = a->top = a->right = a->bottom = a->zoom = std::nan("");
}

void lp_outline_item_init(lp_outline_item* it) {
    if (!it) return;
    std::memset(it, 0, sizeof *it);
    it->size = sizeof *it;
    it->parent = it->next = -1;
}

void lp_link_init(lp_link* l) {
    if (!l) return;
    std::memset(l, 0, sizeof *l);
    l->size = sizeof *l;
}

lp_status lp_document_outline(lp_document* d, lp_outline** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto o = std::make_unique<lp_outline>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        o->items = readOutline(*d->doc);
    }
    *out = o.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_outline_close(lp_outline* o) { delete o; }

int lp_outline_count(const lp_outline* o) { return o ? int(o->items.size()) : 0; }

lp_status lp_outline_get(const lp_outline* o, int i, lp_outline_item* out) {
    if (!o || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or item size too small");
    if (i < 0 || size_t(i) >= o->items.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const OutlineItem& it = o->items[size_t(i)];
    out->title = it.title.c_str();
    out->depth = it.depth;
    out->parent = it.parent;
    out->next = it.next;
    out->child_count = it.children;
    out->open = it.open;
    out->bold = it.bold;
    out->italic = it.italic;
    for (int k = 0; k < 3; ++k) out->color[k] = it.color[k];
    return LP_OK;
}

lp_status lp_outline_action(const lp_outline* o, int i, lp_action* out) {
    if (!o || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or action size too small");
    if (i < 0 || size_t(i) >= o->items.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    toAction(o->items[size_t(i)].action, out);
    return LP_OK;
}

lp_status lp_page_links(const lp_page* pg, lp_links** out) {
    if (!pg || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    auto l = std::make_unique<lp_links>();
    {
        std::shared_lock<std::shared_mutex> lk(pg->doc->use);
        l->links = readLinks(*pg->doc->doc, pg->page.dict);
    }
    *out = l.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_links_close(lp_links* l) { delete l; }

int lp_links_count(const lp_links* l) { return l ? int(l->links.size()) : 0; }

lp_status lp_links_get(const lp_links* l, int i, lp_link* out) {
    if (!l || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or link size too small");
    if (i < 0 || size_t(i) >= l->links.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const Link& k = l->links[size_t(i)];
    out->x0 = k.rect[0];
    out->y0 = k.rect[1];
    out->x1 = k.rect[2];
    out->y1 = k.rect[3];
    out->quad_count = int(k.quads.size() / 8);
    return LP_OK;
}

lp_status lp_links_action(const lp_links* l, int i, lp_action* out) {
    if (!l || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or action size too small");
    if (i < 0 || size_t(i) >= l->links.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    toAction(l->links[size_t(i)].action, out);
    return LP_OK;
}

int lp_links_quads(const lp_links* l, int i, lp_quad* quads, int cap) {
    if (!l || i < 0 || size_t(i) >= l->links.size()) return 0;
    const std::vector<double>& q = l->links[size_t(i)].quads;
    const int n = int(q.size() / 8);
    for (int k = 0; quads && k < n && k < cap; ++k) linkQuad(&q[size_t(k) * 8], &quads[k]);
    return n;
}

int lp_links_hit(const lp_links* l, double x, double y) {
    if (!l || !std::isfinite(x) || !std::isfinite(y)) return -1;
    for (size_t i = l->links.size(); i-- > 0;) {
        const Link& k = l->links[i];
        if (k.quads.empty()) {
            if (x >= k.rect[0] && x <= k.rect[2] && y >= k.rect[1] && y <= k.rect[3]) return int(i);
            continue;
        }
        for (size_t j = 0; j + 8 <= k.quads.size(); j += 8) {
            lp_quad q;
            linkQuad(&k.quads[j], &q);
            if (inQuad(q, x, y)) return int(i);
        }
    }
    return -1;
}

lp_status lp_document_find_dest(lp_document* d, const char* name, lp_action* out) {
    if (!d || !name || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or action size too small");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    Action a;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        if (!findDest(*d->doc, name, a.dest)) return fail(LP_ERR_ARGUMENT, "destination not found");
    }
    a.kind = ActionKind::GoTo;
    toAction(a, out);
    return LP_OK;
    LP_GUARD_END
}

size_t lp_document_page_label(lp_document* d, int index, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!d) return 0;
    try {
        const PageLabels* pl = labelsOf(d);
        return pl ? copyOut(pl->label(index), buf, cap) : 0;
    } catch (...) {
        return 0;
    }
}

int lp_document_page_from_label(lp_document* d, const char* label) {
    if (!d || !label) return -1;
    try {
        const PageLabels* pl = labelsOf(d);
        if (!pl || pl->empty()) return -1;
        return pl->find(label, int(std::min<size_t>(d->doc->pageCount(), INT32_MAX)));
    } catch (...) {
        return -1;
    }
}

size_t lp_document_metadata(lp_document* d, const char* key, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!d || !key) return 0;
    try {
        std::string v;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            v = infoString(*d->doc, key);
        }
        return copyOut(v, buf, cap);
    } catch (...) {
        return 0;
    }
}

namespace {

// The fingerprint of 'n' bytes read through 'copy(offset, length, out)'.
void fingerprintOf(uint64_t n, const std::function<void(uint64_t, uint64_t, std::vector<uint8_t>&)>& copy,
                   char print[65]) {
    constexpr size_t kEnd = 64 * 1024, kSample = 4096, kSamples = 16;
    std::vector<uint8_t> in;
    in.reserve(16 + 2 * kEnd + kSamples * kSample);
    static const char tag[] = "LPF1";
    in.insert(in.end(), tag, tag + 4);
    for (int i = 0; i < 8; ++i) in.push_back(static_cast<uint8_t>(n >> (8 * i)));
    if (n <= 2 * kEnd + kSamples * kSample) {
        copy(0, n, in);
    } else {
        copy(0, kEnd, in);
        const uint64_t span = n - 2 * kEnd - kSample;
        for (size_t i = 0; i < kSamples; ++i) copy(kEnd + span * (2 * i + 1) / (2 * kSamples), kSample, in);
        copy(n - kEnd, kEnd, in);
    }
    uint8_t h[32];
    crypto::sha256(in.data(), in.size(), h);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) print[2 * i] = hex[h[i] >> 4], print[2 * i + 1] = hex[h[i] & 15];
    print[64] = 0;
}

}  // namespace

lp_status lp_document_fingerprint(lp_document* d, char out[65]) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    // The save lock first, as a save takes it before marking the fingerprint stale.
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::lock_guard<std::mutex> lk(d->printMu);
    if (!d->printValid) {
        const ByteSource& src = d->doc->source();
        const uint8_t* p = src.data();
        const uint64_t base = src.size();
        const std::string& tail = d->tail;
        // The file as it is now: the bytes opened, then those this session appended.
        auto copy = [&](uint64_t at, uint64_t len, std::vector<uint8_t>& in) {
            for (uint64_t end = at + len; at < end;) {
                if (at < base) {
                    const uint64_t k = std::min(end, base) - at;
                    in.insert(in.end(), p + at, p + at + k);
                    at += k;
                } else {
                    const uint64_t k = end - at;
                    in.insert(in.end(), tail.begin() + ptrdiff_t(at - base), tail.begin() + ptrdiff_t(at - base + k));
                    at += k;
                }
            }
        };
        fingerprintOf(base + tail.size(), copy, d->print);
        d->printValid = true;
    }
    std::memcpy(out, d->print, 65);
    return LP_OK;
    LP_GUARD_END
}

extern "C++" {
namespace {

// Why the document takes no edits or saves; null when it does.
// Permission bits (/P) an edit needs: either one.
constexpr uint32_t kMayAnnotate = 1u << 5, kMayFillForms = 1u << 8;
constexpr uint32_t kMayModify = 1u << 3, kMayAssemble = 1u << 10;  // pages, outline

// Why the document takes no edits that need 'needs', or (needs 0) no incremental update; null when it does.
// A damaged file takes edits, saved as a copy (lp_document_save_copy) and not appended to.
const char* notEditable(lp_document* d, uint32_t needs = 0) {
    Document& doc = *d->doc;
    const uint32_t p = uint32_t(doc.permissions());
    if (needs && !(p & needs))
        return needs & kMayFillForms ? "the document's permissions do not allow filling in forms"
                                     : "the document's permissions do not allow changing annotations";
    if (needs) return nullptr;
    if (doc.repaired() || doc.repairCount(Repair::XrefDamaged) || doc.repairCount(Repair::XrefOffset) ||
        doc.repairCount(Repair::Truncated) || doc.startXref() == 0 || doc.trailer().t != ObjType::Dct)
        return "the file is damaged: an incremental update would not be valid (save a copy)";
    return nullptr;
}

std::string randomHex(size_t bytes) {
    static thread_local std::mt19937_64 rng{std::random_device{}() ^ uint64_t(std::time(nullptr))};
    static const char hex[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < bytes; ++i) {
        const unsigned v = unsigned(rng() & 0xff);
        s += hex[v >> 4];
        s += hex[v & 15];
    }
    return s;
}

std::string pdfDateNow() {
    const std::time_t t = std::time(nullptr);
    std::tm u{};
#ifdef _WIN32
    gmtime_s(&u, &t);
#else
    gmtime_r(&t, &u);
#endif
    char b[96];
    std::snprintf(b, sizeof b, "D:%04d%02d%02d%02d%02d%02dZ", std::clamp(u.tm_year + 1900, 0, 9999), u.tm_mon + 1,
                  u.tm_mday, u.tm_hour, u.tm_min, u.tm_sec);
    return b;
}

// A literal or hex string's bytes.
std::string stringBytes(const Obj& o) {
    std::string t;
    if (o.t == ObjType::Str) decodeLiteral(o.str(), t);
    else if (o.t == ObjType::HexStr) decodeHex(o.str(), t);
    return t;
}

Obj numArray(std::initializer_list<double> v, std::pmr::memory_resource* mr) {
    Array* a = newArray(mr);
    for (double x : v) a->v.push_back(makeReal(x));
    return makeArray(a);
}

// The page's annotation references, and where the array lives (its object number; 0: direct or absent).
std::vector<Obj> pageAnnots(Document& doc, const Dict* page, uint32_t& arrayNum) {
    std::vector<Obj> out;
    arrayNum = 0;
    const Obj* a = page->get("Annots");
    if (!a) return out;
    if (a->t == ObjType::Ref) arrayNum = a->ref.num;
    const Obj av = doc.resolve(*a);
    if (av.t == ObjType::Arr) out.assign(av.a->v.begin(), av.a->v.end());
    return out;
}

// Publishes the page's new annotation array: under its own number when it has one, else in a new object that
// a new page dictionary points to. Called with the document's edit lock held.
void setPageAnnots(Document& doc, RefId pageRef, const Dict* page, uint32_t arrayNum, const std::vector<Obj>& refs) {
    std::pmr::memory_resource* mr = doc.arena();
    Array* a = newArray(mr);
    a->v.assign(refs.begin(), refs.end());
    if (arrayNum) {
        doc.setObject(arrayNum, makeArray(a));
        return;
    }
    const uint32_t n = doc.newObjectNumber();
    doc.setObject(n, makeArray(a));
    Dict* pd = newDict(mr);
    pd->v.assign(page->v.begin(), page->v.end());
    dictSet(*pd, "Annots", makeRef(n, 0));
    doc.setObject(pageRef.num, makeDict(pd));
}

// The annotation of 'page' named 'id' (/NM): its reference and dictionary.
// True when the annotation is grouped with the one numbered 'num' (/IRT to it, /RT /Group).
bool groupedWith(Document& doc, const Dict* ad, uint32_t num) {
    const Obj* irt = ad ? ad->get("IRT") : nullptr;
    const Obj* rt = ad ? ad->get("RT") : nullptr;
    return irt && irt->t == ObjType::Ref && irt->ref.num == num && rt && doc.resolve(*rt).isName("Group");
}

bool findAnnot(Document& doc, const Dict* page, const char* id, Obj& ref, const Dict*& dict) {
    uint32_t arrayNum;
    for (const Obj& r : pageAnnots(doc, page, arrayNum)) {
        const Dict* ad = doc.dictOf(r);
        if (!ad) continue;
        const Obj* nm = ad->get("NM");
        if (nm && stringBytes(doc.resolve(*nm)) == id) {
            ref = r;
            dict = ad;
            return true;
        }
    }
    return false;
}

struct InkPoints {
    std::vector<std::vector<float>> xy, w;  // per stroke: points, and widths (empty: the style width)
};

// The ink annotation's appearance and dictionary entries, published as new objects; returns the dictionary.
// Called with the document's edit lock held.
Dict* buildInk(Document& doc, const InkPoints& pts, const lp_ink_style& st, RefId pageRef, const Dict* base,
               const std::string& id) {
    std::pmr::memory_resource* mr = doc.arena();
    std::vector<InkStroke> strokes(pts.xy.size());
    for (size_t i = 0; i < pts.xy.size(); ++i)
        strokes[i] = {pts.xy[i].data(), pts.w[i].empty() ? nullptr : pts.w[i].data(), int(pts.xy[i].size() / 2)};
    InkStyle is{{st.color[0], st.color[1], st.color[2]}, st.width};
    const InkAppearance ap = inkAppearance(strokes.data(), int(strokes.size()), is);
    const double* bb = ap.bbox;
    auto bytes = [&](const std::string& t) {
        auto* p = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(t.size(), 1), 1));
        std::memcpy(p, t.data(), t.size());
        return p;
    };
    // The strokes drawn opaque in a transparency group, composited with the opacity and blend mode as a whole.
    Dict* inner = newDict(mr);
    dictSet(*inner, "Type", makeName("XObject", mr));
    dictSet(*inner, "Subtype", makeName("Form", mr));
    dictSet(*inner, "BBox", numArray({bb[0], bb[1], bb[2], bb[3]}, mr));
    Dict* grp = newDict(mr);
    dictSet(*grp, "S", makeName("Transparency", mr));
    dictSet(*inner, "Group", makeDict(grp));
    const uint32_t innerNum = doc.newObjectNumber();
    doc.setObject(innerNum, makeStream(inner, bytes(ap.content), ap.content.size(), mr));

    const float a = std::clamp(st.opacity, 0.f, 1.f);
    Dict* gs = newDict(mr);
    dictSet(*gs, "CA", makeReal(a));
    dictSet(*gs, "ca", makeReal(a));
    dictSet(*gs, "BM", makeName(st.blend == LP_INK_MULTIPLY ? "Multiply" : "Normal", mr));
    Dict* gsd = newDict(mr);
    dictSet(*gsd, "G", makeDict(gs));
    Dict* xo = newDict(mr);
    dictSet(*xo, "I", makeRef(innerNum, 0));
    Dict* res = newDict(mr);
    dictSet(*res, "ExtGState", makeDict(gsd));
    dictSet(*res, "XObject", makeDict(xo));
    Dict* outer = newDict(mr);
    dictSet(*outer, "Type", makeName("XObject", mr));
    dictSet(*outer, "Subtype", makeName("Form", mr));
    dictSet(*outer, "BBox", numArray({bb[0], bb[1], bb[2], bb[3]}, mr));
    dictSet(*outer, "Resources", makeDict(res));
    static const std::string kOuter = "/G gs /I Do";
    const uint32_t outerNum = doc.newObjectNumber();
    doc.setObject(outerNum, makeStream(outer, bytes(kOuter), kOuter.size(), mr));

    Dict* d = newDict(mr);
    if (base) d->v.assign(base->v.begin(), base->v.end());
    dictSet(*d, "Type", makeName("Annot", mr));
    dictSet(*d, "Subtype", makeName("Ink", mr));
    dictSet(*d, "Rect", numArray({bb[0], bb[1], bb[2], bb[3]}, mr));
    Array* list = newArray(mr);
    Array* wlist = newArray(mr);
    bool anyWidths = false;
    for (size_t i = 0; i < pts.xy.size(); ++i) {
        Array* s1 = newArray(mr);
        for (float v : pts.xy[i]) s1->v.push_back(makeReal(v));
        list->v.push_back(makeArray(s1));
        Array* w1 = newArray(mr);
        for (float v : pts.w[i]) w1->v.push_back(makeReal(v / st.width));
        anyWidths = anyWidths || !pts.w[i].empty();
        wlist->v.push_back(makeArray(w1));
    }
    dictSet(*d, "InkList", makeArray(list));
    // Pen pressure as widths relative to /BS /W, one list per stroke (empty: constant width).
    if (anyWidths) dictSet(*d, "LPWidths", makeArray(wlist));
    else if (d->get("LPWidths")) dictSet(*d, "LPWidths", makeArray(newArray(mr)));
    dictSet(*d, "C", numArray({st.color[0], st.color[1], st.color[2]}, mr));
    dictSet(*d, "CA", makeReal(a));
    Dict* bs = newDict(mr);
    dictSet(*bs, "W", makeReal(st.width));
    dictSet(*d, "BS", makeDict(bs));
    if (!d->get("F")) dictSet(*d, "F", makeInt(LP_ANNOT_PRINT));
    dictSet(*d, "NM", makeString(id, mr));
    const std::string now = pdfDateNow();
    dictSet(*d, "M", makeString(now, mr));
    if (!d->get("CreationDate")) dictSet(*d, "CreationDate", makeString(now, mr));
    dictSet(*d, "P", makeRef(pageRef.num, pageRef.gen));
    Dict* apd = newDict(mr);
    dictSet(*apd, "N", makeRef(outerNum, 0));
    dictSet(*d, "AP", makeDict(apd));
    return d;
}

// An ink annotation's strokes, widths absolute for 'width' (pen pressure is stored relative to /BS /W). False when
// it is no ink annotation with points.
bool inkPointsOf(Document& doc, const Dict* ad, float width, InkPoints& pts) {
    const Obj* sub = ad->get("Subtype");
    const Obj list = ad->get("InkList") ? doc.resolve(*ad->get("InkList")) : Obj();
    if (!sub || !sub->isName("Ink") || list.t != ObjType::Arr) return false;
    const Obj wl = ad->get("LPWidths") ? doc.resolve(*ad->get("LPWidths")) : Obj();
    for (size_t i = 0; i < list.a->v.size(); ++i) {
        const Obj sv = doc.resolve(list.a->v[i]);
        if (sv.t != ObjType::Arr) continue;
        std::vector<float> xy;
        for (const Obj& v : sv.a->v) xy.push_back(float(doc.resolve(v).num()));
        if (xy.size() < 2) continue;
        xy.resize(xy.size() & ~size_t(1));
        std::vector<float> w;
        const Obj wv = wl.t == ObjType::Arr && i < wl.a->v.size() ? doc.resolve(wl.a->v[i]) : Obj();
        if (wv.t == ObjType::Arr && wv.a->v.size() == xy.size() / 2)
            for (const Obj& v : wv.a->v) w.push_back(float(doc.resolve(v).num()) * width);
        pts.xy.push_back(std::move(xy));
        pts.w.push_back(std::move(w));
    }
    return !pts.xy.empty();
}

bool validStyle(const lp_ink_style* st) {
    return st && st->size >= sizeof(lp_ink_style) && st->width > 0 && std::isfinite(st->width) &&
           std::isfinite(st->opacity) && std::isfinite(st->color[0]) && std::isfinite(st->color[1]) &&
           std::isfinite(st->color[2]) && (st->blend == LP_INK_NORMAL || st->blend == LP_INK_MULTIPLY);
}

// Common checks of an edit of 'page'; on success 'pageRef' and 'dict' are the page's.
lp_status editTarget(lp_document* d, int page, RefId& pageRef, const Dict*& dict) {
    if (const char* why = notEditable(d, kMayAnnotate)) return fail(LP_ERR_READ_ONLY, why);
    if (page < 0 || size_t(page) >= d->pageGenCount.load() || size_t(page) >= d->doc->pageCount())
        return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (!d->doc->pageRef(size_t(page), pageRef)) return fail(LP_ERR_UNSUPPORTED, "the page is not an indirect object");
    dict = d->doc->dictOf(makeRef(pageRef.num, pageRef.gen));
    if (!dict) return fail(LP_ERR_FORMAT, "page not found");
    return LP_OK;
}

constexpr size_t kMaxUndo = 10000;

// One edit, made with the edit lock and saveMu held: kept for undo when committed, otherwise rolled back.
class EditStep {
public:
    EditStep(lp_document* d, std::vector<int> touched) : d_(d), pages(std::move(touched)) { d->doc->beginStep(); }
    EditStep(const EditStep&) = delete;
    EditStep& operator=(const EditStep&) = delete;
    void commit() { ok_ = true; }
    ~EditStep() {
        try {
            std::vector<Document::Prior> priors = d_->doc->endStep();
            if (priors.empty()) return;
            if (!ok_) {
                d_->doc->restore(priors);
                return;
            }
            d_->redo.clear();
            d_->undo.push_back({std::move(priors), std::move(pages), tree});
            if (d_->undo.size() > kMaxUndo) d_->undo.erase(d_->undo.begin());
        } catch (...) {
        }
    }

private:
    lp_document* d_;
    bool ok_ = false;

public:
    std::vector<int> pages;
    bool tree = false;  // see lp_document::Step
};

void edited(lp_document* d, int page) {
    if (std::atomic<uint64_t>* g = genOf(d, page)) g->fetch_add(1, std::memory_order_acq_rel);
    d->gen.fetch_add(1, std::memory_order_acq_rel);
    d->dirty.store(true, std::memory_order_release);
}

}  // namespace
}  // extern "C++"

void lp_ink_style_init(lp_ink_style* st) {
    if (!st) return;
    std::memset(st, 0, sizeof *st);
    st->size = sizeof *st;
    st->width = 2;
    st->opacity = 1;
    st->blend = LP_INK_NORMAL;
}

lp_status lp_document_add_ink(lp_document* d, int page, const lp_ink_stroke* strokes, int count,
                              const lp_ink_style* style, char* id, size_t idCap) {
    if (!d || !strokes || count <= 0 || !validStyle(style)) return fail(LP_ERR_ARGUMENT, "null argument or bad style");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    InkPoints pts;
    for (int i = 0; i < count; ++i) {
        const lp_ink_stroke& k = strokes[i];
        if (!k.points || k.count <= 0) return fail(LP_ERR_ARGUMENT, "a stroke without points");
        pts.xy.emplace_back(k.points, k.points + 2 * size_t(k.count));
        pts.w.emplace_back();
        if (k.widths) pts.w.back().assign(k.widths, k.widths + k.count);
        for (float v : pts.xy.back())
            if (!std::isfinite(v)) return fail(LP_ERR_ARGUMENT, "a point is not finite");
    }
    std::lock_guard<std::mutex> sk(d->saveMu);  // edits and saves one at a time
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::string name;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj r;
        const Dict* found;
        do name = "lp-" + randomHex(8);
        while (findAnnot(doc, pd, name.c_str(), r, found));
        Dict* ad = buildInk(doc, pts, *style, pref, nullptr, name);
        const uint32_t an = doc.newObjectNumber();
        doc.setObject(an, makeDict(ad));
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        refs.push_back(makeRef(an, 0));
        setPageAnnots(doc, pref, pd, arrayNum, refs);
        step.commit();
    }
    edited(d, page);
    if (id && idCap) {
        const size_t k = std::min(idCap - 1, name.size());
        std::memcpy(id, name.data(), k);
        id[k] = 0;
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_set_ink_style(lp_document* d, int page, const char* id, const lp_ink_style* style) {
    if (!d || !id || !validStyle(style)) return fail(LP_ERR_ARGUMENT, "null argument or bad style");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        const Obj* sub = ad->get("Subtype");
        if (!sub || !sub->isName("Ink")) return fail(LP_ERR_ARGUMENT, "not an ink annotation");
        InkPoints pts;
        if (!inkPointsOf(doc, ad, style->width, pts)) return fail(LP_ERR_FORMAT, "the ink annotation has no points");
        doc.setObject(ref.ref.num, makeDict(buildInk(doc, pts, *style, pref, ad, id)));
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_delete_annot(lp_document* d, int page, const char* id) {
    if (!d || !id) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        // Its popup goes with it.
        const Obj* popup = ad->get("Popup");
        auto same = [](const Obj& a, const Obj& b) {
            return a.t == ObjType::Ref && b.t == ObjType::Ref && a.ref.num == b.ref.num;
        };
        std::vector<Obj> keep;
        for (const Obj& r : refs) {
            if (ref.t == ObjType::Ref ? same(r, ref) : doc.dictOf(r) == ad) continue;
            if (popup && same(r, *popup)) continue;
            // Annotations grouped with it (a replace's struck-out text) go too.
            if (ref.t == ObjType::Ref && groupedWith(doc, doc.dictOf(r), ref.ref.num)) continue;
            keep.push_back(r);
        }
        setPageAnnots(doc, pref, pd, arrayNum, keep);
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

extern "C++" {
namespace {

struct KindInfo {
    int kind;
    MarkupKind core;
    const char* subtype;
};
const KindInfo kMarkupKinds[] = {
    {LP_MARKUP_HIGHLIGHT, MarkupKind::Highlight, "Highlight"}, {LP_MARKUP_UNDERLINE, MarkupKind::Underline, "Underline"},
    {LP_MARKUP_STRIKEOUT, MarkupKind::StrikeOut, "StrikeOut"}, {LP_MARKUP_SQUIGGLY, MarkupKind::Squiggly, "Squiggly"},
    {LP_MARKUP_NOTE, MarkupKind::Note, "Text"},                {LP_MARKUP_FREE_TEXT, MarkupKind::FreeText, "FreeText"},
    {LP_MARKUP_LINE, MarkupKind::Line, "Line"},                {LP_MARKUP_SQUARE, MarkupKind::Square, "Square"},
    {LP_MARKUP_CIRCLE, MarkupKind::Circle, "Circle"},          {LP_MARKUP_POLYGON, MarkupKind::Polygon, "Polygon"},
    {LP_MARKUP_POLYLINE, MarkupKind::PolyLine, "PolyLine"},    {LP_MARKUP_STAMP, MarkupKind::Stamp, "Stamp"},
    {LP_MARKUP_CARET, MarkupKind::Caret, "Caret"},             {LP_MARKUP_REPLACE, MarkupKind::Caret, "Caret"},
    {LP_MARKUP_TAPE, MarkupKind::Square, "Square"}};

const KindInfo* kindInfo(int kind) {
    for (const KindInfo& k : kMarkupKinds)
        if (k.kind == kind) return &k;
    return nullptr;
}

const char* const kLineEnds[] = {"None", "OpenArrow", "ClosedArrow", "Circle", "Square"};

// A text string: PDFDocEncoding-safe ASCII as a literal, anything else as UTF-16BE with a byte order mark.
Obj textObj(std::string_view utf8, std::pmr::memory_resource* mr) {
    bool ascii = true;
    for (char c : utf8) ascii = ascii && static_cast<unsigned char>(c) < 0x80;
    if (ascii) return makeString(utf8, mr);
    std::string b = "\xFE\xFF";
    for (size_t i = 0; i < utf8.size();) {
        const unsigned char c = static_cast<unsigned char>(utf8[i]);
        const int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        uint32_t cp = 0xFFFD;
        if (len && i + size_t(len) <= utf8.size()) {
            cp = len == 1 ? c : len == 2 ? c & 0x1F : len == 3 ? c & 0x0F : c & 0x07;
            for (int k = 1; k < len; ++k) cp = cp << 6 | (static_cast<unsigned char>(utf8[i + size_t(k)]) & 0x3F);
            i += size_t(len);
        } else {
            ++i;
        }
        auto unit = [&](uint32_t u) {
            b += char(u >> 8);
            b += char(u & 0xFF);
        };
        if (cp >= 0x10000 && cp <= 0x10FFFF) {
            cp -= 0x10000;
            unit(0xD800 + (cp >> 10));
            unit(0xDC00 + (cp & 0x3FF));
        } else {
            unit(cp > 0xFFFF ? 0xFFFD : cp);
        }
    }
    return makeHexString(b, mr);
}

void dictErase(Dict& d, std::initializer_list<std::string_view> keys) {
    d.v.erase(std::remove_if(d.v.begin(), d.v.end(),
                             [&](const auto& e) { return std::find(keys.begin(), keys.end(), e.first) != keys.end(); }),
              d.v.end());
}

// The appearance as two forms: the marks drawn opaque in a transparency group, composited with the opacity
// and blend mode as a whole. Returns the outer form's object number. Called with the edit lock held.
uint32_t appearanceForms(Document& doc, const std::string& content, const double* bb, float opacity, bool multiply,
                         bool font) {
    std::pmr::memory_resource* mr = doc.arena();
    auto bytes = [&](const std::string& t) {
        auto* p = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(t.size(), 1), 1));
        std::memcpy(p, t.data(), t.size());
        return p;
    };
    Dict* inner = newDict(mr);
    dictSet(*inner, "Type", makeName("XObject", mr));
    dictSet(*inner, "Subtype", makeName("Form", mr));
    dictSet(*inner, "BBox", numArray({bb[0], bb[1], bb[2], bb[3]}, mr));
    Dict* grp = newDict(mr);
    dictSet(*grp, "S", makeName("Transparency", mr));
    dictSet(*inner, "Group", makeDict(grp));
    if (font) {
        Dict* f = newDict(mr);
        dictSet(*f, "Type", makeName("Font", mr));
        dictSet(*f, "Subtype", makeName("Type1", mr));
        dictSet(*f, "BaseFont", makeName("Helvetica", mr));
        dictSet(*f, "Encoding", makeName("WinAnsiEncoding", mr));
        Dict* fonts = newDict(mr);
        dictSet(*fonts, "Helv", makeDict(f));
        Dict* res = newDict(mr);
        dictSet(*res, "Font", makeDict(fonts));
        dictSet(*inner, "Resources", makeDict(res));
    }
    const uint32_t innerNum = doc.newObjectNumber();
    doc.setObject(innerNum, makeStream(inner, bytes(content), content.size(), mr));
    const float a = std::isfinite(opacity) ? std::clamp(opacity, 0.f, 1.f) : 1.f;
    Dict* gs = newDict(mr);
    dictSet(*gs, "CA", makeReal(a));
    dictSet(*gs, "ca", makeReal(a));
    dictSet(*gs, "BM", makeName(multiply ? "Multiply" : "Normal", mr));
    Dict* gsd = newDict(mr);
    dictSet(*gsd, "G", makeDict(gs));
    Dict* xo = newDict(mr);
    dictSet(*xo, "I", makeRef(innerNum, 0));
    Dict* res = newDict(mr);
    dictSet(*res, "ExtGState", makeDict(gsd));
    dictSet(*res, "XObject", makeDict(xo));
    Dict* outer = newDict(mr);
    dictSet(*outer, "Type", makeName("XObject", mr));
    dictSet(*outer, "Subtype", makeName("Form", mr));
    dictSet(*outer, "BBox", numArray({bb[0], bb[1], bb[2], bb[3]}, mr));
    dictSet(*outer, "Resources", makeDict(res));
    static const std::string kOuter = "/G gs /I Do";
    const uint32_t outerNum = doc.newObjectNumber();
    doc.setObject(outerNum, makeStream(outer, bytes(kOuter), kOuter.size(), mr));
    return outerNum;
}

bool finiteColour(const float* c) { return std::isfinite(c[0]) && std::isfinite(c[1]) && std::isfinite(c[2]); }

// The core description of a markup; false when the C one is not valid.
bool toSpec(const lp_markup* m, MarkupSpec& s, const KindInfo*& info) {
    if (!m || m->size < offsetof(lp_markup, intent) || !(info = kindInfo(m->kind))) return false;
    const bool v2 = m->size >= sizeof(lp_markup);
    const int intent = v2 ? m->intent : LP_FREE_TEXT_BOX, align = v2 ? m->align : LP_ALIGN_LEFT;
    if (intent < LP_FREE_TEXT_BOX || intent > LP_FREE_TEXT_CALLOUT || align < LP_ALIGN_LEFT || align > LP_ALIGN_RIGHT)
        return false;
    if (!finiteColour(m->color) || (m->has_fill && !finiteColour(m->fill)) || !std::isfinite(m->opacity) ||
        !std::isfinite(m->width) || m->width < 0 || !std::isfinite(m->font_size))
        return false;
    if (m->line_start < 0 || m->line_start > LP_LINE_END_SQUARE || m->line_end < 0 || m->line_end > LP_LINE_END_SQUARE)
        return false;
    s.kind = info->core;
    if (m->quads && m->quad_count > 0) {
        if (m->quad_count > (1 << 16)) return false;
        for (int i = 0; i < m->quad_count; ++i) {
            const double* q = &m->quads[i].x0;
            // lp_quad: bottom-left, bottom-right, top-right, top-left, as the core takes them.
            s.quads.insert(s.quads.end(), q, q + 8);
        }
    }
    if (m->points && m->point_count > 0) {
        if (m->point_count > (1 << 16)) return false;
        s.points.assign(m->points, m->points + 2 * size_t(m->point_count));
    }
    s.rect[0] = std::min(m->x0, m->x1);
    s.rect[1] = std::min(m->y0, m->y1);
    s.rect[2] = std::max(m->x0, m->x1);
    s.rect[3] = std::max(m->y0, m->y1);
    std::copy(m->color, m->color + 3, s.color);
    s.width = m->width;
    s.hasFill = m->has_fill != 0;
    if (s.hasFill) std::copy(m->fill, m->fill + 3, s.fill);
    s.lineStart = LineEnd(m->line_start);
    s.lineEnd = LineEnd(m->line_end);
    s.fontSize = m->font_size > 0 ? m->font_size : 12;
    if (m->text) s.text = toWinAnsi(m->text);
    if (s.kind == MarkupKind::FreeText) {
        s.intent = FreeTextIntent(intent);
        s.align = align;
        if (s.intent == FreeTextIntent::Callout) {
            if (s.points.size() != 2 && s.points.size() != 4) return false;  // the tip, and a knee
        } else {
            s.points.clear();
        }
    }
    if (s.kind == MarkupKind::Caret) {
        if (s.quads.size() < 8) return false;
        s.points = caretAfter(&s.quads[s.quads.size() - 8]);
    }
    if (m->kind == LP_MARKUP_TAPE) {  // all colour, no border
        s.hasFill = true;
        std::copy(m->color, m->color + 3, s.fill);
        s.width = 0;
    }
    return true;
}

// The annotation's dictionary with its new appearance; 'base' (an existing one) keeps its other entries.
// Null when the markup cannot be drawn. Called with the edit lock held.
Dict* buildMarkup(Document& doc, const MarkupSpec& s, const KindInfo& info, const lp_markup& m, RefId pageRef,
                  const Dict* base, const std::string& id) {
    MarkupAppearance ap;
    if (!markupAppearance(s, ap)) return nullptr;
    std::pmr::memory_resource* mr = doc.arena();
    const bool tape = m.kind == LP_MARKUP_TAPE;
    const float opacity = tape ? 1.f : m.opacity;  // tape hides what is under it
    const uint32_t apNum = appearanceForms(doc, ap.content, ap.bbox, opacity, s.kind == MarkupKind::Highlight,
                                           ap.usesFont);
    Dict* d = newDict(mr);
    if (base) d->v.assign(base->v.begin(), base->v.end());
    dictErase(*d, {"QuadPoints", "L", "Vertices", "IC", "LE", "DA", "DS", "RC", "AS", "BE", "CL", "RD", "IT", "Q", "Sy", kTapeKey});
    dictSet(*d, "Type", makeName("Annot", mr));
    if (tape) dictSet(*d, kTapeKey, makeBool(true));
    dictSet(*d, "Subtype", makeName(info.subtype, mr));
    const double* bb = ap.bbox;
    const bool callout = s.kind == MarkupKind::FreeText && s.intent == FreeTextIntent::Callout;
    if (!callout && (s.kind == MarkupKind::FreeText || s.kind == MarkupKind::Stamp || s.kind == MarkupKind::Square ||
                     s.kind == MarkupKind::Circle))
        dictSet(*d, "Rect", numArray({s.rect[0], s.rect[1], s.rect[2], s.rect[3]}, mr));
    else
        dictSet(*d, "Rect", numArray({bb[0], bb[1], bb[2], bb[3]}, mr));
    switch (s.kind) {
        case MarkupKind::Highlight:
        case MarkupKind::Underline:
        case MarkupKind::StrikeOut:
        case MarkupKind::Squiggly: {
            // Upper-left, upper-right, lower-left, lower-right: the order most readers expect.
            Array* a = newArray(mr);
            for (size_t i = 0; i + 8 <= s.quads.size(); i += 8)
                for (int k : {3, 2, 0, 1}) {
                    a->v.push_back(makeReal(s.quads[i + 2 * size_t(k)]));
                    a->v.push_back(makeReal(s.quads[i + 2 * size_t(k) + 1]));
                }
            dictSet(*d, "QuadPoints", makeArray(a));
            break;
        }
        case MarkupKind::Note:
            dictSet(*d, "Name", makeName("Comment", mr));
            if (!d->get("Open")) dictSet(*d, "Open", makeBool(false));
            break;
        case MarkupKind::FreeText: {
            char da[128];
            std::snprintf(da, sizeof da, "/Helv %g Tf %g %g %g rg", double(s.fontSize), double(s.color[0]),
                          double(s.color[1]), double(s.color[2]));
            dictSet(*d, "DA", makeString(da, mr));
            if (s.align) dictSet(*d, "Q", makeInt(s.align));
            if (s.intent == FreeTextIntent::Typewriter) dictSet(*d, "IT", makeName("FreeTextTypeWriter", mr));
            if (callout) {
                dictSet(*d, "IT", makeName("FreeTextCallout", mr));
                Array* cl = newArray(mr);
                for (double v : calloutLine(s)) cl->v.push_back(makeReal(v));
                dictSet(*d, "CL", makeArray(cl));
                dictSet(*d, "LE", makeName(kLineEnds[int(s.lineStart)], mr));
                dictSet(*d, "RD", numArray({s.rect[0] - bb[0], s.rect[1] - bb[1], bb[2] - s.rect[2], bb[3] - s.rect[3]}, mr));
            }
            break;
        }
        case MarkupKind::Caret:
            dictSet(*d, "Sy", makeName("None", mr));
            break;
        case MarkupKind::Line:
            dictSet(*d, "L", numArray({s.points[0], s.points[1], s.points[2], s.points[3]}, mr));
            break;
        case MarkupKind::Polygon:
        case MarkupKind::PolyLine: {
            Array* a = newArray(mr);
            for (double v : s.points) a->v.push_back(makeReal(v));
            dictSet(*d, "Vertices", makeArray(a));
            break;
        }
        case MarkupKind::Stamp: {
            std::string name;  // from the first line: "Not Approved" is /NotApproved
            for (char c : s.text.substr(0, s.text.find('\n')))
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) name += c;
            dictSet(*d, "Name", makeName(name.empty() ? "Draft" : name, mr));
            break;
        }
        default: break;
    }
    if (s.kind == MarkupKind::Line || s.kind == MarkupKind::PolyLine) {
        Array* le = newArray(mr);
        le->v.push_back(makeName(kLineEnds[int(s.lineStart)], mr));
        le->v.push_back(makeName(kLineEnds[int(s.lineEnd)], mr));
        dictSet(*d, "LE", makeArray(le));
    }
    if (s.hasFill) dictSet(*d, "IC", numArray({s.fill[0], s.fill[1], s.fill[2]}, mr));
    dictSet(*d, "C", numArray({s.color[0], s.color[1], s.color[2]}, mr));
    dictSet(*d, "CA", makeReal(std::clamp(opacity, 0.f, 1.f)));
    Dict* bs = newDict(mr);
    dictSet(*bs, "W", makeReal(s.width));
    dictSet(*d, "BS", makeDict(bs));
    // Free text shows its text, which is its /Contents; a caret's text is what to put in; other kinds carry the
    // comment.
    if (s.kind == MarkupKind::FreeText || s.kind == MarkupKind::Caret) {
        if (m.text && *m.text) dictSet(*d, "Contents", textObj(m.text, mr));
        else dictErase(*d, {"Contents"});
    } else if (m.contents) {
        if (*m.contents) dictSet(*d, "Contents", textObj(m.contents, mr));
        else dictErase(*d, {"Contents"});
    }
    if (m.author) dictSet(*d, "T", textObj(m.author, mr));
    if (!d->get("F")) dictSet(*d, "F", makeInt(LP_ANNOT_PRINT));
    dictSet(*d, "NM", makeString(id, mr));
    const std::string now = pdfDateNow();
    dictSet(*d, "M", makeString(now, mr));
    if (!d->get("CreationDate")) dictSet(*d, "CreationDate", makeString(now, mr));
    dictSet(*d, "P", makeRef(pageRef.num, pageRef.gen));
    Dict* apd = newDict(mr);
    dictSet(*apd, "N", makeRef(apNum, 0));
    dictSet(*d, "AP", makeDict(apd));
    return d;
}

// The struck-out text of a replace: a strike-out grouped with its caret (an), drawn from the same markup.
Dict* replaceStrike(Document& doc, const MarkupSpec& spec, const lp_markup& m, RefId pageRef, uint32_t an,
                    const Dict* base, const std::string& id) {
    MarkupSpec ss = spec;
    ss.kind = MarkupKind::StrikeOut;
    ss.points.clear();
    ss.text.clear();
    lp_markup sm = m;
    sm.kind = LP_MARKUP_STRIKEOUT;
    sm.text = nullptr;
    sm.contents = nullptr;
    Dict* d = buildMarkup(doc, ss, *kindInfo(LP_MARKUP_STRIKEOUT), sm, pageRef, base, id);
    if (!d) return nullptr;
    std::pmr::memory_resource* mr = doc.arena();
    dictSet(*d, "IRT", makeRef(an, 0));
    dictSet(*d, "RT", makeName("Group", mr));
    return d;
}

// A free text annotation's description, read back from its dictionary (to draw it again with other text).
// 'points' keeps a callout's tip and knee, which m.points then shows.
void freeTextSpec(Document& doc, const Dict* ad, lp_markup& m, std::vector<float>& points) {
    lp_markup_init(&m, LP_MARKUP_FREE_TEXT);
    auto nums = [&](const char* k, std::vector<double>& out) {
        out.clear();
        const Obj* o = ad->get(k);
        const Obj a = o ? doc.resolve(*o) : Obj();
        if (a.t == ObjType::Arr)
            for (const Obj& v : a.a->v) out.push_back(doc.resolve(v).num());
    };
    std::vector<double> v, v2;
    nums("Rect", v);
    if (v.size() == 4) m.x0 = v[0], m.y0 = v[1], m.x1 = v[2], m.y1 = v[3];
    nums("C", v);
    if (v.size() == 3) m.color[0] = float(v[0]), m.color[1] = float(v[1]), m.color[2] = float(v[2]);
    nums("IC", v);
    if (v.size() == 3) m.has_fill = 1, m.fill[0] = float(v[0]), m.fill[1] = float(v[1]), m.fill[2] = float(v[2]);
    if (const Obj* bs = ad->get("BS"); bs && doc.resolve(*bs).t == ObjType::Dct)
        if (const Obj* w = doc.resolve(*bs).d->get("W")) m.width = float(doc.resolve(*w).num(1));
    if (const Obj* ca = ad->get("CA")) m.opacity = float(doc.resolve(*ca).num(1));
    if (const Obj* q = ad->get("Q")) m.align = int(std::clamp(doc.resolve(*q).num(0), 0.0, 2.0));
    if (const Obj* it = ad->get("IT"); it && doc.resolve(*it).t == ObjType::Name) {
        const std::string_view itv = doc.resolve(*it).str();
        if (itv == "FreeTextTypeWriter") m.intent = LP_FREE_TEXT_TYPEWRITER;
        nums("CL", v2);
        if (itv == "FreeTextCallout" && (v2.size() == 4 || v2.size() == 6)) {
            // The tip and knee; the end is placed again on the box, which is the rectangle less /RD.
            m.intent = LP_FREE_TEXT_CALLOUT;
            points.assign(v2.begin(), v2.end() - 2);
            m.points = points.data();
            m.point_count = int(points.size() / 2);
            if (const Obj* le = ad->get("LE"); le && doc.resolve(*le).t == ObjType::Name)
                for (int k = 0; k < 5; ++k)
                    if (doc.resolve(*le).str() == kLineEnds[k]) m.line_start = k;
        }
    }
    nums("RD", v2);
    if (v2.size() == 4 && v2[0] >= 0 && v2[1] >= 0 && v2[2] >= 0 && v2[3] >= 0 && v2[0] + v2[2] < m.x1 - m.x0 &&
        v2[1] + v2[3] < m.y1 - m.y0)
        m.x0 += v2[0], m.y0 += v2[1], m.x1 -= v2[2], m.y1 -= v2[3];
    if (const Obj* da = ad->get("DA")) {
        const std::string t = stringBytes(doc.resolve(*da));
        const size_t tf = t.find(" Tf");
        if (tf != std::string::npos) {
            size_t b = t.rfind(' ', tf - 1);
            const double size = std::atof(t.c_str() + (b == std::string::npos ? 0 : b + 1));
            if (size > 0) m.font_size = float(size);
        }
    }
}

}  // namespace
}  // extern "C++"

void lp_markup_init(lp_markup* m, int kind) {
    if (!m) return;
    std::memset(m, 0, sizeof *m);
    m->size = sizeof *m;
    m->kind = kind;
    m->opacity = 1;
    m->width = 1;
    m->font_size = 12;
    auto rgb = [&](float r, float g, float b) { m->color[0] = r, m->color[1] = g, m->color[2] = b; };
    switch (kind) {
        case LP_MARKUP_HIGHLIGHT: rgb(1, 0.9f, 0.2f); break;
        case LP_MARKUP_UNDERLINE: rgb(0, 0.45f, 0.9f); break;
        case LP_MARKUP_NOTE: rgb(1, 0.85f, 0.25f); break;
        case LP_MARKUP_FREE_TEXT: rgb(0, 0, 0); m->width = 0; break;
        case LP_MARKUP_STAMP: rgb(0.75f, 0.1f, 0.1f); m->width = 2; m->text = "Approved"; break;
        case LP_MARKUP_CARET:
        case LP_MARKUP_REPLACE: rgb(0.1f, 0.35f, 0.85f); break;
        case LP_MARKUP_TAPE: rgb(0.62f, 0.72f, 0.84f); m->width = 0; break;
        default: rgb(0.85f, 0.1f, 0.1f); break;
    }
}

extern "C++" {
namespace {

// The standard stamps (ISO 32000-2 Table 184): the name, the label shown, the colour.
struct StandardStamp {
    const char* name;
    const char* label;
    float rgb[3];
};
constexpr float kGreen[3] = {0.1f, 0.5f, 0.15f}, kRed[3] = {0.75f, 0.1f, 0.1f}, kBlue[3] = {0.1f, 0.25f, 0.65f};
#define LP_STAMP(n, l, c) {n, l, {c[0], c[1], c[2]}}
const StandardStamp kStandardStamps[] = {
    LP_STAMP("Approved", "Approved", kGreen),
    LP_STAMP("Experimental", "Experimental", kBlue),
    LP_STAMP("NotApproved", "Not Approved", kRed),
    LP_STAMP("AsIs", "As Is", kBlue),
    LP_STAMP("Expired", "Expired", kRed),
    LP_STAMP("NotForPublicRelease", "Not For Public Release", kRed),
    LP_STAMP("Confidential", "Confidential", kRed),
    LP_STAMP("Final", "Final", kGreen),
    LP_STAMP("Sold", "Sold", kGreen),
    LP_STAMP("Departmental", "Departmental", kBlue),
    LP_STAMP("ForComment", "For Comment", kBlue),
    LP_STAMP("TopSecret", "Top Secret", kRed),
    LP_STAMP("Draft", "Draft", kBlue),
    LP_STAMP("ForPublicRelease", "For Public Release", kGreen),
};
#undef LP_STAMP

}  // namespace
}  // extern "C++"

const char* lp_standard_stamp(int i) {
    return i >= 0 && size_t(i) < std::size(kStandardStamps) ? kStandardStamps[i].name : nullptr;
}

int lp_markup_init_stamp(lp_markup* m, const char* name) {
    lp_markup_init(m, LP_MARKUP_STAMP);
    if (!m || !name) return 0;
    for (const StandardStamp& st : kStandardStamps)
        if (std::strcmp(st.name, name) == 0 || std::strcmp(st.label, name) == 0) {
            m->text = st.label;
            std::copy(st.rgb, st.rgb + 3, m->color);
            return 1;
        }
    m->text = name;
    return 0;
}

lp_status lp_document_add_markup(lp_document* d, int page, const lp_markup* m, char* id, size_t idCap) {
    MarkupSpec spec;
    const KindInfo* info = nullptr;
    if (!d || !toSpec(m, spec, info)) return fail(LP_ERR_ARGUMENT, "null argument or bad markup");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::string name;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj r;
        const Dict* found;
        do name = "lp-" + randomHex(8);
        while (findAnnot(doc, pd, name.c_str(), r, found));
        Dict* ad = buildMarkup(doc, spec, *info, *m, pref, nullptr, name);
        if (!ad) return fail(LP_ERR_ARGUMENT, "the markup has too few points or quads, or an empty rectangle");
        const uint32_t an = doc.newObjectNumber();
        doc.setObject(an, makeDict(ad));
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        refs.push_back(makeRef(an, 0));
        if (m->kind == LP_MARKUP_REPLACE) {
            std::string strike;
            do strike = "lp-" + randomHex(8);
            while (strike == name || findAnnot(doc, pd, strike.c_str(), r, found));
            Dict* sd = replaceStrike(doc, spec, *m, pref, an, nullptr, strike);
            if (!sd) return fail(LP_ERR_ARGUMENT, "the text to strike out cannot be drawn");
            const uint32_t sn = doc.newObjectNumber();
            doc.setObject(sn, makeDict(sd));
            refs.push_back(makeRef(sn, 0));
        }
        setPageAnnots(doc, pref, pd, arrayNum, refs);
        step.commit();
    }
    edited(d, page);
    if (id && idCap) {
        const size_t k = std::min(idCap - 1, name.size());
        std::memcpy(id, name.data(), k);
        id[k] = 0;
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_set_markup(lp_document* d, int page, const char* id, const lp_markup* m) {
    MarkupSpec spec;
    const KindInfo* info = nullptr;
    if (!d || !id || !toSpec(m, spec, info)) return fail(LP_ERR_ARGUMENT, "null argument or bad markup");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        const Obj* sub = ad->get("Subtype");
        if (!sub || !sub->isName(info->subtype)) return fail(LP_ERR_ARGUMENT, "the annotation is of another kind");
        Dict* nd = buildMarkup(doc, spec, *info, *m, pref, ad, id);
        if (!nd) return fail(LP_ERR_ARGUMENT, "the markup has too few points or quads, or an empty rectangle");
        if (m->kind == LP_MARKUP_REPLACE) {
            // Its struck-out text follows.
            uint32_t arrayNum;
            for (const Obj& r : pageAnnots(doc, pd, arrayNum)) {
                const Dict* sd = doc.dictOf(r);
                const Obj* st = sd ? sd->get("Subtype") : nullptr;
                if (r.t != ObjType::Ref || !st || !st->isName("StrikeOut") || !groupedWith(doc, sd, ref.ref.num)) continue;
                const Obj* nm = sd->get("NM");
                const std::string sid = nm ? stringBytes(doc.resolve(*nm)) : "lp-" + randomHex(8);
                Dict* ns = replaceStrike(doc, spec, *m, pref, ref.ref.num, sd, sid);
                if (!ns) return fail(LP_ERR_ARGUMENT, "the text to strike out cannot be drawn");
                doc.setObject(r.ref.num, makeDict(ns));
            }
        }
        doc.setObject(ref.ref.num, makeDict(nd));
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_set_annot_contents(lp_document* d, int page, const char* id, const char* contents) {
    if (!d || !id) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        const Obj* sub = ad->get("Subtype");
        Dict* nd = nullptr;
        if (sub && sub->isName("FreeText")) {
            // Its text is what it shows: drawn again.
            MarkupSpec spec;
            lp_markup m;
            std::vector<float> points;
            freeTextSpec(doc, ad, m, points);
            m.text = contents ? contents : "";
            const KindInfo* info = nullptr;
            if (!toSpec(&m, spec, info) || !(nd = buildMarkup(doc, spec, *info, m, pref, ad, id)))
                return fail(LP_ERR_FORMAT, "the free text annotation cannot be drawn again");
        } else {
            std::pmr::memory_resource* mr = doc.arena();
            nd = newDict(mr);
            nd->v.assign(ad->v.begin(), ad->v.end());
            dictErase(*nd, {"RC"});  // rich text would show the old comment
            if (contents && *contents) dictSet(*nd, "Contents", textObj(contents, mr));
            else dictErase(*nd, {"Contents"});
            dictSet(*nd, "M", makeString(pdfDateNow(), mr));
        }
        doc.setObject(ref.ref.num, makeDict(nd));
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

extern "C++" {
namespace {

// Runs 'change' on a copy of an annotation of the page as one undo step; 'change' returns a status other than
// LP_OK to give up.
template <class F>
lp_status changeAnnot(lp_document* d, int page, const char* id, F&& change) {
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        Dict* nd = newDict(doc.arena());
        nd->v.assign(ad->v.begin(), ad->v.end());
        if (lp_status st = change(doc, *nd); st != LP_OK) return st;
        dictSet(*nd, "M", makeString(pdfDateNow(), doc.arena()));
        doc.setObject(ref.ref.num, makeDict(nd));
        step.commit();
    }
    edited(d, page);
    return LP_OK;
}

// The layer (optional content group) of that name, made when the document has none: listed in /OCProperties
// /OCGs and the default configuration's /Order, visible by default. Called with the edit lock held.
lp_status layerNamed(Document& doc, const std::string& utf8, Obj& out) {
    std::pmr::memory_resource* mr = doc.arena();
    const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
    const Dict* cat = doc.catalog();
    if (!cat || !rootRef || rootRef->t != ObjType::Ref) return fail(LP_ERR_FORMAT, "the document has no catalog");
    const Obj* ocpo = cat->get("OCProperties");
    const Dict* ocp = ocpo ? doc.dictOf(*ocpo) : nullptr;
    Array* ocgs = newArray(mr);
    if (const Obj* g = ocp ? ocp->get("OCGs") : nullptr) {
        const Obj ga = doc.resolve(*g);
        if (ga.t == ObjType::Arr) ocgs->v.assign(ga.a->v.begin(), ga.a->v.end());
    }
    for (const Obj& e : ocgs->v)
        if (const Dict* g = doc.dictOf(e); g && e.t == ObjType::Ref) {
            const Obj* n = g->get("Name");
            if (n && textString(doc.resolve(*n)) == utf8) {
                out = e;
                return LP_OK;
            }
        }
    Dict* g = newDict(mr);
    dictSet(*g, "Type", makeName("OCG", mr));
    dictSet(*g, "Name", textObj(utf8, mr));
    const uint32_t gn = doc.newObjectNumber();
    doc.setObject(gn, makeDict(g));
    out = makeRef(gn, 0);
    ocgs->v.push_back(out);
    Dict* np = newDict(mr);
    if (ocp) np->v.assign(ocp->v.begin(), ocp->v.end());
    dictSet(*np, "OCGs", makeArray(ocgs));
    const Obj* dco = ocp ? ocp->get("D") : nullptr;
    const Dict* dc = dco ? doc.dictOf(*dco) : nullptr;
    Dict* nd = newDict(mr);
    if (dc) nd->v.assign(dc->v.begin(), dc->v.end());
    auto append = [&](const char* key, bool make) {
        const Obj* a = nd->get(key);
        const Obj av = a ? doc.resolve(*a) : Obj();
        if (av.t != ObjType::Arr && !make) return;
        Array* na = newArray(mr);
        if (av.t == ObjType::Arr) na->v.assign(av.a->v.begin(), av.a->v.end());
        na->v.push_back(out);
        dictSet(*nd, key, makeArray(na));
    };
    // Shown in the layers panel, after the others; on where groups start off.
    append("Order", !dc || dc->get("Order") || ocgs->v.size() == 1);
    const Obj* bs = nd->get("BaseState");
    if (bs && doc.resolve(*bs).isName("OFF")) append("ON", true);
    dictSet(*np, "D", makeDict(nd));
    if (ocpo && ocpo->t == ObjType::Ref) {
        doc.setObject(ocpo->ref.num, makeDict(np));
    } else {
        Dict* c = newDict(mr);
        c->v.assign(cat->v.begin(), cat->v.end());
        dictSet(*c, "OCProperties", makeDict(np));
        doc.setObject(rootRef->ref.num, makeDict(c));
    }
    doc.reloadOptionalContent();
    return LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_set_annot_hidden(lp_document* d, int page, const char* id, int hidden) {
    if (!d || !id) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return changeAnnot(d, page, id, [&](Document& doc, Dict& a) {
        uint32_t f = 0;
        if (const Obj* fo = a.get("F")) f = uint32_t(std::clamp(doc.resolve(*fo).num(), 0.0, 4294967295.0));
        f = hidden ? f | LP_ANNOT_HIDDEN : f & ~uint32_t(LP_ANNOT_HIDDEN);
        dictSet(a, "F", makeInt(int64_t(f)));
        return LP_OK;
    });
    LP_GUARD_END
}

lp_status lp_document_set_annot_layer(lp_document* d, int page, const char* id, const char* layer) {
    if (!d || !id) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return changeAnnot(d, page, id, [&](Document& doc, Dict& a) {
        if (!layer || !*layer) {
            dictErase(a, {"OC"});
            return LP_OK;
        }
        Obj g;
        if (lp_status st = layerNamed(doc, layer, g); st != LP_OK) return st;
        dictSet(a, "OC", g);
        return LP_OK;
    });
    LP_GUARD_END
}

void lp_file_annot_init(lp_file_annot* f) {
    if (!f) return;
    std::memset(f, 0, sizeof *f);
    f->size = sizeof *f;
    f->color[0] = 0.1f, f->color[1] = 0.35f, f->color[2] = 0.85f;
}

extern "C++" {
namespace {

// A file attachment annotation's dictionary, its file embedded; 'base' (may be null) gives its other entries.
// Null (the error set) when it cannot be made. Called with the edit lock held.
Dict* fileAnnotDict(Document& doc, const lp_file_annot* f, RefId pref, const Dict* base, const std::string& name,
                    lp_status& st, const char* modified = nullptr, const char* created = nullptr) {
    std::pmr::memory_resource* mr = doc.arena();
    // The file, compressed.
    const auto* raw = static_cast<const uint8_t*>(f->data);
    uLongf zn = compressBound(uLong(f->data_size));
    std::vector<uint8_t> z(zn);
    if (compress2(z.data(), &zn, raw ? raw : z.data(), uLong(f->data_size), 6) != Z_OK)
        return st = fail(LP_ERR_MEMORY, "the file could not be compressed"), nullptr;
    auto* zb = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(zn, 1), 1));
    std::memcpy(zb, z.data(), zn);
    Dict* ef = newDict(mr);
    dictSet(*ef, "Type", makeName("EmbeddedFile", mr));
    if (f->mime_type && *f->mime_type) dictSet(*ef, "Subtype", makeName(f->mime_type, mr));
    dictSet(*ef, "Filter", makeName("FlateDecode", mr));
    Dict* params = newDict(mr);
    dictSet(*params, "Size", makeInt(int64_t(f->data_size)));
    dictSet(*params, "ModDate", makeString(modified && *modified ? modified : pdfDateNow().c_str(), mr));
    if (created && *created) dictSet(*params, "CreationDate", makeString(created, mr));
    dictSet(*ef, "Params", makeDict(params));
    const uint32_t efNum = doc.newObjectNumber();
    doc.setObject(efNum, makeStream(ef, zb, zn, mr));
    Dict* efd = newDict(mr);
    dictSet(*efd, "F", makeRef(efNum, 0));
    dictSet(*efd, "UF", makeRef(efNum, 0));
    Dict* fs = newDict(mr);
    dictSet(*fs, "Type", makeName("Filespec", mr));
    std::string ascii;  // /F: the name in plain characters; /UF: as it is
    for (const char* c = f->file_name; *c; ++c) ascii += (static_cast<unsigned char>(*c) < 0x80) ? *c : '_';
    dictSet(*fs, "F", makeString(ascii, mr));
    dictSet(*fs, "UF", textObj(f->file_name, mr));
    if (f->description && *f->description) dictSet(*fs, "Desc", textObj(f->description, mr));
    dictSet(*fs, "EF", makeDict(efd));

    // The annotation, drawn as its icon.
    static constexpr const char* kIcons[] = {"PushPin", "Paperclip", "Graph", "Tag"};
    MarkupSpec spec;
    spec.kind = MarkupKind::File;
    spec.points = {f->x, f->y};
    spec.icon = FileIcon(f->icon);
    std::copy(f->color, f->color + 3, spec.color);
    lp_markup m;
    lp_markup_init(&m, LP_MARKUP_NOTE);
    std::copy(f->color, f->color + 3, m.color);
    m.contents = f->contents;
    m.author = f->author;
    const KindInfo info{0, MarkupKind::File, "FileAttachment"};
    Dict* ad = buildMarkup(doc, spec, info, m, pref, base, name);
    if (!ad) return st = fail(LP_ERR_ARGUMENT, "the icon cannot be drawn there"), nullptr;
    dictSet(*ad, "Name", makeName(kIcons[f->icon], mr));
    dictSet(*ad, "FS", makeDict(fs));
    return ad;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_add_file_annot(lp_document* d, int page, const lp_file_annot* f, char* id, size_t idCap) {
    if (!d || !f || f->size < sizeof(lp_file_annot)) return fail(LP_ERR_ARGUMENT, "null argument or uninitialised file");
    if (!f->file_name || !*f->file_name || (!f->data && f->data_size) || f->data_size > (size_t(1) << 30))
        return fail(LP_ERR_ARGUMENT, "no file name, or no data, or more than 1 GiB");
    if (f->icon < LP_FILE_ICON_PUSH_PIN || f->icon > LP_FILE_ICON_TAG || !finiteColour(f->color) ||
        !std::isfinite(f->x) || !std::isfinite(f->y) || std::fabs(f->x) > 14400 || std::fabs(f->y) > 14400)
        return fail(LP_ERR_ARGUMENT, "bad icon, colour or position");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::string name;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj r;
        const Dict* found;
        do name = "lp-" + randomHex(8);
        while (findAnnot(doc, pd, name.c_str(), r, found));
        lp_status st = LP_OK;
        Dict* ad = fileAnnotDict(doc, f, pref, nullptr, name, st);
        if (!ad) return st;
        const uint32_t an = doc.newObjectNumber();
        doc.setObject(an, makeDict(ad));
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        refs.push_back(makeRef(an, 0));
        setPageAnnots(doc, pref, pd, arrayNum, refs);
        step.commit();
    }
    edited(d, page);
    if (id && idCap) {
        const size_t k = std::min(idCap - 1, name.size());
        std::memcpy(id, name.data(), k);
        id[k] = 0;
    }
    return LP_OK;
    LP_GUARD_END
}

extern "C++" {
namespace {

// The outline as a tree of its items' objects, read in the order and with the cuts of readOutline, so that the
// indices are those lp_document_outline gives.
struct OutlineTree {
    struct Node {
        uint32_t num = 0;         // its object
        int parent = -1;
        std::vector<int> kids;
        bool open = false;
        bool cut = false;         // its children are beyond the depth read: kept as they are
        bool gone = false;        // deleted
        Dict* fresh = nullptr;    // a new item, not yet written
    };
    std::vector<Node> n;
    std::vector<int> top;
    uint32_t root = 0;            // the /Outlines object; 0 when there is none, or it is not indirect
    bool complete = true;         // every item read, each an indirect object
    std::unordered_map<uint32_t, uint16_t> gens;  // generations of the objects read that are not 0
    Obj ref(uint32_t num) const {
        const auto it = gens.find(num);
        return makeRef(num, it == gens.end() ? 0 : it->second);
    }
    // The items in pre-order, as the outline lists them.
    std::vector<int> order() const {
        std::vector<int> out;
        std::vector<int> stack(top.rbegin(), top.rend());
        while (!stack.empty()) {
            const int k = stack.back();
            stack.pop_back();
            out.push_back(k);
            stack.insert(stack.end(), n[size_t(k)].kids.rbegin(), n[size_t(k)].kids.rend());
        }
        return out;
    }
    std::vector<int>& kidsOf(int parent) { return parent < 0 ? top : n[size_t(parent)].kids; }
    bool within(int k, int ancestor) const {
        for (; k >= 0; k = n[size_t(k)].parent)
            if (k == ancestor) return true;
        return false;
    }
};

constexpr size_t kMaxOutlineEdit = 1 << 20;  // as readOutline reads

OutlineTree outlineTree(Document& doc) {
    OutlineTree t;
    const Dict* cat = doc.catalog();
    const Obj* ol = cat ? cat->get("Outlines") : nullptr;
    const Dict* root = ol ? doc.dictOf(*ol) : nullptr;
    if (ol && ol->t == ObjType::Ref && root) {
        t.root = ol->ref.num;
        if (ol->ref.gen) t.gens[t.root] = ol->ref.gen;
    }
    const Obj* first = root ? root->get("First") : nullptr;
    if (!first) return t;
    struct Frame {
        Obj node;
        int depth, parent;
    };
    std::vector<Frame> stack{{*first, 0, -1}};
    std::unordered_set<const Dict*> seen;
    seen.insert(root);
    while (!stack.empty()) {
        if (t.n.size() >= kMaxOutlineEdit) {
            t.complete = false;
            break;
        }
        const Frame f = stack.back();
        stack.pop_back();
        const Dict* d = doc.dictOf(f.node);
        if (!d || !seen.insert(d).second) continue;
        if (f.node.t != ObjType::Ref) t.complete = false;
        const int k = int(t.n.size());
        OutlineTree::Node node;
        node.num = f.node.t == ObjType::Ref ? f.node.ref.num : 0;
        if (f.node.t == ObjType::Ref && f.node.ref.gen) t.gens[node.num] = f.node.ref.gen;
        node.parent = f.parent;
        if (const Obj* c = d->get("Count")) {
            const Obj cv = doc.resolve(*c);
            node.open = cv.isNum() && cv.num() > 0;
        }
        t.n.push_back(std::move(node));
        t.kidsOf(f.parent).push_back(k);
        if (const Obj* nx = d->get("Next")) stack.push_back({*nx, f.depth, f.parent});
        if (const Obj* ch = d->get("First")) {
            if (f.depth < 255) stack.push_back({*ch, f.depth + 1, k});
            else t.n[size_t(k)].cut = true;
        }
    }
    return t;
}

// Writes the tree's links (/Parent /First /Last /Prev /Next /Count) into the items whose links changed, new items
// and the /Outlines dictionary, made when there is none. Called with the edit lock held.
void writeOutline(Document& doc, OutlineTree& t) {
    std::pmr::memory_resource* mr = doc.arena();
    if (!t.root) {
        const Dict* cat = doc.catalog();
        const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
        if (!cat || !rootRef || rootRef->t != ObjType::Ref) throw std::runtime_error("the document has no catalog");
        Dict* r = newDict(mr);
        if (const Obj* ol = cat->get("Outlines"))
            if (const Dict* old = doc.dictOf(*ol)) r->v.assign(old->v.begin(), old->v.end());
        dictSet(*r, "Type", makeName("Outlines", mr));
        t.root = doc.newObjectNumber();
        doc.setObject(t.root, makeDict(r));
        Dict* c = newDict(mr);
        c->v.assign(cat->v.begin(), cat->v.end());
        dictSet(*c, "Outlines", t.ref(t.root));
        doc.setObject(rootRef->ref.num, makeDict(c));
    }
    for (OutlineTree::Node& x : t.n)
        if (x.fresh && !x.gone) x.num = doc.newObjectNumber();
    // Visible descendants: those shown when every open item above them is open.
    std::vector<int64_t> shown(t.n.size(), 0);
    const std::vector<int> order = t.order();
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const OutlineTree::Node& x = t.n[size_t(*it)];
        for (int c : x.kids) shown[size_t(*it)] += 1 + (t.n[size_t(c)].open ? shown[size_t(c)] : 0);
    }
    auto sameRef = [&](const Dict* d, const char* key, uint32_t num) {
        const Obj* o = d ? d->get(key) : nullptr;
        return num ? o && o->t == ObjType::Ref && o->ref.num == num && o->ref.gen == t.ref(num).ref.gen : !o;
    };
    auto sameInt = [&](const Dict* d, const char* key, bool has, int64_t v) {
        const Obj* o = d ? d->get(key) : nullptr;
        if (!has) return !o;
        if (!o) return false;
        const Obj ov = doc.resolve(*o);
        return ov.isNum() && ov.num() == double(v);
    };
    auto link = [&](uint32_t self, const Dict* cur, Dict* base, uint32_t parent, const std::vector<int>& kids,
                    uint32_t prev, uint32_t next, bool hasCount, int64_t count, bool cut) {
        const uint32_t first = kids.empty() ? 0 : t.n[size_t(kids.front())].num;
        const uint32_t last = kids.empty() ? 0 : t.n[size_t(kids.back())].num;
        const bool same = cur && sameRef(cur, "Parent", parent) && sameRef(cur, "Prev", prev) &&
                          sameRef(cur, "Next", next) &&
                          (cut || (sameRef(cur, "First", first) && sameRef(cur, "Last", last) &&
                                   sameInt(cur, "Count", hasCount, count)));
        if (same && !base) return;
        Dict* d = base ? base : newDict(mr);
        if (!base) d->v.assign(cur->v.begin(), cur->v.end());
        auto put = [&](const char* key, uint32_t num) {
            if (num) dictSet(*d, key, t.ref(num));
            else dictErase(*d, {key});
        };
        if (parent || self != t.root) put("Parent", parent);
        put("Prev", prev);
        put("Next", next);
        if (!cut) {
            put("First", first);
            put("Last", last);
            if (hasCount) dictSet(*d, "Count", makeInt(count));
            else dictErase(*d, {"Count"});
        }
        doc.setObject(self, makeDict(d));
    };
    auto siblings = [&](const std::vector<int>& kids, uint32_t parent) {
        for (size_t i = 0; i < kids.size(); ++i) {
            OutlineTree::Node& x = t.n[size_t(kids[i])];
            const uint32_t prev = i ? t.n[size_t(kids[i - 1])].num : 0;
            const uint32_t next = i + 1 < kids.size() ? t.n[size_t(kids[i + 1])].num : 0;
            const int64_t c = shown[size_t(kids[i])];
            link(x.num, x.fresh ? nullptr : doc.dictOf(t.ref(x.num)), x.fresh, parent, x.kids, prev, next,
                 !x.kids.empty(), x.open ? c : -c, x.cut);
        }
    };
    int64_t rootCount = 0;
    for (int c : t.top) rootCount += 1 + (t.n[size_t(c)].open ? shown[size_t(c)] : 0);
    link(t.root, doc.dictOf(t.ref(t.root)), nullptr, 0, t.top, 0, 0, true, rootCount, false);
    siblings(t.top, t.root);
    for (int k : order) siblings(t.n[size_t(k)].kids, t.n[size_t(k)].num);
}

// Checks and runs an outline edit as one undo step: change(tree) edits the tree (and item dictionaries) and
// returns LP_OK, or a status to give up with.
template <class F>
lp_status editOutline(lp_document* d, F&& change) {
    LP_REQUIRE_WHOLE(d);
    if (!(uint32_t(d->doc->permissions()) & (kMayModify | kMayAssemble)))
        return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow changing its outline");
    std::lock_guard<std::mutex> sk(d->saveMu);
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        doc.completePages();
        EditStep step(d, {});
        OutlineTree t = outlineTree(doc);
        if (!t.complete) return fail(LP_ERR_UNSUPPORTED, "the outline is too large, or has items that are not objects");
        if (lp_status st = change(doc, t); st != LP_OK) return st;
        writeOutline(doc, t);
        step.commit();
    }
    return LP_OK;
}

// An item's title, style and destination from an edit, into 'd'.
lp_status outlineFields(lp_document* ld, Document& doc, const lp_outline_edit& e, Dict& d) {
    std::pmr::memory_resource* mr = doc.arena();
    if (!finiteColour(e.color) || (e.has_top && !std::isfinite(e.top)))
        return fail(LP_ERR_ARGUMENT, "a colour or top that is not a number");
    if (e.title) dictSet(d, "Title", textObj(e.title, mr));
    const bool black = e.color[0] <= 0 && e.color[1] <= 0 && e.color[2] <= 0;
    if (black) dictErase(d, {"C"});
    else dictSet(d, "C", numArray({std::clamp(e.color[0], 0.f, 1.f), std::clamp(e.color[1], 0.f, 1.f),
                                   std::clamp(e.color[2], 0.f, 1.f)}, mr));
    const int f = (e.italic ? 1 : 0) | (e.bold ? 2 : 0);
    if (f) dictSet(d, "F", makeInt(f));
    else dictErase(d, {"F"});
    if (e.page >= 0) {
        RefId pr;
        if (size_t(e.page) >= doc.pageCount() || size_t(e.page) >= ld->pageGenCount.load())
            return fail(LP_ERR_ARGUMENT, "page index out of range");
        if (!doc.pageRef(size_t(e.page), pr)) return fail(LP_ERR_UNSUPPORTED, "the page is not an indirect object");
        Array* dest = newArray(mr);
        dest->v.push_back(makeRef(pr.num, pr.gen));
        if (e.has_top) {
            dest->v.push_back(makeName("XYZ", mr));
            dest->v.push_back(Obj());
            dest->v.push_back(makeReal(e.top));
            dest->v.push_back(Obj());
        } else {
            dest->v.push_back(makeName("Fit", mr));
        }
        dictErase(d, {"A", "SE"});
        dictSet(d, "Dest", makeArray(dest));
    }
    return LP_OK;
}

// Where an item goes: 'parent' an item or -1, 'before' one of its children or -1.
lp_status outlinePlace(const OutlineTree& t, int parent, int before) {
    if (parent < -1 || parent >= int(t.n.size())) return fail(LP_ERR_ARGUMENT, "parent out of range");
    if (parent >= 0 && t.n[size_t(parent)].cut) return fail(LP_ERR_UNSUPPORTED, "the parent is nested too deep");
    if (before == -1) return LP_OK;
    const std::vector<int>& kids = parent < 0 ? t.top : t.n[size_t(parent)].kids;
    if (std::find(kids.begin(), kids.end(), before) == kids.end())
        return fail(LP_ERR_ARGUMENT, "'before' is not a child of 'parent'");
    return LP_OK;
}

void outlineInsert(OutlineTree& t, int k, int parent, int before) {
    std::vector<int>& kids = t.kidsOf(parent);
    kids.insert(before < 0 ? kids.end() : std::find(kids.begin(), kids.end(), before), k);
    t.n[size_t(k)].parent = parent;
}

void outlineDetach(OutlineTree& t, int k) {
    std::vector<int>& kids = t.kidsOf(t.n[size_t(k)].parent);
    kids.erase(std::find(kids.begin(), kids.end(), k));
}

}  // namespace
}  // extern "C++"

void lp_outline_edit_init(lp_outline_edit* e) {
    if (!e) return;
    std::memset(e, 0, sizeof *e);
    e->size = sizeof *e;
    e->page = -1;
}

lp_status lp_document_add_outline_item(lp_document* d, int parent, int before, const lp_outline_edit* e, int* index) {
    if (!d || !e || e->size < sizeof(lp_outline_edit) || !e->title)
        return fail(LP_ERR_ARGUMENT, "null argument, uninitialised edit or no title");
    LP_GUARD_BEGIN
    int added = -1;
    lp_status st = editOutline(d, [&](Document& doc, OutlineTree& t) {
        if (lp_status s2 = outlinePlace(t, parent, before); s2 != LP_OK) return s2;
        Dict* item = newDict(doc.arena());
        if (lp_status s2 = outlineFields(d, doc, *e, *item); s2 != LP_OK) return s2;
        OutlineTree::Node x;
        x.fresh = item;
        x.open = e->open != 0;
        t.n.push_back(std::move(x));
        const int k = int(t.n.size()) - 1;
        outlineInsert(t, k, parent, before);
        const std::vector<int> order = t.order();
        added = int(std::find(order.begin(), order.end(), k) - order.begin());
        return LP_OK;
    });
    if (st == LP_OK && index) *index = added;
    return st;
    LP_GUARD_END
}

lp_status lp_document_set_outline_item(lp_document* d, int index, const lp_outline_edit* e) {
    if (!d || !e || e->size < sizeof(lp_outline_edit)) return fail(LP_ERR_ARGUMENT, "null argument or uninitialised edit");
    LP_GUARD_BEGIN
    return editOutline(d, [&](Document& doc, OutlineTree& t) {
        if (index < 0 || size_t(index) >= t.n.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
        const int k = t.order()[size_t(index)];
        OutlineTree::Node& x = t.n[size_t(k)];
        const Dict* cur = doc.dictOf(t.ref(x.num));
        if (!cur) return fail(LP_ERR_FORMAT, "the item is missing");
        Dict* item = newDict(doc.arena());
        item->v.assign(cur->v.begin(), cur->v.end());
        if (lp_status s2 = outlineFields(d, doc, *e, *item); s2 != LP_OK) return s2;
        x.open = e->open != 0;
        doc.setObject(x.num, makeDict(item));
        return LP_OK;
    });
    LP_GUARD_END
}

lp_status lp_document_move_outline_item(lp_document* d, int index, int parent, int before) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return editOutline(d, [&](Document&, OutlineTree& t) {
        if (index < 0 || size_t(index) >= t.n.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
        if (lp_status s2 = outlinePlace(t, parent, before); s2 != LP_OK) return s2;
        const std::vector<int> order = t.order();
        const int k = order[size_t(index)];
        const int p = parent < 0 ? -1 : order[size_t(parent)], b = before < 0 ? -1 : order[size_t(before)];
        if (p >= 0 && t.within(p, k)) return fail(LP_ERR_ARGUMENT, "an item cannot go under itself");
        if (b == k) return LP_OK;
        outlineDetach(t, k);
        outlineInsert(t, k, p, b);
        return LP_OK;
    });
    LP_GUARD_END
}

lp_status lp_document_delete_outline_item(lp_document* d, int index) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return editOutline(d, [&](Document&, OutlineTree& t) {
        if (index < 0 || size_t(index) >= t.n.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
        const int k = t.order()[size_t(index)];
        outlineDetach(t, k);
        std::vector<int> stack{k};
        while (!stack.empty()) {
            const int x = stack.back();
            stack.pop_back();
            t.n[size_t(x)].gone = true;
            stack.insert(stack.end(), t.n[size_t(x)].kids.begin(), t.n[size_t(x)].kids.end());
        }
        return LP_OK;
    });
    LP_GUARD_END
}

extern "C++" {
namespace {

// The widget's look: its size in its own frame, rotation, colours and border (/MK, /BS, /Border).

// The font for a field's appearance: the form's /DR entry when it is a simple font, with its widths; otherwise
// Helvetica, which the look then names.
Obj fieldFont(Document& doc, const Dict* form, FieldLook& l, std::pmr::memory_resource* mr) {
    l.widths = helveticaWidths();
    const Dict* dr = form ? doc.dictOf(form->get("DR") ? *form->get("DR") : Obj()) : nullptr;
    const Dict* fonts = dr ? doc.dictOf(dr->get("Font") ? *dr->get("Font") : Obj()) : nullptr;
    const Obj* fo = fonts ? fonts->get(l.font) : nullptr;
    const Dict* fd = fo ? doc.dictOf(*fo) : nullptr;
    const Obj* sub = fd ? fd->get("Subtype") : nullptr;
    if (fd && sub && (sub->isName("Type1") || sub->isName("TrueType") || sub->isName("MMType1"))) {
        const Obj* fc = fd->get("FirstChar");
        const Obj* wa = fd->get("Widths");
        const Obj ws = wa ? doc.resolve(*wa) : Obj();
        if (fc && ws.t == ObjType::Arr) {
            const double first = doc.resolve(*fc).num(-1);
            if (first >= 0 && first < 256)
                for (size_t i = 0; i < ws.a->v.size() && size_t(first) + i < 256; ++i) {
                    const double v = doc.resolve(ws.a->v[i]).num(0);
                    if (std::isfinite(v) && v > 0 && v < 5000) l.widths[size_t(first) + i] = v / 1000;
                }
        }
        return *fo;
    }
    l.font = "Helv";
    Dict* f = newDict(mr);
    dictSet(*f, "Type", makeName("Font", mr));
    dictSet(*f, "Subtype", makeName("Type1", mr));
    dictSet(*f, "BaseFont", makeName("Helvetica", mr));
    dictSet(*f, "Encoding", makeName("WinAnsiEncoding", mr));
    return makeDict(f);
}

// A form XObject with 'content', in the look's frame turned by 'rotation'. Called with the edit lock held.
uint32_t fieldForm(Document& doc, const FieldLook& l, int rotation, const std::string& content, const Obj* font) {
    std::pmr::memory_resource* mr = doc.arena();
    Dict* x = newDict(mr);
    dictSet(*x, "Type", makeName("XObject", mr));
    dictSet(*x, "Subtype", makeName("Form", mr));
    dictSet(*x, "BBox", numArray({0, 0, l.width, l.height}, mr));
    if (rotation == 90) dictSet(*x, "Matrix", numArray({0, 1, -1, 0, 0, 0}, mr));
    else if (rotation == 180) dictSet(*x, "Matrix", numArray({-1, 0, 0, -1, 0, 0}, mr));
    else if (rotation == 270) dictSet(*x, "Matrix", numArray({0, -1, 1, 0, 0, 0}, mr));
    if (font) {
        Dict* fonts = newDict(mr);
        dictSet(*fonts, makeKey(nameString(l.font), mr), *font);
        Dict* res = newDict(mr);
        dictSet(*res, "Font", makeDict(fonts));
        dictSet(*x, "Resources", makeDict(res));
    }
    auto* p = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(content.size(), 1), 1));
    std::memcpy(p, content.data(), content.size());
    const uint32_t n = doc.newObjectNumber();
    doc.setObject(n, makeStream(x, p, content.size(), mr));
    return n;
}

size_t utf8Length(std::string_view s) {
    size_t n = 0;
    for (char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

std::string utf8Prefix(std::string_view s, size_t chars) {
    size_t i = 0, n = 0;
    for (; i < s.size(); ++i)
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80 && n++ == chars) break;
    return std::string(s.substr(0, i));
}

// Setting a field: the field, the values as stored, for choices the options they select, a button's state.
struct FieldPlan {
    const FormField* f = nullptr;
    std::vector<std::string> values;
    std::vector<bool> selected;
    std::string state;
    bool isButton = false;
};

lp_status planOne(const FormField* f, const std::vector<std::string>& in, FieldPlan& p) {
    p.f = f;
    if (f->type == FormField::Push || f->type == FormField::Signature || f->type == FormField::Unknown)
        return fail(LP_ERR_UNSUPPORTED, "the field holds no value that can be set");
    if (f->ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the field is not an indirect object");
    if (in.size() > 1 && !(f->type == FormField::List && (f->flags & LP_FIELD_MULTISELECT)))
        return fail(LP_ERR_ARGUMENT, "only a list that allows several selections takes several values");

    // The values as stored, and for choices the options they select.
    std::vector<std::string>& values = p.values;
    values = in;
    std::vector<bool>& selected = p.selected;
    selected.assign(f->options.size(), false);
    const bool isButton = p.isButton = f->type == FormField::Checkbox || f->type == FormField::Radio;
    std::string& state = p.state;
    state = "Off";
    if (isButton) {
        if (!values.empty() && !values[0].empty() && values[0] != "Off") {
            state = values[0];
            bool known = false;
            for (const auto& w : f->widgets) known = known || w.onState == state;
            const bool bare = f->type == FormField::Checkbox && f->widgets.size() == 1 && f->widgets[0].onState.empty();
            if (!known && !bare)
                return fail(LP_ERR_ARGUMENT, "no button of the field has that state");
        }
    } else if (f->type == FormField::Combo || f->type == FormField::List) {
        const bool editable = f->type == FormField::Combo && (f->flags & (1u << 18));
        for (std::string& v : values) {
            if (v.empty() && values.size() == 1) break;
            size_t k = 0;
            while (k < f->options.size() && f->options[k].exportValue != v) ++k;
            if (k == f->options.size()) {
                k = 0;
                while (k < f->options.size() && f->options[k].display != v) ++k;
                if (k < f->options.size()) v = f->options[k].exportValue;
            }
            if (k < f->options.size()) selected[k] = true;
            else if (!editable) return fail(LP_ERR_ARGUMENT, "the value is not one of the field's options");
        }
        if (values.size() == 1 && values[0].empty()) values.clear();
    } else if (f->type == FormField::Text) {
        if (values.empty()) values.emplace_back();
        if (f->maxLen >= 0 && utf8Length(values[0]) > size_t(f->maxLen))
            values[0] = utf8Prefix(values[0], size_t(f->maxLen));
        if (values[0].empty()) values.clear();
    }
    return LP_OK;
}

// Plans every field of that name (a form may repeat one), each checked before any is changed.
lp_status planField(const std::vector<FormField>& form, const std::string& name, const std::vector<std::string>& in,
                    std::vector<FieldPlan>& plans) {
    const size_t n0 = plans.size();
    for (const FormField& x : form)
        if (x.name == name) {
            plans.emplace_back();
            if (lp_status st = planOne(&x, in, plans.back()); st != LP_OK) {
                plans.resize(n0);
                return st;
            }
        }
    if (plans.size() == n0) return fail(LP_ERR_ARGUMENT, "no field with that name");
    return LP_OK;
}

// Sets the planned fields and draws their widgets; the pages of the widgets are added to 'pages'. Called with
// the edit lock held, in an edit step.
lp_status applyFields(Document& doc, const std::vector<FieldPlan>& plans, std::vector<int>& pages) {
    std::pmr::memory_resource* mr = doc.arena();
    const Dict* acro = nullptr;
    if (const Dict* cat = doc.catalog())
        if (const Obj* af = cat->get("AcroForm")) acro = doc.dictOf(*af);
    // New dictionaries by object number: the field's, and each widget's (the same one when merged).
    std::unordered_map<uint32_t, Dict*> changed;
    auto copyOf = [&](const Obj& ref) -> Dict* {
        auto it = changed.find(ref.ref.num);
        if (it != changed.end()) return it->second;
        const Dict* old = doc.dictOf(ref);
        if (!old) return nullptr;
        Dict* nd = newDict(mr);
        nd->v.assign(old->v.begin(), old->v.end());
        changed.emplace(ref.ref.num, nd);
        return nd;
    };
    for (const FieldPlan& pl : plans) {
        const FormField* f = pl.f;
        const std::vector<std::string>& values = pl.values;
        const std::vector<bool>& selected = pl.selected;
        const std::string& state = pl.state;
        const bool isButton = pl.isButton;
        Dict* fd = copyOf(f->ref);
        if (!fd) return fail(LP_ERR_FORMAT, "field not found");
        if (isButton) dictSet(*fd, "V", makeName(state, mr));
        else if (values.empty()) dictErase(*fd, {"V"});
        else if (values.size() == 1) dictSet(*fd, "V", textObj(values[0], mr));
        else {
            Array* a = newArray(mr);
            for (const std::string& v : values) a->v.push_back(textObj(v, mr));
            dictSet(*fd, "V", makeArray(a));
        }
        if (f->type == FormField::List || f->type == FormField::Combo) {
            Array* idx = newArray(mr);
            for (size_t k = 0; k < selected.size(); ++k)
                if (selected[k]) idx->v.push_back(makeInt(int64_t(k)));
            if (idx->v.empty() || f->type == FormField::Combo) dictErase(*fd, {"I"});
            else dictSet(*fd, "I", makeArray(idx));
        }

        for (const auto& w : f->widgets) {
            if (w.ref.t != ObjType::Ref) continue;
            Dict* wd = copyOf(w.ref);
            if (!wd) continue;
            if (w.page >= 0) pages.push_back(w.page);
            int rotation = 0;
            FieldLook l = widgetLook(doc, wd, *f, rotation);
            if (isButton) {
                std::string on = w.onState.empty() ? (state != "Off" ? state : "Yes") : w.onState;
                dictSet(*wd, "AS", makeName(state == on ? on : "Off", mr));
                if (!w.onState.empty()) continue;  // its appearances are there
                // None to show: drawn, on and off.
                const bool radio = f->type == FormField::Radio;
                l.font.clear();
                const uint32_t onForm =
                    fieldForm(doc, l, rotation, buttonAppearance(l, radio, true), nullptr);
                const uint32_t offForm =
                    fieldForm(doc, l, rotation, buttonAppearance(l, radio, false), nullptr);
                Dict* n = newDict(mr);
                dictSet(*n, makeKey(on, mr), makeRef(onForm, 0));
                dictSet(*n, "Off", makeRef(offForm, 0));
                Dict* ap = newDict(mr);
                dictSet(*ap, "N", makeDict(n));
                dictSet(*wd, "AP", makeDict(ap));
                continue;
            }
            const Obj font = fieldFont(doc, acro, l, mr);
            std::string content;
            if (f->type == FormField::List) {
                std::vector<std::string> shown;
                for (const auto& o : f->options) shown.push_back(toWinAnsi(o.display));
                int top = 0;
                if (const Obj* ti = fd->get("TI")) top = int(std::clamp(doc.resolve(*ti).num(), 0.0, 1e6));
                content = listAppearance(l, shown, selected, top);
            } else {
                std::string text = values.empty() ? std::string() : values[0];
                if (f->type == FormField::Combo)
                    for (size_t k = 0; k < selected.size(); ++k)
                        if (selected[k]) text = f->options[k].display;
                content = textFieldAppearance(l, toWinAnsi(text));
            }
            const uint32_t apNum = fieldForm(doc, l, rotation, content, &font);
            Dict* ap = newDict(mr);
            dictSet(*ap, "N", makeRef(apNum, 0));
            dictSet(*wd, "AP", makeDict(ap));
            dictErase(*wd, {"AS"});
        }
    }
    for (const auto& [num, nd] : changed) doc.setObject(num, makeDict(nd));
    return LP_OK;
}

lp_status setField(lp_document* d, const char* name, const std::vector<std::string>& in) {
    std::lock_guard<std::mutex> sk(d->saveMu);
    if (const char* why = notEditable(d, kMayAnnotate | kMayFillForms)) return fail(LP_ERR_READ_ONLY, why);
    Document& doc = *d->doc;
    std::vector<FormField> form;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        form = readForm(doc);
    }
    std::vector<FieldPlan> plans;
    if (lp_status st = planField(form, name, in, plans); st != LP_OK) return st;
    std::vector<int> pages;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {});
        if (lp_status st = applyFields(doc, plans, pages); st != LP_OK) return st;
        std::vector<int> ps = pages;
        std::sort(ps.begin(), ps.end());
        ps.erase(std::unique(ps.begin(), ps.end()), ps.end());
        step.pages = ps;
        step.commit();
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (int p : pages)
        if (p >= 0) edited(d, p);
    d->gen.fetch_add(1, std::memory_order_acq_rel);
    d->dirty.store(true, std::memory_order_release);
    return LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_set_field(lp_document* d, const char* name, const char* value) {
    if (!d || !name) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::vector<std::string> v;
    v.emplace_back(value ? value : "");
    return setField(d, name, v);
    LP_GUARD_END
}

lp_status lp_document_set_field_values(lp_document* d, const char* name, const char* const* values, int count) {
    if (!d || !name || count < 0 || (count > 0 && !values) || count > (1 << 16))
        return fail(LP_ERR_ARGUMENT, "null argument or bad count");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::vector<std::string> v;
    for (int i = 0; i < count; ++i) {
        if (!values[i]) return fail(LP_ERR_ARGUMENT, "null value");
        v.emplace_back(values[i]);
    }
    return setField(d, name, v);
    LP_GUARD_END
}

// ---------------------------------------------------------------- XFDF

struct lp_xfdf {
    std::string data;
};

extern "C++" {
namespace {

// The annotation subtypes XFDF carries, with their element names.
constexpr std::pair<const char*, const char*> kXfdfKinds[] = {
    {"Text", "text"},         {"FreeText", "freetext"},   {"Line", "line"},           {"Square", "square"},
    {"Circle", "circle"},     {"Polygon", "polygon"},     {"PolyLine", "polyline"},   {"Highlight", "highlight"},
    {"Underline", "underline"}, {"Squiggly", "squiggly"}, {"StrikeOut", "strikeout"}, {"Stamp", "stamp"},
    {"Caret", "caret"},       {"Ink", "ink"},             {"FileAttachment", "fileattachment"}};

// /F bits in order, as XFDF names them.
constexpr const char* kXfdfFlags[] = {"invisible", "hidden", "print", "nozoom", "norotate",
                                      "noview",    "readonly", "locked", "togglenoview", "lockedcontents"};

std::string xfdfNum(double v) {
    if (!std::isfinite(v)) v = 0;
    char b[48];
    std::snprintf(b, sizeof b, "%.4f", v);
    std::string s = b;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s == "-0" ? "0" : s;
}

// The numbers of an array object (resolved), at most 'cap'.
std::vector<double> numbers(Document& doc, const Obj* o, size_t cap = size_t(1) << 24) {
    std::vector<double> v;
    if (!o) return v;
    const Obj a = doc.resolve(*o);
    if (a.t != ObjType::Arr) return v;
    for (const Obj& e : a.a->v) {
        if (v.size() >= cap) break;
        const Obj n = doc.resolve(e);
        v.push_back(n.isNum() && std::isfinite(n.num()) ? n.num() : 0);
    }
    return v;
}

std::string joinNums(const std::vector<double>& v, size_t from = 0, size_t count = SIZE_MAX, const char* sep = ",") {
    std::string s;
    for (size_t i = from; i < v.size() && i - from < count; ++i) {
        if (i > from) s += sep;
        s += xfdfNum(v[i]);
    }
    return s;
}

// "#RRGGBB" for a colour array (grey, RGB or CMYK); empty when none.
std::string xfdfColour(const std::vector<double>& c) {
    double r, g, b;
    if (c.size() == 1) r = g = b = c[0];
    else if (c.size() == 3) r = c[0], g = c[1], b = c[2];
    else if (c.size() == 4) r = (1 - c[0]) * (1 - c[3]), g = (1 - c[1]) * (1 - c[3]), b = (1 - c[2]) * (1 - c[3]);
    else return {};
    char s[8];
    auto byte = [](double v) { return int(std::lround(std::clamp(v, 0.0, 1.0) * 255)); };
    std::snprintf(s, sizeof s, "#%02X%02X%02X", byte(r), byte(g), byte(b));
    return s;
}

std::string hexOf(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string s;
    s.reserve(bytes.size() * 2);
    for (unsigned char c : bytes) s += kHex[c >> 4], s += kHex[c & 15];
    return s;
}

// The file identifiers (/ID) as hex; empty when none.
std::pair<std::string, std::string> fileIds(Document& doc) {
    const Obj& t = doc.trailer();
    const Obj* id = t.t == ObjType::Dct ? t.d->get("ID") : nullptr;
    const Obj a = id ? doc.resolve(*id) : Obj();
    if (a.t != ObjType::Arr || a.a->v.size() < 2) return {};
    return {hexOf(stringBytes(doc.resolve(a.a->v[0]))), hexOf(stringBytes(doc.resolve(a.a->v[1])))};
}

class XfdfOut {
public:
    std::string s;
    void open(const char* el) { s += '<', s += el; }
    void attr(const char* k, std::string_view v) {
        s += ' ', s += k, s += "=\"";
        xmlEscape(s, v, true);
        s += '"';
    }
    void text(const char* el, std::string_view v) {
        s += '<', s += el, s += '>';
        xmlEscape(s, v);
        s += "</", s += el, s += ">\n";
    }
};

// A dictionary entry as text (a text string, a name, or a number); empty when absent.
std::string entryText(Document& doc, const Dict* d, const char* key) {
    const Obj* o = d->get(key);
    if (!o) return {};
    const Obj v = doc.resolve(*o);
    if (v.t == ObjType::Name) return nameString(v.str());
    if (v.t == ObjType::Str || v.t == ObjType::HexStr) return textString(v);
    return {};
}

void exportAnnot(Document& doc, XfdfOut& o, const Dict* ad, const char* element, int page, const std::string& name,
                 const std::unordered_map<uint32_t, std::string>& names, const Dict* popup) {
    o.open(element);
    o.attr("page", std::to_string(page));
    const std::vector<double> rect = numbers(doc, ad->get("Rect"), 4);
    if (rect.size() == 4)
        o.attr("rect", xfdfNum(std::min(rect[0], rect[2])) + "," + xfdfNum(std::min(rect[1], rect[3])) + "," +
                           xfdfNum(std::max(rect[0], rect[2])) + "," + xfdfNum(std::max(rect[1], rect[3])));
    o.attr("name", name);
    for (auto [key, attr] : {std::pair{"T", "title"}, {"Subj", "subject"}, {"M", "date"}, {"CreationDate", "creationdate"}})
        if (std::string v = entryText(doc, ad, key); !v.empty()) o.attr(attr, v);
    if (const Obj* f = ad->get("F")) {
        const int64_t v = toInt64(doc.resolve(*f).num());
        std::string list;
        for (int i = 0; i < 10; ++i)
            if (v & (int64_t(1) << i)) list += (list.empty() ? "" : ","), list += kXfdfFlags[i];
        if (!list.empty()) o.attr("flags", list);
    }
    if (std::string c = xfdfColour(numbers(doc, ad->get("C"), 4)); !c.empty()) o.attr("color", c);
    if (std::string c = xfdfColour(numbers(doc, ad->get("IC"), 4)); !c.empty()) o.attr("interior-color", c);
    if (const Obj* ca = ad->get("CA")) {
        const Obj v = doc.resolve(*ca);
        if (v.isNum() && v.num() < 1) o.attr("opacity", xfdfNum(std::clamp(v.num(), 0.0, 1.0)));
    }
    double width = -1;
    std::string style;
    std::vector<double> dashes;
    if (const Dict* bs = ad->get("BS") ? doc.dictOf(*ad->get("BS")) : nullptr) {
        if (const Obj* w = bs->get("W")) width = doc.resolve(*w).num(1);
        const std::string st = entryText(doc, bs, "S");
        static constexpr std::pair<const char*, const char*> kStyles[] = {
            {"D", "dash"}, {"B", "bevelled"}, {"I", "inset"}, {"U", "underline"}};
        for (auto [k, v] : kStyles)
            if (st == k) style = v;
        if (style == "dash") dashes = numbers(doc, bs->get("D"), 16);
    } else if (const std::vector<double> b = numbers(doc, ad->get("Border"), 3); b.size() == 3) {
        width = b[2];
    }
    if (const Dict* be = ad->get("BE") ? doc.dictOf(*ad->get("BE")) : nullptr)
        if (entryText(doc, be, "S") == "C") {
            style = "cloudy";
            if (const Obj* i = be->get("I")) o.attr("intensity", xfdfNum(doc.resolve(*i).num()));
        }
    if (width >= 0) o.attr("width", xfdfNum(width));
    if (!style.empty()) o.attr("style", style);
    if (!dashes.empty()) o.attr("dashes", joinNums(dashes));
    if (std::string it = entryText(doc, ad, "IT"); !it.empty()) o.attr("intent", it);
    if (const Obj* irt = ad->get("IRT"); irt && irt->t == ObjType::Ref) {
        auto it = names.find(irt->ref.num);
        if (it != names.end()) {
            o.attr("inreplyto", it->second);
            if (entryText(doc, ad, "RT") == "Group") o.attr("replyType", "group");
        }
    }
    if (std::string v = entryText(doc, ad, "State"); !v.empty()) o.attr("state", v);
    if (std::string v = entryText(doc, ad, "StateModel"); !v.empty()) o.attr("statemodel", v);
    const std::string_view el = element;
    if (el == "text" || el == "stamp" || el == "fileattachment")
        if (std::string v = entryText(doc, ad, "Name"); !v.empty()) o.attr("icon", v);
    if (el == "stamp" || el == "freetext")
        if (const Obj* r = ad->get("Rotate")) o.attr("rotation", xfdfNum(doc.resolve(*r).num()));
    if (el == "highlight" || el == "underline" || el == "strikeout" || el == "squiggly") {
        const std::vector<double> q = numbers(doc, ad->get("QuadPoints"));
        if (!q.empty()) o.attr("coords", joinNums(q, 0, q.size() - q.size() % 8));
    }
    auto lineEnds = [&](bool both) {
        const Obj* le = ad->get("LE");
        const Obj v = le ? doc.resolve(*le) : Obj();
        if (v.t == ObjType::Name) o.attr("head", nameString(v.str()));
        if (v.t == ObjType::Arr && !v.a->v.empty()) {
            const Obj h = doc.resolve(v.a->v[0]);
            if (h.t == ObjType::Name) o.attr("head", nameString(h.str()));
            if (both && v.a->v.size() > 1) {
                const Obj t = doc.resolve(v.a->v[1]);
                if (t.t == ObjType::Name) o.attr("tail", nameString(t.str()));
            }
        }
    };
    if (el == "line") {
        const std::vector<double> l = numbers(doc, ad->get("L"), 4);
        if (l.size() == 4) o.attr("start", joinNums(l, 0, 2)), o.attr("end", joinNums(l, 2, 2));
        lineEnds(true);
        for (auto [key, attr] : {std::pair{"LL", "leaderLength"}, {"LLE", "leaderExtended"}, {"LLO", "leaderOffset"}})
            if (const Obj* v = ad->get(key)) o.attr(attr, xfdfNum(doc.resolve(*v).num()));
        if (const Obj* cap = ad->get("Cap"); cap && doc.resolve(*cap).t == ObjType::Bool && doc.resolve(*cap).b)
            o.attr("caption", "yes");
    }
    if (el == "polyline") lineEnds(true);
    if (el == "freetext") {
        if (const Obj* q = ad->get("Q")) {
            const int64_t v = toInt64(doc.resolve(*q).num());
            o.attr("justification", v == 1 ? "centered" : v == 2 ? "right" : "left");
        }
        if (const std::vector<double> cl = numbers(doc, ad->get("CL"), 6); cl.size() == 4 || cl.size() == 6)
            o.attr("callout", joinNums(cl));
        lineEnds(false);
    }
    if (el == "freetext" || el == "square" || el == "circle" || el == "caret")
        if (const std::vector<double> rd = numbers(doc, ad->get("RD"), 4); rd.size() == 4) o.attr("fringe", joinNums(rd));
    if (el == "caret") o.attr("symbol", entryText(doc, ad, "Sy") == "P" ? "paragraph" : "none");
    EmbeddedFile file;
    std::vector<uint8_t> data;
    bool hasData = false;
    if (el == "fileattachment")
        if (const Obj* fs = ad->get("FS")) {
            file = fileSpec(doc, *fs);
            if (!file.name.empty()) o.attr("file", file.name);
            if (!file.mime.empty()) o.attr("mimetype", file.mime);
            if (!file.created.empty()) o.attr("creation", file.created);
            if (!file.modified.empty()) o.attr("modification", file.modified);
            if (!file.description.empty()) o.attr("description", file.description);
            hasData = readEmbeddedFile(doc, file, data);
            if (hasData) o.attr("size", std::to_string(data.size()));
        }
    o.s += ">\n";
    if (const Obj* c = ad->get("Contents")) {
        const std::string v = textString(doc.resolve(*c));
        if (!v.empty()) o.text("contents", v);
    }
    if (const Obj* rc = ad->get("RC")) {
        const Obj v = doc.resolve(*rc);
        std::string rich;
        if (v.t == ObjType::Str || v.t == ObjType::HexStr) rich = textString(v);
        else if (v.t == ObjType::Strm) {
            std::vector<uint8_t> b;
            if (doc.decode(v.s, b)) rich.assign(b.begin(), b.end());
        }
        XmlNode body;
        std::string error;
        // Only rich text that is itself well-formed goes in as markup.
        if (!rich.empty() && parseXml(rich, body, error) && body.local() == "body") {
            const size_t start = rich.find('<', rich.find("?>") == std::string::npos ? 0 : rich.find("?>") + 2);
            o.s += "<contents-richtext>";
            o.s.append(rich, start, std::string::npos);
            o.s += "</contents-richtext>\n";
        }
    }
    if (el == "polygon" || el == "polyline") {
        const std::vector<double> v = numbers(doc, ad->get("Vertices"));
        std::string s;
        for (size_t i = 0; i + 1 < v.size(); i += 2) s += (i ? ";" : ""), s += xfdfNum(v[i]) + "," + xfdfNum(v[i + 1]);
        o.text("vertices", s);
    }
    if (el == "ink") {
        o.s += "<inklist>\n";
        const Obj* il = ad->get("InkList");
        const Obj list = il ? doc.resolve(*il) : Obj();
        if (list.t == ObjType::Arr)
            for (const Obj& g : list.a->v) {
                const std::vector<double> v = numbers(doc, &g);
                std::string s;
                for (size_t i = 0; i + 1 < v.size(); i += 2) s += (i ? ";" : ""), s += xfdfNum(v[i]) + "," + xfdfNum(v[i + 1]);
                o.text("gesture", s);
            }
        o.s += "</inklist>\n";
    }
    if (el == "freetext") {
        if (std::string da = entryText(doc, ad, "DA"); !da.empty()) o.text("defaultappearance", da);
        if (std::string ds = entryText(doc, ad, "DS"); !ds.empty()) o.text("defaultstyle", ds);
    }
    if (hasData) {
        o.s += "<data MODE=\"raw\" encoding=\"hex\" length=\"" + std::to_string(data.size()) + "\">";
        o.s += hexOf(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
        o.s += "</data>\n";
    }
    if (popup) {
        o.open("popup");
        const std::vector<double> pr = numbers(doc, popup->get("Rect"), 4);
        if (pr.size() == 4) o.attr("rect", joinNums(pr));
        if (const Obj* op = popup->get("Open"); op && doc.resolve(*op).t == ObjType::Bool)
            o.attr("open", doc.resolve(*op).b ? "yes" : "no");
        if (const Obj* f = popup->get("F")) {
            const int64_t v = toInt64(doc.resolve(*f).num());
            std::string list;
            for (int i = 0; i < 10; ++i)
                if (v & (int64_t(1) << i)) list += (list.empty() ? "" : ","), list += kXfdfFlags[i];
            if (!list.empty()) o.attr("flags", list);
        }
        o.s += "/>\n";
    }
    o.s += "</", o.s += element, o.s += ">\n";
}

// Fields nested by their partial names.
struct XfdfFieldNode {
    std::string name;
    const FormField* field = nullptr;
    std::vector<XfdfFieldNode> kids;
};

void exportFields(XfdfOut& o, const std::vector<XfdfFieldNode>& nodes) {
    for (const XfdfFieldNode& n : nodes) {
        o.open("field");
        o.attr("name", n.name);
        o.s += ">\n";
        if (n.field) {
            const FormField& f = *n.field;
            if (f.type == FormField::Checkbox || f.type == FormField::Radio)
                o.text("value", f.values.empty() || f.values[0].empty() ? "Off" : f.values[0]);
            else if (f.values.empty())
                o.text("value", "");
            else
                for (const std::string& v : f.values) o.text("value", v);
        }
        exportFields(o, n.kids);
        o.s += "</field>\n";
    }
}

std::string exportXfdf(lp_document* d, uint32_t what, const char* fileName) {
    Document& doc = *d->doc;
    XfdfOut o;
    o.s = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<xfdf xmlns=\"http://ns.adobe.com/xfdf/\" xml:space=\"preserve\">\n";
    if (fileName && *fileName) {
        o.open("f");
        o.attr("href", fileName);
        o.s += "/>\n";
    }
    if (auto [orig, mod] = fileIds(doc); !orig.empty()) {
        o.open("ids");
        o.attr("original", orig);
        o.attr("modified", mod);
        o.s += "/>\n";
    }
    if (what & LP_XFDF_ANNOTS) {
        o.s += "<annots>\n";
        const size_t n = std::min(doc.pageCount(), size_t(d->pageGenCount.load()));
        for (size_t p = 0; p < n; ++p) {
            RefId pr;
            const Dict* pd = doc.pageRef(p, pr) ? doc.dictOf(makeRef(pr.num, pr.gen)) : nullptr;
            if (!pd) continue;
            uint32_t arrayNum;
            const std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
            // Names by object (an annotation without one gets one from its object), and popups by parent.
            std::unordered_map<uint32_t, std::string> names;
            std::unordered_map<uint32_t, const Dict*> popups;
            for (const Obj& r : refs) {
                const Dict* ad = doc.dictOf(r);
                if (!ad || r.t != ObjType::Ref) continue;
                std::string nm = entryText(doc, ad, "NM");
                names[r.ref.num] = nm.empty() ? "annot-" + std::to_string(r.ref.num) : nm;
                const Obj* st = ad->get("Subtype");
                const Obj* parent = ad->get("Parent");
                if (st && st->isName("Popup") && parent && parent->t == ObjType::Ref) popups[parent->ref.num] = ad;
            }
            int synthetic = 0;
            for (const Obj& r : refs) {
                const Dict* ad = doc.dictOf(r);
                const Obj* st = ad ? ad->get("Subtype") : nullptr;
                if (!st) continue;
                const char* element = nullptr;
                for (auto [sub, el] : kXfdfKinds)
                    if (st->isName(sub)) element = el;
                if (!element) continue;
                std::string name;
                const Dict* popup = nullptr;
                if (r.t == ObjType::Ref) {
                    name = names[r.ref.num];
                    if (auto it = popups.find(r.ref.num); it != popups.end()) popup = it->second;
                } else {
                    name = entryText(doc, ad, "NM");
                    if (name.empty()) name = "annot-" + std::to_string(p) + "-" + std::to_string(synthetic++);
                }
                if (!popup)
                    if (const Obj* pp = ad->get("Popup")) popup = doc.dictOf(*pp);
                exportAnnot(doc, o, ad, element, int(p), name, names, popup);
            }
        }
        o.s += "</annots>\n";
    }
    if (what & LP_XFDF_FIELDS) {
        const std::vector<FormField> form = readForm(doc);
        std::vector<XfdfFieldNode> roots;
        for (const FormField& f : form) {
            if (f.type == FormField::Push || f.type == FormField::Signature || f.type == FormField::Unknown) continue;
            std::vector<XfdfFieldNode>* level = &roots;
            size_t at = 0;
            XfdfFieldNode* node;
            while (true) {
                const size_t dot = f.name.find('.', at);
                const std::string part = f.name.substr(at, dot == std::string::npos ? std::string::npos : dot - at);
                auto it = std::find_if(level->begin(), level->end(), [&](const XfdfFieldNode& x) { return x.name == part; });
                if (dot == std::string::npos && it != level->end() && it->field) break;  // a name repeated: once
                if (it == level->end()) {
                    level->push_back({part, nullptr, {}});
                    it = level->end() - 1;
                }
                node = &*it;
                if (dot == std::string::npos) {
                    node->field = &f;
                    break;
                }
                level = &node->kids;
                at = dot + 1;
            }
        }
        o.s += "<fields>\n";
        exportFields(o, roots);
        o.s += "</fields>\n";
    }
    o.s += "</xfdf>\n";
    return std::move(o.s);
}

// ---- import

// The numbers in a list ("1,2;3 4"); false when any is not a number.
bool parseNums(std::string_view s, std::vector<double>& out, size_t cap = size_t(1) << 24) {
    out.clear();
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ',' || s[i] == ';' || s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        if (i >= s.size()) break;
        size_t j = i;
        while (j < s.size() && s[j] != ',' && s[j] != ';' && s[j] != ' ' && s[j] != '\t' && s[j] != '\n' && s[j] != '\r') ++j;
        const std::string tok(s.substr(i, j - i));
        char* end = nullptr;
        const double v = std::strtod(tok.c_str(), &end);
        if (end != tok.c_str() + tok.size() || !std::isfinite(v) || std::fabs(v) > 1e7 || out.size() >= cap) return false;
        out.push_back(v);
        i = j;
    }
    return true;
}

bool parseColour(const std::string* s, float* c) {
    if (!s || s->size() != 7 || (*s)[0] != '#') return false;
    for (int k = 0; k < 3; ++k) {
        unsigned v = 0;
        for (int j = 1; j <= 2; ++j) {
            const char h = (*s)[size_t(1 + 2 * k + j - 1)];
            unsigned d;
            if (h >= '0' && h <= '9') d = unsigned(h - '0');
            else if ((h | 0x20) >= 'a' && (h | 0x20) <= 'f') d = unsigned((h | 0x20) - 'a' + 10);
            else return false;
            v = v * 16 + d;
        }
        c[k] = float(v) / 255.f;
    }
    return true;
}

int64_t parseFlags(const std::string& s) {
    int64_t v = 0;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        std::string t = s.substr(i, j - i);
        t.erase(0, t.find_first_not_of(' '));
        t.erase(t.find_last_not_of(' ') + 1);
        for (char& c : t) c = char(std::tolower(static_cast<unsigned char>(c)));
        for (int k = 0; k < 10; ++k)
            if (t == kXfdfFlags[k]) v |= int64_t(1) << k;
        i = j + 1;
    }
    return v;
}

int lineEndOf(const std::string* s) {
    if (!s) return LP_LINE_END_NONE;
    for (int k = 0; k < 5; ++k)
        if (*s == kLineEnds[k]) return k;
    return LP_LINE_END_NONE;
}

// Hex digits into bytes; false when not hex.
bool unhex(std::string_view s, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(s.size() / 2);
    int hi = -1;
    for (char c : s) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') d = (c | 0x20) - 'a' + 10;
        else if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        else return false;
        if (hi < 0) hi = d;
        else out.push_back(uint8_t(hi * 16 + d)), hi = -1;
    }
    if (hi >= 0) out.push_back(uint8_t(hi * 16));
    return true;
}

bool inflateAll(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, size_t cap) {
    z_stream z{};
    if (inflateInit(&z) != Z_OK) return false;
    out.clear();
    z.next_in = const_cast<Bytef*>(in.data());
    z.avail_in = uInt(in.size());
    uint8_t buf[65536];
    int r;
    do {
        z.next_out = buf;
        z.avail_out = sizeof buf;
        r = inflate(&z, Z_NO_FLUSH);
        if (r != Z_OK && r != Z_STREAM_END) break;
        out.insert(out.end(), buf, buf + (sizeof buf - z.avail_out));
        if (out.size() > cap) r = Z_DATA_ERROR;
    } while (r == Z_OK && (z.avail_in || z.avail_out == 0));
    inflateEnd(&z);
    return r == Z_STREAM_END;
}

// Font size and text colour of a default appearance string ("/Helv 12 Tf 1 0 0 rg").
void parseDa(const std::string& da, float& size, float* colour, bool& hasColour) {
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < da.size()) {
        while (i < da.size() && std::isspace(static_cast<unsigned char>(da[i]))) ++i;
        size_t j = i;
        while (j < da.size() && !std::isspace(static_cast<unsigned char>(da[j]))) ++j;
        if (j > i) toks.push_back(da.substr(i, j - i));
        i = j;
    }
    auto num = [&](size_t k, double& v) {
        char* e = nullptr;
        v = std::strtod(toks[k].c_str(), &e);
        return e && *e == 0 && std::isfinite(v);
    };
    for (size_t k = 0; k < toks.size(); ++k) {
        double a, b, c;
        if (toks[k] == "Tf" && k >= 1 && num(k - 1, a) && a > 0 && a < 1000) size = float(a);
        if (toks[k] == "rg" && k >= 3 && num(k - 3, a) && num(k - 2, b) && num(k - 1, c))
            colour[0] = float(a), colour[1] = float(b), colour[2] = float(c), hasColour = true;
        if (toks[k] == "g" && k >= 1 && num(k - 1, a)) colour[0] = colour[1] = colour[2] = float(a), hasColour = true;
    }
}

// The space markup appearances leave around what they draw (core/nav/markup.cpp).
constexpr double kApMargin = 1;

// One annotation read from XFDF, made but not yet written.
struct XfdfMade {
    int page;
    uint32_t num;             // its object
    Dict* dict;
    std::string name;
    const XmlNode* node;
};

// Makes an annotation's dictionary from its XFDF element; null when it cannot. Called with the edit lock held.
Dict* xfdfAnnot(Document& doc, const XmlNode& n, RefId pref, const std::string& name) {
    std::pmr::memory_resource* mr = doc.arena();
    const std::string_view el = n.local();
    std::vector<double> rect;
    if (const std::string* r = n.attr("rect"); !r || !parseNums(*r, rect) || rect.size() != 4) rect.clear();
    else {
        if (rect[0] > rect[2]) std::swap(rect[0], rect[2]);
        if (rect[1] > rect[3]) std::swap(rect[1], rect[3]);
    }
    float colour[3] = {0, 0, 0};
    const bool hasColour = parseColour(n.attr("color"), colour);
    float fill[3];
    const bool hasFill = parseColour(n.attr("interior-color"), fill);
    double width = -1, opacity = 1;
    if (const std::string* w = n.attr("width")) {
        std::vector<double> v;
        if (parseNums(*w, v) && v.size() == 1 && v[0] >= 0 && v[0] < 1000) width = v[0];
    }
    if (const std::string* w = n.attr("opacity")) {
        std::vector<double> v;
        if (parseNums(*w, v) && v.size() == 1) opacity = std::clamp(v[0], 0.0, 1.0);
    }
    const XmlNode* cn = n.child("contents");
    const std::string contents = cn ? cn->text : std::string();
    std::vector<double> fringe;
    if (const std::string* f = n.attr("fringe"); !f || !parseNums(*f, fringe) || fringe.size() != 4) fringe.clear();
    auto inset = [&](std::vector<double>& r) {
        if (fringe.size() == 4 && r.size() == 4 && r[2] - r[0] > fringe[0] + fringe[2] && r[3] - r[1] > fringe[1] + fringe[3])
            r = {r[0] + fringe[0], r[1] + fringe[1], r[2] - fringe[2], r[3] - fringe[3]};
    };

    Dict* ad = nullptr;
    if (el == "ink") {
        InkPoints pts;
        if (const XmlNode* il = n.child("inklist"))
            for (const XmlNode& g : il->kids) {
                std::vector<double> v;
                if (g.local() != "gesture" || !parseNums(g.text, v) || v.size() < 2) continue;
                pts.xy.emplace_back(v.begin(), v.end() - long(v.size() % 2));
                pts.w.emplace_back();
            }
        if (pts.xy.empty()) return nullptr;
        lp_ink_style st;
        lp_ink_style_init(&st);
        if (hasColour) std::copy(colour, colour + 3, st.color);
        if (width > 0) st.width = float(width);
        st.opacity = float(opacity);
        ad = buildInk(doc, pts, st, pref, nullptr, name);
    } else if (el == "fileattachment") {
        const XmlNode* dn = n.child("data");
        const std::string* file = n.attr("file");
        if (!dn || !file || file->empty() || rect.size() != 4) return nullptr;
        const std::string* enc = dn->attr("encoding");
        if (enc && *enc != "hex") return nullptr;
        std::vector<uint8_t> data;
        if (!unhex(dn->text, data)) return nullptr;
        if (const std::string* filter = dn->attr("filter"); filter && !filter->empty()) {
            if (*filter != "FlateDecode") return nullptr;
            std::vector<uint8_t> raw;
            if (!inflateAll(data, raw, size_t(1) << 30)) return nullptr;
            data.swap(raw);
        }
        if (data.size() > (size_t(1) << 30)) return nullptr;
        lp_file_annot f;
        lp_file_annot_init(&f);
        f.x = rect[0] + kApMargin, f.y = rect[3] - kApMargin;  // the icon's corner, inside the drawing's margin
        f.data = data.data(), f.data_size = data.size();
        f.file_name = file->c_str();
        const std::string* mime = n.attr("mimetype");
        f.mime_type = mime ? mime->c_str() : nullptr;
        const std::string* desc = n.attr("description");
        f.description = desc ? desc->c_str() : nullptr;
        static constexpr const char* kIcons[] = {"PushPin", "Paperclip", "Graph", "Tag"};
        if (const std::string* icon = n.attr("icon"))
            for (int k = 0; k < 4; ++k)
                if (*icon == kIcons[k]) f.icon = k;
        if (hasColour) std::copy(colour, colour + 3, f.color);
        f.contents = contents.c_str();
        const std::string* mod = n.attr("modification");
        const std::string* cre = n.attr("creation");
        lp_status st = LP_OK;
        ad = fileAnnotDict(doc, &f, pref, nullptr, name, st, mod ? mod->c_str() : nullptr, cre ? cre->c_str() : nullptr);
    } else {
        int kind = 0;
        static constexpr std::pair<const char*, int> kKinds[] = {
            {"text", LP_MARKUP_NOTE},         {"freetext", LP_MARKUP_FREE_TEXT}, {"line", LP_MARKUP_LINE},
            {"square", LP_MARKUP_SQUARE},     {"circle", LP_MARKUP_CIRCLE},      {"polygon", LP_MARKUP_POLYGON},
            {"polyline", LP_MARKUP_POLYLINE}, {"highlight", LP_MARKUP_HIGHLIGHT}, {"underline", LP_MARKUP_UNDERLINE},
            {"squiggly", LP_MARKUP_SQUIGGLY}, {"strikeout", LP_MARKUP_STRIKEOUT}, {"stamp", LP_MARKUP_STAMP},
            {"caret", LP_MARKUP_CARET}};
        for (auto [e, k] : kKinds)
            if (el == e) kind = k;
        if (!kind) return nullptr;
        lp_markup m;
        lp_markup_init(&m, kind);
        std::string stampText;
        std::vector<float> pts;
        std::vector<lp_quad> quads;
        if (kind == LP_MARKUP_STAMP) {
            std::string icon = n.attr("icon") ? *n.attr("icon") : std::string("Draft");
            // Business stamps of some readers: "SBApproved", "SHSignHere".
            std::string bare = icon.size() > 2 && (icon.compare(0, 2, "SB") == 0 || icon.compare(0, 2, "SH") == 0)
                                   ? icon.substr(2) : icon;
            if (!bare.empty() && bare[0] == '#') bare.erase(0, 1);
            stampText = bare;
            if (lp_markup_init_stamp(&m, stampText.c_str()) || lp_markup_init_stamp(&m, icon.c_str())) {
                stampText = m.text ? m.text : stampText;
            }
            m.text = stampText.c_str();
        }
        if (hasColour) std::copy(colour, colour + 3, m.color);
        if (hasFill && kind != LP_MARKUP_FREE_TEXT) std::copy(fill, fill + 3, m.fill), m.has_fill = 1;
        if (width >= 0) m.width = float(width);
        m.opacity = float(opacity);
        m.contents = contents.c_str();
        if (rect.size() == 4) m.x0 = rect[0], m.y0 = rect[1], m.x1 = rect[2], m.y1 = rect[3];
        auto pairsOf = [&](const std::string* s) {
            std::vector<double> v;
            if (s && parseNums(*s, v) && v.size() == 2) pts.push_back(float(v[0])), pts.push_back(float(v[1]));
        };
        switch (kind) {
            case LP_MARKUP_HIGHLIGHT:
            case LP_MARKUP_UNDERLINE:
            case LP_MARKUP_STRIKEOUT:
            case LP_MARKUP_SQUIGGLY: {
                std::vector<double> q;
                if (const std::string* c = n.attr("coords"); c && parseNums(*c, q) && q.size() >= 8) {
                    // Upper-left, upper-right, lower-left, lower-right, as most writers put them.
                    for (size_t i = 0; i + 8 <= q.size(); i += 8)
                        quads.push_back({q[i + 4], q[i + 5], q[i + 6], q[i + 7], q[i + 2], q[i + 3], q[i], q[i + 1]});
                } else if (rect.size() == 4) {
                    quads.push_back({rect[0], rect[1], rect[2], rect[1], rect[2], rect[3], rect[0], rect[3]});
                }
                break;
            }
            case LP_MARKUP_NOTE:
                if (rect.size() == 4) pts = {float(rect[0] + kApMargin), float(rect[3] - kApMargin)};
                break;
            case LP_MARKUP_FREE_TEXT: {
                std::string da;
                if (const XmlNode* dn = n.child("defaultappearance")) da = dn->text;
                bool daColour = false;
                parseDa(da, m.font_size, m.color, daColour);
                if (!daColour && !hasColour) m.color[0] = m.color[1] = m.color[2] = 0;
                if (hasFill) std::copy(fill, fill + 3, m.fill), m.has_fill = 1;
                if (width < 0) m.width = 0;
                if (const std::string* j = n.attr("justification"))
                    m.align = *j == "centered" ? LP_ALIGN_CENTER : *j == "right" ? LP_ALIGN_RIGHT : LP_ALIGN_LEFT;
                const std::string it = n.attr("intent") ? *n.attr("intent") : std::string();
                if (it == "FreeTextTypeWriter" || it == "FreeTextTypewriter") m.intent = LP_FREE_TEXT_TYPEWRITER;
                std::vector<double> cl;
                if (it == "FreeTextCallout" && n.attr("callout") && parseNums(*n.attr("callout"), cl) &&
                    (cl.size() == 4 || cl.size() == 6)) {
                    m.intent = LP_FREE_TEXT_CALLOUT;
                    pts = {float(cl[0]), float(cl[1])};
                    if (cl.size() == 6) pts.push_back(float(cl[2])), pts.push_back(float(cl[3]));
                    m.line_start = lineEndOf(n.attr("head"));
                }
                std::vector<double> r = rect;
                inset(r);
                if (r.size() == 4) m.x0 = r[0], m.y0 = r[1], m.x1 = r[2], m.y1 = r[3];
                m.text = contents.c_str();
                m.contents = nullptr;
                break;
            }
            case LP_MARKUP_LINE:
                pairsOf(n.attr("start"));
                pairsOf(n.attr("end"));
                m.line_start = lineEndOf(n.attr("head"));
                m.line_end = lineEndOf(n.attr("tail"));
                break;
            case LP_MARKUP_SQUARE:
            case LP_MARKUP_CIRCLE: {
                std::vector<double> r = rect;
                inset(r);
                if (r.size() == 4) m.x0 = r[0], m.y0 = r[1], m.x1 = r[2], m.y1 = r[3];
                break;
            }
            case LP_MARKUP_POLYGON:
            case LP_MARKUP_POLYLINE: {
                std::vector<double> v;
                if (const XmlNode* vn = n.child("vertices"); vn && parseNums(vn->text, v))
                    for (size_t i = 0; i + 1 < v.size(); i += 2) pts.push_back(float(v[i])), pts.push_back(float(v[i + 1]));
                if (kind == LP_MARKUP_POLYLINE) {
                    m.line_start = lineEndOf(n.attr("head"));
                    m.line_end = lineEndOf(n.attr("tail"));
                }
                break;
            }
            case LP_MARKUP_CARET:
                // Drawn to fill the rectangle (below); the quad is only what the kind asks for.
                if (rect.size() == 4) quads.push_back({rect[0], rect[1], rect[2], rect[1], rect[2], rect[3], rect[0], rect[3]});
                m.text = contents.c_str();
                m.contents = nullptr;
                break;
            default: break;
        }
        m.points = pts.empty() ? nullptr : pts.data();
        m.point_count = int(pts.size() / 2);
        m.quads = quads.empty() ? nullptr : quads.data();
        m.quad_count = int(quads.size());
        MarkupSpec spec;
        const KindInfo* info = nullptr;
        if (!toSpec(&m, spec, info)) return nullptr;
        if (kind == LP_MARKUP_CARET) {
            std::vector<double> r = rect;
            if (r[2] - r[0] > 2 * kApMargin && r[3] - r[1] > 2 * kApMargin)
                r = {r[0] + kApMargin, r[1] + kApMargin, r[2] - kApMargin, r[3] - kApMargin};
            spec.points = {r[0], r[1], (r[0] + r[2]) / 2, r[3], r[2], r[1]};
        }
        ad = buildMarkup(doc, spec, *info, m, pref, nullptr, name);
        if (!ad) return nullptr;
        if (kind == LP_MARKUP_NOTE || kind == LP_MARKUP_STAMP)
            if (const std::string* icon = n.attr("icon"); icon && !icon->empty()) dictSet(*ad, "Name", makeName(*icon, mr));
        if (kind == LP_MARKUP_CARET && n.attr("symbol") && *n.attr("symbol") == "paragraph") dictSet(*ad, "Sy", makeName("P", mr));
    }
    if (!ad) return nullptr;
    // What XFDF says about it beyond its look.
    if (const std::string* v = n.attr("title")) dictSet(*ad, "T", textObj(*v, mr));
    if (const std::string* v = n.attr("subject")) dictSet(*ad, "Subj", textObj(*v, mr));
    if (const std::string* v = n.attr("date"); v && !v->empty()) dictSet(*ad, "M", makeString(*v, mr));
    if (const std::string* v = n.attr("creationdate"); v && !v->empty()) dictSet(*ad, "CreationDate", makeString(*v, mr));
    if (const std::string* v = n.attr("flags")) dictSet(*ad, "F", makeInt(parseFlags(*v)));
    if (el != "freetext" && el != "caret" && !contents.empty() && !ad->get("Contents"))
        dictSet(*ad, "Contents", textObj(contents, mr));
    if (const std::string* v = n.attr("intent"); v && !v->empty() && el != "freetext") dictSet(*ad, "IT", makeName(*v, mr));
    if (const std::string* v = n.attr("state"); v && !v->empty()) dictSet(*ad, "State", textObj(*v, mr));
    if (const std::string* v = n.attr("statemodel"); v && !v->empty()) dictSet(*ad, "StateModel", textObj(*v, mr));
    if (const XmlNode* rc = n.child("contents-richtext"); rc && !rc->inner.empty()) {
        std::string_view inner = rc->inner;
        while (!inner.empty() && std::isspace(static_cast<unsigned char>(inner.front()))) inner.remove_prefix(1);
        while (!inner.empty() && std::isspace(static_cast<unsigned char>(inner.back()))) inner.remove_suffix(1);
        if (!inner.empty()) dictSet(*ad, "RC", textObj(inner, mr));
    }
    return ad;
}

lp_status importXfdf(lp_document* d, const XmlNode& root, uint32_t what, lp_xfdf_report& rep) {
    Document& doc = *d->doc;
    const uint32_t perm = uint32_t(doc.permissions());
    const bool mayAnnot = (perm & kMayAnnotate) != 0, mayFill = (perm & (kMayAnnotate | kMayFillForms)) != 0;
    const XmlNode* annots = (what & LP_XFDF_ANNOTS) ? root.child("annots") : nullptr;
    const XmlNode* fields = (what & LP_XFDF_FIELDS) ? root.child("fields") : nullptr;
    if ((annots && !annots->kids.empty() && !mayAnnot) && !(fields && mayFill))
        return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow changing annotations");
    if ((fields && !fields->kids.empty() && !mayFill) && !(annots && mayAnnot))
        return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow filling in forms");
    if (const XmlNode* ids = root.child("ids"); ids && ids->attr("original")) {
        const std::string mine = fileIds(doc).first;
        std::string theirs = *ids->attr("original");
        for (char& c : theirs) c = char(std::toupper(static_cast<unsigned char>(c)));
        rep.same_document = mine.empty() ? -1 : mine == theirs ? 1 : 0;
    }
    // The field values, planned before anything changes.
    std::vector<FieldPlan> plans;
    std::vector<FormField> form;
    if (fields && mayFill) {
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            form = readForm(doc);
        }
        std::vector<std::pair<const XmlNode*, std::string>> stack;
        for (auto it = fields->kids.rbegin(); it != fields->kids.rend(); ++it) stack.push_back({&*it, ""});
        while (!stack.empty()) {
            auto [n, prefix] = stack.back();
            stack.pop_back();
            if (n->local() != "field" || !n->attr("name")) continue;
            const std::string full = prefix.empty() ? *n->attr("name") : prefix + "." + *n->attr("name");
            std::vector<std::string> values;
            bool hasValue = false;
            for (const XmlNode& k : n->kids)
                if (k.local() == "value") values.push_back(k.text), hasValue = true;
                else if (k.local() == "value-richtext" && values.empty()) values.push_back(k.text), hasValue = true;
            if (hasValue) {
                if (values.size() == 1 && values[0].empty()) values.clear();
                const size_t n0 = plans.size();
                if (planField(form, full, values, plans) == LP_OK) {
                    ++rep.fields_set;
                    // A field that already has the value is left as it is, its appearance too.
                    plans.erase(std::remove_if(plans.begin() + long(n0), plans.end(),
                                               [](const FieldPlan& p) {
                                                   const std::vector<std::string>& now = p.f->values;
                                                   if (p.isButton)
                                                       return p.state == (now.empty() || now[0].empty() ? "Off" : now[0]);
                                                   return p.values == now;
                                               }),
                                plans.end());
                } else {
                    ++rep.fields_skipped;
                }
            }
            for (auto it = n->kids.rbegin(); it != n->kids.rend(); ++it)
                if (it->local() == "field") stack.push_back({&*it, full});
        }
    } else if (fields) {
        for (const XmlNode& k : fields->kids) rep.fields_skipped += k.local() == "field";
    }

    std::vector<int> pages;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        doc.completePages();
        EditStep step(d, {});
        std::pmr::memory_resource* mr = doc.arena();
        const size_t pageCount = std::min(doc.pageCount(), size_t(d->pageGenCount.load()));
        // Per page: its annotation list as it will be, and the names made so far.
        struct PageEdit {
            RefId ref;
            const Dict* dict = nullptr;
            uint32_t arrayNum = 0;
            std::vector<Obj> refs;
            std::unordered_map<std::string, uint32_t> made;
        };
        std::map<int, PageEdit> edits;
        std::vector<XfdfMade> made;
        if (annots) {
            for (const XmlNode& n : annots->kids) {
                const std::string_view el = n.local();
                bool known = false;
                for (auto [sub, e] : kXfdfKinds) known = known || el == e;
                std::vector<double> pv;
                const std::string* ps = n.attr("page");
                if (!known || !mayAnnot || !ps || !parseNums(*ps, pv) || pv.size() != 1 || pv[0] < 0 ||
                    pv[0] >= double(pageCount) || pv[0] != std::floor(pv[0])) {
                    ++rep.annots_skipped;
                    continue;
                }
                const int page = int(pv[0]);
                auto [pit, fresh] = edits.try_emplace(page);
                PageEdit& pe = pit->second;
                if (fresh) {
                    if (!doc.pageRef(size_t(page), pe.ref) || !(pe.dict = doc.dictOf(makeRef(pe.ref.num, pe.ref.gen)))) {
                        edits.erase(pit);
                        ++rep.annots_skipped;
                        continue;
                    }
                    pe.refs = pageAnnots(doc, pe.dict, pe.arrayNum);
                }
                std::string name = n.attr("name") ? *n.attr("name") : std::string();
                if (name.size() > 512) name.resize(512);
                uint32_t num = 0;
                if (!name.empty()) {
                    if (auto it = pe.made.find(name); it != pe.made.end()) {
                        num = it->second;
                    } else {
                        Obj r;
                        const Dict* found;
                        if (findAnnot(doc, pe.dict, name.c_str(), r, found) && r.t == ObjType::Ref) {
                            num = r.ref.num;
                            // Its popup goes; one comes back if the XFDF has one.
                            if (const Obj* pp = found->get("Popup"); pp && pp->t == ObjType::Ref)
                                pe.refs.erase(std::remove_if(pe.refs.begin(), pe.refs.end(),
                                                             [&](const Obj& x) { return x.t == ObjType::Ref && x.ref.num == pp->ref.num; }),
                                              pe.refs.end());
                        }
                    }
                } else {
                    Obj r;
                    const Dict* found;
                    do name = "lp-" + randomHex(8);
                    while (findAnnot(doc, pe.dict, name.c_str(), r, found) || pe.made.count(name));
                }
                Dict* ad = xfdfAnnot(doc, n, pe.ref, name);
                if (!ad) {
                    ++rep.annots_skipped;
                    continue;
                }
                if (!num) {
                    num = doc.newObjectNumber();
                    pe.refs.push_back(makeRef(num, 0));
                    ++rep.annots_added;
                } else {
                    // A replaced one keeps its place; one replaced twice in the same XFDF counts once.
                    for (XfdfMade& x : made)
                        if (x.page == page && x.num == num) x.dict = nullptr;
                    if (!pe.made.count(name)) ++rep.annots_replaced;
                }
                pe.made[name] = num;
                made.push_back({page, num, ad, name, &n});
            }
            // Replies, popups; then everything written.
            for (XfdfMade& x : made) {
                if (!x.dict) continue;
                PageEdit& pe = edits[x.page];
                if (const std::string* irt = x.node->attr("inreplyto"); irt && !irt->empty()) {
                    uint32_t target = 0;
                    if (auto it = pe.made.find(*irt); it != pe.made.end()) target = it->second;
                    else {
                        Obj r;
                        const Dict* found;
                        if (findAnnot(doc, pe.dict, irt->c_str(), r, found) && r.t == ObjType::Ref) target = r.ref.num;
                    }
                    if (target && target != x.num) {
                        // An object written again keeps its generation (one replaced here too).
                        dictSet(*x.dict, "IRT", makeRef(target, doc.objectGeneration(target)));
                        const std::string* rt = x.node->attr("replyType");
                        if (rt && (*rt == "group" || *rt == "Group")) dictSet(*x.dict, "RT", makeName("Group", mr));
                    }
                }
                if (const XmlNode* pn = x.node->child("popup")) {
                    std::vector<double> pr;
                    if (const std::string* r = pn->attr("rect"); r && parseNums(*r, pr) && pr.size() == 4) {
                        Dict* pd = newDict(mr);
                        dictSet(*pd, "Type", makeName("Annot", mr));
                        dictSet(*pd, "Subtype", makeName("Popup", mr));
                        dictSet(*pd, "Rect", numArray({pr[0], pr[1], pr[2], pr[3]}, mr));
                        dictSet(*pd, "Parent", makeRef(x.num, doc.objectGeneration(x.num)));
                        dictSet(*pd, "Open", makeBool(pn->attr("open") && *pn->attr("open") == "yes"));
                        if (const std::string* f = pn->attr("flags")) dictSet(*pd, "F", makeInt(parseFlags(*f)));
                        dictSet(*pd, "P", makeRef(pe.ref.num, pe.ref.gen));
                        const uint32_t pnum = doc.newObjectNumber();
                        doc.setObject(pnum, makeDict(pd));
                        dictSet(*x.dict, "Popup", makeRef(pnum, 0));
                        pe.refs.push_back(makeRef(pnum, 0));
                    }
                }
                doc.setObject(x.num, makeDict(x.dict));
            }
            for (auto& [page, pe] : edits) {
                // The list as it will be, with the replaced entries pointing at their objects' generation.
                for (Obj& r : pe.refs)
                    if (r.t == ObjType::Ref && r.ref.gen == 0 && doc.objectGeneration(r.ref.num))
                        r = makeRef(r.ref.num, doc.objectGeneration(r.ref.num));
                setPageAnnots(doc, pe.ref, pe.dict, pe.arrayNum, pe.refs);
                pages.push_back(page);
            }
        }
        if (!plans.empty())
            if (lp_status st = applyFields(doc, plans, pages); st != LP_OK) return st;
        std::sort(pages.begin(), pages.end());
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
        step.pages = pages;
        step.commit();
    }
    for (int p : pages)
        if (p >= 0) edited(d, p);
    if (!pages.empty() || !plans.empty()) {
        d->gen.fetch_add(1, std::memory_order_acq_rel);
        d->dirty.store(true, std::memory_order_release);
    }
    return LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_export_xfdf(lp_document* d, uint32_t what, const char* fileName, lp_xfdf** out) {
    if (!d || !out || !(what & (LP_XFDF_ANNOTS | LP_XFDF_FIELDS)) || (what & ~uint32_t(LP_XFDF_ANNOTS | LP_XFDF_FIELDS)))
        return fail(LP_ERR_ARGUMENT, "null argument or nothing to export");
    *out = nullptr;
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto x = std::make_unique<lp_xfdf>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        x->data = exportXfdf(d, what, fileName);
    }
    *out = x.release();
    return LP_OK;
    LP_GUARD_END
}

const char* lp_xfdf_data(const lp_xfdf* x, size_t* size) {
    if (size) *size = x ? x->data.size() : 0;
    return x ? x->data.c_str() : "";
}

void lp_xfdf_close(lp_xfdf* x) { delete x; }

void lp_xfdf_report_init(lp_xfdf_report* r) {
    if (!r) return;
    std::memset(r, 0, sizeof *r);
    r->size = sizeof *r;
    r->same_document = -1;
}

lp_status lp_document_import_xfdf(lp_document* d, const void* data, size_t size, uint32_t what, lp_xfdf_report* report) {
    if (!d || (!data && size) || !(what & (LP_XFDF_ANNOTS | LP_XFDF_FIELDS)) ||
        (what & ~uint32_t(LP_XFDF_ANNOTS | LP_XFDF_FIELDS)) || (report && report->size < sizeof(lp_xfdf_report)))
        return fail(LP_ERR_ARGUMENT, "null argument, nothing to import or an uninitialised report");
    if (size > (size_t(1) << 31)) return fail(LP_ERR_ARGUMENT, "more than 2 GiB of XFDF");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    lp_xfdf_report rep;
    lp_xfdf_report_init(&rep);
    XmlNode root;
    std::string error;
    if (!parseXml(std::string_view(static_cast<const char*>(data), size), root, error))
        return fail(LP_ERR_FORMAT, ("not well-formed XML: " + error).c_str());
    if (root.local() != "xfdf") return fail(LP_ERR_FORMAT, "not XFDF");
    std::lock_guard<std::mutex> sk(d->saveMu);
    const lp_status st = importXfdf(d, root, what, rep);
    if (st == LP_OK && report) *report = rep;
    return st;
    LP_GUARD_END
}

extern "C++" {
namespace {

// The incremental update for the unsaved edits (empty when there are none), and the offset of its xref
// section. Called with saveMu held.
lp_status buildSave(lp_document* d, std::string& update, uint64_t& xref, bool& xrefStream) {
    update.clear();
    Document& doc = *d->doc;
    const std::vector<uint32_t> nums = doc.unsavedObjects();
    if (nums.empty()) return LP_OK;
    if (const char* why = notEditable(d)) return fail(LP_ERR_READ_ONLY, why);
    const ByteSource& src = doc.source();
    UpdateOptions o;
    o.baseSize = src.size() + d->tail.size();
    const uint8_t last = d->tail.empty() ? (src.size() ? src.data()[src.size() - 1] : 0) : uint8_t(d->tail.back());
    o.baseEndsWithEol = last == '\n' || last == '\r';
    o.prevXref = d->tail.empty() ? doc.startXref() : d->lastXref;
    o.trailer = doc.trailer().d;
    const Obj* ty = o.trailer->get("Type");
    xrefStream = d->tail.empty() ? ty && ty->isName("XRef") : d->xrefStream;
    o.xrefStream = xrefStream;
    std::vector<UpdateObject> objs;
    {
        auto lk = doc.editLock();
        if (xrefStream) o.xrefStreamNum = doc.newObjectNumber();
        o.size = doc.nextSize();
        for (uint32_t n : nums) {
            const uint16_t gen = doc.objectGeneration(n);
            objs.push_back({n, gen, doc.encryptForWrite(doc.resolve(makeRef(n, 0)), n, gen)});
        }
    }
    std::string id;
    const std::string hex = randomHex(16);
    decodeHex(hex, id);
    o.newId = id;
    update = buildUpdate(objs, o);
    const size_t at = update.rfind("startxref");
    if (at == std::string::npos) return fail(LP_ERR_FORMAT, "cannot write the update");
    xref = std::strtoull(update.c_str() + at + 9, nullptr, 10);
    return LP_OK;
}

// After a save: the update is part of the file.
void saved(lp_document* d, const std::string& update, uint64_t xref, bool xrefStream) {
    if (!update.empty()) {
        d->tail += update;
        d->lastXref = xref;
        d->xrefStream = xrefStream;
        d->doc->markSaved();
    }
    d->dirty.store(false, std::memory_order_release);
    d->gen.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lk(d->printMu);
    d->printValid = false;
}

#ifndef _WIN32
bool writeAll(int fd, const void* p, size_t n, uint64_t at) {
    const char* c = static_cast<const char*>(p);
    while (n) {
        const ssize_t k = pwrite(fd, c, n, off_t(at));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        c += k;
        n -= size_t(k);
        at += uint64_t(k);
    }
    return true;
}

// The whole file (as opened, earlier saves, this update) written to fd from offset 0.
bool writeWhole(lp_document* d, int fd, const std::string& update) {
    const ByteSource& src = d->doc->source();
    uint64_t at = 0;
    if (!writeAll(fd, src.data(), src.size(), at)) return false;
    at += src.size();
    if (!writeAll(fd, d->tail.data(), d->tail.size(), at)) return false;
    at += d->tail.size();
    if (!writeAll(fd, update.data(), update.size(), at)) return false;
    at += update.size();
    return ftruncate(fd, off_t(at)) == 0 && fsync(fd) == 0;
}
#endif

}  // namespace
}  // extern "C++"

extern "C++" {
namespace {

// Writes the file with 'update' appended to 'path': appended in place when it is the file the document was
// opened from (which must not have changed), otherwise the whole file. Called with saveMu held.
lp_status writeUpdate(lp_document* d, const char* path, const std::string& update) {
    const uint64_t base = d->doc->source().size() + d->tail.size();
#ifdef _WIN32
    namespace fs = std::filesystem;
    const fs::path target(std::u8string(reinterpret_cast<const char8_t*>(path), std::strlen(path)));
    std::error_code ec;
    const bool inPlace = d->file.kind == FileStamp::Path &&
                         fs::equivalent(target, fs::path(std::u8string(reinterpret_cast<const char8_t*>(d->file.path.data()), d->file.path.size())), ec) &&
                         fs::file_size(target, ec) == base;
    if (inPlace) {
        std::ofstream f(target, std::ios::binary | std::ios::app);
        f.write(update.data(), std::streamsize(update.size()));
        if (!f.flush()) return fail(LP_ERR_IO, "cannot write the file");
    } else {
        fs::path tmp = target;
        tmp += ".lp-" + randomHex(4);
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            const ByteSource& src = d->doc->source();
            f.write(reinterpret_cast<const char*>(src.data()), std::streamsize(src.size()));
            f.write(d->tail.data(), std::streamsize(d->tail.size()));
            f.write(update.data(), std::streamsize(update.size()));
            if (!f.flush()) {
                f.close();
                fs::remove(tmp, ec);
                return fail(LP_ERR_IO, "cannot write the file");
            }
        }
        fs::rename(tmp, target, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return fail(LP_ERR_IO, "cannot replace the file");
        }
    }
#else
    struct stat st;
    const bool same = d->file.kind != FileStamp::None && stat(path, &st) == 0 && uint64_t(st.st_dev) == d->file.dev &&
                      uint64_t(st.st_ino) == d->file.ino;
    if (same && uint64_t(st.st_size) != base) return fail(LP_ERR_IO, "the file changed on disk since it was opened");
    if (same) {
        if (!update.empty()) {
            const int fd = open(path, O_WRONLY | O_CLOEXEC);
            if (fd < 0) return fail(LP_ERR_IO, "cannot open the file for writing");
            const bool ok = writeAll(fd, update.data(), update.size(), base) && fsync(fd) == 0;
            close(fd);
            if (!ok) return fail(LP_ERR_IO, "cannot write the file");
        }
    } else {
        const std::string tmp = std::string(path) + ".lp-" + randomHex(4);
        const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0) return fail(LP_ERR_IO, "cannot create the file");
        const bool ok = writeWhole(d, fd, update);
        close(fd);
        if (!ok || std::rename(tmp.c_str(), path) != 0) {
            unlink(tmp.c_str());
            return fail(LP_ERR_IO, "cannot write the file");
        }
    }
#endif
    return LP_OK;
}

// After a save to 'path': the document stands for the file written.
void standFor(lp_document* d, const char* path) {
    FileStamp stamp;
    stamp.kind = FileStamp::Path;
    stamp.path = path;
    if (readStamp(stamp, stamp) == LP_FILE_UNCHANGED) {
#ifndef _WIN32
        if (d->file.kind == FileStamp::Descriptor && d->file.fd >= 0) close(d->file.fd);
#endif
        d->file = std::move(stamp);
    }
}

}  // namespace
}  // extern "C++"

lp_status lp_document_save(lp_document* d, const char* path) {
    if (!d || !path || !*path) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::string update;
    uint64_t xref = 0;
    bool xs = false;
    if (lp_status st = buildSave(d, update, xref, xs); st != LP_OK) return st;
    if (lp_status st = writeUpdate(d, path, update); st != LP_OK) return st;
    saved(d, update, xref, xs);
    standFor(d, path);
    return LP_OK;
    LP_GUARD_END
}

// Signing in two steps: the session prepared, what to sign, the signature value and the file written.
struct lp_sign_session {
    crypto::Hash::Algorithm digest = crypto::Hash::Sha256;
    cms::KeyType key = cms::KeyType::Rsa;
    uint64_t baseSize = 0;      // bytes of the file the update is appended to
    std::string update;         // the incremental update, /Contents a run of zeros and /ByteRange filled in
    uint64_t contentsAt = 0;    // the first hex digit of /Contents in 'update'
    uint64_t contentsLen = 0;   // its hex digits
    der::Bytes messageDigest;   // of the byte range
    der::Bytes signedAttrs;
    der::Bytes certificate;
    std::vector<der::Bytes> chain;
    der::Bytes signature;       // the CMS, once the signature value is set
    // For a document to stand for the file written: where each object of the update starts in it (but the
    // cross-reference stream), its newest cross-reference section, the pages of the field's widgets, and
    // whether the update changes the page tree (a page appended).
    std::vector<std::pair<uint32_t, uint64_t>> objects;
    uint64_t xref = 0;
    bool xrefStream = false;
    std::vector<int> pages;
    bool pageTree = false;
    // Time-stamps: a document time-stamp's session (no signer: its "signature" is the token), the policy and the
    // nonce of the request.
    bool docTimestamp = false;
    std::string tsaPolicy;
    der::Bytes nonce;
};

extern "C++" {
namespace leyenda::capi {

bool signDigestOf(int v, crypto::Hash::Algorithm& a) {
    switch (v) {
        case LP_SIGN_SHA256: a = crypto::Hash::Sha256; return true;
        case LP_SIGN_SHA384: a = crypto::Hash::Sha384; return true;
        case LP_SIGN_SHA512: a = crypto::Hash::Sha512; return true;
        default: return false;
    }
}

bool signKeyOf(int v, cms::KeyType& k) {
    switch (v) {
        case LP_SIGN_RSA: k = cms::KeyType::Rsa; return true;
        case LP_SIGN_RSA_PSS: k = cms::KeyType::RsaPss; return true;
        case LP_SIGN_ECDSA: k = cms::KeyType::Ecdsa; return true;
        default: return false;
    }
}

bool validOid(const char* v) {
    // two arcs or more, the first 0, 1 or 2, digits without leading zeros
    int arcs = 0;
    for (const char* q = v; *q; ++arcs) {
        if (*q < '0' || *q > '9' || (*q == '0' && q[1] >= '0' && q[1] <= '9')) return false;
        if (arcs == 0 && (*q > '2' || (q[1] >= '0' && q[1] <= '9'))) return false;
        while (*q >= '0' && *q <= '9') ++q;
        if (*q == '.' && !*++q) return false;
        if (*q && (*q < '0' || *q > '9')) return false;
    }
    return arcs >= 2;
}

// A request's nonce: 8 bytes from the system's random source, a positive INTEGER's contents.
der::Bytes newNonce() {
    std::random_device rd;
    der::Bytes n(8);
    for (size_t i = 0; i < n.size(); i += 4) {
        const uint32_t v = rd();
        for (size_t k = 0; k < 4; ++k) n[i + k] = uint8_t(v >> (8 * k));
    }
    n[0] = uint8_t((n[0] & 0x7f) | 0x40);  // positive, and no leading zero to strip
    return n;
}

lp_status checkedCertificate(const void* p, size_t n, der::Bytes& out) {
    if (!p || !n || n > (size_t(1) << 20)) return fail(LP_ERR_ARGUMENT, "a certificate is missing or over 1 MiB");
    out.assign(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    if (!x509::parseCertificate(out.data(), out.size())) return fail(LP_ERR_FORMAT, "a certificate cannot be read");
    return LP_OK;
}

bool signPolicy(int policy, cms::SignaturePolicy& pol) {
    if (policy != LP_SIGN_POLICY_AGE_1_9) return false;
    // the policy document's SHA-1 as the policy gives it, "G7roucf600+f03r/o0bAOQ6WAs0=" in Base64
    static const uint8_t kAgeHash[20] = {0x1b, 0xba, 0xe8, 0xb9, 0xc7, 0xfa, 0xd3, 0x4f, 0x9f, 0xd3,
                                         0x7a, 0xff, 0xa3, 0x46, 0xc0, 0x39, 0x0e, 0x96, 0x02, 0xcd};
    pol.oid = "2.16.724.1.3.1.1.2.1.9";
    pol.hashAlgorithm = crypto::Hash::Sha1;
    pol.hash.assign(kAgeHash, kAgeHash + sizeof kAgeHash);
    pol.uri = "https://sede.administracion.gob.es/politica_de_firma_anexo_1.pdf";
    return true;
}

lp_status signatureFrom(crypto::Hash::Algorithm digest, cms::KeyType key, const der::Bytes& signedAttrs,
                        const der::Bytes& certificate, const std::vector<der::Bytes>& chain, const void* signature,
                        size_t size, uint32_t flags, der::Bytes& out) {
    const uint8_t* p = static_cast<const uint8_t*>(signature);
    cms::SignedDataInput in;
    in.digestAlgorithm = digest;
    in.signedAttrs = signedAttrs;
    in.signatureAlgorithm = cms::signatureAlgorithm(key, digest);
    if (flags & LP_SIGN_ECDSA_RAW) {
        if (key != cms::KeyType::Ecdsa) return fail(LP_ERR_ARGUMENT, "the raw form is for ECDSA signatures");
        in.signature = cms::ecdsaRawToDer(p, size);
        if (in.signature.empty()) return fail(LP_ERR_ARGUMENT, "not an ECDSA signature as r and s");
    } else {
        in.signature.assign(p, p + size);
    }
    in.signerCertificate = certificate;
    in.chain = chain;
    out = cms::signedData(in);
    if (out.empty()) return fail(LP_ERR_FORMAT, "cannot make the signature");
    return LP_OK;
}

lp_status timestampToken(const void* reply, size_t size, const tsp::Request& req, der::Bytes& token) {
    const uint8_t* p = static_cast<const uint8_t*>(reply);
    tsp::Response resp;
    if (!tsp::parseResponse(p, size, resp)) {
        // the token alone
        resp = tsp::Response();
        if (!tsp::parseToken(p, size, resp.signedData, resp.info)) return fail(LP_ERR_FORMAT, "not a time-stamp reply");
        resp.status = 0;
        der::Tlv t;
        if (!der::read(p, p + size, t)) return fail(LP_ERR_FORMAT, "not a time-stamp reply");
        resp.token.assign(p, t.next);
    }
    switch (tsp::check(resp, req)) {
        case tsp::Check::Ok: break;
        case tsp::Check::NotGranted:
            return fail(LP_ERR_ARGUMENT, resp.statusText.empty() ? "the authority refused the request"
                                                                 : ("the authority refused: " + resp.statusText).c_str());
        case tsp::Check::NoToken:
        case tsp::Check::WrongContent: return fail(LP_ERR_FORMAT, "the reply holds no time-stamp token");
        case tsp::Check::WrongImprint: return fail(LP_ERR_ARGUMENT, "the time-stamp is not for this signature");
        case tsp::Check::WrongNonce: return fail(LP_ERR_ARGUMENT, "the time-stamp answers another request");
    }
    token = std::move(resp.token);
    return LP_OK;
}

lp_status withSignatureTimestamp(const der::Bytes& cmsBytes, const der::Bytes& token, der::Bytes& out) {
    cms::SignedData sd;
    if (!cms::parseSignedData(cmsBytes.data(), cmsBytes.size(), sd) || sd.signers.empty())
        return fail(LP_ERR_ARGUMENT, "no signature value set yet");
    if (sd.signers[0].unsignedAttr(cms::oid::kSignatureTimeStamp))
        return fail(LP_ERR_ARGUMENT, "the signature already has a time-stamp");
    out = cms::addUnsignedAttribute(cmsBytes.data(), cmsBytes.size(),
                                    cms::Attribute{std::string(cms::oid::kSignatureTimeStamp), {token}});
    if (out.empty()) return fail(LP_ERR_FORMAT, "cannot add the time-stamp");
    return LP_OK;
}

}  // namespace leyenda::capi
}  // extern "C++"

using leyenda::capi::checkedCertificate;
using leyenda::capi::newNonce;
using leyenda::capi::signDigestOf;
using leyenda::capi::signKeyOf;
using leyenda::capi::validOid;

extern "C++" {
namespace {

constexpr int64_t kRangePlaceholder = 9999999999;  // as wide as any offset written in its place
constexpr size_t kMaxSignPages = 16384;            // pages with a widget of one signature
constexpr char kSessionMagic[8] = {'L', 'P', 'S', 'I', 'G', 'N', 2, '\n'};


std::string pdfDateOf(int64_t t) {
    int y, mo, d, h, mi, s;
    der::civilFromSeconds(t, y, mo, d, h, mi, s);
    char b[64];
    std::snprintf(b, sizeof b, "D:%04d%02d%02d%02d%02d%02dZ", std::clamp(y, 0, 9999), mo, d, h, mi, s);
    return b;
}

// The digest of the file prepared: the document's bytes and the update, without /Contents' value.
der::Bytes rangeDigest(lp_document* d, const lp_sign_session& s) {
    crypto::Hash h(s.digest);
    const ByteSource& src = d->doc->source();
    h.update(src.data(), src.size());
    h.update(reinterpret_cast<const uint8_t*>(d->tail.data()), d->tail.size());
    const uint8_t* u = reinterpret_cast<const uint8_t*>(s.update.data());
    h.update(u, size_t(s.contentsAt - 1));
    const size_t after = size_t(s.contentsAt + s.contentsLen + 1);
    h.update(u + after, s.update.size() - after);
    der::Bytes out(crypto::Hash::size(s.digest));
    h.finish(out.data());
    return out;
}

der::Bytes digestOf(crypto::Hash::Algorithm a, const der::Bytes& b) {
    crypto::Hash h(a);
    h.update(b.data(), b.size());
    der::Bytes out(crypto::Hash::size(a));
    h.finish(out.data());
    return out;
}

void putU64(std::string& o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o += char(v >> (8 * i) & 0xff);
}

void putBlob(std::string& o, const void* p, size_t n) {
    putU64(o, n);
    o.append(static_cast<const char*>(p), n);
}

struct SessionReader {
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    uint64_t u64() {
        if (e - p < 8) {
            ok = false;
            return 0;
        }
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
        p += 8;
        return v;
    }
    template <class T>
    void blob(T& out) {
        const uint64_t n = u64();
        if (!ok || n > uint64_t(e - p)) {
            ok = false;
            return;
        }
        out.assign(reinterpret_cast<const typename T::value_type*>(p), reinterpret_cast<const typename T::value_type*>(p + n));
        p += n;
    }
};

std::string serialise(const lp_sign_session& s) {
    std::string o(kSessionMagic, sizeof kSessionMagic);
    o += char(s.digest);
    o += char(s.key);
    putU64(o, s.baseSize);
    putU64(o, s.contentsAt);
    putU64(o, s.contentsLen);
    putBlob(o, s.update.data(), s.update.size());
    putBlob(o, s.messageDigest.data(), s.messageDigest.size());
    putBlob(o, s.signedAttrs.data(), s.signedAttrs.size());
    putBlob(o, s.certificate.data(), s.certificate.size());
    putU64(o, s.chain.size());
    for (const der::Bytes& c : s.chain) putBlob(o, c.data(), c.size());
    putBlob(o, s.signature.data(), s.signature.size());
    putU64(o, s.xref);
    putU64(o, s.xrefStream);
    putU64(o, s.pages.size());
    for (int p : s.pages) putU64(o, uint64_t(p));
    putU64(o, s.pageTree);
    putU64(o, s.objects.size());
    for (const auto& [num, at] : s.objects) {
        putU64(o, num);
        putU64(o, at);
    }
    putU64(o, s.docTimestamp);
    putBlob(o, s.tsaPolicy.data(), s.tsaPolicy.size());
    putBlob(o, s.nonce.data(), s.nonce.size());
    return o;
}


// The time-stamp request a session asks for: over the signature value, or for a document time-stamp over
// the byte range. False when there is nothing to time-stamp yet.
bool timestampRequest(const lp_sign_session& s, tsp::Request& r) {
    r.hashAlgorithm = s.digest;
    r.policy = s.tsaPolicy;
    r.nonce = s.nonce;
    r.certReq = true;
    if (s.docTimestamp) {
        r.imprint = s.messageDigest;
        return true;
    }
    cms::SignedData sd;
    if (s.signature.empty() || !cms::parseSignedData(s.signature.data(), s.signature.size(), sd) || sd.signers.empty())
        return false;
    r.imprint = digestOf(s.digest, sd.signers[0].signature);
    return true;
}

// The session's update is one prepare could have made: /Contents a run of zeros between its delimiters.
bool consistent(const lp_sign_session& s) {
    if (s.contentsAt < 1 || s.contentsLen < 2 || s.contentsLen % 2 || s.contentsAt + s.contentsLen + 1 > s.update.size())
        return false;
    if (s.update[size_t(s.contentsAt - 1)] != '<' || s.update[size_t(s.contentsAt + s.contentsLen)] != '>') return false;
    for (size_t i = size_t(s.contentsAt); i < size_t(s.contentsAt + s.contentsLen); ++i)
        if (s.update[i] != '0') return false;
    for (const auto& o : s.objects)
        if (o.first == 0 || o.second >= s.update.size()) return false;
    return s.messageDigest.size() == crypto::Hash::size(s.digest) && s.signedAttrs.empty() == s.docTimestamp &&
           s.signature.size() * 2 <= s.contentsLen && s.nonce.size() <= 32 && s.tsaPolicy.size() <= 256;
}


// The signature dictionary, the field (a new widget on 'page', or the existing one given /V) and the form,
// set in the document. Called with the edit lock held, in an edit step that is rolled back.
Obj stampImage(Document& doc, const lp_image_stamp& st, const char*& err);

// What a visible signature shows.
struct SignLook {
    std::string text;                 // the template expanded
    const ttf::Face* face = nullptr;  // the font, embedded as a subset; null: Helvetica
    std::vector<int> pages;           // the new field's widgets; empty: o->page
    bool newPage = false;             // a blank page appended for the widget
};

// The font of the appearances: a Type0 font over the subset of 'face' (Identity-H, glyph ids as codes) with the
// widths and characters of the glyphs used, or Helvetica.
Obj appearanceFont(Document& doc, const ttf::Face* face, const std::map<uint16_t, char32_t>& used) {
    std::pmr::memory_resource* mr = doc.arena();
    auto put = [&](Obj o) {
        const uint32_t n = doc.newObjectNumber();
        doc.setObject(n, o);
        return makeRef(n, 0);
    };
    auto stream = [&](Dict* dict, const std::string& data, bool flate) {
        std::string bytes = data;
        if (flate) {
            uLongf zn = compressBound(uLong(data.size()));
            std::string z(zn, '\0');
            if (compress2(reinterpret_cast<Bytef*>(z.data()), &zn, reinterpret_cast<const Bytef*>(data.data()),
                          uLong(data.size()), 6) == Z_OK) {
                z.resize(zn);
                bytes = z;
                dictSet(*dict, "Filter", makeName("FlateDecode", mr));
            }
        }
        auto* b = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(bytes.size(), 1), 1));
        std::memcpy(b, bytes.data(), bytes.size());
        return put(makeStream(dict, b, bytes.size(), mr));
    };
    Dict* font = newDict(mr);
    dictSet(*font, "Type", makeName("Font", mr));
    if (!face) {
        dictSet(*font, "Subtype", makeName("Type1", mr));
        dictSet(*font, "BaseFont", makeName("Helvetica", mr));
        dictSet(*font, "Encoding", makeName("WinAnsiEncoding", mr));
        return put(makeDict(font));
    }
    std::set<uint16_t> glyphs;
    uint32_t h = 2166136261u;
    for (const auto& [g, ch] : used) glyphs.insert(g), h = (h ^ g) * 16777619u;
    std::string tag;
    for (int i = 0; i < 6; ++i) tag += char('A' + (h >> (i * 5)) % 26);
    const std::string base = tag + "+" + (face->postScriptName.empty() ? std::string("Font") : face->postScriptName);
    const double k = 1000.0 / face->unitsPerEm;
    Dict* ff = newDict(mr);
    const std::string program = ttf::subset(*face, glyphs);
    dictSet(*ff, "Length1", makeInt(int64_t(program.size())));
    const Obj file = stream(ff, program, true);
    Dict* fd = newDict(mr);
    dictSet(*fd, "Type", makeName("FontDescriptor", mr));
    dictSet(*fd, "FontName", makeName(base, mr));
    dictSet(*fd, "Flags", makeInt(32));
    dictSet(*fd, "FontBBox", numArray({face->xMin * k, face->yMin * k, face->xMax * k, face->yMax * k}, mr));
    dictSet(*fd, "ItalicAngle", makeReal(face->italicAngle));
    dictSet(*fd, "Ascent", makeReal(face->ascent * k));
    dictSet(*fd, "Descent", makeReal(face->descent * k));
    dictSet(*fd, "CapHeight", makeReal(face->capHeight * k));
    dictSet(*fd, "StemV", makeInt(80));
    dictSet(*fd, "FontFile2", file);
    Array* w = newArray(mr);
    for (uint16_t g : glyphs) {
        Array* one = newArray(mr);
        one->v.push_back(makeReal(std::round(face->advance(g) * k)));
        w->v.push_back(makeInt(g));
        w->v.push_back(makeArray(one));
    }
    Dict* info = newDict(mr);
    dictSet(*info, "Registry", makeString("Adobe", mr));
    dictSet(*info, "Ordering", makeString("Identity", mr));
    dictSet(*info, "Supplement", makeInt(0));
    Dict* cid = newDict(mr);
    dictSet(*cid, "Type", makeName("Font", mr));
    dictSet(*cid, "Subtype", makeName("CIDFontType2", mr));
    dictSet(*cid, "BaseFont", makeName(base, mr));
    dictSet(*cid, "CIDSystemInfo", makeDict(info));
    dictSet(*cid, "FontDescriptor", put(makeDict(fd)));
    dictSet(*cid, "W", makeArray(w));
    dictSet(*cid, "CIDToGIDMap", makeName("Identity", mr));
    // the characters of the glyphs, for copying and searching
    std::string cmap =
        "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n/CIDSystemInfo << /Registry (Adobe) "
        "/Ordering (UCS) /Supplement 0 >> def\n/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
        "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n";
    std::vector<std::pair<uint16_t, char32_t>> pairs(used.begin(), used.end());
    for (size_t i = 0; i < pairs.size(); i += 100) {
        const size_t n = std::min<size_t>(100, pairs.size() - i);
        cmap += std::to_string(n) + " beginbfchar\n";
        for (size_t j = i; j < i + n; ++j) {
            char b[32];
            const char32_t u = pairs[j].second;
            if (u >= 0x10000)
                std::snprintf(b, sizeof b, "<%04X> <%04X%04X>\n", pairs[j].first, unsigned(0xD800 + ((u - 0x10000) >> 10)),
                              unsigned(0xDC00 + ((u - 0x10000) & 0x3ff)));
            else
                std::snprintf(b, sizeof b, "<%04X> <%04X>\n", pairs[j].first, unsigned(u));
            cmap += b;
        }
        cmap += "endbfchar\n";
    }
    cmap += "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    Array* desc = newArray(mr);
    desc->v.push_back(put(makeDict(cid)));
    dictSet(*font, "Subtype", makeName("Type0", mr));
    dictSet(*font, "BaseFont", makeName(base, mr));
    dictSet(*font, "Encoding", makeName("Identity-H", mr));
    dictSet(*font, "DescendantFonts", makeArray(desc));
    dictSet(*font, "ToUnicode", stream(newDict(mr), cmap, true));
    return put(makeDict(font));
}

// The appearance streams of widgets of these sizes: the image and the text fitted in each, one font for all.
// An empty size gives an empty appearance. Null on a bad image ('err').
std::vector<Obj> appearances(Document& doc, const lp_sign_options* o, const SignLook& look,
                             const std::vector<std::pair<double, double>>& sizes, const char*& err) {
    std::pmr::memory_resource* mr = doc.arena();
    Obj image;
    int iw = 0, ih = 0;
    bool anyVisible = false;
    for (const auto& [w, h] : sizes) anyVisible |= w > 0 && h > 0;
    if (anyVisible && o->image) {
        image = stampImage(doc, *o->image, err);
        if (image.t == ObjType::Null) return {};
        if (image.t == ObjType::Strm) {
            const Obj* ow = image.s->dict->get("Width");
            const Obj* oh = image.s->dict->get("Height");
            iw = ow && ow->isNum() ? int(ow->num()) : 0;
            ih = oh && oh->isNum() ? int(oh->num()) : 0;
        }
        const uint32_t n = doc.newObjectNumber();
        doc.setObject(n, image);
        image = makeRef(n, 0);
    }
    float rgb[3];
    for (int i = 0; i < 3; ++i) rgb[i] = std::isfinite(o->text_color[i]) ? std::clamp(o->text_color[i], 0.f, 1.f) : 0.f;
    std::vector<sign::BoxText> boxes;
    std::map<uint16_t, char32_t> used;
    for (const auto& [w, h] : sizes) {
        boxes.push_back(w > 0 && h > 0 ? sign::boxText(look.text, w, h, o->font_size > 0 ? o->font_size : 0, look.face,
                                                       rgb, image.t == ObjType::Ref, iw, ih, o->rotation)
                                       : sign::BoxText());
        used.insert(boxes.back().used.begin(), boxes.back().used.end());
    }
    Obj font;
    if (anyVisible && !look.text.empty()) font = appearanceFont(doc, look.face, used);
    std::vector<Obj> out;
    for (size_t i = 0; i < sizes.size(); ++i) {
        const auto [w, h] = sizes[i];
        Dict* res = newDict(mr);
        if (font.t == ObjType::Ref) {
            Dict* fonts = newDict(mr);
            dictSet(*fonts, "F1", font);
            dictSet(*res, "Font", makeDict(fonts));
        }
        if (image.t == ObjType::Ref) {
            Dict* xo = newDict(mr);
            dictSet(*xo, "Im", image);
            dictSet(*res, "XObject", makeDict(xo));
        }
        Dict* ap = newDict(mr);
        dictSet(*ap, "Type", makeName("XObject", mr));
        dictSet(*ap, "Subtype", makeName("Form", mr));
        dictSet(*ap, "BBox", numArray({0, 0, w, h}, mr));
        dictSet(*ap, "Resources", makeDict(res));
        const std::string& content = boxes[i].content;
        auto* b = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(content.size(), 1), 1));
        std::memcpy(b, content.data(), content.size());
        const uint32_t n = doc.newObjectNumber();
        doc.setObject(n, makeStream(ap, b, w > 0 && h > 0 ? content.size() : 0, mr));
        Dict* apd = newDict(mr);
        dictSet(*apd, "N", makeRef(n, 0));
        out.push_back(makeDict(apd));
    }
    return out;
}

lp_status signEdit(lp_document* d, const lp_sign_options* o, const FormField* target, const std::string& name,
                   RefId pageRef, size_t reserve, const std::string& when, const SignLook& look, bool docTimestamp,
                   uint32_t& sigNum) {
    Document& doc = *d->doc;
    std::pmr::memory_resource* mr = doc.arena();
    const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
    const Dict* cat = doc.catalog();
    if (!cat || !rootRef || rootRef->t != ObjType::Ref) return fail(LP_ERR_FORMAT, "the document has no catalog");
    Dict* sig = newDict(mr);
    dictSet(*sig, "Type", makeName(docTimestamp ? "DocTimeStamp" : "Sig", mr));
    dictSet(*sig, "Filter", makeName("Adobe.PPKLite", mr));
    dictSet(*sig, "SubFilter", makeName(docTimestamp ? "ETSI.RFC3161" : "ETSI.CAdES.detached", mr));
    Array* range = newArray(mr);
    range->v.push_back(makeInt(0));
    for (int i = 0; i < 3; ++i) range->v.push_back(makeInt(kRangePlaceholder));
    dictSet(*sig, "ByteRange", makeArray(range));
    dictSet(*sig, "Contents", makeHexString(std::string(reserve, '\0'), mr));
    if (!docTimestamp) dictSet(*sig, "M", makeString(when, mr));  // a document time-stamp's time is its token's
    // with a signature policy the reason is not in the signature dictionary (EN 319 142-1)
    if (o->reason && *o->reason && o->policy == LP_SIGN_POLICY_NONE) dictSet(*sig, "Reason", textObj(o->reason, mr));
    if (o->location && *o->location) dictSet(*sig, "Location", textObj(o->location, mr));
    if (o->contact_info && *o->contact_info) dictSet(*sig, "ContactInfo", textObj(o->contact_info, mr));
    if (o->certify) {
        // ISO 32000-2 12.8.2.2: the DocMDP transform, referred to from the catalog's /Perms
        Dict* tp = newDict(mr);
        dictSet(*tp, "Type", makeName("TransformParams", mr));
        dictSet(*tp, "P", makeInt(o->certify));
        dictSet(*tp, "V", makeName("1.2", mr));
        Dict* ref = newDict(mr);
        dictSet(*ref, "Type", makeName("SigRef", mr));
        dictSet(*ref, "TransformMethod", makeName("DocMDP", mr));
        dictSet(*ref, "TransformParams", makeDict(tp));
        Array* refs = newArray(mr);
        refs->v.push_back(makeDict(ref));
        dictSet(*sig, "Reference", makeArray(refs));
    }
    sigNum = doc.newObjectNumber();
    doc.setObject(sigNum, makeDict(sig));
    Obj field;
    const char* err = "the image could not be stored";
    if (target) {
        const Dict* old = doc.dictOf(target->ref);
        if (!old) return fail(LP_ERR_FORMAT, "field not found");
        Dict* fd = newDict(mr);
        fd->v.assign(old->v.begin(), old->v.end());
        dictSet(*fd, "V", makeRef(sigNum, 0));
        // the field's widgets show the signature
        std::vector<std::pair<double, double>> sizes;
        std::vector<const FormField::Widget*> shown;
        for (const FormField::Widget& w : target->widgets) {
            const double ww = std::fabs(w.rect[2] - w.rect[0]), wh = std::fabs(w.rect[3] - w.rect[1]);
            if (w.ref.t != ObjType::Ref || ww <= 0 || wh <= 0 || ww > 14400 || wh > 14400) continue;
            sizes.emplace_back(ww, wh);
            shown.push_back(&w);
        }
        const std::vector<Obj> aps = appearances(doc, o, look, sizes, err);
        if (aps.size() != sizes.size()) return fail(LP_ERR_ARGUMENT, err);
        for (size_t i = 0; i < shown.size(); ++i) {
            if (shown[i]->ref.ref.num == target->ref.ref.num) {
                dictSet(*fd, "AP", aps[i]);
                continue;
            }
            const Dict* wd = doc.dictOf(shown[i]->ref);
            if (!wd) continue;
            Dict* nw = newDict(mr);
            nw->v.assign(wd->v.begin(), wd->v.end());
            dictSet(*nw, "AP", aps[i]);
            doc.setObject(shown[i]->ref.ref.num, makeDict(nw));
        }
        doc.setObject(target->ref.ref.num, makeDict(fd));
    } else {
        // the widgets' pages: a page appended, a list, or the one page
        std::vector<int> pages = look.pages;
        if (look.newPage) {
            const size_t count = doc.pageCount();
            NewPage np;
            double box[4];
            int rotate = 0;
            if (count && doc.pageBox(count - 1, box, rotate)) {
                double w = std::fabs(box[2] - box[0]), h = std::fabs(box[3] - box[1]);
                if (rotate % 180) std::swap(w, h);  // as the page shows
                if (w >= 3 && w <= 14400 && h >= 3 && h <= 14400) np.width = w, np.height = h;
            }
            ArrangeResult res;
            std::string why;
            if (!insertBlankPages(doc, int(count), 1, np, res, why)) return fail(LP_ERR_UNSUPPORTED, why.c_str());
            pages = {int(count)};
        }
        std::vector<RefId> refs;
        if (pages.empty()) {
            refs.push_back(pageRef);
        } else {
            for (int p : pages) {
                RefId r;
                if (p < 0 || size_t(p) >= doc.pageCount() || !doc.pageRef(size_t(p), r))
                    return fail(LP_ERR_ARGUMENT, "page index out of range");
                refs.push_back(r);
            }
        }
        const bool visible = o->rect[0] != o->rect[2] && o->rect[1] != o->rect[3];
        const double x0 = visible ? std::min(o->rect[0], o->rect[2]) : 0, y0 = visible ? std::min(o->rect[1], o->rect[3]) : 0;
        const double x1 = visible ? std::max(o->rect[0], o->rect[2]) : 0, y1 = visible ? std::max(o->rect[1], o->rect[3]) : 0;
        // the appearance: what the signature shows, or empty when invisible (a widget without one is not
        // allowed in PDF/A and PDF 2.0)
        const std::vector<Obj> aps = appearances(doc, o, look, {{x1 - x0, y1 - y0}}, err);
        if (aps.size() != 1) return fail(LP_ERR_ARGUMENT, err);
        const bool merged = refs.size() == 1;
        uint32_t fieldNum = 0;
        Array* kids = newArray(mr);
        if (!merged) fieldNum = doc.newObjectNumber();
        for (const RefId& pr : refs) {
            Dict* w = newDict(mr);
            dictSet(*w, "Type", makeName("Annot", mr));
            dictSet(*w, "Subtype", makeName("Widget", mr));
            if (merged) {
                dictSet(*w, "FT", makeName("Sig", mr));
                dictSet(*w, "T", textObj(name, mr));
                dictSet(*w, "V", makeRef(sigNum, 0));
            } else {
                dictSet(*w, "Parent", makeRef(fieldNum, 0));
            }
            dictSet(*w, "F", makeInt(132));  // print, locked
            dictSet(*w, "Rect", numArray({x0, y0, x1, y1}, mr));
            dictSet(*w, "P", makeRef(pr.num, pr.gen));
            dictSet(*w, "AP", aps[0]);
            const uint32_t wn = doc.newObjectNumber();
            doc.setObject(wn, makeDict(w));
            kids->v.push_back(makeRef(wn, 0));
            const Dict* pd = doc.dictOf(makeRef(pr.num, pr.gen));
            if (!pd) return fail(LP_ERR_FORMAT, "page not found");
            uint32_t arrayNum;
            std::vector<Obj> annots = pageAnnots(doc, pd, arrayNum);
            annots.push_back(makeRef(wn, 0));
            setPageAnnots(doc, pr, pd, arrayNum, annots);
        }
        if (merged) {
            field = kids->v[0];
        } else {
            Dict* fd = newDict(mr);
            dictSet(*fd, "FT", makeName("Sig", mr));
            dictSet(*fd, "T", textObj(name, mr));
            dictSet(*fd, "V", makeRef(sigNum, 0));
            dictSet(*fd, "Kids", makeArray(kids));
            doc.setObject(fieldNum, makeDict(fd));
            field = makeRef(fieldNum, 0);
        }
        cat = doc.catalog();
    }
    // The form: lists a new field, and says that it has signatures and is only to be appended to.
    const Obj* afo = cat->get("AcroForm");
    const Dict* af = afo ? doc.dictOf(*afo) : nullptr;
    Dict* naf = newDict(mr);
    if (af) naf->v.assign(af->v.begin(), af->v.end());
    if (!target) {
        const Obj* fo = naf->get("Fields");
        const Obj fa = fo ? doc.resolve(*fo) : Obj();
        Array* nf = newArray(mr);
        if (fa.t == ObjType::Arr) nf->v.assign(fa.a->v.begin(), fa.a->v.end());
        nf->v.push_back(field);
        if (fo && fo->t == ObjType::Ref && fa.t == ObjType::Arr) doc.setObject(fo->ref.num, makeArray(nf));
        else dictSet(*naf, "Fields", makeArray(nf));
    }
    int64_t flags = 0;
    if (const Obj* sf = naf->get("SigFlags")) {
        const Obj v = doc.resolve(*sf);
        if (v.isNum() && v.num() >= 0 && v.num() < 1e9) flags = int64_t(v.num());
    }
    dictSet(*naf, "SigFlags", makeInt(flags | 3));
    const bool formRef = afo && afo->t == ObjType::Ref;
    if (formRef) doc.setObject(afo->ref.num, makeDict(naf));
    if (!formRef || o->certify) {
        Dict* c = newDict(mr);
        c->v.assign(cat->v.begin(), cat->v.end());
        if (!formRef) dictSet(*c, "AcroForm", makeDict(naf));
        if (o->certify) {
            const Obj* po = cat->get("Perms");
            const Dict* perms = po ? doc.dictOf(*po) : nullptr;
            Dict* np = newDict(mr);
            if (perms) np->v.assign(perms->v.begin(), perms->v.end());
            dictSet(*np, "DocMDP", makeRef(sigNum, 0));
            dictSet(*c, "Perms", makeDict(np));
        }
        doc.setObject(rootRef->ref.num, makeDict(c));
    }
    return LP_OK;
}

}  // namespace
}  // extern "C++"

void lp_sign_options_init(lp_sign_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->digest = LP_SIGN_SHA256;
    o->key_type = LP_SIGN_RSA;
}

extern "C++" {
namespace {
lp_status prepareSession(lp_document* d, const lp_sign_options* o, bool docTimestamp, lp_sign_session** out);
}  // namespace
}  // extern "C++"

lp_status lp_document_sign_prepare(lp_document* d, const lp_sign_options* o, lp_sign_session** out) {
    if (out) *out = nullptr;
    if (!d || !o || !out || o->size < sizeof(lp_sign_options))
        return fail(LP_ERR_ARGUMENT, "null argument or uninitialised options");
    return prepareSession(d, o, false, out);
}

void lp_timestamp_options_init(lp_timestamp_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->digest = LP_SIGN_SHA256;
}

lp_status lp_document_timestamp_prepare(lp_document* d, const lp_timestamp_options* t, lp_sign_session** out) {
    if (out) *out = nullptr;
    if (!d || !t || !out || t->size < sizeof(lp_timestamp_options))
        return fail(LP_ERR_ARGUMENT, "null argument or uninitialised options");
    lp_sign_options o;
    lp_sign_options_init(&o);
    o.field = t->field;
    o.digest = t->digest;
    o.reserve = t->reserve ? t->reserve : 20480;
    o.tsa_policy = t->policy;
    return prepareSession(d, &o, true, out);
}

extern "C++" {
namespace {
lp_status prepareSession(lp_document* d, const lp_sign_options* o, bool docTimestamp, lp_sign_session** out) {
    crypto::Hash::Algorithm alg;
    cms::KeyType keyType;
    if (!signDigestOf(o->digest, alg) || !signKeyOf(o->key_type, keyType))
        return fail(LP_ERR_ARGUMENT, "unknown digest or key type");
    if (o->chain_count < 0 || o->chain_count > 64 || (o->chain_count && (!o->chain || !o->chain_sizes)))
        return fail(LP_ERR_ARGUMENT, "bad certificate chain");
    for (float v : o->rect)
        if (!std::isfinite(v) || std::fabs(v) > 14400) return fail(LP_ERR_ARGUMENT, "bad rectangle");
    if (o->reserve > (size_t(1) << 24)) return fail(LP_ERR_ARGUMENT, "more than 16 MiB reserved");
    if (o->policy != LP_SIGN_POLICY_NONE && o->policy != LP_SIGN_POLICY_AGE_1_9)
        return fail(LP_ERR_ARGUMENT, "unknown signature policy");
    if (o->certify < 0 || o->certify > 3) return fail(LP_ERR_ARGUMENT, "certification level not 0 to 3");
    if (o->rotation != 0 && o->rotation != 90 && o->rotation != 180 && o->rotation != 270)
        return fail(LP_ERR_ARGUMENT, "rotation not 0, 90, 180 or 270");
    if (o->page_count < -1 || size_t(std::max(o->page_count, 0)) > kMaxSignPages || (o->page_count > 0 && !o->pages))
        return fail(LP_ERR_ARGUMENT, "bad page list");
    if (o->utc_offset < -24 * 60 || o->utc_offset > 24 * 60) return fail(LP_ERR_ARGUMENT, "UTC offset out of range");
    if (!std::isfinite(o->font_size) || o->font_size < 0 || o->font_size > 1000)
        return fail(LP_ERR_ARGUMENT, "bad font size");
    if (o->image && o->image->size < sizeof(lp_image_stamp)) return fail(LP_ERR_ARGUMENT, "uninitialised image");
    if (o->font && (!o->font_bytes || o->font_bytes > (size_t(64) << 20))) return fail(LP_ERR_ARGUMENT, "bad font");
    if (o->tsa_policy && (std::strlen(o->tsa_policy) > 256 || !validOid(o->tsa_policy)))
        return fail(LP_ERR_ARGUMENT, "the time-stamp policy is not an OID");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto s = std::make_unique<lp_sign_session>();
    s->digest = alg;
    s->key = keyType;
    s->docTimestamp = docTimestamp;
    s->tsaPolicy = o->tsa_policy ? o->tsa_policy : "";
    s->nonce = newNonce();
    if (!docTimestamp)
        if (lp_status st = checkedCertificate(o->certificate, o->certificate_size, s->certificate); st != LP_OK) return st;
    size_t certBytes = s->certificate.size();
    for (int i = 0; i < o->chain_count; ++i) {
        s->chain.emplace_back();
        if (lp_status st = checkedCertificate(o->chain[i], o->chain_sizes[i], s->chain.back()); st != LP_OK) return st;
        certBytes += s->chain.back().size();
    }
    // The CMS: certificates, signed attributes, a signature of up to 8192 bits, and room for a time-stamp token.
    const size_t reserve = o->reserve ? o->reserve : (certBytes + 2048 + 1024 + 16384 + 1023) / 1024 * 1024;
    std::lock_guard<std::mutex> sk(d->saveMu);
    Document& doc = *d->doc;
    if (doc.encrypted()) return fail(LP_ERR_UNSUPPORTED, "encrypted documents are not signed");
    if (const char* why = notEditable(d)) return fail(LP_ERR_READ_ONLY, why);
    if (!doc.unsavedObjects().empty()) return fail(LP_ERR_ARGUMENT, "the document has unsaved edits: save it first");
    std::vector<FormField> form;
    std::vector<std::string> pageSignatures;  // signature widgets on pages that the form does not list
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        form = readForm(doc);
        bool anySigned = false;
        int certified = 0;
        for (const SignatureInfo& x : readSignatures(doc).signatures) {
            if (x.source == SignatureInfo::PageWidget) pageSignatures.push_back(x.field);
            anySigned |= x.isSigned;
            if (x.isSigned && x.kind == SignatureInfo::Certification && !certified) certified = x.mdp;
        }
        if (certified == 1) return fail(LP_ERR_READ_ONLY, "the document is certified with no changes allowed");
        if (o->certify && anySigned) return fail(LP_ERR_ARGUMENT, "only a document's first signature certifies it");
    }
    const FormField* target = nullptr;
    std::string name;
    auto used = [&](const std::string& n) {
        for (const FormField& f : form)
            if (f.name == n || f.name.compare(0, n.size() + 1, n + ".") == 0) return &f;
        return static_cast<const FormField*>(nullptr);
    };
    auto taken = [&](const std::string& n) {
        return used(n) || std::find(pageSignatures.begin(), pageSignatures.end(), n) != pageSignatures.end();
    };
    if (o->field && *o->field) {
        name = o->field;
        target = used(name);
        if (target && (target->name != name || target->type != FormField::Signature || target->isSigned ||
                       target->ref.t != ObjType::Ref))
            return fail(LP_ERR_ARGUMENT, "the field is not an unsigned signature field");
        if (!target && name.find('.') != std::string::npos)
            return fail(LP_ERR_ARGUMENT, "a new field's name has no '.'");
        if (!target && taken(name)) return fail(LP_ERR_ARGUMENT, "a signature not in the form has that name");
    } else {
        for (int n = 1; name.empty() || taken(name); ++n) name = "Signature" + std::to_string(n);
    }
    // where the widgets go
    SignLook look;
    RefId pref{};
    if (target) {
        if (o->new_page || o->page_count) return fail(LP_ERR_ARGUMENT, "an existing field keeps its widgets' pages");
        for (const FormField::Widget& w : target->widgets)
            if (w.page >= 0) s->pages.push_back(w.page);
    } else if (o->new_page) {
        if (o->page_count) return fail(LP_ERR_ARGUMENT, "a page list and a new page together");
        if (const uint32_t p = uint32_t(doc.permissions()); !(p & (kMayModify | kMayAssemble)))
            return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow adding a page");
        doc.completePages();
        look.newPage = true;
        s->pageTree = true;
        s->pages.push_back(int(doc.pageCount()));
    } else {
        doc.completePages();
        if (o->page_count == -1)
            for (size_t i = 0; i < doc.pageCount() && i < kMaxSignPages; ++i) look.pages.push_back(int(i));
        else
            look.pages.assign(o->pages, o->pages + std::max(o->page_count, 0));
        std::vector<int> sorted = look.pages;
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end())
            return fail(LP_ERR_ARGUMENT, "a page listed twice");
        const Dict* pd;
        for (int p : look.pages)
            if (lp_status st = editTarget(d, p, pref, pd); st != LP_OK) return st;
        if (lp_status st = editTarget(d, look.pages.empty() ? o->page : look.pages[0], pref, pd); st != LP_OK) return st;
        s->pages = look.pages.empty() ? std::vector<int>{o->page} : look.pages;
    }
    // what it shows: the template with the certificate's values, in the font given, the context's sans serif
    // substitute, or Helvetica
    const int64_t signTime = o->time ? o->time : int64_t(std::time(nullptr));
    std::string fontFile;
    ttf::Face face;
    {
        sign::TemplateValues tv;
        if (docTimestamp) {
        } else if (auto cert = x509::parseCertificate(s->certificate.data(), s->certificate.size())) {
            tv.cert = x509::summarize(*cert);
        }
        tv.reason = o->reason ? o->reason : "";
        tv.location = o->location ? o->location : "";
        tv.contact = o->contact_info ? o->contact_info : "";
        tv.time = signTime;
        tv.utcOffsetMinutes = o->utc_offset;
        tv.maskTaxIds = o->mask_tax_ids != 0;
        look.text = sign::expandTemplate(o->text ? o->text : "$$SUBJECTCN$$\n$$SIGNDATE$$", tv);
        if (o->font) {
            fontFile.assign(static_cast<const char*>(o->font), o->font_bytes);
            if (!ttf::parse(reinterpret_cast<const uint8_t*>(fontFile.data()), fontFile.size(), face))
                return fail(LP_ERR_ARGUMENT, "the font is not a TrueType font");
            look.face = &face;
        } else if (!docTimestamp && !d->ctx->fontDir.empty()) {
            std::ifstream f(d->ctx->fontDir + "/LiberationSans-Regular.ttf", std::ios::binary);
            fontFile.assign(std::istreambuf_iterator<char>(f), {});
            if (ttf::parse(reinterpret_cast<const uint8_t*>(fontFile.data()), fontFile.size(), face)) look.face = &face;
        }
    }
    const std::string when = pdfDateOf(signTime);
    uint32_t sigNum = 0;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        lp_status st = LP_OK;
        {
            EditStep step(d, {});  // not committed: the edit is taken back once the update is made
            st = signEdit(d, o, target, name, pref, reserve, when, look, docTimestamp, sigNum);
            if (st == LP_OK) st = buildSave(d, s->update, s->xref, s->xrefStream);
            if (st == LP_OK)
                for (uint32_t n : doc.unsavedObjects()) s->objects.emplace_back(n, 0);
        }
        if (look.newPage) doc.reindexPages();  // the page appended is taken back too
        if (st != LP_OK) return st;
    }
    // Where each object starts: the first "num gen obj" at the start of a line.
    auto objectAt = [&](uint32_t num) {
        const std::string head = std::to_string(num) + " " + std::to_string(doc.objectGeneration(num)) + " obj";
        size_t at = 0;
        while ((at = s->update.find(head, at)) != std::string::npos && at && s->update[at - 1] != '\n' &&
               s->update[at - 1] != '\r')
            ++at;
        return at;
    };
    for (auto& obj : s->objects)
        if ((obj.second = objectAt(obj.first)) == std::string::npos) return fail(LP_ERR_FORMAT, "cannot write the update");
    // The placeholders, in the signature dictionary.
    const size_t at = objectAt(sigNum);
    const size_t end = at == std::string::npos ? at : s->update.find("endobj", at);
    const std::string ph = std::to_string(kRangePlaceholder);
    const std::string phRange = "[0 " + ph + " " + ph + " " + ph + "]";
    const size_t rangeAt = end == std::string::npos ? end : s->update.find(phRange, at);
    const size_t contentsAt = end == std::string::npos ? end : s->update.find("<" + std::string(2 * reserve, '0') + ">", at);
    if (rangeAt == std::string::npos || contentsAt == std::string::npos || rangeAt > end || contentsAt > end)
        return fail(LP_ERR_FORMAT, "cannot write the signature dictionary");
    s->baseSize = doc.source().size() + d->tail.size();
    s->contentsAt = contentsAt + 1;
    s->contentsLen = 2 * reserve;
    const uint64_t a1 = s->baseSize + contentsAt, a2 = a1 + s->contentsLen + 2;
    std::string range = "[0 " + std::to_string(a1) + " " + std::to_string(a2) + " " +
                        std::to_string(s->baseSize + s->update.size() - a2) + "]";
    if (range.size() > phRange.size()) return fail(LP_ERR_ARGUMENT, "the file is too large to sign");
    range.insert(range.size() - 1, phRange.size() - range.size(), ' ');
    s->update.replace(rangeAt, phRange.size(), range);
    s->messageDigest = rangeDigest(d, *s);
    if (docTimestamp) {
        *out = s.release();
        return LP_OK;
    }
    cms::SignedAttributesInput ai;
    ai.digestAlgorithm = alg;
    ai.messageDigest = s->messageDigest;
    ai.signerCertificate = s->certificate;
    if (cms::SignaturePolicy pol; leyenda::capi::signPolicy(o->policy, pol)) ai.policy = pol;
    s->signedAttrs = cms::signedAttributes(ai);
    if (s->signedAttrs.empty()) return fail(LP_ERR_FORMAT, "the certificate cannot be read");
    *out = s.release();
    return LP_OK;
    LP_GUARD_END
}
}  // namespace
}  // extern "C++"

int64_t lp_sign_session_data(const lp_sign_session* s, int what, void* buf, size_t cap) {
    if (!s) return -1;
    try {
        der::Bytes b;
        std::string ser;
        const uint8_t* p = nullptr;
        size_t n = 0;
        if (s->docTimestamp && what != LP_SIGN_DATA_SESSION && what != LP_SIGN_DATA_SIGNATURE &&
            what != LP_SIGN_DATA_TIMESTAMP_REQUEST)
            return -1;  // nothing to sign
        switch (what) {
            case LP_SIGN_DATA_TIMESTAMP_REQUEST: {
                tsp::Request r;
                if (!timestampRequest(*s, r)) return -1;
                b = tsp::request(r);
                break;
            }
            case LP_SIGN_DATA_ATTRIBUTES: p = s->signedAttrs.data(); n = s->signedAttrs.size(); break;
            case LP_SIGN_DATA_DIGEST: b = digestOf(s->digest, s->signedAttrs); break;
            case LP_SIGN_DATA_DIGEST_INFO:
                if (s->key != cms::KeyType::Rsa) return -1;
                b = cms::digestInfo(s->digest, digestOf(s->digest, s->signedAttrs));
                break;
            case LP_SIGN_DATA_SESSION: ser = serialise(*s); p = reinterpret_cast<const uint8_t*>(ser.data()); n = ser.size(); break;
            case LP_SIGN_DATA_SIGNATURE:
                if (s->signature.empty()) return -1;
                p = s->signature.data();
                n = s->signature.size();
                break;
            default: return -1;
        }
        if (!p) {
            p = b.data();
            n = b.size();
        }
        if (buf && cap) std::memcpy(buf, p, std::min(cap, n));
        return int64_t(n);
    } catch (...) {
        return -1;
    }
}

lp_status lp_sign_session_load(const void* data, size_t size, lp_sign_session** out) {
    if (out) *out = nullptr;
    if (!data || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    const uint8_t* p = static_cast<const uint8_t*>(data);
    if (size < sizeof kSessionMagic + 2 || std::memcmp(p, kSessionMagic, sizeof kSessionMagic) != 0)
        return fail(LP_ERR_FORMAT, "not a signing session");
    auto s = std::make_unique<lp_sign_session>();
    const uint8_t dg = p[sizeof kSessionMagic], key = p[sizeof kSessionMagic + 1];
    if (dg < crypto::Hash::Sha256 || dg > crypto::Hash::Sha512 || key > uint8_t(cms::KeyType::Ecdsa))
        return fail(LP_ERR_FORMAT, "not a signing session");
    s->digest = crypto::Hash::Algorithm(dg);
    s->key = cms::KeyType(key);
    SessionReader r{p + sizeof kSessionMagic + 2, p + size};
    s->baseSize = r.u64();
    s->contentsAt = r.u64();
    s->contentsLen = r.u64();
    r.blob(s->update);
    r.blob(s->messageDigest);
    r.blob(s->signedAttrs);
    r.blob(s->certificate);
    const uint64_t chains = r.u64();
    if (chains > 64) r.ok = false;
    for (uint64_t i = 0; r.ok && i < chains; ++i) {
        s->chain.emplace_back();
        r.blob(s->chain.back());
    }
    r.blob(s->signature);
    s->xref = r.u64();
    s->xrefStream = r.u64() != 0;
    const uint64_t pages = r.u64();
    if (pages > kMaxSignPages) r.ok = false;
    for (uint64_t i = 0; r.ok && i < pages; ++i) {
        const uint64_t pg = r.u64();
        if (pg > INT32_MAX) r.ok = false;
        s->pages.push_back(int(pg));
    }
    s->pageTree = r.u64() != 0;
    const uint64_t objs = r.u64();
    if (objs > 4 * kMaxSignPages + 64) r.ok = false;
    for (uint64_t i = 0; r.ok && i < objs; ++i) {
        const uint64_t num = r.u64(), at = r.u64();
        if (num > UINT32_MAX) r.ok = false;
        s->objects.emplace_back(uint32_t(num), at);
    }
    s->docTimestamp = r.u64() != 0;
    r.blob(s->tsaPolicy);
    r.blob(s->nonce);
    if (!r.ok || r.p != r.e || !consistent(*s) ||
        (!s->docTimestamp && !x509::parseCertificate(s->certificate.data(), s->certificate.size())))
        return fail(LP_ERR_FORMAT, "not a signing session, or a damaged one");
    *out = s.release();
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_sign_session_set_timestamp(lp_sign_session* s, const void* reply, size_t size) {
    if (!s || !reply || !size || size > (size_t(1) << 20)) return fail(LP_ERR_ARGUMENT, "null argument or no reply");
    LP_GUARD_BEGIN
    tsp::Request req;
    if (!timestampRequest(*s, req)) return fail(LP_ERR_ARGUMENT, "no signature value set yet");
    der::Bytes token;
    if (lp_status st = leyenda::capi::timestampToken(reply, size, req, token); st != LP_OK) return st;
    der::Bytes out;
    if (s->docTimestamp) {
        if (!s->signature.empty()) return fail(LP_ERR_ARGUMENT, "the document time-stamp is already set");
        out = std::move(token);
    } else if (lp_status st = leyenda::capi::withSignatureTimestamp(s->signature, token, out); st != LP_OK) {
        return st;
    }
    if (out.size() * 2 > s->contentsLen)
        return fail(LP_ERR_ARGUMENT, "the time-stamp does not fit the space kept: prepare with a larger reserve");
    s->signature = std::move(out);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_sign_session_set_signature(lp_sign_session* s, const void* signature, size_t size, uint32_t flags) {
    if (!s || !signature || !size || size > 65536 || (flags & ~uint32_t(LP_SIGN_ECDSA_RAW)))
        return fail(LP_ERR_ARGUMENT, "null argument, no signature, or unknown flags");
    if (s->docTimestamp) return fail(LP_ERR_ARGUMENT, "a document time-stamp is set with lp_sign_session_set_timestamp");
    LP_GUARD_BEGIN
    der::Bytes cmsBytes;
    if (lp_status st = leyenda::capi::signatureFrom(s->digest, s->key, s->signedAttrs, s->certificate, s->chain,
                                                    signature, size, flags, cmsBytes);
        st != LP_OK)
        return st;
    if (cmsBytes.size() * 2 > s->contentsLen)
        return fail(LP_ERR_ARGUMENT, "the signature does not fit the space kept: prepare with a larger reserve");
    s->signature = std::move(cmsBytes);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_sign_session_write(lp_sign_session* s, lp_document* d, const char* path) {
    if (!s || !d || !path || !*path) return fail(LP_ERR_ARGUMENT, "null argument");
    if (s->signature.empty()) return fail(LP_ERR_ARGUMENT, "no signature value set");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    Document& doc = *d->doc;
    if (doc.source().size() + d->tail.size() != s->baseSize || rangeDigest(d, *s) != s->messageDigest)
        return fail(LP_ERR_ARGUMENT, "the document is not the one prepared");
    static const char hex[] = "0123456789ABCDEF";
    std::string update = s->update;
    for (size_t i = 0; i < s->signature.size(); ++i) {
        update[size_t(s->contentsAt) + 2 * i] = hex[s->signature[i] >> 4];
        update[size_t(s->contentsAt) + 2 * i + 1] = hex[s->signature[i] & 15];
    }
    if (lp_status st = writeUpdate(d, path, update); st != LP_OK) return st;
    // The document, without edits of its own, stands for the file written: the update's objects read into it.
    if (!doc.encrypted() && doc.unsavedObjects().empty()) {
        bool ok = true;
        {
            std::unique_lock<std::shared_mutex> use(d->use);
            auto lk = doc.editLock();
            std::pmr::memory_resource* mr = doc.arena();
            uint8_t* copy = static_cast<uint8_t*>(mr->allocate(update.size(), 1));
            std::memcpy(copy, update.data(), update.size());
            std::vector<std::pair<uint32_t, Obj>> read;
            for (const auto& [num, at] : s->objects) {
                Parser ps{copy + at, copy + update.size(), mr};
                int64_t n, g;
                if (!ps.readInt(n) || !ps.readInt(g) || !ps.keyword("obj") || n != int64_t(num)) {
                    ok = false;
                    break;
                }
                Obj v = ps.parse();
                if (v.t == ObjType::Dct && ps.keyword("stream")) {
                    const Obj* len = v.d->get("Length");
                    const uint8_t* data = ps.p;
                    if (data < ps.end && *data == '\r') ++data;
                    if (data < ps.end && *data == '\n') ++data;
                    if (!len || !len->isNum() || len->num() < 0 || len->num() > double(ps.end - data)) {
                        ok = false;
                        break;
                    }
                    v = makeStream(v.d, data, size_t(len->num()), mr);
                }
                read.emplace_back(num, v);
            }
            if (ok)
                for (const auto& [num, v] : read) doc.setObject(num, v);
        }
        if (ok) {
            saved(d, update, s->xref, s->xrefStream);
            if (s->pageTree) {
                {
                    std::unique_lock<std::shared_mutex> use(d->use);
                    doc.reindexPages();
                    setPageCount(d, doc.pageCount());
                }
                pagesChanged(d);
            }
            for (int p : s->pages)
                if (std::atomic<uint64_t>* g = genOf(d, p)) g->fetch_add(1, std::memory_order_acq_rel);
            d->gen.fetch_add(1, std::memory_order_acq_rel);
            standFor(d, path);
        }
    }
    return LP_OK;
    LP_GUARD_END
}

void lp_sign_session_close(lp_sign_session* s) { delete s; }

extern "C++" {
namespace {

// Writes 'bytes' to a file at 'path', replacing it only once the whole file is written.
lp_status writeNewFile(const char* path, const std::string& bytes) {
    namespace fs = std::filesystem;
    const fs::path target(std::u8string(reinterpret_cast<const char8_t*>(path), std::strlen(path)));
    fs::path tmp = target;
    tmp += ".lp-" + randomHex(4);
    std::error_code ec;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(bytes.data(), std::streamsize(bytes.size()));
        if (!f.flush()) {
            f.close();
            fs::remove(tmp, ec);
            return fail(LP_ERR_IO, "cannot write the file");
        }
    }
    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return fail(LP_ERR_IO, "cannot replace the file");
    }
    return LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_save_copy(lp_document* d, const char* path, uint32_t flags) {
    if (!d || !path || !*path) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::string bytes, err;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = d->doc->editLock();
        RewriteOptions o;
        o.keepEncryption = !(flags & LP_SAVE_DECRYPT);
        if (!rewriteDocument(*d->doc, o, bytes, err)) return fail(LP_ERR_FORMAT, err.c_str());
    }
    return writeNewFile(path, bytes);
    LP_GUARD_END
}

extern "C++" {
namespace {

// Common checks of a page operation; 'pages' gets the indices, each checked to be a page of the document.
lp_status pagesTarget(lp_document* d, const int* list, int count, std::vector<int>& pages) {
    const uint32_t p = uint32_t(d->doc->permissions());
    if (!(p & (kMayModify | kMayAssemble)))
        return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow changing its pages");
    d->doc->completePages();
    const size_t n = d->doc->pageCount();
    pages.assign(list, list + count);
    for (int i : pages)
        if (i < 0 || size_t(i) >= n) return fail(LP_ERR_ARGUMENT, "page index out of range");
    return LP_OK;
}

// After pages were rearranged or rotated: the pages that changed get new generations.
void pagesEdited(lp_document* d, const std::vector<int>& changed) {
    pagesChanged(d);
    for (int p : changed) edited(d, p);
    d->gen.fetch_add(1, std::memory_order_acq_rel);
    d->dirty.store(true, std::memory_order_release);
}

}  // namespace
}  // extern "C++"

lp_status lp_document_arrange_pages(lp_document* d, const int* order, int count) {
    if (!d || !order || count <= 0) return fail(LP_ERR_ARGUMENT, "null argument or no pages");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);  // edits and saves one at a time
    std::vector<int> ord;
    if (lp_status st = pagesTarget(d, order, count, ord); st != LP_OK) return st;
    Document& doc = *d->doc;
    ArrangeResult res;
    std::string err;
    bool ok = false;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        {
            EditStep step(d, {});
            ok = arrangePages(doc, ord, res, err);
            if (ok) {
                step.pages = res.changed;
                step.tree = true;
                step.commit();
            }
        }
        if (!ok) doc.reindexPages();  // the step was rolled back
        setPageCount(d, doc.pageCount());
    }
    if (!ok) return fail(LP_ERR_UNSUPPORTED, err.c_str());
    if (!res.changed.empty()) pagesEdited(d, res.changed);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_rotate_pages(lp_document* d, const int* pages, int count, int degrees) {
    if (!d || !pages || count <= 0) return fail(LP_ERR_ARGUMENT, "null argument or no pages");
    if (degrees % 90 != 0) return fail(LP_ERR_ARGUMENT, "the rotation is not a multiple of 90 degrees");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::vector<int> list;
    if (lp_status st = pagesTarget(d, pages, count, list); st != LP_OK) return st;
    if (degrees % 360 == 0) return LP_OK;
    Document& doc = *d->doc;
    std::string err;
    bool ok = false;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        {
            EditStep step(d, {});
            ok = rotatePages(doc, list, degrees, err);
            if (ok) {
                std::sort(list.begin(), list.end());
                list.erase(std::unique(list.begin(), list.end()), list.end());
                step.pages = list;
                step.tree = true;
                step.commit();
            }
        }
        if (!ok) doc.reindexPages();
    }
    if (!ok) return fail(LP_ERR_UNSUPPORTED, err.c_str());
    pagesEdited(d, list);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_extract_pages(lp_document* d, const int* order, int count, const char* path, uint32_t flags) {
    if (!d || !order || count <= 0 || !path || !*path) return fail(LP_ERR_ARGUMENT, "null argument or no pages");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::vector<int> ord;
    if (lp_status st = pagesTarget(d, order, count, ord); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::string bytes, err;
    bool ok = false;
    {
        // The pages are rearranged for the copy, and the document put back as it was.
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        const std::vector<uint32_t> before = pageNumbers(doc);
        doc.beginStep();
        ArrangeResult res;
        ok = arrangePages(doc, ord, res, err);
        if (ok) {
            RewriteOptions o;
            o.keepEncryption = !(flags & LP_SAVE_DECRYPT);
            std::vector<char> kept(before.size(), 0);
            for (int i : ord) kept[size_t(i)] = 1;
            for (size_t i = 0; i < before.size(); ++i)
                if (!kept[i] && before[i]) o.dropped.insert(before[i]);
            // The logical structure leads to every page: the copy has none.
            const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
            if (const Dict* cat = doc.catalog(); cat && cat->get("StructTreeRoot") && rootRef &&
                                                rootRef->t == ObjType::Ref) {
                Dict* c = newDict(doc.arena());
                for (const auto& kv : cat->v)
                    if (kv.first != "StructTreeRoot") c->v.push_back(kv);
                doc.setObject(rootRef->ref.num, makeDict(c));
            }
            ok = rewriteDocument(doc, o, bytes, err);
        }
        doc.restore(doc.endStep());
        doc.reindexPages();
    }
    if (!ok) return fail(err == "the document has no catalog" ? LP_ERR_FORMAT : LP_ERR_UNSUPPORTED, err.c_str());
    return writeNewFile(path, bytes);
    LP_GUARD_END
}

void lp_new_page_init(lp_new_page* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
    const NewPage def;
    p->width = def.width;
    p->height = def.height;
    p->template_kind = LP_PAGE_BLANK;
}

extern "C++" {
namespace {

// A page insertion under the locks of 'd' (and of 'src', taken together so that two documents inserting
// into each other wait rather than deadlock): one undo step.
template <class F>
lp_status insertStep(lp_document* d, lp_document* src, F&& insert) {
    const uint32_t p = uint32_t(d->doc->permissions());
    if (!(p & (kMayModify | kMayAssemble)))
        return fail(LP_ERR_READ_ONLY, "the document's permissions do not allow changing its pages");
    d->doc->completePages();
    Document& doc = *d->doc;
    ArrangeResult res;
    std::string err;
    bool ok = false;
    {
        std::unique_lock<std::shared_mutex> use(d->use, std::defer_lock);
        std::unique_lock<std::recursive_mutex> lk(doc.editMutex(), std::defer_lock);
        if (src) {
            std::shared_lock<std::shared_mutex> suse(src->use, std::defer_lock);
            std::unique_lock<std::recursive_mutex> slk(src->doc->editMutex(), std::defer_lock);
            std::lock(use, lk, suse, slk);
            EditStep step(d, {});
            ok = insert(doc, res, err);
            if (ok) {
                step.pages = res.changed;
                step.tree = true;
                step.commit();
            }
        } else {
            std::lock(use, lk);
            EditStep step(d, {});
            ok = insert(doc, res, err);
            if (ok) {
                step.pages = res.changed;
                step.tree = true;
                step.commit();
            }
        }
        if (!ok) doc.reindexPages();  // the step was rolled back
        setPageCount(d, doc.pageCount());
    }
    if (!ok) return fail(LP_ERR_UNSUPPORTED, err.c_str());
    if (!res.changed.empty()) pagesEdited(d, res.changed);
    return LP_OK;
}

lp_status insertAt(lp_document* d, int at) {
    d->doc->completePages();
    return at < 0 || size_t(at) > d->doc->pageCount() ? fail(LP_ERR_ARGUMENT, "page index out of range") : LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_insert_blank_pages(lp_document* d, int at, int count, const lp_new_page* page) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    if (page && page->size < offsetof(lp_new_page, spacing) + sizeof page->spacing)
        return fail(LP_ERR_ARGUMENT, "lp_new_page not initialised (call lp_new_page_init)");
    NewPage np;
    if (page) {
        if (page->template_kind < LP_PAGE_BLANK || page->template_kind > LP_PAGE_DOTTED)
            return fail(LP_ERR_ARGUMENT, "unknown page template");
        np.width = page->width;
        np.height = page->height;
        np.kind = PageTemplate(page->template_kind);
        np.spacing = page->spacing;
    }
    if (count < 1 || count > 10000) return fail(LP_ERR_ARGUMENT, "the number of pages is out of range");
    if (!(np.width >= 3 && np.width <= 14400 && np.height >= 3 && np.height <= 14400))
        return fail(LP_ERR_ARGUMENT, "the page size is out of range");
    if (np.kind != PageTemplate::Blank && np.spacing != 0 &&
        !(np.spacing >= 2 && np.spacing <= std::min(np.width, np.height)))
        return fail(LP_ERR_ARGUMENT, "the spacing is out of range");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    if (lp_status st = insertAt(d, at); st != LP_OK) return st;
    return insertStep(d, nullptr, [&](Document& doc, ArrangeResult& res, std::string& err) {
        return insertBlankPages(doc, at, count, np, res, err);
    });
    LP_GUARD_END
}

lp_status lp_document_insert_pages(lp_document* d, int at, lp_document* src, const int* pages, int count) {
    if (!d || !src || (pages && count <= 0)) return fail(LP_ERR_ARGUMENT, "null argument or no pages");
    if (src == d) return fail(LP_ERR_ARGUMENT, "to copy pages of the document itself, arrange them");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    LP_REQUIRE_WHOLE(src);
    constexpr uint32_t kMayCopy = 1u << 4;
    if (!(uint32_t(src->doc->permissions()) & kMayCopy))
        return fail(LP_ERR_READ_ONLY, "the other document's permissions do not allow copying its content");
    std::lock_guard<std::mutex> sk(d->saveMu);
    src->doc->completePages();
    std::vector<int> list;
    if (pages) list.assign(pages, pages + count);
    else
        for (size_t i = 0; i < src->doc->pageCount(); ++i) list.push_back(int(i));
    for (int i : list)
        if (i < 0 || size_t(i) >= src->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (lp_status st = insertAt(d, at); st != LP_OK) return st;
    return insertStep(d, src, [&](Document& doc, ArrangeResult& res, std::string& err) {
        return insertPages(doc, at, *src->doc, list, res, err);
    });
    LP_GUARD_END
}

lp_status lp_document_set_page_margins(lp_document* d, int page, const double margins[4]) {
    if (!d || !margins) return fail(LP_ERR_ARGUMENT, "null argument");
    for (int i = 0; i < 4; ++i)
        if (!(margins[i] >= 0 && margins[i] <= 14400)) return fail(LP_ERR_ARGUMENT, "a margin is out of range");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::vector<int> list;
    if (lp_status st = pagesTarget(d, &page, 1, list); st != LP_OK) return st;
    // A signed revision would no longer show what was signed.
    for (const SignatureInfo& s : readSignatures(*d->doc).signatures)
        if (s.isSigned && s.coversRevision)
            return fail(LP_ERR_READ_ONLY, "the document is signed: save a copy and open it to change page sizes");
    Document& doc = *d->doc;
    std::string err;
    bool ok = false;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        {
            EditStep step(d, {});
            ok = setPageMargins(doc, page, margins, pdfDateNow(), err);
            if (ok) {
                step.pages = list;
                step.tree = true;
                step.commit();
            }
        }
        if (!ok) doc.reindexPages();
    }
    if (!ok) return fail(err.find("range") != std::string::npos || err.find("larger") != std::string::npos
                             ? LP_ERR_ARGUMENT
                             : LP_ERR_UNSUPPORTED,
                         err.c_str());
    pagesEdited(d, list);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_page_margins(lp_document* d, int page, double out[4]) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    for (int i = 0; i < 4; ++i) out[i] = 0;
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    d->doc->completePages();
    if (page < 0 || size_t(page) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    pageMargins(*d->doc, page, out);
    return LP_OK;
    LP_GUARD_END
}

void lp_image_stamp_init(lp_image_stamp* st) {
    if (!st) return;
    std::memset(st, 0, sizeof *st);
    st->size = sizeof *st;
    st->opacity = 1;
}

extern "C++" {
namespace {

// The image XObject of an image stamp: a JPEG kept as it is, or RGBA pixels as Flate RGB with a soft mask when
// any pixel is not opaque. Null object (and 'err') when the image will not do.
Obj stampImage(Document& doc, const lp_image_stamp& st, const char*& err) {
    std::pmr::memory_resource* mr = doc.arena();
    auto copy = [&](const void* p, size_t n) {
        auto* b = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(n, 1), 1));
        if (n) std::memcpy(b, p, n);
        return b;
    };
    auto flate = [&](const std::vector<uint8_t>& raw, Dict* d) {
        uLongf zn = compressBound(uLong(raw.size()));
        std::vector<uint8_t> z(zn);
        if (compress2(z.data(), &zn, raw.data(), uLong(raw.size()), 6) != Z_OK) return Obj();
        dictSet(*d, "Filter", makeName("FlateDecode", mr));
        return makeStream(d, copy(z.data(), zn), zn, mr);
    };
    Dict* im = newDict(mr);
    dictSet(*im, "Type", makeName("XObject", mr));
    dictSet(*im, "Subtype", makeName("Image", mr));
    dictSet(*im, "BitsPerComponent", makeInt(8));
    if (st.jpeg) {
        int w = 0, h = 0, comps = 0;
        bool inverted = false;
        if (st.jpeg_size > (size_t(64) << 20) ||
            !jpegInfo(static_cast<const uint8_t*>(st.jpeg), st.jpeg_size, w, h, comps, inverted)) {
            err = "not a JPEG that decodes (or larger than 64 MiB)";
            return Obj();
        }
        dictSet(*im, "Width", makeInt(w));
        dictSet(*im, "Height", makeInt(h));
        dictSet(*im, "ColorSpace", makeName(comps == 1 ? "DeviceGray" : comps == 4 ? "DeviceCMYK" : "DeviceRGB", mr));
        if (inverted) dictSet(*im, "Decode", numArray({1, 0, 1, 0, 1, 0, 1, 0}, mr));
        dictSet(*im, "Filter", makeName("DCTDecode", mr));
        return makeStream(im, copy(st.jpeg, st.jpeg_size), st.jpeg_size, mr);
    }
    const int w = st.width, h = st.height;
    if (!st.rgba || w < 1 || h < 1 || w > 16384 || h > 16384 || st.stride < size_t(w) * 4) {
        err = "no image: rgba with width and height 1 to 16384 and stride of 4 bytes a pixel or more, or jpeg";
        return Obj();
    }
    std::vector<uint8_t> rgb(size_t(w) * size_t(h) * 3), alpha(size_t(w) * size_t(h));
    bool opaque = true;
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = st.rgba + size_t(y) * st.stride;
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * size_t(w) + size_t(x);
            std::memcpy(&rgb[i * 3], row + size_t(x) * 4, 3);
            alpha[i] = row[size_t(x) * 4 + 3];
            opaque = opaque && alpha[i] == 255;
        }
    }
    dictSet(*im, "Width", makeInt(w));
    dictSet(*im, "Height", makeInt(h));
    dictSet(*im, "ColorSpace", makeName("DeviceRGB", mr));
    if (!opaque) {
        Dict* sm = newDict(mr);
        dictSet(*sm, "Type", makeName("XObject", mr));
        dictSet(*sm, "Subtype", makeName("Image", mr));
        dictSet(*sm, "Width", makeInt(w));
        dictSet(*sm, "Height", makeInt(h));
        dictSet(*sm, "ColorSpace", makeName("DeviceGray", mr));
        dictSet(*sm, "BitsPerComponent", makeInt(8));
        const Obj mask = flate(alpha, sm);
        if (mask.t == ObjType::Null) return Obj();
        const uint32_t mn = doc.newObjectNumber();
        doc.setObject(mn, mask);
        dictSet(*im, "SMask", makeRef(mn, 0));
    }
    return flate(rgb, im);
}

bool okRect(double x0, double y0, double x1, double y1) {
    return std::isfinite(x0) && std::isfinite(y0) && std::isfinite(x1) && std::isfinite(y1) && x1 - x0 > 0 &&
           y1 - y0 > 0 && x1 - x0 <= 14400 && y1 - y0 <= 14400;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_add_image_stamp(lp_document* d, int page, const lp_image_stamp* st, char* id, size_t idCap) {
    if (!d || !st || st->size < sizeof(lp_image_stamp)) return fail(LP_ERR_ARGUMENT, "null argument or uninitialised stamp");
    if (!okRect(st->x0, st->y0, st->x1, st->y1))
        return fail(LP_ERR_ARGUMENT, "the rectangle is empty, reversed or larger than 14400 units");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st2 = editTarget(d, page, pref, pd); st2 != LP_OK) return st2;
    Document& doc = *d->doc;
    std::string name;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        std::pmr::memory_resource* mr = doc.arena();
        const char* err = "the image could not be stored";
        const Obj image = stampImage(doc, *st, err);
        if (image.t == ObjType::Null) return fail(LP_ERR_ARGUMENT, err);
        const uint32_t imNum = doc.newObjectNumber();
        doc.setObject(imNum, image);
        // The appearance: the image on the unit square, which the annotation's rectangle maps it to (12.5.5).
        const float a = std::isfinite(st->opacity) ? std::clamp(st->opacity, 0.f, 1.f) : 1.f;
        std::string content = "q\n";
        Dict* res = newDict(mr);
        Dict* xo = newDict(mr);
        dictSet(*xo, "Im", makeRef(imNum, 0));
        dictSet(*res, "XObject", makeDict(xo));
        if (a < 1) {
            Dict* gs = newDict(mr);
            dictSet(*gs, "CA", makeReal(a));
            dictSet(*gs, "ca", makeReal(a));
            Dict* gsd = newDict(mr);
            dictSet(*gsd, "G", makeDict(gs));
            dictSet(*res, "ExtGState", makeDict(gsd));
            content += "/G gs\n";
        }
        content += "/Im Do\nQ\n";
        Dict* form = newDict(mr);
        dictSet(*form, "Type", makeName("XObject", mr));
        dictSet(*form, "Subtype", makeName("Form", mr));
        dictSet(*form, "BBox", numArray({0, 0, 1, 1}, mr));
        dictSet(*form, "Resources", makeDict(res));
        auto* cb = static_cast<uint8_t*>(mr->allocate(content.size(), 1));
        std::memcpy(cb, content.data(), content.size());
        const uint32_t apNum = doc.newObjectNumber();
        doc.setObject(apNum, makeStream(form, cb, content.size(), mr));

        Obj r;
        const Dict* found;
        do name = "lp-" + randomHex(8);
        while (findAnnot(doc, pd, name.c_str(), r, found));
        Dict* ad = newDict(mr);
        dictSet(*ad, "Type", makeName("Annot", mr));
        dictSet(*ad, "Subtype", makeName("Stamp", mr));
        dictSet(*ad, "Rect", numArray({st->x0, st->y0, st->x1, st->y1}, mr));
        std::string nm;
        for (const char* c = st->name ? st->name : "Image"; *c; ++c)
            if ((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9')) nm += *c;
        dictSet(*ad, "Name", makeName(nm.empty() ? "Image" : nm, mr));
        dictSet(*ad, "CA", makeReal(a));
        dictSet(*ad, "F", makeInt(LP_ANNOT_PRINT));
        if (st->contents && *st->contents) dictSet(*ad, "Contents", textObj(st->contents, mr));
        if (st->author && *st->author) dictSet(*ad, "T", textObj(st->author, mr));
        dictSet(*ad, "NM", makeString(name, mr));
        const std::string now = pdfDateNow();
        dictSet(*ad, "M", makeString(now, mr));
        dictSet(*ad, "CreationDate", makeString(now, mr));
        dictSet(*ad, "P", makeRef(pref.num, pref.gen));
        Dict* apd = newDict(mr);
        dictSet(*apd, "N", makeRef(apNum, 0));
        dictSet(*ad, "AP", makeDict(apd));
        const uint32_t an = doc.newObjectNumber();
        doc.setObject(an, makeDict(ad));
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        refs.push_back(makeRef(an, 0));
        setPageAnnots(doc, pref, pd, arrayNum, refs);
        step.commit();
    }
    edited(d, page);
    if (id && idCap) {
        const size_t k = std::min(idCap - 1, name.size());
        std::memcpy(id, name.data(), k);
        id[k] = 0;
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_set_annot_rect(lp_document* d, int page, const char* id, double x0, double y0, double x1,
                                     double y1) {
    if (!d || !id) return fail(LP_ERR_ARGUMENT, "null argument");
    if (!okRect(x0, y0, x1, y1)) return fail(LP_ERR_ARGUMENT, "the rectangle is empty, reversed or larger than 14400 units");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        const Obj* sub = ad->get("Subtype");
        if (!sub || !sub->isName("Stamp")) return fail(LP_ERR_UNSUPPORTED, "only stamps are moved and resized this way");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        std::pmr::memory_resource* mr = doc.arena();
        Dict* nd = newDict(mr);
        nd->v.assign(ad->v.begin(), ad->v.end());
        dictSet(*nd, "Rect", numArray({x0, y0, x1, y1}, mr));
        dictSet(*nd, "M", makeString(pdfDateNow(), mr));
        doc.setObject(ref.ref.num, makeDict(nd));
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_save_fd(lp_document* d, int fd, uint32_t flags) {
    if (!d || fd < 0) return fail(LP_ERR_ARGUMENT, "null argument or bad descriptor");
#ifdef _WIN32
    (void)flags;
    return fail(LP_ERR_UNSUPPORTED, "file descriptors are not supported on this platform");
#else
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    std::string update;
    uint64_t xref = 0;
    bool xs = false;
    if (lp_status st = buildSave(d, update, xref, xs); st != LP_OK) return st;
    const uint64_t base = d->doc->source().size() + d->tail.size();
    if (flags & LP_SAVE_APPEND) {
        struct stat st;
        if (fstat(fd, &st) != 0) return fail(LP_ERR_IO, "cannot examine the file");
        if (uint64_t(st.st_size) != base) return fail(LP_ERR_IO, "the file does not end where the document does");
        if (!update.empty() && (!writeAll(fd, update.data(), update.size(), base) || fsync(fd) != 0))
            return fail(LP_ERR_IO, "cannot write the file");
    } else if (!writeWhole(d, fd, update)) {
        return fail(LP_ERR_IO, "cannot write the file");
    }
    saved(d, update, xref, xs);
    if (d->file.kind == FileStamp::Descriptor) readStamp(d->file, d->file);
    return LP_OK;
    LP_GUARD_END
#endif
}

uint64_t lp_document_generation(const lp_document* d) { return d ? d->gen.load(std::memory_order_acquire) : 0; }

uint64_t lp_document_page_generation(const lp_document* d, int page) {
    if (!d || page < 0) return 0;
    const std::atomic<uint64_t>* g = genOf(d, page);
    return g ? g->load(std::memory_order_acquire) : 0;
}

uint64_t lp_page_generation(const lp_page* page) { return page ? page->gen : 0; }

int lp_document_is_dirty(const lp_document* d) { return d && d->dirty.load(std::memory_order_acquire) ? 1 : 0; }

extern "C++" {
namespace {

lp_status takeBack(lp_document* d, bool undo, int* page) {
    if (page) *page = -1;
    std::lock_guard<std::mutex> sk(d->saveMu);
    auto& from = undo ? d->undo : d->redo;
    auto& to = undo ? d->redo : d->undo;
    if (from.empty()) return fail(LP_ERR_ARGUMENT, undo ? "nothing to undo" : "nothing to redo");
    lp_document::Step st = std::move(from.back());
    from.pop_back();
    Document& doc = *d->doc;
    std::vector<int> touched = st.pages;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        std::vector<uint32_t> before;
        if (st.tree) before = pageNumbers(doc);
        st.priors = doc.restore(st.priors);
        doc.reloadOptionalContent();  // the step may have made or dropped a layer
        if (st.tree) {
            doc.reindexPages();
            const std::vector<uint32_t> after = pageNumbers(doc);
            for (size_t i = 0; i < after.size(); ++i)
                if (i >= before.size() || before[i] != after[i]) touched.push_back(int(i));
            std::sort(touched.begin(), touched.end());
            touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
            setPageCount(d, after.size());
        }
    }
    if (st.tree) pagesChanged(d);
    for (int p : touched)
        if (p >= 0) edited(d, p);
    d->gen.fetch_add(1, std::memory_order_acq_rel);
    d->dirty.store(!doc.unsavedObjects().empty(), std::memory_order_release);
    if (page && !touched.empty()) *page = touched.front();
    to.push_back(std::move(st));
    return LP_OK;
}

}  // namespace
}  // extern "C++"

lp_status lp_document_undo(lp_document* d, int* page) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return takeBack(d, true, page);
    LP_GUARD_END
}

lp_status lp_document_redo(lp_document* d, int* page) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    return takeBack(d, false, page);
    LP_GUARD_END
}

int lp_document_undo_count(lp_document* d) {
    if (!d) return 0;
    std::lock_guard<std::mutex> sk(d->saveMu);
    return int(d->undo.size());
}

int lp_document_redo_count(lp_document* d) {
    if (!d) return 0;
    std::lock_guard<std::mutex> sk(d->saveMu);
    return int(d->redo.size());
}

lp_file_state lp_document_file_state(lp_document* d) {
    if (!d) return LP_FILE_UNKNOWN;
    try {
        FileStamp now;
        const int r = readStamp(d->file, now);
        if (r != LP_FILE_UNCHANGED) return lp_file_state(r);
        const FileStamp& f = d->file;
        if (now.size != f.size || now.mtime != f.mtime || now.dev != f.dev || now.ino != f.ino) return LP_FILE_CHANGED;
        return LP_FILE_UNCHANGED;
    } catch (...) {
        return LP_FILE_UNKNOWN;
    }
}

size_t lp_document_xmp(lp_document* d, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!d) return 0;
    try {
        std::string v;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            v = xmpMetadata(*d->doc);
        }
        return copyOut(v, buf, cap);
    } catch (...) {
        return 0;
    }
}


// ---------------------------------------------------------------- layers

lp_status lp_document_layers(lp_document* d, lp_layers** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    auto l = std::make_unique<lp_layers>();
    l->doc = d;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        l->l = std::make_unique<Layers>(*d->doc);
    }
    l->state = l->l->defaults();
    *out = l.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_layers_close(lp_layers* l) { delete l; }

int lp_layers_count(const lp_layers* l) { return l ? int(l->l->layers().size()) : 0; }

void lp_layer_init(lp_layer* x) {
    if (!x) return;
    std::memset(x, 0, sizeof *x);
    x->size = sizeof *x;
}

void lp_layer_row_init(lp_layer_row* x) {
    if (!x) return;
    std::memset(x, 0, sizeof *x);
    x->size = sizeof *x;
    x->layer = -1;
}

lp_status lp_layers_get(const lp_layers* l, int i, lp_layer* out) {
    if (!l || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or layer size too small");
    if (i < 0 || size_t(i) >= l->l->layers().size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const Layers::Layer& x = l->l->layers()[size_t(i)];
    out->name = x.name.c_str();
    out->locked = x.locked;
    std::lock_guard<std::mutex> lk(l->mu);
    out->visible = l->state[size_t(i)] != 0;
    return LP_OK;
}

lp_status lp_layers_set_visible(lp_layers* l, int i, int visible) {
    if (!l) return fail(LP_ERR_ARGUMENT, "null argument");
    if (i < 0 || size_t(i) >= l->l->layers().size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    LP_GUARD_BEGIN
    std::lock_guard<std::mutex> lk(l->mu);
    l->l->set(i, visible != 0, l->state);
    return LP_OK;
    LP_GUARD_END
}

int lp_layers_row_count(const lp_layers* l) { return l ? int(l->l->rows().size()) : 0; }

lp_status lp_layers_get_row(const lp_layers* l, int i, lp_layer_row* out) {
    if (!l || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or row size too small");
    if (i < 0 || size_t(i) >= l->l->rows().size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const Layers::Row& r = l->l->rows()[size_t(i)];
    out->layer = r.layer;
    out->label = r.layer < 0 ? r.label.c_str() : nullptr;
    out->depth = r.depth;
    return LP_OK;
}

int lp_layers_config_count(const lp_layers* l) { return l ? int(l->l->configs().size()) : 0; }

const char* lp_layers_config_name(const lp_layers* l, int k) {
    if (!l || k < 0 || size_t(k) >= l->l->configs().size()) return nullptr;
    return l->l->configs()[size_t(k)].name.c_str();
}

lp_status lp_layers_apply_config(lp_layers* l, int k) {
    if (!l) return fail(LP_ERR_ARGUMENT, "null argument");
    if (k < -1 || (k >= 0 && size_t(k) >= l->l->configs().size())) return fail(LP_ERR_ARGUMENT, "index out of range");
    LP_GUARD_BEGIN
    std::lock_guard<std::mutex> lk(l->mu);
    l->l->apply(k, l->state, l->intent);
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_layers_apply_intent(lp_layers* l, int intent) {
    if (!l) return fail(LP_ERR_ARGUMENT, "null argument");
    if (intent < LP_INTENT_VIEW || intent > LP_INTENT_EXPORT) return fail(LP_ERR_ARGUMENT, "unknown intent");
    LP_GUARD_BEGIN
    std::vector<uint8_t> state = l->l->defaults(intent);
    std::lock_guard<std::mutex> lk(l->mu);
    l->state = std::move(state);
    l->intent = intent;
    return LP_OK;
    LP_GUARD_END
}


// ---------------------------------------------------------------- annotations and attachments

void lp_annot_init(lp_annot* a) {
    if (!a) return;
    std::memset(a, 0, sizeof *a);
    a->size = sizeof *a;
    a->in_reply_to = a->popup = a->parent = -1;
    a->file_size = -1;
    a->opacity = 1;
}

void lp_attachment_init(lp_attachment* a) {
    if (!a) return;
    std::memset(a, 0, sizeof *a);
    a->size = sizeof *a;
    a->file_size = -1;
}

lp_status lp_page_annots(const lp_page* pg, lp_annots** out) {
    if (!pg || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    auto a = std::make_unique<lp_annots>();
    {
        std::shared_lock<std::shared_mutex> lk(pg->doc->use);
        a->a = readAnnots(*pg->doc->doc, pg->page.dict);
    }
    pg->doc->refs.fetch_add(1);
    a->doc = pg->doc;
    *out = a.release();
    return LP_OK;
    LP_GUARD_END
}

bool lpCancelFired(const lp_cancel* c) { return c && c->fired.load(std::memory_order_relaxed); }

// For the tools: a page's annotations without interpreting it (capi/internal.h).
lp_status lpDocumentPageAnnots(lp_document* d, int index, lp_annots** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    if (index < 0 || size_t(index) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    if (!d->doc->pageAvailable(size_t(index))) return fail(LP_ERR_PENDING, "the page has not been received yet");
    auto a = std::make_unique<lp_annots>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        const Page page = d->doc->page(size_t(index));
        if (!page.dict) return fail(LP_ERR_FORMAT, "page not found");
        a->a = readAnnots(*d->doc, page.dict);
    }
    d->refs.fetch_add(1);
    a->doc = d;
    *out = a.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_annots_close(lp_annots* a) { delete a; }

int lp_annots_count(const lp_annots* a) { return a ? int(a->a.size()) : 0; }

lp_status lp_annots_get(const lp_annots* a, int i, lp_annot* out) {
    if (!a || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or annot size too small");
    if (i < 0 || size_t(i) >= a->a.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const AnnotInfo& x = a->a[size_t(i)];
    out->type = x.type.c_str();
    out->x0 = x.rect[0], out->y0 = x.rect[1], out->x1 = x.rect[2], out->y1 = x.rect[3];
    out->contents = x.contents.c_str();
    out->author = x.author.c_str();
    out->subject = x.subject.c_str();
    out->name = x.name.c_str();
    out->modified = x.modified.c_str();
    out->created = x.created.c_str();
    out->state = x.state.c_str();
    out->state_model = x.stateModel.c_str();
    out->in_reply_to = x.inReplyTo;
    out->reply_is_group = x.replyGroup;
    out->popup = x.popup;
    out->parent = x.parent;
    out->flags = x.flags;
    out->has_color = x.hasColor;
    for (int k = 0; k < 3; ++k) out->color[k] = x.color[k];
    out->opacity = x.opacity;
    out->quad_count = int(x.quads.size() / 8);
    out->has_file = x.hasFile;
    out->file_name = x.file.name.c_str();
    out->file_size = x.file.size;
    return LP_OK;
}

int lp_annots_quads(const lp_annots* a, int i, lp_quad* quads, int cap) {
    if (!a || i < 0 || size_t(i) >= a->a.size()) return 0;
    const std::vector<double>& q = a->a[size_t(i)].quads;
    const int n = int(q.size() / 8);
    for (int k = 0; quads && k < n && k < cap; ++k) linkQuad(&q[size_t(k) * 8], &quads[k]);
    return n;
}

int64_t lp_annots_file(const lp_annots* a, int i, void* buf, size_t cap) {
    if (!a || i < 0 || size_t(i) >= a->a.size() || !a->a[size_t(i)].hasFile) return -1;
    return fileData(a->doc, a->a[size_t(i)].file, buf, cap);
}

const char* lp_annots_layer(const lp_annots* a, int i) {
    if (!a || i < 0 || size_t(i) >= a->a.size()) return "";
    return a->a[size_t(i)].layer.c_str();
}

int lp_annots_markup_kind(const lp_annots* a, int i) {
    if (!a || i < 0 || size_t(i) >= a->a.size()) return 0;
    const AnnotInfo& x = a->a[size_t(i)];
    if (x.type == "Square") return x.tape ? LP_MARKUP_TAPE : LP_MARKUP_SQUARE;
    if (x.type == "Caret") {
        for (const AnnotInfo& o : a->a)
            if (o.type == "StrikeOut" && o.replyGroup && o.inReplyTo == i) return LP_MARKUP_REPLACE;
        return LP_MARKUP_CARET;
    }
    static constexpr std::pair<const char*, int> kKinds[] = {
        {"Highlight", LP_MARKUP_HIGHLIGHT}, {"Underline", LP_MARKUP_UNDERLINE}, {"StrikeOut", LP_MARKUP_STRIKEOUT},
        {"Squiggly", LP_MARKUP_SQUIGGLY},   {"Text", LP_MARKUP_NOTE},           {"FreeText", LP_MARKUP_FREE_TEXT},
        {"Line", LP_MARKUP_LINE},           {"Circle", LP_MARKUP_CIRCLE},       {"Polygon", LP_MARKUP_POLYGON},
        {"PolyLine", LP_MARKUP_POLYLINE},   {"Stamp", LP_MARKUP_STAMP}};
    for (const auto& [t, k] : kKinds)
        if (x.type == t) return k;
    return 0;
}

lp_status lp_document_attachments(lp_document* d, lp_attachments** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto a = std::make_unique<lp_attachments>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        a->f = readAttachments(*d->doc);
    }
    d->refs.fetch_add(1);
    a->doc = d;
    *out = a.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_attachments_close(lp_attachments* a) { delete a; }

int lp_attachments_count(const lp_attachments* a) { return a ? int(a->f.size()) : 0; }

lp_status lp_attachments_get(const lp_attachments* a, int i, lp_attachment* out) {
    if (!a || !out || out->size < offsetof(lp_attachment, locked))
        return fail(LP_ERR_ARGUMENT, "null argument or attachment size too small");
    if (i < 0 || size_t(i) >= a->f.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const EmbeddedFile& f = a->f[size_t(i)];
    out->name = f.name.c_str();
    out->description = f.description.c_str();
    out->mime = f.mime.c_str();
    out->created = f.created.c_str();
    out->modified = f.modified.c_str();
    out->file_size = f.size;
    if (out->size >= offsetof(lp_attachment, locked) + sizeof out->locked)
        out->locked = lp_document_attachments_locked(a->doc) && f.stream ? 1 : 0;
    return LP_OK;
}

int64_t lp_attachments_data(const lp_attachments* a, int i, void* buf, size_t cap) {
    if (!a || i < 0 || size_t(i) >= a->f.size()) return -1;
    return fileData(a->doc, a->f[size_t(i)], buf, cap);
}

lp_status lp_document_unlock_attachments(lp_document* d, const char* password) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    std::unique_lock<std::shared_mutex> lk(d->use);
    if (!d->doc->unlockAttachments(password ? password : "")) return fail(LP_ERR_PASSWORD, "wrong password");
    return LP_OK;
    LP_GUARD_END
}

int lp_document_attachments_locked(lp_document* d) {
    if (!d) return 0;
    std::shared_lock<std::shared_mutex> lk(d->use);
    return d->doc->attachmentsLocked() ? 1 : 0;
}


// ---------------------------------------------------------------- fonts

void lp_font_init(lp_font* f) {
    if (!f) return;
    std::memset(f, 0, sizeof *f);
    f->size = sizeof *f;
    f->name = f->substitute = f->encoding = "";
    f->page = -1;
}

lp_status lp_document_fonts(lp_document* d, lp_cancel* cancel, lp_fonts** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto r = std::make_unique<lp_fonts>();
    FontCollector fc(*d->doc);
    // The page count is read again on each step: it is final once the page tree walk has reached the end.
    for (size_t p = 0; p < size_t(INT32_MAX); ++p) {
        if (cancel && cancel->fired.load()) return fail(LP_ERR_CANCELLED, "cancelled");
        std::shared_lock<std::shared_mutex> lk(d->use);
        if (p >= d->doc->pageCount()) break;
        const Page page = d->doc->page(p);
        if (page.dict) fc.addPage(page, int(p));
    }
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        const Dict* cat = d->doc->catalog();
        const Obj* af = cat ? cat->get("AcroForm") : nullptr;
        const Dict* form = af ? d->doc->dictOf(*af) : nullptr;
        const Obj* dr = form ? form->get("DR") : nullptr;
        if (dr) fc.addResources(d->doc->dictOf(*dr), -1);
    }
    if (cancel && cancel->fired.load()) return fail(LP_ERR_CANCELLED, "cancelled");
    r->f = std::move(fc.fonts());
    r->substitute.resize(r->f.size());
    r->available.resize(r->f.size(), 0);
    r->installed.resize(r->f.size(), 0);
    for (size_t i = 0; i < r->f.size(); ++i) {
        const FontInfo& x = r->f[i];
        if (x.embedded) continue;
        const bool latinText = !x.composite && !x.encoding.empty() && (x.flags & 32) != 0;
        std::string inst = d->fonts->installedFor(x.baseName, x.flags);
        if (!inst.empty()) {
            r->substitute[i] = std::move(inst);
            r->available[i] = r->installed[i] = 1;
            continue;
        }
        r->substitute[i] = FontStore::substituteName(x.baseName, x.flags, false, !latinText);
        r->available[i] = d->fonts->hasSubstitute(r->substitute[i]);
    }
    *out = r.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_fonts_close(lp_fonts* f) { delete f; }

int lp_fonts_count(const lp_fonts* f) { return f ? int(f->f.size()) : 0; }

lp_status lp_fonts_get(const lp_fonts* f, int i, lp_font* out) {
    if (!f || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or font size too small");
    if (i < 0 || size_t(i) >= f->f.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    static const lp_font_type kTypes[] = {LP_FONT_TYPE_UNKNOWN,  LP_FONT_TYPE_TYPE1,     LP_FONT_TYPE_MMTYPE1,
                                          LP_FONT_TYPE_TRUETYPE, LP_FONT_TYPE_TYPE3,     LP_FONT_TYPE_TYPE0,
                                          LP_FONT_TYPE_CID_TYPE0, LP_FONT_TYPE_CID_TYPE2, LP_FONT_TYPE_OPENTYPE};
    const FontInfo& x = f->f[size_t(i)];
    out->name = x.name.c_str();
    out->subset = x.subset;
    out->type = kTypes[size_t(x.type)];
    out->composite = x.composite;
    out->embedded = x.embedded;
    out->substitute = f->substitute[size_t(i)].c_str();
    out->substitute_available = f->available[size_t(i)];
    out->substitute_installed = f->installed[size_t(i)];
    out->encoding = x.encoding.c_str();
    out->page = x.page;
    return LP_OK;
}

// ---------------------------------------------------------------- form report

void lp_form_info_init(lp_form_info* f) {
    if (!f) return;
    std::memset(f, 0, sizeof *f);
    f->size = sizeof *f;
}

lp_status lp_document_form_info(lp_document* d, lp_form_info* out) {
    if (!d || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or form info size too small");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    FormInfo x;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        x = readFormInfo(*d->doc);
    }
    out->xfa = x.xfa == FormInfo::XfaOnly ? LP_XFA_ONLY : x.xfa == FormInfo::Hybrid ? LP_XFA_HYBRID : LP_XFA_NONE;
    out->needs_rendering = x.needsRendering;
    out->has_calculations = x.hasCalculations;
    out->has_scripts = x.hasScripts;
    out->field_count = x.fieldCount;
    out->has_document_scripts = x.hasDocumentScripts;
    return LP_OK;
    LP_GUARD_END
}

// ---------------------------------------------------------------- form fields

void lp_field_init(lp_field* f) {
    if (!f) return;
    std::memset(f, 0, sizeof *f);
    f->size = sizeof *f;
    f->max_length = -1;
}

void lp_field_widget_init(lp_field_widget* w) {
    if (!w) return;
    std::memset(w, 0, sizeof *w);
    w->size = sizeof *w;
    w->page = -1;
}

lp_status lp_document_form(lp_document* d, lp_form** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto f = std::make_unique<lp_form>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        f->f = readForm(*d->doc);
    }
    *out = f.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_form_close(lp_form* f) { delete f; }

int lp_form_count(const lp_form* f) { return f ? int(f->f.size()) : 0; }

lp_status lp_form_get(const lp_form* f, int i, lp_field* out) {
    if (!f || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or field size too small");
    if (i < 0 || size_t(i) >= f->f.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    static const lp_field_type kTypes[] = {LP_FIELD_UNKNOWN, LP_FIELD_TEXT,  LP_FIELD_CHECKBOX, LP_FIELD_RADIO,
                                           LP_FIELD_BUTTON,  LP_FIELD_COMBO, LP_FIELD_LIST,     LP_FIELD_SIGNATURE};
    const FormField& x = f->f[size_t(i)];
    out->name = x.name.c_str();
    out->label = x.label.c_str();
    out->type = kTypes[size_t(x.type)];
    out->flags = x.flags;
    out->value = x.values.empty() ? "" : x.values[0].c_str();
    out->value_count = int(x.values.size());
    out->default_value = x.defaults.empty() ? "" : x.defaults[0].c_str();
    out->option_count = int(x.options.size());
    out->widget_count = int(x.widgets.size());
    out->max_length = x.maxLen;
    out->is_signed = x.isSigned;
    out->has_calculation = x.hasCalculation;
    out->has_scripts = x.hasScripts;
    return LP_OK;
}

const char* lp_form_value(const lp_form* f, int i, int k) {
    if (!f || i < 0 || size_t(i) >= f->f.size()) return nullptr;
    const auto& v = f->f[size_t(i)].values;
    return k >= 0 && size_t(k) < v.size() ? v[size_t(k)].c_str() : nullptr;
}

lp_status lp_form_option(const lp_form* f, int i, int k, const char** ev, const char** display) {
    if (!f || i < 0 || size_t(i) >= f->f.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const auto& o = f->f[size_t(i)].options;
    if (k < 0 || size_t(k) >= o.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    if (ev) *ev = o[size_t(k)].exportValue.c_str();
    if (display) *display = o[size_t(k)].display.c_str();
    return LP_OK;
}

lp_status lp_form_widget(const lp_form* f, int i, int k, lp_field_widget* out) {
    if (!f || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or widget size too small");
    if (i < 0 || size_t(i) >= f->f.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const auto& w = f->f[size_t(i)].widgets;
    if (k < 0 || size_t(k) >= w.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const FormField::Widget& x = w[size_t(k)];
    out->page = x.page;
    out->x0 = x.rect[0], out->y0 = x.rect[1], out->x1 = x.rect[2], out->y1 = x.rect[3];
    out->on_state = x.onState.c_str();
    out->on = x.on;
    return LP_OK;
}


// ---------------------------------------------------------------- signatures

static_assert(int(LP_SIGNATURE_TIMESTAMP) == int(SignatureInfo::Timestamp) &&
                  int(LP_SIGNATURE_FROM_PERMS) == int(SignatureInfo::Perms) &&
                  int(LP_SIGNATURE_CHANGED_NOT_ALLOWED) == int(SignatureInfo::NotAllowed),
              "signature enums");
static_assert(uint32_t(LP_SIGNATURE_CHANGED_FORM) == kSigChangedForm && uint32_t(LP_SIGNATURE_CHANGED_ANNOTATIONS) == kSigChangedAnnotations &&
                  uint32_t(LP_SIGNATURE_CHANGED_SIGNATURES) == kSigChangedSignatures && uint32_t(LP_SIGNATURE_CHANGED_DSS) == kSigChangedDss &&
                  uint32_t(LP_SIGNATURE_CHANGED_CONTENT) == kSigChangedContent && uint32_t(LP_SIGNATURE_CHANGED_OTHER) == kSigChangedOther,
              "signature change bits");

// After saves (signing among them) the file is longer than the bytes opened: the file as it now is, read anew
// from 'whole'; null when nothing was saved (or the document is encrypted).
static const auto documentAsSaved = [](lp_document* d, std::string& whole) -> std::unique_ptr<Document> {
    {
        std::lock_guard<std::mutex> sk(d->saveMu);
        if (!d->tail.empty() && !d->doc->encrypted()) {
            const ByteSource& src = d->doc->source();
            whole.reserve(src.size() + d->tail.size());
            whole.assign(reinterpret_cast<const char*>(src.data()), src.size());
            whole += d->tail;
        }
    }
    std::string err;
    return whole.empty() ? nullptr
                         : Document::openMemory(reinterpret_cast<const uint8_t*>(whole.data()), whole.size(), err);
};

lp_status lp_document_signatures(lp_document* d, lp_signatures** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto s = std::make_unique<lp_signatures>();
    std::string whole;
    std::unique_ptr<Document> file = documentAsSaved(d, whole);
    if (file) {
        s->r = readSignatures(*file);
        s->checks = checkSignatures(reinterpret_cast<const uint8_t*>(whole.data()), whole.size(), s->r);
    } else {
        std::shared_lock<std::shared_mutex> lk(d->use);
        s->r = readSignatures(*d->doc);
        const ByteSource& src = d->doc->source();
        // an encrypted document's strings are read encrypted: nothing is checked
        if (!d->doc->encrypted()) s->checks = checkSignatures(src.data(), src.size(), s->r);
    }
    *out = s.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_signatures_close(lp_signatures* s) { delete s; }

int lp_signatures_count(const lp_signatures* s) { return s ? int(s->r.signatures.size()) : 0; }

int lp_signatures_revision_count(const lp_signatures* s) { return s ? s->r.revisions : 0; }

void lp_signature_init(lp_signature* x) {
    if (!x) return;
    std::memset(x, 0, sizeof *x);
    x->size = sizeof *x;
    x->revision = -1;
}

lp_status lp_signatures_get(const lp_signatures* s, int i, lp_signature* out) {
    if (!s || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or signature size too small");
    if (i < 0 || size_t(i) >= s->r.signatures.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const SignatureInfo& x = s->r.signatures[size_t(i)];
    out->kind = lp_signature_kind(x.kind);
    out->source = lp_signature_source(x.source);
    out->field_name = x.field.c_str();
    out->is_signed = x.isSigned;
    out->signer = x.signer.c_str();
    out->time = x.time.c_str();
    out->reason = x.reason.c_str();
    out->location = x.location.c_str();
    out->contact = x.contact.c_str();
    out->filter = x.filter.c_str();
    out->sub_filter = x.subFilter.c_str();
    out->mdp_level = x.mdp;
    out->widget_count = int(x.widgets.size());
    out->revision = x.revision;
    out->byte_range_ok = x.byteRangeOk;
    out->covers_revision = x.coversRevision;
    out->changes = x.changes;
    out->verdict = lp_signature_verdict(x.verdict);
    out->timestamped = x.timestamped;
    const SignatureCheck c = size_t(i) < s->checks.size() ? s->checks[size_t(i)] : SignatureCheck();
    out->digest = lp_check(c.digest);
    out->value = lp_check(c.value);
    out->signing_certificate = lp_check(c.signingCertificate);
    return LP_OK;
}

void lp_signature_widget_init(lp_signature_widget* w) {
    if (!w) return;
    std::memset(w, 0, sizeof *w);
    w->size = sizeof *w;
    w->page = -1;
}

lp_status lp_signatures_widget(const lp_signatures* s, int i, int k, lp_signature_widget* out) {
    if (!s || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or widget size too small");
    if (i < 0 || size_t(i) >= s->r.signatures.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const auto& w = s->r.signatures[size_t(i)].widgets;
    if (k < 0 || size_t(k) >= w.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const SignatureInfo::Widget& x = w[size_t(k)];
    out->page = x.page;
    out->x0 = x.rect[0], out->y0 = x.rect[1], out->x1 = x.rect[2], out->y1 = x.rect[3];
    out->visible = x.visible;
    return LP_OK;
}

int64_t lp_signatures_certificate(const lp_signatures* s, int i, int k, void* buf, size_t cap) {
    if (!s || i < 0 || size_t(i) >= s->r.signatures.size()) return -1;
    const auto& c = s->r.signatures[size_t(i)].certificates;
    if (k < 0 || size_t(k) >= c.size()) return -1;
    const std::string& e = c[size_t(k)];
    if (buf && cap) std::memcpy(buf, e.data(), std::min(cap, e.size()));
    return int64_t(e.size());
}

void lp_sign_check_init(lp_sign_check* c) {
    if (!c) return;
    std::memset(c, 0, sizeof *c);
    c->size = sizeof *c;
    c->first_digest_mismatch = c->first_not_allowed = c->first_content_changed = c->first_uncovered =
        c->first_value_failure = -1;
}

lp_status lp_document_sign_check(lp_document* d, lp_sign_check* out) {
    if (!d || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or check size too small");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    const uint32_t size = out->size;
    lp_sign_check_init(out);
    out->size = size;
    std::string whole;
    std::unique_ptr<Document> file = documentAsSaved(d, whole);
    SignatureReport r;
    std::vector<SignatureCheck> checks;
    if (file) {
        r = readSignatures(*file);
        checks = checkSignatures(reinterpret_cast<const uint8_t*>(whole.data()), whole.size(), r);
    } else {
        std::shared_lock<std::shared_mutex> lk(d->use);
        r = readSignatures(*d->doc);
        const ByteSource& src = d->doc->source();
        // an encrypted document's strings are read encrypted: digests are left unchecked
        if (!d->doc->encrypted()) checks = checkSignatures(src.data(), src.size(), r);
    }
    auto note = [](int& count, int& first, int i) {
        if (!count++) first = i;
    };
    for (size_t k = 0; k < r.signatures.size(); ++k) {
        const SignatureInfo& s = r.signatures[k];
        const int i = int(k);
        if (!s.isSigned) continue;
        ++out->signed_count;
        if (s.kind == SignatureInfo::Certification && !out->certified) out->certified = s.mdp;
        const SignatureCheck c = k < checks.size() ? checks[k] : SignatureCheck();
        if (c.digest == Check::Failed) note(out->digest_mismatches, out->first_digest_mismatch, i);
        if (c.digest == Check::Unchecked) ++out->unchecked;
        if (c.value == Check::Failed) note(out->value_failures, out->first_value_failure, i);
        if (c.value == Check::Unchecked) ++out->values_unchecked;
        if (s.verdict == SignatureInfo::NotAllowed) note(out->not_allowed, out->first_not_allowed, i);
        if (s.changes & kSigChangedContent) note(out->content_changed, out->first_content_changed, i);
        if (!s.coversRevision) note(out->uncovered, out->first_uncovered, i);
    }
    out->may_sign = out->certified != 1;
    out->may_certify = out->signed_count == 0;
    return LP_OK;
    LP_GUARD_END
}

// ---------------------------------------------------------------- certificates

struct lp_certificate {
    x509::Summary s;
};

// The DER inside a PEM certificate block; empty when there is none or it is damaged. (A lambda: this part of
// the file has C linkage.)
static const auto pemCertificate = [](std::string_view t) -> std::string {
    static constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----", kEnd = "-----END CERTIFICATE-----";
    const size_t b = t.find(kBegin);
    const size_t e = b == std::string_view::npos ? b : t.find(kEnd, b);
    if (e == std::string_view::npos) return {};
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : t.substr(b + kBegin.size(), e - b - kBegin.size())) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+') v = 62;
        else if (ch == '/') v = 63;
        else if (ch == '=' || ch == '\r' || ch == '\n' || ch == ' ' || ch == '\t') continue;
        else return {};
        acc = (acc << 6) | uint32_t(v);
        if ((bits += 6) >= 8) out += char((acc >> (bits -= 8)) & 0xff);
    }
    return out;
};

lp_status lp_certificate_open(const void* data, size_t size, lp_certificate** out) {
    if (!out) return fail(LP_ERR_ARGUMENT, "null argument");
    *out = nullptr;
    if (!data || !size) return fail(LP_ERR_ARGUMENT, "no certificate");
    LP_GUARD_BEGIN
    std::string_view t(static_cast<const char*>(data), size);
    std::string pem;
    if (t.find("-----BEGIN CERTIFICATE-----") != std::string_view::npos) {
        pem = pemCertificate(t);
        t = pem;
    }
    auto c = x509::parseCertificate(reinterpret_cast<const uint8_t*>(t.data()), t.size());
    if (!c) return fail(LP_ERR_FORMAT, "not a certificate");
    auto r = std::make_unique<lp_certificate>();
    r->s = x509::summarize(*c);
    *out = r.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_certificate_close(lp_certificate* c) { delete c; }

void lp_certificate_info_init(lp_certificate_info* info) {
    if (!info) return;
    std::memset(info, 0, sizeof *info);
    info->size = sizeof *info;
    info->key_type = -1;
}

lp_status lp_certificate_get_info(const lp_certificate* c, lp_certificate_info* o) {
    if (!c || !sized(o)) return fail(LP_ERR_ARGUMENT, "null argument or info size too small");
    const x509::Summary& s = c->s;
    o->subject = s.subject.c_str();
    o->issuer = s.issuer.c_str();
    o->common_name = s.commonName.c_str();
    o->issuer_common_name = s.issuerCommonName.c_str();
    o->given_name = s.givenName.c_str();
    o->surnames = s.surnames.c_str();
    o->tax_id = s.taxId.c_str();
    o->organization = s.organization.c_str();
    o->organization_id = s.organizationId.c_str();
    o->email = s.email.c_str();
    o->serial = s.serial.c_str();
    o->not_before = s.notBefore, o->not_after = s.notAfter;
    o->has_key_usage = s.hasKeyUsage;
    o->key_usage = s.keyUsage;
    o->is_ca = s.isCa;
    o->self_signed = s.selfSigned;
    o->key_type = s.key == x509::Summary::Rsa ? LP_SIGN_RSA : s.key == x509::Summary::Ec ? LP_SIGN_ECDSA : -1;
    o->key_bits = s.keyBits;
    o->qualified = s.qualified;
    o->qscd = s.qscd;
    o->qc_types = s.qcTypes;
    o->profile = lp_certificate_profile(s.profile);
    return LP_OK;
}

// ---------------------------------------------------------------- validation data (PAdES B-LT)

struct lp_validation {
    struct Cert {
        std::shared_ptr<const x509::Certificate> c;
        bool inFile = false;  // already in the document's security store
    };
    std::vector<Cert> certs;
    struct Ocsp {
        std::shared_ptr<ocsp::Response> r;
        bool inFile = false;
    };
    std::vector<Ocsp> ocsps;
    struct Crl {
        std::shared_ptr<const x509::Crl> c;
        bool inFile = false;
    };
    std::vector<Crl> crls;
    struct Need {
        int kind;
        int cert;
    };
    std::vector<Need> needs;
};

extern "C++" {
namespace {

constexpr size_t kMaxValidationItems = 1024;
constexpr std::string_view kOcspNoCheck = "1.3.6.1.5.5.7.48.1.5";

// Adds a certificate unless known; its index, or -1 when there is no room.
int addValidationCert(lp_validation& v, std::shared_ptr<const x509::Certificate> c, bool inFile) {
    for (size_t i = 0; i < v.certs.size(); ++i)
        if (v.certs[i].c->encoding == c->encoding) {
            v.certs[i].inFile |= inFile;
            return int(i);
        }
    if (v.certs.size() >= kMaxValidationItems) return -1;
    v.certs.push_back({std::move(c), inFile});
    return int(v.certs.size() - 1);
}

int issuerOf(const lp_validation& v, size_t i) {
    const x509::Certificate& c = *v.certs[i].c;
    for (size_t j = 0; j < v.certs.size(); ++j) {
        const x509::Certificate& k = *v.certs[j].c;
        if (j == i || !(k.subject == c.issuer)) continue;
        if (!c.authorityKeyId.empty() && !k.subjectKeyId.empty() && c.authorityKeyId != k.subjectKeyId) continue;
        return int(j);
    }
    return -1;
}

// Whether the store has the revocation status of certificate i (its issuer j, or -1).
bool revocationKnown(const lp_validation& v, size_t i, int j) {
    const x509::Certificate& c = *v.certs[i].c;
    for (const auto& o : v.ocsps)
        for (const ocsp::SingleResponse& r : o.r->responses)
            if (j >= 0 ? r.id.names(c, *v.certs[size_t(j)].c) : r.id.serial == c.serial) return true;
    for (const auto& l : v.crls)
        if (l.c->issuer == c.issuer) return true;
    return false;
}

void computeNeeds(lp_validation& v) {
    v.needs.clear();
    for (size_t i = 0; i < v.certs.size(); ++i) {
        const x509::Certificate& c = *v.certs[i].c;
        if (c.selfIssued()) continue;  // a trust anchor
        const int j = issuerOf(v, i);
        if (j < 0) v.needs.push_back({LP_NEED_ISSUER, int(i)});
        if (!c.extension(kOcspNoCheck) && !revocationKnown(v, i, j)) v.needs.push_back({LP_NEED_REVOCATION, int(i)});
    }
}

// What 'data' is, added: LP_OK, LP_ERR_FORMAT when it is not a certificate, OCSP response or CRL, LP_ERR_ARGUMENT
// when it answers nothing needed (with 'inFile', from the store: always kept).
lp_status addValidationItem(lp_validation& v, const uint8_t* p, size_t n, bool inFile) {
    std::string pem;
    if (n > 10 && std::string_view(reinterpret_cast<const char*>(p), n).find("-----BEGIN CERTIFICATE-----") !=
                      std::string_view::npos) {
        pem = pemCertificate(std::string_view(reinterpret_cast<const char*>(p), n));
        p = reinterpret_cast<const uint8_t*>(pem.data());
        n = pem.size();
    }
    if (auto c = x509::parseCertificate(p, n)) {
        if (!inFile) {
            // useful when it issues a certificate known and is not known itself
            bool issues = false;
            for (const auto& k : v.certs)
                issues |= k.c->issuer == c->subject && k.c->encoding != c->encoding &&
                          (k.c->authorityKeyId.empty() || c->subjectKeyId.empty() || k.c->authorityKeyId == c->subjectKeyId);
            for (const auto& k : v.certs)
                if (k.c->encoding == c->encoding) issues = false;
            if (!issues) return fail(LP_ERR_ARGUMENT, "the certificate issues none of those needed");
        }
        if (addValidationCert(v, std::move(c), inFile) < 0) return fail(LP_ERR_ARGUMENT, "too many certificates");
        return LP_OK;
    }
    auto o = std::make_shared<ocsp::Response>();
    if (ocsp::parseResponse(p, n, *o) || (inFile && ocsp::parseResponse(p, n, *o, true))) {
        if (o->status != 0 || o->basic.empty() || o->responses.empty())
            return fail(LP_ERR_ARGUMENT, "the OCSP response is not a successful one");
        if (!inFile) {
            bool answers = false;
            for (const lp_validation::Need& nd : v.needs)
                if (nd.kind == LP_NEED_REVOCATION) {
                    const int j = issuerOf(v, size_t(nd.cert));
                    for (const ocsp::SingleResponse& r : o->responses)
                        answers |= j >= 0 ? r.id.names(*v.certs[size_t(nd.cert)].c, *v.certs[size_t(j)].c)
                                          : r.id.serial == v.certs[size_t(nd.cert)].c->serial;
                }
            if (!answers) return fail(LP_ERR_ARGUMENT, "the OCSP response is for other certificates");
        }
        if (v.ocsps.size() >= kMaxValidationItems) return fail(LP_ERR_ARGUMENT, "too many OCSP responses");
        for (const auto& c : o->certificates) addValidationCert(v, c, inFile);  // the responder's
        v.ocsps.push_back({std::move(o), inFile});
        return LP_OK;
    }
    if (auto l = x509::parseCrl(p, n)) {
        if (!inFile) {
            bool answers = false;
            for (const lp_validation::Need& nd : v.needs)
                answers |= nd.kind == LP_NEED_REVOCATION && v.certs[size_t(nd.cert)].c->issuer == l->issuer;
            if (!answers) return fail(LP_ERR_ARGUMENT, "the CRL is from another issuer");
        }
        for (const auto& k : v.crls)
            if (k.c->encoding == l->encoding) return LP_OK;
        if (v.crls.size() >= kMaxValidationItems) return fail(LP_ERR_ARGUMENT, "too many CRLs");
        v.crls.push_back({std::move(l), inFile});
        return LP_OK;
    }
    return fail(LP_ERR_FORMAT, "not a certificate, an OCSP response or a CRL");
}

void copyField(char* dst, size_t cap, const std::string& v) {
    size_t k = std::min(cap - 1, v.size());
    while (k > 0 && k < v.size() && (uint8_t(v[k]) & 0xc0) == 0x80) --k;  // whole UTF-8 sequences
    std::memcpy(dst, v.data(), k);
    dst[k] = 0;
}

}  // namespace
}  // extern "C++"

extern "C++" {
namespace leyenda::capi {

lp_validation* validationFor(const std::vector<der::Bytes>& certificates, const std::vector<der::Bytes>& held) {
    auto v = std::make_unique<lp_validation>();
    for (const der::Bytes& h : held) (void)addValidationItem(*v, h.data(), h.size(), true);
    for (const der::Bytes& e : certificates)
        if (auto c = x509::parseCertificate(e.data(), e.size())) addValidationCert(*v, std::move(c), false);
    computeNeeds(*v);
    return v.release();
}

void validationItems(const lp_validation* v, std::vector<der::Bytes>& certificates, std::vector<der::Bytes>& ocsps,
                     std::vector<der::Bytes>& crls) {
    for (const auto& c : v->certs) certificates.push_back(c.c->encoding);
    for (const auto& o : v->ocsps) ocsps.push_back(o.r->encoding);
    for (const auto& l : v->crls) crls.push_back(l.c->encoding);
}

}  // namespace leyenda::capi
}  // extern "C++"

void lp_validation_need_init(lp_validation_need* n) {
    if (!n) return;
    std::memset(n, 0, sizeof *n);
    n->size = sizeof *n;
    n->certificate = -1;
}

lp_status lp_document_validation_begin(lp_document* d, lp_validation** out) {
    if (out) *out = nullptr;
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto v = std::make_unique<lp_validation>();
    std::shared_lock<std::shared_mutex> lk(d->use);
    Document& doc = *d->doc;
    // the store already in the file
    if (const Dict* cat = doc.catalog())
        if (const Obj* dso = cat->get("DSS"))
            if (const Dict* dss = doc.dictOf(*dso))
                for (const char* key : {"Certs", "OCSPs", "CRLs"}) {
                    const Obj* ao = dss->get(key);
                    const Obj a = ao ? doc.resolve(*ao) : Obj();
                    if (a.t != ObjType::Arr) continue;
                    for (size_t i = 0; i < a.a->v.size() && i < kMaxValidationItems; ++i) {
                        const Obj st = doc.resolve(a.a->v[i]);
                        std::vector<uint8_t> b;
                        if (st.t != ObjType::Strm || !doc.decode(st.s, b) || b.empty()) continue;
                        (void)addValidationItem(*v, b.data(), b.size(), true);
                    }
                }
    for (const SignatureInfo& x : readSignatures(doc).signatures) {
        if (!x.isSigned) continue;
        for (const auto* list : {&x.certificates, &x.timestampCertificates})
            for (const std::string& e : *list)
                if (auto c = x509::parseCertificate(reinterpret_cast<const uint8_t*>(e.data()), e.size()))
                    addValidationCert(*v, std::move(c), false);
    }
    computeNeeds(*v);
    *out = v.release();
    return LP_OK;
    LP_GUARD_END
}

int lp_validation_certificate_count(const lp_validation* v) { return v ? int(v->certs.size()) : 0; }

int64_t lp_validation_certificate(const lp_validation* v, int i, void* buf, size_t cap) {
    if (!v || i < 0 || size_t(i) >= v->certs.size()) return -1;
    const der::Bytes& e = v->certs[size_t(i)].c->encoding;
    if (buf && cap) std::memcpy(buf, e.data(), std::min(cap, e.size()));
    return int64_t(e.size());
}

int lp_validation_need_count(const lp_validation* v) { return v ? int(v->needs.size()) : 0; }

lp_status lp_validation_get_need(const lp_validation* v, int i, lp_validation_need* out) {
    if (!v || !out || out->size < sizeof *out) return fail(LP_ERR_ARGUMENT, "null argument or need size too small");
    if (i < 0 || size_t(i) >= v->needs.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const lp_validation::Need& n = v->needs[size_t(i)];
    const x509::Certificate& c = *v->certs[size_t(n.cert)].c;
    out->kind = n.kind;
    out->certificate = n.cert;
    std::string cn = c.subject.get("2.5.4.3");
    if (cn.empty()) cn = c.subject.toString();
    copyField(out->subject, sizeof out->subject, cn);
    auto first = [](const std::vector<std::string>& urls) {
        for (const std::string& u : urls)
            if (u.compare(0, 7, "http://") == 0 || u.compare(0, 8, "https://") == 0) return u;
        return std::string();
    };
    copyField(out->ocsp_url, sizeof out->ocsp_url, n.kind == LP_NEED_REVOCATION ? first(c.ocspUrls) : "");
    copyField(out->crl_url, sizeof out->crl_url, n.kind == LP_NEED_REVOCATION ? first(c.crlUrls) : "");
    copyField(out->issuer_url, sizeof out->issuer_url, n.kind == LP_NEED_ISSUER ? first(c.caIssuerUrls) : "");
    return LP_OK;
}

int64_t lp_validation_request(const lp_validation* v, int i, void* buf, size_t cap) {
    if (!v || i < 0 || size_t(i) >= v->needs.size() || v->needs[size_t(i)].kind != LP_NEED_REVOCATION) return -1;
    try {
        const size_t c = size_t(v->needs[size_t(i)].cert);
        const int j = issuerOf(*v, c);
        if (j < 0) return -1;
        const der::Bytes r = ocsp::request({ocsp::certId(*v->certs[c].c, *v->certs[size_t(j)].c)});
        if (buf && cap) std::memcpy(buf, r.data(), std::min(cap, r.size()));
        return int64_t(r.size());
    } catch (...) {
        return -1;
    }
}

lp_status lp_validation_add(lp_validation* v, const void* data, size_t size) {
    if (!v || !data || !size || size > (size_t(16) << 20)) return fail(LP_ERR_ARGUMENT, "null argument or no data");
    LP_GUARD_BEGIN
    lp_status st = addValidationItem(*v, static_cast<const uint8_t*>(data), size, false);
    if (st == LP_OK) computeNeeds(*v);
    return st;
    LP_GUARD_END
}

lp_status lp_validation_apply(lp_validation* v, lp_document* d) {
    if (!v || !d) return fail(LP_ERR_ARGUMENT, "null argument");
    bool any = false;
    for (const auto& c : v->certs) any |= !c.inFile;
    for (const auto& o : v->ocsps) any |= !o.inFile;
    for (const auto& l : v->crls) any |= !l.inFile;
    if (!any) return fail(LP_ERR_ARGUMENT, "nothing to add to the document's security store");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    if (const char* why = notEditable(d)) return fail(LP_ERR_READ_ONLY, why);
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        const Obj* rootRef = doc.trailer().t == ObjType::Dct ? doc.trailer().d->get("Root") : nullptr;
        const Dict* cat = doc.catalog();
        if (!cat || !rootRef || rootRef->t != ObjType::Ref) return fail(LP_ERR_FORMAT, "the document has no catalog");
        EditStep step(d, {});
        std::pmr::memory_resource* mr = doc.arena();
        const Obj* dso = cat->get("DSS");
        const Dict* old = dso ? doc.dictOf(*dso) : nullptr;
        Dict* dss = newDict(mr);
        if (old) dss->v.assign(old->v.begin(), old->v.end());
        dictSet(*dss, "Type", makeName("DSS", mr));
        auto append = [&](const char* key, const std::vector<const der::Bytes*>& items) {
            if (items.empty()) return;
            Array* a = newArray(mr);
            if (const Obj* ao = old ? old->get(key) : nullptr) {
                const Obj prev = doc.resolve(*ao);
                if (prev.t == ObjType::Arr) a->v.assign(prev.a->v.begin(), prev.a->v.end());
            }
            for (const der::Bytes* b : items) {
                Dict* sd = newDict(mr);
                auto* data = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(b->size(), 1), 1));
                std::memcpy(data, b->data(), b->size());
                const uint32_t n = doc.newObjectNumber();
                doc.setObject(n, makeStream(sd, data, b->size(), mr));
                a->v.push_back(makeRef(n, 0));
            }
            dictSet(*dss, key, makeArray(a));
        };
        std::vector<const der::Bytes*> certs, ocsps, crls;
        for (const auto& c : v->certs)
            if (!c.inFile) certs.push_back(&c.c->encoding);
        for (const auto& o : v->ocsps)
            if (!o.inFile) ocsps.push_back(&o.r->encoding);
        for (const auto& l : v->crls)
            if (!l.inFile) crls.push_back(&l.c->encoding);
        append("Certs", certs);
        append("OCSPs", ocsps);
        append("CRLs", crls);
        const uint32_t dssNum = doc.newObjectNumber();
        doc.setObject(dssNum, makeDict(dss));
        Dict* c = newDict(mr);
        c->v.assign(cat->v.begin(), cat->v.end());
        dictSet(*c, "DSS", makeRef(dssNum, 0));
        // the PAdES extension (ISO 32000-1 documents; ETSI EN 319 142-1 5.4.2)
        const Obj* eo = cat->get("Extensions");
        const Dict* ext = eo ? doc.dictOf(*eo) : nullptr;
        if (!ext || !ext->get("ESIC")) {
            Dict* ne = newDict(mr);
            if (ext) ne->v.assign(ext->v.begin(), ext->v.end());
            Dict* esic = newDict(mr);
            dictSet(*esic, "BaseVersion", makeName("1.7", mr));
            dictSet(*esic, "ExtensionLevel", makeInt(5));
            dictSet(*ne, "ESIC", makeDict(esic));
            dictSet(*c, "Extensions", makeDict(ne));
        }
        doc.setObject(rootRef->ref.num, makeDict(c));
        step.commit();
    }
    for (auto& c : v->certs) c.inFile = true;
    for (auto& o : v->ocsps) o.inFile = true;
    for (auto& l : v->crls) l.inFile = true;
    d->gen.fetch_add(1, std::memory_order_acq_rel);
    d->dirty.store(true, std::memory_order_release);
    return LP_OK;
    LP_GUARD_END
}

void lp_validation_close(lp_validation* v) { delete v; }

// ---------------------------------------------------------------- revisions

lp_status lp_document_revisions(lp_document* d, lp_revisions** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto r = std::make_unique<lp_revisions>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        if (!d->doc->repaired())
            for (const Document::Revision& v : d->doc->revisions()) {
                lp_revision x;
                lp_revision_init(&x);
                x.length = v.end;
                for (const Document::RevisionEntry& e : v.entries) ++(e.type == 0 ? x.freed : x.objects);
                r->r.push_back(x);
            }
    }
    *out = r.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_revisions_close(lp_revisions* r) { delete r; }

int lp_revisions_count(const lp_revisions* r) { return r ? int(r->r.size()) : 0; }

void lp_revision_init(lp_revision* x) {
    if (!x) return;
    std::memset(x, 0, sizeof *x);
    x->size = sizeof *x;
}

lp_status lp_revisions_get(const lp_revisions* r, int i, lp_revision* out) {
    if (!r || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or revision size too small");
    if (i < 0 || size_t(i) >= r->r.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const lp_revision& x = r->r[size_t(i)];
    out->length = x.length;
    out->objects = x.objects;
    out->freed = x.freed;
    return LP_OK;
}

lp_status lp_document_open_revision(lp_document* d, int i, const char* password, lp_document** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    uint64_t end = 0;
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        const auto& revs = d->doc->revisions();
        if (d->doc->repaired() || i < 0 || size_t(i) >= revs.size()) return fail(LP_ERR_ARGUMENT, "no such revision");
        end = revs[size_t(i)].end;
    }
    return openSource(d->ctx, std::make_unique<PrefixSource>(d, size_t(end)), password, out, nullptr, d->strict.load(), d->compat.load(), d->pointBytes.load(), d->pointWork.load());
    LP_GUARD_END
}

// ---------------------------------------------------------------- page structure

const char* lp_text_font(const lp_text* t, int font, uint32_t* style) {
    if (!t || font < 0 || size_t(font) >= t->t->fonts().size()) return nullptr;
    const TextSink::Font& f = t->t->fonts()[size_t(font)];
    if (style) {
        *style = (f.style & FontProgram::kBold ? LP_FONT_BOLD : 0) | (f.style & FontProgram::kItalic ? LP_FONT_ITALIC : 0) |
                 (f.style & FontProgram::kMono ? LP_FONT_MONO : 0) | (f.style & FontProgram::kSerif ? LP_FONT_SERIF : 0);
    }
    return f.name.c_str();
}

int lp_text_block_count(const lp_text* t) {
    const Layout* l = t ? layoutOf(t) : nullptr;
    return l ? int(l->blocks().size()) : 0;
}

void lp_text_block_init(lp_text_block* b) {
    if (!b) return;
    std::memset(b, 0, sizeof *b);
    b->size = sizeof *b;
}

lp_status lp_text_get_block(const lp_text* t, int i, lp_text_block* out) {
    if (!t || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or block size too small");
    const Layout* l = layoutOf(t);
    if (!l || i < 0 || size_t(i) >= l->blocks().size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    static const lp_block_kind kKinds[] = {LP_BLOCK_PARAGRAPH, LP_BLOCK_HEADING, LP_BLOCK_LIST_ITEM, LP_BLOCK_CAPTION,
                                           LP_BLOCK_HEADER,    LP_BLOCK_FOOTER,  LP_BLOCK_TABLE_CELL};
    const LayoutBlock& b = l->blocks()[size_t(i)];
    out->kind = kKinds[b.kind];
    out->level = b.level;
    out->first = int(b.first);
    out->count = int(b.count);
    out->x0 = b.bbox[0], out->y0 = b.bbox[1], out->x1 = b.bbox[2], out->y1 = b.bbox[3];
    out->font_size = b.size;
    out->bold = b.bold;
    out->italic = b.italic;
    out->table = b.table;
    out->row = b.row;
    out->col = b.col;
    out->element = b.element;
    out->rtl = b.rtl;
    return LP_OK;
}

size_t lp_text_plain(const lp_text* t, int i, int count, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!inRange(t, i) || count <= 0) return 0;
    try {
        const Layout* l = layoutOf(t);
        return l ? copyOut(l->text(uint32_t(i), uint32_t(count)), buf, cap) : 0;
    } catch (...) {
        return 0;
    }
}

size_t lp_text_markdown(const lp_text* t, uint32_t flags, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!t) return 0;
    try {
        const Layout* l = layoutOf(t);
        return l ? copyOut(l->markdown(flags & LP_MARKDOWN_HEADERS_FOOTERS), buf, cap) : 0;
    } catch (...) {
        return 0;
    }
}

size_t lp_text_json(const lp_text* t, char* buf, size_t cap) {
    if (cap && buf) buf[0] = 0;
    if (!t) return 0;
    try {
        const Layout* l = layoutOf(t);
        return l ? copyOut(l->json(t->page), buf, cap) : 0;
    } catch (...) {
        return 0;
    }
}


size_t lp_text_snippet(const lp_text* t, int i, int count, int context, char* buf, size_t cap, int* mo, int* ml) {
    if (cap && buf) buf[0] = 0;
    if (mo) *mo = 0;
    if (ml) *ml = 0;
    if (!inRange(t, i) || count < 0) return 0;
    try {
        size_t at = 0, len = 0;
        const std::string s = t->t->snippet(size_t(i), size_t(count), size_t(std::max(0, context)), at, len);
        if (mo) *mo = int(at);
        if (ml) *ml = int(len);
        return copyOut(s, buf, cap);
    } catch (...) {
        return 0;
    }
}


int lp_text_find_mcid(const lp_text* t, int mcid, int start, int* first, int* count) {
    if (!t || mcid < 0) return 0;
    const auto& ch = t->t->chars();
    size_t i = size_t(std::max(0, start));
    while (i < ch.size() && ch[i].mcid != mcid) ++i;
    if (i >= ch.size()) return 0;
    size_t j = i;
    while (j < ch.size() && (ch[j].mcid == mcid || ((ch[j].flags & kTextSynthetic) && j + 1 < ch.size() &&
                                                   ch[j + 1].mcid == mcid)))
        ++j;
    if (first) *first = int(i);
    if (count) *count = int(j - i);
    return 1;
}

// ---------------------------------------------------------------- logical structure

lp_status lp_document_structure(lp_document* d, lp_structure** out) {
    if (!d || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    auto s = std::make_unique<lp_structure>();
    {
        std::shared_lock<std::shared_mutex> lk(d->use);
        s->s = readStructure(*d->doc);
    }
    *out = s.release();
    return LP_OK;
    LP_GUARD_END
}

void lp_structure_close(lp_structure* s) { delete s; }
int lp_structure_marked(const lp_structure* s) { return s && s->s.marked; }
int lp_structure_count(const lp_structure* s) { return s ? int(s->s.elements.size()) : 0; }

void lp_struct_element_init(lp_struct_element* e) {
    if (!e) return;
    std::memset(e, 0, sizeof *e);
    e->size = sizeof *e;
}

lp_status lp_structure_get(const lp_structure* s, int i, lp_struct_element* out) {
    if (!s || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or element size too small");
    if (i < 0 || size_t(i) >= s->s.elements.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const StructElement& e = s->s.elements[size_t(i)];
    out->type = e.type.c_str();
    out->role = e.role.c_str();
    out->title = e.title.c_str();
    out->alt = e.alt.c_str();
    out->actual_text = e.actualText.c_str();
    out->expansion = e.expansion.c_str();
    out->id = e.id.c_str();
    out->lang = e.lang.c_str();
    out->parent = e.parent;
    out->depth = e.depth;
    out->page = e.page;
    out->item_count = int(e.itemCount);
    out->has_bbox = e.hasBBox;
    out->x0 = e.bbox[0], out->y0 = e.bbox[1], out->x1 = e.bbox[2], out->y1 = e.bbox[3];
    return LP_OK;
}

void lp_struct_item_init(lp_struct_item* it) {
    if (!it) return;
    std::memset(it, 0, sizeof *it);
    it->size = sizeof *it;
}

lp_status lp_structure_get_item(const lp_structure* s, int el, int i, lp_struct_item* out) {
    if (!s || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or item size too small");
    if (el < 0 || size_t(el) >= s->s.elements.size()) return fail(LP_ERR_ARGUMENT, "element out of range");
    const StructElement& e = s->s.elements[size_t(el)];
    if (i < 0 || uint32_t(i) >= e.itemCount) return fail(LP_ERR_ARGUMENT, "index out of range");
    const StructItem& x = s->s.items[e.firstItem + uint32_t(i)];
    out->kind = x.kind == StructItem::Element ? LP_STRUCT_ELEMENT
                : x.kind == StructItem::Content ? LP_STRUCT_CONTENT
                                                : LP_STRUCT_OBJECT;
    out->element = x.element;
    out->page = x.page;
    out->mcid = x.mcid;
    out->in_form = x.inForm;
    out->object = x.obj;
    return LP_OK;
}


void lp_chunk_options_init(lp_chunk_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
}

lp_status lp_document_chunks(lp_document* d, const lp_chunk_options* o, int first, int last, lp_chunk_found found,
                             void* user, lp_cancel* cancel) {
    if (!d || !found) return fail(LP_ERR_ARGUMENT, "null argument");
    if (o && !sized(o)) return fail(LP_ERR_ARGUMENT, "options size too small");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    Chunker::Options co;
    if (o) {
        co.sections = o->mode == LP_CHUNK_SECTIONS;
        co.maxChars = o->max_chars > 0 ? size_t(o->max_chars) : 0;
        co.markdown = o->markdown != 0;
        co.headersAndFooters = o->headers_footers != 0;
    }
    static const lp_block_kind kKinds[] = {LP_BLOCK_PARAGRAPH, LP_BLOCK_HEADING, LP_BLOCK_LIST_ITEM, LP_BLOCK_CAPTION,
                                           LP_BLOCK_HEADER,    LP_BLOCK_FOOTER,  LP_BLOCK_TABLE_CELL};
    Chunker ch(co, [&](const Chunk& c) {
        lp_chunk out;
        std::memset(&out, 0, sizeof out);
        out.size = sizeof out;
        out.text = c.text.c_str();
        out.headings = c.headings.c_str();
        out.kind = c.kind >= 0 && c.kind < 7 ? int(kKinds[c.kind]) : -1;
        out.level = c.level;
        out.first_page = c.firstPage;
        out.first_char = int(c.firstChar);
        out.last_page = c.lastPage;
        out.end_char = int(c.endChar);
        out.continued = c.continued;
        return found(user, &out) == 0;
    });
    const int n = int(std::min<size_t>(d->doc->pageCount(), INT32_MAX));
    if (last < 0 || last >= n) last = n - 1;
    for (int p = std::max(0, first); p <= last; ++p) {
        if (cancel && cancel->fired.load()) return fail(LP_ERR_CANCELLED, "cancelled");
        TextSink sink;
        PageDL pd;
        Page page;
        {
            std::shared_lock<std::shared_mutex> lk(d->use);
            page = d->doc->page(size_t(p));
            if (!page.dict) continue;
            InterpOptions io;
            io.fonts = d->fonts.get();
            io.images = nullptr;  // text only
            io.color = d->color.get();
            io.compact = true;
            io.cancel = cancel ? &cancel->fired : nullptr;
            io.text = &sink;
            io.strict = d->strict.load();
            io.defaultColorSpaces = !(d->compat.load() & LP_COMPAT_IGNORE_DEFAULT_COLORSPACES);
            if (!interpretPage(*d->doc, page, pd, io)) return fail(LP_ERR_CANCELLED, "cancelled");
        }
        TextPage tp(sink, &pd.ocgHidden);
        Layout lay(tp, page.box, page.rotate, tagsOf(d, p));
        if (!ch.page(p, lay)) return LP_OK;
    }
    ch.finish();
    return LP_OK;
    LP_GUARD_END
}

}  // extern "C"

namespace leyenda::capi {
void retainDocument(lp_document* d) { d->refs.fetch_add(1); }
void releaseDocument(lp_document* d) { docRelease(d); }
DiskCache* diskCacheOf(lp_document* d) { return d->ctx->disk.get(); }
const std::string& fontDirOf(lp_document* d) { return d->ctx->fontDir; }
const std::string& fontsIdOf(lp_document* d) { return d->ctx->fontsId; }
}  // namespace leyenda::capi

// ---- OCR text layer ---------------------------------------------------------------------------------------------

struct lp_ocr_sink {
    struct Word {
        std::string text;
        double q[8];
        float confidence;
    };
    std::vector<Word> words;
};

void lp_ocr_word_init(lp_ocr_word* w) {
    if (!w) return;
    std::memset(w, 0, sizeof *w);
    w->size = sizeof *w;
    w->confidence = -1;
}

void lp_ocr_provider_init(lp_ocr_provider* p) {
    if (!p) return;
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
}

void lp_ocr_options_init(lp_ocr_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->resolution = 300.0 / 72;
    o->pages = LP_OCR_SCANS;
    o->clean = 1;
}

void lp_ocr_info_init(lp_ocr_info* i) {
    if (!i) return;
    std::memset(i, 0, sizeof *i);
    i->size = sizeof *i;
}

lp_status lp_ocr_sink_add_word(lp_ocr_sink* s, const lp_ocr_word* w) {
    if (!s || !w || w->size < sizeof(lp_ocr_word) || !w->text) return fail(LP_ERR_ARGUMENT, "null argument or word size too small");
    for (double v : w->quad)
        if (!std::isfinite(v) || std::fabs(v) > 1e7) return fail(LP_ERR_ARGUMENT, "quad corners must be finite");
    LP_GUARD_BEGIN
    lp_ocr_sink::Word x;
    x.text = w->text;
    if (x.text.size() > 4096) return fail(LP_ERR_ARGUMENT, "word longer than 4096 bytes");
    std::memcpy(x.q, w->quad, sizeof x.q);
    x.confidence = std::isfinite(w->confidence) ? w->confidence : -1.f;
    s->words.push_back(std::move(x));
    return LP_OK;
    LP_GUARD_END
}

extern "C++" {
namespace {

constexpr const char* kOcrFont = "LPOcr";

// UTF-8 to UTF-16 code units; invalid bytes become U+FFFD.
std::u16string utf16Of(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0xfffd;
        int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + size_t(n) > s.size()) {
            ++i;
        } else {
            cp = n == 1 ? c : n == 2 ? c & 0x1f : n == 3 ? c & 0x0f : c & 0x07;
            bool ok = true;
            for (int k = 1; k < n; ++k) {
                const unsigned char d = static_cast<unsigned char>(s[i + size_t(k)]);
                ok = ok && (d >> 6) == 2;
                cp = (cp << 6) | (d & 0x3f);
            }
            if (!ok || cp > 0x10ffff || (cp >= 0xd800 && cp < 0xe000)) cp = 0xfffd;
            i += ok ? size_t(n) : 1;
        }
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out += char16_t(0xd800 + (cp >> 10));
            out += char16_t(0xdc00 + (cp & 0x3ff));
        } else if (cp >= 0x20 || cp == 0x09) {
            out += char16_t(cp);
        }
    }
    return out;
}

void putNum(std::string& out, double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", std::fabs(v) < 5e-4 ? 0.0 : v);
    std::string t = b;
    while (!t.empty() && t.back() == '0') t.pop_back();
    if (!t.empty() && t.back() == '.') t.pop_back();
    out += t;
    out += ' ';
}

Obj flateStream(const std::string& data, std::pmr::memory_resource* mr) {
    struct Free {
        void operator()(libdeflate_compressor* c) const { libdeflate_free_compressor(c); }
    };
    std::unique_ptr<libdeflate_compressor, Free> c(libdeflate_alloc_compressor(6));
    if (!c) throw std::bad_alloc();
    const size_t bound = libdeflate_zlib_compress_bound(c.get(), data.size());
    auto* buf = static_cast<uint8_t*>(mr->allocate(std::max<size_t>(bound, 1), 1));
    const size_t n = libdeflate_zlib_compress(c.get(), data.data(), data.size(), buf, bound);
    Dict* d = newDict(mr);
    if (n == 0) {
        std::memcpy(buf, data.data(), data.size());
        return makeStream(d, buf, data.size(), mr);
    }
    dictSet(*d, "Filter", makeName("FlateDecode", mr));
    return makeStream(d, buf, n, mr);
}

// The layer's font: no glyph of its own (the text is invisible), every code two bytes, the code its UTF-16 unit.
uint32_t ocrFont(Document& doc) {
    std::pmr::memory_resource* mr = doc.arena();
    std::string cmap =
        "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
        "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
        "/CMapName /Adobe-Identity-UCS def\n/CMapType 2 def\n"
        "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n";
    for (int block = 0; block < 256; block += 100) {
        const int n = std::min(100, 256 - block);
        cmap += std::to_string(n) + " beginbfrange\n";
        for (int k = block; k < block + n; ++k) {
            char b[40];
            std::snprintf(b, sizeof b, "<%02X00> <%02XFF> <%02X00>\n", k, k, k);
            cmap += b;
        }
        cmap += "endbfrange\n";
    }
    cmap += "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
    const uint32_t cmapNum = doc.newObjectNumber();
    doc.setObject(cmapNum, flateStream(cmap, mr));

    Dict* fd = newDict(mr);
    dictSet(*fd, "Type", makeName("FontDescriptor", mr));
    dictSet(*fd, "FontName", makeName("LeyendaOcrGlyphless", mr));
    dictSet(*fd, "Flags", makeInt(4));
    dictSet(*fd, "FontBBox", numArray({0, -200, 500, 800}, mr));
    dictSet(*fd, "ItalicAngle", makeInt(0));
    dictSet(*fd, "Ascent", makeInt(800));
    dictSet(*fd, "Descent", makeInt(-200));
    dictSet(*fd, "CapHeight", makeInt(700));
    dictSet(*fd, "StemV", makeInt(80));
    const uint32_t fdNum = doc.newObjectNumber();
    doc.setObject(fdNum, makeDict(fd));

    Dict* si = newDict(mr);
    dictSet(*si, "Registry", makeString("Adobe", mr));
    dictSet(*si, "Ordering", makeString("Identity", mr));
    dictSet(*si, "Supplement", makeInt(0));
    Dict* cid = newDict(mr);
    dictSet(*cid, "Type", makeName("Font", mr));
    dictSet(*cid, "Subtype", makeName("CIDFontType2", mr));
    dictSet(*cid, "BaseFont", makeName("LeyendaOcrGlyphless", mr));
    dictSet(*cid, "CIDSystemInfo", makeDict(si));
    dictSet(*cid, "FontDescriptor", makeRef(fdNum, 0));
    dictSet(*cid, "DW", makeInt(500));
    dictSet(*cid, "CIDToGIDMap", makeName("Identity", mr));
    Array* desc = newArray(mr);
    desc->v.push_back(makeDict(cid));

    Dict* f = newDict(mr);
    dictSet(*f, "Type", makeName("Font", mr));
    dictSet(*f, "Subtype", makeName("Type0", mr));
    dictSet(*f, "BaseFont", makeName("LeyendaOcrGlyphless", mr));
    dictSet(*f, "Encoding", makeName("Identity-H", mr));
    dictSet(*f, "DescendantFonts", makeArray(desc));
    dictSet(*f, "ToUnicode", makeRef(cmapNum, 0));
    const uint32_t n = doc.newObjectNumber();
    doc.setObject(n, makeDict(f));
    return n;
}

// The page's layer record: /PieceInfo /LeyendaPDF /Private /OCR; null when none.
const Dict* ocrRecord(Document& doc, const Dict* page) {
    const Obj* pi = page ? page->get("PieceInfo") : nullptr;
    const Dict* pid = pi ? doc.dictOf(*pi) : nullptr;
    const Obj* app = pid ? pid->get("LeyendaPDF") : nullptr;
    const Dict* ad = app ? doc.dictOf(*app) : nullptr;
    const Obj* pr = ad ? ad->get("Private") : nullptr;
    const Dict* prd = pr ? doc.dictOf(*pr) : nullptr;
    const Obj* o = prd ? prd->get("OCR") : nullptr;
    return o ? doc.dictOf(*o) : nullptr;
}

// A copy of the page dictionary as it was before its layer: /Contents and /Resources put back, the record taken
// out of /PieceInfo. The page itself when it has no layer.
Dict* pageWithoutLayer(Document& doc, const Dict* page) {
    std::pmr::memory_resource* mr = doc.arena();
    Dict* nd = newDict(mr);
    nd->v.assign(page->v.begin(), page->v.end());
    const Dict* rec = ocrRecord(doc, page);
    if (!rec) return nd;
    auto drop = [&](std::string_view key) {
        nd->v.erase(std::remove_if(nd->v.begin(), nd->v.end(), [&](const auto& kv) { return kv.first == key; }),
                    nd->v.end());
    };
    drop("Contents");
    drop("Resources");
    if (const Obj* c = rec->get("Contents")) dictSet(*nd, "Contents", *c);
    if (const Obj* r = rec->get("Resources")) dictSet(*nd, "Resources", *r);
    // /PieceInfo without our entry
    const Obj* pi = page->get("PieceInfo");
    const Dict* pid = pi ? doc.dictOf(*pi) : nullptr;
    drop("PieceInfo");
    if (pid) {
        Dict* np = newDict(mr);
        for (const auto& kv : pid->v)
            if (kv.first != "LeyendaPDF") np->v.push_back(kv);
        if (!np->v.empty()) dictSet(*nd, "PieceInfo", makeDict(np));
    }
    return nd;
}

struct OcrPlaced {
    std::u16string text;
    double tm[6];
    double cy, x, h;  // in the image: centre height, left, height (for reading order)
};

// Words in reading order: lines top to bottom (centres within half a line height), left to right within each.
void readingOrder(std::vector<OcrPlaced>& w) {
    std::sort(w.begin(), w.end(), [](const OcrPlaced& a, const OcrPlaced& b) { return a.cy < b.cy; });
    size_t i = 0;
    while (i < w.size()) {
        size_t j = i + 1;
        double sum = w[i].cy, hs = w[i].h;
        while (j < w.size()) {
            const double mean = sum / double(j - i), mh = hs / double(j - i);
            if (w[j].cy - mean > 0.5 * mh) break;
            sum += w[j].cy, hs += w[j].h, ++j;
        }
        std::sort(w.begin() + long(i), w.begin() + long(j), [](const OcrPlaced& a, const OcrPlaced& b) { return a.x < b.x; });
        i = j;
    }
}

// Writes the layer of one page; with words empty, takes the layer away. Edit lock and saveMu held by the caller.
lp_status writeLayer(lp_document* d, int page, const std::vector<OcrPlaced>* words, const lp_ocr_provider* prov,
                     const lp_ocr_options* o, uint32_t& fontNum) {
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::pmr::memory_resource* mr = doc.arena();
    if (!words && !ocrRecord(doc, pd)) return LP_OK;
    EditStep step(d, {page});
    step.tree = true;  // the page's resources are indexed with the page tree
    Dict* nd = pageWithoutLayer(doc, pd);
    if (words) {
        const Obj* origContents = nd->get("Contents");
        const Obj* origRes = nd->get("Resources");
        // the resources the page draws with now (its own or inherited), with the font added
        const Dict* base = origRes ? doc.dictOf(*origRes) : doc.page(size_t(page)).resources;
        Dict* res = newDict(mr);
        if (base) res->v.assign(base->v.begin(), base->v.end());
        Dict* fonts = newDict(mr);
        if (const Obj* f = base ? base->get("Font") : nullptr)
            if (const Dict* fd = doc.dictOf(*f)) fonts->v.assign(fd->v.begin(), fd->v.end());
        std::string fname = kOcrFont;
        for (int k = 1; fonts->get(fname); ++k) fname = kOcrFont + std::to_string(k);
        if (!fontNum) fontNum = ocrFont(doc);
        dictSet(*fonts, makeKey(fname, mr), makeRef(fontNum, 0));
        dictSet(*res, "Font", makeDict(fonts));

        std::string text = "Q\nBT\n3 Tr\n/" + fname + " 1 Tf\n";
        for (const OcrPlaced& w : *words) {
            for (double v : w.tm) putNum(text, v);
            text += "Tm <";
            char b[8];
            for (char16_t u : w.text) {
                std::snprintf(b, sizeof b, "%04X", unsigned(u));
                text += b;
            }
            text += "> Tj\n";
        }
        text += "ET\n";
        const uint32_t before = doc.newObjectNumber();
        static const char kQ[] = "q\n";
        Dict* qd = newDict(mr);
        auto* qb = static_cast<uint8_t*>(mr->allocate(2, 1));
        std::memcpy(qb, kQ, 2);
        doc.setObject(before, makeStream(qd, qb, 2, mr));
        const uint32_t layer = doc.newObjectNumber();
        doc.setObject(layer, flateStream(text, mr));
        Array* contents = newArray(mr);
        contents->v.push_back(makeRef(before, 0));
        if (origContents) {
            const Obj c = doc.resolve(*origContents);
            if (c.t == ObjType::Arr) contents->v.insert(contents->v.end(), c.a->v.begin(), c.a->v.end());
            else if (origContents->t == ObjType::Ref) contents->v.push_back(*origContents);
        }
        contents->v.push_back(makeRef(layer, 0));

        Dict* rec = newDict(mr);
        dictSet(*rec, "Contents", origContents ? *origContents : makeArray(newArray(mr)));
        if (origRes) dictSet(*rec, "Resources", *origRes);
        dictSet(*rec, "Layer", makeRef(layer, 0));
        dictSet(*rec, "Provider", textObj(prov->name, mr));
        if (prov->version && *prov->version) dictSet(*rec, "Version", textObj(prov->version, mr));
        if (o->languages && *o->languages) dictSet(*rec, "Languages", textObj(o->languages, mr));
        const std::string now = pdfDateNow();
        dictSet(*rec, "Date", makeString(now, mr));
        dictSet(*rec, "Deterministic", makeBool(prov->deterministic != 0));
        dictSet(*rec, "Words", makeInt(int64_t(words->size())));
        dictSet(*rec, "Engine", makeString(std::string("LeyendaPDF ") + lp_version_string(), mr));
        Dict* priv = newDict(mr);
        dictSet(*priv, "OCR", makeDict(rec));
        Dict* app = newDict(mr);
        dictSet(*app, "LastModified", makeString(now, mr));
        dictSet(*app, "Private", makeDict(priv));
        Dict* pi = newDict(mr);
        if (const Obj* old = nd->get("PieceInfo"))
            if (const Dict* od = doc.dictOf(*old)) pi->v.assign(od->v.begin(), od->v.end());
        dictSet(*pi, "LeyendaPDF", makeDict(app));

        dictSet(*nd, "Contents", makeArray(contents));
        dictSet(*nd, "Resources", makeDict(res));
        dictSet(*nd, "PieceInfo", makeDict(pi));
        dictSet(*nd, "LastModified", makeString(now, mr));
    }
    doc.setObject(pref.num, makeDict(nd));
    doc.reindexPages();
    step.commit();
    return LP_OK;
}

bool pageHasOwnText(lp_page* pg) {
    lp_text* t = nullptr;
    if (lp_page_text(pg, &t) != LP_OK || !t) return false;
    const int n = lp_text_count(t);
    lp_text_close(t);
    return n > 0;
}

}  // namespace
}  // extern "C++"

// Words given one box between them (some recognisers give every word its whole line's box): each is given its
// share of that box along the line, by its length and a space after it, so that the words keep their order and
// the gaps between them. Words in a row whose boxes overlap by more than half the narrower one, across and
// along, share a box.
static void spreadSharedBoxes(std::vector<lp_ocr_sink::Word>& w) {
    auto span = [](const double* q, int axis, double& lo, double& hi) {
        lo = std::min({q[axis], q[2 + axis], q[4 + axis], q[6 + axis]});
        hi = std::max({q[axis], q[2 + axis], q[4 + axis], q[6 + axis]});
    };
    auto shared = [&](const double* a, const double* b) {
        for (int axis = 0; axis < 2; ++axis) {
            double a0, a1, b0, b1;
            span(a, axis, a0, a1);
            span(b, axis, b0, b1);
            const double over = std::min(a1, b1) - std::max(a0, b0), narrow = std::min(a1 - a0, b1 - b0);
            if (!(narrow > 0 && over > 0.5 * narrow)) return false;
        }
        return true;
    };
    for (size_t i = 0; i < w.size();) {
        size_t j = i + 1;
        while (j < w.size() && shared(w[i].q, w[j].q)) ++j;
        if (j - i > 1) {
            double tl[2], tr[2], br[2], bl[2];  // the group's box: the first word's
            const double* q = w[i].q;
            tl[0] = q[0], tl[1] = q[1], tr[0] = q[2], tr[1] = q[3], br[0] = q[4], br[1] = q[5], bl[0] = q[6], bl[1] = q[7];
            double total = 0;
            for (size_t k = i; k < j; ++k) total += double(utf16Of(w[k].text).size()) + (k + 1 < j ? 1.0 : 0.0);
            double at = 0;
            for (size_t k = i; k < j; ++k) {
                const double len = double(utf16Of(w[k].text).size());
                const double t0 = total > 0 ? at / total : 0, t1 = total > 0 ? (at + len) / total : 1;
                at += len + 1;
                auto lerp = [](const double* a, const double* b, double t, double* out) {
                    out[0] = a[0] + (b[0] - a[0]) * t, out[1] = a[1] + (b[1] - a[1]) * t;
                };
                double* r = w[k].q;
                lerp(tl, tr, t0, r + 0), lerp(tl, tr, t1, r + 2), lerp(bl, br, t1, r + 4), lerp(bl, br, t0, r + 6);
            }
        }
        i = j;
    }
}

lp_status lp_document_ocr(lp_document* d, int first, int count, const lp_ocr_provider* prov, const lp_ocr_options* o,
                          int* done) {
    lp_ocr_options def;
    lp_ocr_options_init(&def);
    if (!o) o = &def;
    if (done) *done = 0;
    if (!d || !prov || prov->size < sizeof(lp_ocr_provider) || !prov->recognise || !prov->name || !*prov->name ||
        !sized(o) || count < 0 || first < 0)
        return fail(LP_ERR_ARGUMENT, "null argument, no recogniser or name, or bad page range");
    if (!(o->resolution >= 1 - 1e-9 && o->resolution <= 600.0 / 72 + 1e-9))
        return fail(LP_ERR_ARGUMENT, "resolution is 72 to 600 dpi");
    if (o->pages < LP_OCR_SCANS || o->pages > LP_OCR_ALL) return fail(LP_ERR_ARGUMENT, "unknown pages choice");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    if (const char* why = notEditable(d, kMayModify)) return fail(LP_ERR_READ_ONLY, why);
    d->doc->completePages();
    if (size_t(first) + size_t(count) > d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page range out of range");
    uint32_t fontNum = 0;
    for (int i = first; i < first + count; ++i) {
        if (o->cancel && o->cancel->fired.load(std::memory_order_relaxed)) return fail(LP_ERR_CANCELLED, "cancelled");
        lp_load_options lo;
        lp_load_options_init(&lo);
        lo.cancel = o->cancel;
        lp_page* pg = nullptr;
        if (lp_status st = lp_page_load(d, i, &lo, &pg); st != LP_OK) return st;
        std::unique_ptr<lp_page, void (*)(lp_page*)> hold(pg, lp_page_close);
        bool before;
        {
            std::shared_lock<std::shared_mutex> use(d->use);
            RefId pref;
            before = d->doc->pageRef(size_t(i), pref) && ocrRecord(*d->doc, d->doc->dictOf(makeRef(pref.num, pref.gen)));
        }
        const bool scan = isScan(pg);
        if (!before && o->pages != LP_OCR_ALL) {
            if (o->pages == LP_OCR_SCANS && !scan) continue;
            if (pageHasOwnText(pg)) continue;
        }
        // the image
        lp_page_box b;
        lp_page_box_init(&b);
        if (lp_page_get_box(pg, &b) != LP_OK) continue;
        const bool turned = b.rotate % 180 != 0;
        const double across = turned ? b.y1 - b.y0 : b.x1 - b.x0, down = turned ? b.x1 - b.x0 : b.y1 - b.y0;
        if (!(across > 0 && down > 0)) continue;
        const double r = std::min(o->resolution, 10000 / std::max(across, down));
        const int w = std::max(1, int(std::ceil(across * r)));
        double m[6];
        const int h = lp_region_matrix(&b, b.x0, b.y0, b.x1, b.y1, w, m);
        if (h <= 0) continue;
        std::vector<uint32_t> px(size_t(w) * size_t(h), 0xffffffffu);
        lp_bitmap bm = {px.data(), w, h, size_t(w) * 4, LP_RGBA8};
        lp_render_params rp;
        lp_render_params_init(&rp);
        std::memcpy(rp.matrix, m, sizeof m);
        rp.cancel = o->cancel;
        double skew = 0;
        if (o->clean && scan) {
            rp.look = LP_LOOK_CLEAN_SCAN;
            skew = scanSkew(pg);
        }
        if (lp_status st = lp_page_render(pg, &rp, &bm); st != LP_OK) return st;
        // page units to image pixels, as drawn (turned as the clean look turns it)
        double E[6] = {m[0], m[1], m[2], m[3], m[4], m[5]};
        if (skew != 0) {
            const double* bx = pg->pd.box;
            const double cx = 0.5 * (bx[0] + bx[2]), cy = 0.5 * (bx[1] + bx[3]);
            const double ph = std::atan(skew), co = std::cos(ph), si = std::sin(ph);
            const double tx = cx - co * cx + si * cy, ty = cy - si * cx - co * cy;
            E[0] = m[0] * co + m[2] * si, E[1] = m[1] * co + m[3] * si;
            E[2] = -m[0] * si + m[2] * co, E[3] = -m[1] * si + m[3] * co;
            E[4] = m[0] * tx + m[2] * ty + m[4], E[5] = m[1] * tx + m[3] * ty + m[5];
        }
        const double det = E[0] * E[3] - E[1] * E[2];
        if (!(std::fabs(det) > 0)) continue;
        auto toPage = [&](double X, double Y, double& u, double& v) {
            X -= E[4], Y -= E[5];
            u = (E[3] * X - E[2] * Y) / det;
            v = (-E[1] * X + E[0] * Y) / det;
        };
        lp_ocr_sink sink;
        const lp_status rs = prov->recognise(prov->user, &bm, o->languages, &sink, o->cancel);
        if (rs == LP_ERR_CANCELLED) return fail(LP_ERR_CANCELLED, "cancelled");
        if (rs != LP_OK) return fail(rs, "the recogniser failed");
        px.clear();
        px.shrink_to_fit();
        std::vector<OcrPlaced> placed;
        spreadSharedBoxes(sink.words);
        for (const lp_ocr_sink::Word& sw : sink.words) {
            if (sw.confidence >= 0 && sw.confidence < o->min_confidence) continue;
            OcrPlaced p;
            p.text = utf16Of(sw.text);
            while (!p.text.empty() && (p.text.back() == u' ' || p.text.back() == u'\t')) p.text.pop_back();
            if (p.text.empty()) continue;
            double tl[2], tr[2], br[2], bl[2];
            toPage(sw.q[0], sw.q[1], tl[0], tl[1]);
            toPage(sw.q[2], sw.q[3], tr[0], tr[1]);
            toPage(sw.q[4], sw.q[5], br[0], br[1]);
            toPage(sw.q[6], sw.q[7], bl[0], bl[1]);
            const double ux = br[0] - bl[0], uy = br[1] - bl[1], vx = tl[0] - bl[0], vy = tl[1] - bl[1];
            if (!(std::hypot(ux, uy) > 1e-3 && std::hypot(vx, vy) > 1e-3)) continue;
            const double k = 2.0 / double(p.text.size());  // each glyph advances half an em
            p.tm[0] = ux * k, p.tm[1] = uy * k, p.tm[2] = vx, p.tm[3] = vy;
            p.tm[4] = bl[0] + 0.2 * vx, p.tm[5] = bl[1] + 0.2 * vy;
            const double ys[4] = {sw.q[1], sw.q[3], sw.q[5], sw.q[7]}, xs[4] = {sw.q[0], sw.q[2], sw.q[4], sw.q[6]};
            p.cy = 0.25 * (ys[0] + ys[1] + ys[2] + ys[3]);
            p.x = std::min({xs[0], xs[1], xs[2], xs[3]});
            p.h = std::max(1.0, std::max({ys[0], ys[1], ys[2], ys[3]}) - std::min({ys[0], ys[1], ys[2], ys[3]}));
            placed.push_back(std::move(p));
        }
        readingOrder(placed);
        hold.reset();
        {
            std::lock_guard<std::mutex> sk(d->saveMu);
            std::unique_lock<std::shared_mutex> use(d->use);
            auto lk = d->doc->editLock();
            if (lp_status st = writeLayer(d, i, &placed, prov, o, fontNum); st != LP_OK) return st;
        }
        edited(d, i);
        if (done) ++*done;
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_ocr_info(lp_document* d, int page, lp_ocr_info* info) {
    if (!d || !info || info->size < sizeof(lp_ocr_info)) return fail(LP_ERR_ARGUMENT, "null argument or info size too small");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    if (page < 0 || size_t(page) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
    const uint32_t sz = info->size;
    std::memset(info, 0, sizeof *info);
    info->size = sz;
    std::shared_lock<std::shared_mutex> use(d->use);
    Document& doc = *d->doc;
    RefId pref;
    if (!doc.pageRef(size_t(page), pref)) return LP_OK;
    const Dict* rec = ocrRecord(doc, doc.dictOf(makeRef(pref.num, pref.gen)));
    if (!rec) return LP_OK;
    info->present = 1;
    auto put = [&](const char* key, char* out, size_t cap) {
        const Obj* v = rec->get(key);
        if (!v) return;
        const Obj r = doc.resolve(*v);
        if (r.t != ObjType::Str && r.t != ObjType::HexStr) return;
        const std::string s = textString(r);
        size_t n = std::min(cap - 1, s.size());
        while (n > 0 && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80) --n;  // whole characters
        std::memcpy(out, s.data(), n);
        out[n] = 0;
    };
    put("Provider", info->provider, sizeof info->provider);
    put("Version", info->version, sizeof info->version);
    put("Languages", info->languages, sizeof info->languages);
    put("Date", info->date, sizeof info->date);
    if (const Obj* v = rec->get("Deterministic")) info->deterministic = doc.resolve(*v).t == ObjType::Bool && doc.resolve(*v).b;
    if (const Obj* v = rec->get("Words")) {
        const Obj r = doc.resolve(*v);
        if (r.t == ObjType::Int) info->words = int(std::clamp<int64_t>(r.i, 0, INT32_MAX));
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_remove_ocr(lp_document* d, int page) {
    if (!d) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    if (const char* why = notEditable(d, kMayModify)) return fail(LP_ERR_READ_ONLY, why);
    bool had;
    {
        std::lock_guard<std::mutex> sk(d->saveMu);
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = d->doc->editLock();
        RefId pref;
        if (page < 0 || size_t(page) >= d->doc->pageCount()) return fail(LP_ERR_ARGUMENT, "page index out of range");
        had = d->doc->pageRef(size_t(page), pref) && ocrRecord(*d->doc, d->doc->dictOf(makeRef(pref.num, pref.gen)));
        uint32_t none = 0;
        if (had)
            if (lp_status st = writeLayer(d, page, nullptr, nullptr, nullptr, none); st != LP_OK) return st;
    }
    if (had) edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

// ---- lasso selection, transforms and restyling of annotations ----------------------------------------------------

extern "C++" {
namespace {

// Even-odd rule.
bool insidePolygon(const double* poly, int n, double x, double y) {
    bool in = false;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        const double xi = poly[2 * i], yi = poly[2 * i + 1], xj = poly[2 * j], yj = poly[2 * j + 1];
        if ((yi > y) != (yj > y) && x < (xj - xi) * (y - yi) / (yj - yi) + xi) in = !in;
    }
    return in;
}

bool polygonOk(const double* poly, int n) {
    if (!poly || n < 3) return false;
    for (int i = 0; i < 2 * n; ++i)
        if (!std::isfinite(poly[i])) return false;
    return true;
}

void mapPoint(const double m[6], double x, double y, double& ox, double& oy) {
    ox = m[0] * x + m[2] * y + m[4];
    oy = m[1] * x + m[3] * y + m[5];
}

// The numbers of an array value mapped as x, y pairs; null when the value is no array of an even count.
Obj mappedPairs(Document& doc, const Obj& v, const double m[6], std::pmr::memory_resource* mr) {
    const Obj a = doc.resolve(v);
    if (a.t != ObjType::Arr || a.a->v.size() % 2) return Obj();
    Array* out = newArray(mr);
    for (size_t k = 0; k + 1 < a.a->v.size(); k += 2) {
        double x, y;
        mapPoint(m, doc.resolve(a.a->v[k]).num(), doc.resolve(a.a->v[k + 1]).num(), x, y);
        out->v.push_back(makeReal(x));
        out->v.push_back(makeReal(y));
    }
    return makeArray(out);
}

// The box of rectangle r mapped by m.
void mappedBox(const double m[6], const double r[4], double out[4]) {
    out[0] = out[1] = 1e300, out[2] = out[3] = -1e300;
    for (int k = 0; k < 4; ++k) {
        double x, y;
        mapPoint(m, r[k & 1 ? 2 : 0], r[k & 2 ? 3 : 1], x, y);
        out[0] = std::min(out[0], x), out[1] = std::min(out[1], y), out[2] = std::max(out[2], x), out[3] = std::max(out[3], y);
    }
}

bool rectOf(Document& doc, const Obj* v, double r[4]) {
    if (!v) return false;
    const Obj a = doc.resolve(*v);
    if (a.t != ObjType::Arr || a.a->v.size() != 4) return false;
    double t[4];
    for (int k = 0; k < 4; ++k) t[k] = doc.resolve(a.a->v[size_t(k)]).num();
    r[0] = std::min(t[0], t[2]), r[2] = std::max(t[0], t[2]), r[1] = std::min(t[1], t[3]), r[3] = std::max(t[1], t[3]);
    return true;
}

// An appearance stream wrapped so that it shows carried by m: a new form over 'box' (page units) drawing the old
// one where it showed (its BBox through its Matrix onto 'rect', 12.5.5) and then by m.
Obj wrapAppearance(Document& doc, const Obj& ref, const double rect[4], const double box[4], const double m[6]) {
    std::pmr::memory_resource* mr = doc.arena();
    const Dict* fd = doc.dictOf(ref);
    double bb[4];
    if (!fd || ref.t != ObjType::Ref || !rectOf(doc, fd->get("BBox"), bb)) return ref;
    double fm[6] = {1, 0, 0, 1, 0, 0};
    if (const Obj* mo = fd->get("Matrix")) {
        const Obj a = doc.resolve(*mo);
        if (a.t == ObjType::Arr && a.a->v.size() == 6)
            for (int k = 0; k < 6; ++k) fm[k] = doc.resolve(a.a->v[size_t(k)]).num();
    }
    double tb[4];
    mappedBox(fm, bb, tb);
    if (!(tb[2] > tb[0] && tb[3] > tb[1])) return ref;
    const double sx = (rect[2] - rect[0]) / (tb[2] - tb[0]), sy = (rect[3] - rect[1]) / (tb[3] - tb[1]);
    const double A[6] = {sx, 0, 0, sy, rect[0] - sx * tb[0], rect[1] - sy * tb[1]};
    std::string content = "q ";
    for (double v : {m[0], m[1], m[2], m[3], m[4], m[5]}) putNum(content, v);
    content += "cm ";
    for (double v : A) putNum(content, v);
    content += "cm /A Do Q";
    Dict* xo = newDict(mr);
    dictSet(*xo, "A", ref);
    Dict* res = newDict(mr);
    dictSet(*res, "XObject", makeDict(xo));
    Dict* form = newDict(mr);
    dictSet(*form, "Type", makeName("XObject", mr));
    dictSet(*form, "Subtype", makeName("Form", mr));
    dictSet(*form, "BBox", numArray({box[0], box[1], box[2], box[3]}, mr));
    dictSet(*form, "Resources", makeDict(res));
    auto* b = static_cast<uint8_t*>(mr->allocate(content.size(), 1));
    std::memcpy(b, content.data(), content.size());
    const uint32_t n = doc.newObjectNumber();
    doc.setObject(n, makeStream(form, b, content.size(), mr));
    return makeRef(n, 0);
}

// The ink annotation's style as drawn: colour, width, opacity and blend mode (from its appearance's graphics state).
lp_ink_style inkStyleOf(Document& doc, const Dict* ad) {
    lp_ink_style st;
    lp_ink_style_init(&st);
    if (const Obj* c = ad->get("C")) {
        const Obj a = doc.resolve(*c);
        if (a.t == ObjType::Arr && a.a->v.size() == 3)
            for (int k = 0; k < 3; ++k) st.color[k] = float(std::clamp(doc.resolve(a.a->v[size_t(k)]).num(), 0.0, 1.0));
    }
    if (const Obj* bs = ad->get("BS"))
        if (const Dict* bd = doc.dictOf(*bs))
            if (const Obj* w = bd->get("W")) {
                const double v = doc.resolve(*w).num();
                if (v > 0 && std::isfinite(v)) st.width = float(v);
            }
    if (const Obj* ca = ad->get("CA")) st.opacity = float(std::clamp(doc.resolve(*ca).num(), 0.0, 1.0));
    // the blend mode: /AP /N /Resources /ExtGState /G /BM
    if (const Obj* ap = ad->get("AP"))
        if (const Dict* apd = doc.dictOf(*ap))
            if (const Obj* n = apd->get("N"))
                if (const Dict* nd = doc.dictOf(*n))
                    if (const Obj* r = nd->get("Resources"))
                        if (const Dict* rd = doc.dictOf(*r))
                            if (const Obj* e = rd->get("ExtGState"))
                                if (const Dict* ed = doc.dictOf(*e))
                                    if (const Obj* g = ed->get("G"))
                                        if (const Dict* gd = doc.dictOf(*g))
                                            if (const Obj* bm = gd->get("BM"))
                                                if (doc.resolve(*bm).isName("Multiply")) st.blend = LP_INK_MULTIPLY;
    return st;
}

}  // namespace
}  // extern "C++"

int lp_annots_lasso(const lp_annots* a, const double* poly, int n, double fraction, int* out, int cap) {
    if (!a || !polygonOk(poly, n) || cap < 0 || (cap > 0 && !out)) return 0;
    if (!(fraction > 0 && fraction <= 1)) fraction = 0.5;
    int found = 0;
    for (size_t i = 0; i < a->a.size(); ++i) {
        const AnnotInfo& x = a->a[i];
        if (x.type == "Popup") continue;
        size_t in = 0, all = 0;
        if (x.points.size() >= 2) {
            for (size_t k = 0; k + 1 < x.points.size(); k += 2, ++all) in += insidePolygon(poly, n, x.points[k], x.points[k + 1]);
        } else {
            for (int gy = 0; gy < 3; ++gy)
                for (int gx = 0; gx < 3; ++gx, ++all)
                    in += insidePolygon(poly, n, x.rect[0] + 0.5 * gx * (x.rect[2] - x.rect[0]),
                                        x.rect[1] + 0.5 * gy * (x.rect[3] - x.rect[1]));
        }
        if (all && double(in) >= fraction * double(all) - 1e-9) {
            if (found < cap) out[found] = int(i);
            ++found;
        }
    }
    return found;
}

int lp_text_lasso(const lp_text* t, const double* poly, int n, int* runs, int cap) {
    if (!t || !polygonOk(poly, n) || cap < 0 || (cap > 0 && !runs)) return 0;
    const int count = lp_text_count(t);
    int found = 0, start = -1;
    auto close = [&](int end) {
        if (start < 0) return;
        if (found < cap) runs[2 * found] = start, runs[2 * found + 1] = end - start;
        ++found;
        start = -1;
    };
    for (int i = 0; i < count; ++i) {
        lp_text_char c;
        lp_text_char_init(&c);
        if (lp_text_get_char(t, i, &c) != LP_OK) continue;
        const double cx = 0.25 * (c.quad.x0 + c.quad.x1 + c.quad.x2 + c.quad.x3);
        const double cy = 0.25 * (c.quad.y0 + c.quad.y1 + c.quad.y2 + c.quad.y3);
        const bool synthetic = (c.flags & LP_CHAR_SYNTHETIC) != 0;
        const bool in = insidePolygon(poly, n, cx, cy);
        if (in && start < 0 && !synthetic) start = i;
        else if (!in && start >= 0 && !synthetic) close(i);
    }
    // a run ends on its last character inside, not on a break after it
    if (start >= 0) close(count);
    for (int r = 0; r < std::min(found, cap); ++r) {
        int& len = runs[2 * r + 1];
        while (len > 0) {
            lp_text_char c;
            lp_text_char_init(&c);
            if (lp_text_get_char(t, runs[2 * r] + len - 1, &c) != LP_OK || !(c.flags & LP_CHAR_SYNTHETIC)) break;
            --len;
        }
    }
    return found;
}

lp_status lp_document_transform_annots(lp_document* d, int page, const char* const* ids, int count, const double m[6]) {
    if (!d || !ids || count <= 0 || !m) return fail(LP_ERR_ARGUMENT, "null argument or no ids");
    for (int k = 0; k < 6; ++k)
        if (!std::isfinite(m[k]) || std::fabs(m[k]) > 1e6) return fail(LP_ERR_ARGUMENT, "the matrix must be finite");
    const double det = m[0] * m[3] - m[1] * m[2];
    if (!(std::fabs(det) > 1e-9)) return fail(LP_ERR_ARGUMENT, "the matrix is singular");
    for (int k = 0; k < count; ++k)
        if (!ids[k]) return fail(LP_ERR_ARGUMENT, "null id");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        std::pmr::memory_resource* mr = doc.arena();
        const double scale = std::sqrt(std::fabs(det));
        for (int k = 0; k < count; ++k) {
            Obj ref;
            const Dict* ad;
            if (!findAnnot(doc, pd, ids[k], ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
            if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
            const Obj* sub = ad->get("Subtype");
            if (sub && sub->isName("Popup")) return fail(LP_ERR_ARGUMENT, "a popup moves with its annotation");
            InkPoints pts;
            if (sub && sub->isName("Ink")) {
                lp_ink_style st = inkStyleOf(doc, ad);
                if (!inkPointsOf(doc, ad, st.width, pts)) return fail(LP_ERR_FORMAT, "the ink annotation has no points");
                for (auto& xy : pts.xy)
                    for (size_t i = 0; i + 1 < xy.size(); i += 2) {
                        double x, y;
                        mapPoint(m, xy[i], xy[i + 1], x, y);
                        xy[i] = float(x), xy[i + 1] = float(y);
                    }
                for (auto& w : pts.w)
                    for (float& v : w) v = float(v * scale);
                st.width = float(std::max(1e-3, st.width * scale));
                doc.setObject(ref.ref.num, makeDict(buildInk(doc, pts, st, pref, ad, ids[k])));
                continue;
            }
            double rect[4], box[4];
            if (!rectOf(doc, ad->get("Rect"), rect)) return fail(LP_ERR_FORMAT, "the annotation has no rectangle");
            mappedBox(m, rect, box);
            Dict* nd = newDict(mr);
            nd->v.assign(ad->v.begin(), ad->v.end());
            dictSet(*nd, "Rect", numArray({box[0], box[1], box[2], box[3]}, mr));
            for (const char* key : {"QuadPoints", "L", "Vertices", "CL"})
                if (const Obj* v = ad->get(key)) {
                    const Obj mv = mappedPairs(doc, *v, m, mr);
                    if (mv.t != ObjType::Null) dictSet(*nd, key, mv);
                }
            if (const Obj* ap = ad->get("AP"))
                if (const Dict* apd = doc.dictOf(*ap)) {
                    Dict* nap = newDict(mr);
                    for (const auto& [key, v] : apd->v) {
                        const Obj rv = doc.resolve(v);
                        if (v.t == ObjType::Ref && rv.t == ObjType::Strm) {
                            dictSet(*nap, key, wrapAppearance(doc, v, rect, box, m));
                        } else if (rv.t == ObjType::Dct) {  // appearance states
                            Dict* states = newDict(mr);
                            for (const auto& [sk2, sv] : rv.d->v) dictSet(*states, sk2, wrapAppearance(doc, sv, rect, box, m));
                            dictSet(*nap, key, makeDict(states));
                        } else {
                            dictSet(*nap, key, v);
                        }
                    }
                    dictSet(*nd, "AP", makeDict(nap));
                }
            dictSet(*nd, "M", makeString(pdfDateNow(), mr));
            doc.setObject(ref.ref.num, makeDict(nd));
        }
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

void lp_restyle_init(lp_restyle* r) {
    if (!r) return;
    std::memset(r, 0, sizeof *r);
    r->size = sizeof *r;
    r->width = 1;
    r->opacity = 1;
}

lp_status lp_document_restyle_annots(lp_document* d, int page, const char* const* ids, int count, const lp_restyle* r) {
    if (!d || !ids || count <= 0 || !r || r->size < sizeof(lp_restyle)) return fail(LP_ERR_ARGUMENT, "null argument or no ids");
    if ((r->what & LP_RESTYLE_WIDTH) && !(r->width > 0 && std::isfinite(r->width))) return fail(LP_ERR_ARGUMENT, "width must be > 0");
    if ((r->what & LP_RESTYLE_OPACITY) && !(r->opacity >= 0 && r->opacity <= 1)) return fail(LP_ERR_ARGUMENT, "opacity is 0..1");
    if (r->what & LP_RESTYLE_COLOR)
        for (float c : r->color)
            if (!(c >= 0 && c <= 1)) return fail(LP_ERR_ARGUMENT, "colour components are 0..1");
    for (int k = 0; k < count; ++k)
        if (!ids[k]) return fail(LP_ERR_ARGUMENT, "null id");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        for (int k = 0; k < count; ++k) {
            Obj ref;
            const Dict* ad;
            if (!findAnnot(doc, pd, ids[k], ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
            if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
            const Obj* sub = ad->get("Subtype");
            if (!sub || !sub->isName("Ink")) return fail(LP_ERR_UNSUPPORTED, "only ink is restyled this way");
            lp_ink_style st = inkStyleOf(doc, ad);
            const float oldWidth = st.width;
            if (r->what & LP_RESTYLE_COLOR) std::copy(r->color, r->color + 3, st.color);
            if (r->what & LP_RESTYLE_WIDTH) st.width = r->width;
            if (r->what & LP_RESTYLE_OPACITY) st.opacity = r->opacity;
            InkPoints pts;
            if (!inkPointsOf(doc, ad, oldWidth, pts)) return fail(LP_ERR_FORMAT, "the ink annotation has no points");
            for (auto& w : pts.w)
                for (float& v : w) v = v / oldWidth * st.width;
            doc.setObject(ref.ref.num, makeDict(buildInk(doc, pts, st, pref, ad, ids[k])));
        }
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

// ---- erasers ------------------------------------------------------------------------------------------------------

void lp_eraser_init(lp_eraser* e) {
    if (!e) return;
    std::memset(e, 0, sizeof *e);
    e->size = sizeof *e;
    e->mode = LP_ERASE_STROKE;
    e->radius = 4;
}

extern "C++" {
namespace {

double segDist2(double px, double py, double ax, double ay, double bx, double by) {
    const double dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
    double t = l2 > 0 ? ((px - ax) * dx + (py - ay) * dy) / l2 : 0;
    t = std::clamp(t, 0.0, 1.0);
    const double x = ax + t * dx - px, y = ay + t * dy - py;
    return x * x + y * y;
}

// Distance squared from a point to the eraser's track (a polyline, or a point).
double trackDist2(const float* path, int n, double x, double y) {
    if (n == 1) return (x - path[0]) * (x - path[0]) + (y - path[1]) * (y - path[1]);
    double best = 1e300;
    for (int i = 0; i + 1 < n; ++i)
        best = std::min(best, segDist2(x, y, path[2 * i], path[2 * i + 1], path[2 * i + 2], path[2 * i + 3]));
    return best;
}

// Whether two segments come within r of each other (endpoints against the other segment; crossing counts).
bool segsNear(double ax, double ay, double bx, double by, double cx, double cy, double dx, double dy, double r2) {
    auto cross = [](double ox, double oy, double px, double py, double qx, double qy) {
        return (px - ox) * (qy - oy) - (py - oy) * (qx - ox);
    };
    const double d1 = cross(cx, cy, dx, dy, ax, ay), d2 = cross(cx, cy, dx, dy, bx, by);
    const double d3 = cross(ax, ay, bx, by, cx, cy), d4 = cross(ax, ay, bx, by, dx, dy);
    if (((d1 > 0) != (d2 > 0)) && ((d3 > 0) != (d4 > 0))) return true;
    return segDist2(ax, ay, cx, cy, dx, dy) <= r2 || segDist2(bx, by, cx, cy, dx, dy) <= r2 ||
           segDist2(cx, cy, ax, ay, bx, by) <= r2 || segDist2(dx, dy, ax, ay, bx, by) <= r2;
}

bool strokeTouched(const std::vector<float>& xy, double halfWidth, const float* path, int n, double radius) {
    const double r = radius + halfWidth, r2 = r * r;
    const size_t m = xy.size() / 2;
    if (m == 1 || n == 1) {
        for (size_t i = 0; i < m; ++i)
            if (trackDist2(path, n, xy[2 * i], xy[2 * i + 1]) <= r2) return true;
        if (n == 1)
            for (size_t i = 0; i + 1 < m; ++i)
                if (segDist2(path[0], path[1], xy[2 * i], xy[2 * i + 1], xy[2 * i + 2], xy[2 * i + 3]) <= r2) return true;
        return false;
    }
    for (size_t i = 0; i + 1 < m; ++i)
        for (int j = 0; j + 1 < n; ++j)
            if (segsNear(xy[2 * i], xy[2 * i + 1], xy[2 * i + 2], xy[2 * i + 3], path[2 * j], path[2 * j + 1],
                         path[2 * j + 2], path[2 * j + 3], r2))
                return true;
    return false;
}

// A stroke with what lies within the radius of the track cut away: the pieces left, each of two points or more.
// Segments are cut where they enter and leave the radius (to within a twentieth of it).
void cutStroke(const std::vector<float>& xy, const std::vector<float>& w, const float* path, int n, double radius,
               std::vector<std::vector<float>>& outXy, std::vector<std::vector<float>>& outW) {
    const double r2 = radius * radius;
    const double step = std::max(radius / 20, 1e-3);
    std::vector<float> cx, cw;
    auto flush = [&] {
        if (cx.size() >= 4) outXy.push_back(cx), outW.push_back(cw);
        cx.clear(), cw.clear();
    };
    auto put = [&](double x, double y, double wd) {
        cx.push_back(float(x)), cx.push_back(float(y));
        if (!w.empty()) cw.push_back(float(wd));
    };
    const size_t m = xy.size() / 2;
    for (size_t i = 0; i < m; ++i) {
        const double x = xy[2 * i], y = xy[2 * i + 1], wd = w.empty() ? 0 : w[i];
        if (i > 0) {
            // the segment from the previous point, sampled for where it crosses the radius
            const double px = xy[2 * i - 2], py = xy[2 * i - 1], pw = w.empty() ? 0 : w[i - 1];
            const double len = std::hypot(x - px, y - py);
            const int k = std::min(10000, int(std::ceil(len / step)));
            bool prevIn = trackDist2(path, n, px, py) <= r2;
            for (int s = 1; s < k; ++s) {
                const double t = double(s) / k, sx = px + t * (x - px), sy = py + t * (y - py), sw = pw + t * (wd - pw);
                const bool in = trackDist2(path, n, sx, sy) <= r2;
                if (in && !prevIn) {
                    put(sx, sy, sw);
                    flush();
                } else if (!in && prevIn) {
                    put(sx, sy, sw);
                }
                prevIn = in;
            }
        }
        if (trackDist2(path, n, x, y) <= r2) flush();
        else put(x, y, wd);
    }
    flush();
}

}  // namespace
}  // extern "C++"

lp_status lp_document_erase(lp_document* d, int page, const float* path, int n, const lp_eraser* e, int* changed) {
    lp_eraser def;
    lp_eraser_init(&def);
    if (!e) e = &def;
    if (changed) *changed = 0;
    if (!d || !path || n <= 0 || e->size < sizeof(lp_eraser)) return fail(LP_ERR_ARGUMENT, "null argument or empty track");
    if (e->mode != LP_ERASE_STROKE && e->mode != LP_ERASE_AREA) return fail(LP_ERR_ARGUMENT, "unknown eraser mode");
    if (!(e->radius > 0 && e->radius <= 1000)) return fail(LP_ERR_ARGUMENT, "radius is > 0 and at most 1000");
    for (int i = 0; i < 2 * n; ++i)
        if (!std::isfinite(path[i])) return fail(LP_ERR_ARGUMENT, "a point is not finite");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    int count = 0;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        // the track's box, grown by the radius, to skip far annotations quickly
        double tb[4] = {1e300, 1e300, -1e300, -1e300};
        for (int i = 0; i < n; ++i)
            tb[0] = std::min(tb[0], double(path[2 * i])), tb[1] = std::min(tb[1], double(path[2 * i + 1])),
            tb[2] = std::max(tb[2], double(path[2 * i])), tb[3] = std::max(tb[3], double(path[2 * i + 1]));
        uint32_t arrayNum;
        const std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        std::vector<uint32_t> gone;  // object numbers of annotations removed
        for (const Obj& r : refs) {
            if (r.t != ObjType::Ref) continue;
            const Dict* ad = doc.dictOf(r);
            if (!ad) continue;
            const Obj* sub = ad->get("Subtype");
            double rect[4];
            if (!sub || !rectOf(doc, ad->get("Rect"), rect)) continue;
            if (rect[0] > tb[2] + e->radius || rect[2] < tb[0] - e->radius || rect[1] > tb[3] + e->radius ||
                rect[3] < tb[1] - e->radius)
                continue;
            if (!sub->isName("Ink")) {
                if (e->mode != LP_ERASE_STROKE || !(e->flags & LP_ERASE_ANNOTS) || (e->flags & LP_ERASE_HIGHLIGHTERS))
                    continue;
                if (sub->isName("Popup") || sub->isName("Widget") || sub->isName("Link")) continue;
                // the track crosses it: a point of the track inside, or a track segment through its rectangle
                const std::vector<float> box = {float(rect[0]), float(rect[1]), float(rect[2]), float(rect[1]),
                                                float(rect[2]), float(rect[3]), float(rect[0]), float(rect[3]),
                                                float(rect[0]), float(rect[1])};
                bool hit = false;
                for (int i = 0; i < n && !hit; ++i)
                    hit = path[2 * i] >= rect[0] && path[2 * i] <= rect[2] && path[2 * i + 1] >= rect[1] && path[2 * i + 1] <= rect[3];
                if (!hit) hit = strokeTouched(box, 0, path, n, e->radius);
                if (hit) gone.push_back(r.ref.num);
                continue;
            }
            lp_ink_style st = inkStyleOf(doc, ad);
            if ((e->flags & LP_ERASE_HIGHLIGHTERS) && st.blend != LP_INK_MULTIPLY) continue;
            InkPoints pts;
            if (!inkPointsOf(doc, ad, st.width, pts)) continue;
            InkPoints left;
            bool touched = false;
            for (size_t s = 0; s < pts.xy.size(); ++s) {
                double half = 0.5 * st.width;
                for (float v : pts.w[s]) half = std::max(half, 0.5 * double(v));
                if (!strokeTouched(pts.xy[s], half, path, n, e->radius)) {
                    left.xy.push_back(pts.xy[s]), left.w.push_back(pts.w[s]);
                    continue;
                }
                touched = true;
                // by area: the ink within the radius goes, as drawn: the radius grows by the stroke's half width
                if (e->mode == LP_ERASE_AREA) cutStroke(pts.xy[s], pts.w[s], path, n, e->radius + half, left.xy, left.w);
            }
            if (!touched) continue;
            ++count;
            if (left.xy.empty()) {
                gone.push_back(r.ref.num);
                continue;
            }
            const Obj* nm = ad->get("NM");
            const std::string id = nm ? textString(doc.resolve(*nm)) : "lp-" + randomHex(8);
            doc.setObject(r.ref.num, makeDict(buildInk(doc, left, st, pref, ad, id)));
        }
        if (!gone.empty()) {
            // removed with their popups and what is grouped with them
            std::vector<Obj> keep;
            for (const Obj& r : refs) {
                bool drop = r.t == ObjType::Ref && std::find(gone.begin(), gone.end(), r.ref.num) != gone.end();
                if (!drop && r.t == ObjType::Ref)
                    for (uint32_t g : gone) {
                        const Dict* gd = doc.dictOf(makeRef(g, 0));
                        const Obj* popup = gd ? gd->get("Popup") : nullptr;
                        if ((popup && popup->t == ObjType::Ref && popup->ref.num == r.ref.num) ||
                            groupedWith(doc, doc.dictOf(r), g)) {
                            drop = true;
                            break;
                        }
                    }
                if (!drop) keep.push_back(r);
            }
            for (uint32_t g : gone) {
                const Dict* gd = doc.dictOf(makeRef(g, 0));
                const Obj* sub = gd ? gd->get("Subtype") : nullptr;
                if (sub && !sub->isName("Ink")) ++count;
            }
            setPageAnnots(doc, pref, pd, arrayNum, keep);
        }
        if (count) step.commit();
    }
    if (count) edited(d, page);
    if (changed) *changed = count;
    return LP_OK;
    LP_GUARD_END
}

int lp_stroke_is_scribble(const float* p, int n) {
    if (!p || n < 8) return 0;
    for (int i = 0; i < 2 * n; ++i)
        if (!std::isfinite(p[i])) return 0;
    // the stroke's main direction (principal axis of its points)
    double mx = 0, my = 0;
    for (int i = 0; i < n; ++i) mx += p[2 * i], my += p[2 * i + 1];
    mx /= n, my /= n;
    double sxx = 0, syy = 0, sxy = 0;
    for (int i = 0; i < n; ++i) {
        const double x = p[2 * i] - mx, y = p[2 * i + 1] - my;
        sxx += x * x, syy += y * y, sxy += x * y;
    }
    const double th = 0.5 * std::atan2(2 * sxy, sxx - syy), ux = std::cos(th), uy = std::sin(th);
    double lo = 1e300, hi = -1e300, length = 0;
    for (int i = 0; i < n; ++i) {
        const double t = (p[2 * i] - mx) * ux + (p[2 * i + 1] - my) * uy;
        lo = std::min(lo, t), hi = std::max(hi, t);
        if (i) length += std::hypot(p[2 * i] - p[2 * i - 2], p[2 * i + 1] - p[2 * i - 1]);
    }
    const double extent = hi - lo;
    if (!(extent > 1)) return 0;
    // turns back along it, each after travelling at least a quarter of its extent
    int turns = 0, dir = 0;
    double from = (p[0] - mx) * ux + (p[1] - my) * uy, peak = from;
    for (int i = 1; i < n; ++i) {
        const double t = (p[2 * i] - mx) * ux + (p[2 * i + 1] - my) * uy;
        if (dir >= 0 && t > peak) peak = t;
        if (dir <= 0 && t < peak) peak = t;
        if (dir == 0 && std::fabs(t - from) > 0.25 * extent) dir = t > from ? 1 : -1, peak = t;
        else if (dir == 1 && peak - t > 0.25 * extent) ++turns, dir = -1, peak = t;
        else if (dir == -1 && t - peak > 0.25 * extent) ++turns, dir = 1, peak = t;
    }
    return turns >= 4 && length >= 3 * extent ? 1 : 0;
}

// ---- shapes from ink ---------------------------------------------------------------------------------------------

void lp_shape_init(lp_shape* s) {
    if (!s) return;
    std::memset(s, 0, sizeof *s);
    s->size = sizeof *s;
}

lp_status lp_fit_shape(const lp_ink_stroke* strokes, int count, double tolerance, lp_shape* out) {
    if (!strokes || count <= 0 || !out || out->size < sizeof(lp_shape)) return fail(LP_ERR_ARGUMENT, "null argument or no strokes");
    if (!(tolerance >= 0 && tolerance < 1)) return fail(LP_ERR_ARGUMENT, "tolerance is 0 to 1");
    LP_GUARD_BEGIN
    std::vector<std::vector<double>> ss;
    for (int i = 0; i < count; ++i) {
        if (!strokes[i].points || strokes[i].count <= 0) return fail(LP_ERR_ARGUMENT, "a stroke without points");
        ss.emplace_back(strokes[i].points, strokes[i].points + 2 * size_t(strokes[i].count));
    }
    const leyenda::ink::FittedShape f = leyenda::ink::fitShape(ss, tolerance);
    const uint32_t sz = out->size;
    std::memset(out, 0, sizeof *out);
    out->size = sz;
    using leyenda::ink::Shape;
    switch (f.kind) {
    case Shape::None: out->kind = LP_SHAPE_NONE; break;
    case Shape::Line: out->kind = LP_SHAPE_LINE; break;
    case Shape::Arrow: out->kind = LP_SHAPE_ARROW; break;
    case Shape::Rectangle: out->kind = LP_SHAPE_RECTANGLE; break;
    case Shape::Ellipse: out->kind = LP_SHAPE_ELLIPSE; break;
    case Shape::Polygon: out->kind = LP_SHAPE_POLYGON; break;
    case Shape::Polyline: out->kind = LP_SHAPE_POLYLINE; break;
    }
    if (out->kind == LP_SHAPE_NONE) return LP_OK;
    const size_t n = std::min<size_t>(f.points.size(), 64);
    for (size_t i = 0; i < n; ++i) out->points[i] = float(f.points[i]);
    out->point_count = int(n / 2);
    out->x0 = f.box[0], out->y0 = f.box[1], out->x1 = f.box[2], out->y1 = f.box[3];
    out->level = f.level;
    out->arrow_start = f.arrowStart, out->arrow_end = f.arrowEnd;
    out->error = f.error;
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_shape_markup(const lp_shape* s, lp_markup* m) {
    if (!s || !m || s->size < sizeof(lp_shape) || m->size < sizeof(lp_markup)) return fail(LP_ERR_ARGUMENT, "null argument");
    int kind = 0;
    switch (s->kind) {
    case LP_SHAPE_LINE: case LP_SHAPE_ARROW: kind = LP_MARKUP_LINE; break;
    case LP_SHAPE_RECTANGLE: kind = s->level ? LP_MARKUP_SQUARE : LP_MARKUP_POLYGON; break;
    case LP_SHAPE_ELLIPSE: kind = s->level ? LP_MARKUP_CIRCLE : LP_MARKUP_POLYGON; break;
    case LP_SHAPE_POLYGON: kind = LP_MARKUP_POLYGON; break;
    case LP_SHAPE_POLYLINE: kind = LP_MARKUP_POLYLINE; break;
    default: return fail(LP_ERR_ARGUMENT, "no shape");
    }
    const float color[3] = {m->color[0], m->color[1], m->color[2]};
    const float width = m->width, opacity = m->opacity;
    const bool keep = m->kind != 0;  // the caller's colour, width and opacity, when it set up a markup before
    lp_markup_init(m, kind);
    if (keep) std::copy(color, color + 3, m->color), m->width = width, m->opacity = opacity;
    if (kind == LP_MARKUP_SQUARE || kind == LP_MARKUP_CIRCLE) {
        m->x0 = s->x0, m->y0 = s->y0, m->x1 = s->x1, m->y1 = s->y1;
    } else {
        m->points = s->points;
        m->point_count = s->point_count;
        if (kind == LP_MARKUP_LINE) {
            m->line_start = s->arrow_start ? LP_LINE_END_OPEN_ARROW : LP_LINE_END_NONE;
            m->line_end = s->arrow_end ? LP_LINE_END_OPEN_ARROW : LP_LINE_END_NONE;
        }
    }
    return LP_OK;
}

// ---- handwritten notes made searchable ---------------------------------------------------------------------------

void lp_ink_word_init(lp_ink_word* w) {
    if (!w) return;
    std::memset(w, 0, sizeof *w);
    w->size = sizeof *w;
}

void lp_ink_match_init(lp_ink_match* m) {
    if (!m) return;
    std::memset(m, 0, sizeof *m);
    m->size = sizeof *m;
}

lp_status lp_document_set_ink_text(lp_document* d, int page, const char* id, const lp_ink_word* words, int count) {
    if (!d || !id || count < 0 || (count > 0 && !words)) return fail(LP_ERR_ARGUMENT, "null argument or negative count");
    for (int i = 0; i < count; ++i) {
        if (words[i].size < sizeof(lp_ink_word) || !words[i].text) return fail(LP_ERR_ARGUMENT, "a word without text or size");
        const double* q = &words[i].quad.x0;
        for (int k = 0; k < 8; ++k)
            if (!std::isfinite(q[k])) return fail(LP_ERR_ARGUMENT, "quad corners must be finite");
    }
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        const Obj* sub = ad->get("Subtype");
        if (!sub || !sub->isName("Ink")) return fail(LP_ERR_ARGUMENT, "not an ink annotation");
        std::pmr::memory_resource* mr = doc.arena();
        Dict* nd = newDict(mr);
        auto drop = [&](std::string_view key) {
            nd->v.erase(std::remove_if(nd->v.begin(), nd->v.end(), [&](const auto& kv) { return kv.first == key; }), nd->v.end());
        };
        nd->v.assign(ad->v.begin(), ad->v.end());
        const Obj* ours = ad->get("LPInkText");
        const bool commentOurs = ours && doc.resolve(*ours).t == ObjType::Bool && doc.resolve(*ours).b;
        const Obj* contents = ad->get("Contents");
        const bool hasComment = contents && !textString(doc.resolve(*contents)).empty();
        if (count == 0) {
            drop("LPInkWords");
            if (commentOurs) drop("Contents");
            drop("LPInkText");
        } else {
            Array* arr = newArray(mr);
            std::string joined;
            for (int i = 0; i < count; ++i) {
                arr->v.push_back(textObj(words[i].text, mr));
                const lp_quad& q = words[i].quad;
                arr->v.push_back(numArray({q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3}, mr));
                if (!joined.empty()) joined += ' ';
                joined += words[i].text;
            }
            dictSet(*nd, "LPInkWords", makeArray(arr));
            if (!hasComment || commentOurs) {
                dictSet(*nd, "Contents", textObj(joined, mr));
                dictSet(*nd, "LPInkText", makeBool(true));
            }
        }
        dictSet(*nd, "M", makeString(pdfDateNow(), mr));
        doc.setObject(ref.ref.num, makeDict(nd));
        step.commit();
    }
    edited(d, page);
    return LP_OK;
    LP_GUARD_END
}

int lp_annots_ink_words(const lp_annots* a, int i, lp_ink_word* out, int cap) {
    if (!a || i < 0 || size_t(i) >= a->a.size() || cap < 0 || (cap > 0 && !out)) return 0;
    const AnnotInfo& x = a->a[size_t(i)];
    const int n = int(x.inkWords.size());
    for (int k = 0; k < std::min(n, cap); ++k) {
        if (out[k].size < sizeof(lp_ink_word)) continue;
        out[k].text = x.inkWords[size_t(k)].c_str();
        std::memcpy(&out[k].quad, &x.inkQuads[size_t(k) * 8], sizeof(lp_quad));
    }
    return n;
}

int lp_annots_find(const lp_annots* a, const char* query, const lp_search_options* o, lp_ink_match* out, int cap) {
    if (!a || !query || (o && !sized(o)) || cap < 0 || (cap > 0 && !out)) return 0;
    try {
        const bool matchCase = o && o->match_case, diacritics = o && o->match_diacritics, whole = o && o->whole_word;
        auto fold = [&](char32_t c) {
            if (!matchCase) c = foldCase(c);
            if (!diacritics) c = foldDiacritic(c);
            return c;
        };
        auto space = [](char32_t c) { return c == U' ' || c == U'\t' || c == U'\n' || c == U'\r' || c == 0xa0; };
        auto letter = [&](char32_t c) { return !space(c) && !(c < 128 && !std::isalnum(int(c))); };
        // the query folded, white space runs as one space, trimmed
        std::u32string q;
        for (char32_t c : utf8ToUtf32(query, std::strlen(query))) {
            if (space(c)) {
                if (!q.empty() && q.back() != U' ') q += U' ';
            } else {
                q += fold(c);
            }
        }
        while (!q.empty() && q.back() == U' ') q.pop_back();
        if (q.empty()) return 0;
        int found = 0;
        for (size_t i = 0; i < a->a.size(); ++i) {
            const AnnotInfo& x = a->a[i];
            if (x.inkWords.empty()) continue;
            std::u32string s;
            std::vector<int> wordOf;
            for (size_t w = 0; w < x.inkWords.size(); ++w) {
                if (!s.empty()) s += U' ', wordOf.push_back(-1);
                for (char32_t c : utf8ToUtf32(x.inkWords[w].data(), x.inkWords[w].size())) {
                    s += space(c) ? U' ' : fold(c);
                    wordOf.push_back(int(w));
                }
            }
            for (size_t at = 0; at + q.size() <= s.size();) {
                if (s.compare(at, q.size(), q) != 0 ||
                    (whole && ((at > 0 && letter(s[at - 1])) || (at + q.size() < s.size() && letter(s[at + q.size()]))))) {
                    ++at;
                    continue;
                }
                int w0 = -1, w1 = -1;
                for (size_t k = at; k < at + q.size(); ++k)
                    if (wordOf[k] >= 0) {
                        if (w0 < 0) w0 = wordOf[k];
                        w1 = wordOf[k];
                    }
                if (w0 >= 0) {
                    if (found < cap && out[found].size >= sizeof(lp_ink_match)) {
                        lp_ink_match& m = out[found];
                        m.annot = int(i), m.first_word = w0, m.word_count = w1 - w0 + 1;
                        double bx[4] = {1e300, 1e300, -1e300, -1e300};
                        for (int w = w0; w <= w1; ++w)
                            for (int k = 0; k < 4; ++k) {
                                const double px = x.inkQuads[size_t(w) * 8 + size_t(2 * k)], py = x.inkQuads[size_t(w) * 8 + size_t(2 * k + 1)];
                                bx[0] = std::min(bx[0], px), bx[1] = std::min(bx[1], py), bx[2] = std::max(bx[2], px), bx[3] = std::max(bx[3], py);
                            }
                        m.quad = lp_quad{bx[0], bx[1], bx[2], bx[1], bx[2], bx[3], bx[0], bx[3]};
                    }
                    ++found;
                }
                at += q.size();
            }
        }
        return found;
    } catch (...) {
        return 0;
    }
}

// ---- ink that fits the text --------------------------------------------------------------------------------------

void lp_ink_snap_options_init(lp_ink_snap_options* o) {
    if (!o) return;
    std::memset(o, 0, sizeof *o);
    o->size = sizeof *o;
    o->tool = LP_INK_SNAP_PEN;
    o->max_angle = 10;
}

void lp_ink_snap_init(lp_ink_snap* s) {
    if (!s) return;
    std::memset(s, 0, sizeof *s);
    s->size = sizeof *s;
}

extern "C++" {
namespace leyenda::capi {

// Checks the arguments shared by both snaps and turns the options into the core's.
lp_status snapArgs(const float* points, int count, const lp_ink_snap_options* o, lp_ink_snap* out,
                   leyenda::ink::SnapOptions& so) {
    if (!points || count < 2 || !out || out->size < sizeof(lp_ink_snap) || (o && o->size < sizeof(lp_ink_snap_options)))
        return fail(LP_ERR_ARGUMENT, "null argument or fewer than two points");
    if (o && (!(o->width >= 0) || !(o->max_angle >= 0 && o->max_angle < 90)))
        return fail(LP_ERR_ARGUMENT, "width must be 0 or more and max_angle 0 to 90");
    so = {};
    if (o) so.highlighter = o->tool == LP_INK_SNAP_HIGHLIGHTER, so.width = o->width, so.byPiece = o->by_char != 0;
    if (o && o->max_angle > 0) so.maxAngle = o->max_angle;
    const uint32_t sz = out->size;
    std::memset(out, 0, sizeof *out);
    out->size = sz;
    return LP_OK;
}

int snapKind(leyenda::ink::SnapKind k) {
    using leyenda::ink::SnapKind;
    switch (k) {
    case SnapKind::Underline: return LP_MARKUP_UNDERLINE;
    case SnapKind::StrikeOut: return LP_MARKUP_STRIKEOUT;
    case SnapKind::Squiggly: return LP_MARKUP_SQUIGGLY;
    case SnapKind::Highlight: return LP_MARKUP_HIGHLIGHT;
    default: return 0;
    }
}

}  // namespace leyenda::capi
}  // extern "C++"

lp_status lp_snap_ink_text(const lp_text* text, const float* points, int count, const lp_ink_snap_options* o,
                           lp_ink_snap* out) {
    leyenda::ink::SnapOptions so;
    if (!text) return fail(LP_ERR_ARGUMENT, "null text");
    if (lp_status st = leyenda::capi::snapArgs(points, count, o, out, so); st != LP_OK) return st;
    LP_GUARD_BEGIN
    const TextPage& tp = *text->t;
    const auto& chars = tp.chars();
    std::vector<leyenda::ink::SnapLine> lines;
    std::vector<uint32_t> firstOf;
    for (const TextPage::Line& ln : tp.lines()) {
        // The line's direction and the way up its letters, from its glyphs' quads.
        double dx = 0, dy = 0, ux = 0, uy = 0;
        std::vector<double> sizes, heights;
        for (uint32_t i = ln.first; i < ln.first + ln.count && i < chars.size(); ++i) {
            const TextPage::Char& c = chars[i];
            if ((c.flags & kTextSynthetic) || c.u == U' ' || c.u == U'\t') continue;
            const float* p = c.q.p;
            dx += p[2] - p[0], dy += p[3] - p[1], ux += p[6] - p[0], uy += p[7] - p[1];
            sizes.push_back(c.size);
        }
        const double dl = std::hypot(dx, dy);
        if (sizes.empty() || !(dl > 0)) continue;
        leyenda::ink::SnapLine L;
        L.dx = dx / dl, L.dy = dy / dl;
        const double along = ux * L.dx + uy * L.dy;
        double nx = ux - along * L.dx, ny = uy - along * L.dy;
        const double nl = std::hypot(nx, ny);
        if (!(nl > 0)) continue;
        L.nx = nx / nl, L.ny = ny / nl;
        std::nth_element(sizes.begin(), sizes.begin() + long(sizes.size() / 2), sizes.end());
        L.em = sizes[sizes.size() / 2];
        if (!(L.em > 0)) continue;
        const float* p0 = chars[ln.first].q.p;
        L.ox = p0[0], L.oy = p0[1];
        std::vector<double> bottoms;
        int word = 0;
        bool inWord = false;
        for (uint32_t i = ln.first; i < ln.first + ln.count && i < chars.size(); ++i) {
            const TextPage::Char& c = chars[i];
            double lo = 1e300, hi = -1e300, vlo = 1e300, vhi = -1e300;
            for (int k = 0; k < 4; ++k) {
                const double x = c.q.p[2 * k] - L.ox, y = c.q.p[2 * k + 1] - L.oy;
                const double u = x * L.dx + y * L.dy, v = x * L.nx + y * L.ny;
                lo = std::min(lo, u), hi = std::max(hi, u), vlo = std::min(vlo, v), vhi = std::max(vhi, v);
            }
            const bool space = (c.flags & kTextSynthetic) || c.u == U' ' || c.u == U'\t' || c.u == U'\n';
            if (!space) bottoms.push_back(vlo), heights.push_back(vhi - vlo);
            if (space) inWord = false;
            else if (!inWord) inWord = true, ++word;
            L.u0.push_back(lo), L.u1.push_back(hi), L.word.push_back(space ? -1 : word);
        }
        // Quads run from the font's descent to its ascent, about a fifth and four fifths of their height.
        std::nth_element(bottoms.begin(), bottoms.begin() + long(bottoms.size() / 2), bottoms.end());
        std::nth_element(heights.begin(), heights.begin() + long(heights.size() / 2), heights.end());
        const double h = heights[heights.size() / 2], base = bottoms[bottoms.size() / 2] + 0.2 * h;
        L.ox += base * L.nx, L.oy += base * L.ny;
        L.descent = -0.2 * h / L.em, L.ascent = 0.8 * h / L.em;
        lines.push_back(std::move(L));
        firstOf.push_back(ln.first);
    }
    const leyenda::ink::SnapResult r = leyenda::ink::snapStroke(points, count, lines, so);
    out->kind = leyenda::capi::snapKind(r.kind);
    if (!out->kind) return LP_OK;
    out->first = int(firstOf[size_t(r.line)]) + r.first;
    out->count = r.count;
    out->margin = r.margin;
    std::vector<Quad> q;
    tp.selection(size_t(out->first), size_t(out->count), q);
    for (size_t k = 0; k < q.size() && k < 16; ++k) toQuad(q[k], &out->quads[k]);
    out->quad_count = int(std::min<size_t>(q.size(), 16));
    if (!out->quad_count) out->kind = 0;
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_snap_ink(lp_document* d, int page, const char* inkId, const lp_ink_snap* snap, char* id,
                               size_t idCap) {
    if (!d || !inkId || !snap || snap->size < sizeof(lp_ink_snap)) return fail(LP_ERR_ARGUMENT, "null argument");
    if (snap->kind != LP_MARKUP_UNDERLINE && snap->kind != LP_MARKUP_STRIKEOUT && snap->kind != LP_MARKUP_SQUIGGLY &&
        snap->kind != LP_MARKUP_HIGHLIGHT)
        return fail(LP_ERR_ARGUMENT, "nothing to snap to (kind 0: keep the ink)");
    if (snap->quad_count <= 0 || snap->quad_count > 16) return fail(LP_ERR_ARGUMENT, "no quads");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::string name;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, inkId, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        if (ref.t != ObjType::Ref) return fail(LP_ERR_UNSUPPORTED, "the annotation is not an indirect object");
        const Obj* sub = ad->get("Subtype");
        if (!sub || !sub->isName("Ink")) return fail(LP_ERR_ARGUMENT, "not an ink annotation");
        lp_markup m;
        lp_markup_init(&m, snap->kind);
        m.quads = snap->quads;
        m.quad_count = snap->quad_count;
        if (const Obj* c = ad->get("C")) {
            const Obj ca = doc.resolve(*c);
            if (ca.t == ObjType::Arr && ca.a->v.size() == 3)
                for (int i = 0; i < 3; ++i) m.color[i] = float(std::clamp(doc.resolve(ca.a->v[size_t(i)]).num(0), 0.0, 1.0));
        }
        if (const Obj* ca = ad->get("CA")) m.opacity = float(std::clamp(doc.resolve(*ca).num(1), 0.0, 1.0));
        MarkupSpec spec;
        const KindInfo* info = nullptr;
        if (!toSpec(&m, spec, info)) return fail(LP_ERR_ARGUMENT, "bad quads");
        Obj r;
        const Dict* found;
        do name = "lp-" + randomHex(8);
        while (findAnnot(doc, pd, name.c_str(), r, found));
        Dict* nd = buildMarkup(doc, spec, *info, m, pref, nullptr, name);
        if (!nd) return fail(LP_ERR_ARGUMENT, "the quads cannot be drawn");
        if (const Obj* t = ad->get("T")) dictSet(*nd, "T", *t);
        dictSet(*nd, "LPSrcInk", ref);  // the ink object stays, out of the page's annotations, for undo
        const uint32_t an = doc.newObjectNumber();
        doc.setObject(an, makeDict(nd));
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        for (Obj& o : refs)
            if (o.t == ObjType::Ref && o.ref.num == ref.ref.num) o = makeRef(an, 0);
        setPageAnnots(doc, pref, pd, arrayNum, refs);
        step.commit();
    }
    edited(d, page);
    if (id && idCap) {
        const size_t k = std::min(idCap - 1, name.size());
        std::memcpy(id, name.data(), k);
        id[k] = 0;
    }
    return LP_OK;
    LP_GUARD_END
}

lp_status lp_document_unsnap_ink(lp_document* d, int page, const char* id, char* inkId, size_t idCap) {
    if (!d || !id) return fail(LP_ERR_ARGUMENT, "null argument");
    LP_GUARD_BEGIN
    LP_REQUIRE_WHOLE(d);
    std::lock_guard<std::mutex> sk(d->saveMu);
    RefId pref;
    const Dict* pd;
    if (lp_status st = editTarget(d, page, pref, pd); st != LP_OK) return st;
    Document& doc = *d->doc;
    std::string name;
    {
        std::unique_lock<std::shared_mutex> use(d->use);
        auto lk = doc.editLock();
        EditStep step(d, {page});
        Obj ref;
        const Dict* ad;
        if (!findAnnot(doc, pd, id, ref, ad)) return fail(LP_ERR_ARGUMENT, "no annotation with that id on the page");
        const Obj* src = ad->get("LPSrcInk");
        const Dict* ink = src && src->t == ObjType::Ref ? doc.dictOf(*src) : nullptr;
        const Obj* sub = ink ? ink->get("Subtype") : nullptr;
        if (!ink || !sub || !sub->isName("Ink")) return fail(LP_ERR_ARGUMENT, "the annotation was not made from ink");
        if (const Obj* nm = ink->get("NM")) name = textString(doc.resolve(*nm));
        uint32_t arrayNum;
        std::vector<Obj> refs = pageAnnots(doc, pd, arrayNum);
        for (Obj& o : refs)
            if (ref.t == ObjType::Ref ? (o.t == ObjType::Ref && o.ref.num == ref.ref.num) : doc.dictOf(o) == ad) o = *src;
        setPageAnnots(doc, pref, pd, arrayNum, refs);
        step.commit();
    }
    edited(d, page);
    if (inkId && idCap) {
        const size_t k = std::min(idCap - 1, name.size());
        std::memcpy(inkId, name.data(), k);
        inkId[k] = 0;
    }
    return LP_OK;
    LP_GUARD_END
}

int lp_annots_snapped(const lp_annots* a, int i) {
    if (!a || i < 0 || size_t(i) >= a->a.size()) return 0;
    return a->a[size_t(i)].snapped ? 1 : 0;
}
