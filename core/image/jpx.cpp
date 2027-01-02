// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "image/jpx.h"

#include <openjpeg.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "cpu/thread_limit.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace leyenda {

namespace {

struct MemSrc {
    const uint8_t* p;
    size_t n, pos = 0;
};

OPJ_SIZE_T readFn(void* buf, OPJ_SIZE_T n, void* user) {
    auto* m = static_cast<MemSrc*>(user);
    if (m->pos >= m->n) return OPJ_SIZE_T(-1);
    size_t k = std::min<size_t>(n, m->n - m->pos);
    memcpy(buf, m->p + m->pos, k);
    m->pos += k;
    return k;
}
OPJ_OFF_T skipFn(OPJ_OFF_T n, void* user) {
    auto* m = static_cast<MemSrc*>(user);
    if (n < 0) {
        size_t back = std::min<size_t>(size_t(-n), m->pos);
        m->pos -= back;
        return -OPJ_OFF_T(back);
    }
    size_t k = std::min<size_t>(size_t(n), m->n - m->pos);
    m->pos += k;
    return OPJ_OFF_T(k);
}
OPJ_BOOL seekFn(OPJ_OFF_T n, void* user) {
    auto* m = static_cast<MemSrc*>(user);
    if (n < 0 || size_t(n) > m->n) return OPJ_FALSE;
    m->pos = size_t(n);
    return OPJ_TRUE;
}
void quiet(const char*, void*) {}

// OpenJPEG's own code-block parallelism (one big image is otherwise decoded on one core).
// Threads inside one decode. On Android a scanned page is often one big image and one tile waits for the
// whole decode: devices with at least four cores decode with two OpenJPEG workers. Smaller devices and
// iPhones keep one worker.
int threads() {
#if defined(__ANDROID__)
    return std::thread::hardware_concurrency() >= 4 ? 2 : 1;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    return 1;
#else
    static const int n = int(std::clamp(std::thread::hardware_concurrency(), 1u, 4u));
    return n;
#endif
}

struct Codec {
    opj_codec_t* codec = nullptr;
    opj_stream_t* stream = nullptr;
    opj_image_t* image = nullptr;
    MemSrc src;
    ~Codec() {
        if (image) opj_image_destroy(image);
        if (stream) opj_stream_destroy(stream);
        if (codec) opj_destroy_codec(codec);
    }
    // reduce < 0: header only. indices: the samples as coded, without the file's palette (the PDF's Indexed
    // colour space maps them).
    bool open(const uint8_t* d, size_t n, int reduce, bool indices = false, int nthreads = 0) {
        if (n < 12) return false;
        static const uint8_t jp2sig[] = {0, 0, 0, 0x0c, 'j', 'P', ' ', ' ', 0x0d, 0x0a, 0x87, 0x0a};
        bool jp2 = memcmp(d, jp2sig, 12) == 0;
        if (!jp2 && !(d[0] == 0xff && d[1] == 0x4f)) return false;
        codec = opj_create_decompress(jp2 ? OPJ_CODEC_JP2 : OPJ_CODEC_J2K);
        if (!codec) return false;
        opj_set_info_handler(codec, quiet, nullptr);
        opj_set_warning_handler(codec, quiet, nullptr);
        opj_set_error_handler(codec, quiet, nullptr);
        opj_dparameters_t prm;
        opj_set_default_decoder_parameters(&prm);
        prm.cp_reduce = OPJ_UINT32(std::max(0, reduce));
        if (indices) prm.flags |= OPJ_DPARAMETERS_IGNORE_PCLR_CMAP_CDEF_FLAG;
        if (!opj_setup_decoder(codec, &prm)) return false;
        // One thread is the caller's own: OpenJPEG would start a worker for it and wait on it at every code-block.
        const int t = nthreads > 0 ? nthreads : jpxThreads();
        if (reduce >= 0) opj_codec_set_threads(codec, t > 1 ? t : 0);
        src = {d, n, 0};
        stream = opj_stream_create(1 << 16, OPJ_TRUE);
        if (!stream) return false;
        opj_stream_set_user_data(stream, &src, nullptr);
        opj_stream_set_user_data_length(stream, n);
        opj_stream_set_read_function(stream, readFn);
        opj_stream_set_skip_function(stream, skipFn);
        opj_stream_set_seek_function(stream, seekFn);
        return opj_read_header(stream, codec, &image) && image && image->numcomps > 0;
    }
};

void fillInfo(Codec& c, JpxInfo& info) {
    opj_image_t* im = c.image;
    info.w = int(im->x1 - im->x0);
    info.h = int(im->y1 - im->y0);
    info.comps = int(im->numcomps);
    info.prec = int(im->comps[0].prec);
    info.ycc = im->color_space == OPJ_CLRSPC_SYCC || im->color_space == OPJ_CLRSPC_EYCC;
    switch (im->color_space) {
        case OPJ_CLRSPC_GRAY: info.colorComps = 1; break;
        case OPJ_CLRSPC_SRGB: case OPJ_CLRSPC_SYCC: case OPJ_CLRSPC_EYCC: info.colorComps = 3; break;
        case OPJ_CLRSPC_CMYK: info.colorComps = 4; break;
        default: info.colorComps = 0; break;
    }
    info.alpha = -1;
    for (OPJ_UINT32 i = 0; i < im->numcomps; ++i)
        if (im->comps[i].alpha) { info.alpha = int(i); break; }
    // No cdef box: a component beyond the colour space's is an (unassociated) alpha channel.
    if (info.alpha < 0 && info.colorComps > 0 && int(im->numcomps) == info.colorComps + 1) info.alpha = info.colorComps;
    info.levels = 0;
    if (opj_codestream_info_v2_t* ci = opj_get_cstr_info(c.codec)) {
        if (const opj_tccp_info_t* tc = ci->m_default_tile_info.tccp_info) {
            info.levels = int(tc[0].numresolutions) - 1;
            // Each resolution is cut in precincts, and its subbands in code-blocks no larger than a precinct (half
            // one past the lowest resolution), all set up whatever region or reduction is decoded: tiny precincts
            // over a huge image make as many blocks as pixels.
            info.codeBlocks = 0;
            const auto cells = [](int64_t n, int e) { return (n + (int64_t(1) << e) - 1) >> e; };
            for (OPJ_UINT32 i = 0; i < im->numcomps && i < ci->nbcomps; ++i) {
                const opj_tccp_info_t& t = tc[i];
                const int64_t dx = std::max<OPJ_UINT32>(1, im->comps[i].dx), dy = std::max<OPJ_UINT32>(1, im->comps[i].dy);
                const int64_t w = (int64_t(info.w) + dx - 1) / dx, h = (int64_t(info.h) + dy - 1) / dy;
                const int res = int(std::clamp<OPJ_UINT32>(t.numresolutions, 1, OPJ_J2K_MAXRLVLS));
                for (int r = 0; r < res; ++r) {
                    const int down = res - 1 - r;
                    const int64_t rw = cells(w, down), rh = cells(h, down);
                    // Without the precinct flag the precincts are as large as they can be.
                    const bool prc = t.csty & 0x01;
                    const int px = prc ? int(std::min<OPJ_UINT32>(t.prcw[r], 15)) : 15;
                    const int py = prc ? int(std::min<OPJ_UINT32>(t.prch[r], 15)) : 15;
                    const int bandX = r ? std::max(px - 1, 0) : px, bandY = r ? std::max(py - 1, 0) : py;
                    const int cbx = std::min(int(std::min<OPJ_UINT32>(t.cblkw, 15)), bandX);
                    const int cby = std::min(int(std::min<OPJ_UINT32>(t.cblkh, 15)), bandY);
                    const int64_t bw = r ? cells(rw, 1) : rw, bh = r ? cells(rh, 1) : rh;
                    info.codeBlocks += cells(rw, px) * cells(rh, py) + (r ? 3 : 1) * cells(bw, cbx) * cells(bh, cby);
                }
            }
        }
        opj_destroy_cstr_info(&ci);
    }
}

}  // namespace

bool jpxInfo(const uint8_t* data, size_t len, JpxInfo& out) {
    Codec c;
    if (!c.open(data, len, -1)) return false;
    fillInfo(c, out);
    return out.w > 0 && out.h > 0;
}

namespace {
constexpr int64_t kMaxDecodedBytes = int64_t(1) << 30;
constexpr int64_t kMaxCodeBlocks = int64_t(1) << 21;
}  // namespace

int jpxThreads() { return ThreadLimit::cap(threads()); }

namespace {
// The tile grid of a codestream (from its main header).
struct TileGrid {
    int64_t x0 = 0, y0 = 0, dx = 0, dy = 0;  // origin and size of a tile, on the reference grid
    int nx = 0, ny = 0;                      // tiles across and down
};

// One component's samples as OpenJPEG gives them, on its own grid at the decoded resolution: w x h from (x0, y0).
struct CompPlane {
    int64_t x0 = 0, y0 = 0;
    uint32_t w = 0, h = 0, dx = 1, dy = 1, prec = 8;
    bool sgnd = false;
    std::vector<OPJ_INT32> data;
};

constexpr int64_t kJpxPiecesMinPx = int64_t(1) << 16;  // pixels from which a tiled image is decoded in pieces

// How a component's samples become 8-bit ones: signed ones offset to unsigned, then the precision scaled to 8 bits
// (raw: the values kept, clamped).
struct SampleTo8 {
    int off = 0, shift = 0, maxv = 255;
    SampleTo8(uint32_t prec, bool sgnd, bool raw) {
        const int p = int(prec);
        off = sgnd ? 1 << (p - 1) : 0;
        shift = raw ? 0 : p - 8;
        maxv = p >= 31 ? 0x7fffffff : (1 << p) - 1;
    }
    uint8_t operator()(OPJ_INT32 s) const {
        int v = s + off;
        if (shift > 0) v >>= shift;
        else if (shift < 0) v = int(int64_t(std::clamp(v, 0, maxv)) * 255 / std::max(1, maxv));
        return uint8_t(std::clamp(v, 0, 255));
    }
};

// sYCC -> RGB (ITU-R BT.601 full range), in place on the first three samples of a pixel.
inline void yccToRgb(uint8_t* p) {
    const float y = p[0], cb = p[1] - 128.f, cr = p[2] - 128.f;
    p[0] = uint8_t(std::clamp(int(y + 1.402f * cr + .5f), 0, 255));
    p[1] = uint8_t(std::clamp(int(y - 0.344136f * cb - 0.714136f * cr + .5f), 0, 255));
    p[2] = uint8_t(std::clamp(int(y + 1.772f * cb + .5f), 0, 255));
}

// Where decoded pieces can go straight: the 8-bit interleaved output of an image whose components all lie on the
// full grid (no subsampling), w x h from (x0, y0) at the decoded resolution.
struct PieceSink {
    uint8_t* px = nullptr;
    int64_t x0 = 0, y0 = 0;
    uint32_t w = 0, h = 0;
    int nc = 0;
    bool raw = false, ycc = false;
};

// A whole image decoded as rectangles of whole tiles on up to 'n' threads, each piece with its own codec on one thread,
// then put together. Tiles are coded independently (ISO 15444-1 B.3), and a decode area on tile boundaries takes
// exactly the samples of those tiles, at any resolution reduction: the same samples as one decode of the whole.
// False (the caller then decodes it whole) when the grid does not split, or any piece fails or does not fit.
// With 'sink', each piece is written into it as 8-bit samples by the thread that decoded it, and 'planes' stays empty.
bool decodeTilePieces(const uint8_t* data, size_t len, int reduce, bool raw, const opj_image_t& hdr, const TileGrid& g,
                      int n, std::vector<CompPlane>& planes, const PieceSink* sink = nullptr) {
    // More pieces than threads, taken in turn, so that a short last row of tiles does not leave threads idle: each
    // row of tiles (or band of rows) cut across into columns, about three pieces per thread.
    const int want = 3 * n;
    const int bandsY = std::min(want, g.ny), bandsX = std::min(std::max(1, want / bandsY), g.nx);
    if (bandsY * bandsX < 2) return false;
    struct Piece { int64_t x0, y0, x1, y1; std::vector<CompPlane> comps; int64_t written = 0; bool ok = false; };
    std::vector<Piece> pieces;
    const int64_t ix0 = hdr.x0, iy0 = hdr.y0, ix1 = hdr.x1, iy1 = hdr.y1;
    auto edge = [](int64_t o, int64_t d, int k, int tiles, int bands, int64_t lo, int64_t hi) {  // band k's start
        return std::clamp(o + d * (int64_t(tiles) * k / bands), lo, hi);
    };
    for (int by = 0; by < bandsY; ++by)
        for (int bx = 0; bx < bandsX; ++bx) {
            Piece p;
            p.x0 = bx == 0 ? ix0 : edge(g.x0, g.dx, bx, g.nx, bandsX, ix0, ix1);
            p.x1 = bx == bandsX - 1 ? ix1 : edge(g.x0, g.dx, bx + 1, g.nx, bandsX, ix0, ix1);
            p.y0 = by == 0 ? iy0 : edge(g.y0, g.dy, by, g.ny, bandsY, iy0, iy1);
            p.y1 = by == bandsY - 1 ? iy1 : edge(g.y0, g.dy, by + 1, g.ny, bandsY, iy0, iy1);
            if (p.x1 <= p.x0 || p.y1 <= p.y0) return false;
            pieces.push_back(std::move(p));
        }
    auto run = [&](Piece& p) {
        Codec c;
        if (!c.open(data, len, reduce, raw, 1)) return;
        opj_image_t* im = c.image;
        if (!opj_set_decode_area(c.codec, im, OPJ_INT32(p.x0), OPJ_INT32(p.y0), OPJ_INT32(p.x1), OPJ_INT32(p.y1))) return;
        if (!opj_decode(c.codec, c.stream, im)) return;
        opj_end_decompress(c.codec, c.stream);
        if (sink) {
            if (int(im->numcomps) != sink->nc) return;
            int64_t ox = 0, oy = 0;
            uint32_t pw = 0, ph = 0;
            for (OPJ_UINT32 i = 0; i < im->numcomps; ++i) {
                const opj_image_comp_t& cp = im->comps[i];
                if (cp.dx != 1 || cp.dy != 1 || (!cp.data && cp.w && cp.h)) return;
                const int64_t f = int64_t(1) << std::min<OPJ_UINT32>(cp.factor, 31);
                const int64_t qx = (int64_t(cp.x0) + f - 1) / f - sink->x0, qy = (int64_t(cp.y0) + f - 1) / f - sink->y0;
                if (i == 0) ox = qx, oy = qy, pw = cp.w, ph = cp.h;
                if (qx != ox || qy != oy || cp.w != pw || cp.h != ph) return;  // every component on the same samples
            }
            if (ox < 0 || oy < 0 || ox + pw > sink->w || oy + ph > sink->h) return;
            const int nc = sink->nc;
            for (OPJ_UINT32 i = 0; i < im->numcomps; ++i) {
                const opj_image_comp_t& cp = im->comps[i];
                if (!cp.data) continue;
                const SampleTo8 to8(cp.prec, cp.sgnd, sink->raw);
                for (uint32_t y = 0; y < ph; ++y) {
                    const OPJ_INT32* row = cp.data + size_t(y) * pw;
                    uint8_t* o = sink->px + (size_t(oy + y) * sink->w + size_t(ox)) * nc + i;
                    for (uint32_t x = 0; x < pw; ++x) o[size_t(x) * nc] = to8(row[x]);
                }
            }
            if (sink->ycc && nc >= 3 && !sink->raw)
                for (uint32_t y = 0; y < ph; ++y) {
                    uint8_t* o = sink->px + (size_t(oy + y) * sink->w + size_t(ox)) * nc;
                    for (uint32_t x = 0; x < pw; ++x) yccToRgb(o + size_t(x) * nc);
                }
            p.written = int64_t(pw) * ph;
            p.ok = true;
            return;
        }
        p.comps.resize(im->numcomps);
        for (OPJ_UINT32 i = 0; i < im->numcomps; ++i) {
            const opj_image_comp_t& cp = im->comps[i];
            CompPlane& q = p.comps[i];
            // x0, y0 stay on the component's full-resolution grid; w, h are at the decoded one (factor halvings).
            const int64_t f = int64_t(1) << std::min<OPJ_UINT32>(cp.factor, 31);
            q.x0 = (int64_t(cp.x0) + f - 1) / f, q.y0 = (int64_t(cp.y0) + f - 1) / f;
            q.w = cp.w, q.h = cp.h, q.dx = cp.dx, q.dy = cp.dy, q.prec = cp.prec, q.sgnd = cp.sgnd;
            if (!cp.data && cp.w && cp.h) return;
            if (cp.data) q.data.assign(cp.data, cp.data + size_t(cp.w) * cp.h);
        }
        p.ok = true;
    };
    std::atomic<size_t> next{0};  // at most n codecs at once: one per thread, one piece after another
    auto worker = [&] {
        for (size_t k; (k = next.fetch_add(1)) < pieces.size();) run(pieces[k]);
    };
    std::vector<std::thread> pool;
    for (int k = 1; k < std::min<int>(n, int(pieces.size())); ++k) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
    if (sink) {  // the pieces, inside the output and disjoint by their tiles, must cover it exactly
        int64_t covered = 0;
        for (const Piece& p : pieces) {
            if (!p.ok) return false;
            covered += p.written;
        }
        return covered == int64_t(sink->w) * sink->h;
    }
    for (const Piece& p : pieces)
        if (!p.ok || p.comps.size() != hdr.numcomps) return false;
    // Each component: the pieces' planes must tile it exactly, row bands of equal column bands.
    planes.assign(hdr.numcomps, CompPlane{});
    for (OPJ_UINT32 i = 0; i < hdr.numcomps; ++i) {
        CompPlane& w = planes[i];
        const CompPlane& first = pieces.front().comps[i];
        const CompPlane& last = pieces.back().comps[i];
        w.x0 = first.x0, w.y0 = first.y0, w.dx = first.dx, w.dy = first.dy, w.prec = first.prec, w.sgnd = first.sgnd;
        const int64_t W = last.x0 + last.w - w.x0, H = last.y0 + last.h - w.y0;
        if (W <= 0 || H <= 0 || W > (int64_t(1) << 30) || H > (int64_t(1) << 30)) return false;
        w.w = uint32_t(W), w.h = uint32_t(H);
        w.data.assign(size_t(W) * size_t(H), 0);
        int64_t covered = 0;
        for (const Piece& p : pieces) {
            const CompPlane& q = p.comps[i];
            if (q.prec != w.prec || q.sgnd != w.sgnd || q.dx != w.dx || q.dy != w.dy) return false;
            const int64_t ox = q.x0 - w.x0, oy = q.y0 - w.y0;
            if (ox < 0 || oy < 0 || ox + q.w > W || oy + q.h > H || q.data.size() != size_t(q.w) * q.h) return false;
            for (uint32_t y = 0; y < q.h; ++y)
                std::copy_n(q.data.data() + size_t(y) * q.w, q.w, w.data.data() + size_t(oy + y) * size_t(W) + size_t(ox));
            covered += int64_t(q.w) * q.h;
        }
        if (covered != W * H) return false;  // overlapping or missing samples
    }
    return true;
}
}  // namespace

bool jpxDecode(const uint8_t* data, size_t len, int reduce, const int* area, bool raw, JpxImage& out) {
    JpxInfo info;
    TileGrid grid;
    opj_image_t hdr{};
    bool fullGrid = true;  // no component subsampled
    {
        Codec probe;
        if (!probe.open(data, len, -1, raw)) return false;
        fillInfo(probe, info);
        if (opj_codestream_info_v2_t* ci = opj_get_cstr_info(probe.codec)) {
            grid = {int64_t(ci->tx0), int64_t(ci->ty0), int64_t(ci->tdx), int64_t(ci->tdy), int(ci->tw), int(ci->th)};
            opj_destroy_cstr_info(&ci);
        }
        hdr.x0 = probe.image->x0, hdr.y0 = probe.image->y0, hdr.x1 = probe.image->x1, hdr.y1 = probe.image->y1;
        hdr.numcomps = probe.image->numcomps;
        for (OPJ_UINT32 i = 0; i < probe.image->numcomps; ++i)
            fullGrid = fullGrid && probe.image->comps[i].dx == 1 && probe.image->comps[i].dy == 1;
    }
    if (info.w <= 0 || info.h <= 0) return false;
    // Tiny code-blocks or precincts over a huge image: OpenJPEG sets every one of them up before decoding anything.
    if (info.codeBlocks > kMaxCodeBlocks) return false;
    reduce = std::clamp(reduce, 0, std::max(0, info.levels));
    {
        // OpenJPEG holds the decoded region as 32-bit samples per component: refuse what would not fit
        // the budget, whatever the header claims.
        int64_t rw = info.w, rh = info.h;
        if (area) {
            rw = std::clamp<int64_t>(int64_t(area[2]) - area[0], 0, info.w);
            rh = std::clamp<int64_t>(int64_t(area[3]) - area[1], 0, info.h);
        }
        rw = (rw + (int64_t(1) << reduce) - 1) >> reduce;
        rh = (rh + (int64_t(1) << reduce) - 1) >> reduce;
        if (rw * rh * std::max(1, info.comps) * 4 > kMaxDecodedBytes) return false;
    }
    // The samples of each component: from pieces of whole tiles decoded side by side, or from one decode.
    std::vector<CompPlane> pieces;
    // Pieces are decoded one codec per thread, each on that thread alone: as many as the machine has, within the
    // caller's limit (ThreadLimit). Phones keep the count threads() gives them.
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
    const int nthreads = jpxThreads();
#else
    const int nthreads = ThreadLimit::cap(int(std::clamp(std::thread::hardware_concurrency(), 1u, 64u)));
#endif
    const bool pieceable = !area && nthreads > 1 && grid.nx * int64_t(grid.ny) >= 2 && grid.dx > 0 && grid.dy > 0 &&
                           int64_t(info.w) * info.h >= kJpxPiecesMinPx;
    // Components all on the full grid: each piece written straight into the output (the same samples as below, on
    // the threads that decoded them), without putting the pieces' planes together first.
    if (pieceable && fullGrid && hdr.numcomps > 0) {
        const auto cdiv = [](int64_t v, int r) { return (v + (int64_t(1) << r) - 1) >> r; };
        PieceSink sk;
        sk.x0 = cdiv(hdr.x0, reduce), sk.y0 = cdiv(hdr.y0, reduce);
        const int64_t w = cdiv(hdr.x1, reduce) - sk.x0, h = cdiv(hdr.y1, reduce) - sk.y0;
        if (w > 0 && h > 0) {
            sk.w = uint32_t(w), sk.h = uint32_t(h), sk.nc = int(hdr.numcomps), sk.raw = raw, sk.ycc = info.ycc;
            out.px.assign(size_t(w) * size_t(h) * size_t(sk.nc), 0);
            sk.px = out.px.data();
            if (decodeTilePieces(data, len, reduce, raw, hdr, grid, nthreads, pieces, &sk)) {
                out.w = int(w), out.h = int(h), out.comps = sk.nc, out.info = info;
                return true;
            }
        }
    }
    const bool split = pieceable && decodeTilePieces(data, len, reduce, raw, hdr, grid, nthreads, pieces);
    Codec c;
    opj_image_t* im = nullptr;
    std::vector<opj_image_comp_t> comps;
    if (split) {
        comps.resize(pieces.size());
        for (size_t i = 0; i < pieces.size(); ++i) {
            opj_image_comp_t& cp = comps[i];
            cp = opj_image_comp_t{};
            cp.w = pieces[i].w, cp.h = pieces[i].h, cp.dx = pieces[i].dx, cp.dy = pieces[i].dy;
            cp.prec = pieces[i].prec, cp.sgnd = pieces[i].sgnd, cp.data = pieces[i].data.data();
        }
    } else {
    if (!c.open(data, len, reduce, raw)) return false;
    im = c.image;
    if (area) {
        int x0 = std::clamp(area[0], 0, info.w), y0 = std::clamp(area[1], 0, info.h);
        int x1 = std::clamp(area[2], x0, info.w), y1 = std::clamp(area[3], y0, info.h);
        if (x1 <= x0 || y1 <= y0) return false;
        if (!opj_set_decode_area(c.codec, im, OPJ_INT32(im->x0 + x0), OPJ_INT32(im->y0 + y0), OPJ_INT32(im->x0 + x1),
                                 OPJ_INT32(im->y0 + y1)))
            return false;
    }
    if (!opj_decode(c.codec, c.stream, im)) return false;
    opj_end_decompress(c.codec, c.stream);
    comps.assign(im->comps, im->comps + im->numcomps);
    }
    const opj_image_comp_t* const allComps = comps.data();
    const OPJ_UINT32 numcomps = OPJ_UINT32(comps.size());
    // Output grid: component 0's resolution, others resampled (nearest) to it.
    const opj_image_comp_t& c0 = allComps[0];
    int ow = int(c0.w), oh = int(c0.h);
    if (ow <= 0 || oh <= 0 || !c0.data) return false;
    // subsampled component 0 (rare): use the largest component grid instead
    for (OPJ_UINT32 i = 1; i < numcomps; ++i)
        if (int(allComps[i].w) > ow) { ow = int(allComps[i].w); oh = int(allComps[i].h); }
    int nc = int(numcomps);
    out.w = ow; out.h = oh; out.comps = nc; out.info = info;
    out.px.assign(size_t(ow) * oh * nc, 0);
    for (int ci = 0; ci < nc; ++ci) {
        const opj_image_comp_t& cp = allComps[ci];
        if (!cp.data || cp.w == 0 || cp.h == 0) continue;
        const SampleTo8 to8(cp.prec, cp.sgnd, raw);
        std::vector<int> xmap(static_cast<size_t>(ow));
        for (int x = 0; x < ow; ++x) xmap[size_t(x)] = std::min(int(cp.w) - 1, int(int64_t(x) * cp.w / ow));
        for (int y = 0; y < oh; ++y) {
            int sy = std::min(int(cp.h) - 1, int(int64_t(y) * cp.h / oh));
            const OPJ_INT32* row = cp.data + size_t(sy) * cp.w;
            uint8_t* o = &out.px[size_t(y) * ow * nc + size_t(ci)];
            for (int x = 0; x < ow; ++x) o[size_t(x) * nc] = to8(row[xmap[size_t(x)]]);
        }
    }
    if (info.ycc && nc >= 3 && !raw)
        for (size_t i = 0; i < size_t(ow) * oh; ++i) yccToRgb(&out.px[i * nc]);
    return true;
}

}  // namespace leyenda
