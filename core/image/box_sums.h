// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The box reduction of an image to the device pixels of several grids at once (ImageEntry::boxLevels), a source row
// at a time. Each device pixel is the exact mean of the samples it covers: per source row, the sums over each device
// column's samples (those cut by its edges weighted by the part inside), added to the one or two device rows the
// source row falls in, by the part of it in each. Memory: the levels, a few sums a device column, and some rows of
// running sums when there are several grids.
// A grid's level does not depend on the others: the sums of whole samples are integers, the same read off the row's
// running sums as added one by one, and the rest is worked out per grid in the order of the rows.
#pragma once
#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "cpu/fork_join.h"
#include "cpu/thread_limit.h"
#include "image/image.h"

namespace leyenda {

class BoxSums {
public:
    // rowBytes: the most the running sums held may take (one row of them at least).
    BoxSums(std::span<const BoxGrid> grids, std::span<ImageLevel* const> out, int w, int h, size_t rowBytes) {
        grids_.reserve(grids.size());
        for (size_t k = 0; k < grids.size(); ++k) grids_.emplace_back(grids[k], *out[k], w, h);
        std::sort(grids_.begin(), grids_.end(), [](const Grid& a, const Grid& b) { return a.from() < b.from(); });
        int64_t across = 0;
        for (const Grid& g : grids_) {
            lo_ = std::min(lo_, g.x0()), hi_ = std::max(hi_, g.x1());
            across += g.x1() - g.x0();
        }
        // one pass of running sums costs about three of plain ones
        running_ = grids_.size() > 1 && across > int64_t(hi_ - lo_) * 3;
        if (!running_) return;
        pitch_ = size_t(hi_ - lo_ + 1) * 3;
        batch_ = std::clamp<size_t>(rowBytes / (pitch_ * sizeof(uint32_t)), 1, 64);
        if (int64_t(w) * h >= kThreadsMin) threads_ = ThreadLimit::threads(8);
        sums_.resize(pitch_ * batch_);
    }

    int row() const { return y_; }                // the row add() or skip() takes next
    bool done() const { return grids_.empty(); }  // every level is written
    bool wants() const {                          // whether a grid takes samples of that row
        return open_ > 0 || held_ > 0 || (!grids_.empty() && grids_[0].from() < y_ + 1.0);
    }
    void skip() { ++y_; }                         // only a row not wanted
    // A row of w samples: 8-bit RGB, or RGBA words.
    void add(const uint8_t* rgb) {
        addRow([rgb](int x, int c) { return uint32_t(rgb[3 * size_t(x) + size_t(c)]); });
    }
    void add(const uint32_t* rgba) {
        addRow([rgba](int x, int c) { return (rgba[size_t(x)] >> (8 * c)) & 0xff; });
    }
    // No more rows: every level is finished with what came.
    void end() {
        flush();
        for (Grid& g : grids_) g.finish(1e300);
        grids_.clear();
    }

private:
    static constexpr int64_t kThreadsMin = int64_t(1) << 21;      // source pixels from which the work may be split
    static constexpr size_t kSplitMin = size_t(1) << 15;          // device columns times rows held, likewise

    class Grid {
    public:
        Grid(const BoxGrid& g, ImageLevel& out, int w, int h) : out_(&out), nx_(size_t(g.nx)) {
            out.w = g.nx, out.h = g.ny, out.scale = float(g.nx) / float(w);
            out.px.assign(nx_ * size_t(g.ny), 0);
            auto span = [](double a, double b, double lim, double& from, double& to) {
                if (a > b) std::swap(a, b);
                from = std::clamp(a, 0.0, lim), to = std::clamp(b, 0.0, lim);
            };
            cols_.resize(nx_);
            for (int i = 0; i < g.nx; ++i) {
                double a, b;
                span(g.ua * (g.x0 + i) + g.ue, g.ua * (g.x0 + i + 1) + g.ue, double(w), a, b);
                Col& c = cols_[size_t(i)];
                c.len = b - a;
                const int s0 = std::min(int(std::floor(a)), w - 1), s1 = std::min(std::max(s0, int(std::ceil(b)) - 1), w - 1);
                c.first = s0, c.last = s1;
                if (s0 == s1) c.head = b - a, c.tail = 0;
                else c.head = double(s0 + 1) - a, c.tail = b - double(s1);
                x0_ = std::min(x0_, s0), x1_ = std::max(x1_, s1 + 1);
            }
            rows_.resize(size_t(g.ny));
            for (int j = 0; j < g.ny; ++j) {
                Row& r = rows_[size_t(j)];
                span(g.va * (g.y0 + j) + g.ve, g.va * (g.y0 + j + 1) + g.ve, double(h), r.lo, r.hi);
                r.j = size_t(j);
            }
            std::stable_sort(rows_.begin(), rows_.end(), [](const Row& a, const Row& b) { return a.lo < b.lo; });
        }

        double from() const { return rows_.empty() ? 1e300 : rows_[0].lo; }
        int x0() const { return x0_; }
        int x1() const { return x1_; }
        size_t columns() const { return nx_; }
        bool done() const { return at_ >= rows_.size(); }

        // Source row y: sample(x, c) its samples, between(a, b, sum) the sums of those from a up to b.
        template <class Sample, class Between>
        void add(int y, const Sample& sample, const Between& between) {
            const double y0 = y, y1 = y + 1.0;
            if (done() || rows_[at_].lo >= y1) return;
            if (acc_.empty()) acc_.assign(kRing * nx_ * 3, 0.0), rowSum_.resize(nx_ * 3);
            for (size_t i = 0; i < nx_; ++i) {
                const Col& k = cols_[i];
                uint32_t mid[3] = {0, 0, 0};  // the samples between the two cut ones, whole
                if (k.last > k.first + 1) between(k.first + 1, k.last, mid);
                for (int c = 0; c < 3; ++c) {
                    double t = k.head * double(sample(k.first, c));
                    if (k.last > k.first) t += double(mid[c]) + k.tail * double(sample(k.last, c));
                    rowSum_[i * 3 + size_t(c)] = t;
                }
            }
            for (size_t k = at_; k < rows_.size() && rows_[k].lo < y1; ++k) {
                const double wgt = std::min(y1, rows_[k].hi) - std::max(y0, rows_[k].lo);
                if (wgt <= 0) continue;
                double* a = &acc_[(k % kRing) * nx_ * 3];
                for (size_t n = 0; n < nx_ * 3; ++n) a[n] += wgt * rowSum_[n];
            }
        }

        void finish(double upTo) {  // writes the device rows whose samples all came
            for (; !done() && rows_[at_].hi <= upTo; ++at_) {
                if (acc_.empty()) acc_.assign(kRing * nx_ * 3, 0.0), rowSum_.resize(nx_ * 3);
                const Row& r = rows_[at_];
                double* a = &acc_[(at_ % kRing) * nx_ * 3];
                const double rl = r.hi - r.lo;
                uint32_t* o = &out_->px[r.j * nx_];
                for (size_t i = 0; i < nx_; ++i) {
                    const double area = rl * cols_[i].len;
                    uint32_t v = 0xff000000u;
                    for (size_t c = 0; c < 3; ++c)
                        v |= uint32_t(std::clamp(area > 0 ? a[i * 3 + c] / area + 0.5 : 0.0, 0.0, 255.0)) << (8 * c);
                    o[i] = v;
                }
                std::fill(a, a + nx_ * 3, 0.0);
            }
            if (done()) std::vector<double>().swap(acc_), std::vector<double>().swap(rowSum_);
        }

    private:
        static constexpr size_t kRing = 4;  // device rows open at once: at most two, each over a sample row or more
        struct Col {
            double head, tail, len;  // the parts inside of its first and last samples, and its whole width
            int first, last;
        };
        struct Row {
            double lo, hi;  // the source rows it covers
            size_t j;
        };
        ImageLevel* out_;
        size_t nx_;
        int x0_ = INT_MAX, x1_ = 0;  // the samples used across
        std::vector<Col> cols_;
        std::vector<Row> rows_;  // in the order the source rows reach them
        size_t at_ = 0;          // the first not yet written
        std::vector<double> acc_, rowSum_;
    };

    template <class Sample>
    void addRow(const Sample& sample) {
        if (!running_) {
            const auto between = [&](int a, int b, uint32_t* m) {
                uint32_t m0 = 0, m1 = 0, m2 = 0;
                for (int x = a; x < b; ++x) m0 += sample(x, 0), m1 += sample(x, 1), m2 += sample(x, 2);
                m[0] = m0, m[1] = m1, m[2] = m2;
            };
            open(y_);
            for (size_t k = 0; k < open_; ++k) {
                grids_[k].add(y_, sample, between);
                grids_[k].finish(y_ + 1.0);
            }
            ++y_;
            close();
            return;
        }
        uint32_t* s = &sums_[held_ * pitch_];
        uint32_t m0 = 0, m1 = 0, m2 = 0;
        s[0] = s[1] = s[2] = 0;
        for (int x = lo_; x < hi_; ++x) {
            s += 3;
            s[0] = m0 += sample(x, 0), s[1] = m1 += sample(x, 1), s[2] = m2 += sample(x, 2);
        }
        ++y_;
        if (++held_ == batch_) flush();
    }

    // The rows held, into the grids they reach.
    void flush() {
        if (!held_) return;
        const int y0 = y_ - int(held_);
        open(y_ - 1);
        size_t across = 0;
        for (size_t k = 0; k < open_; ++k) across += grids_[k].columns();
        const auto take = [&](Grid& g) {
            for (size_t r = 0; r < held_; ++r) {
                const uint32_t* s = &sums_[r * pitch_];
                const auto at = [s, this](int x) { return s + size_t(x - lo_) * 3; };
                g.add(y0 + int(r), [&](int x, int c) { return at(x)[3 + c] - at(x)[c]; },
                      [&](int a, int b, uint32_t* m) {
                          const uint32_t *p = at(a), *q = at(b);
                          m[0] = q[0] - p[0], m[1] = q[1] - p[1], m[2] = q[2] - p[2];
                      });
                g.finish(y0 + double(r) + 1.0);
            }
        };
        const int n = across * held_ >= kSplitMin ? int(std::min(size_t(threads_), open_)) : 1;
        std::atomic<size_t> next{0};
        forkJoin(n, [&](int) {
            for (size_t k; (k = next.fetch_add(1)) < open_;) take(grids_[k]);
        });
        held_ = 0;
        close();
    }

    void open(int y) {  // the grids source row y reaches
        while (open_ < grids_.size() && grids_[open_].from() < y + 1.0) ++open_;
    }
    void close() {  // drops the open grids that are written whole
        size_t n = 0;
        for (size_t k = 0; k < open_; ++k)
            if (!grids_[k].done()) {
                if (n != k) std::swap(grids_[n], grids_[k]);
                ++n;
            }
        if (n == open_) return;
        grids_.erase(grids_.begin() + ptrdiff_t(n), grids_.begin() + ptrdiff_t(open_));
        open_ = n;
    }

    int y_ = 0;
    int lo_ = INT_MAX, hi_ = 0;  // the samples used across
    bool running_ = false;         // through running sums of each row
    std::vector<Grid> grids_;      // not written whole: the open ones, then the others as the rows reach them
    size_t open_ = 0;
    int threads_ = 1;
    size_t pitch_ = 0, batch_ = 1, held_ = 0;
    std::vector<uint32_t> sums_;   // 'held_' rows of them: of the samples from lo_ up to each
};

}  // namespace leyenda
