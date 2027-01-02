// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Image decoding (raw/Flate/LZW, DCT via libjpeg-turbo, JPX via OpenJPEG), colour conversion, masks, mips.
#include "image/image.h"
#include "cpu/thread_limit.h"
#include "image/for_rows.h"
#include "image/jpx.h"
#include "cpu/whole.h"
#include "color/cmyk.h"
#include "color/color.h"
#include "fastpath/fast_reduce.h"

#include <turbojpeg.h>
#include <jpeglib.h>
#include <csetjmp>

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <tuple>

namespace leyenda {

namespace {
std::atomic<uint64_t> g_useClock{0};
const ImageLevel* touch(const ImageLevel* l) {
    if (l) l->used.store(g_useClock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return l;
}
}  // namespace

namespace {


// Unpacks one row of 'w' single-component samples at bpc <= 8 into codes.
void unpackCodes(const uint8_t* row, int w, int bpc, uint8_t* out) {
    if (bpc == 8) { memcpy(out, row, size_t(w)); return; }
    const int per = 8 / bpc, mask = (1 << bpc) - 1;
    for (int x = 0; x < w; ++x) out[x] = uint8_t((row[x / per] >> (8 - bpc * (x % per + 1))) & mask);
}

// The bits set in each byte.
constexpr std::array<uint8_t, 256> kByteBits = [] {
    std::array<uint8_t, 256> t{};
    for (unsigned v = 0; v < 256; ++v) t[v] = uint8_t(std::popcount(v));
    return t;
}();

// Unpacks one row of 'n' components at 'bpc' bits into normalized floats after applying Decode.
void unpackRow(const uint8_t* row, int w, int comps, int bpc, const float* dmin, const float* dmax, float* out) {
    int n = w * comps;
    float maxv = float((1u << std::min(bpc, 16)) - 1);
    for (int i = 0; i < n; ++i) {
        uint32_t v;
        switch (bpc) {
            case 8: v = row[i]; break;
            case 16: v = uint32_t(row[2 * i]) << 8 | row[2 * i + 1]; break;
            case 1: v = (row[i >> 3] >> (7 - (i & 7))) & 1; break;
            case 2: v = (row[i >> 2] >> (6 - 2 * (i & 3))) & 3; break;
            case 4: v = (row[i >> 1] >> (4 - 4 * (i & 1))) & 15; break;
            default: v = 0;
        }
        int c = i % comps;
        out[i] = dmin[c] + float(v) / maxv * (dmax[c] - dmin[c]);
    }
}

std::string_view lastFilter(Document& doc, const Dict* d) {
    const Obj* f = d->get("Filter");
    if (!f) return {};
    Obj o = doc.resolve(*f);
    if (o.t == ObjType::Name) return o.str();
    if (o.t == ObjType::Arr && !o.a->v.empty()) return doc.resolve(o.a->v.back()).str();
    return {};
}

}  // namespace

// ---------------------------------------------------------------- ImageEntry
// Decodes a DCT stream at 1/denom, optionally cropped to (cx, cy, cw, ch) in the scaled grid (cw = 0: whole).
namespace {
// A call that succeeded, or only warned (a stream slightly off the standard still decodes, as elsewhere).
bool tjOk(tjhandle tj, int rc) { return rc == 0 || tj3GetErrorCode(tj) == TJERR_WARNING; }
// Where a JPEG stream starts: a few stray bytes (white space after an inline image's ID) may come first.
size_t jpegStart(const uint8_t* data, size_t size) {
    for (size_t i = 0; i < 16 && i + 1 < size; ++i)
        if (data[i] == 0xFF && data[i + 1] == 0xD8) return i;
    return 0;
}

// Where the frame header (SOF) gives its height: the offset of its two bytes, or 0 when not found.
size_t sofHeightAt(const uint8_t* d, size_t n) {
    for (size_t i = 2; i + 9 < n && d[i] == 0xFF;) {
        const uint8_t m = d[i + 1];
        if (m == 0xFF) { ++i; continue; }  // fill byte
        if (m == 0xDA || m == 0xD9) break;
        const size_t len = size_t(d[i + 2]) << 8 | d[i + 3];
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) return i + 5;
        i += 2 + len;
    }
    return 0;
}

// Whether the headers before the first scan hold Adobe's APP14 marker (at least its 12 bytes of data, as libjpeg
// reads it). Its transform flag then decides the colour transform, and /ColorTransform is not read.
bool hasAdobeMarker(const uint8_t* d, size_t n) {
    for (size_t i = 2; i + 3 < n && d[i] == 0xFF;) {
        const uint8_t m = d[i + 1];
        if (m == 0xFF) { ++i; continue; }  // fill byte
        if (m == 0xDA || m == 0xD9) break;
        const size_t len = size_t(d[i + 2]) << 8 | d[i + 3];
        if (m == 0xEE && len >= 14 && i + 9 <= n && std::memcmp(d + i + 4, "Adobe", 5) == 0) return true;
        i += 2 + len;
    }
    return false;
}

// A baseline JPEG whose restart interval spans whole MCU rows is decoded in horizontal pieces on several threads:
// every restart resets the decoder's state, so each piece, written as a JPEG of its own (the same headers, its
// height, its segments with their markers renumbered), decodes to the same samples as the whole image (also at a
// scale of 1/2, 1/4 or 1/8: a piece starts on a multiple of 8 rows). Pieces of
// an image with subsampled components also decode a row of MCUs above and below that is then dropped: the
// upsampling of a row reads the chroma rows next to it. False when the image does not qualify or any piece
// decodes with a warning; the caller then decodes the image whole.
constexpr int64_t kJpegParallelMin = int64_t(1) << 21;  // pixels from which an image is decoded in pieces
bool decodeJpegPieces(const uint8_t* d, size_t n, int pf, int denom, uint8_t* dst, int w, int h) {
    const unsigned hw = unsigned(ThreadLimit::threads(1024));
    if (hw < 2 || int64_t(w) * h < kJpegParallelMin || n < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
    size_t sofH = 0, sos = 0;
    int ri = 0, nf = 0, hmax = 1, vmax = 1;
    bool sub = false;
    size_t i = 2;
    while (i + 4 <= n) {
        if (d[i] != 0xFF) return false;
        const uint8_t m = d[i + 1];
        if (m == 0xFF) { ++i; continue; }
        if (m == 0xD8 || m == 0xD9 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) return false;
        const size_t len = size_t(d[i + 2]) << 8 | d[i + 3];
        if (len < 2 || i + 2 + len > n) return false;
        const uint8_t* q = d + i + 4;
        if (m == 0xC0 || m == 0xC1) {
            if (sofH || len < 8) return false;
            sofH = i + 5;
            nf = q[5];
            if (nf < 1 || nf > 4 || len < size_t(8 + 3 * nf)) return false;
            int h0 = 0, v0 = 0;
            for (int k = 0; k < nf; ++k) {
                const int hs = q[7 + 3 * k] >> 4, vs = q[7 + 3 * k] & 15;
                if (hs < 1 || hs > 4 || vs < 1 || vs > 4) return false;
                hmax = std::max(hmax, hs), vmax = std::max(vmax, vs);
                if (k == 0) h0 = hs, v0 = vs;
                else if (hs != h0 || vs != v0) sub = true;
            }
        } else if (m >= 0xC2 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            return false;  // progressive, lossless, hierarchical or arithmetic
        } else if (m == 0xDD) {
            if (len != 4) return false;
            ri = int(q[0]) << 8 | q[1];
        } else if (m == 0xDA) {
            if (!sofH || len < 6 || q[0] != nf) return false;  // one scan of every component
            sos = i + 2 + len;
            break;
        }
        i += 2 + len;
    }
    if (!sos || ri <= 0) return false;
    if ((int(d[sofH]) << 8 | d[sofH + 1]) != h || (int(d[sofH + 2]) << 8 | d[sofH + 3]) != w) return false;
    if (nf == 1) hmax = vmax = 1, sub = false;  // a single component: one block per MCU
    const int mcuW = 8 * hmax, mcuH = 8 * vmax;
    const int perRow = (w + mcuW - 1) / mcuW, rows = (h + mcuH - 1) / mcuH;
    if (ri % perRow) return false;
    const int k = ri / perRow;  // MCU rows per segment
    const int nseg = (rows + k - 1) / k;
    if (nseg < 2) return false;
    // Segment j: entropy bytes [start[j], end[j]); after the last, the end of image.
    std::vector<size_t> start{sos}, end;
    for (size_t j = sos; j + 1 < n; ++j) {
        if (d[j] != 0xFF) continue;
        const uint8_t m = d[j + 1];
        if (m == 0x00 || m == 0xFF) { if (m == 0x00) ++j; continue; }
        if (m >= 0xD0 && m <= 0xD7) {
            end.push_back(j);
            start.push_back(j + 2);
            ++j;
            continue;
        }
        if (m == 0xD9) { end.push_back(j); break; }
        return false;  // another scan, DNL or anything else
    }
    if (int(end.size()) != nseg || int(start.size()) != nseg) return false;
    const int threads = int(std::min<unsigned>({hw, 8u, unsigned(nseg)}));
    if (denom != 1 && denom != 2 && denom != 4 && denom != 8) return false;
    const tjscalingfactor sf{1, denom};
    const int ps = tjPixelSize[pf];
    const size_t rowBytes = size_t(TJSCALED(w, sf)) * size_t(ps);
    std::atomic<bool> good{true};
    auto piece = [&](int t) {
        const int s0 = int(int64_t(nseg) * t / threads), s1 = int(int64_t(nseg) * (t + 1) / threads);
        if (s0 >= s1) return;
        const int a = sub && s0 > 0 ? s0 - 1 : s0, b = sub && s1 < nseg ? s1 + 1 : s1;  // segments decoded
        const int y0 = a * k * mcuH, y1 = std::min(h, b * k * mcuH);  // their rows
        const int keep0 = s0 * k * mcuH, keep1 = std::min(h, s1 * k * mcuH);
        std::vector<uint8_t> j(d, d + sos);
        j[sofH] = uint8_t((y1 - y0) >> 8), j[sofH + 1] = uint8_t(y1 - y0);
        for (int s = a; s < b; ++s) {
            if (s > a) j.push_back(0xFF), j.push_back(uint8_t(0xD0 + ((s - a - 1) & 7)));
            j.insert(j.end(), d + start[size_t(s)], d + end[size_t(s)]);
        }
        j.push_back(0xFF), j.push_back(0xD9);
        tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
        const int sy0 = y0 / denom, sk0 = keep0 / denom, sk1 = TJSCALED(keep1, sf);  // scaled rows (y0, keep0: x 8)
        std::vector<uint8_t> buf(rowBytes * size_t(TJSCALED(y1 - y0, sf)));
        const bool ok = tj && tj3DecompressHeader(tj, j.data(), j.size()) == 0 &&
                        tj3Get(tj, TJPARAM_JPEGWIDTH) == w && tj3Get(tj, TJPARAM_JPEGHEIGHT) == y1 - y0 &&
                        tj3SetScalingFactor(tj, sf) == 0 && tj3Decompress8(tj, j.data(), j.size(), buf.data(), 0, pf) == 0;
        if (tj) tj3Destroy(tj);
        if (!ok) { good = false; return; }
        memcpy(dst + rowBytes * size_t(sk0), buf.data() + rowBytes * size_t(sk0 - sy0), rowBytes * size_t(sk1 - sk0));
    };
    std::vector<std::thread> ts;
    for (int t = 1; t < threads; ++t) ts.emplace_back(piece, t);
    piece(0);
    for (auto& t : ts) t.join();
    return good;
}

// libjpeg's own interface, for what turbojpeg's cannot do: a colour transform the PDF sets against the
// markers (/ColorTransform) and component counts other than 1, 3 and 4. Errors jump back here.
struct JpegErr {
    jpeg_error_mgr pub;
    std::jmp_buf jb;
};
[[noreturn]] void jpegErrExit(j_common_ptr c) { std::longjmp(reinterpret_cast<JpegErr*>(c->err)->jb, 1); }
void jpegNoMessage(j_common_ptr, int) {}

// buf gets nc samples per pixel, w x h at 1/denom; transform: 0 none, 1 YCbCr/YCCK, -1 as the markers say (also
// when the data holds Adobe's marker).
// No object with a destructor lives in this frame (buf is the caller's), so the error longjmp skips none.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4611)
#endif
bool jpegLibDecode(const uint8_t* p, size_t n, int denom, int transform, std::vector<uint8_t>& buf, int& w, int& h,
                   int& nc) {
    jpeg_decompress_struct ci;
    JpegErr je;
    ci.err = jpeg_std_error(&je.pub);
    je.pub.error_exit = jpegErrExit;
    je.pub.emit_message = jpegNoMessage;
    jpeg_create_decompress(&ci);
    if (setjmp(je.jb)) {
        jpeg_destroy_decompress(&ci);
        return false;
    }
    jpeg_mem_src(&ci, p, static_cast<unsigned long>(n));
    jpeg_read_header(&ci, TRUE);
    nc = ci.num_components;
    if (ci.saw_Adobe_marker) transform = -1;
    if (nc == 3) {
        if (transform >= 0) ci.jpeg_color_space = transform ? JCS_YCbCr : JCS_RGB;
        ci.out_color_space = JCS_RGB;
    } else if (nc == 4) {
        if (transform >= 0) ci.jpeg_color_space = transform ? JCS_YCCK : JCS_CMYK;
        ci.out_color_space = JCS_CMYK;
    } else if (nc == 1) {
        ci.out_color_space = JCS_GRAYSCALE;
    } else {
        ci.jpeg_color_space = JCS_UNKNOWN;
        ci.out_color_space = JCS_UNKNOWN;
    }
    ci.scale_num = 1;
    ci.scale_denom = static_cast<unsigned>(denom);
    jpeg_start_decompress(&ci);
    w = int(ci.output_width), h = int(ci.output_height);
    if (w <= 0 || h <= 0 || int64_t(w) * h * nc > (int64_t(1) << 31)) {
        jpeg_destroy_decompress(&ci);
        return false;
    }
    buf.assign(size_t(w) * size_t(h) * size_t(nc), 0);
    while (ci.output_scanline < ci.output_height) {
        JSAMPROW row = buf.data() + size_t(ci.output_scanline) * size_t(w) * size_t(nc);
        jpeg_read_scanlines(&ci, &row, 1);
    }
    jpeg_abort_decompress(&ci);
    jpeg_destroy_decompress(&ci);
    return true;
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
}  // namespace

bool ImageEntry::decodeJpeg(const std::vector<uint8_t>& whole, int denom, int cx, int cy, int cw, int ch, ImageLevel& out) {
    const size_t at = jpegStart(whole.data(), whole.size());
    struct {
        const uint8_t* p;
        size_t n;
        const uint8_t* data() const { return p; }
        size_t size() const { return n; }
    } raw{whole.data() + at, whole.size() - at};
    // A frame taller than the image (0xFFFF for a height given later in a DNL marker, or just larger): the
    // image's /Height rows, as the dictionary says.
    std::vector<uint8_t> patched;
    if (const size_t hp = sofHeightAt(raw.data(), raw.size()); hp && nativeH > 0) {
        const int sofH = int(raw.data()[hp]) << 8 | raw.data()[hp + 1];
        if (sofH == 0 || sofH > nativeH) {
            patched.assign(raw.data(), raw.data() + raw.size());
            patched[hp] = uint8_t(nativeH >> 8), patched[hp + 1] = uint8_t(nativeH);
            raw = {patched.data(), patched.size()};
        }
    }
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) return false;
    bool ok = tjOk(tj, tj3DecompressHeader(tj, raw.data(), raw.size()));
    tjscalingfactor sf{1, denom};
    ok = ok && tj3SetScalingFactor(tj, sf) == 0;
    int jw = tj3Get(tj, TJPARAM_JPEGWIDTH), jh = tj3Get(tj, TJPARAM_JPEGHEIGHT);
    int jcs = tj3Get(tj, TJPARAM_COLORSPACE);
    // /ColorTransform against what the markers say, or a component count turbojpeg does not take: libjpeg.
    // Adobe's marker, when there, says it and /ColorTransform is not read.
    const int transform = hasAdobeMarker(raw.data(), raw.size()) ? -1 : colorTransform_;
    const bool against = (transform == 0 && (jcs == TJCS_YCbCr || jcs == TJCS_YCCK)) ||
                         (transform == 1 && (jcs == TJCS_RGB || jcs == TJCS_CMYK));
    if (!ok || jcs < 0 || against) {
        tj3Destroy(tj);
        return decodeJpegLib(raw.data(), raw.size(), denom, cx, cy, cw, ch, out);
    }
    int ow = TJSCALED(jw, sf), oh = TJSCALED(jh, sf);
    if (ok && cw > 0) {
        cw = std::min(cw, ow - cx); ch = std::min(ch, oh - cy);
        tjregion r{cx, cy, cw, ch};
        ok = cw > 0 && ch > 0 && tj3SetCroppingRegion(tj, r) == 0;
        ow = cw; oh = ch;
    }
    if (ok) {
        out.w = ow; out.h = oh;
        out.px.resize(size_t(ow) * oh);
        const CSInfo* cs = jpegCS_;
        static const DecodeMap kIdentity = [] {
            DecodeMap t(4);
            for (auto& c : t)
                for (int v = 0; v < 256; ++v) c[size_t(v)] = uint8_t(v);
            return t;
        }();
        const DecodeMap& map = decodeMap_ && decodeMap_->size() >= 4 ? *decodeMap_ : kIdentity;
        // The image in pieces on several threads when it qualifies (no crop), else at once.
        const bool full = cw <= 0;
        auto samples = [&](uint8_t* to, int pf) {
            return (full && decodeJpegPieces(raw.data(), raw.size(), pf, denom, to, jw, jh)) ||
                   tjOk(tj, tj3Decompress8(tj, raw.data(), raw.size(), to, 0, pf));
        };
        // Colour key (8.9.6.4) on the decoded samples, before /Decode: masked pixels lose their alpha.
        const std::vector<int>& ckey = jpegKey_;
        auto keyed = [&](const uint8_t* v, int n) {
            if (int(ckey.size()) != 2 * n) return false;
            for (int k = 0; k < n; ++k)
                if (v[k] < ckey[size_t(2 * k)] || v[k] > ckey[size_t(2 * k + 1)]) return false;
            return true;
        };
        if (jcs == TJCS_CMYK || jcs == TJCS_YCCK) {
            std::vector<uint8_t> buf(size_t(ow) * oh * 4);
            ok = samples(buf.data(), TJPF_CMYK);
            // In PDF the samples are ink amounts as decoded, whatever the Adobe marker says; Photoshop-style
            // inverted data comes with /Decode [1 0 1 0 1 0 1 0].
            if (!cs || cs->kind == CSKind::CMYK || (cs->kind == CSKind::ICC && cs->comps == 4) || cs->comps != 4) {
                const CmykGrid& g = color_->cmykFor(cs);
                uint64_t lastIn = ~uint64_t(0);  // matches no 32-bit key
                uint32_t lastOut = 0;  // flat areas repeat one colour
                for (size_t i = 0; ok && i < out.px.size(); ++i) {
                    uint32_t key;
                    memcpy(&key, &buf[i * 4], 4);
                    if (key != lastIn)
                        lastIn = key, lastOut = g.toRGBA(map[0][buf[i * 4]], map[1][buf[i * 4 + 1]], map[2][buf[i * 4 + 2]],
                                                         map[3][buf[i * 4 + 3]]);
                    out.px[i] = keyed(&buf[i * 4], 4) ? lastOut & 0x00ffffffu : lastOut;
                }
            } else {  // DeviceN / other 4-component spaces: per pixel, memoized
                uint64_t lastIn = ~uint64_t(0);  // matches no 32-bit key
                uint32_t lastOut = 0;
                for (size_t i = 0; ok && i < out.px.size(); ++i) {
                    uint32_t key;
                    memcpy(&key, &buf[i * 4], 4);
                    if (key != lastIn) {
                        float v[4];
                        for (int k = 0; k < 4; ++k) v[k] = float(map[size_t(k)][buf[i * 4 + size_t(k)]]) / 255.f;
                        lastIn = key; lastOut = color_->toRGBA(cs, v);
                    }
                    out.px[i] = keyed(&buf[i * 4], 4) ? lastOut & 0x00ffffffu : lastOut;
                }
            }
        } else if (jcs == TJCS_GRAY && cs && cs->comps == 1 && (cs->kind != CSKind::Gray || color_->grayAsInk())) {
            // Separation, ICC gray, ...: one table over the 256 codes.
            std::vector<uint8_t> buf(size_t(ow) * oh);
            ok = samples(buf.data(), TJPF_GRAY);
            uint32_t lut[256];
            const float unit = cs->kind == CSKind::Indexed ? 1.f : 1.f / 255.f;  // an index, else a fraction
            for (int v = 0; v < 256; ++v) { float f = float(map[0][size_t(v)]) * unit; lut[v] = color_->toRGBA(cs, &f); }
            for (size_t i = 0; ok && i < out.px.size(); ++i) out.px[i] = keyed(&buf[i], 1) ? lut[buf[i]] & 0x00ffffffu : lut[buf[i]];
        } else if (jcs != TJCS_GRAY && cs && cs->comps == 3 && cs->kind == CSKind::N) {
            // Three colourants (DeviceN): the decoded samples through the tint function, per pixel, memoized.
            std::vector<uint8_t> buf(size_t(ow) * oh * 3);
            ok = samples(buf.data(), TJPF_RGB);
            uint64_t lastIn = ~uint64_t(0);  // matches no 32-bit key
            uint32_t lastOut = 0;
            for (size_t i = 0; ok && i < out.px.size(); ++i) {
                const uint32_t key = uint32_t(buf[i * 3]) | uint32_t(buf[i * 3 + 1]) << 8 | uint32_t(buf[i * 3 + 2]) << 16;
                if (key != lastIn) {
                    float v[3];
                    for (int k = 0; k < 3; ++k) v[k] = float(map[size_t(k)][buf[i * 3 + size_t(k)]]) / 255.f;
                    lastIn = key, lastOut = color_->toRGBA(cs, v);
                }
                out.px[i] = keyed(&buf[i * 3], 3) ? lastOut & 0x00ffffffu : lastOut;
            }
        } else {
            ok = samples(reinterpret_cast<uint8_t*>(out.px.data()), TJPF_RGBA);
            if (ok && !ckey.empty()) {
                const int n = jcs == TJCS_GRAY ? 1 : 3;
                for (uint32_t& q : out.px) {
                    const uint8_t v[3] = {uint8_t(q), uint8_t(q >> 8), uint8_t(q >> 16)};
                    if (keyed(v, n)) q &= 0x00ffffffu;
                }
            }
            if (ok && decodeMap_) {  // gray: the one component's map on all three
                const auto& m0 = map[0];
                const auto& m1 = jcs == TJCS_GRAY ? map[0] : map[1];
                const auto& m2 = jcs == TJCS_GRAY ? map[0] : map[2];
                for (uint32_t& q : out.px)
                    q = (q & 0xff000000u) | uint32_t(m2[q >> 16 & 0xff]) << 16 | uint32_t(m1[q >> 8 & 0xff]) << 8 | m0[q & 0xff];
            }
            if (ok && (jcs != TJCS_GRAY || color_->planeIndex() >= 0)) color_->applyIccRGBA(cs, out.px.data(), out.px.size());
        }
    }
    tj3Destroy(tj);
    return ok;
}

bool ImageEntry::decodeJpegLib(const uint8_t* data, size_t size, int denom, int cx, int cy, int cw, int ch,
                               ImageLevel& out) {
    std::vector<uint8_t> buf;
    int dw = 0, dh = 0, nc = 0;
    if (!jpegLibDecode(data, size, denom, colorTransform_, buf, dw, dh, nc) || nc < 1 || nc > 32) return false;
    const CSInfo* cs = jpegCS_;
    if (cs && cs->comps != nc) cs = nullptr;
    if (!cs && nc != 1 && nc != 3 && nc != 4) return false;
    if (!cs && nc == 4) cs = &g_cmyk;
    // The region asked for, from the whole decoded image.
    int x0 = 0, y0 = 0, ow = dw, oh = dh;
    if (cw > 0) {
        x0 = std::min(cx, dw), y0 = std::min(cy, dh);
        ow = std::min(cw, dw - x0), oh = std::min(ch, dh - y0);
        if (ow <= 0 || oh <= 0) return false;
    }
    out.w = ow, out.h = oh;
    out.px.assign(size_t(ow) * size_t(oh), 0xff000000u);
    auto code = [&](int k, uint8_t v) {
        return decodeMap_ && decodeMap_->size() > size_t(k) ? (*decodeMap_)[size_t(k)][v] : v;
    };
    uint64_t lastIn = ~0ull;
    uint32_t lastOut = 0;
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x) {
            const uint8_t* s = &buf[(size_t(y0 + y) * size_t(dw) + size_t(x0 + x)) * size_t(nc)];
            uint32_t& d = out.px[size_t(y) * size_t(ow) + size_t(x)];
            if (!cs && nc == 3) {
                d = 0xff000000u | uint32_t(code(2, s[2])) << 16 | uint32_t(code(1, s[1])) << 8 | code(0, s[0]);
                continue;
            }
            if (!cs && nc == 1) {
                const uint32_t g = code(0, s[0]);
                d = 0xff000000u | g << 16 | g << 8 | g;
                continue;
            }
            uint64_t key = 0;
            for (int k = 0; k < nc && k < 8; ++k) key = key << 8 | s[k];
            if (nc > 8 || key != lastIn) {
                float v[32];
                const float unit = cs && cs->kind == CSKind::Indexed ? 1.f : 1.f / 255.f;
                for (int k = 0; k < nc; ++k) v[k] = float(code(k, s[k])) * unit;
                lastIn = key;
                lastOut = color_->toRGBA(cs, v);
            }
            d = lastOut;
        }
    return true;
}

int ImageEntry::denomFor(float need) const {
    if (jpx_) {
        for (int d : {32, 16, 8, 4, 2})
            if (1.f / d >= need) return d;
        return 1;
    }
    if (!jpeg_) {
        // Box-filtered while decoding to the power-of-two level the view needs, and kept within
        // kStreamMaxPx: a page drawn at a fraction of the images' resolution does not cache them whole.
        int f = 1;
        while (f < (1 << 20) && 1.f / float(f * 2) >= need) f *= 2;
        // no coarser than the mip chain goes (it stops once a side reaches 64 px): small images keep their detail
        while (f > 1 && !(scaledW(f / 2) > 64 && scaledH(f / 2) > 64)) f /= 2;
        while (f < (1 << 20) && int64_t(scaledW(f)) * scaledH(f) > kStreamMaxPx) f *= 2;
        return f;
    }
    for (int d : {8, 4, 2})
        if (1.f / d >= need) return d;
    return 1;
}

bool ImageEntry::tiledAt(int denom) const {
    return (jpeg_ || jpx_) && !stencil && int64_t(scaledW(denom)) * scaledH(denom) > kWholeMaxPx;
}

const ImageLevel* ImageEntry::tile(int denom, int tx, int ty, bool decodeIfMissing) {
    uint64_t key = uint64_t(denom) << 48 | uint64_t(uint32_t(tx)) << 24 | uint32_t(ty);
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = tiles_.find(key);
        if (it != tiles_.end()) return touch(it->second.get());
        if (!decodeIfMissing) return nullptr;
        if (raw_.empty() && !doc_->decode(s_, raw_, true)) return nullptr;
    }
    auto t = std::make_unique<ImageLevel>();  // decoded outside the lock: tiles decode in parallel
    if (!decodeRegion(denom, tx * kTile, ty * kTile, kTile, kTile, *t)) return nullptr;
    t->scale = 1.f / denom;
    std::lock_guard<std::mutex> lk(mu_);
    auto [it, ins] = tiles_.emplace(key, std::move(t));
    return touch(it->second.get());
}

void ImageEntry::decodeTiles(int denom, int tx0, int ty0, int tx1, int ty1) {
    auto key = [&](int tx, int ty) { return uint64_t(denom) << 48 | uint64_t(uint32_t(tx)) << 24 | uint32_t(ty); };
    {
        std::lock_guard<std::mutex> lk(mu_);
        bool all = true;
        for (int ty = ty0; ty <= ty1 && all; ++ty)
            for (int tx = tx0; tx <= tx1 && all; ++tx) all = tiles_.count(key(tx, ty)) != 0;
        if (all) return;
        if (raw_.empty() && !doc_->decode(s_, raw_, true)) return;
    }
    ImageLevel u;
    if (!decodeRegion(denom, tx0 * kTile, ty0 * kTile, (tx1 - tx0 + 1) * kTile, (ty1 - ty0 + 1) * kTile, u)) return;
    std::lock_guard<std::mutex> lk(mu_);
    for (int ty = ty0; ty <= ty1; ++ty)
        for (int tx = tx0; tx <= tx1; ++tx) {
            if (tiles_.count(key(tx, ty))) continue;
            int ox = (tx - tx0) * kTile, oy = (ty - ty0) * kTile;
            if (ox >= u.w || oy >= u.h) continue;
            auto t = std::make_unique<ImageLevel>();
            t->w = std::min(kTile, u.w - ox); t->h = std::min(kTile, u.h - oy); t->scale = 1.f / denom;
            t->px.resize(size_t(t->w) * t->h);
            for (int y = 0; y < t->h; ++y)
                memcpy(&t->px[size_t(y) * t->w], &u.px[size_t(oy + y) * u.w + ox], size_t(t->w) * 4);
            tiles_.emplace(key(tx, ty), std::move(t));
        }
}

size_t ImageEntry::bytes() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t b = 0;
    for (auto& l : levels_) b += l->px.size() * 4;
    for (auto& [k, t] : tiles_) b += t->px.size() * 4;
    for (auto& [g, l] : boxes_) b += l->px.size() * 4;
    if (strict_) b += strict_->bytes();
    return b;
}

bool ImageEntry::boxable() const {
    if (unsupported || stencil || colour_ || jpeg_ || jpx_ || noMask_ || !s_ || !s_->dict || w <= 0 || h <= 0) return false;
    const Dict* d = s_->dict;
    return !d->get("SMask") && !d->get("Mask") && !d->get("ImageMask");
}

std::shared_ptr<const ImageLevel> ImageEntry::boxLevel(const BoxGrid& g, uint32_t fast) {
    if (g.nx <= 0 || g.ny <= 0 || !boxable()) return nullptr;
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& [k, l] : boxes_)
        if (k == g) {
            touch(l.get());
            return l;
        }
    auto lv = std::make_shared<ImageLevel>();
    if (!decodeAt(1, *lv, 0, fast, &g)) return nullptr;
    // A level pushed out here may still be drawn by a band that asked for it: it goes when the last holder lets go.
    if (boxes_.size() >= 2) boxes_.erase(boxes_.begin());
    boxes_.emplace_back(g, lv);
    touch(lv.get());
    return lv;
}

namespace {
// The weights of a box filter from n source samples to m = ceil(n / 2): output i covers source [i * n / m,
// (i + 1) * n / m), each source sample weighted by how much of it falls inside. Odd sizes then shrink
// without stretching: the level spans exactly the image, as the sampler assumes.
struct BoxTaps {
    std::vector<int> first;     // first source sample of each output
    std::vector<float> w;       // 3 weights per output (two samples when n is even, up to three when odd)
};
BoxTaps boxTaps(int n, int m) {
    BoxTaps t;
    t.first.resize(size_t(m));
    t.w.assign(size_t(m) * 3, 0.f);
    const double r = double(n) / m;
    for (int i = 0; i < m; ++i) {
        const double a = i * r, b = (i + 1) * r;
        const int f = int(std::floor(a));
        t.first[size_t(i)] = f;
        for (int k = 0; k < 3; ++k) {
            const int j = f + k;
            if (j >= n) break;
            const double ov = std::min(b, double(j + 1)) - std::max(a, double(j));
            if (ov > 0) t.w[size_t(i) * 3 + size_t(k)] = float(ov / r);
        }
    }
    return t;
}

// A level reduced in blocks of f samples while decoding, n = ceil(len / f) of them, where the last block holds
// fewer than f when len is not a multiple of f. The sampler spreads a level evenly over the image, so each of
// the n samples is redistributed to cover len / n source samples: from the blocks it overlaps, each taken as
// uniform over its own extent. Along 'stride'-apart runs of n samples, 'count' of them 'step' apart: no run reads
// another's samples, so they are shared out over 'threads'.
void respanBlocks(std::vector<uint32_t>& px, int n, int len, int f, size_t step, size_t stride, size_t count,
                  int threads) {
    if (n <= 1 || len % f == 0) return;
    struct Tap { int j; float w; };
    std::vector<std::vector<Tap>> taps(static_cast<size_t>(n));
    const double r = double(len) / n;
    for (int i = 0; i < n; ++i) {
        const double a = i * r, b = (i + 1) * r;
        for (int j = std::max(0, int(a / f) - 1); j < n; ++j) {
            const double s = double(j) * f, e = std::min(double(j + 1) * f, double(len));
            if (s >= b) break;
            const double ov = std::min(b, e) - std::max(a, s);
            if (ov > 0) taps[size_t(i)].push_back({j, float(ov / r)});
        }
    }
    // A sample whose taps all read one value is that value. The sums below end in int(acc + 0.5) on acc >= 0,
    // rounding to the nearest, half up, straight into the sample's 8 bits (nothing truncates on the way): a sum
    // within 0.5 of the value gives the value back. Its weights add up to 1 within a few float steps (about 1e-7),
    // so a channel's sum is within 255 * (|sum of weights - 1| + 1e-6) of the value. Kept for the samples whose
    // weights add up to 1 within 1e-4, all of them (the blocks cover the image): under 0.03 from the value.
    std::vector<uint8_t> whole(static_cast<size_t>(n), 0);
    for (int i = 0; i < n; ++i) {
        double sw = 0;
        for (const Tap& t : taps[size_t(i)]) sw += t.w;
        whole[size_t(i)] = !taps[size_t(i)].empty() && std::fabs(sw - 1) < 1e-4;
    }
    auto uniform = [](const std::vector<Tap>& ti, const uint32_t* base, size_t pitch, uint32_t& q) {
        q = base[size_t(ti[0].j) * pitch];
        for (size_t k = 1; k < ti.size(); ++k)
            if (base[size_t(ti[k].j) * pitch] != q) return false;
        return true;
    };
    if (step == 1 && count == stride) {
        // Runs down the columns: a row at a time, in place from the last row up. Row i takes rows j <= i only
        // (a block is at least as long as a sample's span), so the rows it reads are still the original ones.
        // The same sums per sample, in the same order.
        FastReduce::split(int(count), threads, [&](int, int x0, int x1) {
            for (int i = n - 1; i >= 0; --i) {
                const std::vector<Tap>& ti = taps[size_t(i)];
                uint32_t* p = px.data() + size_t(i) * stride;
                const bool w1 = whole[size_t(i)] != 0;
                for (size_t x = size_t(x0); x < size_t(x1); ++x) {
                    uint32_t q1;
                    if (w1 && uniform(ti, px.data() + x, stride, q1)) {
                        p[x] = q1;
                        continue;
                    }
                    float acc[4] = {0, 0, 0, 0};
                    for (const Tap& t : ti) {
                        const uint32_t q = px[size_t(t.j) * stride + x];
                        for (int ch = 0; ch < 4; ++ch) acc[ch] += float(q >> (8 * ch) & 0xff) * t.w;
                    }
                    uint32_t v = 0;
                    for (int ch = 0; ch < 4; ++ch) v |= uint32_t(std::clamp(int(acc[ch] + 0.5f), 0, 255)) << (8 * ch);
                    p[x] = v;
                }
            }
        });
        return;
    }
    FastReduce::split(int(count), threads, [&](int, int k0, int k1) {
        std::vector<uint32_t> run(static_cast<size_t>(n));
        for (size_t k = size_t(k0); k < size_t(k1); ++k) {
            uint32_t* p = px.data() + k * step;
            for (int i = 0; i < n; ++i) run[size_t(i)] = p[size_t(i) * stride];
            for (int i = 0; i < n; ++i) {
                uint32_t q1;
                if (whole[size_t(i)] && uniform(taps[size_t(i)], run.data(), 1, q1)) {
                    p[size_t(i) * stride] = q1;
                    continue;
                }
                float acc[4] = {0, 0, 0, 0};
                for (const Tap& t : taps[size_t(i)])
                    for (int ch = 0; ch < 4; ++ch) acc[ch] += float(run[size_t(t.j)] >> (8 * ch) & 0xff) * t.w;
                uint32_t v = 0;
                for (int ch = 0; ch < 4; ++ch) v |= uint32_t(std::clamp(int(acc[ch] + 0.5f), 0, 255)) << (8 * ch);
                p[size_t(i) * stride] = v;
            }
        }
    });
}
}  // namespace

void ImageEntry::addMips(size_t base) {
    // Box-filtered halvings down to 1 px, inserted after 'base' keeping the scale order: an image drawn far
    // smaller than its samples, however small it is (a bitmap glyph, an icon), is read from a level near its
    // size rather than point-sampled from its full resolution.
    std::vector<std::unique_ptr<ImageLevel>> mips;
    const ImageLevel* src = levels_[base].get();
    while (src->w > 1 || src->h > 1) {
        auto m = std::make_unique<ImageLevel>();
        m->w = (src->w + 1) / 2; m->h = (src->h + 1) / 2; m->scale = src->scale * 0.5f; m->from = src->from; m->fromY = src->fromY; m->mip = true; m->opaque = src->opaque;
        const BoxTaps tx = boxTaps(src->w, m->w), ty = boxTaps(src->h, m->h);
        // Columns first, into float rows of the new width; then rows.
        std::vector<float> mid(size_t(m->w) * src->h * 4);
        for (int y = 0; y < src->h; ++y) {
            const uint32_t* sr = &src->px[size_t(y) * src->w];
            float* dr = &mid[size_t(y) * m->w * 4];
            for (int x = 0; x < m->w; ++x) {
                float acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < 3; ++k) {
                    const float wt = tx.w[size_t(x) * 3 + size_t(k)];
                    if (wt <= 0) continue;
                    const uint32_t q = sr[tx.first[size_t(x)] + k];
                    for (int ch = 0; ch < 4; ++ch) acc[ch] += wt * float((q >> (8 * ch)) & 0xff);
                }
                for (int ch = 0; ch < 4; ++ch) dr[x * 4 + ch] = acc[ch];
            }
        }
        m->px.resize(size_t(m->w) * m->h);
        for (int y = 0; y < m->h; ++y)
            for (int x = 0; x < m->w; ++x) {
                float acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < 3; ++k) {
                    const float wt = ty.w[size_t(y) * 3 + size_t(k)];
                    if (wt <= 0) continue;
                    const float* q = &mid[(size_t(ty.first[size_t(y)] + k) * m->w + size_t(x)) * 4];
                    for (int ch = 0; ch < 4; ++ch) acc[ch] += wt * q[ch];
                }
                uint32_t o = 0;
                for (int ch = 0; ch < 4; ++ch) o |= uint32_t(std::clamp(int(acc[ch] + 0.5f), 0, 255)) << (8 * ch);
                m->px[size_t(y) * m->w + x] = o;
            }
        mips.push_back(std::move(m));
        src = mips.back().get();
    }
    for (auto& m : mips) levels_.push_back(std::move(m));
    std::sort(levels_.begin(), levels_.end(), [](auto& a, auto& b) { return a->scale > b->scale; });
}

const ImageLevel* ImageEntry::level(float need, float needU, float needV, uint32_t fast) {
    if (unsupported) return nullptr;
    need = std::min(need, 1.f);
    std::lock_guard<std::mutex> lk(mu_);
    int denom = denomFor(need), denomY = 0;
    while (denom < 8 && tiledAt(denom)) denom *= 2;  // whole levels stay within budget; finer = tiles
    // Drawn at least four times finer one way than the other (images squashed into a line): each way reduced to
    // what it needs, so that the fine way does not keep the other at full resolution.
    if (needU >= 0 && needV >= 0 && !jpeg_ && !jpx_ && !colour_) {
        auto factor = [](float n, int side) {
            int f = 1;
            while (f < (1 << 20) && 1.f / float(f * 2) >= std::min(n, 1.f)) f *= 2;
            while (f > 1 && (side + f / 2 - 1) / (f / 2) <= 64) f /= 2;  // no coarser than the mip chain goes
            return f;
        };
        int fx = factor(needU, w), fy = factor(needV, h);
        while (int64_t(scaledW(fx)) * ((h + fy - 1) / fy) > kStreamMaxPx) (scaledW(fx) >= (h + fy - 1) / fy ? fx : fy) *= 2;
        while (int64_t(fx) * fy > (int64_t(1) << 22)) (fx > fy ? fx : fy) /= 2;  // the box sums stay in 32 bits
        if (fx >= 4 * fy || fy >= 4 * fx) {
            denom = fx;
            denomY = fy;
        }
    }
    // Only that decode and its halvings: another level of the same size would give other pixels (a scaled
    // DCT decode is not a halved full one), and which is cached depends on what was drawn first.
    auto pick = [&]() -> const ImageLevel* {
        const ImageLevel* best = nullptr;
        for (auto& l : levels_)  // the decode first (levels are sorted by scale), then its halvings
            if (l->from == denom && l->fromY == denomY && (best ? l->scale >= need * 0.999f : !l->mip)) best = l.get();
        return best;
    };
    const ImageLevel* l = pick();
    if (!l) {
        auto lv = std::make_unique<ImageLevel>();
        if (!decodeAt(denom, *lv, denomY, fast)) {
            unsupported = true;
            return nullptr;
        }
        lv->from = denom;
        lv->fromY = denomY;
        levels_.push_back(std::move(lv));
        std::sort(levels_.begin(), levels_.end(), [](auto& a, auto& b) { return a->scale > b->scale; });
        l = pick();
    }
    // The halvings once the image is drawn at half the decode or smaller: drawn at its size or larger (zoomed
    // in), a large scan never needs them.
    if (l && !l->mip && !l->halved && !denomY && need * 0.999f <= l->scale * 0.5f)
        for (size_t i = 0; i < levels_.size(); ++i)
            if (levels_[i].get() == l) {
                levels_[i]->halved = true;
                addMips(i);
                l = pick();
                break;
            }
    return l ? touch(l) : nullptr;
}


// JPX at 1/denom (resolution reduction), optionally only 'area' (x0, y0, x1, y1 on the full grid).
// PDF 8.9.5.3 / 7.4.9: colour space from the dictionary if present, else from the codestream;
// BitsPerComponent does not apply; SMaskInData selects the embedded alpha channel. Decode, which 7.4.9 says
// does not apply either, is applied when the dictionary gives the colour space, as other readers do
// (strictJpx() reads it to the letter).
struct JpxShare {
    int sharers = 1;
    struct Item {
        std::once_flag once;
        bool ok = false;
        JpxImage img;
        int taken = 0;
    };
    using Key = std::tuple<const Stream*, int, int, int, int, int, bool>;
    std::mutex mu;
    std::map<Key, std::shared_ptr<Item>> items;
};

std::shared_ptr<JpxShare> ImageStore::makeJpxShare(int sharers) {
    auto s = std::make_shared<JpxShare>();
    s->sharers = std::max(1, sharers);
    return s;
}

bool ImageEntry::decodeJpx(const std::vector<uint8_t>& raw, int denom, const int* area, ImageLevel& out) {
    Document& doc = *doc_;
    const Dict* d = s_->dict;
    (void)doc;
    const CSInfo* cs = nullptr;
    if (const Obj* c = d->get("ColorSpace")) cs = color_->resolve(*c);
    const bool csGiven = cs && cs->comps > 0 && cs->kind != CSKind::Pattern;
    const bool indexed = csGiven && cs->kind == CSKind::Indexed;
    int reduce = 0;
    while ((1 << reduce) < denom) ++reduce;
    JpxImage own;
    const JpxImage* decoded = &own;
    std::shared_ptr<JpxShare::Item> item;
    JpxShare::Key shareKey{};
    if (jpxShare_) {  // decoded once for all the stores sharing it, each converting the samples itself
        shareKey = JpxShare::Key{s_, reduce, area ? area[0] : -1, area ? area[1] : -1, area ? area[2] : -1,
                            area ? area[3] : -1, indexed};
        {
            std::lock_guard<std::mutex> lk(jpxShare_->mu);
            auto& it = jpxShare_->items[shareKey];
            if (!it) it = std::make_shared<JpxShare::Item>();
            item = it;
        }
        std::call_once(item->once, [&] { item->ok = jpxDecode(raw.data(), raw.size(), reduce, area, indexed, item->img); });
        decoded = &item->img;
    }
    struct Taken {  // the share's entry goes when every sharer has taken it
        JpxShare* share;
        const JpxShare::Key& key;
        ~Taken() {
            if (!share) return;
            std::lock_guard<std::mutex> lk(share->mu);
            auto it = share->items.find(key);
            if (it != share->items.end() && ++it->second->taken >= share->sharers) share->items.erase(it);
        }
    } taken{item ? jpxShare_.get() : nullptr, shareKey};
    if (item ? !item->ok : !jpxDecode(raw.data(), raw.size(), reduce, area, indexed, own)) return false;
    const JpxImage& ji = *decoded;
    std::vector<int> chans;
    for (int c = 0; c < ji.comps; ++c)
        if (c != ji.info.alpha) chans.push_back(c);
    if (!csGiven) {
        int n = ji.info.colorComps > 0 ? ji.info.colorComps : int(chans.size());
        cs = n >= 4 ? &g_cmyk : n >= 3 ? &g_rgb : &g_gray;
    }
    const int comps = std::min(cs->comps, 32);
    const Obj* smid = d->get("SMaskInData");
    const bool alpha = ji.info.alpha >= 0 && smid && doc.resolve(*smid).num(0) != 0;
    out.w = ji.w; out.h = ji.h;
    out.scale = float(ji.w) / float(std::max(1, area ? (area[2] - area[0]) : w));
    out.px.assign(size_t(ji.w) * ji.h, 0);
    const int sc = ji.comps;
    const DecodeMap* dm = decodeMap_ && !indexed && decodeMap_->size() >= size_t(comps) ? decodeMap_.get() : nullptr;
    auto sample = [&](const uint8_t* sp, int c) {
        const uint8_t v = c < int(chans.size()) ? sp[chans[size_t(c)]] : uint8_t(0);
        return dm ? (*dm)[size_t(c)][v] : v;
    };
    // Rows converted as 8-bit images are: a table for one component, RGB and CMYK directly, the rest by row.
    const bool one = comps == 1;
    const bool rgb8 = !indexed && color_->planeIndex() < 0 && (cs->kind == CSKind::RGB || (cs->kind == CSKind::ICC && cs->comps == 3 && !color_->needsTransform(cs)));
    const bool cmyk8 = !indexed && (cs->kind == CSKind::CMYK || (cs->kind == CSKind::ICC && cs->comps == 4));
    uint32_t lut[256];
    if (one)
        for (int k = 0; k < 256; ++k) {
            float v = indexed ? float(k) : float(k) * (1.f / 255.f);
            lut[k] = color_->toRGBA(cs, &v);
        }
    const CmykGrid* grid = cmyk8 ? &color_->cmykFor(cs) : nullptr;
    const bool general = !one && !rgb8 && !cmyk8;
    std::vector<float> fl;
    if (general) fl.resize(size_t(ji.w) * size_t(comps));
    auto rows = [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const uint8_t* row = &ji.px[size_t(y) * size_t(ji.w) * size_t(sc)];
            uint32_t* o = &out.px[size_t(y) * size_t(ji.w)];
            if (one) {
                for (int x = 0; x < ji.w; ++x) o[x] = lut[sample(row + size_t(x) * size_t(sc), 0)];
            } else if (rgb8) {
                for (int x = 0; x < ji.w; ++x) {
                    const uint8_t* sp = row + size_t(x) * size_t(sc);
                    o[x] = uint32_t(sample(sp, 0)) | uint32_t(sample(sp, 1)) << 8 | uint32_t(sample(sp, 2)) << 16 | 0xff000000u;
                }
            } else if (cmyk8) {
                uint64_t lastIn = ~uint64_t(0);  // matches no 32-bit key
                uint32_t lastOut = 0;
                for (int x = 0; x < ji.w; ++x) {
                    const uint8_t* sp = row + size_t(x) * size_t(sc);
                    const uint32_t c = sample(sp, 0), m = sample(sp, 1), yy = sample(sp, 2), k = sample(sp, 3);
                    const uint32_t key = c | m << 8 | yy << 16 | k << 24;
                    if (key != lastIn) lastIn = key, lastOut = grid->toRGBA(c, m, yy, k);
                    o[x] = lastOut;
                }
            } else {
                for (int x = 0; x < ji.w; ++x)
                    for (int c = 0; c < comps; ++c) {
                        const int sv = sample(row + size_t(x) * size_t(sc), c);
                        fl[size_t(x) * size_t(comps) + size_t(c)] = indexed ? float(sv) : float(sv) * (1.f / 255.f);
                    }
                color_->row(cs, fl.data(), ji.w, o);
            }
            if (alpha)
                for (int x = 0; x < ji.w; ++x)
                    o[x] = (o[x] & 0x00ffffffu) | uint32_t(row[size_t(x) * size_t(sc) + size_t(ji.info.alpha)]) << 24;
        }
    };
    // Each row depends on its own samples only: tables, RGB and CMYK rows are converted in bands of rows on several
    // threads, with the same result. Other spaces go through the colour store, one row after another.
    if (general) rows(0, ji.h);
    else forRows(ji.h, int64_t(ji.w) * ji.h, rows);
    return true;
}

// Region (cx, cy, cw, ch) of the 1/denom grid, for tiles.
bool ImageEntry::decodeRegion(int denom, int cx, int cy, int cw, int ch, ImageLevel& out) {
    if (jpeg_) return decodeJpeg(raw_, denom, cx, cy, cw, ch, out);
    int area[4] = {cx * denom, cy * denom, std::min(w, (cx + cw) * denom), std::min(h, (cy + ch) * denom)};
    return jpx_ && decodeJpx(raw_, denom, area, out);
}


namespace {
// Every sample's alpha 255: their alphas ANDed together are 255. In blocks, with no exit per sample, so that the
// loop vectorises; a block with a translucent sample ends it.
bool allOpaque(const std::vector<uint32_t>& px) {
    constexpr size_t kBlock = 64;
    uint32_t all = 0xffffffffu;
    size_t i = 0;
    for (; i + kBlock <= px.size() && (all >> 24) == 255; i += kBlock) {
        uint32_t b = all;
        for (size_t k = 0; k < kBlock; ++k) b &= px[i + k];
        all = b;
    }
    for (; i < px.size(); ++i) all &= px[i];
    return (all >> 24) == 255;
}
}  // namespace

bool ImageEntry::decodeAt(int denom, ImageLevel& out, int denomY, uint32_t fast, const BoxGrid* box) {
    Document& doc = *doc_;
    const Dict* d = s_->dict;
    auto num = [&](const char* k, double def) { const Obj* o = d->get(k); return o ? doc.resolve(*o).num(def) : def; };
    auto boolean = [&](const char* k) { const Obj* o = d->get(k); if (!o) return false; Obj r = doc.resolve(*o); return r.t == ObjType::Bool && r.b; };
    int bpc = toInt(num("BitsPerComponent", 8));
    const CSInfo* cs = &g_gray;
    if (stencil) bpc = 1;
    else if (const Obj* c = d->get("ColorSpace")) cs = color_->resolve(*c);
    if (!cs || cs->comps <= 0 || cs->comps > 32) return false;
    if (!jpeg_ && !jpx_ && bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) return false;
    std::vector<uint8_t> raw;
    // Other images are box-filtered to 1/denom while decoding; large ones row by row (never held whole).
    if (colour_ || jpeg_ || jpx_) denomY = 0;
    if (box && (colour_ || jpeg_ || jpx_)) return false;
    const bool reduce = !colour_ && !jpeg_ && !jpx_ && (denom > 1 || denomY > 1 || box);
    const bool streamed = reduce && int64_t(w) * h * cs->comps * bpc / 8 > kStreamBytes;
    if (!colour_ && !streamed && !doc.decode(s_, raw, true)) return false;
    std::vector<uint32_t>& px = out.px;
    int rowFactor = 0;  // the box filter's factor down the rows where it differs from the one across
    if (colour_) {
        if (!decodeUpscaled(denom, out)) return false;
    } else if (jpeg_) {
        jpegCS_ = d->get("ColorSpace") ? cs : nullptr;
        jpegKey_.clear();
        if (const Obj* mk = stencil || d->get("SMask") ? nullptr : d->get("Mask")) {  // colour key, as for other images
            const Obj ma = doc.resolve(*mk);
            if (ma.t == ObjType::Arr && ma.a->v.size() >= size_t(2 * cs->comps))
                for (int k = 0; k < 2 * cs->comps; ++k) jpegKey_.push_back(int(doc.resolve(ma.a->v[size_t(k)]).num()));
        }
        if (!decodeJpeg(raw, denom, 0, 0, 0, 0, out)) return false;
        out.scale = float(out.w) / float(std::max(1, w));
    } else if (jpx_) {
        if (!decodeJpx(raw, denom, nullptr, out)) return false;
    } else {
        int comps = cs->comps;
        const int f = reduce ? denom : 1, fv = reduce && denomY > 0 ? denomY : f;  // across, and down the rows
        out.w = (w + f - 1) / f; out.h = (h + fv - 1) / fv; out.scale = 1.f / float(f);
        if (box) out.w = box->nx, out.h = box->ny, out.scale = float(box->nx) / float(w);
        if (fv != f) rowFactor = fv;
        size_t rowBytes = (size_t(w) * comps * bpc + 7) / 8;
        if (w <= 0 || h <= 0 || (!streamed && raw.size() < rowBytes)) {
            return false;
        }
        float dmin[32], dmax[32];
        for (int c = 0; c < comps && c < 32; ++c) ColorStore::defaultDecode(cs, bpc, c, dmin[c], dmax[c]);
        bool defaultDec = true;  // a Decode array equal to the default counts as none
        if (const Obj* dec = d->get("Decode")) {
            Obj a = doc.resolve(*dec);
            if (a.t == ObjType::Arr)
                for (int c = 0; c < comps && size_t(2 * c + 1) < a.a->v.size(); ++c) {
                    const float lo = float(doc.resolve(a.a->v[2 * c]).num());
                    const float hi = float(doc.resolve(a.a->v[2 * c + 1]).num());
                    if (lo != dmin[c] || hi != dmax[c]) defaultDec = false;
                    dmin[c] = lo;
                    dmax[c] = hi;
                }
        }
        const bool rgb8 = bpc == 8 && defaultDec && color_->planeIndex() < 0 && (cs->kind == CSKind::RGB || (cs->kind == CSKind::ICC && cs->comps == 3 && !color_->needsTransform(cs)));
        const bool cmyk8 = bpc == 8 && defaultDec && (cs->kind == CSKind::CMYK || (cs->kind == CSKind::ICC && cs->comps == 4));
        const bool lutPath = stencil || (comps == 1 && bpc <= 8);
        uint32_t lut[256];
        std::vector<uint8_t> codes;
        std::vector<uint32_t> byteLut;  // lut of each sample of every byte (fewer than 8 bits a sample)
        std::vector<float> fl;
        if (lutPath) {
            // One table over the 2^bpc codes (gray, Separation, Indexed, ICC gray, stencil).
            const int ncode = 1 << bpc;
            for (int k = 0; k < ncode; ++k) {
                float v = dmin[0] + float(k) / float(ncode - 1) * (dmax[0] - dmin[0]);
                lut[k] = stencil ? (v < 0.5f ? 0xffffffffu : 0x00ffffffu) : color_->toRGBA(cs, &v);  // stencil: sample 0 paints
            }
            codes.resize(size_t(w));
            if (bpc < 8) {  // every byte's 8 / bpc samples at once
                const int per = 8 / bpc, mask = (1 << bpc) - 1;
                byteLut.resize(size_t(256) * size_t(per));
                for (int v = 0; v < 256; ++v)
                    for (int i = 0; i < per; ++i) byteLut[size_t(v) * per + size_t(i)] = lut[(v >> (8 - bpc * (i + 1))) & mask];
            }
        } else if (!rgb8 && !cmyk8) {
            fl.resize(size_t(w) * comps);
        }
        // Colour-key masking (8.9.6.4): /Mask [min0 max0 ...] in raw sample values.
        bool keyed = false;
        int lo[32], hi[32];
        if (const Obj* mk = stencil || d->get("SMask") ? nullptr : d->get("Mask")) {  // a soft mask overrides it
            Obj ma = doc.resolve(*mk);
            if (ma.t == ObjType::Arr && ma.a->v.size() >= size_t(2 * comps)) {
                keyed = true;
                for (int c = 0; c < comps; ++c) {
                    lo[c] = int(doc.resolve(ma.a->v[size_t(2 * c)]).num());
                    hi[c] = int(doc.resolve(ma.a->v[size_t(2 * c + 1)]).num());
                }
            }
        }
        const CmykGrid* grid = cmyk8 ? &color_->cmykFor(cs) : nullptr;
        // One row of samples to RGBA.
        auto convert = [&](const uint8_t* r, uint32_t* o) {
            if (lutPath && !byteLut.empty()) {
                const int per = 8 / bpc, whole = w / per;
                for (int k = 0; k < whole; ++k) memcpy(o + size_t(k) * per, &byteLut[size_t(r[k]) * per], size_t(per) * 4);
                for (int x = whole * per; x < w; ++x) o[x] = byteLut[size_t(r[whole]) * per + size_t(x - whole * per)];
            } else if (lutPath) {
                unpackCodes(r, w, bpc, codes.data());
                for (int x = 0; x < w; ++x) o[x] = lut[codes[size_t(x)]];
            } else if (rgb8) {
                for (int x = 0; x < w; ++x) o[x] = uint32_t(r[3 * x]) | uint32_t(r[3 * x + 1]) << 8 | uint32_t(r[3 * x + 2]) << 16 | 0xff000000u;
            } else if (cmyk8) {
                uint64_t lastIn = ~uint64_t(0);  // matches no 32-bit key
                uint32_t lastOut = 0;
                for (int x = 0; x < w; ++x) {
                    uint32_t key;
                    memcpy(&key, r + 4 * x, 4);
                    if (key != lastIn) lastIn = key, lastOut = grid->toRGBA(r[4 * x], r[4 * x + 1], r[4 * x + 2], r[4 * x + 3]);
                    o[x] = lastOut;
                }
            } else {
                unpackRow(r, w, comps, bpc, dmin, dmax, fl.data());
                color_->row(cs, fl.data(), w, o);
            }
            if (keyed) {
                size_t bit = 0;
                for (int x = 0; x < w; ++x) {
                    bool in = true;
                    for (int c = 0; c < comps; ++c, bit += size_t(bpc)) {
                        int v;
                        if (bpc == 8) v = r[bit / 8];
                        else if (bpc == 16) v = r[bit / 8] << 8 | r[bit / 8 + 1];
                        else v = (r[bit / 8] >> (8 - bpc - int(bit % 8))) & ((1 << bpc) - 1);
                        in = in && v >= lo[c] && v <= hi[c];
                    }
                    if (in) o[x] &= 0x00ffffffu;
                }
            }
        };
        px.assign(size_t(out.w) * out.h, 0);
        if (box) {
            // Each device pixel the exact mean of the samples it covers: per source row, the sums over each device
            // column's samples (those cut by its edges weighted by the part inside), added to the one or two device
            // rows the source row falls in, by the part of it in each. Memory: the output, one row, a few sums.
            const BoxGrid& g = *box;
            const int nx = g.nx, ny = g.ny;
            auto span = [](double a, double b, double lim, double& from, double& to) {
                if (a > b) std::swap(a, b);
                from = std::clamp(a, 0.0, lim), to = std::clamp(b, 0.0, lim);
            };
            const size_t unx = size_t(nx), uny = size_t(ny);
            std::vector<int> cFirst(unx), cLast(unx);
            std::vector<double> cHead(unx), cTail(unx), cLen(unx);
            for (int i = 0; i < nx; ++i) {
                double a, b;
                span(g.ua * (g.x0 + i) + g.ue, g.ua * (g.x0 + i + 1) + g.ue, double(w), a, b);
                cLen[size_t(i)] = b - a;
                int s0 = std::min(int(std::floor(a)), w - 1), s1 = std::min(std::max(s0, int(std::ceil(b)) - 1), w - 1);
                cFirst[size_t(i)] = s0, cLast[size_t(i)] = s1;
                if (s0 == s1) cHead[size_t(i)] = b - a, cTail[size_t(i)] = 0;
                else cHead[size_t(i)] = double(s0 + 1) - a, cTail[size_t(i)] = b - double(s1);
            }
            std::vector<int> order(uny);
            std::vector<double> rLo(uny), rHi(uny);
            for (int j = 0; j < ny; ++j) {
                span(g.va * (g.y0 + j) + g.ve, g.va * (g.y0 + j + 1) + g.ve, double(h), rLo[size_t(j)], rHi[size_t(j)]);
                order[size_t(j)] = j;
            }
            std::sort(order.begin(), order.end(), [&](int a, int b) { return rLo[size_t(a)] < rLo[size_t(b)]; });
            constexpr int kRing = 4;  // device rows open at once: at most two, each over a sample row or more
            std::vector<double> acc(size_t(kRing) * unx * 3, 0.0), rowSum(unx * 3);
            std::vector<uint32_t> line(static_cast<size_t>(w));
            size_t first = 0;  // in 'order': the first device row not yet written
            int y = 0;
            auto addRow = [&](const uint8_t* r) {
                const double y0 = y, y1 = y + 1.0;
                if (first >= order.size() || rLo[size_t(order[first])] >= y1) return;
                const uint8_t* q = r;  // 8-bit RGB: the samples themselves; else converted
                const bool direct = rgb8 && !keyed;
                if (!direct) convert(r, line.data());
                auto ch = [&](int x, int c) -> double {
                    return direct ? double(q[3 * x + c]) : double((line[size_t(x)] >> (8 * c)) & 0xff);
                };
                for (int i = 0; i < nx; ++i) {
                    const int s0 = cFirst[size_t(i)], s1 = cLast[size_t(i)];
                    uint32_t m0 = 0, m1 = 0, m2 = 0;  // the samples between the two cut ones, whole
                    if (direct)
                        for (const uint8_t* p = q + 3 * (s0 + 1), *e = q + 3 * s1; p < e; p += 3) m0 += p[0], m1 += p[1], m2 += p[2];
                    else
                        for (int x = s0 + 1; x < s1; ++x) {
                            const uint32_t v = line[size_t(x)];
                            m0 += v & 0xff, m1 += (v >> 8) & 0xff, m2 += (v >> 16) & 0xff;
                        }
                    const uint32_t mid[3] = {m0, m1, m2};
                    for (int c = 0; c < 3; ++c) {
                        double t = cHead[size_t(i)] * ch(s0, c);
                        if (s1 > s0) t += double(mid[c]) + cTail[size_t(i)] * ch(s1, c);
                        rowSum[size_t(i) * 3 + size_t(c)] = t;
                    }
                }
                for (size_t k = first; k < order.size() && rLo[size_t(order[k])] < y1; ++k) {
                    const int j = order[k];
                    const double wgt = std::min(y1, rHi[size_t(j)]) - std::max(y0, rLo[size_t(j)]);
                    if (wgt <= 0) continue;
                    double* a = &acc[(k % kRing) * size_t(nx) * 3];
                    for (size_t n = 0; n < size_t(nx) * 3; ++n) a[n] += wgt * rowSum[n];
                }
            };
            auto finish = [&](double upTo) {  // writes the device rows whose samples all came
                while (first < order.size() && rHi[size_t(order[first])] <= upTo) {
                    const int j = order[first];
                    double* a = &acc[(first % kRing) * size_t(nx) * 3];
                    const double rl = rHi[size_t(j)] - rLo[size_t(j)];
                    uint32_t* o = &px[size_t(j) * size_t(nx)];
                    for (int i = 0; i < nx; ++i) {
                        const double area = rl * cLen[size_t(i)];
                        uint32_t v = 0xff000000u;
                        for (int c = 0; c < 3; ++c)
                            v |= uint32_t(std::clamp(area > 0 ? a[size_t(i) * 3 + size_t(c)] / area + 0.5 : 0.0, 0.0, 255.0)) << (8 * c);
                        o[i] = v;
                    }
                    std::fill(a, a + size_t(nx) * 3, 0.0);
                    ++first;
                }
            };
            size_t got = 0;
            bool ok = streamed && doc.decodeRows(s_, rowBytes, [&](const uint8_t* r) {
                addRow(r);
                ++y;
                finish(double(y));
                return y < h && first < order.size();
            }, got, fast);
            if (!ok) {
                if (raw.empty() && !doc.decode(s_, raw, true)) return false;
                if (raw.size() < rowBytes) return false;
                const int rows = int(std::min<size_t>(size_t(h), raw.size() / rowBytes));
                for (int r = 0; r < rows && first < order.size(); ++r) {
                    addRow(raw.data() + size_t(r) * rowBytes);
                    ++y;
                    finish(double(y));
                }
                std::vector<uint8_t>().swap(raw);
            } else if (got == 0) {
                return false;
            }
            finish(1e300);  // rows past the data (a short stream): what came
            out.opaque = true;
            return true;
        } else if (!reduce) {
            int rows = int(std::min<size_t>(size_t(h), raw.size() / rowBytes));
            for (int y = 0; y < rows; ++y) convert(raw.data() + size_t(y) * rowBytes, &px[size_t(y) * w]);
        } else {
            // Box filter f x fv while the rows arrive: memory is the output plus one row (a few MB when split over
            // threads).
            struct Sums {  // the blocks being summed, one set per thread
                std::vector<uint32_t> line, sum, ones, means;
                std::vector<uint16_t> pairSum;  // (halving: one row's block sums)
                std::vector<uint64_t> lut64;    // (8-bit table path: the table split two channels a word)
            };
            const bool quick = (fast & kFastReduce) != 0;
            int y = 0;
            // Two colours: the set bits of each block, counted row by row; a block's sums are its counts of
            // each colour times that colour, as adding the colours sample by sample would give them.
            const bool twoColours = lutPath && bpc == 1 && !keyed;
            uint32_t c0[4] = {0, 0, 0, 0}, c1[4] = {0, 0, 0, 0};
            if (twoColours)
                for (int ch = 0; ch < 4; ++ch) {
                    c0[ch] = (lut[0] >> (8 * ch)) & 0xff;
                    c1[ch] = (lut[1] >> (8 * ch)) & 0xff;
                }
            auto start = [&](Sums& st) {
                st.line.resize(size_t(w));
                st.sum.assign(size_t(out.w) * 4, 0);
                st.ones.assign(twoColours ? size_t(out.w) : 0, 0);
            };
            auto emit = [&](Sums& st, int oy, int ny) {
                std::vector<uint32_t>&sum = st.sum, &ones = st.ones;
                int x0 = 0;  // blocks done
                if (const uint32_t n = uint32_t(f) * uint32_t(ny); quick && n <= FastReduce::kMaxN) {
                    uint32_t* o = &px[size_t(oy) * out.w];
                    x0 = w / f;
                    if (twoColours) {
                        FastReduce::twoColourMeans(st.means, n, c0, c1);
                        for (int ox = 0; ox < x0; ++ox) o[ox] = st.means[ones[size_t(ox)]];
                        std::fill(ones.begin(), ones.begin() + x0, 0u);
                    } else {
                        FastReduce::means(o, sum.data(), x0, n);
                    }
                }
                if (twoColours)
                    for (int ox = x0; ox < out.w; ++ox) {
                        const uint32_t k = ones[size_t(ox)], n = uint32_t(std::min(f, w - ox * f)) * uint32_t(ny);
                        for (int ch = 0; ch < 4; ++ch) sum[size_t(ox) * 4 + ch] = k * c1[ch] + (n - k) * c0[ch];
                        ones[size_t(ox)] = 0;
                    }
                uint32_t* o = &px[size_t(oy) * out.w];
                uint32_t lastN = 0, lastV = 0;  // a block summing as the one before it averages as it did
                const uint32_t* lastS = nullptr;
                for (int ox = x0; ox < out.w; ++ox) {
                    const uint32_t n = uint32_t(std::min(f, w - ox * f)) * uint32_t(ny);
                    const uint32_t* sv = &sum[size_t(ox) * 4];
                    if (lastS && n == lastN && sv[0] == lastS[0] && sv[1] == lastS[1] && sv[2] == lastS[2] &&
                        sv[3] == lastS[3]) {
                        o[ox] = lastV;
                        continue;
                    }
                    uint32_t v = 0;
                    for (int ch = 0; ch < 4; ++ch) v |= ((sv[ch] + n / 2) / n) << (8 * ch);
                    o[ox] = v;
                    lastN = n, lastV = v, lastS = sv;
                }
                std::fill(sum.begin(), sum.end(), 0u);
            };
            // One source row into the sums of its blocks. 8-bit RGB is summed from the samples directly.
            auto accumulate = [&](Sums& st, const uint8_t* r) {
                std::vector<uint32_t>&line = st.line, &sum = st.sum, &ones = st.ones;
                std::vector<uint16_t>& pairSum = st.pairSum;
                std::vector<uint64_t>& lut64 = st.lut64;
                if (twoColours) {  // two colours: count the set bits of each block
                    int x0 = 0;
                    // Only the set bits of each block are counted here; emit() makes the sums from them.
                    uint32_t* o1 = ones.data();
                    if (8 % f == 0) {  // blocks inside bytes: each byte's f-bit groups in turn
                        const int per = 8 / f, whole = w / 8;
                        const unsigned groupMask = (1u << f) - 1;
                        for (int b8 = 0; b8 < whole; ++b8) {
                            const unsigned byte = r[b8];
                            for (int g = 0; g < per; ++g)
                                *o1++ += uint32_t(kByteBits[(byte >> (8 - f * (g + 1))) & groupMask]);
                        }
                        x0 = whole * 8;
                    }
                    for (; x0 < w; x0 += f, ++o1) {
                        const int x1 = std::min(w, x0 + f);
                        uint32_t one = 0;
                        int x = x0;
                        for (; x < x1 && (x & 7); ++x) one += (r[x >> 3] >> (7 - (x & 7))) & 1;
                        for (; x + 64 <= x1; x += 64) {
                            uint64_t bits;
                            std::memcpy(&bits, r + (x >> 3), 8);
                            one += uint32_t(bitsSet(bits));
                        }
                        for (; x + 8 <= x1; x += 8) one += kByteBits[r[x >> 3]];
                        for (; x < x1; ++x) one += (r[x >> 3] >> (7 - (x & 7))) & 1;
                        *o1 += one;
                    }
                    return;
                }
                if (lutPath && bpc == 8) {  // a byte a pixel through the table: block sums straight from it
                    if (lut64.empty()) {  // two channels a word: two additions a pixel
                        lut64.resize(512);
                        for (int v = 0; v < 256; ++v) {
                            uint32_t p = lut[v];
                            if (keyed && v >= lo[0] && v <= hi[0]) p &= 0x00ffffffu;
                            lut64[size_t(v)] = uint64_t(p & 0xff) | uint64_t((p >> 8) & 0xff) << 32;
                            lut64[size_t(v) + 256] = uint64_t((p >> 16) & 0xff) | uint64_t(p >> 24) << 32;
                        }
                    }
                    const uint64_t* __restrict la = lut64.data();
                    const uint64_t* __restrict lb = la + 256;
                    uint32_t* a = sum.data();
                    for (int x0 = 0; x0 < w; x0 += f, a += 4) {
                        const int x1 = std::min(w, x0 + f);
                        uint64_t sa = 0, sb = 0;  // (255 x a block's width stays far below 2^32: no carry between halves)
                        for (int x = x0; x < x1; ++x) {
                            sa += la[r[x]];
                            sb += lb[r[x]];
                        }
                        a[0] += uint32_t(sa); a[1] += uint32_t(sa >> 32); a[2] += uint32_t(sb); a[3] += uint32_t(sb >> 32);
                    }
                    return;
                }
                if (rgb8 && !keyed && f == 2) {  // the common halving: two pixels a block, in plain loops
                    const int pairs = w / 2;
                    pairSum.resize(size_t(pairs) * 3);
                    // (restrict: the samples are bytes, which may alias anything; told they do not, the compiler
                    // keeps them in registers and vectorizes)
                    uint16_t* __restrict ps = pairSum.data();
                    const uint8_t* __restrict q = r;
                    for (int i = 0; i < pairs; ++i) {
                        ps[3 * i] = uint16_t(q[6 * i] + q[6 * i + 3]);
                        ps[3 * i + 1] = uint16_t(q[6 * i + 1] + q[6 * i + 4]);
                        ps[3 * i + 2] = uint16_t(q[6 * i + 2] + q[6 * i + 5]);
                    }
                    uint32_t* __restrict a = sum.data();
                    for (int i = 0; i < pairs; ++i) {
                        a[4 * i] += ps[3 * i]; a[4 * i + 1] += ps[3 * i + 1]; a[4 * i + 2] += ps[3 * i + 2];
                        a[4 * i + 3] += 510u;
                    }
                    a += size_t(pairs) * 4;
                    if (w & 1) {
                        const uint8_t* t = q + size_t(pairs) * 6;
                        a[0] += t[0]; a[1] += t[1]; a[2] += t[2]; a[3] += 255u;
                    }
                    return;
                }
                if (rgb8 && !keyed) {
                    uint32_t* a = sum.data();
                    for (int x0 = 0; x0 < w; x0 += f, a += 4) {
                        const int x1 = std::min(w, x0 + f);
                        uint32_t s0 = 0, s1 = 0, s2 = 0;
                        for (const uint8_t* q = r + 3 * x0; q < r + 3 * x1; q += 3) {
                            s0 += q[0];
                            s1 += q[1];
                            s2 += q[2];
                        }
                        a[0] += s0; a[1] += s1; a[2] += s2; a[3] += 255u * uint32_t(x1 - x0);
                    }
                    return;
                }
                convert(r, line.data());
                for (int x = 0; x < w; ++x) {
                    const uint32_t p = line[size_t(x)];
                    uint32_t* a = &sum[size_t(x / f) * 4];
                    a[0] += p & 0xff; a[1] += (p >> 8) & 0xff; a[2] += (p >> 16) & 0xff; a[3] += p >> 24;
                }
            };
            // Rows y .. y + n - 1, one after another; or, for the formats summed without convert() (its buffers and
            // colour caches are one thread's), rows of blocks on several threads. y is at the start of a block then.
            const int nt = quick && (twoColours || (lutPath && bpc == 8) || (rgb8 && !keyed)) ? FastReduce::threads(int64_t(w) * h) : 1;
            std::vector<Sums> sums(static_cast<size_t>(nt));
            for (Sums& st : sums) start(st);
            auto rowsIn = [&](const uint8_t* r0, int n, size_t pitch) {
                const int y0 = y;
                FastReduce::split((n + fv - 1) / fv, nt, [&](int t, int b0, int b1) {
                    Sums& st = sums[size_t(t)];
                    for (int b = b0; b < b1; ++b) {
                        const int from = b * fv, to = std::min(n, from + fv);
                        for (int k = from; k < to; ++k) accumulate(st, r0 + size_t(k) * pitch);
                        emit(st, y0 / fv + b, to - from);
                    }
                });
                y += n;
            };
            const int batch = nt > 1 ? std::max(1, int(FastReduce::kBatchBytes / rowBytes) / fv) * fv : 0;
            // PNG-filtered rows come as they are coded: each thread undoes the ones it sums, where they need no row of
            // another thread's; else the batch is undone first.
            Document::CodedRows coded;
            std::unique_ptr<PngRows> undo;
            std::vector<uint8_t> last;
            if (batch) {
                coded.count = size_t(std::max(1, int(FastReduce::kCodedBytes / rowBytes) / fv) * fv);
                coded.onRows = [&](uint8_t* rows, size_t count, const uint8_t* above, size_t bpp) {
                    const size_t unit = rowBytes + 1;
                    const int n = int(std::min<size_t>(count, size_t(h - y))), blocks = (n + fv - 1) / fv;
                    const int parts = std::min(nt, blocks);
                    bool apart = true;  // each thread's first row is undone without the one above
                    for (int t = 1; t < parts; ++t)
                        apart = apart && pngRowStandsAlone(rows[size_t(FastReduce::cut(blocks, parts, t)) * size_t(fv) * unit]);
                    if (!apart) {
                        if (!undo) undo = std::make_unique<PngRows>(rowBytes, bpp);
                        last.assign(above, above + rowBytes);
                        undo->run(rows, size_t(n), last.data());
                        rowsIn(rows + 1, n, unit);
                        return y < h;
                    }
                    const int y0 = y;
                    FastReduce::split(blocks, parts, [&](int t, int b0, int b1) {
                        Sums& st = sums[size_t(t)];
                        for (int b = b0; b < b1; ++b) {
                            const int from = b * fv, to = std::min(n, from + fv);
                            for (int k = from; k < to; ++k) {
                                uint8_t* r = rows + size_t(k) * unit;
                                // (a thread's first row past the batch's own takes nothing from 'above')
                                unpredictPngRowFrom(r, k == b0 * fv ? above : r - unit + 1, rowBytes, bpp);
                                accumulate(st, r + 1);
                            }
                            emit(st, y0 / fv + b, to - from);
                        }
                    });
                    y += n;
                    return y < h;
                };
            }
            std::vector<uint8_t> held;
            int nHeld = 0;
            size_t got = 0;
            bool ok = streamed && doc.decodeRows(s_, rowBytes, [&](const uint8_t* r) {
                if (batch) {
                    if (held.empty()) held.resize(size_t(batch) * rowBytes);
                    std::memcpy(held.data() + size_t(nHeld) * rowBytes, r, rowBytes);
                    if (++nHeld == batch) rowsIn(held.data(), batch, rowBytes), nHeld = 0;
                    return y + nHeld < h;
                }
                accumulate(sums[0], r);
                ++y;
                if (y % fv == 0) emit(sums[0], y / fv - 1, fv);
                return y < h;
            }, got, fast, batch ? &coded : nullptr);
            if (nHeld) rowsIn(held.data(), nHeld, rowBytes);
            if (!ok) {  // small, or a filter chain that cannot stream: decode whole, then the same box filter
                if (raw.empty() && !doc.decode(s_, raw, true)) return false;
                if (raw.size() < rowBytes) return false;
                const int rows = int(std::min<size_t>(size_t(h), raw.size() / rowBytes));
                rowsIn(raw.data(), rows, rowBytes);
                std::vector<uint8_t>().swap(raw);
            } else if (got == 0) {
                return false;
            }
            if (!batch && ok && y % fv != 0 && y / fv < out.h) emit(sums[0], y / fv, y % fv);  // last partial row of blocks
            // the short last column and row of blocks: the level spans exactly the image, as the sampler assumes
            const int rt = quick && int64_t(out.w) * out.h >= FastReduce::kRespanMin ? FastReduce::threads(int64_t(w) * h) : 1;
            respanBlocks(px, out.w, w, f, size_t(out.w), 1, size_t(out.h), rt);
            respanBlocks(px, out.h, h, fv, 1, size_t(out.w), size_t(out.w), rt);
        }
    }
    // Soft mask or explicit stencil mask -> alpha (nearest-sampled to this level's size).
    auto applyAlpha = [&](const Stream* ms, bool explicitMask) {
        ImageEntry me;
        me.doc_ = doc_; me.s_ = ms; me.color_ = &color_->plain().forMasks();  // samples are alpha, not colour: no output intent
        auto mn = [&](const char* k, double def) { const Obj* o = ms->dict->get(k); return o ? doc.resolve(*o).num(def) : def; };
        me.w = int(mn("Width", 0)); me.h = int(mn("Height", 0));
        me.jpeg_ = lastFilter(doc, ms->dict) == "DCTDecode" || lastFilter(doc, ms->dict) == "DCT";
        me.jpx_ = lastFilter(doc, ms->dict) == "JPXDecode";
        me.stencil = explicitMask;
        ImageLevel ml;
        // The mask at this level's resolution: on the same grid (box-filtered alike) when it has the image's size,
        // else the finest power of two that stays at least as fine (nearest-sampled below). Coded masks (JPEG,
        // JPEG 2000) are decoded whole.
        const bool coded = me.jpeg_ || me.jpx_;
        int mf = 1;
        int mfy = 0;
        if (me.w == w && me.h == h && !coded) {
            mf = std::max(1, int(std::lround(1.f / out.scale)));
            mfy = rowFactor;  // reduced more down the rows
        }
        else if (!coded)
            while (me.w / (mf * 2) >= out.w && me.h / (mf * 2) >= out.h) mf *= 2;
        if (me.w <= 0 || me.h <= 0 || !me.decodeAt(mf, ml, mfy)) return;
        // /Matte: the colours were premultiplied by the mask against this colour (ISO 32000-1 11.6.5.3),
        // c' = m + a (c - m); taken back out once the alpha is known.
        bool matte = false;
        uint32_t mrgb = 0;
        if (!explicitMask)
            if (const Obj* mo = ms->dict->get("Matte")) {
                const Obj ma = doc.resolve(*mo);
                if (ma.t == ObjType::Arr && int(ma.a->v.size()) == cs->comps && cs->comps <= 32) {
                    float v[32];
                    for (int i = 0; i < cs->comps; ++i) v[i] = float(doc.resolve(ma.a->v[size_t(i)]).num(0));
                    mrgb = color_->toRGBA(cs, v);
                    matte = true;
                }
            }
        auto setAlpha = [&](uint32_t& q, uint32_t a) {
            const uint32_t na = (q >> 24) * a / 255;
            if (matte && a < 255) {
                uint32_t rgb = 0;
                for (int k = 0; k < 24; k += 8) {
                    const int m = int(mrgb >> k & 0xff), c = int(q >> k & 0xff);
                    const int u = a ? std::clamp(m + ((c - m) * 255 + int(a) / 2) / int(a), 0, 255) : m;
                    rgb |= uint32_t(u) << k;
                }
                q = rgb | (na << 24);
            } else {
                q = (q & 0x00ffffffu) | (na << 24);
            }
        };
        auto maskAt = [&](int mx, int my) {
            uint32_t m = ml.px[size_t(my) * ml.w + mx];
            return explicitMask ? (m >> 24) : (m & 0xff);  // stencil: alpha; SMask: gray value
        };
        const int f = std::max(1, int(std::lround(1.f / out.scale)));
        const int fv = rowFactor ? rowFactor : f;
        if ((f > 1 || fv > 1) && (ml.w != out.w || ml.h != out.h)) {
            // A reduced level under a mask of another size: average the mask as sampled at each native sample
            // of the f x f block, as if it had been applied at full resolution and then box-filtered.
            std::vector<int> col(static_cast<size_t>(w));
            for (int sx = 0; sx < w; ++sx) col[size_t(sx)] = std::min(ml.w - 1, int((sx + 0.5f) * ml.w / w));
            for (int y = 0; y < out.h; ++y) {
                const int sy0 = y * fv, sy1 = std::min(h, sy0 + fv);
                for (int x = 0; x < out.w; ++x) {
                    const int sx0 = x * f, sx1 = std::min(w, sx0 + f);
                    uint32_t sum = 0;
                    for (int sy = sy0; sy < sy1; ++sy) {
                        const int my = std::min(ml.h - 1, int((sy + 0.5f) * ml.h / h));
                        for (int sx = sx0; sx < sx1; ++sx) sum += maskAt(col[size_t(sx)], my);
                    }
                    const uint32_t cnt = uint32_t((sy1 - sy0) * (sx1 - sx0));
                    const uint32_t a = (sum + cnt / 2) / cnt;
                    setAlpha(px[size_t(y) * out.w + x], a);
                }
            }
            return;
        }
        for (int y = 0; y < out.h; ++y) {
            int my = std::min(ml.h - 1, int((y + 0.5f) * ml.h / out.h));
            for (int x = 0; x < out.w; ++x) {
                int mx = std::min(ml.w - 1, int((x + 0.5f) * ml.w / out.w));
                uint32_t m = ml.px[size_t(my) * ml.w + mx];
                uint32_t a = explicitMask ? (m >> 24) : (m & 0xff);  // stencil: alpha; SMask: gray value
                setAlpha(px[size_t(y) * out.w + x], a);
            }
        }
    };
    if (!stencil && !noMask_) {
        if (const Obj* sm = d->get("SMask")) {
            Obj so = doc.resolve(*sm);
            if (so.t == ObjType::Strm) applyAlpha(so.s, false);
        } else if (const Obj* mk = d->get("Mask")) {
            Obj mo = doc.resolve(*mk);
            // A stencil mask; one written without /ImageMask true is a grey image, read as a soft mask (as
            // other readers do). Colour-key arrays are not handled.
            if (mo.t == ObjType::Strm) {
                const Obj* im = mo.s->dict->get("ImageMask");
                const Obj iv = im ? doc.resolve(*im) : Obj();
                applyAlpha(mo.s, iv.t == ObjType::Bool && iv.b);
            }
        }
    }
    (void)boolean;
    out.opaque = allOpaque(px);
    return true;
}

bool ImageEntry::decodeUpscaled(int denom, ImageLevel& out) {
    out.w = (w + denom - 1) / denom;
    out.h = (h + denom - 1) / denom;
    out.scale = 1.f / float(denom);
    // The colour at the coarsest level that is still at least as fine as the output (it is coarser than the
    // mask to begin with, so mostly its full resolution).
    ImageEntry& c = *colour_;
    const float need = std::min(1.f, std::max(float(out.w) / float(c.w), float(out.h) / float(c.h)));
    ImageLevel cl;
    if (!c.decodeAt(c.denomFor(need), cl) || cl.w <= 0 || cl.h <= 0 || cl.px.size() < size_t(cl.w) * size_t(cl.h))
        return false;
    // Bilinear between the colour's sample centres.
    std::vector<int> x0(size_t(out.w)), x1(size_t(out.w));
    std::vector<uint32_t> fx(size_t(out.w));
    for (int x = 0; x < out.w; ++x) {
        const float sx = std::clamp((float(x) + 0.5f) * float(cl.w) / float(out.w) - 0.5f, 0.f, float(cl.w - 1));
        x0[size_t(x)] = int(sx);
        x1[size_t(x)] = std::min(int(sx) + 1, cl.w - 1);
        fx[size_t(x)] = uint32_t((sx - float(int(sx))) * 256.f);
    }
    out.px.assign(size_t(out.w) * size_t(out.h), 0);
    for (int y = 0; y < out.h; ++y) {
        const float sy = std::clamp((float(y) + 0.5f) * float(cl.h) / float(out.h) - 0.5f, 0.f, float(cl.h - 1));
        const int y0 = int(sy), y1 = std::min(y0 + 1, cl.h - 1);
        const uint32_t fy = uint32_t((sy - float(y0)) * 256.f);
        const uint32_t* r0 = &cl.px[size_t(y0) * cl.w];
        const uint32_t* r1 = &cl.px[size_t(y1) * cl.w];
        uint32_t* o = &out.px[size_t(y) * out.w];
        for (int x = 0; x < out.w; ++x) {
            const uint32_t a = fx[size_t(x)];
            const uint32_t w4[4] = {(256 - a) * (256 - fy), a * (256 - fy), (256 - a) * fy, a * fy};
            const uint32_t q[4] = {r0[x0[size_t(x)]], r0[x1[size_t(x)]], r1[x0[size_t(x)]], r1[x1[size_t(x)]]};
            uint32_t p = 0;
            for (int k = 0; k < 32; k += 8) {
                uint32_t s = 0;
                for (int i = 0; i < 4; ++i) s += (q[i] >> k & 0xff) * w4[i];
                p |= ((s + 32768) >> 16) << k;
            }
            o[x] = p;
        }
    }
    return true;
}

size_t ImageEntry::evict(const ImageLevel* l) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = boxes_.begin(); it != boxes_.end(); ++it)
        if (it->second.get() == l) {
            const size_t b = l->px.size() * 4;
            boxes_.erase(it);
            return b;
        }
    for (auto it = levels_.begin(); it != levels_.end(); ++it)
        if (it->get() == l) {
            size_t b = 0;
            const int from = l->from;
            const bool base = !l->mip;
            // a decode goes with its halvings: they are only used with it
            levels_.erase(std::remove_if(levels_.begin(), levels_.end(),
                                         [&](const std::unique_ptr<ImageLevel>& x) {
                                             const bool drop = x.get() == l || (base && x->from == from && x->mip);
                                             if (drop) b += x->px.size() * 4;
                                             return drop;
                                         }),
                          levels_.end());
            return b;
        }
    for (auto it = tiles_.begin(); it != tiles_.end(); ++it)
        if (it->second.get() == l) {
            size_t b = l->px.size() * 4;
            tiles_.erase(it);
            return b;
        }
    return 0;
}

// ---------------------------------------------------------------- ImageStore
size_t ImageStore::trim(size_t budget) {
    // the stores of masks and of pages with their own colour first, each to an equal share
    std::vector<ImageStore*> others;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& [k, o] : others_) others.push_back(o.get());
    }
    size_t keptOthers = 0;
    for (ImageStore* o : others) keptOthers += o->trim(budget / (others.size() + 1));
    return keptOthers + trimOwn(budget > keptOthers ? budget - keptOthers : 0);
}

size_t ImageStore::trimOwn(size_t budget) {
    std::lock_guard<std::mutex> lk(mu_);
    struct Victim {
        uint64_t used;
        ImageEntry* e;
        const ImageLevel* l;
    };
    std::vector<Victim> v;
    size_t total = 0;
    auto collect = [&](ImageEntry* e) {
        std::lock_guard<std::mutex> el(e->mu_);
        for (auto& l : e->levels_) {
            v.push_back({l->used.load(std::memory_order_relaxed), e, l.get()});
            total += l->px.size() * 4;
        }
        for (auto& [tk, t] : e->tiles_) {
            v.push_back({t->used.load(std::memory_order_relaxed), e, t.get()});
            total += t->px.size() * 4;
        }
        for (auto& [g, b] : e->boxes_) {
            v.push_back({b->used.load(std::memory_order_relaxed), e, b.get()});
            total += b->px.size() * 4;
        }
        return e->strict_.get();
    };
    for (auto& [k, e] : images_)
        if (ImageEntry* twin = collect(e.get())) collect(twin);
    if (total <= budget) return total;
    std::sort(v.begin(), v.end(), [](const Victim& a, const Victim& b) { return a.used < b.used; });
    for (const Victim& x : v) {
        if (total <= budget) break;
        total -= x.e->evict(x.l);
    }
    return total;
}

namespace {
// A Decode array (8.9.5.2) as a 256-entry map per component, components beyond its pairs repeating the last pair;
// null when it maps every code to itself or is not an array of pairs.
// index: an Indexed image's samples, whose decoded values are palette indices (0..255), not fractions.
std::shared_ptr<const ImageEntry::DecodeMap> decodeMapOf(Document& doc, const Obj& a, size_t comps, bool index = false) {
    if (a.t != ObjType::Arr || a.a->v.size() < 2) return nullptr;
    auto m = std::make_shared<ImageEntry::DecodeMap>(comps);
    bool identity = true;
    for (size_t c = 0; c < comps; ++c) {
        const size_t k = std::min(c, a.a->v.size() / 2 - 1);
        const double lo = doc.resolve(a.a->v[2 * k]).num(0), hi = doc.resolve(a.a->v[2 * k + 1]).num(1);
        for (int v = 0; v < 256; ++v) {
            const double x = lo + v / 255.0 * (hi - lo);
            (*m)[c][size_t(v)] = uint8_t(index ? std::lround(std::clamp(x, 0.0, 255.0)) : std::lround(std::clamp(x, 0.0, 1.0) * 255));
            identity = identity && (*m)[c][size_t(v)] == v;
        }
    }
    return identity ? nullptr : m;
}
}  // namespace

ImageEntry* ImageEntry::strictJpx() {
    if (!jpx_ || !decodeMap_ || colour_) return this;
    std::lock_guard<std::mutex> lk(mu_);
    if (!strict_) {
        auto e = std::make_unique<ImageEntry>();
        e->doc_ = doc_; e->s_ = s_; e->color_ = color_; e->jpxShare_ = jpxShare_;
        e->w = w; e->h = h; e->nativeW = nativeW; e->nativeH = nativeH;
        e->stencil = stencil; e->unsupported = unsupported;
        e->jpx_ = true; e->noMask_ = noMask_;
        strict_ = std::move(e);
    }
    return strict_.get();
}

ImageStore* ImageStore::withColor(ColorStore* c) {
    if (!c || c == color) return this;
    std::lock_guard<std::mutex> lk(mu_);
    std::unique_ptr<ImageStore>& o = others_[c];
    if (!o) {
        o = std::make_unique<ImageStore>();
        o->color = c;
    }
    return o.get();
}

ImageStore* ImageStore::forMasks() { return color ? withColor(&color->forMasks()) : this; }

ImageEntry* ImageStore::get(Document& doc, const Stream* s) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = images_.find(s);
    if (it != images_.end()) return it->second.get();
    auto e = std::make_unique<ImageEntry>();
    e->doc_ = &doc; e->s_ = s;
    if (!color && !ownColor_) ownColor_ = std::make_unique<ColorStore>(doc);
    e->color_ = color ? color : ownColor_.get();
    e->jpxShare_ = jpxShare;
    const Dict* d = s->dict;
    auto num = [&](const char* k) { const Obj* o = d->get(k); return o ? doc.resolve(*o).num(0) : 0.0; };
    auto dim = [&](const char* k) { double v = num(k); return v >= 1 && v <= double(1 << 24) ? int(v) : 0; };
    e->w = dim("Width"); e->h = dim("Height");
    if (const Obj* im = d->get("ImageMask")) { Obj r = doc.resolve(*im); e->stencil = r.t == ObjType::Bool && r.b; }
    {
        bool interpolate = false;
        if (const Obj* ip = d->get("Interpolate")) { Obj r = doc.resolve(*ip); interpolate = r.t == ObjType::Bool && r.b; }
        e->bilevel = e->stencil || num("BitsPerComponent") == 1;
        e->crisp = !interpolate;
    }
    std::string_view f = lastFilter(doc, d);
    e->jpeg_ = f == "DCTDecode" || f == "DCT";
    e->jpx_ = f == "JPXDecode";
    if (e->jpeg_) {  // the DCT filter's /ColorTransform: the last of DecodeParms when an array
        Obj dp = d->get("DecodeParms") ? doc.resolve(*d->get("DecodeParms")) : Obj();
        if (dp.t == ObjType::Arr && !dp.a->v.empty()) dp = doc.resolve(dp.a->v.back());
        if (const Dict* pd = dp.t == ObjType::Dct ? dp.d : nullptr)
            if (const Obj* ct = pd->get("ColorTransform")) {
                const Obj v = doc.resolve(*ct);
                if (v.isNum()) e->colorTransform_ = v.num() != 0 ? 1 : 0;
            }
    }
    if (e->jpeg_)
        if (const Obj* dec = d->get("Decode")) {
            Obj a = doc.resolve(*dec);
            const Obj* c = d->get("ColorSpace");
            const CSInfo* cs = c && !e->stencil ? e->color_->resolve(*c) : nullptr;
            e->decodeMap_ = decodeMapOf(doc, a, 4, cs && cs->kind == CSKind::Indexed);
        }
    if (e->jpx_ && !e->stencil)
        if (const Obj* dec = d->get("Decode"))
            if (const Obj* c = d->get("ColorSpace")) {
                const CSInfo* cs = e->color_->resolve(*c);
                if (cs && cs->comps > 0 && cs->comps <= 32 && cs->kind != CSKind::Pattern && cs->kind != CSKind::Indexed)
                    e->decodeMap_ = decodeMapOf(doc, doc.resolve(*dec), size_t(cs->comps));
            }
    e->unsupported = e->w <= 0 || e->h <= 0;
    // A colour space named by anything but a device space: an image XObject cannot name a resource (an inline
    // image's is looked up as it is interned), and other readers draw nothing rather than guess one.
    if (!e->stencil)
        if (const Obj* c = d->get("ColorSpace"); c && doc.resolve(*c).t == ObjType::Name) {
            const std::string_view n = doc.resolve(*c).str();
            if (n != "DeviceGray" && n != "DeviceRGB" && n != "DeviceCMYK" && n != "CalGray" && n != "CalRGB" &&
                n != "G" && n != "RGB" && n != "CMYK")
                e->unsupported = true;
        }
    e->nativeW = e->w;
    e->nativeH = e->h;
    // A mask finer than the image (a scan in layers: coarse colour, sharp letter shapes): levels are made on the
    // mask's grid, the colour scaled up to it, so that the mask keeps its detail.
    if (!e->unsupported && !e->stencil) {
        const Obj* m = d->get("SMask");
        if (!m) m = d->get("Mask");
        const Obj mo = m ? doc.resolve(*m) : Obj();
        if (mo.t == ObjType::Strm) {
            auto mnum = [&](const char* k) { const Obj* o = mo.s->dict->get(k); return o ? doc.resolve(*o).num(0) : 0.0; };
            const double mw = mnum("Width"), mh = mnum("Height");
            if (mw >= e->w && mh >= e->h && (mw > e->w || mh > e->h) && mw <= double(1 << 24) && mh <= double(1 << 24)) {
                auto c = std::make_unique<ImageEntry>();
                c->doc_ = e->doc_; c->s_ = s; c->color_ = e->color_; c->jpxShare_ = e->jpxShare_;
                c->w = c->nativeW = e->w; c->h = c->nativeH = e->h;
                c->jpeg_ = e->jpeg_; c->jpx_ = e->jpx_; c->decodeMap_ = e->decodeMap_;
                c->noMask_ = true;
                e->colour_ = std::move(c);
                e->w = int(mw);
                e->h = int(mh);
                e->jpeg_ = e->jpx_ = false;
            }
        }
    }
    ImageEntry* r = e.get();
    images_.emplace(s, std::move(e));
    return r;
}

size_t ImageStore::bytes() const {
    std::lock_guard<std::mutex> lk(mu_);
    size_t b = 0;
    for (auto& [k, e] : images_) b += e->bytes();
    for (auto& [k, o] : others_) b += o->bytes();
    return b;
}

bool jpegInfo(const uint8_t* data, size_t size, int& width, int& height, int& components, bool& inverted) {
    if (data) {
        const size_t at = jpegStart(data, size);
        data += at;
        size -= at;
    }
    if (!data || size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj) return false;
    bool ok = tjOk(tj, tj3DecompressHeader(tj, data, size));
    width = tj3Get(tj, TJPARAM_JPEGWIDTH), height = tj3Get(tj, TJPARAM_JPEGHEIGHT);
    const int cs = tj3Get(tj, TJPARAM_COLORSPACE);
    ok = ok && width > 0 && height > 0 && cs >= 0;
    components = cs == TJCS_GRAY ? 1 : cs == TJCS_CMYK || cs == TJCS_YCCK ? 4 : 3;
    // It decodes (at 1/8, which reads every scan).
    if (ok) {
        const tjscalingfactor sf = {1, 8};
        ok = tj3SetScalingFactor(tj, sf) == 0;
        const int ow = TJSCALED(width, sf), oh = TJSCALED(height, sf);
        const int pf = components == 1 ? TJPF_GRAY : components == 4 ? TJPF_CMYK : TJPF_RGB;
        std::vector<uint8_t> px(size_t(ow) * size_t(oh) * size_t(tjPixelSize[pf]));
        ok = ok && tjOk(tj, tj3Decompress8(tj, data, size, px.data(), 0, pf));
    }
    tj3Destroy(tj);
    // An Adobe APP14 marker: its CMYK is stored inverted.
    inverted = false;
    if (ok && components == 4)
        for (size_t i = 2; i + 9 < size && data[i] == 0xFF;) {
            const uint8_t m = data[i + 1];
            if (m == 0xDA || m == 0xD9) break;  // the scan: no more markers to read
            const size_t len = size_t(data[i + 2]) << 8 | data[i + 3];
            if (m == 0xEE && len >= 12 && std::memcmp(data + i + 4, "Adobe", 5) == 0) inverted = true;
            i += 2 + len;
        }
    return ok;
}

}  // namespace leyenda
