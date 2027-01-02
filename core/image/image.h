// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Image XObjects: decode on demand at the resolution the view needs, cache mip levels.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "color/color.h"
#include "syntax/document.h"

namespace leyenda {

struct ImageLevel {
    int w = 0, h = 0;
    float scale = 1;            // relative to the native sample grid
    int from = 1;               // the 1/denom decode this level is, or was halved from
    int fromY = 0;              // its rows' own factor when reduced more that way than across (0: from)
    bool mip = false;           // halved from that decode
    bool halved = false;        // a decode whose halvings have been made (on first use smaller than it)
    bool opaque = false;        // every sample has alpha 255
    std::vector<uint32_t> px;   // RGBA8, straight alpha, R in the low byte
    mutable std::atomic<uint64_t> used{0};  // last use, for eviction (ImageStore::trim)
};

// Fast path kFastImageBox: an upright image drawn much smaller than its samples, reduced straight to the device
// pixels it covers. Device column x0 + i takes the source columns u(X) = ua X + ue for X in [x0 + i, x0 + i + 1],
// device row y0 + j the source rows v(Y) = va Y + ve likewise (in samples, row 0 the image's first).
struct BoxGrid {
    int x0 = 0, y0 = 0, nx = 0, ny = 0;
    double ua = 0, ue = 0, va = 0, ve = 0;
    bool operator==(const BoxGrid&) const = default;
};
struct BoxGridHash {
    size_t operator()(const BoxGrid& g) const;
};

// JPX samples as decoded (before colour conversion), shared by stores that draw the same page in different
// colours (the separation planes): each image is decoded once and converted by each store. An entry goes when
// 'sharers' decodes have taken it, or with the last store holding the share.
struct JpxShare;

class ImageEntry {
public:
    int w = 0, h = 0;           // the sample grid levels are made on: the image's, or a finer mask's
    int nativeW = 0, nativeH = 0;  // the image's own samples
    bool stencil = false;       // ImageMask: alpha only, painted with the fill colour
    bool unsupported = false;   // undecodable (damaged data, unknown filter)
    // Enlarged with sharp sample edges (8.9.5.3): any image without /Interpolate true.
    bool crisp = false;
    bool bilevel = false;       // one bit per sample (or an image mask)
    // The level for 'need' device px per native sample (clamped to 1): the decode at denomFor(need), or the
    // smallest of its halvings that is still >= need. Always the same pixels for the same need, whatever was
    // decoded before. Thread-safe; the returned level stays valid.
    // need: the finest the drawing needs (samples per device pixel); needU, needV: that along the columns and the
    // rows, when known (an image drawn far finer one way than the other is reduced more that way).
    // fast: the FastPath bits a decode may use (the level is the same either way).
    const ImageLevel* level(float need, float needU = -1, float needV = -1, uint32_t fast = kFastAll);
    // Whether boxLevel can reduce this image: its samples streamed and converted one by one, opaque (no mask, soft
    // mask or colour key), not a stencil.
    bool boxable() const;
    static constexpr size_t kBoxKeep = 2;  // the reductions boxLevel keeps
    // The image reduced to the device pixels of 'g', each the exact mean of the samples it covers (the part of
    // them inside it): the level's pixel (i, j) is device pixel (g.x0 + i, g.y0 + j). Thread-safe; the last two are
    // kept for later calls, and the one returned lives as long as it is held. Null if it cannot be made.
    std::shared_ptr<const ImageLevel> boxLevel(const BoxGrid& g, uint32_t fast = kFastAll);
    // The same for several grids, out[k] that of grids[k], with the samples decoded once for all of them: the same
    // pixels as one by one. 'keep': the last two are kept as boxLevel's are. 'rowBytes': the most the sums of the rows
    // waiting to be added may take. Thread-safe; passes over samples that cannot be read in place a row at a time are
    // made one after another. The passes made (0: all were kept, or the image cannot be reduced so).
    int boxLevels(std::span<const BoxGrid> grids, std::vector<std::shared_ptr<const ImageLevel>>& out,
                  uint32_t fast = kFastAll, bool keep = true, size_t rowBytes = size_t(2) << 20);
    size_t bytes() const;
    // The same image with the Decode array of a JPX image ignored, as ISO 32000-1 7.4.9 reads (applied by
    // default when the dictionary gives the colour space, as other readers do); itself when that changes nothing.
    ImageEntry* strictJpx();
    using DecodeMap = std::vector<std::array<uint8_t, 256>>;  // per component: code -> code

    // Tiled mode: when the needed resolution of a DCT image exceeds kWholeMaxPx, only the visible
    // tiles are decoded (crop + DCT scaling) and cached. Tile size is kTile samples of the scaled grid.
    static constexpr int kTile = 1024;
    static constexpr int64_t kWholeMaxPx = 16 << 20;
    static constexpr int64_t kStreamMaxPx = 64 << 20;  // largest box-filtered level of a non-DCT image
    static constexpr int64_t kStreamBytes = 1 << 20;  // decoded size above which a reduced decode streams rows
    int denomFor(float need) const;
    bool tiledAt(int denom) const;
    int scaledW(int denom) const { return (w + denom - 1) / denom; }
    int scaledH(int denom) const { return (h + denom - 1) / denom; }
    const ImageLevel* tile(int denom, int tx, int ty, bool decodeIfMissing);
    // Decodes the missing tiles of [tx0..tx1] x [ty0..ty1] with a single cropped decode (one entropy pass).
    void decodeTiles(int denom, int tx0, int ty0, int tx1, int ty1);

private:
    friend class ImageStore;
    size_t evict(const ImageLevel* l);  // drops a level or tile; returns the bytes freed
    struct BoxJob {  // boxLevels: grids, and the level of each
        std::span<const BoxGrid> grids;
        std::span<ImageLevel* const> out;
        size_t rowBytes;  // for BoxSums
    };
    // denom: DCT/JPX scaling, or the box factor of other images; box: reduced to its grids instead, 'out' left as it
    // is (this reads the entry and changes nothing in it)
    bool decodeAt(int denom, ImageLevel& out, int denomY = 0, uint32_t fast = kFastAll, const BoxJob* box = nullptr);
    bool decodeJpeg(const std::vector<uint8_t>& raw, int denom, int cx, int cy, int cw, int ch, ImageLevel& out);
    bool decodeJpegLib(const uint8_t* data, size_t size, int denom, int cx, int cy, int cw, int ch, ImageLevel& out);
    bool decodeJpx(const std::vector<uint8_t>& raw, int denom, const int* area, ImageLevel& out);
    bool decodeRegion(int denom, int cx, int cy, int cw, int ch, ImageLevel& out);  // tiles: JPEG or JPX
    std::vector<uint8_t> raw_;                  // encoded DCT data, kept for tile decoding
    std::unordered_map<uint64_t, std::unique_ptr<ImageLevel>> tiles_;
    void addMips(size_t base);
    Document* doc_ = nullptr;
    const Stream* s_ = nullptr;
    bool jpeg_ = false;
    int colorTransform_ = -1;                   // DCT: /DecodeParms /ColorTransform (-1 absent)
    // DCT or JPX with a /Decode other than the default: each component's 256 codes mapped (8.9.5.2), e.g.
    // [1 0 ...] for inverted CMYK; null: as decoded.
    std::shared_ptr<const DecodeMap> decodeMap_;
    std::unique_ptr<ImageEntry> strict_;        // strictJpx(), made on first use
    const CSInfo* jpegCS_ = nullptr;            // DCT: the dictionary's colour space (null: from the codestream)
    std::vector<int> jpegKey_;                  // DCT: /Mask colour-key ranges on the decoded samples (lo, hi per component)
    ColorStore* color_ = nullptr;
    std::shared_ptr<JpxShare> jpxShare_;        // see JpxShare (null: decoded here)
    bool jpx_ = false;                          // JPXDecode: reduced-resolution decoding like DCT scaling
    bool noMask_ = false;                       // the colour of an image drawn on its mask's grid
    // An image with a mask finer than itself: its colour, scaled up to the mask's grid (w x h).
    std::unique_ptr<ImageEntry> colour_;
    bool decodeUpscaled(int denom, ImageLevel& out);
    bool readInPlace() const;  // whether the samples come a row at a time from the file's own bytes
    std::mutex passMu_;        // held by a pass over samples that do not
    mutable std::mutex mu_;
    std::vector<std::unique_ptr<ImageLevel>> levels_;  // sorted by scale, descending
    std::vector<std::pair<BoxGrid, std::shared_ptr<const ImageLevel>>> boxes_;  // boxLevel's, the latest last
};

class ImageStore {
public:
    ColorStore* color = nullptr;  // colour spaces of the document (a private one is made if unset)
    std::shared_ptr<JpxShare> jpxShare;  // set before the first get(): JPX samples shared with other stores
    // A share for 'sharers' stores.
    static std::shared_ptr<JpxShare> makeJpxShare(int sharers);
    ImageEntry* get(Document& doc, const Stream* s);
    // The images as soft masks see them (decoded through color->forMasks()): this store when that is 'color'.
    ImageStore* forMasks();
    // The images of a page drawn through its own colour store 'c' (made on first use, kept with this store).
    ImageStore* withColor(ColorStore* c);
    size_t bytes() const;
    // Drops the least recently used levels and tiles until the decoded pixels fit in 'budget' bytes; they are
    // decoded again when next needed. Call between frames only: it invalidates levels returned earlier.
    // Returns the bytes kept.
    size_t trim(size_t budget);
private:
    size_t trimOwn(size_t budget);
    mutable std::mutex mu_;
    std::unordered_map<const Stream*, std::unique_ptr<ImageEntry>> images_;
    std::unique_ptr<ColorStore> ownColor_;
    std::unordered_map<const ColorStore*, std::unique_ptr<ImageStore>> others_;  // forMasks(), withColor()
};

// A JPEG file's size and colours, read from its header, for an image XObject that keeps the file as it is
// (DCTDecode): components 1 (grey), 3 (RGB) or 4 (CMYK; 'inverted' when an Adobe marker says it is stored
// inverted, as PDF then needs /Decode [1 0 1 0 1 0 1 0]). False when it is not a JPEG that decodes.
bool jpegInfo(const uint8_t* data, size_t size, int& width, int& height, int& components, bool& inverted);

}  // namespace leyenda
