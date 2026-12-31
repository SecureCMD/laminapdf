// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Fast path kFastStrokeLattice, drawing (inside Band): a stroke thinner than a pixel, by its coverage, whose
// subpaths are the outlines of the cells of a lattice (fastpath/stroke_lattice.h). With mitred right-angle joins
// the stroke is the union of the cell sides widened by the half width and lengthened by it at both ends: one
// family of strips along each side of the cells, a strip per run of sides on a lattice line. Each pixel gets the
// exact area of that union: the strips' areas, less the squares where two strips cross. Bevelled and round joins
// differ from that only at the outer corners of the cells' union, where the difference is taken off. The general
// path draws such a stroke widened to a pixel or unioned by samples, both approximations of that area; this path
// runs only where the page asks for thin lines by their coverage.

    // The lattice of a command, found once for all bands (null: not a lattice).
    std::shared_ptr<const StrokeLattice> strokeLatticeOf(const DL& d, const Cmd& c) {
        auto find = [&]() -> std::shared_ptr<const StrokeLattice> {
            PathScratch s;
            const PathData pd = pathData(d, c, s);
            auto l = std::make_shared<StrokeLattice>();
            if (!stroke_lattice::detect(pd.verbs, pd.nv, pd.pts, double(d.gq), kStrokeLatticeMinCells, *l))
                return nullptr;
            return l;
        };
        if (!strokeLatShare_) return find();
        std::lock_guard<std::mutex> lk(strokeLatShare_->mu);
        auto it = strokeLatShare_->map.find(&c);
        if (it != strokeLatShare_->map.end()) return it->second;
        auto l = find();
        strokeLatShare_->map.emplace(&c, l);
        return l;
    }
    static constexpr size_t kStrokeLatticeMinCells = 64;
    static constexpr int kLatPoly = 12;  // vertices of a piece drawn, at most

    // Draws the stroke of path c through the lattice fast path; false (nothing drawn) when it does not apply.
    bool strokeLattice(const DL& d, const Cmd& c, const Mat& M, const Paint& p, float wdev) {
        // Only where the page asks for thin lines by their coverage (the other policies draw them a pixel wide on
        // purpose, and a texture drawn by coverage within such a page keeps the general path's way).
        if (!(wdev > 0.f && wdev < 1.f) || opt_.thinFull || thinFull_ || vpx_ != 1.f || p.dash || p.strokeShade ||
            knocking() || maskOut_ || tileDepth_ || avgMode_ || capture_ != kNoCapture || (c.flags & kFill) ||
            c.b < 5 * kStrokeLatticeMinCells)
            return false;
        // The joins at right angles: a mitre (its length sqrt 2 times the width, within the limit), a bevel (a mitre
        // past the limit), or round. Too near the limit to tell, the general path decides.
        int join = p.join;
        if (join == 0 && !(p.miter > 1.41422f)) {
            if (!(p.miter < 1.41420f)) return false;
            join = 2;
        }
        if (join > 2) return false;
        const auto lat = strokeLatticeOf(d, c);
        if (!lat) return false;
        const StrokeLattice& L = *lat;
        // Device frame: the corner, the unit directions of the sides (at a right angle), the sides' lengths.
        const double Ax = M.a * L.ax + M.c * L.ay, Ay = M.b * L.ax + M.d * L.ay;
        const double Bx = M.a * L.bx + M.c * L.by, By = M.b * L.bx + M.d * L.by;
        const double la = std::hypot(Ax, Ay), lb = std::hypot(Bx, By);
        const double sa = std::hypot(L.ax, L.ay), sb = std::hypot(L.bx, L.by);
        if (!(la > 0 && lb > 0) || std::fabs(Ax * Bx + Ay * By) > 1e-7 * la * lb) return false;
        const double k = la / sa;  // the map's scale, the same along both sides (a similarity)
        if (std::fabs(lb / sb - k) > 1e-7 * k) return false;
        // The lattice stands in for the path's points within its tolerance: at most 1/32 of a pixel off.
        if (!(L.tol * std::min(la, lb) <= 1.0 / 32)) return false;
        const double h = 0.5 * double(p.width) * k;
        // The strips of one family must not overlap, or their areas would count twice.
        if (!(2 * h < 0.999 * std::min(la, lb))) return false;
        const double ex = Ax / la, ey = Ay / la, fx = Bx / lb, fy = By / lb;
        const double Ox = M.a * L.ox + M.c * L.oy + M.e, Oy = M.b * L.ox + M.d * L.oy + M.f;

        // Coverage of this band's pixels, in doubles, rows [Y0_, Y1_).
        cov_.assign(size_t(H_) * size_t(W_), 0.0);
        int rlo = H_, rhi = -1;
        std::vector<int> xlo(size_t(H_), W_), xhi(size_t(H_), -1);
        // Adds sign times the area of a polygon of n <= kLatPoly vertices (us, vs: device units along e and f from
        // the corner) in every pixel it meets. Convex, or a corner piece whose clipped parts keep their areas.
        auto poly = [&](const double* us, const double* vs, int nv, double sign) {
            double px[kLatPoly], py[kLatPoly];
            double ylo = 1e300, yhi = -1e300;
            for (int q = 0; q < nv; ++q) {
                px[q] = Ox + us[q] * ex + vs[q] * fx, py[q] = Oy + us[q] * ey + vs[q] * fy;
                ylo = std::min(ylo, py[q]), yhi = std::max(yhi, py[q]);
            }
            const int y0 = std::max(Y0_, int(std::floor(ylo))), y1 = std::min(Y1_ - 1, int(std::floor(yhi)));
            for (int y = y0; y <= y1; ++y) {
                // The rectangle within the row: clipped to y <= y + 1, then to y >= y.
                double ax[kLatPoly + 4], ay[kLatPoly + 4], bx[kLatPoly + 8], by[kLatPoly + 8];
                int n = clipPoly(px, py, nv, ax, ay, 1, double(y + 1), false);
                n = clipPoly(ax, ay, n, bx, by, 1, double(y), true);
                if (n < 3) continue;
                double xa = 1e300, xb = -1e300;
                for (int q = 0; q < n; ++q) xa = std::min(xa, bx[q]), xb = std::max(xb, bx[q]);
                const int x0 = std::max(0, int(std::floor(xa))), x1 = std::min(W_ - 1, int(std::floor(xb)));
                if (x1 < x0) continue;
                const int r = y - Y0_;
                double* row = &cov_[size_t(r) * size_t(W_)];
                double left = xa < double(x0) ? leftArea(bx, by, n, double(x0)) : 0.0;  // none left of the band
                for (int x = x0; x <= x1; ++x) {
                    const double next = x + 1 > xb ? polyArea(bx, by, n) : leftArea(bx, by, n, double(x + 1));
                    row[x] += sign * (next - left);
                    left = next;
                }
                rlo = std::min(rlo, r), rhi = std::max(rhi, r);
                xlo[size_t(r)] = std::min(xlo[size_t(r)], x0), xhi[size_t(r)] = std::max(xhi[size_t(r)], x1);
            }
        };
        auto rect = [&](double u0, double u1, double v0, double v1, double sign) {
            const double us[4] = {u0, u1, u1, u0}, vs[4] = {v0, v0, v1, v1};
            poly(us, vs, 4, sign);
        };
        // Strips of a family whose device box misses the band are skipped.
        const double reach = h + 1;
        auto vis = [&](double u0, double u1, double v0, double v1) {
            double ylo = 1e300, yhi = -1e300;
            for (double u : {u0, u1})
                for (double v : {v0, v1}) {
                    const double y = Oy + u * ey + v * fy;
                    ylo = std::min(ylo, y), yhi = std::max(yhi, y);
                }
            return yhi + reach > double(Y0_) && ylo - reach < double(Y1_);
        };
        for (const StrokeLattice::Run& r : L.alongA) {
            const double v = r.line * lb, u0 = r.from * la - h, u1 = r.to * la + h;
            if (vis(u0, u1, v - h, v + h)) rect(u0, u1, v - h, v + h, 1.0);
        }
        for (const StrokeLattice::Run& r : L.alongB) {
            const double u = r.line * la, v0 = r.from * lb - h, v1 = r.to * lb + h;
            if (vis(u - h, u + h, v0, v1)) rect(u - h, u + h, v0, v1, 1.0);
        }
        // Where a strip of each family crosses, the square they share was counted twice. Below a coverage error
        // of 1e-5 per pixel (a few thousandths of a level), it is left out.
        const double perPixel = (1.5 / la + 1) * (1.5 / lb + 1);
        if (4 * h * h * perPixel > 1e-5) {
            // For each lattice point of an A run, the B run on that line (sorted by line, then start) that passes
            // it, if any.
            const auto& B = L.alongB;
            for (const StrokeLattice::Run& a : L.alongA) {
                const double v = a.line * lb;
                if (!vis(a.from * la - h, a.to * la + h, v - h, v + h)) continue;
                // Only the points whose square may reach the band: y = Oy + i la ey + v fy within its rows.
                int32_t i0 = a.from, i1 = a.to;
                const double dy = la * ey, y0 = Oy + v * fy;
                if (std::fabs(dy) > 1e-12) {
                    const double t0 = (double(Y0_) - reach - y0) / dy, t1 = (double(Y1_) + reach - y0) / dy;
                    i0 = int32_t(std::max<double>(i0, std::floor(std::min(t0, t1))));
                    i1 = int32_t(std::min<double>(i1, std::ceil(std::max(t0, t1))));
                }
                for (int32_t i = i0; i <= i1; ++i) {
                    auto before = [](std::pair<int32_t, int32_t> key, const StrokeLattice::Run& b) {
                        return key.first != b.line ? key.first < b.line : key.second < b.from;
                    };
                    auto it = std::upper_bound(B.begin(), B.end(), std::pair<int32_t, int32_t>(i, a.line), before);
                    if (it == B.begin()) continue;
                    --it;  // the last run on line i starting at or before a.line
                    if (it->line != i || it->to < a.line) continue;
                    const double u = i * la;
                    if (vis(u - h, u + h, v - h, v + h)) rect(u - h, u + h, v - h, v + h, -1.0);
                }
            }
        }
        // Outer corners: the strips, lengthened by the half width, fill the square outside each as a mitre would;
        // a bevel fills only the triangle by the corner, a round join the quarter disc. The rest is taken off.
        if (join != 0) {
            constexpr int kArc = 8;  // segments of the quarter circle
            for (const StrokeLattice::Corner& q : L.corners) {
                const double u = q.i * la, v = q.j * lb, du = q.du * h, dv = q.dv * h;
                if (!vis(std::min(u, u + du), std::max(u, u + du), std::min(v, v + dv), std::max(v, v + dv))) continue;
                double us[kArc + 3], vs[kArc + 3];
                int n = 0;
                us[n] = u + du, vs[n] = v, ++n;
                us[n] = u + du, vs[n] = v + dv, ++n;
                us[n] = u, vs[n] = v + dv, ++n;
                if (join == 1)  // back along the circle, from (0, dv) to (du, 0), its ends excluded
                    for (int t = 1; t < kArc; ++t) {
                        const double a = 1.5707963267948966 * (1.0 - double(t) / kArc);
                        us[n] = u + du * std::cos(a), vs[n] = v + dv * std::sin(a), ++n;
                    }
                poly(us, vs, n, -1.0);
            }
        }
        // Into the accumulator as steps, so the sweep reads the coverage back pixel by pixel.
        for (int r = std::max(rlo, 0); r <= rhi; ++r) {
            const int x0 = xlo[size_t(r)], x1 = xhi[size_t(r)];
            if (x1 < x0) continue;
            const double* row = &cov_[size_t(r) * size_t(W_)];
            float* acc = &acc_[size_t(r) * S_];
            float prev = 0.f;
            for (int x = x0; x <= x1; ++x) {
                const float cv = float(std::clamp(row[x], 0.0, 1.0));
                acc[x] += cv - prev;
                prev = cv;
            }
            if (x1 + 1 < W_) acc[x1 + 1] -= prev;
            mark(r, x0, std::min(x1 + 1, W_ - 1));
            rmin_ = std::min(rmin_, r), rmax_ = std::max(rmax_, r);
        }
        combining_ = sampling_ = false;
        composite(false, p.stroke, 1.f);
        return true;
    }

    // Sutherland-Hodgman against one axis-aligned line: keeps coordinate 'axis' (0: x, 1: y) <= at, or >= at
    // when 'above'.
    static int clipPoly(const double* x, const double* y, int n, double* ox, double* oy, int axis, double at,
                        bool above) {
        int m = 0;
        for (int q = 0; q < n; ++q) {
            const int r = (q + 1) % n;
            const double cq = (axis ? y[q] : x[q]) - at, cr = (axis ? y[r] : x[r]) - at;
            const bool inq = above ? cq >= 0 : cq <= 0, inr = above ? cr >= 0 : cr <= 0;
            if (inq) ox[m] = x[q], oy[m] = y[q], ++m;
            if (inq != inr) {
                const double t = cq / (cq - cr);
                ox[m] = x[q] + t * (x[r] - x[q]), oy[m] = y[q] + t * (y[r] - y[q]), ++m;
            }
        }
        return m;
    }
    static double polyArea(const double* x, const double* y, int n) {
        double a = 0;
        for (int q = 0; q < n; ++q) {
            const int r = (q + 1) % n;
            a += x[q] * y[r] - x[r] * y[q];
        }
        return 0.5 * std::fabs(a);
    }
    // Area of the convex polygon's part with x <= at.
    static double leftArea(const double* x, const double* y, int n, double at) {
        double cx[kLatPoly + 12], cy[kLatPoly + 12];
        const int m = clipPoly(x, y, n, cx, cy, 0, at, false);
        return m < 3 ? 0.0 : polyArea(cx, cy, m);
    }
