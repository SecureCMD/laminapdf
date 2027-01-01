// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// PDF functions (ISO 32000-2 7.10): sampled (0), exponential (2), stitching (3), PostScript calculator (4).
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "syntax/document.h"

namespace leyenda {

class PdfFunction {
public:
    // Parses a function object, or an array of 1-output functions (outputs concatenated).
    // Returns null when the object is not a supported function.
    static std::unique_ptr<PdfFunction> parse(Document& doc, const Obj& o, int depth = 0);
    virtual ~PdfFunction() = default;
    // in[nIn] -> out[nOut]; inputs are clipped to the domain, outputs to the range when present.
    virtual void eval(const float* in, float* out) const = 0;
    // n points at once: in[n * nIn] -> out[n * nOut], point by point.
    virtual void evalBatch(const float* in, float* out, int n) const {
        for (int i = 0; i < n; ++i) eval(in + size_t(i) * size_t(nIn), out + size_t(i) * size_t(nOut));
    }
    // Rough work per point, in instructions.
    virtual double cost() const { return 1; }
    // evalBatch's results computed on the GPU; false (out untouched or partly written) when it cannot.
    virtual bool evalAccel(const float* in, float* out, int n) const { return false; }
    // The same with inputs in double precision, for points that a float would move (an iterated formula
    // gives another answer for an input a float ulp away). Functions that compute in float round them.
    virtual void evalD(const double* in, float* out) const;
    virtual void evalBatchD(const double* in, float* out, int n) const;
    virtual bool evalAccelD(const double* in, float* out, int n) const;
    static constexpr int kMaxIn = 32;   // and none of more inputs (a DeviceN space has up to 32 colorants)
    static constexpr int kMaxOut = 32;  // parse gives no function of more outputs: room enough for any 'out' of one point
    int nIn = 1, nOut = 1;

protected:
    std::vector<float> domain, range;
    std::vector<double> domainD;  // Domain as written
    void clipIn(const float* in, float* x) const;
    void clipIn(const double* in, double* x) const;
    void clipOut(float* out) const;
    bool parseCommon(Document& doc, const Dict* d);
};

}  // namespace leyenda
