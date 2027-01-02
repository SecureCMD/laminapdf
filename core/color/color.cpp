// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "color/color.h"
#include "cpu/thread_limit.h"

#include <lcms2.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "cpu/fork_join.h"
#include "syntax/lexer.h"

namespace leyenda {

// XYZ under a Lab space's white point -> linear sRGB: Bradford adaptation to D65, then the sRGB matrix. The
// space's white (L 100, a 0, b 0) comes out white.
static void labMatrix(CSInfo& cs) {
    static const double B[9] = {0.8951, 0.2664, -0.1614, -0.7502, 1.7135, 0.0367, 0.0389, -0.0685, 1.0296};
    static const double Bi[9] = {0.9869929, -0.1470543, 0.1599627, 0.4323053, 0.5183603, 0.0492912,
                                 -0.0085287, 0.0400428, 0.9684867};
    static const double S[9] = {3.2406, -1.5372, -0.4986, -0.9689, 1.8758, 0.0415, 0.0557, -0.2040, 1.0570};
    static const double d65[3] = {0.95047, 1.0, 1.08883};
    if (!(cs.wp[0] > 0 && cs.wp[1] > 0 && cs.wp[2] > 0)) return;
    double src[3], dst[3];
    for (int i = 0; i < 3; ++i) {
        src[i] = B[3 * i] * cs.wp[0] + B[3 * i + 1] * cs.wp[1] + B[3 * i + 2] * cs.wp[2];
        dst[i] = B[3 * i] * d65[0] + B[3 * i + 1] * d65[1] + B[3 * i + 2] * d65[2];
        if (!(std::fabs(src[i]) > 1e-9)) return;
    }
    double A[9], M[9];  // A = Bi * diag(dst / src) * B; M = S * A
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            double v = 0;
            for (int k = 0; k < 3; ++k) v += Bi[3 * i + k] * (dst[k] / src[k]) * B[3 * k + j];
            A[3 * i + j] = v;
        }
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            double v = 0;
            for (int k = 0; k < 3; ++k) v += S[3 * i + k] * A[3 * k + j];
            M[3 * i + j] = v;
        }
    for (int i = 0; i < 9; ++i) cs.labToRgb[i] = float(M[i]);
}

namespace {
CSInfo deviceSpace(CSKind kind, int comps) {
    CSInfo i;
    i.kind = kind;
    i.comps = comps;
    i.baseComps = comps;
    return i;
}
}  // namespace

CSInfo g_gray = deviceSpace(CSKind::Gray, 1), g_rgb = deviceSpace(CSKind::RGB, 3), g_cmyk = deviceSpace(CSKind::CMYK, 4),
       g_pattern = deviceSpace(CSKind::Pattern, 0);

namespace {

inline uint32_t pack(double r, double g, double b) {
    auto c = [](double v) { return uint32_t(std::clamp(v == v ? v : 0.0, 0.0, 1.0) * 255.0 + 0.5); };
    return c(r) | c(g) << 8 | c(b) << 16 | 0xff000000u;
}

bool nums(Document& doc, const Obj* o, double* out, int n) {
    if (!o) return false;
    Obj a = doc.resolve(*o);
    if (a.t != ObjType::Arr || int(a.a->v.size()) < n) return false;
    for (int i = 0; i < n; ++i) {
        Obj e = doc.resolve(a.a->v[size_t(i)]);
        if (!e.isNum()) return false;
        out[i] = e.num();
    }
    return true;
}

// Rendering intent for ICCBased -> sRGB: perceptual, which is what most CMYK profiles are tuned for.
// 1 would select relative colorimetric with black point compensation.
constexpr int iccIntent() { return 0; }

}  // namespace

struct IccLink {
    int comps = 0;
    bool identity = false;               // sRGB profile: no conversion
    cmsHTRANSFORM t16 = nullptr;         // TYPE_{GRAY,RGB,CMYK}_16 -> TYPE_RGB_8
    std::shared_ptr<CmykGrid> grid;      // CMYK profiles: 17^4 grid built from the profile
    uint64_t key = 0;                    // FNV-1a of the profile's bytes (the same profile in another stream)
    ~IccLink() {
        if (t16) cmsDeleteTransform(t16);
        if (t8_) cmsDeleteTransform(t8_);
        if (prof8_) cmsCloseProfile(prof8_);
    }
    // RGB profiles: TYPE_RGBA_8 -> TYPE_RGBA_8 (decoded image rows, in place), made on first use: most RGB spaces
    // only colour paths and text. Null when it cannot be made.
    cmsHTRANSFORM t8() {
        std::call_once(once8_, [this] {
            if (!prof8_) return;
            cmsHPROFILE srgb = cmsCreate_sRGBProfile();
            t8_ = cmsCreateTransform(prof8_, TYPE_RGBA_8, srgb, TYPE_RGBA_8, cmsUInt32Number(intent8_), flags8_);
            cmsCloseProfile(srgb);
            cmsCloseProfile(prof8_);
            prof8_ = nullptr;
        });
        return t8_;
    }

private:
    cmsHTRANSFORM t8_ = nullptr;
    cmsHPROFILE prof8_ = nullptr;  // kept for t8 until it is made
    int intent8_ = 0;
    cmsUInt32Number flags8_ = 0;
    std::once_flag once8_;

public:

    // 'inverse': a CMYK profile's grid also gets its inverse from the profile (sRGB to its inks, by intent), when
    // the profile can be converted to (one without tables to its inks keeps the grid's own inverse).
    static std::shared_ptr<IccLink> create(const uint8_t* data, size_t len, int n, bool inverse = false) {
        cmsHPROFILE p = cmsOpenProfileFromMem(data, cmsUInt32Number(len));
        if (!p) return nullptr;
        inverse = inverse && cmsIsIntentSupported(p, INTENT_PERCEPTUAL, LCMS_USED_AS_OUTPUT) &&
                  cmsIsIntentSupported(p, INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_OUTPUT);
        auto L = fromProfile(p, n);
        if (inverse && L && L->grid) L->grid->setInverse(inverseFrom(std::make_shared<std::vector<uint8_t>>(data, data + len)));
        return L;
    }

    // A CMYK profile's grid, with its inverse, made on first use (the conversion costs tens of milliseconds, and
    // many documents carry an output intent they never use): null when the data is not a CMYK profile. The same
    // grid as create(data, len, 4, true) gives, or the built-in table's should the profile then fail to convert.
    static std::shared_ptr<CmykGrid> deferredCmyk(const uint8_t* data, size_t len) {
        cmsHPROFILE p = cmsOpenProfileFromMem(data, cmsUInt32Number(len));
        if (!p) return nullptr;
        const bool cmyk = cmsGetColorSpace(p) == cmsSigCmykData;
        // One without tables to its inks (only CMYK to the connection space) keeps the grid's own inverse.
        const bool inverse = cmsIsIntentSupported(p, INTENT_PERCEPTUAL, LCMS_USED_AS_OUTPUT) &&
                             cmsIsIntentSupported(p, INTENT_RELATIVE_COLORIMETRIC, LCMS_USED_AS_OUTPUT);
        cmsCloseProfile(p);
        if (!cmyk) return nullptr;
        auto bytes = std::make_shared<std::vector<uint8_t>>(data, data + len);
        auto g = CmykGrid::deferred(
            [bytes](uint8_t* nodes) {
                return color_detail::cmykProfileNodes(bytes->data(), bytes->size(), nodes, true) ||
                       color_detail::cmykProfileNodes(bytes->data(), bytes->size(), nodes, false);
            },
            [bytes](uint8_t* keyNodes) {  // gray drawn as ink needs only these
                return color_detail::cmykProfileKeyNodes(bytes->data(), bytes->size(), keyNodes);
            });
        if (inverse) g->setInverse(inverseFrom(bytes));
        return g;
    }

    static std::function<void(int, const uint16_t*, uint16_t*, size_t)> inverseFrom(std::shared_ptr<std::vector<uint8_t>> bytes) {
        return [bytes](int intent, const uint16_t* in, uint16_t* out, size_t n2) {
            cmsHPROFILE q = cmsOpenProfileFromMem(bytes->data(), cmsUInt32Number(bytes->size()));
            cmsHPROFILE s = cmsCreate_sRGBProfile();
            cmsHTRANSFORM t = q && s ? cmsCreateTransform(s, TYPE_RGB_16, q, TYPE_CMYK_16, cmsUInt32Number(intent),
                                                          cmsFLAGS_NOCACHE)
                                     : nullptr;
            if (t) {
                cmsDoTransform(t, in, out, cmsUInt32Number(n2));
                cmsDeleteTransform(t);
            } else {  // not in the profile: no ink
                std::fill(out, out + 4 * n2, uint16_t(0));
            }
            if (s) cmsCloseProfile(s);
            if (q) cmsCloseProfile(q);
        };
    }

    // The grid nodes of cmykTransform(p), the same bytes, computed on several threads. lcms makes that transform
    // by sampling the profile's whole pipeline at the 17^4 nodes of a CLUT on one thread (tens of milliseconds).
    // Here the samples come from the same pipeline without that step (cmsFLAGS_NOOPTIMIZE keeps the rest of
    // the optimisation), in parallel; the white node is fixed as lcms fixes it; and each grid node is
    // interpolated in that CLUT and rounded to 8 bits as the optimised transform does. False if any step fails.
    // 'key': only the 17 nodes of the K axis (C = M = Y = 0) into nodes[0..50], the same bytes: at those inputs
    // the CLUT's other nodes weigh exactly 0, so the CLUT holds only the K axis's samples.
    static bool cmykNodes(cmsHPROFILE p, uint8_t* nodes, bool key = false) {
        static_assert(CmykGrid::kN == 17, "the grid's nodes are those of lcms's CMYK CLUT (17 per channel)");
        const int intent = iccIntent() == 1 ? INTENT_RELATIVE_COLORIMETRIC : INTENT_PERCEPTUAL;
        const cmsUInt32Number flags = cmsFLAGS_NOCACHE | cmsFLAGS_NOOPTIMIZE |
                                      (iccIntent() == 1 ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0);
        cmsHPROFILE srgb = cmsCreate_sRGBProfile();
        cmsHTRANSFORM t = srgb ? cmsCreateTransform(p, TYPE_CMYK_16, srgb, TYPE_RGB_16, cmsUInt32Number(intent), flags) : nullptr;
        if (srgb) cmsCloseProfile(srgb);
        if (!t) return false;
        const size_t all = CmykGrid::kBytes / 3, n = key ? size_t(CmykGrid::kN) : all;
        std::vector<uint16_t> in(all * 4), table(all * 3);
        CmykGrid::nodeInputs(in.data());  // K fastest: the first 17 nodes are the K axis
        const unsigned threads = key ? 1u : unsigned(ThreadLimit::threads(8));
        auto inParallel = [&](auto&& fn) {
            const size_t step = (n + threads - 1) / threads;
            forkJoin(int(threads), [&](int i) {
                if (size_t(i) * step < n) fn(size_t(i) * step, std::min(n, size_t(i + 1) * step));
            });
        };
        inParallel([&](size_t a, size_t b) { cmsDoTransform(t, &in[a * 4], &table[a * 3], cmsUInt32Number(b - a)); });
        cmsDeleteTransform(t);
        // lcms's white fix: no ink must give white, unless the profile is far from it (any channel 0xf000 off).
        bool equal = true, far = false;
        for (int i = 0; i < 3 && equal && !far; ++i) {
            if (std::abs(int(table[i]) - 0xffff) > 0xf000) far = true;
            else if (table[i] != 0xffff) equal = false;
        }
        if (!equal) std::fill(table.begin(), table.begin() + 3, uint16_t(0xffff));
        cmsStage* clut = cmsStageAllocCLut16bit(nullptr, 17, 4, 3, table.data());
        cmsPipeline* lut = clut ? cmsPipelineAlloc(nullptr, 4, 3) : nullptr;
        if (!lut || !cmsPipelineInsertStage(lut, cmsAT_END, clut)) {
            if (lut) cmsPipelineFree(lut);
            else if (clut) cmsStageFree(clut);
            return false;
        }
        inParallel([&](size_t a, size_t b) {
            uint16_t o[3];
            for (size_t i = a; i < b; ++i) {
                cmsPipelineEval16(&in[i * 4], o, lut);
                for (int c = 0; c < 3; ++c) nodes[i * 3 + c] = uint8_t(((uint32_t(o[c]) * 65281u + 8388608u) >> 24) & 0xffu);
            }
        });
        cmsPipelineFree(lut);
        return true;
    }

    // CMYK (16-bit) -> sRGB (8-bit), as fromProfile makes it for a CMYK profile.
    static cmsHTRANSFORM cmykTransform(cmsHPROFILE p) {
        cmsHPROFILE srgb = cmsCreate_sRGBProfile();
        const int intent = iccIntent() == 1 ? INTENT_RELATIVE_COLORIMETRIC : INTENT_PERCEPTUAL;
        cmsUInt32Number flags = cmsFLAGS_NOCACHE | (iccIntent() == 1 ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0);
        cmsHTRANSFORM t = cmsCreateTransform(p, TYPE_CMYK_16, srgb, TYPE_RGB_8, cmsUInt32Number(intent), flags);
        cmsCloseProfile(srgb);
        return t;
    }

    // Takes ownership of 'p' (null: none).
    static std::shared_ptr<IccLink> fromProfile(cmsHPROFILE p, int n) {
        if (!p) return nullptr;
        // Read as an integer: a hostile profile's signature can lie outside the enumeration.
        const uint32_t sig = uint32_t(cmsGetColorSpace(p));
        int pc = sig == uint32_t(cmsSigGrayData) ? 1 : sig == uint32_t(cmsSigRgbData) ? 3 : sig == uint32_t(cmsSigCmykData) ? 4 : 0;
        if (pc == 0 || (n > 0 && pc != n)) { cmsCloseProfile(p); return nullptr; }
        auto L = std::make_shared<IccLink>();
        L->comps = pc;
        if (pc == 3) {
            char desc[256] = {0};
            cmsGetProfileInfoASCII(p, cmsInfoDescription, "en", "US", desc, sizeof desc);
            // "sRGB" as a word ("sRGB IEC61966-2.1", "... colour space - sRGB"), not e-sRGB or the like, in a
            // matrix/curves profile.
            for (const char* q = desc; (q = strstr(q, "sRGB")) != nullptr; q += 4)
                if (q == desc || q[-1] == ' ' || q[-1] == '(') L->identity = true;
            L->identity = L->identity && cmsIsMatrixShaper(p);
        }
        if (!L->identity) {
            cmsHPROFILE srgb = cmsCreate_sRGBProfile();
            const int intent = iccIntent() == 1 ? INTENT_RELATIVE_COLORIMETRIC : INTENT_PERCEPTUAL;
            cmsUInt32Number flags = cmsFLAGS_NOCACHE | (iccIntent() == 1 ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0);
            cmsUInt32Number in16 = pc == 1 ? TYPE_GRAY_16 : pc == 3 ? TYPE_RGB_16 : TYPE_CMYK_16;
            if (pc == 4) {  // only its grid is used: the same nodes as from the transform, on several threads
                std::vector<uint8_t> nodes(CmykGrid::kBytes);
                if (cmykNodes(p, nodes.data())) {
                    L->grid = std::make_shared<CmykGrid>(std::move(nodes));
                    cmsCloseProfile(srgb);
                    cmsCloseProfile(p);
                    return L;
                }
            }
            L->t16 = cmsCreateTransform(p, in16, srgb, TYPE_RGB_8, cmsUInt32Number(intent), flags);
            cmsCloseProfile(srgb);
            if (!L->t16) { cmsCloseProfile(p); return nullptr; }
            if (pc == 3) {  // t8 made from it on first use
                L->prof8_ = p;
                L->intent8_ = intent;
                L->flags8_ = flags;
                return L;
            }
            if (pc == 4) {
                cmsHTRANSFORM t = L->t16;
                L->grid = CmykGrid::fromBatch([t](const uint16_t* in, uint8_t* out, size_t n2) {
                    cmsDoTransform(t, in, out, cmsUInt32Number(n2));
                });
            }
        }
        cmsCloseProfile(p);
        return L;
    }
};

bool color_detail::cmykProfileNodes(const uint8_t* icc, size_t len, uint8_t* nodes, bool parallel) {
    cmsHPROFILE q = cmsOpenProfileFromMem(icc, cmsUInt32Number(len));
    if (!q) return false;
    bool ok = cmsGetColorSpace(q) == cmsSigCmykData;
    if (ok && parallel) {
        ok = IccLink::cmykNodes(q, nodes);
    } else if (ok) {
        cmsHTRANSFORM t = IccLink::cmykTransform(q);
        ok = t != nullptr;
        if (t) {
            CmykGrid::fillBatch([t](const uint16_t* in, uint8_t* out, size_t n2) { cmsDoTransform(t, in, out, cmsUInt32Number(n2)); }, nodes);
            cmsDeleteTransform(t);
        }
    }
    cmsCloseProfile(q);
    return ok;
}

bool color_detail::cmykProfileKeyNodes(const uint8_t* icc, size_t len, uint8_t* key) {
    cmsHPROFILE q = cmsOpenProfileFromMem(icc, cmsUInt32Number(len));
    if (!q) return false;
    const bool ok = cmsGetColorSpace(q) == cmsSigCmykData && IccLink::cmykNodes(q, key, true);
    cmsCloseProfile(q);
    return ok;
}

ColorStore::ColorStore(Document& doc, const ColorOptions& opt) : doc_(doc), opt_(opt) {
    cmyk_ = &CmykGrid::reference();
    if (opt_.cmyk == ColorOptions::Cmyk::Naive) {
        ownCmyk_ = CmykGrid::naive();
    } else if (opt_.cmyk == ColorOptions::Cmyk::Profile && !opt_.cmykProfile.empty()) {
        if (auto L = IccLink::create(opt_.cmykProfile.data(), opt_.cmykProfile.size(), 4)) ownCmyk_ = L->grid;
    }
    if (ownCmyk_) cmyk_ = ownCmyk_.get();
    if (opt_.outputIntent || opt_.pdfxIntent) {  // /OutputIntents [<< /S /GTS_PDFX /DestOutputProfile stream >>]
        const Dict* root = doc_.catalog();
        const Obj* ois = root ? root->get("OutputIntents") : nullptr;
        if (ois) takeIntent(*ois, !opt_.outputIntent);
    }
    makeMaskView();
}

ColorStore::ColorStore(Document& doc, const ColorOptions& opt, ColorStore* base) : doc_(doc), opt_(opt), base_(base) {
    cmyk_ = base->cmyk_;
}

bool ColorStore::takeIntent(const Obj& ois0, bool pdfxOnly) {
    const Obj ois = doc_.resolve(ois0);
    if (ois.t != ObjType::Arr) return false;
    for (size_t i = 0; i < ois.a->v.size() && i < 64; ++i) {
        const Dict* oi = doc_.dictOf(ois.a->v[i]);
        if (!oi) continue;
        if (pdfxOnly) {
            const Obj* sub = oi->get("S");
            if (!sub || !doc_.resolve(*sub).isName("GTS_PDFX")) continue;
        }
        Obj ps = oi->get("DestOutputProfile") ? doc_.resolve(*oi->get("DestOutputProfile")) : Obj();
        if (ps.t != ObjType::Strm) continue;
        std::vector<uint8_t> b;
        if (!doc_.decode(ps.s, b)) continue;
        if (auto g = IccLink::deferredCmyk(b.data(), b.size())) {
            ownCmyk_ = std::move(g);
            cmyk_ = ownCmyk_.get();
            grayAsInk_ = true;
            return true;
        }
    }
    return false;
}

void ColorStore::makeMaskView() {
    if (!grayAsInk_ || plane_ >= 0) return;
    maskView_.reset(new ColorStore(doc_, opt_, base_ ? base_ : this));
    maskView_->cmyk_ = cmyk_;
}

std::unique_ptr<ColorStore> ColorStore::forIntents(const Obj& outputIntents) {
    ColorStore& root = base_ ? *base_ : *this;
    std::unique_ptr<ColorStore> s(new ColorStore(doc_, opt_, &root));
    if (!s->takeIntent(outputIntents, false)) return nullptr;
    // a page intent that is not PDF/X sets the CMYK profile only
    if (!hasPdfX(doc_, outputIntents)) s->grayAsInk_ = false;
    s->makeMaskView();
    return s;
}

bool ColorStore::hasPdfX(Document& doc, const Obj& ois0) {
    const Obj a = doc.resolve(ois0);
    if (a.t != ObjType::Arr) return false;
    for (size_t i = 0; i < a.a->v.size() && i < 64; ++i)
        if (const Dict* d = doc.dictOf(a.a->v[i]))
            if (const Obj* sub = d->get("S"))
                if (doc.resolve(*sub).isName("GTS_PDFX")) return true;
    return false;
}

ColorStore::~ColorStore() = default;

std::shared_ptr<IccLink> ColorStore::link(const Stream* s, int n) {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    auto it = links_.find(s);
    if (it != links_.end()) return it->second;
    std::vector<uint8_t> b;
    std::shared_ptr<IccLink> L;
    // a CMYK one with its inverse, for the colours a page blending in it turns into its inks
    if (doc_.decode(s, b) && b.size() >= 128) L = IccLink::create(b.data(), b.size(), n, n == 4);
    if (L) {
        L->key = 1469598103934665603ull;
        for (uint8_t c : b) L->key = (L->key ^ c) * 1099511628211ull;
    }
    links_.emplace(s, L);
    return L;
}

const CSInfo* ColorStore::resolve(const Obj& def) {
    if (base_) return base_->resolve(def);
    std::lock_guard<std::recursive_mutex> lk(mu_);
    const void* key = def.t == ObjType::Ref ? reinterpret_cast<const void*>(uintptr_t(def.ref.num) << 1 | 1)
                    : def.t == ObjType::Arr ? static_cast<const void*>(def.a)
                    : def.t == ObjType::Name ? static_cast<const void*>(def.sv.p) : nullptr;
    if (key) {
        auto it = cache_.find(key);
        if (it != cache_.end()) return it->second.get();
    }
    auto info = std::make_unique<CSInfo>();
    describe(doc_.resolve(def), *info, 0);
    const CSInfo* r = info.get();
    if (key) cache_.emplace(key, std::move(info));
    else cache_.emplace(r, std::move(info));
    return r;
}

// The link of a CalRGB (rgb) or CalGray space from its white point w, gammas g (CalGray: g[0]) and matrix m
// (CalRGB), 8.6.5.2-3; null when they make no profile.
static std::shared_ptr<IccLink> calLink(bool rgb, const cmsCIExyY& w, const double* g, const double* m) {
    cmsHPROFILE p = nullptr;
    if (rgb) {
        cmsCIExyYTRIPLE prim;
        cmsCIExyY* pr[3] = {&prim.Red, &prim.Green, &prim.Blue};
        for (int i = 0; i < 3; ++i) {
            double X = m[3 * i], Y = m[3 * i + 1], Z = m[3 * i + 2], sum = X + Y + Z;
            if (!(sum > 0)) return nullptr;
            *pr[i] = cmsCIExyY{X / sum, Y / sum, Y};
        }
        cmsToneCurve* tc[3];
        for (int i = 0; i < 3; ++i) tc[i] = cmsBuildGamma(nullptr, g[i] > 0 ? g[i] : 1.0);
        p = cmsCreateRGBProfile(&w, &prim, tc);
        for (auto* t : tc) cmsFreeToneCurve(t);
    } else {
        cmsToneCurve* t = cmsBuildGamma(nullptr, g[0] > 0 ? g[0] : 1.0);
        p = cmsCreateGrayProfile(&w, t);
        cmsFreeToneCurve(t);
    }
    if (!p) return nullptr;
    return IccLink::fromProfile(p, rgb ? 3 : 1);
}

void ColorStore::describe(const Obj& def0, CSInfo& info, int depth) {
    if (base_) return base_->describe(def0, info, depth);
    if (depth > 4) return;
    Obj def = doc_.resolve(def0);
    if (def.t == ObjType::Name) {
        std::string_view n = def.str();
        if (n == "DeviceRGB" || n == "CalRGB" || n == "RGB") info = g_rgb;
        else if (n == "DeviceCMYK" || n == "CMYK") info = g_cmyk;
        else if (n == "Pattern") info = g_pattern;
        else info = g_gray;
        return;
    }
    if (def.t != ObjType::Arr || def.a->v.empty()) return;
    std::string_view fam = doc_.resolve(def.a->v[0]).str();
    auto& v = def.a->v;
    if (fam == "ICCBased" && v.size() > 1) {
        Obj so = doc_.resolve(v[1]);
        const Dict* sd = so.t == ObjType::Strm ? so.s->dict : nullptr;
        int n = sd && sd->get("N") ? int(doc_.resolve(*sd->get("N")).num()) : 3;
        if (n != 1 && n != 3 && n != 4) n = 3;
        std::shared_ptr<IccLink> L = opt_.iccBased && so.t == ObjType::Strm ? link(so.s, n) : nullptr;
        if (L) {
            info = CSInfo{};
            info.kind = CSKind::ICC;
            info.comps = n;
            info.icc = std::move(L);
            return;
        }
        if (sd && sd->get("Alternate")) {
            describe(*sd->get("Alternate"), info, depth + 1);
            if (info.comps == n) return;
        }
        info = n == 1 ? g_gray : n == 4 ? g_cmyk : g_rgb;
    } else if (fam == "CalRGB" || fam == "CalGray") {
        // CIE-based ABC / A (8.6.5.2-3): a matrix/TRC profile built from the dictionary.
        const bool rgb = fam == "CalRGB";
        info = rgb ? g_rgb : g_gray;
        const Dict* cd = v.size() > 1 ? doc_.dictOf(v[1]) : nullptr;
        double wp[3];
        if (!opt_.iccBased || !cd || !nums(doc_, cd->get("WhitePoint"), wp, 3) || !(wp[1] > 0)) return;
        cmsCIExyY w{wp[0] / (wp[0] + wp[1] + wp[2]), wp[1] / (wp[0] + wp[1] + wp[2]), 1.0};
        // The profile depends on these numbers only: a link made once for each set of them (documents repeat
        // the same direct array in every form's resources, which the cache by object misses).
        double g[3] = {1, 1, 1}, m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        if (rgb) {
            nums(doc_, cd->get("Gamma"), g, 3);
            nums(doc_, cd->get("Matrix"), m, 9);
        } else if (const Obj* go = cd->get("Gamma")) {
            g[0] = doc_.resolve(*go).num(1);
        }
        std::string key(1, rgb ? 'r' : 'g');
        for (const double* q : {wp, g, m}) key.append(reinterpret_cast<const char*>(q), 3 * sizeof(double));
        key.append(reinterpret_cast<const char*>(m + 3), 6 * sizeof(double));
        std::lock_guard<std::recursive_mutex> lk(mu_);
        auto [slot, fresh] = calLinks_.try_emplace(std::move(key));
        if (fresh) slot->second = calLink(rgb, w, g, m);
        if (slot->second) {
            info = CSInfo{};
            info.kind = CSKind::ICC;
            info.comps = rgb ? 3 : 1;
            info.icc = slot->second;
        }
    } else if (fam == "Lab") {
        info = CSInfo{};
        info.kind = CSKind::Lab;
        info.comps = 3;
        if (const Dict* ld = v.size() > 1 ? doc_.dictOf(v[1]) : nullptr) {
            double w[3], r[4];
            if (nums(doc_, ld->get("WhitePoint"), w, 3)) for (int i = 0; i < 3; ++i) info.wp[i] = float(w[i]);
            if (nums(doc_, ld->get("Range"), r, 4)) for (int i = 0; i < 4; ++i) info.range[i] = float(r[i]);
        }
        labMatrix(info);
    } else if (fam == "Separation") {
        info = CSInfo{};
        info.kind = CSKind::Sep;
        info.comps = 1;
        if (v.size() > 1) info.names.emplace_back(doc_.resolve(v[1]).str());
        tintOf(v, 2, info, depth);
    } else if ((fam == "DeviceN" || fam == "NChannel") && v.size() > 1) {
        Obj names = doc_.resolve(v[1]);
        info = CSInfo{};
        info.kind = CSKind::N;
        info.comps = names.t == ObjType::Arr ? std::clamp(int(names.a->v.size()), 1, 32) : 1;
        if (names.t == ObjType::Arr)
            for (size_t i = 0; i < size_t(info.comps) && i < names.a->v.size(); ++i)
                info.names.emplace_back(doc_.resolve(names.a->v[i]).str());
        tintOf(v, 2, info, depth);
    } else if ((fam == "Indexed" || fam == "I") && v.size() > 3) {
        auto base = std::make_shared<CSInfo>();
        describe(v[1], *base, depth + 1);
        info = CSInfo{};
        info.kind = CSKind::Indexed;
        info.comps = 1;
        info.baseComps = base->comps;
        info.alt = std::move(base);
        Obj lk = doc_.resolve(v[3]);
        if (lk.t == ObjType::Str) decodeLiteral(lk.str(), info.lookup);
        else if (lk.t == ObjType::HexStr) decodeHex(lk.str(), info.lookup);
        else if (lk.t == ObjType::Strm) {
            std::vector<uint8_t> b;
            doc_.decode(lk.s, b);
            info.lookup.assign(b.begin(), b.end());
        }
    } else if (fam == "Pattern") {
        info = g_pattern;
        if (v.size() > 1) {  // uncoloured patterns: components in the underlying space
            auto base = std::make_shared<CSInfo>();
            describe(v[1], *base, depth + 1);
            if (base->kind != CSKind::Pattern) { info.alt = std::move(base); info.comps = info.alt->comps; }
        }
    } else if (fam == "DeviceRGB" || fam == "DeviceCMYK" || fam == "DeviceGray") {
        describe(v[0], info, depth + 1);
    }
}

// Separation/DeviceN: alternate space (v[k]) and tint transform (v[k+1]).
void ColorStore::tintOf(const std::pmr::vector<Obj>& v, size_t k, CSInfo& info, int depth) {
    if (v.size() <= k + 1) return;
    auto alt = std::make_shared<CSInfo>();
    describe(v[k], *alt, depth + 1);
    auto fn = PdfFunction::parse(doc_, v[k + 1]);
    if (!fn || fn->nIn != info.comps) return;
    // An alternate that is no colour space (the colorant's name again): the device space of the function's outputs.
    if (const Obj a = doc_.resolve(v[k]); a.t == ObjType::Name) {
        const std::string_view n = a.str();
        const bool known = n == "DeviceRGB" || n == "DeviceCMYK" || n == "DeviceGray" || n == "CalRGB" ||
                           n == "CalGray" || n == "RGB" || n == "CMYK" || n == "G";
        if (!known) *alt = fn->nOut >= 4 ? g_cmyk : fn->nOut == 3 ? g_rgb : g_gray;
    }
    if (fn->nOut < alt->comps) return;
    info.tint = std::move(fn);
    info.alt = std::move(alt);
}

bool ColorStore::needsTransform(const CSInfo* cs) {
    return cs && cs->kind == CSKind::ICC && cs->icc && !cs->icc->identity;
}

std::shared_ptr<const CmykGrid> ColorStore::profileGrid(const CSInfo* cs) {
    return cs && cs->kind == CSKind::ICC && cs->comps == 4 && cs->icc ? cs->icc->grid : nullptr;
}

uint64_t ColorStore::profileKey(const CSInfo* cs) { return profileGrid(cs) ? cs->icc->key : 0; }

bool ColorStore::inBlendSpace(const CSInfo* cs) const { return !blend_ || (blendKey_ && profileKey(cs) == blendKey_); }

const CmykGrid& ColorStore::inkGrid() const { return blend_ ? *blend_ : *(base_ ? base_ : this)->cmyk_; }

const CmykGrid& ColorStore::throughBlend(const CmykGrid* src, std::shared_ptr<const CmykGrid> keep) const {
    std::lock_guard<std::mutex> lk(throughMu_);
    auto& g = through_[{src, inkIntentNow()}];
    if (!g) {
        const int p = plane_, intent = inkIntentNow();
        std::shared_ptr<const CmykGrid> blend = blend_;
        g = CmykGrid::fromFunction([src, keep, blend, p, intent](const float* cmyk, uint8_t* rgb) {
            const uint32_t c = src->toRGBAf(cmyk[0], cmyk[1], cmyk[2], cmyk[3]);
            auto grey = [&](int ink) { return uint8_t(ink < 4 ? 255 - blend->inkFromRGB(c, ink, intent) : 255); };
            if (p < 3) {
                for (int i = 0; i < 3; ++i) rgb[i] = grey(i);
            } else {
                rgb[0] = rgb[1] = rgb[2] = grey(p);
            }
        });
    }
    return *g;
}

const CmykGrid& ColorStore::cmykFor(const CSInfo* cs) const {
    if (plane_ >= 0) {
        if (inBlendSpace(cs)) return *planeGrid_;
        // CMYK samples of another profile, or device ones: their colour, in the blending space's inks
        std::shared_ptr<const CmykGrid> own = profileGrid(cs);
        return own ? throughBlend(own.get(), own) : throughBlend(base_->cmyk_, nullptr);
    }
    if (cs && cs->icc && cs->icc->grid) return *cs->icc->grid;
    return *cmyk_;
}

uint32_t ColorStore::toRGBA(const CSInfo* cs, const float* v, int depth) const {
    if (plane_ >= 0 && depth == 0) return planeGray(cs, v);
    if (!cs || depth > 4) return pack(0, 0, 0);
    auto cl = [](float x) { return std::clamp(double(x), 0.0, 1.0); };
    switch (cs->kind) {
        case CSKind::Gray:
            if (grayAsInk_) return cmyk_->toRGBAf(0, 0, 0, float(1 - cl(v[0])));
            return pack(cl(v[0]), cl(v[0]), cl(v[0]));
        case CSKind::RGB: return pack(cl(v[0]), cl(v[1]), cl(v[2]));
        case CSKind::CMYK: return cmyk_->toRGBAf(v[0], v[1], v[2], v[3]);
        case CSKind::ICC: {
            const IccLink& L = *cs->icc;
            if (L.grid) return L.grid->toRGBAf(v[0], v[1], v[2], v[3]);
            if (L.identity || !L.t16) {
                if (L.comps == 1) return pack(cl(v[0]), cl(v[0]), cl(v[0]));
                return pack(cl(v[0]), cl(v[1]), cl(v[2]));
            }
            uint16_t in[4];
            uint8_t out[3];
            for (int i = 0; i < L.comps; ++i) in[i] = uint16_t(cl(v[i]) * 65535.0 + 0.5);
            cmsDoTransform(L.t16, in, out, 1);
            return uint32_t(out[0]) | uint32_t(out[1]) << 8 | uint32_t(out[2]) << 16 | 0xff000000u;
        }
        case CSKind::Lab: {
            // L*a*b* -> XYZ (white point) -> adapted to D65 -> linear sRGB -> sRGB
            float L = std::clamp(v[0], 0.f, 100.f), a = std::clamp(v[1], cs->range[0], cs->range[1]),
                  b = std::clamp(v[2], cs->range[2], cs->range[3]);
            auto g = [](float t) { return t > 6.f / 29 ? t * t * t : 3 * (6.f / 29) * (6.f / 29) * (t - 4.f / 29); };
            float M = (L + 16) / 116;
            float X = cs->wp[0] * g(M + a / 500), Y = cs->wp[1] * g(M), Z = cs->wp[2] * g(M - b / 200);
            const float* m = cs->labToRgb;
            float r = m[0] * X + m[1] * Y + m[2] * Z;
            float gg = m[3] * X + m[4] * Y + m[5] * Z;
            float bb = m[6] * X + m[7] * Y + m[8] * Z;
            auto enc = [](float c) {
                c = std::clamp(c, 0.f, 1.f);
                return double(c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f);
            };
            return pack(enc(r), enc(gg), enc(bb));
        }
        case CSKind::Sep:
        case CSKind::N: {
            if (cs->tint && cs->alt) {
                float out[PdfFunction::kMaxOut];
                cs->tint->eval(v, out);
                return toRGBA(cs->alt.get(), out, depth + 1);
            }
            double s = 0;
            for (int i = 0; i < cs->comps; ++i) s += cl(v[i]);
            double g = 1 - std::min(1.0, s);
            return pack(g, g, g);
        }
        case CSKind::Indexed: {
            int hi = cs->baseComps > 0 ? int(cs->lookup.size()) / cs->baseComps - 1 : -1;
            if (hi < 0) return pack(0.5, 0.5, 0.5);
            size_t i = size_t(std::clamp(int(std::lround(v[0])), 0, hi)) * size_t(cs->baseComps);
            float b[32] = {};
            int n = std::min(cs->baseComps, 32);
            for (int k = 0; k < n; ++k) b[k] = uint8_t(cs->lookup[i + size_t(k)]) / 255.f;
            if (cs->alt && cs->alt->kind == CSKind::Lab) {  // lookup bytes span L 0..100, a/b over Range
                b[0] *= 100; b[1] = cs->alt->range[0] + b[1] * (cs->alt->range[1] - cs->alt->range[0]);
                b[2] = cs->alt->range[2] + b[2] * (cs->alt->range[3] - cs->alt->range[2]);
            }
            if (cs->alt) return toRGBA(cs->alt.get(), b, depth + 1);
            if (n == 1) return pack(b[0], b[0], b[0]);
            if (n == 4) return cmyk_->toRGBAf(b[0], b[1], b[2], b[3]);
            return pack(b[0], b[1], b[2]);
        }
        case CSKind::Pattern: return pack(0.6, 0.6, 0.6);
    }
    return pack(0, 0, 0);
}

void ColorStore::row(const CSInfo* cs, const float* v, int n, uint32_t* out) const {
    if (plane_ < 0 && cs && cs->kind == CSKind::ICC && !cs->icc->grid && !cs->icc->identity && cs->icc->t16) {
        const int nc = cs->icc->comps;
        uint16_t in[256 * 4];
        uint8_t rgb[256 * 3];
        for (int x0 = 0; x0 < n; x0 += 256) {
            int m = std::min(256, n - x0);
            for (int i = 0; i < m * nc; ++i) in[i] = uint16_t(std::clamp(v[size_t(x0) * nc + i], 0.f, 1.f) * 65535.f + 0.5f);
            cmsDoTransform(cs->icc->t16, in, rgb, cmsUInt32Number(m));
            for (int i = 0; i < m; ++i)
                out[x0 + i] = uint32_t(rgb[3 * i]) | uint32_t(rgb[3 * i + 1]) << 8 | uint32_t(rgb[3 * i + 2]) << 16 | 0xff000000u;
        }
        return;
    }
    const int nc = cs ? std::max(cs->comps, 1) : 1;
    for (int x = 0; x < n; ++x) out[x] = toRGBA(cs, v + size_t(x) * nc);
}

void ColorStore::defaultDecode(const CSInfo* cs, int bpc, int c, float& dmin, float& dmax) {
    dmin = 0; dmax = 1;
    if (!cs) return;
    if (cs->kind == CSKind::Indexed) dmax = float((1 << std::min(bpc, 16)) - 1);
    else if (cs->kind == CSKind::Lab) {
        if (c == 0) dmax = 100;
        else if (c <= 2) { dmin = cs->range[2 * (c - 1)]; dmax = cs->range[2 * (c - 1) + 1]; }
    }
}

void ColorStore::applyIccRGBA(const CSInfo* cs, uint32_t* px, size_t n) const {
    if (plane_ >= 0) {  // decoded RGB (or grey) samples: to sRGB, then to this plane
        if (cs && cs->comps == 3) base_->applyIccRGBA(cs, px, n);
        const CmykGrid& grid = inkGrid();
        uint32_t lastIn = ~0u, lastG = 0xffffffu;  // photographs repeat neighbouring colours
        for (size_t i = 0; i < n; ++i) {
            const uint32_t in = px[i] & 0xffffffu;
            if (in != lastIn && plane_ < 4) {
                lastIn = in;
                if (plane_ < 3) {
                    lastG = 0;
                    for (int k = 0; k < 3; ++k) lastG |= (255 - grid.inkFromRGB(in, k, inkIntentNow())) << (8 * k);
                } else {
                    const uint32_t g = 255 - grid.inkFromRGB(in, plane_, inkIntentNow());
                    lastG = g | g << 8 | g << 16;
                }
            }
            px[i] = (px[i] & 0xff000000u) | lastG;
        }
        return;
    }
    if (!cs || cs->kind != CSKind::ICC || cs->icc->identity) return;
    cmsHTRANSFORM t8 = cs->icc->t8();
    if (!t8) return;
    for (size_t o = 0; o < n; o += 1u << 16) {
        size_t m = std::min<size_t>(1u << 16, n - o);
        cmsDoTransform(t8, px + o, px + o, cmsUInt32Number(m));
    }
}

// ---------------------------------------------------------------- separations

void ColorStore::rgbToCmyk(float r, float g, float b, float* k4) const { inkGrid().fromRGB(r, g, b, k4, inkIntentNow()); }

namespace {

// The plane of a colorant name: process 0-3, spots from 4, kAll for All, kNone for None, -1 unknown.
constexpr int kAll = 1000, kNone = 1001;
int planeOf(const std::string& n, const std::vector<std::string>& spots) {
    if (n == "Cyan") return 0;
    if (n == "Magenta") return 1;
    if (n == "Yellow") return 2;
    if (n == "Black") return 3;
    if (n == "All") return kAll;
    if (n == "None") return kNone;
    for (size_t i = 0; i < spots.size() && i + 4 < size_t(ColorStore::kMaxPlanes); ++i)
        if (spots[i] == n) return int(i) + 4;
    return -1;
}

}  // namespace

uint64_t ColorStore::inks(const CSInfo* cs, const float* v, const std::vector<std::string>& spots, float* out,
                          bool opm1, int depth) const {
    const int planes = int(std::min<size_t>(4 + spots.size(), kMaxPlanes));
    std::fill(out, out + planes, 0.f);
    constexpr uint64_t kProcess = 0xf;
    auto fromRGBA = [&](uint32_t c) {
        rgbToCmyk(float(c & 0xff) / 255.f, float(c >> 8 & 0xff) / 255.f, float(c >> 16 & 0xff) / 255.f, out);
        return kProcess;
    };
    const ColorStore& plainStore = base_ ? *base_ : *this;
    if (!cs || depth > 4) return fromRGBA(pack(0, 0, 0));
    auto cl = [](float x) { return std::clamp(x, 0.f, 1.f); };
    switch (cs->kind) {
        case CSKind::Gray: out[3] = 1 - cl(v[0]); return kProcess;
        case CSKind::CMYK: {
            if (blend_) return fromRGBA(plainStore.toRGBA(cs, v, 1));  // its colour, in the blending space
            uint64_t m = 0;
            for (int i = 0; i < 4; ++i) {
                out[i] = cl(v[i]);
                if (!opm1 || out[i] > 0) m |= uint64_t(1) << i;
            }
            return m;
        }
        case CSKind::ICC:
            if (cs->comps == 4 && inBlendSpace(cs)) {
                uint64_t m = 0;
                for (int i = 0; i < 4; ++i) {
                    out[i] = cl(v[i]);
                    if (!opm1 || out[i] > 0) m |= uint64_t(1) << i;
                }
                return m;
            }
            return fromRGBA(plainStore.toRGBA(cs, v, 1));
        case CSKind::RGB:
        case CSKind::Lab: return fromRGBA(plainStore.toRGBA(cs, v, 1));
        case CSKind::Pattern:
            if (cs->alt) return inks(cs->alt.get(), v, spots, out, false, depth + 1);
            return fromRGBA(pack(0.6, 0.6, 0.6));
        case CSKind::Indexed: {
            int hi = cs->baseComps > 0 ? int(cs->lookup.size()) / cs->baseComps - 1 : -1;
            if (hi < 0 || !cs->alt) return fromRGBA(plainStore.toRGBA(cs, v, 1));
            size_t i = size_t(std::clamp(int(std::lround(v[0])), 0, hi)) * size_t(cs->baseComps);
            float b[32] = {};
            int n = std::min(cs->baseComps, 32);
            for (int k = 0; k < n; ++k) b[k] = uint8_t(cs->lookup[i + size_t(k)]) / 255.f;
            if (cs->alt->kind == CSKind::Lab) {
                b[0] *= 100; b[1] = cs->alt->range[0] + b[1] * (cs->alt->range[1] - cs->alt->range[0]);
                b[2] = cs->alt->range[2] + b[2] * (cs->alt->range[3] - cs->alt->range[2]);
            }
            return inks(cs->alt.get(), b, spots, out, false, depth + 1);
        }
        case CSKind::Sep:
        case CSKind::N: {
            int pl[32];
            bool mapped = !cs->names.empty() && int(cs->names.size()) >= cs->comps;
            for (int i = 0; mapped && i < cs->comps; ++i) mapped = (pl[i] = planeOf(cs->names[size_t(i)], spots)) >= 0;
            if (!mapped) {  // through the alternate space, as process colour
                if (cs->tint && cs->alt) {
                    float t[PdfFunction::kMaxOut];
                    cs->tint->eval(v, t);
                    return inks(cs->alt.get(), t, spots, out, false, depth + 1) | kProcess;
                }
                return fromRGBA(plainStore.toRGBA(cs, v, 1));
            }
            uint64_t m = 0;
            for (int i = 0; i < cs->comps; ++i) {
                const float t = cl(v[i]);
                if (pl[i] == kNone) continue;
                if (pl[i] == kAll) {
                    for (int p = 0; p < planes; ++p) out[p] = t;
                    m |= (planes >= 64 ? ~uint64_t(0) : (uint64_t(1) << planes) - 1);
                    continue;
                }
                out[pl[i]] = t;
                m |= uint64_t(1) << pl[i];
            }
            return m;
        }
    }
    return fromRGBA(pack(0, 0, 0));
}

uint32_t ColorStore::planeGray(const CSInfo* cs, const float* v) const {
    float o[kMaxPlanes];
    inks(cs, v, *spots_, o, false);
    auto g = [&](int p) { return uint32_t(std::lround((1 - o[p]) * 255)); };
    if (plane_ < 3) return g(0) | g(1) << 8 | g(2) << 16 | 0xff000000u;
    const uint32_t k = g(plane_);
    return k | k << 8 | k << 16 | 0xff000000u;
}

std::unique_ptr<ColorStore> ColorStore::plane(Document& doc, ColorStore& base,
                                              std::shared_ptr<const std::vector<std::string>> spots, int p,
                                              std::shared_ptr<const CmykGrid> blend, uint64_t blendKey) {
    // colour kept as it is goes through the base store
    std::unique_ptr<ColorStore> s(new ColorStore(doc, base.opt_, &base));
    s->plane_ = p;
    s->spots_ = std::move(spots);
    s->blend_ = std::move(blend);
    s->blendKey_ = s->blend_ ? blendKey : 0;
    s->planeGrid_ = CmykGrid::fromFunction([p](const float* cmyk, uint8_t* rgb) {
        auto g = [&](int i) { return uint8_t(std::lround((1 - (i < 4 ? std::clamp(cmyk[i], 0.f, 1.f) : 0.f)) * 255)); };
        if (p < 3) {
            for (int i = 0; i < 3; ++i) rgb[i] = g(i);
        } else {
            rgb[0] = rgb[1] = rgb[2] = g(p);
        }
    });
    return s;
}

}  // namespace leyenda
