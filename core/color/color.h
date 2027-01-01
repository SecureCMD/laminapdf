// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Colour spaces: resolution of PDF colour space objects and conversion to sRGB, shared by the
// content interpreter (paints, shadings) and the image decoders. ICCBased profiles go through Little-CMS;
// DeviceCMYK through a selectable CmykGrid (built-in table, naive formula, an ICC profile, or the
// document's output intent).
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "color/cmyk.h"
#include "function/function.h"
#include "syntax/document.h"

namespace leyenda {

enum class CSKind : uint8_t { Gray, RGB, CMYK, N, Sep, Indexed, Pattern, Lab, ICC };

struct IccLink;  // Little-CMS profile -> sRGB transforms (opaque)

struct CSInfo {
    CSKind kind = CSKind::Gray;
    int comps = 1;
    int baseComps = 3;
    std::string lookup;                 // Indexed: palette bytes
    std::shared_ptr<PdfFunction> tint;  // Separation / DeviceN tint transform
    std::shared_ptr<CSInfo> alt;        // its alternate space; Indexed: base space; Pattern: underlying space
    float wp[3] = {0.9505f, 1.f, 1.089f};      // Lab white point
    float range[4] = {-100, 100, -100, 100};   // Lab a*, b* range
    float labToRgb[9] = {3.2406f, -1.5372f, -0.4986f, -0.9689f, 1.8758f, 0.0415f, 0.0557f, -0.2040f, 1.0570f};  // Lab XYZ -> linear sRGB
    std::shared_ptr<IccLink> icc;       // ICC: profile -> sRGB
    std::vector<std::string> names;     // Separation / DeviceN: colorant names
};

extern CSInfo g_gray, g_rgb, g_cmyk, g_pattern;

struct ColorOptions {
    enum class Cmyk : uint8_t { Reference, Naive, Profile };
    Cmyk cmyk = Cmyk::Reference;          // DeviceCMYK conversion
    std::vector<uint8_t> cmykProfile;     // ICC CMYK profile when cmyk == Profile
    bool outputIntent = false;            // DeviceCMYK through the document's CMYK output intent, if any
    // PDF/X documents (a GTS_PDFX output intent with a CMYK profile): DeviceCMYK through that profile and
    // DeviceGray as black ink, as the output the document was made for shows them.
    bool pdfxIntent = true;
    bool iccBased = true;                 // honour ICCBased profiles (false: treat as device spaces by N)
};

class ColorStore {
public:
    explicit ColorStore(Document& doc, const ColorOptions& opt = {});
    ~ColorStore();

    // Fills 'info' from a colour space object (name or array). Thread-safe.
    void describe(const Obj& def, CSInfo& info, int depth = 0);
    // Cached CSInfo for a colour space object (images): keyed by indirect reference or object identity.
    const CSInfo* resolve(const Obj& def);

    // Components (natural units: 0..1, Indexed index, Lab L*a*b*) -> opaque 0xAABBGGRR. Thread-safe.
    uint32_t toRGBA(const CSInfo* cs, const float* v, int depth = 0) const;
    // n samples of cs->comps floats each -> RGBA (fast paths for device, CMYK grid and ICC spaces).
    void row(const CSInfo* cs, const float* v, int n, uint32_t* out) const;
    // Default image Decode range for component c.
    static void defaultDecode(const CSInfo* cs, int bpc, int c, float& dmin, float& dmax);
    // 8-bit interleaved samples already in device order (JPEG output): RGB(A) rows with 4 bytes per
    // pixel in place, or CMYK. Applies the ICC profile of 'cs' if it has one.
    void applyIccRGBA(const CSInfo* cs, uint32_t* px, size_t n) const;
    const CmykGrid& cmykFor(const CSInfo* cs) const;
    // ICC space whose samples need conversion (false for sRGB profiles).
    static bool needsTransform(const CSInfo* cs);
    const CmykGrid& deviceCmyk() const { return *cmyk_; }
    // DeviceGray painted as black ink through the CMYK conversion (a PDF/X output intent is in effect).
    bool grayAsInk() const { return grayAsInk_; }
    // The store for soft masks: their luminosity is that of the colours as given, so gray stays gray. This
    // store itself when gray is not painted as ink.
    ColorStore& forMasks() { return maskView_ ? *maskView_ : *this; }
    // A store for a page with its own /OutputIntents (ISO 32000-2 14.11.5): that intent's profile and PDF/X
    // handling in place of the document's; colour spaces are shared with this store. Null when the intents give
    // no CMYK profile. It must not outlive this store.
    std::unique_ptr<ColorStore> forIntents(const Obj& outputIntents);
    // Whether 'outputIntents' (an array, resolved or not) holds a GTS_PDFX intent.
    static bool hasPdfX(Document& doc, const Obj& outputIntents);
    const ColorOptions& options() const { return opt_; }

    // ---- separations (overprint simulation)
    // Planes: 0-3 cyan, magenta, yellow, black, then one per spot colorant in 'spots'.
    static constexpr int kMaxPlanes = 36;
    // Ink amounts (0..1) of colour v in cs, out[0..planes): Separation and DeviceN colorants on their own planes
    // (process names, the spots, All on every plane); every other space as process colour (gray as black,
    // RGB with full undercolour removal). Returns the planes the colour paints: bit p for plane p. Process
    // colours paint the four process planes, or with 'opm1' (nonzero overprint mode, DeviceCMYK only) those
    // with ink; None paints none. Colorants that are neither process nor in 'spots' go through the alternate.
    uint64_t inks(const CSInfo* cs, const float* v, const std::vector<std::string>& spots, float* out, bool opm1,
                  int depth = 0) const;
    // A store that converts every colour to the grey of one plane: white without ink, black with full ink.
    // The stores of planes 0-2 give all three of cyan, magenta and yellow, as red, green and blue, so that
    // the blend modes that mix components see them together (the plane's own is the one kept).
    // 'base' is used for what must keep its colour (soft masks); it must outlive the store.
    // With 'blend' (a page blending in a CMYK ICC space, drawn so only for that: no overprint), the inks are that
    // space's, whose profile 'blend' converts at the end: colour in that profile ('blendKey', as profileKey) gives its
    // components as inks, DeviceGray black ink, and any other colour the inks 'blend' turns into its own colour.
    static std::unique_ptr<ColorStore> plane(Document& doc, ColorStore& base,
                                             std::shared_ptr<const std::vector<std::string>> spots, int plane,
                                             std::shared_ptr<const CmykGrid> blend = nullptr, uint64_t blendKey = 0);
    int planeIndex() const { return plane_; }  // -1: an ordinary store
    // The rendering intent (as CmykGrid::fromRGB) of colour turned into inks from here on; for a plane's store,
    // which one interpreter uses at a time.
    void setInkIntent(int intent) { inkIntent_ = intent; }
    ColorStore& plain() { return base_ ? *base_ : *this; }
    const std::vector<std::string>* spots() const { return spots_.get(); }
    // sRGB to the inks that the document's CMYK conversion (a plane's blending space's) turns back into it.
    void rgbToCmyk(float r, float g, float b, float* cmyk) const;
    // A CMYK ICC space's grid, and a key of its profile's bytes: null and 0 for any other space.
    static std::shared_ptr<const CmykGrid> profileGrid(const CSInfo* cs);
    static uint64_t profileKey(const CSInfo* cs);

private:
    ColorStore(Document& doc, const ColorOptions& opt, ColorStore* base);
    // DeviceCMYK through the CMYK profile of the first intent of 'ois' that has one (only GTS_PDFX intents when
    // 'pdfxOnly'); gray as ink then. Returns whether a profile was taken.
    bool takeIntent(const Obj& ois, bool pdfxOnly);
    void makeMaskView();
    uint32_t planeGray(const CSInfo* cs, const float* v) const;
    // A plane's blending space (see plane): whether cs gives its inks as they are, and the grid that turns the inks
    // of 'src' (kept alive by 'keep', if it is not the base's) into this plane's grey through that space.
    bool inBlendSpace(const CSInfo* cs) const;
    const CmykGrid& throughBlend(const CmykGrid* src, std::shared_ptr<const CmykGrid> keep) const;
    const CmykGrid& inkGrid() const;  // the grid whose inks colours are turned into
    // The intent colours are turned into inks with: a blending space's profile is read back as ICC spaces are read
    // (perceptually), so that a colour it holds comes back as it was.
    int inkIntentNow() const { return blend_ ? 0 : inkIntent_; }
    std::shared_ptr<IccLink> link(const Stream* s, int n);
    void tintOf(const std::pmr::vector<Obj>& v, size_t k, CSInfo& info, int depth);

    Document& doc_;
    ColorOptions opt_;
    std::recursive_mutex mu_;
    std::map<const void*, std::unique_ptr<CSInfo>> cache_;
    std::map<const Stream*, std::shared_ptr<IccLink>> links_;
    std::map<std::string, std::shared_ptr<IccLink>> calLinks_;  // CalRGB / CalGray, by their numbers
    std::shared_ptr<CmykGrid> ownCmyk_;
    const CmykGrid* cmyk_ = nullptr;
    int plane_ = -1;
    int inkIntent_ = 0;
    ColorStore* base_ = nullptr;
    std::shared_ptr<const std::vector<std::string>> spots_;
    std::shared_ptr<CmykGrid> planeGrid_;  // DeviceCMYK -> this plane's grey
    std::shared_ptr<const CmykGrid> blend_;  // the blending space's profile (see plane), or null
    uint64_t blendKey_ = 0;
    mutable std::mutex throughMu_;
    mutable std::map<std::pair<const CmykGrid*, int>, std::shared_ptr<CmykGrid>> through_;  // by source and intent
    bool grayAsInk_ = false;
    std::unique_ptr<ColorStore> maskView_;  // gray as gray, for soft masks (when grayAsInk_)
};

namespace color_detail {
// The CMYK grid nodes (CmykGrid::kBytes) of a CMYK output profile, as an output intent gets them: on several
// threads (parallel), or through lcms's own optimised transform. False if 'icc' is not a usable CMYK profile.
bool cmykProfileNodes(const uint8_t* icc, size_t len, uint8_t* nodes, bool parallel);
// The same nodes' K axis only (C = M = Y = 0): 17 nodes, 51 bytes.
bool cmykProfileKeyNodes(const uint8_t* icc, size_t len, uint8_t* key);
}  // namespace color_detail

}  // namespace leyenda
