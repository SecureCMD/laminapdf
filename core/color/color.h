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

namespace lamina {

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
    std::shared_ptr<IccLink> icc;       // ICC: profile -> sRGB
};

extern CSInfo g_gray, g_rgb, g_cmyk, g_pattern;

struct ColorOptions {
    enum class Cmyk : uint8_t { Reference, Naive, Profile };
    Cmyk cmyk = Cmyk::Reference;          // DeviceCMYK conversion
    std::vector<uint8_t> cmykProfile;     // ICC CMYK profile when cmyk == Profile
    bool outputIntent = false;            // DeviceCMYK through the document's CMYK output intent, if any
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

private:
    std::shared_ptr<IccLink> link(const Stream* s, int n);
    void tintOf(const std::pmr::vector<Obj>& v, size_t k, CSInfo& info, int depth);

    Document& doc_;
    ColorOptions opt_;
    std::recursive_mutex mu_;
    std::map<const void*, std::unique_ptr<CSInfo>> cache_;
    std::map<const Stream*, std::shared_ptr<IccLink>> links_;
    std::shared_ptr<CmykGrid> ownCmyk_;
    const CmykGrid* cmyk_ = nullptr;
};

}  // namespace lamina
