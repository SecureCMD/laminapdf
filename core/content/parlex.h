// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Very large page contents read ahead and split into tokens on several threads. A producer thread decodes the
// contents into chunks; workers each read one chunk from its first byte, as if a token started there, into
// operator groups (an operator with its operands). The interpreter uses a worker's groups from a position where
// its own reading and the worker's agree (the end of an operator, with no operands pending); elsewhere it reads
// the bytes itself until they agree again.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "syntax/object.h"

namespace leyenda {

class ContentProgress;
class Document;

// Compressed size from which a content stream is inflated in pieces rather than whole. Decoding whole
// (libdeflate) is about twice as fast as inflating in pieces (zlib); piping pays off when the whole decoded
// stream would cost more. On Apple systems that is early: the heap keeps freed large blocks, so each decoded
// stream of a few MB stays charged to the process. Elsewhere freed blocks go back to the system, and only
// very large streams are worth it.
#ifdef __APPLE__
inline constexpr size_t kContentPipeMin = size_t(1) << 20;
#else
inline constexpr size_t kContentPipeMin = size_t(8) << 20;
#endif

// Compressed size from which a piped content stream is also inflated on several threads.
inline constexpr size_t kContentParallelMin = size_t(32) << 20;

class ParallelLexer {
public:
    // An operand, of the kind in the parallel 'kinds' array, as the interpreter's (0 number, 1 name, 2 literal
    // string, 3 hex string, 4 array, 5 dictionary; 6 the span of a token longer than three characters that ends
    // a group). A span is an offset into the chunk's data and a length; an array is the index of its first
    // element and their count.
    union Tok {
        double n;
        uint64_t span;  // offset | length << 32
    };
    static Tok spanOf(size_t off, size_t len) {
        Tok t;
        t.span = uint64_t(off) | uint64_t(len) << 32;
        return t;
    }
    static uint32_t offOf(Tok t) { return uint32_t(t.span); }
    static uint32_t lenOf(Tok t) { return uint32_t(t.span >> 32); }
    struct Group {
        uint32_t end;   // position after the operator, from the chunk's start
        uint32_t op;    // packed name of an operator of up to three characters; 0: a longer token, toks[t0 + tn]
        uint32_t t0;    // operands: toks[t0, t0 + tn)
        uint8_t tn;
        uint8_t syntax; // stray delimiters before the operator
    };
    struct Chunk {
        uint64_t start = 0;    // position of data[0] in the contents
        size_t mainLen = 0;    // bytes that belong to this chunk; the rest of data is the next one's start
        std::vector<uint8_t> data;
        bool last = false;
        // the worker's reading
        std::vector<Group> groups;
        std::vector<Tok> toks, elems;
        std::vector<uint8_t> kinds, elemKinds;
        uint64_t endOf(const Group& g) const { return start + g.end; }
        bool complete = false;      // groups reach past the chunk's end (or the contents' end)
        bool trailing = false;      // last chunk: operands with no operator after them at the end
        std::atomic<bool> lexed{false};
    };

    // Whether contents (a page's or a form's) of this compressed size are worth it on this machine (mode: 0 automatic, 1 always,
    // 2 never).
    static bool wanted(uint64_t compressedSize, int mode);
    // Contents of fewer compressed bytes are read in smaller chunks (kMidChunk), so that there are some for
    // every thread.
    static constexpr uint64_t kLarge = uint64_t(4) << 20;
    static constexpr uint64_t kMid = uint64_t(256) << 10;  // from here on they are read on several threads
    static constexpr size_t kMidChunk = size_t(128) << 10;

    // 'progress', when given, records decoded positions against stored ones as the contents are decoded.
    // 'byteMode' as flateParallel's 'bytes', for the streams inflated on several threads.
    ParallelLexer(Document& doc, std::vector<const Stream*> streams, size_t chunkSize = 0,
                  ContentProgress* progress = nullptr, bool fastNumbers = false, bool byteMode = true);
    ~ParallelLexer();
    ParallelLexer(const ParallelLexer&) = delete;
    ParallelLexer& operator=(const ParallelLexer&) = delete;

    // The chunk whose own bytes hold position 'at', once read by its worker; null past the end of the contents.
    Chunk* chunkAt(uint64_t at);
    // The chunk after 'c', once read; null when 'c' is the last.
    Chunk* after(const Chunk* c);
    // Index of the first group to use when reading resumes at 'at' (a position where nothing is pending), or -1
    // when the worker's reading does not agree there.
    static long resumeAt(const Chunk& c, uint64_t at);
    // Without waiting: whether the worker's reading agrees at 'at' (false while that chunk is not read yet).
    bool agreesAt(uint64_t at);
    // Appends the contents' bytes from 'at' to 'out', up to 'want' of them (fewer at the end); false at the end.
    bool copy(uint64_t at, size_t want, std::vector<uint8_t>& out);
    // Whether the contents go on past 'at'.
    bool more(uint64_t at);
    // Chunks entirely before 'at' are no longer needed.
    void release(uint64_t at);
    // Stops the threads; the counters below are final then.
    void finish();

    double ms = 0;            // decoding time
    uint64_t bytes = 0;
    bool missing = false, damaged = false;
    bool cut = false;  // the rest of the contents was left out: past g_maxPageContent decoded bytes

    static constexpr size_t kChunk = size_t(1) << 20;
    static constexpr size_t kOverlap = size_t(64) << 10;  // of the next chunk's bytes, read to finish a group
    static constexpr int kExtraGroups = 16;               // groups read past the chunk's end, to meet the next

private:
    void produce();
    void work();
    static void lex(Chunk& c, size_t chunk, bool fastNumbers);
    Chunk* waitFor(size_t index, bool lexed);
    Chunk* find(uint64_t at, bool lexed);

    Document& doc_;
    std::vector<const Stream*> streams_;
    size_t chunkSize_;
    ContentProgress* progress_ = nullptr;
    bool fastNumbers_ = false;
    bool bytes_ = true;
    size_t overlap_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::unique_ptr<Chunk>> chunks_;  // from index first_
    size_t first_ = 0;      // index of chunks_.front()
    size_t produced_ = 0;   // chunks sealed so far
    size_t next_ = 0;       // next chunk for a worker
    size_t demand_ = 0;     // a chunk the interpreter waits for
    size_t reading_ = 0;    // the furthest chunk the interpreter has asked for
    size_t ahead_ = 0;      // chunks the producer may hold before the interpreter takes them
    bool done_ = false;     // the last chunk is sealed
    bool stop_ = false;
    std::thread producer_;
    std::vector<std::thread> workers_;
};

}  // namespace leyenda
