// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A very small convolutional network over 32 x 32 grey patches giving one score (a logit). Fixed shape:
// three 3x3 convolutions (8, 16, 32 channels, ReLU, 2x2 max pooling), a dense layer of 16 (ReLU), one output.
// Plain C++ (no dependencies), single-threaded per call; the backward pass is here for the training tool.
#pragma once

#include <cstddef>
#include <vector>

namespace leyenda::scan {

struct TinyCnn {
    static constexpr int kIn = 32;
    static constexpr int kC1 = 8, kC2 = 16, kC3 = 32, kHidden = 16;
    // Weights in this order: conv1 (kC1 x 1 x 3 x 3, then kC1 biases), conv2, conv3, dense (kHidden x kC3*4*4,
    // biases), out (kHidden, bias).
    static constexpr size_t kParams = size_t(kC1) * 9 + kC1 + size_t(kC2) * kC1 * 9 + kC2 + size_t(kC3) * kC2 * 9 + kC3 +
                                      size_t(kHidden) * kC3 * 16 + kHidden + kHidden + 1;

    // Activations of one forward pass, kept for the backward pass.
    struct Trace {
        std::vector<float> in, a1, p1, a2, p2, a3, p3, h;
        std::vector<int> m1, m2, m3;  // argmax of each pooled cell
        float out = 0;
    };

    // in: kIn x kIn values, ink 1, paper 0, rows top to bottom. Returns the logit.
    static float forward(const float* w, const float* in, Trace* t = nullptr);
    // Adds d(loss)/d(w) to grad for d(loss)/d(out) = dOut, from the trace of forward().
    static void backward(const float* w, const Trace& t, float dOut, float* grad);
};

}  // namespace leyenda::scan
