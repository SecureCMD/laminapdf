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
    int nIn = 1, nOut = 1;

protected:
    std::vector<float> domain, range;
    void clipIn(const float* in, float* x) const;
    void clipOut(float* out) const;
    bool parseCommon(Document& doc, const Dict* d);
};

}  // namespace leyenda
