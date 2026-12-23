// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#pragma once
#include "leyendapdf/leyendapdf.h"

namespace leyenda::test {

// Open options with a password, for the lp_document_open_* calls of the tests.
struct Password {
    lp_open_options o;
    explicit Password(const char* pw) {
        lp_open_options_init(&o);
        o.password = pw;
    }
    operator const lp_open_options*() const { return &o; }
};

}  // namespace leyenda::test
