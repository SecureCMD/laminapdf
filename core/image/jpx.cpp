// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "image/jpx.h"

#include <openjpeg.h>

#include <algorithm>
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
    bool open(const uint8_t* d, size_t n, int reduce, bool indices = false) {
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
        // The library's count is of helpers: with 1 a helper decodes while this thread waits, with 0 this one decodes.
        if (const int helpers = jpxThreads(); reduce >= 0 && helpers > 1) opj_codec_set_threads(codec, helpers);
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
            // Each resolution's subbands are cut in code-blocks; with the coarser levels they add up to about
            // 4/3 of the finest one's count, set up whatever region or reduction is decoded.
            info.codeBlocks = 0;
            for (OPJ_UINT32 i = 0; i < im->numcomps && i < ci->nbcomps; ++i) {
                const int64_t cw = int64_t(1) << std::min<OPJ_UINT32>(tc[i].cblkw, 15);
                const int64_t ch = int64_t(1) << std::min<OPJ_UINT32>(tc[i].cblkh, 15);
                const int64_t dx = std::max<OPJ_UINT32>(1, im->comps[i].dx), dy = std::max<OPJ_UINT32>(1, im->comps[i].dy);
                const int64_t w = (int64_t(info.w) + dx - 1) / dx, h = (int64_t(info.h) + dy - 1) / dy;
                info.codeBlocks += ((w + cw - 1) / cw) * ((h + ch - 1) / ch) * 4 / 3;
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

bool jpxDecode(const uint8_t* data, size_t len, int reduce, const int* area, bool raw, JpxImage& out) {
    JpxInfo info;
    {
        Codec probe;
        if (!probe.open(data, len, -1, raw)) return false;
        fillInfo(probe, info);
    }
    if (info.w <= 0 || info.h <= 0) return false;
    // Tiny code-blocks over a huge image: OpenJPEG sets every one of them up before decoding anything.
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
    Codec c;
    if (!c.open(data, len, reduce, raw)) return false;
    opj_image_t* im = c.image;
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
    // Output grid: component 0's resolution, others resampled (nearest) to it.
    const opj_image_comp_t& c0 = im->comps[0];
    int ow = int(c0.w), oh = int(c0.h);
    if (ow <= 0 || oh <= 0 || !c0.data) return false;
    // subsampled component 0 (rare): use the largest component grid instead
    for (OPJ_UINT32 i = 1; i < im->numcomps; ++i)
        if (int(im->comps[i].w) > ow) { ow = int(im->comps[i].w); oh = int(im->comps[i].h); }
    int nc = int(im->numcomps);
    out.w = ow; out.h = oh; out.comps = nc; out.info = info;
    out.px.assign(size_t(ow) * oh * nc, 0);
    for (int ci = 0; ci < nc; ++ci) {
        const opj_image_comp_t& cp = im->comps[ci];
        if (!cp.data || cp.w == 0 || cp.h == 0) continue;
        int prec = int(cp.prec);
        int off = cp.sgnd ? 1 << (prec - 1) : 0;
        int shift = raw ? 0 : prec - 8;
        int maxv = prec >= 31 ? 0x7fffffff : (1 << prec) - 1;
        std::vector<int> xmap(static_cast<size_t>(ow));
        for (int x = 0; x < ow; ++x) xmap[size_t(x)] = std::min(int(cp.w) - 1, int(int64_t(x) * cp.w / ow));
        for (int y = 0; y < oh; ++y) {
            int sy = std::min(int(cp.h) - 1, int(int64_t(y) * cp.h / oh));
            const OPJ_INT32* row = cp.data + size_t(sy) * cp.w;
            uint8_t* o = &out.px[size_t(y) * ow * nc + size_t(ci)];
            for (int x = 0; x < ow; ++x) {
                int v = row[xmap[size_t(x)]] + off;
                if (shift > 0) v >>= shift;
                else if (shift < 0) v = int(int64_t(std::clamp(v, 0, maxv)) * 255 / std::max(1, maxv));
                o[size_t(x) * nc] = uint8_t(std::clamp(v, 0, 255));
            }
        }
    }
    if (info.ycc && nc >= 3 && !raw) {  // sYCC -> RGB (ITU-R BT.601 full range)
        for (size_t i = 0; i < size_t(ow) * oh; ++i) {
            uint8_t* p = &out.px[i * nc];
            float y = p[0], cb = p[1] - 128.f, cr = p[2] - 128.f;
            p[0] = uint8_t(std::clamp(int(y + 1.402f * cr + .5f), 0, 255));
            p[1] = uint8_t(std::clamp(int(y - 0.344136f * cb - 0.714136f * cr + .5f), 0, 255));
            p[2] = uint8_t(std::clamp(int(y + 1.772f * cb + .5f), 0, 255));
        }
    }
    return true;
}

}  // namespace leyenda
