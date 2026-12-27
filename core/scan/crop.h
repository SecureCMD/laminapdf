// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The content of a scanned page: what is printed or written on it, without the scanner's borders, punch holes
// and the shadow of the spine.
#pragma once

namespace leyenda::scan {

// ink: w x h bytes, 1 for ink (a clean black and white rendering, paper evened out), rows top to bottom; scale:
// pixels per page unit. Writes the content's pixel box [x0, x1) x [y0, y1) to box; false when there is none.
// Rows and columns with less than minSize units of ink count as margin.
bool scanContent(const unsigned char* ink, int w, int h, double scale, double minSize, int box[4]);

}  // namespace leyenda::scan
