// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Clips above a soft mask, pushed by the threads that interpret segments of a page's contents.
//
// When a soft mask is replaced, the clips above it are pushed again, from copies the page's thread keeps. The
// general path therefore has that thread push every such clip itself, after all the segments before it. Here the
// segments push them. A mask is only replaced once every segment is in place, and then only the clips still on
// the stack matter: each segment notes where its clips are in its own display list, copies at its end those
// still there, and the page's thread takes them, in order, when it goes on after the segments.
#pragma once
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace leyenda {

template <class Copy, class Path>
class MaskClips {
public:
    // A segment's thread: the clip pushed at 'depth' has nv verbs at v0 and np floats from point p0.
    void note(int depth, const Copy& k, uint32_t v0, uint32_t nv, uint32_t p0, uint32_t np) {
        if (notes_.size() <= size_t(depth)) notes_.resize(size_t(depth) + 1);
        notes_[size_t(depth)] = Note{true, k, v0, nv, p0, np};
    }
    // A segment's thread, at its end, before its geometry is encoded: copies the clips noted at depths
    // 'from' to 'to' - 1, those above the mask that are still on the stack.
    template <class DL>
    void keep(const DL& dl, int from, int to) {
        for (int d = from; d < to && size_t(d) < notes_.size(); ++d) {
            const Note& n = notes_[size_t(d)];
            if (!n.set) continue;
            auto path = std::make_shared<Path>();
            path->verbs.assign(dl.verbs.begin() + n.v0, dl.verbs.begin() + n.v0 + n.nv);
            path->pts.assign(dl.pts.begin() + 2 * size_t(n.p0), dl.pts.begin() + 2 * size_t(n.p0) + n.np);
            Copy k = n.copy;
            k.path = std::move(path);
            add(d, std::move(k));
        }
        notes_.clear();
    }
    // The clip left at 'depth', in place of the one an earlier segment left there.
    void add(int depth, Copy k) {
        if (kept_.size() <= size_t(depth)) kept_.resize(size_t(depth) + 1);
        kept_[size_t(depth)] = std::move(k);
    }
    // As a segment is put in place: its clips after those of the segments before it.
    void append(MaskClips& s) {
        for (size_t d = 0; d < s.kept_.size(); ++d)
            if (s.kept_[d].path) add(int(d), std::move(s.kept_[d]));
        s.kept_.clear();
    }
    // The page's thread, every segment in place: its copies brought up to date. 'gen' counts clips pushed. Returns
    // how many it took.
    uint32_t take(std::vector<Copy>& copies, uint32_t& gen) {
        uint32_t n = 0;
        for (size_t d = 0; d < kept_.size(); ++d) {
            if (!kept_[d].path) continue;
            if (copies.size() <= d) copies.resize(d + 1);
            copies[d] = std::move(kept_[d]);
            copies[d].gen = ++gen;
            ++n;
        }
        kept_.clear();
        return n;
    }

private:
    struct Note {
        bool set = false;
        Copy copy;  // without its path
        uint32_t v0 = 0, nv = 0, p0 = 0, np = 0;
    };
    std::vector<Note> notes_;  // by clip depth
    std::vector<Copy> kept_;   // by clip depth; no path: none
};

}  // namespace leyenda
