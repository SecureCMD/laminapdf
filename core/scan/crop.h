// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The content of a scanned page: what is printed or written on it, without the scanner's borders, punch holes
// and the shadow of the spine.
#pragma once

namespace leyenda::scan {

// ink: w x h bytes, 1 for ink (a clean black and white rendering, paper evened out), rows top to bottom; scale:
// pixels per page unit. Writes the content's pixel box [x0, x1) x [y0, y1) to box; false when there is none.
// Rows and columns with less than minSize units of ink count as margin. With limit, also writes how far a margin
// around the box may reach, [x0, x1) x [y0, y1), without taking in what was left out beside the content (a punch
// hole, the scanner's border, the paper's edge level with it); the whole image where nothing is.
bool scanContent(const unsigned char* ink, int w, int h, double scale, double minSize, int box[4],
                 int limit[4] = nullptr);

}  // namespace leyenda::scan
