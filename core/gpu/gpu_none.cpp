// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Builds without a GPU backend.
#include "gpu/gpu.h"

namespace leyenda::gpu {

bool available() { return false; }
void setEnabled(bool) {}
bool runIntLoop(const IntLoop&, int32_t*, size_t) { return false; }

}  // namespace leyenda::gpu
