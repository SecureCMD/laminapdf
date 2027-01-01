// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "syntax/filters.h"
#include "cpu/per_thread.h"

#include <brotli/decode.h>

#include <libdeflate.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "syntax/lexer.h"

namespace leyenda {

namespace {

// Fast path: whole-buffer decompression. Fails on damaged or truncated data.
bool inflateWhole(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t limit) {
    struct Free {
        void operator()(libdeflate_decompressor* d) const { libdeflate_free_decompressor(d); }
    };
    struct Decompressor {
        std::unique_ptr<libdeflate_decompressor, Free> p{libdeflate_alloc_decompressor()};
    };
    // Nothing to inflate (also: an empty buffer's data() may be null, which the C library must not see).
    if (!n) return false;
    std::unique_ptr<libdeflate_decompressor, Free>& d = perThread<Decompressor>([] {}).p;
    if (!d) return false;
    const size_t base = out.size();
    size_t cap = std::min(limit, std::max<size_t>(n * 6, 4096));
    for (int tries = 0; tries < 8; ++tries) {
        out.resize(base + cap);
        size_t actual = 0;
        auto r = libdeflate_zlib_decompress(d.get(), in, n, out.data() + base, cap, &actual);
        if (r == LIBDEFLATE_SUCCESS) {
            out.resize(base + actual);
            return true;
        }
        if (r != LIBDEFLATE_INSUFFICIENT_SPACE || cap >= limit) break;
        cap = std::min(limit, cap * 4);
    }
    out.resize(base);
    return false;
}

// Whether raw deflate data (no zlib header or checksum) runs to its final block.
bool deflateComplete(const uint8_t* in, size_t n) {
    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) return false;
    uint8_t sink[16384];
    int ret = Z_OK;
    while (ret == Z_OK) {
        if (zs.avail_in == 0 && n > 0) {
            uInt chunk = uInt(std::min<size_t>(n, UINT_MAX));
            zs.next_in = const_cast<Bytef*>(in);
            zs.avail_in = chunk;
            in += chunk;
            n -= chunk;
        }
        zs.next_out = sink;
        zs.avail_out = sizeof sink;
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret == Z_BUF_ERROR) {
            if (zs.avail_in != 0 || n == 0) break;
            ret = Z_OK;
        }
    }
    inflateEnd(&zs);
    return ret == Z_STREAM_END;
}

// Slow path: streaming inflate that keeps everything produced before an error.
bool inflateStreaming(const uint8_t* in, size_t n, std::vector<uint8_t>& out, bool* damaged, size_t limit) {
    const uint8_t* const in0 = in;
    const size_t n0 = n;
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) return false;
    const size_t base = out.size();
    size_t pos = base;
    out.resize(pos + std::min(limit, std::max<size_t>(n * 4, 4096)));
    bool end = false, checksumOnly = false, dataError = false, tooLong = false;
    while (n > 0 || zs.avail_in > 0) {
        if (zs.avail_in == 0) {
            uInt chunk = uInt(std::min<size_t>(n, UINT_MAX));
            zs.next_in = const_cast<Bytef*>(in);
            zs.avail_in = chunk;
            in += chunk;
            n -= chunk;
        }
        if (pos == out.size()) {
            if (pos - base >= limit) {
                tooLong = true;
                break;
            }
            out.resize(base + std::min(limit, 2 * (out.size() - base)));
        }
        size_t room = std::min<size_t>(out.size() - pos, UINT_MAX);
        zs.next_out = out.data() + pos;
        zs.avail_out = uInt(room);
        int ret = inflate(&zs, Z_NO_FLUSH);
        pos += room - zs.avail_out;
        if (ret == Z_STREAM_END) {
            end = true;
            break;
        }
        if (ret != Z_OK && ret != Z_BUF_ERROR) {  // damaged: keep what we have
            dataError = true;
            checksumOnly = ret == Z_DATA_ERROR && zs.msg && std::strcmp(zs.msg, "incorrect data check") == 0;
            break;
        }
        if (ret == Z_BUF_ERROR && zs.avail_in == 0 && n == 0) break;
    }
    out.resize(pos);
    inflateEnd(&zs);
    // Not damaged when only the checksum is wrong or missing: the deflate data itself is complete.
    if (damaged && tooLong) *damaged = true;
    else if (damaged && !end && !checksumOnly && n0 > 0)
        *damaged = dataError || n0 < 2 || !deflateComplete(in0 + 2, n0 - 2);
    return pos > base;
}

}  // namespace

size_t zlibStreamLength(const uint8_t* in, size_t n, size_t limit, bool* cut) {
    if (cut) *cut = false;
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) return 0;
    uint8_t sink[1 << 15];
    size_t made = 0;
    int ret = Z_OK;
    while (ret == Z_OK && made <= limit) {
        if (zs.avail_in == 0) {
            const size_t used = size_t(zs.next_in ? zs.next_in - in : 0);
            if (used >= n) break;
            zs.next_in = const_cast<Bytef*>(in + used);
            zs.avail_in = uInt(std::min<size_t>(n - used, UINT_MAX));
        }
        zs.next_out = sink;
        zs.avail_out = sizeof sink;
        ret = inflate(&zs, Z_NO_FLUSH);
        made += sizeof sink - zs.avail_out;
    }
    const size_t len = ret == Z_STREAM_END ? size_t(zs.next_in - in) : 0;
    if (cut) *cut = ret == Z_OK && made <= limit;
    inflateEnd(&zs);
    return len;
}

bool flateDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, bool* damaged, size_t limit) {
    if (inflateWhole(in, n, out, limit)) return true;
    return inflateStreaming(in, n, out, damaged, limit);
}

bool brotliDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, bool* damaged, size_t limit) {
    if (!n) {  // a stream cut short before it began (and data() of an empty buffer may be null)
        if (damaged) *damaged = true;
        return false;
    }
    BrotliDecoderState* st = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!st) return false;
    const size_t start = out.size();
    size_t availIn = n, pos = start;
    const uint8_t* next = in;
    out.resize(start + std::min(limit, std::max<size_t>(n * 4, 4096)));
    BrotliDecoderResult r;
    for (;;) {
        size_t availOut = out.size() - pos;
        uint8_t* o = out.data() + pos;
        r = BrotliDecoderDecompressStream(st, &availIn, &next, &availOut, &o, nullptr);
        pos = size_t(o - out.data());
        if (r != BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT || pos - start >= limit) break;
        out.resize(start + std::min(limit, 2 * (out.size() - start) + 4096));
    }
    BrotliDecoderDestroyInstance(st);
    out.resize(pos);
    if (r != BROTLI_DECODER_RESULT_SUCCESS && damaged) *damaged = true;
    return r == BROTLI_DECODER_RESULT_SUCCESS || pos > start;
}

void lzwDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, int early, size_t limit) {
    const size_t base = out.size();
    std::vector<std::pair<int, uint8_t>> table;  // (prefix code, last byte)
    std::vector<uint8_t> tmp;
    auto reset = [&] {
        table.clear();
        for (int i = 0; i < 256; ++i) table.push_back({-1, uint8_t(i)});
        table.push_back({-1, 0});  // 256: clear table
        table.push_back({-1, 0});  // 257: end of data
    };
    reset();
    int bits = 9, prev = -1;
    uint32_t buf = 0;
    int nb = 0;
    size_t i = 0;
    auto emit = [&](int code) -> uint8_t {
        tmp.clear();
        while (code >= 0) {
            tmp.push_back(table[size_t(code)].second);
            code = table[size_t(code)].first;
        }
        for (size_t k = tmp.size(); k-- > 0;) out.push_back(tmp[k]);
        return tmp.back();
    };
    for (;;) {
        if (out.size() - base >= limit) {
            out.resize(base + limit);
            break;
        }
        while (nb < bits && i < n) {
            buf = (buf << 8) | in[i++];
            nb += 8;
        }
        if (nb < bits) break;
        int code = int((buf >> (nb - bits)) & ((1u << bits) - 1));
        nb -= bits;
        if (code == 256) {
            reset();
            bits = 9;
            prev = -1;
            continue;
        }
        if (code == 257) break;
        if (prev < 0) {
            if (code >= int(table.size())) break;  // damaged: the first code after a reset must be a literal
            emit(code);
            prev = code;
            continue;
        }
        if (code > int(table.size())) break;  // damaged: beyond the next free entry
        uint8_t first;
        if (code < int(table.size())) {
            first = emit(code);
            table.push_back({prev, first});
        } else {  // KwKwK
            int c = prev;
            while (table[size_t(c)].first >= 0) c = table[size_t(c)].first;
            first = table[size_t(c)].second;
            table.push_back({prev, first});
            emit(int(table.size()) - 1);
        }
        prev = code;
        int sz = int(table.size()) + early;
        if (sz >= 4096) sz = 4095;
        bits = sz >= 2048 ? 12 : sz >= 1024 ? 11 : sz >= 512 ? 10 : 9;
    }
}

size_t lzwStreamLength(const uint8_t* in, size_t n, int early, size_t limit, bool* cut) {
    if (cut) *cut = false;
    // The codes are read as lzwDecode reads them; only the length of each table entry is kept.
    std::vector<uint32_t> len(258, 1);
    int bits = 9, prev = -1;
    uint32_t buf = 0;
    int nb = 0;
    size_t i = 0, made = 0;
    auto reset = [&] {
        len.resize(258);
        bits = 9;
        prev = -1;
    };
    for (;;) {
        while (nb < bits && i < n) {
            buf = (buf << 8) | in[i++];
            nb += 8;
        }
        if (nb < bits) {
            if (cut) *cut = true;
            return 0;
        }
        const int code = int((buf >> (nb - bits)) & ((1u << bits) - 1));
        nb -= bits;
        if (code == 256) {
            reset();
            continue;
        }
        if (code == 257) return i;
        const int size = int(len.size());
        if (prev < 0) {
            if (code >= size) return 0;  // damaged
            made += len[size_t(code)];
        } else {
            if (code > size) return 0;  // damaged
            const uint32_t l = code < size ? len[size_t(code)] : len[size_t(prev)] + 1;
            made += l;
            if (size < 4096) len.push_back(len[size_t(prev)] + 1);
        }
        if (made > limit) return 0;
        prev = code;
        int sz = int(len.size()) + early;
        if (sz >= 4096) sz = 4095;
        bits = sz >= 2048 ? 12 : sz >= 1024 ? 11 : sz >= 512 ? 10 : 9;
    }
}

void asciiHexDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    // White space is skipped; any other character that is not a hex digit ends the data, as '>' does (7.4.2).
    int hi = -1;
    for (size_t i = 0; i < n; ++i) {
        if (in[i] == '>') break;
        int v = hexValue(char(in[i]));
        if (v < 0) {
            if (isWs(in[i])) continue;
            break;
        }
        if (hi < 0) {
            hi = v;
        } else {
            out.push_back(uint8_t(hi * 16 + v));
            hi = -1;
        }
    }
    if (hi >= 0) out.push_back(uint8_t(hi * 16));
}

void ascii85Decode(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    uint32_t tuple = 0;
    int cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = in[i];
        if (c == '~') break;
        if (isWs(c)) continue;
        if (c == 'z' && cnt == 0) {
            out.insert(out.end(), 4, 0);
            continue;
        }
        if (c < '!' || c > 'u') continue;
        tuple = tuple * 85 + uint32_t(c - '!');
        if (++cnt == 5) {
            for (int k = 3; k >= 0; --k) out.push_back(uint8_t(tuple >> (k * 8)));
            tuple = 0;
            cnt = 0;
        }
    }
    if (cnt > 1) {
        for (int k = cnt; k < 5; ++k) tuple = tuple * 85 + 84;
        for (int k = 0; k < cnt - 1; ++k) out.push_back(uint8_t(tuple >> ((3 - k) * 8)));
    }
}

void runLengthDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t limit) {
    const size_t base = out.size();
    size_t i = 0;
    while (i < n) {
        if (out.size() - base >= limit) {
            out.resize(base + limit);
            break;
        }
        int len = in[i++];
        if (len == 128) break;
        if (len < 128) {
            size_t k = std::min<size_t>(size_t(len) + 1, n - i);
            out.insert(out.end(), in + i, in + i + k);
            i += k;
        } else if (i < n) {
            out.insert(out.end(), size_t(257 - len), in[i++]);
        }
    }
}

// Starts inflating a zlib stream. A well-formed zlib header is skipped and the deflate data inflated raw: the
// trailing Adler-32 is then not computed (output is the same; a damaged checksum was never an error here).
static int inflateStart(z_stream& zs, const uint8_t*& in, size_t& n) {
    if (n >= 2 && (in[0] & 0x0f) == 8 && (in[0] >> 4) <= 7 && ((in[0] << 8) | in[1]) % 31 == 0 && !(in[1] & 0x20)) {
        in += 2;
        n -= 2;
        return inflateInit2(&zs, -15);
    }
    return inflateInit(&zs);
}

namespace {
inline uint8_t paeth(int a, int b, int c) {
    const int pa = std::abs(b - c), pb = std::abs(a - c), pc = std::abs(a + b - 2 * c);
    return uint8_t((pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c));
}

// Sub, Average and Paeth for B bytes per pixel, the left pixel kept in registers (reading it back from the row
// just written would chain every byte on a store-to-load round trip).
template <size_t B>
void unpredictLeft(int type, uint8_t* row, const uint8_t* prev, size_t rowBytes) {
    uint8_t a[B] = {}, c[B] = {};  // left and upper-left: zero before the first pixel
    const size_t whole = rowBytes / B * B;
    size_t x = 0;
    for (; x < whole; x += B)
        for (size_t k = 0; k < B; ++k) {
            const uint8_t b = prev[x + k];
            uint8_t v = row[x + k];
            if (type == 1) v = uint8_t(v + a[k]);
            else if (type == 3) v = uint8_t(v + (a[k] + b) / 2);
            else v = uint8_t(v + paeth(a[k], b, c[k]));
            row[x + k] = v;
            a[k] = v;
            c[k] = b;
        }
    for (size_t k = 0; x < rowBytes; ++x, ++k) {  // a partial last pixel
        const uint8_t b = prev[x];
        uint8_t v = row[x];
        if (type == 1) v = uint8_t(v + a[k]);
        else if (type == 3) v = uint8_t(v + (a[k] + b) / 2);
        else v = uint8_t(v + paeth(a[k], b, c[k]));
        row[x] = v;
    }
}
}  // namespace

namespace {
// One PNG row (filter 'type', without its type byte) undone in place against the row above.
void unpredictRow(int type, uint8_t* row, const uint8_t* prev, size_t rowBytes, size_t bpp) {
    if (type == 2) {
        for (size_t x = 0; x < rowBytes; ++x) row[x] = uint8_t(row[x] + prev[x]);
    } else if (type == 1 || type == 3 || type == 4) {
        switch (bpp) {
            case 1: unpredictLeft<1>(type, row, prev, rowBytes); break;
            case 2: unpredictLeft<2>(type, row, prev, rowBytes); break;
            case 3: unpredictLeft<3>(type, row, prev, rowBytes); break;
            case 4: unpredictLeft<4>(type, row, prev, rowBytes); break;
            case 6: unpredictLeft<6>(type, row, prev, rowBytes); break;
            case 8: unpredictLeft<8>(type, row, prev, rowBytes); break;
            default:
                for (size_t x = 0; x < rowBytes; ++x) {
                    const int a = x >= bpp ? row[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0;
                    if (type == 1) row[x] = uint8_t(row[x] + a);
                    else if (type == 3) row[x] = uint8_t(row[x] + (a + b) / 2);
                    else row[x] = uint8_t(row[x] + paeth(a, b, c));
                }
        }
    }
}
}  // namespace

void unpredictPngRow(uint8_t* row, uint8_t* prev, size_t rowBytes, size_t bpp) {
    unpredictRow(row[0], row + 1, prev, rowBytes, bpp);
    memcpy(prev, row + 1, rowBytes);
}

void unpredictPngRowFrom(uint8_t* row, const uint8_t* above, size_t rowBytes, size_t bpp) {
    unpredictRow(row[0], row + 1, above, rowBytes, bpp);
}

struct PngRows::Pool {
    std::mutex mu;
    std::condition_variable cv, doneCv;
    std::vector<std::thread> th;
    std::vector<std::pair<size_t, size_t>> jobs;  // row ranges, each starting a stretch
    std::atomic<size_t> next{0};
    size_t done = 0;
    int busy = 0;  // helpers inside a batch: the next one is not set up before they leave it
    uint64_t gen = 0;
    bool stop = false;
    uint8_t* rows = nullptr;
    const uint8_t* prev = nullptr;
};

PngRows::PngRows(size_t rowBytes, size_t bpp, int threads)
    : rowBytes_(rowBytes), bpp_(bpp), threads_(threads > 0 ? threads : int(std::min(std::thread::hardware_concurrency(), 8u))),
      zero_(rowBytes, 0) {}

PngRows::~PngRows() {
    if (!pool_) return;
    {
        std::lock_guard<std::mutex> lk(pool_->mu);
        pool_->stop = true;
    }
    pool_->cv.notify_all();
    for (auto& t : pool_->th) t.join();
}

// Rows a .. b - 1, a starting a stretch: its row above is 'prev' when a is the batch's first row.
void PngRows::rowsOf(uint8_t* rows, size_t a, size_t b, const uint8_t* prev) {
    const size_t unit = rowBytes_ + 1;
    for (size_t r = a; r < b; ++r) {
        uint8_t* row = rows + r * unit;
        const uint8_t* above = r == 0 ? prev : pngRowStandsAlone(row[0]) ? zero_.data() : row - unit + 1;
        unpredictRow(row[0], row + 1, above, rowBytes_, bpp_);
    }
}

void PngRows::run(uint8_t* rows, size_t count, uint8_t* prev) {
    if (count == 0) return;
    const size_t unit = rowBytes_ + 1;
    // Stretches, grouped into jobs of about count / (4 * threads) rows each.
    std::vector<std::pair<size_t, size_t>> jobs;
    if (threads_ > 1 && count * unit >= (size_t(1) << 20)) {
        const size_t want = std::max<size_t>(1, count / (size_t(threads_) * 4));
        size_t a = 0;
        for (size_t r = 1; r < count; ++r)
            if (r - a >= want && pngRowStandsAlone(rows[r * unit])) {
                jobs.emplace_back(a, r);
                a = r;
            }
        jobs.emplace_back(a, count);
    }
    if (jobs.size() < 2) {
        rowsOf(rows, 0, count, prev);
    } else {
        if (!pool_) {
            pool_ = std::make_unique<Pool>();
            Pool* P = pool_.get();
            for (int t = 1; t < threads_; ++t)
                P->th.emplace_back([this, P] {
                    uint64_t seen = 0;
                    std::unique_lock<std::mutex> lk(P->mu);
                    for (;;) {
                        P->cv.wait(lk, [&] { return P->stop || P->gen != seen; });
                        if (P->stop) return;
                        seen = P->gen;
                        ++P->busy;
                        lk.unlock();
                        size_t did = 0;
                        for (size_t j; (j = P->next.fetch_add(1)) < P->jobs.size(); ++did)
                            rowsOf(P->rows, P->jobs[j].first, P->jobs[j].second, P->prev);
                        lk.lock();
                        P->done += did;
                        --P->busy;
                        P->doneCv.notify_all();
                    }
                });
        }
        Pool* P = pool_.get();
        {
            std::unique_lock<std::mutex> lk(P->mu);
            P->doneCv.wait(lk, [&] { return P->busy == 0; });
            P->jobs = std::move(jobs);
            P->rows = rows;
            P->prev = prev;
            P->next = 0;
            P->done = 0;
            ++P->gen;
        }
        P->cv.notify_all();
        size_t did = 0;
        for (size_t j; (j = P->next.fetch_add(1)) < P->jobs.size(); ++did)
            rowsOf(rows, P->jobs[j].first, P->jobs[j].second, prev);
        std::unique_lock<std::mutex> lk(P->mu);
        P->done += did;
        P->doneCv.wait(lk, [&] { return P->done == P->jobs.size(); });
    }
    memcpy(prev, rows + (count - 1) * unit + 1, rowBytes_);
}

size_t flateRows(const uint8_t* in, size_t n, size_t rowBytes, const PredictorParams& pp,
                 const std::function<bool(const uint8_t*)>& onRow) {
    if (rowBytes == 0) return 0;
    const bool png = pp.predictor >= 10;
    size_t bpp = 1;
    if (png) {
        if (pp.colors < 1 || pp.colors > 32) return 0;
        bpp = std::max<size_t>(1, (size_t(pp.colors) * size_t(std::max(pp.bitsPerComponent, 1)) + 7) / 8);
    }
    const size_t unit = rowBytes + (png ? 1 : 0);  // PNG rows start with their filter type
    std::vector<uint8_t> cur(unit), prev(png ? rowBytes : 0, 0);
    size_t have = 0, rows = 0;
    // Decoded as flateChunks decodes (damaged data: the rows before the damage); rows are cut from its pieces.
    flateChunks(in, n, size_t(1) << 18, [&](const uint8_t* p, size_t len) {
        while (len > 0) {
            const size_t take = std::min(len, unit - have);
            memcpy(cur.data() + have, p, take);
            have += take, p += take, len -= take;
            if (have < unit) break;
            uint8_t* row = cur.data();
            if (png) {
                unpredictPngRow(row, prev.data(), rowBytes, bpp);
                row += 1;
            }
            ++rows;
            have = 0;
            if (!onRow(row)) return false;
        }
        return true;
    });
    return rows;
}

int g_inflateSerial = 1;

size_t flateChunks(const uint8_t* in, size_t n, size_t piece,
                   const std::function<bool(const uint8_t*, size_t)>& onPiece,
                   const std::function<void(size_t)>& consumed) {
    if (piece == 0) return 0;
    const size_t whole = n;
    // Well-formed raw deflate data (after a plain zlib header) is decoded by inflateSerial; zlib takes over where
    // it stops, past the bytes it delivered, for damaged data.
    size_t skip = 0;
    if (g_inflateSerial && n >= 2 && (in[0] & 0x0f) == 8 && (in[0] >> 4) <= 7 && ((in[0] << 8) | in[1]) % 31 == 0 &&
        !(in[1] & 0x20)) {
        bool finished = false;
        skip = inflateSerial(in, n, 2, piece, onPiece, consumed, finished);
        if (finished) return skip;
    }
    std::vector<uint8_t> buf(piece);
    size_t have = 0, total = skip, dropped = 0;
    z_stream zs{};
    if (inflateStart(zs, in, n) != Z_OK) return total;
    for (;;) {
        if (zs.avail_in == 0 && n > 0) {
            uInt chunk = uInt(std::min<size_t>(n, 1u << 30));
            zs.next_in = const_cast<Bytef*>(in);
            zs.avail_in = chunk;
            in += chunk;
            n -= chunk;
        }
        zs.next_out = buf.data() + have;
        zs.avail_out = uInt(piece - have);
        const int ret = inflate(&zs, Z_NO_FLUSH);
        have = piece - zs.avail_out;
        if (dropped < skip) {  // output inflateSerial has delivered already
            const size_t k = std::min(have, skip - dropped);
            memmove(buf.data(), buf.data() + k, have - k);
            have -= k;
            dropped += k;
        }
        const bool done = ret == Z_STREAM_END || (ret != Z_OK && ret != Z_BUF_ERROR) ||
                          (ret == Z_BUF_ERROR && zs.avail_in == 0 && n == 0);
        if (have == piece || (done && have > 0)) {
            total += have;
            if (consumed) consumed(whole - n - zs.avail_in);
            const bool more = onPiece(buf.data(), have);
            have = 0;
            if (!more) break;
        }
        if (done) break;
    }
    inflateEnd(&zs);
    return total;
}

void applyPredictor(std::vector<uint8_t>& data, const PredictorParams& pp) {
    if (pp.predictor < 2) return;
    // Out-of-range parameters in hostile files would make row sizes overflow; such data is left as is.
    if (pp.colors < 1 || pp.colors > 32 || pp.columns < 1 || pp.columns > (1 << 24)) return;
    const int bpc = pp.bitsPerComponent;
    if (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) return;
    const size_t bpp = std::max<size_t>(1, (size_t(pp.colors) * size_t(bpc) + 7) / 8);
    const size_t rowLen = (size_t(pp.colors) * size_t(bpc) * size_t(pp.columns) + 7) / 8;
    if (pp.predictor == 2) {  // TIFF: each sample adds the same component of the pixel before, modulo its size
        const size_t comps = size_t(pp.colors);
        for (size_t r = 0; r + rowLen <= data.size(); r += rowLen) {
            uint8_t* row = data.data() + r;
            if (bpc == 8) {
                for (size_t i = bpp; i < rowLen; ++i) row[i] = uint8_t(row[i] + row[i - bpp]);
            } else if (bpc == 16) {  // big-endian samples
                for (size_t i = 2 * comps; i + 1 < rowLen; i += 2) {
                    const unsigned v = (unsigned(row[i]) << 8 | row[i + 1]) + (unsigned(row[i - 2 * comps]) << 8 | row[i - 2 * comps + 1]);
                    row[i] = uint8_t(v >> 8), row[i + 1] = uint8_t(v);
                }
            } else {  // 1, 2, 4 bits, packed from the high bits
                const unsigned mask = (1u << bpc) - 1;
                const size_t n = comps * size_t(pp.columns);
                auto get = [&](size_t k) { return unsigned(row[k * bpc / 8] >> (8 - bpc - k * bpc % 8)) & mask; };
                for (size_t k = comps; k < n; ++k) {
                    const unsigned v = (get(k) + get(k - comps)) & mask;
                    const unsigned sh = unsigned(8 - bpc - k * bpc % 8);
                    uint8_t& b = row[k * bpc / 8];
                    b = uint8_t((b & ~(mask << sh)) | v << sh);
                }
            }
        }
        return;
    }
    // Rows of 1 + rowLen bytes; a last partial row is padded with zeros and kept whole.
    const size_t unit = rowLen + 1;
    const size_t rows = (data.size() + unit - 1) / unit;
    std::vector<uint8_t> out(rows * rowLen, 0);
    const std::vector<uint8_t> zero(rowLen, 0);
    for (size_t r = 0; r < rows; ++r) {
        const size_t i = r * unit;
        const size_t k = std::min(rowLen, data.size() - i - 1);
        uint8_t* row = out.data() + r * rowLen;
        if (k) memcpy(row, data.data() + i + 1, k);
        unpredictRow(data[i], row, r ? row - rowLen : zero.data(), rowLen, bpp);
    }
    data.swap(out);
}

}  // namespace leyenda
