// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#pragma once
#include <memory>

#include "color/display.h"

struct lp_display_profile {
    std::shared_ptr<const leyenda::DisplayTransform> t;
};
