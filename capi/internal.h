// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Calls between the C API's own files that are not part of the public API.
#pragma once

#include <leyendapdf/leyendapdf.h>

extern "C" {

// A page's annotations, read without interpreting the page; close them with lp_annots_close.
lp_status lpDocumentPageAnnots(lp_document* doc, int index, lp_annots** out);
// Whether the token has been fired; false for none.
bool lpCancelFired(const lp_cancel* cancel);
}
