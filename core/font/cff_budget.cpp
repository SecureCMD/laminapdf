// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CFF (Adobe TN 5176) and Type 2 charstrings (TN 5177), read only as far as counting what a glyph runs.
#include "font/cff_budget.h"

#include <cmath>
#include <cstring>

namespace leyenda::cff {
namespace {

uint32_t be(const uint8_t* p, uint32_t n) {
    uint32_t v = 0;
    for (uint32_t i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

// A DICT's operands and operators; calls f(op, operands, count) for each operator (escaped ones as 1200 + b).
template <class F>
bool readDict(const uint8_t* p, uint32_t n, F&& f) {
    double ops[48];
    int k = 0;
    for (uint32_t i = 0; i < n;) {
        const uint8_t b = p[i];
        double v;
        if (b <= 21) {
            int op = b;
            ++i;
            if (b == 12) {
                if (i >= n) return false;
                op = 1200 + p[i++];
            }
            f(op, ops, k);
            k = 0;
            continue;
        } else if (b == 28) {
            if (i + 3 > n) return false;
            v = double(int16_t(be(p + i + 1, 2)));
            i += 3;
        } else if (b == 29) {
            if (i + 5 > n) return false;
            v = double(int32_t(be(p + i + 1, 4)));
            i += 5;
        } else if (b == 30) {  // a real: nibbles up to 0xf; its value is not needed here
            ++i;
            while (i < n && (p[i] & 0x0f) != 0x0f && (p[i] & 0xf0) != 0xf0) ++i;
            if (i >= n) return false;
            ++i;
            v = 0;
        } else if (b >= 32 && b <= 246) {
            v = b - 139;
            ++i;
        } else if (b >= 247 && b <= 254) {
            if (i + 2 > n) return false;
            v = b <= 250 ? (b - 247) * 256 + p[i + 1] + 108 : -(b - 251) * 256 - p[i + 1] - 108;
            i += 2;
        } else {
            return false;
        }
        if (k == 48) return false;
        ops[k++] = v;
    }
    return true;
}

uint32_t bias(uint32_t count) { return count < 1240 ? 107 : count < 33900 ? 1131 : 32768; }

}  // namespace

// A DICT operand used as an offset or count: negative, NaN or beyond 32 bits reads as out of range.
static uint32_t offsetOf(double v) { return v >= 0 && v < 4294967295.0 ? uint32_t(v) : UINT32_MAX; }

bool Budget::readIndex(uint32_t at, Index& ix, uint32_t* end) const {
    if (size_t(at) + 2 > n_) return false;
    ix.count = be(p_ + at, 2);
    if (ix.count == 0) {
        ix.offSize = 0;
        if (end) *end = at + 2;
        return true;
    }
    if (size_t(at) + 3 > n_) return false;
    ix.offSize = p_[at + 2];
    if (ix.offSize < 1 || ix.offSize > 4) return false;
    ix.offsets = at + 3;
    const size_t offEnd = size_t(ix.offsets) + size_t(ix.count + 1) * ix.offSize;
    if (offEnd > n_) return false;
    ix.data = uint32_t(offEnd - 1);
    const uint32_t last = be(p_ + ix.offsets + size_t(ix.count) * ix.offSize, ix.offSize);
    if (size_t(ix.data) + last > n_) return false;
    if (end) *end = ix.data + last;
    return true;
}

bool Budget::item(const Index& ix, uint32_t i, Item& out) const {
    if (i >= ix.count) return false;
    const uint32_t a = be(p_ + ix.offsets + size_t(i) * ix.offSize, ix.offSize);
    const uint32_t b = be(p_ + ix.offsets + size_t(i + 1) * ix.offSize, ix.offSize);
    if (a < 1 || b < a || size_t(ix.data) + b > n_) return false;
    out.at = ix.data + a;
    out.len = b - a;
    return true;
}

bool Budget::privateSubrs(uint32_t privSize, uint32_t privAt, Index& out) const {
    out = Index{};
    if (privSize == 0) return true;
    if (size_t(privAt) + privSize > n_) return false;
    uint32_t subrs = 0;
    if (!readDict(p_ + privAt, privSize, [&](int op, const double* v, int k) {
            if (op == 19 && k >= 1) subrs = offsetOf(v[0]);
        }))
        return false;
    return subrs == 0 || (size_t(privAt) + subrs < n_ && readIndex(privAt + subrs, out, nullptr));
}

std::unique_ptr<Budget> Budget::open(const uint8_t* p, size_t n) {
    const bool wrapped = n >= 12 && std::memcmp(p, "OTTO", 4) == 0;
    if (wrapped) {  // OpenType: its 'CFF ' table
        const uint32_t tables = be(p + 4, 2);
        if (12 + size_t(tables) * 16 > n) return nullptr;
        const uint8_t* cff = nullptr;
        size_t len = 0;
        for (uint32_t i = 0; i < tables; ++i) {
            const uint8_t* r = p + 12 + size_t(i) * 16;
            if (std::memcmp(r, "CFF ", 4) != 0) continue;
            const uint32_t at = be(r + 8, 4), l = be(r + 12, 4);
            if (size_t(at) + l > n) return nullptr;
            cff = p + at;
            len = l;
        }
        if (!cff) return nullptr;
        p = cff;
        n = len;
    }
    if (n < 4 || p[0] != 1 || p[2] < 4 || p[2] > n) return nullptr;
    auto b = std::unique_ptr<Budget>(new Budget);
    b->p_ = p;
    b->n_ = n;
    b->wrapped_ = wrapped;
    Index names, tops, strings;
    uint32_t at = 0;
    if (!b->readIndex(p[2], names, &at) || !b->readIndex(at, tops, &at) || !b->readIndex(at, strings, &at) ||
        !b->readIndex(at, b->gsubrs_, nullptr))
        return nullptr;
    Item top;
    if (!b->item(tops, 0, top)) return nullptr;
    uint32_t charStrings = 0, privSize = 0, privAt = 0, fdArray = 0, fdSelect = 0, charset = 0, type = 2;
    bool cid = false;
    if (!readDict(p + top.at, top.len, [&](int op, const double* v, int k) {
            if (op == 17 && k >= 1) charStrings = offsetOf(v[0]);
            else if (op == 18 && k >= 2) privSize = offsetOf(v[0]), privAt = offsetOf(v[1]);
            else if (op == 15 && k >= 1) charset = offsetOf(v[0]);
            else if (op == 1230) cid = true;
            else if (op == 1236 && k >= 1) fdArray = offsetOf(v[0]);
            else if (op == 1237 && k >= 1) fdSelect = offsetOf(v[0]);
            else if (op == 1206 && k >= 1) type = offsetOf(v[0]);
        }))
        return nullptr;
    if (type != 2 || charStrings == 0 || !b->readIndex(charStrings, b->charStrings_, nullptr)) return nullptr;
    const uint32_t glyphs = b->charStrings_.count;
    if (!cid) {
        b->lsubrs_.resize(1);
        if (!b->privateSubrs(privSize, privAt, b->lsubrs_[0])) return nullptr;
        return b;
    }
    // Keyed by CID: a Private DICT per font DICT, the font DICT of each glyph, the glyph of each CID.
    Index fds;
    if (fdArray == 0 || fdSelect == 0 || charset < 3 || !b->readIndex(fdArray, fds, nullptr) || fds.count == 0 ||
        fds.count > 256)
        return nullptr;
    b->lsubrs_.resize(fds.count);
    for (uint32_t i = 0; i < fds.count; ++i) {
        Item fd;
        if (!b->item(fds, i, fd)) return nullptr;
        uint32_t ps = 0, pa = 0;
        if (!readDict(p + fd.at, fd.len, [&](int op, const double* v, int k) {
                if (op == 18 && k >= 2) ps = offsetOf(v[0]), pa = offsetOf(v[1]);
            }) ||
            !b->privateSubrs(ps, pa, b->lsubrs_[i]))
            return nullptr;
    }
    b->fdOf_.assign(glyphs, 0);
    if (size_t(fdSelect) + 1 > n) return nullptr;
    if (p[fdSelect] == 0) {
        if (size_t(fdSelect) + 1 + glyphs > n) return nullptr;
        std::memcpy(b->fdOf_.data(), p + fdSelect + 1, glyphs);
    } else if (p[fdSelect] == 3) {
        if (size_t(fdSelect) + 3 > n) return nullptr;
        const uint32_t ranges = be(p + fdSelect + 1, 2);
        if (size_t(fdSelect) + 3 + size_t(ranges) * 3 + 2 > n) return nullptr;
        for (uint32_t r = 0; r < ranges; ++r) {
            const uint8_t* e = p + fdSelect + 3 + size_t(r) * 3;
            const uint32_t first = be(e, 2), next = be(e + 3, 2);
            for (uint32_t g = first; g < next && g < glyphs; ++g) b->fdOf_[g] = e[2];
        }
    } else {
        return nullptr;
    }
    for (uint8_t& fd : b->fdOf_)
        if (fd >= fds.count) fd = 0;
    // charset: the CID of each glyph after the first (CID 0)
    std::vector<uint16_t>& cg = b->cidGid_;
    auto put = [&](uint32_t c, uint32_t g) {
        if (c > 0xffff) return;
        if (cg.size() <= c) cg.resize(size_t(c) + 1, 0);
        cg[c] = uint16_t(g);
    };
    const uint8_t fmt = charset < n ? p[charset] : 0xff;
    size_t q = size_t(charset) + 1;
    for (uint32_t g = 1; g < glyphs;) {
        if (fmt == 0) {
            if (q + 2 > n) return nullptr;
            put(be(p + q, 2), g++);
            q += 2;
        } else if (fmt == 1 || fmt == 2) {
            const size_t w = fmt == 1 ? 1 : 2;
            if (q + 2 + w > n) return nullptr;
            const uint32_t first = be(p + q, 2), left = be(p + q + 2, uint32_t(w));
            for (uint32_t j = 0; j <= left && g < glyphs; ++j) put(first + j, g++);
            q += 2 + w;
        } else {
            return nullptr;
        }
    }
    return b;
}

bool Budget::over(uint32_t glyph, uint32_t limit) const { return count(glyph, limit) > limit; }

const std::vector<uint16_t>& Budget::wrappedCidGlyphs() const {
    static const std::vector<uint16_t> none;
    return wrapped_ && !fdOf_.empty() ? cidGid_ : none;
}

uint32_t Budget::count(uint32_t glyph, uint32_t limit) const {
    uint32_t gid = glyph;
    if (!fdOf_.empty() && !wrapped_ && glyph != 0) {  // a bare CFF keyed by CID: FreeType takes a CID
        if (glyph >= cidGid_.size() || cidGid_[glyph] == 0) return 0;
        gid = cidGid_[glyph];
    }
    Item cs;
    if (!item(charStrings_, gid, cs)) return 0;
    const Index& local = lsubrs_[fdOf_.empty() ? 0 : fdOf_[gid]];
    const uint32_t lbias = bias(local.count), gbias = bias(gsubrs_.count);
    struct Frame {
        uint32_t at, end;
    };
    Frame calls[16];
    int depth = 0;
    uint32_t at = cs.at, end = cs.at + cs.len;
    double st[48], trans[32] = {};
    int k = 0;
    uint32_t stems = 0, n = 0;
    bool masked = false;  // a hint mask seen: the stems are all declared
    while (true) {
        if (at >= end) {  // the end of a subroutine returns from it
            if (depth == 0) return n;
            --depth;
            at = calls[depth].at;
            end = calls[depth].end;
            continue;
        }
        if (++n > limit) return n;
        const uint8_t b = p_[at];
        if (b >= 32 || b == 28) {  // a number
            double v;
            if (b == 28) {
                if (at + 3 > end) return n;
                v = double(int16_t(be(p_ + at + 1, 2)));
                at += 3;
            } else if (b <= 246) {
                v = b - 139;
                at += 1;
            } else if (b <= 254) {
                if (at + 2 > end) return n;
                v = b <= 250 ? (b - 247) * 256 + p_[at + 1] + 108 : -(b - 251) * 256 - p_[at + 1] - 108;
                at += 2;
            } else {
                if (at + 5 > end) return n;
                v = double(int32_t(be(p_ + at + 1, 4))) / 65536.0;
                at += 5;
            }
            if (k == 48) return n;  // stack overflow: the loader stops there too
            st[k++] = v;
            continue;
        }
        ++at;
        switch (b) {
            case 1: case 3: case 18: case 23:  // hstem vstem hstemhm vstemhm
                stems += uint32_t(k / 2);
                k = 0;
                break;
            case 19: case 20: {  // hintmask cntrmask: an implied vstem, then the mask bytes
                if (!masked) stems += uint32_t(k / 2);
                masked = true;
                k = 0;
                at += (stems + 7) / 8;
                break;
            }
            case 10: case 29: {  // callsubr callgsubr
                if (k == 0) return n;
                const Index& ix = b == 10 ? local : gsubrs_;
                const double i = st[--k] + double(b == 10 ? lbias : gbias);
                Item s;
                if (!(i >= 0 && i < double(ix.count)) || depth == 16 || !item(ix, uint32_t(i), s)) return n;
                calls[depth++] = {at, end};
                at = s.at;
                end = s.at + s.len;
                break;
            }
            case 11:  // return
                if (depth == 0) return n;
                --depth;
                at = calls[depth].at;
                end = calls[depth].end;
                break;
            case 14:  // endchar
                return n;
            case 12: {
                if (at >= end) return n;
                const uint8_t e = p_[at++];
                auto pop = [&]() { return k > 0 ? st[--k] : 0.0; };
                auto push = [&](double v) {
                    if (k < 48) st[k++] = v;
                };
                switch (e) {
                    case 3: { const double y = pop(), x = pop(); push(x != 0 && y != 0); break; }  // and
                    case 4: { const double y = pop(), x = pop(); push(x != 0 || y != 0); break; }  // or
                    case 5: push(pop() == 0); break;                                               // not
                    case 9: push(std::fabs(pop())); break;                                         // abs
                    case 10: { const double y = pop(), x = pop(); push(x + y); break; }            // add
                    case 11: { const double y = pop(), x = pop(); push(x - y); break; }            // sub
                    case 12: { const double y = pop(), x = pop(); push(y != 0 ? x / y : 0); break; }  // div
                    case 14: push(-pop()); break;                                                  // neg
                    case 15: { const double y = pop(), x = pop(); push(x == y); break; }           // eq
                    case 18: pop(); break;                                                         // drop
                    case 20: { const double i = pop(), v = pop(); if (i >= 0 && i < 32) trans[int(i)] = v; break; }  // put
                    case 21: { const double i = pop(); push(i >= 0 && i < 32 ? trans[int(i)] : 0); break; }  // get
                    case 22: { const double v2 = pop(), v1 = pop(), s2 = pop(), s1 = pop(); push(v1 <= v2 ? s1 : s2); break; }  // ifelse
                    case 23: push(0.5); break;                                                     // random
                    case 24: { const double y = pop(), x = pop(); push(x * y); break; }            // mul
                    case 26: push(std::sqrt(std::fabs(pop()))); break;                             // sqrt
                    case 27: { const double v = pop(); push(v); push(v); break; }                  // dup
                    case 28: { const double y = pop(), x = pop(); push(y); push(x); break; }       // exch
                    case 29: {                                                                     // index
                        const double i = pop();
                        push(k > 0 ? st[k - 1 - (i >= 0 && i < k ? int(i) : 0)] : 0);
                        break;
                    }
                    case 30: {  // roll
                        const double j = pop(), m = pop();
                        const int cnt = int(m);
                        if (cnt > 0 && cnt <= k) {
                            double tmp[48];
                            const int sh = ((int(j) % cnt) + cnt) % cnt;
                            for (int t = 0; t < cnt; ++t) tmp[(t + sh) % cnt] = st[k - cnt + t];
                            std::memcpy(st + k - cnt, tmp, sizeof(double) * size_t(cnt));
                        }
                        break;
                    }
                    default: k = 0; break;  // dotsection, the flexes and the reserved ones
                }
                break;
            }
            default:  // the path operators and the reserved ones clear the stack
                k = 0;
                break;
        }
    }
}

}  // namespace leyenda::cff
