// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "content/parlex.h"
#include "cpu/thread_limit.h"


#include <algorithm>
#include <chrono>
#include <memory_resource>
#include <new>

#include "fastpath/fast_numbers.h"
#include "syntax/document.h"
#include "syntax/inflate_pipe.h"
#include "syntax/lexer.h"
#include "syntax/progress.h"

namespace leyenda {

namespace {

constexpr uint32_t pack(const uint8_t* s, size_t len) {
    uint32_t k = 0;
    for (size_t i = 0; i < len; ++i) k |= uint32_t(s[i]) << (8 * i);
    return k;
}

}  // namespace

bool ParallelLexer::wanted(uint64_t compressedSize, int mode) {
    if (mode == 2) return false;
    if (mode == 1) return true;
    // From some 100,000 operators, on a machine with cores to spare. Below, starting the threads takes what
    // they save.
    return compressedSize >= kMid && ThreadLimit::threads(4) >= 4;
}

ParallelLexer::ParallelLexer(Document& doc, std::vector<const Stream*> streams, size_t chunkSize,
                             ContentProgress* progress, bool fastNumbers, bool byteMode)
    : doc_(doc), streams_(std::move(streams)), chunkSize_(chunkSize ? chunkSize : kChunk), progress_(progress), fastNumbers_(fastNumbers), bytes_(byteMode),
      overlap_(std::min(kOverlap, chunkSize_)) {
    const unsigned hw = unsigned(ThreadLimit::threads(1024));
    const int n = int(std::clamp<unsigned>(hw > 2 ? hw - 2 : 1, 2, 6));  // the interpreter and the decoder go on
    ahead_ = size_t(n) + 2;  // what the workers need to keep ahead of the interpreter: each chunk holds its tokens
    for (int i = 0; i < n; ++i) workers_.emplace_back([this] { work(); });
    producer_ = std::thread([this, limit = ThreadLimit::current()] {
        const ThreadLimit keep(limit);
        // Out of memory (contents that inflate to more than the machine holds): the contents end where they got
        // to, as if cut short, rather than the process.
        try {
            produce();
        } catch (const std::bad_alloc&) {
            std::lock_guard<std::mutex> lk(mu_);
            damaged = true;
            done_ = true;
        }
        cv_.notify_all();
    });
}

ParallelLexer::~ParallelLexer() { finish(); }

void ParallelLexer::finish() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (producer_.joinable()) producer_.join();
    for (auto& t : workers_)
        if (t.joinable()) t.join();
}

void ParallelLexer::produce() {
    // Bytes decoded and not yet handed over are kept in 'pend' from 'off' (position 'pos' in the contents). A chunk
    // takes its own bytes and the next one's first; only those are copied.
    std::vector<uint8_t> pend, scratch;
    size_t off = 0;
    uint64_t pos = 0;
    uint64_t stored = 0;  // stored bytes of the streams before this one
    const size_t sealAt = chunkSize_ + overlap_;
    auto seal = [&](bool last) {
        auto c = std::make_unique<Chunk>();
        c->start = pos;
        if (last) {
            c->data.assign(pend.begin() + long(off), pend.end());
            c->mainLen = c->data.size();
            c->last = true;
        } else {
            c->data.assign(pend.begin() + long(off), pend.begin() + long(off + sealAt));
            c->mainLen = chunkSize_;
            off += chunkSize_;
            pos += chunkSize_;
            if (off >= (size_t(4) << 20) && off * 2 >= pend.size()) {
                pend.erase(pend.begin(), pend.begin() + long(off));
                off = 0;
            }
        }
        std::unique_lock<std::mutex> lk(mu_);
        // Not too far ahead of where the interpreter reads (it may keep chunks before that: see release),
        // unless it waits for a chunk further on.
        cv_.wait(lk, [&] { return stop_ || produced_ < std::max(first_, reading_) + ahead_ || produced_ <= demand_; });
        if (stop_) return false;
        chunks_.push_back(std::move(c));
        ++produced_;
        if (last) done_ = true;
        lk.unlock();
        cv_.notify_all();
        return true;
    };
    for (const Stream* s : streams_) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) return;
        }
        if (!s) {
            missing = true;
            continue;
        }
        if (bytes >= g_maxPageContent) {  // past the page's budget: the contents end here
            cut = true;
            break;
        }
        auto t0 = std::chrono::steady_clock::now();
        auto took = [&] {
            const auto t1 = std::chrono::steady_clock::now();
            ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
            t0 = t1;
        };
        std::unique_ptr<InflatePipe> pipe;
        // Very large streams are also inflated on several threads: one inflating thread would hold back the
        // workers that split the text into tokens.
        if (s->len >= kContentPipeMin) pipe = InflatePipe::open(doc_, s, s->len >= kContentParallelMin, bytes_);
        if (progress_) progress_->add(bytes, stored);
        if (pipe) {
            size_t piped = 0;  // of this stream: no more than a stream decoded whole gives (kMaxDecoded)
            for (;;) {
                const size_t at = pend.size();
                const uint64_t left = g_maxPageContent - std::min(bytes, g_maxPageContent);
                const size_t room =
                    size_t(std::min<uint64_t>({uint64_t(InflatePipe::kPiece), uint64_t(kMaxDecoded - piped), left}));
                pend.resize(at + room);
                const size_t got = pipe->read(pend.data() + at, room);
                pend.resize(at + got);
                bytes += got;
                piped += got;
                if (progress_) progress_->add(bytes, stored + std::min<uint64_t>(s->len, pipe->inputAt()));
                took();
                while (pend.size() - off >= sealAt)
                    if (!seal(false)) return;
                t0 = std::chrono::steady_clock::now();
                if (piped >= kMaxDecoded) {  // decoded size limit, as for whole streams
                    damaged = true;
                    break;
                }
                if (got < room) break;
                if (bytes >= g_maxPageContent) {  // past the page's budget: the contents end here
                    cut = true;
                    break;
                }
            }
        } else {
            bool dmg = false;
            doc_.decode(s, scratch, true, &dmg);
            if (dmg) damaged = true;
            pend.insert(pend.end(), scratch.begin(), scratch.end());
            bytes += scratch.size();
        }
        pend.push_back('\n');  // streams are separated as if by white space
        bytes += 1;
        stored += s->len;
        if (progress_) progress_->add(bytes, stored);
        took();
        while (pend.size() - off >= sealAt)
            if (!seal(false)) return;
    }
    seal(true);
}

void ParallelLexer::work() {
    for (;;) {
        Chunk* c = nullptr;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return stop_ || next_ < produced_; });
            if (stop_) return;
            c = chunks_[next_ - first_].get();
            ++next_;
        }
        lex(*c, chunkSize_, fastNumbers_);
        c->lexed.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk(mu_);  // so that a waiter cannot miss the notification
        cv_.notify_all();
    }
}

// The interpreter's lexer (Interp::lex), producing groups instead of running them. A group is kept only when
// every byte it reads is in the chunk's data (otherwise the token might be cut); the reading stops at an inline
// image, which the interpreter reads itself.
void ParallelLexer::lex(Chunk& ch, size_t, bool fastNumbers) {
    const uint8_t* base = ch.data.data();
    const uint8_t* end = base + ch.data.size();
    const uint8_t* mainEnd = base + ch.mainLen;
    const bool final = ch.last;
    std::pmr::monotonic_buffer_resource arena(size_t(1) << 14);
    const uint8_t* p = base;
    uint32_t t0 = 0;
    int nops = 0;
    int syntax = 0;
    int extra = 0;
    auto tok = [&](Tok t, uint8_t k) {
        ch.toks.push_back(t);
        ch.kinds.push_back(k);
    };
    auto elem = [&](Tok t, uint8_t k) {
        ch.elems.push_back(t);
        ch.elemKinds.push_back(k);
    };
    auto span = [&](const uint8_t* s, const uint8_t* e) { return spanOf(size_t(s - base), size_t(e - s)); };
    auto number = [](double v) {
        Tok t;
        t.n = v;
        return t;
    };
    // drop the group being read
    auto incomplete = [&] {
        ch.toks.resize(t0);
        ch.kinds.resize(t0);
    };
    for (;;) {
        if (p >= end) {
            if (!final) return incomplete();
            ch.complete = true;
            ch.trailing = nops > 0;
            return;
        }
        const uint8_t c = *p;
        if (isWs(c)) {
            ++p;
            continue;
        }
        if (unsigned(c - '0') < 10 || c == '-' || c == '+' || c == '.') {
            if (double v; fastNumbers && fastpath::plainNumber(p, end, v)) {
                if (nops < 64) {
                    tok(number(v), 0);
                    ++nops;
                }
                continue;
            }
            bool isInt;
            int64_t iv;
            const uint8_t* const at = p;
            const double v = parseNumber(p, end, isInt, iv);
            if (malformedNumber(at, p, end)) [[unlikely]] {  // run into other characters: an operator token (below)
                p = at;
            } else {
                if (nops < 64) {
                    tok(number(v), 0);
                    ++nops;
                }
                continue;
            }
        }
        switch (c) {
            case '/': {
                const uint8_t* s = ++p;
                while (p < end && isRegular(*p)) ++p;
                if (nops < 64) {
                    tok(span(s, p), 1);
                    ++nops;
                }
                continue;
            }
            case '(': {
                const uint8_t* s = ++p;
                int d = 1;
                while (p < end) {
                    if (*p == '\\') {
                        p += 2;
                        continue;
                    }
                    if (*p == '(') ++d;
                    else if (*p == ')' && --d == 0) break;
                    ++p;
                }
                if (nops < 64) {
                    tok(span(s, std::min(p, end)), 2);
                    ++nops;
                }
                if (p < end) ++p;
                continue;
            }
            case '<': {
                if (p + 1 < end && p[1] == '<') {
                    Parser ps{p, end, &arena};
                    ps.parse();
                    if (nops < 64) {
                        tok(span(p, std::min(ps.p, end)), 5);
                        ++nops;
                    }
                    p = ps.p;
                    continue;
                }
                const uint8_t* s = ++p;
                while (p < end && *p != '>') ++p;
                if (nops < 64) {
                    tok(span(s, p), 3);
                    ++nops;
                }
                if (p < end) ++p;
                continue;
            }
            case '[': {
                ++p;
                const uint32_t a0 = uint32_t(ch.elems.size());
                while (p < end && *p != ']') {
                    const uint8_t e = *p;
                    if (isWs(e)) {
                        ++p;
                    } else if (unsigned(e - '0') < 10 || e == '-' || e == '+' || e == '.') {
                        bool isInt;
                        int64_t iv;
                        elem(number(parseNumber(p, end, isInt, iv)), 0);
                    } else if (e == '(') {
                        const uint8_t* s = ++p;
                        int d = 1;
                        while (p < end) {
                            if (*p == '\\') {
                                p += 2;
                                continue;
                            }
                            if (*p == '(') ++d;
                            else if (*p == ')' && --d == 0) break;
                            ++p;
                        }
                        elem(span(s, std::min(p, end)), 2);
                        if (p < end) ++p;
                    } else if (e == '<') {
                        const uint8_t* s = ++p;
                        while (p < end && *p != '>') ++p;
                        elem(span(s, p), 3);
                        if (p < end) ++p;
                    } else if (e == '/') {
                        const uint8_t* s = ++p;
                        while (p < end && isRegular(*p)) ++p;
                        elem(span(s, p), 1);
                    } else if (e == '%') {
                        while (p < end && *p != '\n' && *p != '\r') ++p;
                    } else {
                        ++p;
                    }
                }
                if (p < end) ++p;
                if (nops < 64) {
                    tok(spanOf(a0, ch.elems.size() - a0), 4);
                    ++nops;
                }
                continue;
            }
            case '%':
                while (p < end && *p != '\n' && *p != '\r') ++p;
                continue;
            case ']':
            case '>':
            case '{':
            case '}':
            case ')':
                ++p;
                ++syntax;
                continue;
            default:
                break;
        }
        const uint8_t* s = p;
        while (p < end && isRegular(*p)) ++p;
        if (p >= end && !final) return incomplete();  // the operator may go on
        const size_t len = size_t(p - s);
        if (len == 0) {
            ++p;
            continue;
        }
        Group g{};
        g.end = uint32_t(p - base);
        g.t0 = t0;
        g.tn = uint8_t(nops);
        g.syntax = uint8_t(std::min(syntax, 255));
        if (len <= 3) {
            g.op = pack(s, len);
            if (g.op == pack(reinterpret_cast<const uint8_t*>("BI"), 2)) return incomplete();
        } else {
            tok(span(s, p), 6);
        }
        ch.groups.push_back(g);
        t0 = uint32_t(ch.toks.size());
        nops = 0;
        syntax = 0;
        if (p >= mainEnd) {
            if (final && p >= end) {
                ch.complete = true;
                return;
            }
            ch.complete = true;
            if (++extra >= kExtraGroups) return;
        }
    }
}

ParallelLexer::Chunk* ParallelLexer::waitFor(size_t index, bool lexed) {
    std::unique_lock<std::mutex> lk(mu_);
    if (index > reading_) {
        reading_ = index;
        cv_.notify_all();
    }
    if (index > demand_ && index >= produced_) {
        demand_ = index;
        cv_.notify_all();
    }
    cv_.wait(lk, [&] {
        if (stop_) return true;
        if (index >= produced_) return done_;
        return !lexed || chunks_[index - first_]->lexed.load(std::memory_order_acquire);
    });
    if (stop_ || index >= produced_ || index < first_) return nullptr;
    return chunks_[index - first_].get();
}

// Every chunk but the last holds chunkSize_ bytes of its own, so the chunk of a position is found directly; the
// last may hold more.
ParallelLexer::Chunk* ParallelLexer::find(uint64_t at, bool lexed) {
    size_t i = std::max(first_, size_t(at / chunkSize_));
    Chunk* c = waitFor(i, false);
    if (!c) {  // past the last chunk's start
        size_t last;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_ || !done_ || produced_ == 0 || produced_ - 1 < first_) return nullptr;
            last = produced_ - 1;
        }
        i = last;
        c = waitFor(i, false);
        if (!c) return nullptr;
    }
    if (at < c->start || at >= c->start + (c->last ? c->data.size() : c->mainLen)) return nullptr;
    return lexed ? waitFor(i, true) : c;
}

ParallelLexer::Chunk* ParallelLexer::chunkAt(uint64_t at) { return find(at, true); }

ParallelLexer::Chunk* ParallelLexer::after(const Chunk* c) {
    if (c->last) return nullptr;
    size_t i;
    {
        std::lock_guard<std::mutex> lk(mu_);
        i = first_;
        while (i - first_ < chunks_.size() && chunks_[i - first_].get() != c) ++i;
    }
    return waitFor(i + 1, true);
}

long ParallelLexer::resumeAt(const Chunk& c, uint64_t at) {
    if (at == c.start) return 0;
    if (at < c.start || at - c.start > UINT32_MAX) return -1;
    const uint32_t rel = uint32_t(at - c.start);
    auto it = std::lower_bound(c.groups.begin(), c.groups.end(), rel,
                               [](const Group& g, uint32_t a) { return g.end < a; });
    if (it == c.groups.end() || it->end != rel) return -1;
    return long(it - c.groups.begin()) + 1;
}

bool ParallelLexer::agreesAt(uint64_t at) {
    std::lock_guard<std::mutex> lk(mu_);
    const size_t i = size_t(at / chunkSize_);
    if (i < first_ || i - first_ >= chunks_.size()) return false;
    const Chunk& c = *chunks_[i - first_];
    if (at >= c.start + c.mainLen || !c.lexed.load(std::memory_order_acquire)) return false;
    return resumeAt(c, at) >= 0;
}

bool ParallelLexer::copy(uint64_t at, size_t want, std::vector<uint8_t>& out) {
    const size_t before = out.size();
    while (out.size() - before < want) {
        Chunk* c = find(at, false);
        if (!c) break;
        // Several chunks at a time: their data goes on with the next ones' bytes.
        const uint64_t cEnd = c->start + c->data.size();
        const size_t from = size_t(at - c->start);
        const size_t n = std::min(want - (out.size() - before), size_t(cEnd - at));
        out.insert(out.end(), c->data.begin() + long(from), c->data.begin() + long(from + n));
        at += n;
        if (c->last && at >= cEnd) break;
    }
    return out.size() > before;
}

bool ParallelLexer::more(uint64_t at) { return find(at, false) != nullptr; }

void ParallelLexer::release(uint64_t at) {
    std::lock_guard<std::mutex> lk(mu_);
    bool freed = false;
    while (!chunks_.empty() && !chunks_.front()->last && chunks_.front()->start + chunks_.front()->data.size() <= at &&
           next_ > first_ && chunks_.front()->lexed.load(std::memory_order_acquire)) {
        chunks_.pop_front();
        ++first_;
        freed = true;
    }
    if (freed) cv_.notify_all();
}

}  // namespace leyenda
