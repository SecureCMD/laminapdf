// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Standard stream filters (ISO 32000-2 7.4) that are not image codecs. Every decoder tolerates damaged
// input: it returns what could be decoded before the damage.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace leyenda {

// The most bytes one filter produces from one stream; output beyond it is dropped and counted as damage.
constexpr size_t kMaxDecoded = size_t(1) << 30;
// The most bytes of a page's contents decoded in all (its streams, however often the contents name them): the
// rest of the contents is left out (kDropContentSize). About 8 times the largest seen in real documents.
constexpr uint64_t kMaxPageContent = uint64_t(3) << 29;
// kMaxPageContent, lowered in tests.
extern uint64_t g_maxPageContent;
// The most operators a page runs, and the most of them that save the graphics state (q), its forms, patterns and
// glyphs included: the rest is left out (kDropContentSize). Over 8 times the most seen on a real page (16.2
// million and 725 000).
constexpr uint64_t kMaxPageOps = uint64_t(1) << 27;
constexpr uint64_t kMaxPageSaves = uint64_t(1) << 23;
// kMaxPageOps and kMaxPageSaves, lowered in tests.
extern uint64_t g_maxPageOps, g_maxPageSaves;
// The most bytes of an object stream, from one object's start, inflated to read that object (other than a
// stream); an object longer than that is kept as far as it was read, and counted as damage.
constexpr size_t kMaxStreamObject = size_t(1) << 24;

struct PredictorParams {
    int predictor = 1;
    int colors = 1;
    int bitsPerComponent = 8;
    int columns = 1;
};

// zlib-wrapped deflate. Appends to 'out'. Returns false only if nothing could be decoded. 'damaged', when
// given, is set when the data is invalid or ends before the deflate stream does (a missing or wrong
// checksum after complete data does not count).
bool flateDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, bool* damaged = nullptr,
                 size_t limit = kMaxDecoded);
// The length of the complete zlib stream at the start of 'in' (header, deflate data and checksum), found by
// inflating it (the output is not kept); 0 when it is damaged, ends after n bytes or inflates past 'limit'. 'cut',
// when given, tells whether it is 0 only because the stream goes on after n bytes.
size_t zlibStreamLength(const uint8_t* in, size_t n, size_t limit = kMaxDecoded, bool* cut = nullptr);
void lzwDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, int earlyChange = 1, size_t limit = kMaxDecoded);
// The length of the LZW data at the start of 'in', up to and including its end-of-data code, found by reading its
// codes (nothing is decoded); 0 when it is damaged, has no end-of-data code in n bytes or decodes past 'limit'.
// 'cut', when given, tells whether it is 0 only because the data goes on after n bytes.
size_t lzwStreamLength(const uint8_t* in, size_t n, int earlyChange = 1, size_t limit = kMaxDecoded,
                       bool* cut = nullptr);
void asciiHexDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
void ascii85Decode(const uint8_t* in, size_t n, std::vector<uint8_t>& out);
void runLengthDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t limit = kMaxDecoded);
// Brotli (RFC 7932, PDF 2.0 BrotliDecode). Appends to 'out'; damaged or truncated data keeps what was decoded
// before the damage and sets 'damaged' when given.
bool brotliDecode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, bool* damaged = nullptr,
                  size_t limit = kMaxDecoded);
// TIFF predictor 2 and PNG predictors (10-15), in place.
void applyPredictor(std::vector<uint8_t>& data, const PredictorParams& p);

// The PNG predictor undone over many rows at once (type byte first in each, 'rowBytes' after it). Rows that need
// no row above (None, Sub, unknown types) start stretches that do not depend on what comes before them: those
// stretches are shared among threads, started the first time a batch has enough of them to pay. The output is
// unpredictPngRow's, row after row.
class PngRows {
public:
    PngRows(size_t rowBytes, size_t bpp, int threads = 0);
    ~PngRows();
    PngRows(const PngRows&) = delete;
    PngRows& operator=(const PngRows&) = delete;
    // 'count' rows of rowBytes + 1 bytes at 'rows', in place; 'prev' (rowBytes) holds the row before the first
    // and receives the last.
    void run(uint8_t* rows, size_t count, uint8_t* prev);

private:
    struct Pool;
    void rowsOf(uint8_t* rows, size_t a, size_t b, const uint8_t* prev);
    size_t rowBytes_, bpp_;
    int threads_;
    std::vector<uint8_t> zero_;
    std::unique_ptr<Pool> pool_;
};

// Row-by-row decoding of a zlib stream without holding the whole output: each complete row of 'rowBytes'
// (after the PNG predictor when p.predictor >= 10) is passed to onRow; onRow returns false to stop.
// Returns the number of rows delivered. TIFF predictor 2 is not handled here (callers decode whole).
size_t flateRows(const uint8_t* in, size_t n, size_t rowBytes, const PredictorParams& p,
                 const std::function<bool(const uint8_t*)>& onRow);
// Decoding of a zlib stream in pieces of up to 'piece' bytes (the last one may be shorter), without holding the
// whole output; onPiece returns false to stop. Damaged data ends the output where it breaks, as flateDecode.
// Returns the number of bytes delivered. 'consumed', when given, learns before each piece how many bytes of 'in'
// have been read to produce it.
size_t flateChunks(const uint8_t* in, size_t n, size_t piece,
                   const std::function<bool(const uint8_t*, size_t)>& onPiece,
                   const std::function<void(size_t)>& consumed = nullptr);
// flateChunks' decoding of raw deflate data from in + skip, for well-formed data only: on bad or truncated data
// it stops with 'finished' false, having delivered only the stream's first bytes (whole pieces); 'finished' is
// true at the end of the final block or when onPiece stopped it. Returns the number of bytes delivered.
size_t inflateSerial(const uint8_t* in, size_t n, size_t skip, size_t piece,
                     const std::function<bool(const uint8_t*, size_t)>& onPiece,
                     const std::function<void(size_t)>& consumed, bool& finished);
// 0: flateChunks uses zlib alone (for tests comparing the two).
extern int g_inflateSerial;
// How many times flateParallel has handed a stretch to zlib because no thread had decoded it (for tests).
extern std::atomic<uint64_t> g_flateZlibRuns;
// How many chunks flateParallel has decoded again from where the one before ends, their own start being wrong or
// none found (for tests).
extern std::atomic<uint64_t> g_flateRedone;
// Chunks of flateParallel that went on as plain bytes (kFastFlateBytes) before their end.
extern std::atomic<uint64_t> g_flateByteChunks;
// A piece of decoded output, the reader's to read and write. Its bytes stay valid while the piece (or a copy) is
// kept; dropping the last copy may hand the memory back to the decoder that made it, for the pieces still to come.
struct FlateBuf {
    std::shared_ptr<uint8_t> p;  // the first byte
    size_t n = 0;
    uint8_t* data() const { return p.get(); }
    size_t size() const { return n; }
    bool empty() const { return n == 0; }
    static FlateBuf of(std::vector<uint8_t>&& v) {  // a piece that owns v
        auto own = std::make_shared<std::vector<uint8_t>>(std::move(v));
        FlateBuf b;
        b.n = own->size();
        b.p = std::shared_ptr<uint8_t>(own, own->data());
        return b;
    }
};
// The same decoding on several threads, for large streams: the output is flateChunks', delivered in order in
// buffers of any size. False, having delivered nothing, when the stream is smaller than this pays for (with
// 'chunk' 0) or not plainly zlib-wrapped: flateChunks then does the work. 'chunk' (compressed bytes each thread
// takes at a time) and 'threads' are chosen when 0.
// 'consumed', when given, learns as the decoding goes how many bytes of 'in' it will not read again.
// 'bytes': a chunk decodes to plain bytes from where it can (kFastFlateBytes; the output is the same either way).
bool flateParallel(const uint8_t* in, size_t n, const std::function<bool(FlateBuf&&)>& onBuffer,
                   size_t chunk = 0, int threads = 0, const std::function<void(size_t)>& consumed = nullptr,
                   bool bytes = true);
// Undoes the PNG predictor of one row in place: 'row' starts with the row's filter type byte, followed by
// 'rowBytes' bytes; 'prev' holds the previous decoded row (zeros before the first) and receives this one.
void unpredictPngRow(uint8_t* row, uint8_t* prev, size_t rowBytes, size_t bpp);
// The same with the row above anywhere (rowBytes of it, only read), left as it is.
void unpredictPngRowFrom(uint8_t* row, const uint8_t* above, size_t rowBytes, size_t bpp);
// Whether a row of this filter type is undone without the row above.
inline bool pngRowStandsAlone(uint8_t type) { return type == 0 || type == 1 || type > 4; }

}  // namespace leyenda
