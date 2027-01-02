// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Content stream interpreter producing a display list (see interpreter.h).
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "content/interpreter.h"
#include "cpu/thread_limit.h"
#include "content/far_path.h"
#include "fastpath/fast_lattice.h"
#include "fastpath/fast_mask_clips.h"
#include "fastpath/fast_patches.h"
#include "cpu/big_stack.h"
#include "cpu/per_thread.h"
#include "content/parlex.h"
#include "text/text.h"
#include "displaylist/display_list.h"
#include "fastpath/fast_fill_run.h"
#include "fastpath/fast_scan_run.h"
#include "fastpath/fast_shape_run.h"
#include "function/fast_calculator.h"
#include "function/function.h"
#include "color/cmyk.h"
#include "color/color.h"
#include "font/font.h"
#include "image/image.h"
#include "nav/nav.h"
#include "nav/synth.h"
#include "syntax/filters.h"
#include "syntax/inflate_pipe.h"
#include "syntax/lexer.h"
#include "syntax/progress.h"

#if defined(_MSC_VER)
#define LEYENDA_NOINLINE __declspec(noinline)
#define LEYENDA_ALWAYS_INLINE __forceinline
#else
#define LEYENDA_NOINLINE __attribute__((noinline))
#define LEYENDA_ALWAYS_INLINE inline __attribute__((always_inline))
#endif

namespace leyenda {

// Compressed size from which a mesh shading stream is inflated as it is read rather than whole.
constexpr size_t kMeshPipeMin = size_t(8) << 20;
constexpr size_t kSplitVertices = size_t(1) << 12;  // lattice vertices from which they are read on several threads
constexpr size_t kMaxLatticeVertices = size_t(1) << 25;  // lattice vertices (type 5): 400 MB with its levels

bool g_lexOnly = false;
int g_parLexMode = 0;       // parallel lexing of large page contents: 0 automatic, 1 always, 2 never
size_t g_parLexChunk = 0;   // its chunk size (0: the default; small in tests)
uint64_t g_maxPageContent = kMaxPageContent;
uint64_t g_maxPageOps = kMaxPageOps;
uint64_t g_maxPageSaves = kMaxPageSaves;
int g_parInterpMode = 0;     // interpreting its segments on other threads: 0 automatic, 1 always (2+ threads), 2 never
uint32_t g_parInterpOps = 0; // operators per segment (0: the default; small in tests)

// The streams of a page's contents, decoded one at a time. Buffers stay alive while operands read from them
// are still pending (the next stream may hold their operator); otherwise the last one is reused.
// A large Flate stream is not decoded whole: a helper thread inflates it in pieces while the interpreter reads
// it through a window (partial() / refill()), so neither its decoded size nor its decoding time add up.
class ContentChain {
public:
    static constexpr size_t kPiece = InflatePipe::kPiece;  // window step
    static constexpr size_t kMargin = size_t(1) << 18;    // bytes ahead of the reader before the window moves on
    static constexpr size_t kPipeMin = kContentPipeMin;  // compressed size from which a stream is piped

    template <class V>
    ContentChain(Document& doc, const V* arr, const Stream* single) : doc_(doc), single_(single) {
        if (arr)
            for (const Obj& o : *arr) items_.push_back(&o);
        join_ = items_.size() > 1;
    }
    ~ContentChain() { stopPipe(); }

    LEYENDA_NOINLINE bool next(const uint8_t*& p, size_t& n, bool pending) {
        stopPipe();
        if (!pending && !keep_.empty()) {
            spare_.swap(keep_.back());
            keep_.clear();
        }
        for (;;) {
            if (bytes >= g_maxPageContent && (single_ || i_ < items_.size())) {  // past the page's budget
                cut = true;
                return false;
            }
            const Stream* s = nullptr;
            if (single_) {
                s = single_;
                single_ = nullptr;
            } else if (i_ < items_.size()) {
                Obj so = doc_.resolve(*items_[i_++]);
                if (so.t != ObjType::Strm) {
                    missing = true;
                    continue;
                }
                s = so.s;
            } else {
                return false;
            }
            auto t0 = std::chrono::steady_clock::now();
            std::vector<uint8_t> b;
            b.swap(spare_);
            b.clear();
            winStart_ = bytes;
            if (s->len >= kPipeMin && (pipe_ = InflatePipe::open(doc_, s))) {
                pipeEnd_ = false;
                piped_ = 0;
                startStream(s->len);
                fill(b, kPiece);
            } else {
                bool dmg = false;
                startStream(s->len);
                doc_.decode(s, b, true, &dmg);
                damaged |= dmg;
                b.push_back('\n');  // streams are separated as if by white space
                bytes += b.size();
                endStream();
            }
            ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            keep_.push_back(std::move(b));
            p = keep_.back().data();
            n = keep_.back().size();
            return true;
        }
    }
    // More of the contents are still to come: of the current stream, or the streams after it. The streams of a
    // page are read as one, separated by white space: a token may go on from one into the next.
    bool partial() const { return (pipe_ != nullptr && !pipeEnd_) || (join_ && i_ < items_.size()); }
    // Moves the unread part of the window, from 'from' (<= p) on, to a new window holding at least 'want' bytes
    // past p (fewer at the end of the stream); returns from, p and end rebased onto it. (Pointers go in and out
    // by value: the lexer's position must not have its address taken, or it is kept in memory.)
    struct Window { const uint8_t *from, *p, *end; };
    LEYENDA_NOINLINE Window refill(const uint8_t* from, const uint8_t* p, const uint8_t* end, size_t want,
                                  bool pending) {
        auto t0 = std::chrono::steady_clock::now();
        const uint64_t shift = uint64_t(from - keep_.back().data());
        std::vector<uint8_t> b;
        b.swap(spare_);
        b.assign(from, end);
        const size_t at = size_t(p - from);
        fill(b, at + want);
        if (!pending) {  // nothing points into the old windows any more
            spare_.swap(keep_.back());
            keep_.clear();
        }
        keep_.push_back(std::move(b));
        winStart_ += shift;
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const uint8_t* nf = keep_.back().data();
        return {nf, nf + at, nf + keep_.back().size()};
    }
    // Position in the decoded contents of 'p', a position in the current window.
    uint64_t at(const uint8_t* p) const { return keep_.empty() ? 0 : winStart_ + uint64_t(p - keep_.back().data()); }
    // Records decoded positions against stored ones in 'pr' as the contents are decoded.
    void track(ContentProgress* pr) { prog_ = pr; }
    double ms = 0;
    uint64_t bytes = 0;
    bool missing = false;  // a stream of the contents array is missing
    bool damaged = false;  // a stream's data is damaged
    bool cut = false;      // the rest of the contents was left out: past g_maxPageContent decoded bytes

private:
    // Appends pieces to b until it holds 'want' bytes or the contents end (each stream followed by the
    // separating space).
    void fill(std::vector<uint8_t>& b, size_t want) {
        while (b.size() < want && partial()) {
            if (bytes >= g_maxPageContent) {  // past the page's budget: the contents end here
                cut = true;
                stopPipe();
                single_ = nullptr;
                i_ = items_.size();
                b.push_back('\n');
                bytes += 1;
                break;
            }
            if (!pipe_ || pipeEnd_) {  // the next stream
                stopPipe();
                Obj so = doc_.resolve(*items_[i_++]);
                if (so.t != ObjType::Strm) {
                    missing = true;
                    continue;
                }
                if (so.s->len >= kPipeMin && (pipe_ = InflatePipe::open(doc_, so.s))) {
                    piped_ = 0;
                    startStream(so.s->len);
                    continue;
                }
                const size_t at = b.size();
                bool dmg = false;
                startStream(so.s->len);
                doc_.decode(so.s, scratch_, true, &dmg);
                damaged |= dmg;
                if (scratch_.size() > b.size()) {  // the larger buffer goes on; the smaller one is kept for reuse
                    scratch_.insert(scratch_.begin(), b.begin(), b.end());
                    b.swap(scratch_);
                } else {
                    b.insert(b.end(), scratch_.begin(), scratch_.end());
                }
                b.push_back('\n');
                bytes += b.size() - at;
                endStream();
                continue;
            }
            const size_t at = b.size();
            const size_t room = size_t(std::min<uint64_t>({uint64_t(want - at), uint64_t(kMaxDecoded - piped_),
                                                            g_maxPageContent - std::min(bytes, g_maxPageContent)}));
            b.resize(at + room);
            const size_t got = room ? pipe_->read(b.data() + at, room) : 0;
            b.resize(at + got);
            bytes += got;
            piped_ += got;
            if (prog_) prog_->add(bytes, stored_ + std::min<uint64_t>(storedLen_, pipe_->inputAt()));
            if (piped_ >= kMaxDecoded) damaged = true;  // decoded size limit, as for whole streams
            if (got < room || piped_ >= kMaxDecoded) {  // end of the stream
                pipeEnd_ = true;
                b.push_back('\n');
                bytes += 1;
                endStream();
            }
        }
    }
    void stopPipe() {
        pipe_.reset();
        pipeEnd_ = false;
    }
    // A stream of 'len' stored bytes starts at the decoded position 'bytes', and ends there.
    void startStream(uint64_t len) {
        storedLen_ = len;
        if (prog_) prog_->add(bytes, stored_);
    }
    void endStream() {
        stored_ += storedLen_;
        storedLen_ = 0;
        if (prog_) prog_->add(bytes, stored_);
    }

    Document& doc_;
    const Stream* single_;
    std::vector<const Obj*> items_;
    size_t i_ = 0;
    std::vector<std::vector<uint8_t>> keep_;
    std::vector<uint8_t> spare_, scratch_;
    std::unique_ptr<InflatePipe> pipe_;
    bool join_ = false;  // several streams
    bool pipeEnd_ = false;
    size_t piped_ = 0;  // bytes read from the pipe's stream
    ContentProgress* prog_ = nullptr;
    uint64_t winStart_ = 0;                // decoded position of the current window's first byte
    uint64_t stored_ = 0, storedLen_ = 0;  // stored bytes of the streams before this one; this one's
};

// The page contents read in parallel (ParallelLexer), seen by the interpreter's own lexer where it reads them
// itself: a window over the contents from a position, moved on as ContentChain's is.
class ParWindow {
public:
    static constexpr size_t kPiece = ContentChain::kPiece;
    static constexpr size_t kMargin = ContentChain::kMargin;
    explicit ParWindow(ParallelLexer& pl) : pl_(pl) {}

    // A window from position 'at'; false at the end of the contents.
    bool start(uint64_t at, const uint8_t*& p, const uint8_t*& end) {
        keep_.clear();
        std::vector<uint8_t> b;
        if (!pl_.copy(at, kPiece, b)) return false;
        base_ = at;
        keep_.push_back(std::move(b));
        p = keep_.back().data();
        end = p + keep_.back().size();
        return true;
    }
    bool partial() const { return pl_.more(base_ + keep_.back().size()); }
    using Window = ContentChain::Window;
    Window refill(const uint8_t* from, const uint8_t* p, const uint8_t* end, size_t want, bool pending) {
        std::vector<uint8_t> b(from, end);
        const size_t at = size_t(p - from);
        const uint64_t nb = base_ + uint64_t(from - keep_.back().data());
        if (b.size() < at + want) pl_.copy(nb + b.size(), at + want - b.size(), b);
        if (!pending) keep_.clear();
        pl_.release(nb);  // chunks before the window are read
        keep_.push_back(std::move(b));
        base_ = nb;
        const uint8_t* nf = keep_.back().data();
        return {nf, nf + at, nf + keep_.back().size()};
    }
    uint64_t at(const uint8_t* p) const { return base_ + uint64_t(p - keep_.back().data()); }
    // Whether the workers' reading agrees at p (the interpreter can use it from there).
    bool agrees(const uint8_t* p) { return pl_.agreesAt(at(p)); }

private:
    ParallelLexer& pl_;
    uint64_t base_ = 0;
    std::vector<std::vector<uint8_t>> keep_;
};

std::string droppedNames(uint32_t dropped) {
    static const char* const kNames[] = {"mesh-size",  "shading-count", "dash-count",   "form-depth",
                                         "mask-depth", "pattern-depth", "group-depth",
                                         "content-size"};
    std::string out;
    for (size_t i = 0; i < sizeof kNames / sizeof kNames[0]; ++i)
        if (dropped & (1u << i)) {
            if (!out.empty()) out += ',';
            out += kNames[i];
        }
    return out;
}

uint64_t PageDL::expandedSegments(size_t dl, int depth) const {
    if (depth > 64 || dl >= dls.size()) return 0;  // as deep as forms nest
    uint64_t n = 0;
    const DL& d = dls[dl];
    for (const Cmd& c : d.cmds) {
        if (c.op == Op::Path) {
            PathScratch& ps = perThread<PathScratch>([] {});
            PathData pd = pathData(d, c, ps);
            for (uint32_t i = 0; i < c.b; ++i) {
                Verb v = Verb(pd.verbs[i]);
                n += (v == Verb::Line || v == Verb::Cubic);
            }
        } else if (c.op == Op::Instance) {
            n += expandedSegments(c.b, depth + 1);
        }
    }
    return n;
}

namespace {

// The current position in the machine stack (not a local's address, which a sanitizer may keep elsewhere).
#if defined(_MSC_VER) && !defined(__clang__)
inline const char* interpStackHere() { return static_cast<const char*>(_AddressOfReturnAddress()); }
#else
inline const char* interpStackHere() { return static_cast<const char*>(__builtin_frame_address(0)); }
#endif

constexpr uint32_t K(const char* s) {
    uint32_t k = 0;
    for (int i = 0; i < 3 && s[i]; ++i) k |= uint32_t(uint8_t(s[i])) << (8 * i);
    return k;
}

inline uint32_t packRGBA(double r, double g, double b, double a) {
    auto c = [](double v) { return uint32_t(std::clamp(v == v ? v : 0.0, 0.0, 1.0) * 255.0 + 0.5); };
    return c(r) | c(g) << 8 | c(b) << 16 | c(a) << 24;
}

struct FontInfo {
    const Dict* dict = nullptr;  // the font dictionary
    bool cid = false;
    FontProgram* prog = nullptr;
    uint16_t pageIdx = 0;
    int textFont = -1;  // index in the TextSink
    // Per-page code -> slot cache (no locking, no FreeType on the hot path).
    int32_t slot8[256];
    mutable float adv8[256];
    std::unordered_map<uint32_t, uint16_t> slotCid;
    FontInfo() {
        std::fill(std::begin(slot8), std::end(slot8), -1);
        std::fill(std::begin(adv8), std::end(adv8), -1.f);
    }
    uint16_t slot(uint32_t code, float w) {
        if (!cid && code < 256) {
            if (slot8[code] < 0) slot8[code] = prog->slotFor(code, w);
            return uint16_t(slot8[code]);
        }
        auto it = slotCid.find(code);
        if (it != slotCid.end()) return it->second;
        uint16_t sl = prog->slotFor(code, w);
        slotCid.emplace(code, sl);
        return sl;
    }
    int firstChar = 0;
    std::vector<float> widths;
    float dw = 1000;
    float missing = 0;
    float scale = 1;  // Type3 FontMatrix factor
    // Type 3 fonts: glyphs are content streams (9.6.4).
    struct Type3 {
        const Dict* procs = nullptr;  // CharProcs
        const Dict* res = nullptr;    // the font's Resources, else those of the page
        Mat m{0.001, 0, 0, 0.001, 0, 0};
        double box[4] = {0, 0, 0, 0};
        bool hasBox = false;
    };
    std::shared_ptr<const Type3> t3;  // shared by the copies made for other threads
    std::unordered_map<uint32_t, float> cidW;
    // Vertical writing (9.7.4.3): DW2 and W2 give each CID's vertical advance w1 and position vector (vx, vy).
    bool vertical = false;
    float dw2vy = 880, dw2w1 = -1000;
    struct VMetrics { float w1, vx, vy; };
    std::unordered_map<uint32_t, VMetrics> cidW2;
    VMetrics vmetrics(uint32_t c, float w0) const {
        auto it = cidW2.find(c);
        return it != cidW2.end() ? it->second : VMetrics{dw2w1, w0 * 0.5f, dw2vy};
    }
    float width(uint32_t code) const {
        if (cid) {
            auto it = cidW.find(code);
            return it == cidW.end() ? dw : it->second;
        }
        int i = int(code) - firstChar;
        if (i >= 0 && i < int(widths.size())) return widths[size_t(i)] * scale;
        if (widths.empty() && prog && code < 256) {  // no Widths (standard fonts): the font program's own
            if (adv8[code] < 0) adv8[code] = prog->advance(code);
            if (adv8[code] > 0) return adv8[code];
        }
        return widths.empty() ? 500 : missing * scale;
    }
};


// A clip pushed above a soft mask, kept to be pushed again (replaceBuriedMask).
struct ClipPath {
    std::vector<uint8_t> verbs;
    std::vector<float> pts;
};
struct ClipCopy {
    uint32_t gen = 0;  // when it was pushed: newer than the soft mask's to be of use
    uint8_t flags = 0;
    uint16_t ocg = 0;
    float box[4] = {0, 0, 0, 0};
    std::shared_ptr<const ClipPath> path;  // shared by the copies of one clip
    // Where the path was last written into a DL's raw geometry (DL::raw then, verb and point offsets): pushed
    // again while that still stands, it refers to those points instead of adding them again.
    uint64_t raw = 0;
    uint32_t v0 = 0, p0 = 0;
};
using MaskClipCopies = MaskClips<ClipCopy, ClipPath>;
struct ClipRebuild {
    int from = 0;              // the clip depth to pop to
    Cmd smask{};               // then this soft mask (at from + 1)
    std::vector<ClipCopy> clips;  // and these
};

// The lengths of a dash array as set, in user space: never changed once made, and shared by every state that has them.
struct DashLengths {
    std::vector<float> len;  // normalized: even count, sum > 0
    double period = 0;       // their sum
    uint64_t id = 0;         // its own, never used again: tells long arrays apart without reading them
};
using DashRef = std::shared_ptr<const DashLengths>;

struct GState {
    Mat ctm;
    Paint paint;
    float lineWidthUser = 1;
    DashRef dashUser;  // user-space dash array (null: solid) and phase
    float dashPhaseUser = 0;
    CSInfo* fillCS = nullptr;
    CSInfo* strokeCS = nullptr;
    double fillAlpha = 1, strokeAlpha = 1;
    // Overprint (11.7.4.5): OP, op and OPM, and (drawing a separation) the planes the current colours paint,
    // for overprint mode 0 and 1.
    bool opFill = false, opStroke = false;
    uint8_t opm = 0;
    bool tk = true;  // text knockout (TK)
    uint64_t fillInks[2] = {0xf, 0xf}, strokeInks[2] = {0xf, 0xf};  // the initial colour, DeviceGray black
    // Overprint test (any page): the inks the colours mark (nonzero), and those they leave as they are when
    // overprinted, for overprint mode 0 and 1.
    uint64_t fillMarks = 8, strokeMarks = 8;
    uint64_t fillLeaves[2] = {~uint64_t(0xf), ~uint64_t(0xf)}, strokeLeaves[2] = {~uint64_t(0xf), ~uint64_t(0xf)};
    // Rendering intent (ri, /RI; as CmykGrid::fromRGB). Drawing a plane, it picks how colour becomes ink, and the
    // colours' components (up to 4; count 0: not kept) let a later ri convert them again. Until one is set:
    // perceptual, as inks are turned back into colour.
    uint8_t intent = 0;
    uint8_t fillN = 0, strokeN = 0;
    float fillV[4] = {0, 0, 0, 0}, strokeV[4] = {0, 0, 0, 0};
    uint16_t ocgBase = 0;  // optional content inherited by an inlined form (marked content does not follow q/Q)
    bool fillPattern = false, strokePattern = false;
    int clipDepth = 0;
    int clipLevel = 0;   // clipDepth at the last q (or the start of the content)
    int smaskDepth = 0;  // clipDepth at which the active soft-mask clip was pushed (0: none)
    Cmd smaskCmd{};      // that clip, to push again
    uint32_t smaskGen = 0;  // when it was pushed (ClipCopy::gen)
    // Saved by q, then made stale by a soft mask replaced under later clips (replaceBuriedMask): the clips this
    // state had from clipDepth 'from' up, pushed again at its Q.
    std::shared_ptr<const ClipRebuild> rebuild;
    float tc = 0, tw = 0, th = 1, tl = 0, ts = 0, fs = 0;
    int tr = 0;
    FontInfo* font = nullptr;
};

struct Operand {
    uint8_t k;  // 0 num, 1 name, 2 str, 3 hex, 4 arr, 5 dict, 6 other
    double n;
    std::string_view s;
    uint32_t a0, an;
    Obj obj;
};


class Interp {
    friend class fastpath::ShapeRun;
    friend class fastpath::ScanRun;
    friend class fastpath::FillRun;
public:
    Interp(Document& doc, PageDL& out, const InterpOptions& opt) : doc_(doc), out_(out), opt_(opt), tmp_(1 << 16) {
        if (opt.color) color_ = opt.color;
        else { ownColor_ = std::make_shared<ColorStore>(doc); color_ = ownColor_.get(); }
        images_ = opt.images;
        plane_ = color_->planeIndex();
        if (plane_ >= 0) spots_ = color_->spots();
        if (plane_ >= 0) inkStore_ = color_;
    }

    bool cancelled() const { return cancelled_ && !spent_; }

    void runPage(const Page& pg) {
        out_.dls.emplace_back();
        {   // box frame: the page box with a full page of margin on every side
            double w = pg.box[2] - pg.box[0], h = pg.box[3] - pg.box[1];
            out_.dls[0].setFrame(pg.box[0] - w, pg.box[1] - h, pg.box[2] + w, pg.box[3] + h);
            pageFrame_[0] = pg.box[0] - w; pageFrame_[1] = pg.box[1] - h;
            pageFrame_[2] = pg.box[2] + w; pageFrame_[3] = pg.box[3] + h;
        }
        Mat ctm;  // DL space = PDF user space of the page (y up)
        if (const Obj* g = pg.dict->get("Group")) {
            const Dict* gd = doc_.dictOf(*g);
            cmykSpace_ = cmykGroup(gd, false);
            if (const Obj* cso = cmykSpace_ && plane_ < 0 ? gd->get("CS") : nullptr) {
                const CSInfo* ci = color_->resolve(*cso);
                out_.cmykBlendGrid = ColorStore::profileGrid(ci);
                out_.cmykBlendKey = ColorStore::profileKey(ci);
            }
        }
        runContents(pg, ctm);
        out_.annotFrom = uint32_t(out_.dls[0].cmds.size());
        if (opt_.annotations) runAnnotations(pg, ctm);
        drainTiles();
        blendPatterns();
        if (opt_.progress && !cancelled_) opt_.progress->report(kStageContents, contentTotal_, contentTotal_, true);
    }

private:
    void runContents(const Page& pg, const Mat& ctm) {
        const Obj* c = pg.dict->get("Contents");
        if (!c) return;
        Obj co = doc_.resolve(*c);
        if (co.t != ObjType::Strm && co.t != ObjType::Arr) {
            problem(kProblemMissingContent);
            return;
        }
        // A stream named more than once in the contents that holds only white space adds nothing but the space
        // between streams, which is there anyway: it is left out, decoded once to see. (Two million references to
        // one such stream would otherwise be decoded and read two million times.)
        std::pmr::vector<Obj> kept;
        const std::pmr::vector<Obj>* items = co.t == ObjType::Arr ? &co.a->v : nullptr;
        if (items && items->size() > 1) {
            std::unordered_map<const Stream*, int> seen;
            for (const Obj& o : *items) {
                Obj so = doc_.resolve(o);
                if (so.t == ObjType::Strm && seen[so.s] < 2) seen[so.s]++;
            }
            std::unordered_set<const Stream*> blank;
            std::vector<uint8_t> buf;
            for (const auto& [st, n] : seen) {
                if (n < 2) continue;
                bool dmg = false;
                buf.clear();
                doc_.decode(st, buf, true, &dmg);
                if (!dmg && std::all_of(buf.begin(), buf.end(), [](uint8_t b) { return isWs(b); })) blank.insert(st);
            }
            if (!blank.empty()) {
                for (const Obj& o : *items) {
                    Obj so = doc_.resolve(o);
                    if (!(so.t == ObjType::Strm && blank.count(so.s))) kept.push_back(o);
                }
                if (kept.empty()) return;
                items = &kept;
            }
        }
        // Very large contents: read ahead and split into tokens on other threads.
        {
            std::vector<const Stream*> streams;
            uint64_t compressed = 0;
            if (co.t == ObjType::Strm) {
                streams.push_back(co.s);
            } else {
                for (const Obj& o : *items) {
                    Obj so = doc_.resolve(o);
                    streams.push_back(so.t == ObjType::Strm ? so.s : nullptr);
                }
            }
            for (const Stream* st : streams)
                if (st) compressed += st->len;
            contentTotal_ = compressed;
            if (opt_.progress) opt_.progress->report(kStageContents, 0, contentTotal_, true);
            inContents_ = true;
            if (!streams.empty() && ParallelLexer::wanted(compressed, g_parLexMode)) {
                GState g;
                g.ctm = ctm;
                g.fillCS = g.strokeCS = &g_gray;
                defaultColour(g);
                runParallel(std::move(streams), compressed < ParallelLexer::kLarge, pg.resources, g);
                inContents_ = false;
                return;
            }
        }
        // One stream at a time, never the whole page contents at once (a map page can hold 90 MB of them).
        ContentChain chain(doc_, items, co.t == ObjType::Strm ? co.s : nullptr);
        if (opt_.progress) chain.track(&contentProgress_);
        const uint8_t* p = nullptr;
        size_t n = 0;
        if (chain.next(p, n, false)) {
            GState g;
            g.ctm = ctm;
            g.fillCS = g.strokeCS = &g_gray;
            defaultColour(g);
            run(p, n, pg.resources, 0, g, 0, 0, false, &chain);
        }
        inContents_ = false;
        out_.st.decodeMs += chain.ms;
        out_.st.contentBytes += chain.bytes;
        if (chain.cut) out_.dropped |= kDropContentSize;
        if (chain.missing) problem(kProblemMissingContent);
        if (chain.damaged) problem(kProblemStreamData);
    }

    // PDF 12.5.5: draw the normal appearance of each visible annotation. The appearance form's BBox,
    // transformed by its Matrix, is mapped onto the annotation's Rect (matrix A), then the page CTM.
    void runAnnotations(const Page& pg, const Mat& ctm) {
        const Obj* ao = pg.dict->get("Annots");
        if (!ao) return;
        Obj arr = doc_.resolve(*ao);
        if (arr.t != ObjType::Arr) return;
        for (size_t i = 0; i < arr.a->v.size() && i < 100000; ++i) {
            const Dict* ad = doc_.dictOf(arr.a->v[i]);
            if (!ad) continue;
            int flags = 0;
            if (const Obj* f = ad->get("F")) flags = toInt(doc_.resolve(*f).num());
            const bool shown = opt_.intent == kIntentView ? (flags & (2 | 32)) == 0  // not Hidden or NoView
                                                          : (flags & (2 | 4)) == 4;  // Print, not Hidden
            if (!shown) continue;
            const Obj* st = ad->get("Subtype");
            const Obj sub = st ? doc_.resolve(*st) : Obj();
            if (sub.isName("Popup")) continue;
            if (opt_.formsOnly && !sub.isName("Widget")) continue;
            if (sub.isName("Widget")) {
                // Fields drawn from their values: widgets without an appearance, or all text and choice
                // fields when the form asks for it (12.7.4.3, /NeedAppearances).
                WidgetAppearance wa;
                if (synthesizeWidget(doc_, ad, needAppearances(), wa)) {
                    char dict[160];
                    std::snprintf(dict, sizeof dict,
                                  "<< /Type /XObject /Subtype /Form /BBox [0 0 %.4f %.4f] /Matrix [%g %g %g %g 0 0]",
                                  wa.width, wa.height, wa.matrix[0], wa.matrix[1], wa.matrix[2], wa.matrix[3]);
                    std::string d = dict;
                    if (!wa.fontResource.empty()) d += " /Resources << /Font << " + wa.fontResource + " >> >>";
                    d += " >>";
                    if (const Stream* s = doc_.internSynthetic(d, wa.content)) {
                        Obj so;
                        so.t = ObjType::Strm;
                        so.s = s;
                        placeAppearance(pg, ad, ctm, uint64_t(reinterpret_cast<uintptr_t>(s)), so);
                    }
                    continue;
                }
            }
            const Dict* ap = ad->get("AP") ? doc_.dictOf(*ad->get("AP")) : nullptr;
            const Obj* n = ap ? ap->get("N") : nullptr;
            if (!n) {
                synthesized(pg, ad, ctm);
                continue;
            }
            Obj no = doc_.resolve(*n);
            uint64_t key = n->t == ObjType::Ref ? n->ref.num : 0;
            if (no.t == ObjType::Dct) {  // appearance states: pick /AS
                const Obj* as = ad->get("AS");
                Obj asn = as ? doc_.resolve(*as) : Obj{};
                if (asn.t != ObjType::Name) continue;
                const Obj* e = no.d->get(asn.str());
                if (!e) continue;
                key = e->t == ObjType::Ref ? e->ref.num : 0;
                no = doc_.resolve(*e);
            }
            if (no.t != ObjType::Strm) continue;
            if (!key) key = uint64_t(reinterpret_cast<uintptr_t>(no.s));
            placeAppearance(pg, ad, ctm, key, no);
        }
    }

    // /NeedAppearances of the document's form, read once.
    bool needAppearances() {
        if (needAp_ < 0) {
            needAp_ = 0;
            if (const Dict* cat = doc_.catalog())
                if (const Obj* af = cat->get("AcroForm"))
                    if (const Dict* acro = doc_.dictOf(*af))
                        if (const Obj* na = acro->get("NeedAppearances")) {
                            const Obj b = doc_.resolve(*na);
                            needAp_ = b.t == ObjType::Bool && b.b ? 1 : 0;
                        }
        }
        return needAp_ == 1;
    }

    // An appearance stream 'no' placed on the annotation's Rect: its BBox, transformed by its Matrix, is
    // mapped onto the Rect (matrix A), then the page CTM.
    void placeAppearance(const Page& pg, const Dict* ad, const Mat& ctm, uint64_t key, const Obj& no) {
        {
            const Dict* sd = no.s->dict;
            double rect[4];
            if (!numArray(ad->get("Rect"), rect, 4)) return;
            if (rect[0] > rect[2]) std::swap(rect[0], rect[2]);
            if (rect[1] > rect[3]) std::swap(rect[1], rect[3]);
            double bb[4], m6[6] = {1, 0, 0, 1, 0, 0};
            if (!numArray(sd->get("BBox"), bb, 4)) return;
            numArray(sd->get("Matrix"), m6, 6);
            Mat fm{m6[0], m6[1], m6[2], m6[3], m6[4], m6[5]};
            float tb[4];
            transformBox(fm, std::min(bb[0], bb[2]), std::min(bb[1], bb[3]), std::max(bb[0], bb[2]), std::max(bb[1], bb[3]), tb);
            double bw = double(tb[2]) - tb[0], bh = double(tb[3]) - tb[1];
            Mat A;
            A.a = bw > 1e-9 ? (rect[2] - rect[0]) / bw : 1;
            A.d = bh > 1e-9 ? (rect[3] - rect[1]) / bh : 1;
            A.e = rect[0] - tb[0] * A.a;
            A.f = rect[1] - tb[1] * A.d;
            // NoRotate on a turned page: the page's turn undone about the Rect's upper-left corner (12.5.3).
            int flags = 0;
            if (const Obj* f = ad->get("F")) flags = toInt(doc_.resolve(*f).num());
            if (const int rot = ((pg.rotate % 360) + 360) % 360 / 90 * 90; rot && (flags & 16)) {
                const double cs = rot == 180 ? -1 : 0, sn = rot == 90 ? 1 : rot == 270 ? -1 : 0;  // counter-clockwise
                const double px = rect[0], py = rect[3];
                const Mat R{cs, sn, -sn, cs, px - cs * px + sn * py, py - sn * px - cs * py};
                A = A.mul(R);
            }
            Ctx c;
            c.dl = 0;
            c.res = pg.resources;
            c.gs.ctm = A.mul(ctm);
            c.gs.fillCS = c.gs.strokeCS = &g_gray;
            defaultColour(c.gs);
            uint16_t ocg = 0;
            if (const Obj* oc = ad->get("OC")) ocg = ocgForEntry(*oc);
            if (const Obj* oc = sd->get("OC")) ocg = ocgNest(ocg, ocgForEntry(*oc));
            out_.st.annots++;
            formXObject(c, key, no, sd, ocg);
        }
    }

    // An annotation without an appearance, drawn from its own entries (12.5.5): the content is in page units,
    // so it is placed with the page CTM alone. Opacity and the highlight's multiply apply to the whole mark,
    // as a transparency group.
    void synthesized(const Page& pg, const Dict* ad, const Mat& ctm) {
        if (opt_.formsOnly) return;
        SynthAppearance sa;
        if (!synthesizeAppearance(doc_, ad, sa)) return;
        char dict[512];
        std::snprintf(dict, sizeof dict,
                      "<< /Type /XObject /Subtype /Form /BBox [%.4f %.4f %.4f %.4f] /Group << /S /Transparency >>%s >>",
                      sa.bbox[0], sa.bbox[1], sa.bbox[2], sa.bbox[3],
                      sa.usesFont ? " /Resources << /Font << /Helv << /Type /Font /Subtype /Type1 /BaseFont /Helvetica"
                                    " /Encoding /WinAnsiEncoding >> >> >>"
                                  : "");
        const Stream* s = doc_.internSynthetic(dict, sa.content);
        if (!s) return;
        Obj so;
        so.t = ObjType::Strm;
        so.s = s;
        Ctx c;
        c.dl = 0;
        c.res = pg.resources;
        c.gs.ctm = ctm;
        c.gs.fillCS = c.gs.strokeCS = &g_gray;
        defaultColour(c.gs);
        c.gs.fillAlpha = c.gs.strokeAlpha = sa.opacity;
        if (sa.multiply) c.gs.paint.blend = kBlendMultiply;
        uint16_t ocg = 0;
        if (const Obj* oc = ad->get("OC")) ocg = ocgForEntry(*oc);
        out_.st.annots++;
        formXObject(c, uint64_t(reinterpret_cast<uintptr_t>(s)), so, s->dict, ocg);
    }

    static constexpr int kMaxComps = 32;  // components of a colour space at most

    // The first n numbers of an array, into v, which has room for them; false without that many.
    bool numArray(const Obj* o, double* v, int n) {
        if (!o) return false;
        Obj a = doc_.resolve(*o);
        if (a.t != ObjType::Arr || a.a->v.size() < size_t(n)) return false;
        for (int i = 0; i < n; ++i) {
            v[i] = doc_.resolve(a.a->v[size_t(i)]).num();
            if (!std::isfinite(v[i])) return false;
        }
        return true;
    }

private:
    Document& doc_;
    ColorStore* color_ = nullptr;
    std::shared_ptr<ColorStore> ownColor_;  // shared with type 1 shadings, which convert colours when drawn
    PageDL& out_;
    const InterpOptions& opt_;
    bool cancelled_ = false;
    uint32_t cancelTick_ = 0;
    uint64_t seen_ = 0, saves_ = 0;  // operators and saves so far, in page order (see serial_)
    bool spent_ = false;             // past a budget: the rest of the page is left out
    bool parUsed_ = false;           // the page's contents were interpreted in segments
    void spend() {
        spent_ = cancelled_ = true;
        if (!parUsed_) out_.dropped |= kDropContentSize;
    }
    // Progress through the page's contents (opt_.progress): stored bytes, from decoded positions.
    static constexpr uint64_t kNoPosition = ~uint64_t(0);
    ContentProgress contentProgress_;
    uint64_t contentTotal_ = 0;
    bool inContents_ = false;
    // Between operators: reports progress at decoded position 'at' of the page's contents (kNoPosition: not
    // in them) and tells whether to stop.
    bool poll(uint64_t at) {
        if (opt_.progress && inContents_ && at != kNoPosition)
            opt_.progress->report(kStageContents, contentProgress_.stored(at), contentTotal_);
        return opt_.cancel && opt_.cancel->load(std::memory_order_relaxed);
    }
    uint64_t parAt_ = 0;      // where the workers' reading took over from the lexer (runParallel)
    bool parSynced_ = false;
    std::pmr::monotonic_buffer_resource tmp_;
    std::unordered_map<const Dict*, std::unique_ptr<FontInfo>> fonts_;
    std::map<std::pair<const Dict*, std::string>, std::unique_ptr<CSInfo>> cs_;
    // Paints and matrices repeat. Paints: open addressing over out_.paints (index + 1 per slot, at most half
    // full), a few bytes per paint where a node-based map took ~60. Matrices: a small direct-mapped table per
    // DL (mat index + 1), which finds repeats without growing with every distinct matrix.
    std::vector<uint32_t> paintSlots_;
    uint32_t lastPaint_ = UINT32_MAX;
    size_t paintsHashed_ = 0;  // out_.paints [0, paintsHashed_) are in paintSlots_
    static constexpr size_t kMatSlots = 512;
    std::vector<std::array<uint32_t, kMatSlots>> matSlots_;
    std::map<std::vector<float>, uint16_t> dashIdx_;
    std::map<std::array<float, 4>, uint16_t> penIdx_;
    // A transform that scales some directions more than others (singular values apart by more than 2 %)
    // strokes with an elliptical pen: its normalised linear part, interned. 0 for a round pen.
    static bool anisotropic(const Mat& m, double* smax = nullptr) {
        const double s2 = m.a * m.a + m.b * m.b + m.c * m.c + m.d * m.d, det = std::fabs(m.a * m.d - m.b * m.c);
        const double r = std::sqrt(std::max(0.0, s2 * s2 - 4 * det * det));
        const double hi = std::sqrt((s2 + r) / 2), lo = std::sqrt(std::max(0.0, (s2 - r) / 2));
        if (smax) *smax = hi;
        return det > 0 && std::isfinite(s2) && hi > lo * 1.02;
    }
    uint16_t penIndex(const Mat& m) {
        if (!anisotropic(m)) return 0;
        const double s = m.scale();
        return internPen({float(m.a / s), float(m.b / s), float(m.c / s), float(m.d / s)});
    }
    uint16_t internPen(const std::array<float, 4>& key) {
        auto it = penIdx_.find(key);
        if (it != penIdx_.end()) return it->second;
        if (out_.pens.size() >= 65535) return 0;
        out_.pens.push_back(key);
        uint16_t idx = uint16_t(out_.pens.size());
        penIdx_.emplace(key, idx);
        return idx;
    }
    // A form's recorded lists, by form (and soft mask) and the state it inherits from where it is drawn, all but
    // the matrix and the clip, which the Instance command carries. The text state counts only for a list that
    // shows text, and the dash, cap, join and miter only for one that strokes.
    struct FormRecord {
        bool text, stroke;
        std::string textKey, strokeKey;
        uint32_t sub;
    };
    std::map<std::string, std::vector<FormRecord>> formCache_;
    uint64_t textShown_ = 0, strokes_ = 0;  // counted while recording, to tell what a list used
    static void put(std::string& k, const void* p, size_t n) { k.append(static_cast<const char*>(p), n); }
    template <class T> static void put(std::string& k, const T& v) { put(k, &v, sizeof v); }
    static std::string formKey(uint64_t form, const GState& g) {
        std::string k;
        k.reserve(192);
        const Paint& p = g.paint;
        put(k, form);
        put(k, p.fill), put(k, p.stroke), put(k, p.blend), put(k, p.fillShade), put(k, p.strokeShade);
        put(k, g.lineWidthUser);
        put(k, g.fillCS), put(k, g.strokeCS), put(k, g.fillAlpha), put(k, g.strokeAlpha);
        put(k, g.opFill), put(k, g.opStroke), put(k, g.opm), put(k, g.tk);
        put(k, g.fillInks), put(k, g.strokeInks), put(k, g.fillMarks), put(k, g.strokeMarks);
        put(k, g.fillLeaves), put(k, g.strokeLeaves);
        put(k, g.intent), put(k, g.fillN), put(k, g.strokeN), put(k, g.fillV), put(k, g.strokeV);
        put(k, g.fillPattern), put(k, g.strokePattern);
        return k;
    }
    static std::string formTextKey(const GState& g) {
        std::string k;
        put(k, g.tc), put(k, g.tw), put(k, g.th), put(k, g.tl), put(k, g.ts), put(k, g.fs), put(k, g.tr), put(k, g.font);
        return k;
    }
    static std::string formStrokeKey(const GState& g) {
        std::string k;
        put(k, g.paint.miter), put(k, g.paint.cap), put(k, g.paint.join), put(k, g.dashPhaseUser);
        const size_t n = g.dashUser ? g.dashUser->len.size() : 0;
        put(k, n);
        if (n > kShortDash) put(k, g.dashUser->id);
        else if (n) put(k, g.dashUser->len.data(), n * sizeof(float));
        return k;
    }
    // Separations: the plane drawn (-1: a full-colour page), its spots, and how deep in soft masks (drawn in
    // full colour) the interpreter is.
    int plane_ = -1;
    bool cmykSpace_ = false;  // the blending colour space in effect is CMYK (see PageDL::cmykBlend)
    ColorStore* inkStore_ = nullptr;  // the plane's store (color_ changes in soft masks)
    int inkIntent_ = 0;               // its intent (GState::intent)
    int lastN_ = 0;           // the components of the colour just set, drawing a plane (see setInks)
    float lastV_[4] = {0, 0, 0, 0};
    const std::vector<std::string>* spots_ = nullptr;
    int maskDepth_ = 0;
public:
    // Where the page's interpretation started in the machine stack. Forms, Type3 glyphs, soft masks and pattern
    // cells nest by recursion; a nested run that would take more than kStackBudget below this point is cut, as a
    // form nested too deep, whatever mix of frames led there. The thread that interprets a page must leave the
    // budget plus a margin for its own frames and the libraries (the C API's render threads, Android JNI threads,
    // .NET threads): 1 MB is ample, 512 KB enough.
    const char* stackTop_ = nullptr;
    static constexpr ptrdiff_t kStackBudget = 256 * 1024;
    // The budget of the thread that interprets a page. kStackBudget holds kMaxDepth forms in an optimized build. Without
    // optimization, or with a sanitizer, each level takes several times the stack: there the budget grows as much, as
    // far as this thread's stack allows.
    static ptrdiff_t pageStackBudget() {
        if constexpr (kFrameGrowth == 1) {
            return kStackBudget;
        } else {
            const ptrdiff_t room = ptrdiff_t(stackLeft()) - kStackBudget;  // the margin for frames below the last level
            return std::max(kStackBudget, std::min(kStackBudget * kFrameGrowth, room));
        }
    }
    // Forms, Type3 glyphs and soft masks nested in each other: the levels drawn (64). The stack guard
    // above cuts sooner when the frames on the way are larger.
    static constexpr int kMaxDepth = 64;
    // Deep nesting (on a thread with a large stack: see interpretPage): the budget of that stack, no depth
    // limit, and forms and Type 3 glyphs past kMaxDepth drawn into the list of the level that places them.
    ptrdiff_t stackBudget_ = kStackBudget;
    int maxDepth_ = kMaxDepth;
    bool deep_ = false;
    // The page's budgets of operators and saves (g_maxPageOps, g_maxPageSaves), counted in page order on the
    // page's thread. Past one, the page stops there. The cut is exact only when the page is interpreted on one
    // thread: segments on other threads run ahead of the count and draw forms it does not see. So a page
    // interpreted in segments that reaches a budget (or whose totals show that it did) is interpreted again on
    // one thread (serial_); only hostile pages come near.
    bool serial_ = false;
    bool needSerial() const {
        return parUsed_ && (spent_ || out_.st.ops > g_maxPageOps || out_.st.qOps > g_maxPageSaves);
    }
    bool stackSpent() const { return stackTop_ && stackTop_ - interpStackHere() > stackBudget_; }  // grows down
private:
    ImageStore* images_ = nullptr;
    std::vector<uint64_t> shadeInks_;  // per PageDL shading: the planes it paints
    uint64_t lastInks_[2] = {~uint64_t(0), ~uint64_t(0)};  // of the last colour converted by colorFromOperands
    uint64_t lastShadeInks_ = ~uint64_t(0);
    struct InkUse {
        uint64_t marks = ~uint64_t(0), leaves[2] = {~uint64_t(0), ~uint64_t(0)};
    };
    std::vector<InkUse> shadeUse_;  // per PageDL shading
    InkUse lastShadeUse_, lastUse_;  // of the last shading made, of the last colour converted
    bool lastUseSet_ = false;
    void useColor(const CSInfo* cs, const float* v) {
        lastUse_ = cs ? inkUse(cs, v) : InkUse{};
        lastUseSet_ = true;
    }
    int needAp_ = -1;  // the form's /NeedAppearances: -1 not read yet
    std::map<std::tuple<uint64_t, uint32_t, uint32_t, float>, uint32_t> glyphCache_;  // Type 3 glyphs
    bool glyphRun_ = false;  // the next run is a Type 3 glyph
    bool coverRun_ = false;  // the next run is a form drawn inline inside an ActualText span
    std::unordered_map<uint32_t, uint16_t> ocgIdx_;
    std::unordered_map<const Dict*, uint16_t> ocmdIdx_;  // membership dictionaries written directly
    std::unordered_map<uint32_t, uint16_t> ocgPair_;  // (outer << 16 | inner) -> nested index
    std::vector<uint64_t> activeForms_;
    double pageFrame_[4] = {-1e4, -1e4, 1e4, 1e4};
    int compat_ = 0;  // BX/EX nesting: unknown operators are allowed inside
    uint32_t clipGen_ = 0;  // counts clips pushed, for ClipCopy::gen
    // Parallel interpretation of very large page contents (runParallel). The interpreting thread scans: it
    // follows the graphics state and cuts the contents into segments; other threads run each segment from the
    // state it starts in into a display list of its own, joined to the page's in order.
    enum class Mode : uint8_t { Normal, Scan, Worker };
    Mode mode_ = Mode::Normal;
    bool abort_ = false;  // Worker: the segment needs what only the page's interpreter does; it is run there
    const std::unordered_map<const Dict*, FontInfo*>* segFonts_ = nullptr;  // Worker: fonts by dictionary

    LEYENDA_NOINLINE void problem(uint32_t bit) { out_.problems |= bit; }
    // A token longer than three characters: an operand keyword, or an unknown operator.
    LEYENDA_NOINLINE void longToken(std::string_view t) {
        if (t != "true" && t != "false" && t != "null") otherOperator(0);
    }
    // An operator the interpreter does not execute: valid ones are ignored, others are syntax errors unless
    // inside BX/EX. 'k' is the operator's packed name (K), 0 for one longer than three characters.
    LEYENDA_NOINLINE void otherOperator(uint32_t k) {
        switch (k) {
            case K("BX"): ++compat_; return;
            case K("EX"): if (compat_ > 0) --compat_; return;
            case K("d0"): case K("d1"): case K("MP"): case K("DP"): case K("ID"): case K("EI"): return;
            default: if (compat_ == 0) problem(kProblemSyntax); return;
        }
    }

    // per-run state (saved/restored around recursion)
    struct Ctx {
        std::vector<ClipCopy> clipCopies;  // by clip depth - 1: the clips pushed above a soft mask
        int baseClip = 0;                  // the clip depth this content started at
        uint32_t dl;
        const Dict* res;
        std::vector<GState> stack;
        GState gs;
        SysVec<uint8_t> verbs;  // the path being built: from the system once large (see system_pages.h)
        SysVec<float> pts;
        std::vector<double> wide;  // the same points as they were computed, once one of them is far (see far_path.h)
        double cx = 0, cy = 0, sx = 0, sy = 0;  // current & subpath start (user space)
        bool clipPending = false, clipEO = false;
        bool inText = false;
        // Text render modes 4-7: the outlines of the glyphs shown, in DL space, added to the clip at ET.
        bool clipText = false;
        bool clipTextLost = false;  // a glyph of it has no outline though its character is not a space
        // Text knockout: a later glyph of this text object may be painted with transparency (see textKnocksAhead),
        // so its group starts at its first glyph.
        bool knockAhead = false;
        decltype(verbs) clipTextVerbs;
        decltype(pts) clipTextPts;
        Mat tm, tlm;
        std::vector<uint16_t> mc;  // marked content stack (ocg index or 0)
        std::vector<int32_t> mcids;  // marked content stack: MCID or -1
        // Per level, what holds inside it: the nested optional content (from the base it was built on) and
        // the innermost MCID, so EMC does not walk the whole stack.
        std::vector<uint16_t> mcOcg, mcBase;
        std::vector<int32_t> mcEff;
        int32_t mcid = -1;           // innermost MCID
        // ActualText: the marked-content depth of the span whose text replaces the glyphs drawn in it (-1: none),
        // and whether this run is a form drawn inline inside such a span.
        int atDepth = -1;
        bool covered = false;
        bool scanPath = false;     // while scanning (Mode::Scan): a path is being built (not kept)
        bool contPath = false;     // Worker: the path being built began in earlier segments (see takeCarry)
        bool uncolored = false;    // uncoloured tiling-pattern cell: colour operators are ignored
        bool glyph = false;        // a Type 3 glyph: d1 makes it uncoloured
        Mat baseCtm;               // CTM at the start of this content stream (pattern space parent)
        uint16_t ocg = 0;
        int depth = 0;
    };

    Operand ops_[64];
    int nops_ = 0;
    std::vector<Operand> arr_;
    std::string sbuf_;

    // Dash pattern in DL units for the current CTM scale, interned (1-based; 0 = solid).
    uint16_t dashIndex(const DashLengths& user, float phase, float scale) {
        const bool longOne = user.len.size() > kShortDash;
        const std::tuple<uint64_t, float, float> as{user.id, phase, scale};
        if (longOne) {  // known by its id, not by its lengths
            if (!std::isfinite(scale)) return 0;
            if (auto it = longDashIdx_.find(as); it != longDashIdx_.end()) return it->second;
            if (dashLengths_ + user.len.size() >= kMaxDashTotal) {
                out_.dropped |= kDropDashCount;
                return 0;
            }
        }
        std::vector<float> key;
        key.reserve(user.len.size() + 1);
        key.push_back(phase * scale);
        for (float v : user.len) key.push_back(v * scale);
        const uint16_t idx = internDash(std::move(key));
        if (longOne && idx) longDashIdx_.emplace(as, idx);
        return idx;
    }
    // key: the phase, then the lengths, in DL units.
    uint16_t internDash(std::vector<float> key) {
        auto it = dashIdx_.find(key);
        if (it != dashIdx_.end()) return it->second;
        if (out_.dashes.size() >= 65535 || dashLengths_ + key.size() > kMaxDashTotal) {
            out_.dropped |= kDropDashCount;
            return 0;
        }
        dashLengths_ += key.size();
        DashPattern dp;
        dp.phase = key[0];
        dp.len.assign(key.begin() + 1, key.end());
        for (const float l : dp.len) dp.period += l;
        out_.dashes.push_back(std::move(dp));
        uint16_t idx = uint16_t(out_.dashes.size());
        dashIdx_.emplace(std::move(key), idx);
        return idx;
    }
    // PDF 8.4.3.6: an empty array means solid; odd counts repeat; all zero is invalid (treated as solid).
    static DashRef dashLengths(std::vector<float> arr) {
        double sum = 0;
        for (float v : arr) {
            if (!(v >= 0) || v > 1e9f) return nullptr;  // negative/NaN: invalid, solid
            sum += v;
        }
        if (arr.empty() || sum <= 0) return nullptr;
        auto d = std::make_shared<DashLengths>();
        if (const size_t n = arr.size(); n % 2) {
            arr.resize(2 * n);
            std::copy_n(arr.begin(), n, arr.begin() + std::ptrdiff_t(n));
        }
        d->len = std::move(arr);
        for (float v : d->len) d->period += v;
        static std::atomic<uint64_t> ids{0};
        d->id = ++ids;
        return d;
    }
    static void setDash(GState& g, DashRef d, float phase) {
        g.dashUser = std::move(d);
        if (g.dashUser) g.dashPhaseUser = std::isfinite(phase) ? phase : 0;
    }
    // The lengths of an ExtGState's array, read the first time a state with it is set.
    const DashRef& dashOf(const Array* a) {
        auto [it, fresh] = gsDashes_.try_emplace(a);
        if (fresh) {
            std::vector<float> arr;
            arr.reserve(std::min<size_t>(a->v.size(), kMaxDashLengths));
            for (size_t i = 0; i < a->v.size() && i < kMaxDashLengths; ++i) arr.push_back(float(doc_.resolve(a->v[i]).num()));
            it->second = dashLengths(std::move(arr));
        }
        return it->second;
    }
    std::unordered_map<const Array*, DashRef> gsDashes_;
    // Lengths read from one dash array, and kept for all the page's patterns together: beyond them a pattern is
    // drawn solid. Arrays over kShortDash lengths are told apart by their id.
    static constexpr uint32_t kMaxDashLengths = 1u << 16;
    static constexpr size_t kMaxDashTotal = size_t(1) << 24, kShortDash = 128;
    size_t dashLengths_ = 0;
    std::map<std::tuple<uint64_t, float, float>, uint16_t> longDashIdx_;  // id, phase, scale

    uint32_t paintIndex(const Paint& p) {
        // Paths in a row often share their paint; the table is large on big pages, and each look costs misses.
        if (lastPaint_ < out_.paints.size() && out_.paints[lastPaint_] == p) return lastPaint_;
        lastPaint_ = paintLookup(p);
        return lastPaint_;
    }
    uint32_t paintLookup(const Paint& p) {
        if (paintSlots_.size() < (out_.paints.size() + 1) * 2) {  // grow (and rehash) at half full
            size_t n = std::max<size_t>(64, paintSlots_.size() * 2);
            while (n < (out_.paints.size() + 1) * 2) n *= 2;
            std::vector<uint32_t>(n, 0).swap(paintSlots_);
            paintsHashed_ = 0;
        }
        for (const size_t mask = paintSlots_.size() - 1; paintsHashed_ < out_.paints.size(); ++paintsHashed_) {
            size_t h = PaintHash{}(out_.paints[paintsHashed_]) & mask;  // paints added in bulk (segments)
            while (paintSlots_[h]) h = (h + 1) & mask;
            paintSlots_[h] = uint32_t(paintsHashed_) + 1;
        }
        const size_t mask = paintSlots_.size() - 1;
        size_t h = PaintHash{}(p) & mask;
        for (; paintSlots_[h]; h = (h + 1) & mask)
            if (out_.paints[paintSlots_[h] - 1] == p) return paintSlots_[h] - 1;
        const uint32_t i = uint32_t(out_.paints.size());
        out_.paints.push_back(p);
        paintSlots_[h] = i + 1;
        paintsHashed_ = out_.paints.size();
        return i;
    }
    uint32_t matIndex(uint32_t dli, const Mat& m) {
        static_assert(sizeof(Mat) == 6 * sizeof(double));
        DL& dl = out_.dls[dli];
        if (matSlots_.size() <= dli) matSlots_.resize(size_t(dli) + 1, std::array<uint32_t, kMatSlots>{});
        uint64_t h = 0;
        const double* v = &m.a;
        for (int k = 0; k < 6; ++k) {
            uint64_t bits;
            memcpy(&bits, v + k, 8);
            h = (h ^ bits) * 0x9E3779B97F4A7C15ull;
        }
        uint32_t& slot = matSlots_[dli][(h >> 32) & (kMatSlots - 1)];
        if (slot && memcmp(&dl.mats[slot - 1], &m, sizeof(Mat)) == 0) return slot - 1;
        const uint32_t i = uint32_t(dl.mats.size());
        dl.mats.push_back(m);
        slot = i + 1;
        return i;
    }

    double num(int i) const { return i < nops_ && ops_[i].k == 0 ? ops_[i].n : 0; }
    // Small enum operands (cap, join, types): out of range or NaN -> 0.
    static uint8_t small(double v, int hi) { return v >= 0 && v <= hi ? uint8_t(v) : 0; }

    // ------------------------------------------------------------- paths
    void addPt(Ctx& c, double x, double y) {
        const Mat& m = c.gs.ctm;
        const double px = m.a * x + m.c * y + m.e, py = m.b * x + m.d * y + m.f;
        if (!(std::fabs(px) < FarPath::kFar && std::fabs(py) < FarPath::kFar) || !c.wide.empty()) [[unlikely]] addFar(c, px, py);
        c.pts.push_back(float(px));
        c.pts.push_back(float(py));
    }
    // The near coordinates as the floats they become, so the path is the same wherever it was first found far.
    void addFar(Ctx& c, double x, double y) {
        if (c.wide.size() != c.pts.size()) c.wide.assign(c.pts.begin(), c.pts.end());
        for (const double v : {x, y}) c.wide.push_back(std::fabs(v) < FarPath::kFar ? double(float(v)) : v);
    }

    // Brings the path being built near the frame of its list (see FarPath). False: it is left as it was.
    bool bringNear(Ctx& c, uint8_t flags, double far) {
        const GState& gs = c.gs;
        double reach = 0;
        FarPath::Dashes dashes;
        if (flags & kStroke) {
            const Mat& m = gs.ctm;
            double smax = m.scale();
            anisotropic(m, &smax);
            const float sharpest = gs.paint.join == 0 && gs.paint.miter > 100.f
                                       ? miterRatio(c.verbs.data(), c.verbs.size(), c.pts.data()) : 0.f;
            reach = std::max(0.0, double(gs.lineWidthUser)) * std::max(smax, m.scale()) * 0.5 * strokeReach(gs.paint, sharpest);
            if (!(reach >= 0)) reach = 0;
            const double period = gs.dashUser ? gs.dashUser->period : 0;
            const double det = m.a * m.d - m.b * m.c;
            if (period > 0 && std::isfinite(period) && std::isfinite(1 / det))
                dashes = {period, m.d / det, -m.b / det, -m.c / det, m.a / det};
        }
        FarPath path(out_.dls[c.dl], far, reach, dashes);
        bool all = true;
        for (size_t i = 0; i + 1 < c.pts.size() && all; i += 2) all = path.holds(c.pts[i], c.pts[i + 1]);
        if (all) return false;
        decltype(c.verbs) verbs;
        decltype(c.pts) pts;
        if (c.wide.size() == c.pts.size()) path.clip(c.verbs, c.wide.data(), verbs, pts);
        else path.clip(c.verbs, c.pts.data(), verbs, pts);
        c.verbs.swap(verbs);
        c.pts.swap(pts);
        return true;
    }

    void emitPath(Ctx& c, uint8_t flags) {
        strokes_ += (flags & kStroke) != 0;
        DL& dl = out_.dls[c.dl];
        // Colorant None leaves no trace, not even the knockout an opacity of 0 gives in a knockout group.
        if (marksNothing(c.gs.fillCS)) flags &= uint8_t(~kFill);
        if (marksNothing(c.gs.strokeCS)) flags &= uint8_t(~kStroke);
        if (c.verbs.empty() || (!(flags & (kFill | kStroke)) && !c.clipPending)) {  // "n" without clip: discard
            c.clipPending = false;
            c.verbs.clear();
            c.pts.clear();
            c.wide.clear();
            return;
        }
        notePaint(c.gs, flags & kFill, flags & kStroke);
        float x0, y0, x1, y1;
        auto bounds = [&] {
            x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
            for (size_t i = 0; i + 1 < c.pts.size(); i += 2) {
                x0 = std::min(x0, c.pts[i]);
                x1 = std::max(x1, c.pts[i]);
                y0 = std::min(y0, c.pts[i + 1]);
                y1 = std::max(y1, c.pts[i + 1]);
            }
        };
        bounds();
        const double far = FarPath::farOf(dl, c.dl == 0 && !ofForm_);
        if (std::max({-x0, -y0, x1, y1}) >= far && bringNear(c, flags, far)) bounds();
        int windsBothWays = -1;  // fillWindsBothWays, worked out once for the fill and the clip
        auto bothWays = [&] {
            if (windsBothWays < 0)
                windsBothWays = c.verbs.size() >= 6 && fillWindsBothWays(c.verbs.data(), uint32_t(c.verbs.size()), c.pts.data());
            return windsBothWays == 1;
        };
        uint32_t v0 = uint32_t(dl.verbs.size()), p0 = uint32_t(dl.pts.size() / 2);
        const bool knock = (flags & kFill) && (flags & kStroke) &&
                           ((c.gs.paint.stroke >> 24) < 255 || c.gs.paint.blend != kBlendNormal);
        if (!knock || c.clipPending) {  // a knockout pair keeps its geometry in its own list
            dl.verbs.insert(dl.verbs.end(), c.verbs.begin(), c.verbs.end());
            dl.pts.insert(dl.pts.end(), c.pts.begin(), c.pts.end());
        }
        uint64_t segs = 0, curves = 0;
        for (uint8_t v : c.verbs) {
            segs += (v == uint8_t(Verb::Line) || v == uint8_t(Verb::Cubic));
            curves += v == uint8_t(Verb::Cubic);
        }
        if (flags & (kFill | kStroke)) {
            Paint p = c.gs.paint;
            p.width = c.gs.lineWidthUser * float(c.gs.ctm.scale());
            if (!(flags & kStroke)) {
                p.stroke = 0;
                p.width = 0;
                p.cap = p.join = 0;
                p.miter = 10;
            } else {
                if (c.gs.dashUser) p.dash = dashIndex(*c.gs.dashUser, c.gs.dashPhaseUser, float(c.gs.ctm.scale()));
                p.pen = penIndex(c.gs.ctm);
            }
            if (!(flags & kFill)) p.fill = 0;
            if (!(flags & kFill) || !c.gs.fillPattern) p.fillShade = 0;
            if (!(flags & kStroke) || !c.gs.strokePattern) p.strokeShade = 0;
            if (flags & kFill && c.gs.fillPattern) flags |= kPatternFill;
            if ((flags & kFill) && bothWays()) flags |= kOpposite;
            float hw = 0.f;
            if (flags & kStroke) {
                const float sharpest =
                    p.join == 0 && p.miter > 100.f ? miterRatio(c.verbs.data(), c.verbs.size(), c.pts.data()) : 0.f;
                hw = std::max(p.width, 0.f) * 0.5f * strokeReach(p, sharpest);
                double smax;
                if (p.pen && anisotropic(c.gs.ctm, &smax)) hw *= float(smax / c.gs.ctm.scale());  // the pen's longest axis
            }
            if (knock) {
                // Fill and stroke are one object (ISO 32000 11.7.4.4): a non-isolated knockout group, so where
                // the stroke falls it is drawn over the backdrop, not over the fill.
                const uint32_t sub = uint32_t(out_.dls.size());
                out_.dls.emplace_back();
                DL& sd = out_.dls[sub];
                sd.verbs = c.verbs;
                sd.pts = c.pts;
                Paint pf = p, ps = p;
                pf.stroke = 0;
                pf.width = 0;
                pf.cap = pf.join = 0;
                pf.miter = 10;
                pf.dash = 0;
                pf.pen = 0;
                pf.strokeShade = 0;
                ps.fill = 0;
                ps.fillShade = 0;
                const uint32_t nv = uint32_t(c.verbs.size());
                Cmd fc{Op::Path, uint8_t(flags & ~kStroke), 0, paintIndex(pf), 0, nv, 0, {}};
                sd.setBox(fc, x0, y0, x1, y1);
                Cmd sc{Op::Path, uint8_t(flags & ~(kFill | kEvenOdd | kPatternFill)), 0, paintIndex(ps), 0, nv, 0, {}};
                sd.setBox(sc, x0 - hw, y0 - hw, x1 + hw, y1 + hw);
                sd.cmds.push_back(fc);
                sd.cmds.push_back(sc);
                GroupInfo gi;
                gi.knockout = 1;
                out_.groups.push_back(gi);
                DL& pdl = out_.dls[c.dl];
                Cmd ic{Op::Instance, uint8_t(kGroup), c.ocg, uint32_t(out_.groups.size()), matIndex(c.dl, Mat{}), sub, 0, {}};
                pdl.setBox(ic, x0 - hw, y0 - hw, x1 + hw, y1 + hw);
                pdl.cmds.push_back(ic);
                out_.st.paths += 2;
                out_.st.instances++;
            } else {
                Cmd cmd{Op::Path, flags, c.ocg, paintIndex(p), v0, uint32_t(c.verbs.size()), p0, {}};
                dl.setBox(cmd, x0 - hw, y0 - hw, x1 + hw, y1 + hw);
                dl.cmds.push_back(cmd);
                out_.st.paths++;
            }
            out_.st.segments += segs;
            out_.st.curves += curves;
        }
        if (c.clipPending) {
            DL& cdl = out_.dls[c.dl];  // the list of lists may have grown above
            const uint8_t cf = uint8_t((c.clipEO ? kClipEvenOdd : 0) | (c.gs.clipDepth > c.gs.clipLevel ? kClipJoin : 0) |
                                       (bothWays() ? kClipOpposite : 0));
            Cmd cmd{Op::ClipPush, cf, c.ocg, 0, v0, uint32_t(c.verbs.size()), p0, {}};
            cdl.setBox(cmd, x0, y0, x1, y1);
            cdl.cmds.push_back(cmd);
            if (c.gs.smaskDepth > 0 && mode_ == Mode::Worker) {  // the same, for the page's thread (kFastMaskClips)
                ClipCopy k;
                k.flags = cf;
                k.ocg = c.ocg;
                k.box[0] = x0, k.box[1] = y0, k.box[2] = x1, k.box[3] = y1;
                curSeg_->maskClips.note(c.gs.clipDepth, k, v0, uint32_t(c.verbs.size()), p0, uint32_t(c.pts.size()));
            }
            if (c.gs.smaskDepth > 0 && mode_ == Mode::Normal) {  // above a soft mask: kept to be pushed again
                if (c.clipCopies.size() <= size_t(c.gs.clipDepth)) c.clipCopies.resize(size_t(c.gs.clipDepth) + 1);
                ClipCopy& k = c.clipCopies[size_t(c.gs.clipDepth)];
                k.gen = ++clipGen_;
                k.flags = cf;
                k.ocg = c.ocg;
                k.box[0] = x0, k.box[1] = y0, k.box[2] = x1, k.box[3] = y1;
                auto path = std::make_shared<ClipPath>();
                path->verbs.assign(c.verbs.begin(), c.verbs.end());
                path->pts.assign(c.pts.begin(), c.pts.end());
                k.path = std::move(path);
                k.raw = 0;  // not written anywhere yet: a slot used before kept where the clip it held was
            }
            c.gs.clipDepth++;
            out_.st.clips++;
            c.clipPending = false;
        }
        c.verbs.clear();
        c.pts.clear();
        c.wide.clear();
        if (opt_.compact && c.dl == 0 && out_.dls[0].pts.size() >= opt_.compactBatchPts) compactPartial(out_.dls[0]);
    }

    static constexpr size_t kMaxClipTextPts = size_t(1) << 24;
    // ET after text shown in a clipping render mode: the glyphs' outlines, unioned (nonzero), intersect the
    // clip (9.3.6). Text in such a mode that showed no glyph, or only spaces, does not clip; letters whose outlines
    // are missing clip everything away.
    void clipToText(Ctx& c) {
        c.clipText = false;
        const bool lost = std::exchange(c.clipTextLost, false);
        if (c.clipTextVerbs.empty() && !lost) return;
        auto verbs = std::move(c.verbs);  // no path is under construction in a text object, but keep whatever is there
        auto pts = std::move(c.pts);
        auto wide = std::move(c.wide);
        c.wide.clear();
        c.verbs = std::move(c.clipTextVerbs);
        c.pts = std::move(c.clipTextPts);
        if (c.verbs.empty()) {  // an empty clipping path: a degenerate one at the origin
            c.verbs = {uint8_t(Verb::Move), uint8_t(Verb::Line), uint8_t(Verb::Close)};
            c.pts = {0, 0, 0, 0};
        }
        c.clipPending = true;
        c.clipEO = false;
        emitPath(c, 0);
        c.verbs = std::move(verbs);
        c.pts = std::move(pts);
        c.wide = std::move(wide);
        c.clipTextVerbs.clear();
        c.clipTextPts.clear();
    }

    void popClips(Ctx& c, int toDepth) {
        DL& dl = out_.dls[c.dl];
        while (c.gs.clipDepth > toDepth) {
            Cmd cmd{Op::ClipPop, 0, 0, 0, 0, 0, 0, {32767, 32767, -32768, -32768}};
            dl.cmds.push_back(cmd);
            c.gs.clipDepth--;
        }
    }

    // ------------------------------------------------------------- color
    CSInfo* colorSpace(const Ctx& c, std::string_view name) {
        if (name == "DeviceGray") return &g_gray;
        if (name == "DeviceRGB") return &g_rgb;
        if (name == "DeviceCMYK") return &g_cmyk;
        if (name == "Pattern") return &g_pattern;
        auto key = std::make_pair(c.res, std::string(name));
        auto it = cs_.find(key);
        if (it != cs_.end()) return it->second.get();
        const Dict* csd = nullptr;
        if (c.res)
            if (const Obj* o = c.res->get("ColorSpace")) csd = doc_.resourceDictOf(*o);
        if (!csd || !csd->get(name)) {  // abbreviations belong to inline images: elsewhere, only a name no resource has
            if (name == "G" || name == "CalGray") return &g_gray;
            if (name == "RGB" || name == "CalRGB") return &g_rgb;
            if (name == "CMYK") return &g_cmyk;
        }
        auto info = std::make_unique<CSInfo>();
        Obj def = csd && csd->get(name) ? doc_.resolve(*csd->get(name)) : Obj();
        if (def.isNull()) problem(kProblemResource);
        describe(def, *info, 0);
        if (name != "DefaultGray" && name != "DefaultRGB" && name != "DefaultCMYK") defaultBase(c, def, *info);
        CSInfo* r = info.get();
        cs_.emplace(key, std::move(info));
        return r;
    }

    // Whether default colour spaces apply (InterpOptions::defaultColorSpaces, kStrictDefaultColorSpaces).
    bool defaults() const { return opt_.defaultColorSpaces || (opt_.strict & kStrictDefaultColorSpaces); }
    // Default colour spaces (defaults()): the entry DefaultGray, DefaultRGB or DefaultCMYK of the
    // current resources' colour spaces that replaces device space 'dev' (null: none, or one that cannot).
    const Obj* defaultEntry(const Ctx& c, const CSInfo* dev, CSInfo** space = nullptr) {
        if (!defaults() || !c.res) return nullptr;
        const char* name = dev == &g_gray ? "DefaultGray" : dev == &g_rgb ? "DefaultRGB" : dev == &g_cmyk ? "DefaultCMYK" : nullptr;
        if (!name) return nullptr;
        const Obj* o = c.res->get("ColorSpace");
        const Dict* csd = o ? doc_.resourceDictOf(*o) : nullptr;
        const Obj* e = csd ? csd->get(name) : nullptr;
        if (!e) return nullptr;
        CSInfo* d = colorSpace(c, name);
        if (d->comps != dev->comps || d->kind == CSKind::Pattern || d->kind == CSKind::Indexed) return nullptr;
        if (space) *space = d;
        return e;
    }
    CSInfo* deviceDefault(const Ctx& c, CSInfo* dev) {
        CSInfo* d = dev;
        defaultEntry(c, dev, &d);
        return d;
    }
    // The device space a colour space object names (abbreviations too: inline images use them), or null.
    static CSInfo* deviceNamed(const Obj& o) {
        if (o.t != ObjType::Name) return nullptr;
        const std::string_view n = o.str();
        return n == "DeviceGray" || n == "G" ? &g_gray : n == "DeviceRGB" || n == "RGB" ? &g_rgb
             : n == "DeviceCMYK" || n == "CMYK" ? &g_cmyk : nullptr;
    }
    // Where colour space array 'a' names the space it is built on: the base of Indexed, the alternate of
    // Separation and DeviceN (0: none).
    size_t baseSlot(const Array* a) const {
        if (!a || a->v.empty()) return 0;
        const std::string_view fam = doc_.resolve(a->v[0]).str();
        const size_t k = fam == "Indexed" || fam == "I" ? 1 : fam == "Separation" || fam == "DeviceN" ? 2 : 0;
        return k < a->v.size() ? k : 0;
    }
    // 8.6.5.6: a default colour space also replaces the device space an Indexed space is based on, and the
    // alternate of a Separation or DeviceN space (used whenever the colorants are not painted as inks).
    void defaultBase(const Ctx& c, const Obj& def, CSInfo& info) {
        if (!defaults() || !info.alt) return;
        if (info.kind != CSKind::Indexed && info.kind != CSKind::Sep && info.kind != CSKind::N) return;
        const Obj v = doc_.resolve(def);
        if (v.t != ObjType::Arr) return;
        const size_t k = baseSlot(v.a);
        CSInfo* dev = k ? deviceNamed(doc_.resolve(v.a->v[k])) : nullptr;
        if (!dev) return;
        if (CSInfo* d = deviceDefault(c, dev); d != dev) info.alt = std::make_shared<CSInfo>(*d);
    }
    // g, G, rg, RG, k, K under a default colour space: as cs and sc in that space.
    void setDefaultColor(Ctx& c, CSInfo* cs, bool fill) {
        GState& g = c.gs;
        bool pat;
        noteSpots(cs);
        if (fill) {
            g.fillCS = cs;
            g.fillPattern = false;
            g.paint.fillShade = 0;
            g.paint.fill = colorFromOperands(cs, g.fillAlpha, pat);
        } else {
            g.strokeCS = cs;
            g.strokePattern = false;
            g.paint.strokeShade = 0;
            g.paint.stroke = colorFromOperands(cs, g.strokeAlpha, pat);
        }
        setInks(g, fill);
    }
    // An image in a device space replaced by a default one: the image with that space.
    const Stream* defaultImage(const Ctx& c, const Stream* is) {
        if (!defaults()) return is;
        const Obj* o = is->dict->get("ColorSpace");
        if (!o) return is;
        if (const Obj* im = is->dict->get("ImageMask"); im && doc_.resolve(*im).t == ObjType::Bool && doc_.resolve(*im).b)
            return is;
        const Obj v = doc_.resolve(*o);
        if (v.t == ObjType::Arr) {  // Indexed, Separation or DeviceN on a device space: that space replaced
            const size_t k = baseSlot(v.a);
            const CSInfo* dev = k ? deviceNamed(doc_.resolve(v.a->v[k])) : nullptr;
            const Obj* e = dev ? defaultEntry(c, dev) : nullptr;
            if (!e) return is;
            const Obj*& built = withBase_[{v.a, e}];
            if (!built) {
                auto lk = doc_.editLock();
                auto* mr = doc_.arena();
                auto* a = new (mr->allocate(sizeof(Array), alignof(Array))) Array(mr);
                a->v.assign(v.a->v.begin(), v.a->v.end());
                a->v[k] = *e;
                auto* arr = new (mr->allocate(sizeof(Obj), alignof(Obj))) Obj();
                arr->t = ObjType::Arr;
                arr->a = a;
                built = arr;
            }
            return doc_.withEntry(is, "ColorSpace", built);
        }
        const CSInfo* dev = deviceNamed(v);
        const Obj* e = dev ? defaultEntry(c, dev) : nullptr;
        return e ? doc_.withEntry(is, "ColorSpace", e) : is;
    }
    std::map<std::pair<const Array*, const Obj*>, const Obj*> withBase_;  // defaultImage: arrays with a default base

    void describe(const Obj& def, CSInfo& info, int depth) { color_->describe(def, info, depth); }

    // Colour components in 'cs' -> opaque ABGR.
    uint32_t csToRGB(const CSInfo* cs, const float* v, int depth = 0) const { return color_->toRGBA(cs, v, depth); }

    // ---- separations
    // Drawing one plane, outside soft masks.
    bool planar() const { return plane_ >= 0 && maskDepth_ == 0; }
    // Cache keys of forms, glyphs and shadings drawn in a soft mask: their colours differ from the plane's.
    uint64_t maskKey() const { return plane_ >= 0 && maskDepth_ > 0 ? uint64_t(1) << 63 : 0; }
    // The planes colour v in cs paints (v null: every component 1, for spaces whose planes do not depend on it).
    uint64_t inksOf(const CSInfo* cs, const float* v, bool opm1) const {
        float one[32], o[ColorStore::kMaxPlanes];
        if (!v) {
            std::fill(one, one + 32, 1.f);
            v = one;
        }
        return color_->inks(cs, v, *spots_, o, opm1);
    }
    // Paint that leaves this plane as it is is drawn transparent: overprinted colour without this ink, and
    // colorant None, which never marks the page.
    bool skips(uint64_t inks, bool overprint) const {
        if (!planar() || (inks >> plane_ & 1)) return false;
        return (overprint && opt_.overprint) || inks == 0;
    }
    void inkAlpha(GState& g) const {
        if (plane_ < 0) return;
        // The nonzero rule of overprint mode 1 only applies while overprinting: knocked-out 0 0 0 0 paints white.
        const bool op = opt_.overprint;
        g.paint.fill =
            withAlpha(g.paint.fill, skips(g.fillInks[op && g.opm && g.opFill ? 1 : 0], g.opFill) ? 0 : g.fillAlpha);
        g.paint.stroke = withAlpha(g.paint.stroke,
                                   skips(g.strokeInks[op && g.opm && g.opStroke ? 1 : 0], g.opStroke) ? 0 : g.strokeAlpha);
    }
    // The inks paint in this colour marks with a nonzero value (bits 0-3 process, above: spots, all of them
    // when unsure), and those it leaves as they are below when overprinted. Overprint can only change the page
    // when an ink some overprinted paint leaves is marked somewhere on it.
    static InkUse inkUse(const CSInfo* cs, const float* v, int depth = 0) {
        InkUse u;
        constexpr uint64_t kSpots = ~uint64_t(0xf);
        if (!cs || depth > 4) return u;
        switch (cs->kind) {
            case CSKind::Gray:
                u.marks = v && !(v[0] < 1) ? 0 : 8;
                u.leaves[0] = u.leaves[1] = kSpots;
                return u;
            case CSKind::ICC:
            case CSKind::CMYK:
                if (cs->kind == CSKind::CMYK || cs->comps == 4) {
                    u.marks = 0;
                    u.leaves[0] = u.leaves[1] = kSpots;
                    for (int i = 0; i < 4; ++i)
                        if (!v || v[i] > 0) u.marks |= uint64_t(1) << i;
                        else u.leaves[1] |= uint64_t(1) << i;  // nonzero overprint mode
                    return u;
                }
                [[fallthrough]];
            case CSKind::RGB:
            case CSKind::Lab: {
                bool white = v && cs->kind == CSKind::RGB;
                for (int i = 0; white && i < 3; ++i) white = !(v[i] < 1);
                u.marks = white ? 0 : 0xf;
                u.leaves[0] = u.leaves[1] = kSpots;
                return u;
            }
            case CSKind::Indexed: {
                InkUse b = inkUse(cs->alt.get(), nullptr, depth + 1);
                b.leaves[1] = b.leaves[0];
                return b;
            }
            default: return u;  // Separation, DeviceN, patterns
        }
    }
    // A paint: what it marks, and (with overprint on) what it leaves.
    void notePaint(const GState& g, bool fill, bool stroke, const InkUse& fu) {
        if (maskDepth_) return;
        fill = fill && (g.paint.fill >> 24);
        stroke = stroke && (g.paint.stroke >> 24);
        if (fill) {
            out_.inkMarks |= fu.marks;
            if (g.opFill) out_.inkLeaves |= fu.leaves[g.opm];
        }
        if (stroke) {
            out_.inkMarks |= g.strokeMarks;
            if (g.opStroke) out_.inkLeaves |= g.strokeLeaves[g.opm];
        }
    }
    void notePaint(const GState& g, bool fill, bool stroke) {
        InkUse fu;
        fu.marks = g.fillMarks;
        fu.leaves[0] = g.fillLeaves[0];
        fu.leaves[1] = g.fillLeaves[1];
        notePaint(g, fill, stroke, fu);
    }
    // The planes of the colour just set (lastInks_) become the fill's or the stroke's.
    void setInks(GState& g, bool fill) {
        if (lastUseSet_) {
            (fill ? g.fillMarks : g.strokeMarks) = lastUse_.marks;
            uint64_t* l = fill ? g.fillLeaves : g.strokeLeaves;
            l[0] = lastUse_.leaves[0];
            l[1] = lastUse_.leaves[1];
            lastUseSet_ = false;
        }
        if (plane_ < 0) return;
        uint64_t* to = fill ? g.fillInks : g.strokeInks;
        to[0] = lastInks_[0];
        to[1] = lastInks_[1];
        (fill ? g.fillN : g.strokeN) = uint8_t(lastN_);
        std::copy(lastV_, lastV_ + 4, fill ? g.fillV : g.strokeV);
        lastN_ = 0;
        inkAlpha(g);
    }
    // ri and /RI: the intent, and drawing a plane, the current colours converted with it.
    void setIntent(GState& g, std::string_view name) {
        const int i = name == "Perceptual" ? 0 : name == "Saturation" ? 2 : name == "AbsoluteColorimetric" ? 3 : 1;
        if (i == g.intent) return;
        g.intent = uint8_t(i);
        if (plane_ < 0) return;
        syncIntent(g);
        auto again = [&](uint32_t& paint, const CSInfo* cs, const float* v, int n, bool pattern) {
            if (n && cs && !pattern && maskDepth_ == 0) paint = (paint & 0xff000000u) | (csToRGB(cs, v) & 0xffffffu);
        };
        again(g.paint.fill, g.fillCS, g.fillV, g.fillN, g.fillPattern);
        again(g.paint.stroke, g.strokeCS, g.strokeV, g.strokeN, g.strokePattern);
    }
    void syncIntent(const GState& g) {
        if (g.intent == inkIntent_) return;
        inkIntent_ = g.intent;
        inkStore_->setInkIntent(inkIntent_);
    }
    // g, rg, G, RG drawing a plane: through the plane's colour store.
    uint32_t deviceColor(const CSInfo* cs, double alpha) {
        bool pat;
        return colorFromOperands(cs, alpha, pat);
    }
    // The initial colour, black in DeviceGray: as ink when gray is painted as ink.
    void defaultColour(GState& g) const {
        if (plane_ >= 0 || !color_->grayAsInk()) return;
        const float zero = 0;
        const uint32_t k = color_->toRGBA(&g_gray, &zero);
        g.paint.fill = (g.paint.fill & 0xff000000u) | (k & 0xffffffu);
        g.paint.stroke = (g.paint.stroke & 0xff000000u) | (k & 0xffffffu);
    }
    uint64_t shadeInks(uint16_t shade) const {
        return shade && size_t(shade - 1u) < shadeInks_.size() ? shadeInks_[shade - 1u] : ~uint64_t(0);
    }
    // Spot colorants of a colour space, recorded on the page with their process equivalents (full colour only).
    void noteSpots(const CSInfo* cs, int depth = 0) {
        if (!cs || plane_ >= 0 || depth > 4) return;
        if (cs->kind == CSKind::Indexed || cs->kind == CSKind::Pattern) return noteSpots(cs->alt.get(), depth + 1);
        if (cs->kind != CSKind::Sep && cs->kind != CSKind::N) return;
        for (size_t i = 0; i < cs->names.size() && int(i) < cs->comps; ++i) {
            const std::string& n = cs->names[i];
            if (n == "Cyan" || n == "Magenta" || n == "Yellow" || n == "Black" || n == "All" || n == "None") continue;
            bool known = false;
            for (const auto& sp : out_.spots) known = known || sp.name == n;
            if (known || out_.spots.size() + 4 >= size_t(ColorStore::kMaxPlanes)) continue;
            PageDL::Spot sp;
            sp.name = n;
            sp.cmyk.resize(256 * 4);
            static const std::vector<std::string> none;
            for (int t = 0; t < 256; ++t) {
                float v[32] = {0}, alt[32] = {0}, k[ColorStore::kMaxPlanes];
                v[i] = float(t) / 255.f;
                if (cs->tint && cs->alt) {
                    cs->tint->eval(v, alt);
                    color_->inks(cs->alt.get(), alt, none, k, false);
                } else {
                    k[0] = k[1] = k[2] = 0;
                    k[3] = v[i];
                }
                for (int j = 0; j < 4; ++j) sp.cmyk[size_t(t) * 4 + size_t(j)] = uint8_t(std::lround(std::clamp(k[j], 0.f, 1.f) * 255));
            }
            out_.spots.push_back(std::move(sp));
        }
    }

    // Initial colour after cs/CS (8.6.5.x): 0 in each component, 1.0 for Separation/DeviceN, black CMYK.
    uint32_t initialColor(const CSInfo* cs) {
        float v[32] = {0};
        if (cs->kind == CSKind::Sep || cs->kind == CSKind::N) std::fill(v, v + 32, 1.f);
        if (cs->kind == CSKind::CMYK) v[3] = 1;
        useColor(cs, v);
        if (cs->kind == CSKind::Pattern) return 0;
        if (planar()) {
            lastInks_[0] = inksOf(cs, v, false);
            lastInks_[1] = inksOf(cs, v, true);
        }
        return csToRGB(cs, v) & 0x00ffffffu;
    }

    // scn/SCN with a pattern name. Shading patterns resolve to PageDL::shadings; pattern space maps to the
    // default space of the current content stream (its CTM at the start). Tiling patterns: not yet.
    uint16_t patternShade(Ctx& c, bool fill = true) {
        std::string_view name;
        for (int i = 0; i < nops_; ++i)
            if (ops_[i].k == 1) name = ops_[i].s;
        if (name.empty()) return 0;
        const Obj* po = c.res ? c.res->get("Pattern") : nullptr;
        const Dict* pd = po ? doc_.resourceDictOf(*po) : nullptr;
        const Obj* e = pd ? pd->get(name) : nullptr;
        const Dict* d = e ? doc_.resourceDictOf(*e) : nullptr;
        if (!d) {
            problem(kProblemResource);
            return 0;
        }
        const Obj* pt = d->get("PatternType");
        if (pt && doc_.resolve(*pt).num() == 1) return tilingRef(c, *e, fill);
        if (!pt || doc_.resolve(*pt).num() != 2) return 0;
        const Obj* sh = d->get("Shading");
        if (!sh) return 0;
        double m6[6] = {1, 0, 0, 1, 0, 0};
        numArray(d->get("Matrix"), m6, 6);
        Mat pm{m6[0], m6[1], m6[2], m6[3], m6[4], m6[5]};
        uint8_t blend = kBlendNormal;  // of the pattern's own graphics state
        if (const Obj* g = d->get("ExtGState"))
            if (const Dict* gd = doc_.resourceDictOf(*g))
                if (const Obj* bm = gd->get("BM")) blend = blendMode(doc_.resolve(*bm));
        return shadingRef(c, *sh, pm.mul(c.baseCtm), true, blend);
    }

    // Tiling pattern (8.7.3): the cell content becomes a sub-DL in pattern space. Uncoloured cells
    // (PaintType 2) are drawn in the current colour with colour operators ignored.
    std::map<std::tuple<uint64_t, double, double, double, double, double, double, uint32_t>, uint16_t> tileIdx_;
    static constexpr int kMaxTileDepth = 256;  // tiling patterns nested in tiling patterns
    int tileDepth_ = 0;                       // of the cell being interpreted
    struct PendingTile {
        const Stream* s;
        const Dict* res;
        uint32_t dl;
        GState g0;
        bool uncolored;
        int tileDepth;
        std::vector<uint64_t> chain;  // forms and patterns it is drawn from: a cycle back to them is cut
    };
    std::vector<PendingTile> pendingTiles_;

    // Interprets the cells of the tiling patterns met so far, and of those they use in turn.
    void drainTiles() {
        for (size_t i = 0; i < pendingTiles_.size(); ++i) {
            PendingTile t = std::move(pendingTiles_[i]);
            std::vector<uint64_t> forms = std::move(activeForms_);
            activeForms_ = std::move(t.chain);
            tileDepth_ = t.tileDepth;
            // No BBox clip in the cell: the rasterizer clips each copy itself (a pixel-snapped rect clip here
            // would drop partial pixels of cells only a pixel or two wide).
            runForm(t.s, t.res, t.dl, t.g0, 1, nullptr, Mat{}, t.uncolored);
            activeForms_ = std::move(forms);
        }
        pendingTiles_.clear();
        tileDepth_ = 0;
    }

    // ---- blend modes of patterns
    // What a pattern paints is composited with the page in the blend modes set inside it (8.7.3.1, 11.6.7). One
    // mode for all of it becomes the mode of whatever is painted with the pattern. A fill whose cells use several
    // is replaced by the copies of the cell it shows, clipped to it: each then meets the page in its own mode.
    static constexpr double kMaxBlendCopies = 4096;  // of a fill; more keep the cell composited as a whole
    size_t blendCopies_ = 0;                         // made so far, at most kMaxAllBlendCopies
    static constexpr size_t kMaxAllBlendCopies = size_t(1) << 16;
    std::unordered_map<uint32_t, int> cellBlend_;    // per list: a mode, or Shading::kMixedBlend

    // The mode of the patterns a command paints with (Normal when its fill's and its stroke's are not the same).
    int patternBlend(const Cmd& c) const {
        if (c.op != Op::Path && c.op != Op::Glyphs && !(c.op == Op::Image && (c.flags & kStencil))) return kBlendNormal;
        if (c.paint >= out_.paints.size()) return kBlendNormal;
        const Paint& p = out_.paints[c.paint];
        if (p.blend != kBlendNormal) return kBlendNormal;
        auto of = [&](uint16_t r) { return r && r <= out_.shadings.size() ? int(out_.shadings[r - 1u].blend) : int(kBlendNormal); };
        const bool image = c.op == Op::Image, fill = image || (c.flags & kFill), stroke = !image && (c.flags & kStroke);
        if (fill && stroke) return of(p.fillShade) == of(p.strokeShade) ? of(p.fillShade) : int(kBlendNormal);
        return fill ? of(p.fillShade) : stroke ? of(p.strokeShade) : int(kBlendNormal);
    }

    int cellBlend(uint32_t dl, int depth = 0) {
        if (auto it = cellBlend_.find(dl); it != cellBlend_.end()) return it->second;
        cellBlend_[dl] = kBlendNormal;  // a list that reaches itself
        int mode = -1;
        for (const Cmd& c : out_.dls[dl].cmds) {
            int m;
            if (c.op == Op::Path || c.op == Op::Glyphs || c.op == Op::Image || c.op == Op::Shading) {
                m = c.paint < out_.paints.size() ? int(out_.paints[c.paint].blend) : int(kBlendNormal);
                if (m == kBlendNormal) m = patternBlend(c);
            } else if (c.op == Op::Instance && c.b < out_.dls.size()) {
                if ((c.flags & kGroup) && c.paint > 0 && c.paint <= out_.groups.size()) m = out_.groups[c.paint - 1].blend;
                else m = depth < 16 ? cellBlend(c.b, depth + 1) : int(kBlendNormal);
            } else {
                continue;
            }
            if (mode < 0) mode = m;
            if (m != mode) mode = Shading::kMixedBlend;
            if (mode == Shading::kMixedBlend) break;
        }
        return cellBlend_[dl] = mode < 0 ? int(kBlendNormal) : mode;
    }

    void blendPatterns() {
        bool any = false;
        for (size_t k = out_.shadings.size(); k-- > 0;) {  // a pattern met in a cell comes after the cell's own
            Shading& S = out_.shadings[k];
            if (S.type == Shading::kTiling && S.cell < out_.dls.size()) S.blend = uint8_t(cellBlend(S.cell));
            any |= S.blend != kBlendNormal;
        }
        if (!any) return;
        for (size_t l = 0, lists = out_.dls.size(); l < lists; ++l)
            for (size_t i = 0; i < out_.dls[l].cmds.size(); ++i) {
                Cmd& c = out_.dls[l].cmds[i];
                const int m = patternBlend(c);
                if (m == kBlendNormal) continue;
                if (m == Shading::kMixedBlend) {
                    copiesOfCell(uint32_t(l), i);
                    continue;
                }
                Paint p = out_.paints[c.paint];
                p.blend = uint8_t(m);
                c.paint = paintIndex(p);
            }
    }

    // Replaces a fill with a tiling pattern (command i of list l) by the copies of the cell.
    void copiesOfCell(uint32_t l, size_t i) {
        const Cmd c = out_.dls[l].cmds[i];
        if (c.op != Op::Path || (c.flags & (kStroke | kChunked)) || !(c.flags & kFill)) return;
        const Paint& p = out_.paints[c.paint];
        if ((p.fill >> 24) != 255) return;
        const Shading& S = out_.shadings[p.fillShade - 1u];
        const Mat pm = S.m;
        const uint32_t cell = S.cell;
        const double ax = std::fabs(S.xstep), ay = std::fabs(S.ystep), det = pm.a * pm.d - pm.b * pm.c;
        const float bb[4] = {S.bbox[0], S.bbox[1], S.bbox[2], S.bbox[3]};
        if (!(std::fabs(det) > 1e-30) || !std::isfinite(det) || !(bb[2] > bb[0]) || !(bb[3] > bb[1])) return;
        const Box fb = out_.dls[l].box(c);
        double u0 = 1e300, v0 = 1e300, u1 = -1e300, v1 = -1e300;  // the fill's box in pattern space
        for (int k = 0; k < 4; ++k) {
            const double x = fb[k & 1 ? 2 : 0] - pm.e, y = fb[k & 2 ? 3 : 1] - pm.f;
            const double u = (pm.d * x - pm.c * y) / det, v = (pm.a * y - pm.b * x) / det;
            u0 = std::min(u0, u), u1 = std::max(u1, u), v0 = std::min(v0, v), v1 = std::max(v1, v);
        }
        const double ka = std::ceil((u0 - bb[2]) / ax), kb = std::floor((u1 - bb[0]) / ax);
        const double la = std::ceil((v0 - bb[3]) / ay), lb = std::floor((v1 - bb[1]) / ay);
        const double n = (kb - ka + 1) * (lb - la + 1);
        if (!(kb >= ka) || !(lb >= la) || !(n <= kMaxBlendCopies) || double(blendCopies_) + n > double(kMaxAllBlendCopies)) return;
        blendCopies_ += size_t(n);
        const uint8_t box[] = {uint8_t(Verb::Move), uint8_t(Verb::Line), uint8_t(Verb::Line), uint8_t(Verb::Line), uint8_t(Verb::Close)};
        const uint32_t one = uint32_t(out_.dls.size()), all = one + 1;
        out_.dls.resize(out_.dls.size() + 2);
        {  // a copy: the cell within its box
            DL& o = out_.dls[one];
            o.setFrame(bb[0], bb[1], bb[2], bb[3]);
            o.verbs.assign(box, box + 5);
            for (float v : {bb[0], bb[1], bb[2], bb[1], bb[2], bb[3], bb[0], bb[3]}) o.pts.push_back(v);
            Cmd push{Op::ClipPush, 0, 0, 0, 0, 5, 0, {}}, in{Op::Instance, 0, 0, 0, matIndex(one, Mat{}), cell, 0, {}};
            o.setBox(push, bb[0], bb[1], bb[2], bb[3]);
            o.setBox(in, bb[0], bb[1], bb[2], bb[3]);
            o.cmds.push_back(push);
            o.cmds.push_back(in);
            o.cmds.push_back(Cmd{Op::ClipPop, 0, 0, 0, 0, 0, 0, {}});
        }
        const DL& from = out_.dls[l];
        DL& o = out_.dls[all];
        o.setFrame(fb[0], fb[1], fb[2], fb[3]);
        size_t np = 0;
        for (uint32_t k = 0; k < c.b; ++k) {
            const Verb v = Verb(from.verbs[c.a + k]);
            o.verbs.push_back(from.verbs[c.a + k]);
            np += v == Verb::Cubic ? 3 : v == Verb::Close ? 0 : 1;
        }
        for (size_t k = 0; k < np * 2; ++k) o.pts.push_back(from.pts[size_t(c.c) * 2 + k]);
        const uint8_t cf = uint8_t((c.flags & kEvenOdd ? kClipEvenOdd : 0) | (c.flags & kOpposite ? kClipOpposite : 0));
        Cmd push{Op::ClipPush, cf, 0, 0, 0, c.b, 0, {}};
        o.setBox(push, fb[0], fb[1], fb[2], fb[3]);
        o.cmds.push_back(push);
        for (double y = la; y <= lb; ++y)
            for (double x = ka; x <= kb; ++x) {
                const Mat at = Mat{1, 0, 0, 1, x * ax, y * ay}.mul(pm);
                float q[4] = {FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX};
                for (int k = 0; k < 4; ++k) {
                    const double px = bb[k & 1 ? 2 : 0], py = bb[k & 2 ? 3 : 1];
                    const float X = float(at.a * px + at.c * py + at.e), Y = float(at.b * px + at.d * py + at.f);
                    q[0] = std::min(q[0], X), q[1] = std::min(q[1], Y), q[2] = std::max(q[2], X), q[3] = std::max(q[3], Y);
                }
                Cmd in{Op::Instance, 0, 0, 0, matIndex(all, at), one, 0, {}};
                o.setBox(in, q[0], q[1], q[2], q[3]);
                o.cmds.push_back(in);
            }
        o.cmds.push_back(Cmd{Op::ClipPop, 0, 0, 0, 0, 0, 0, {}});
        Cmd in{Op::Instance, 0, c.ocg, 0, matIndex(l, Mat{}), all, 0, {}};
        out_.dls[l].setBox(in, fb[0], fb[1], fb[2], fb[3]);
        out_.dls[l].cmds[i] = in;
    }

    uint16_t tilingRef(Ctx& c, const Obj& ref, bool fill) {
        Obj po = doc_.resolve(ref);
        if (po.t != ObjType::Strm) return 0;
        if (out_.shadings.size() >= 65000 || tileDepth_ >= kMaxTileDepth) {
            out_.dropped |= tileDepth_ >= kMaxTileDepth ? kDropPatternDepth : kDropShadingCount;
            return 0;
        }
        const Dict* d = po.s->dict;
        double m6[6] = {1, 0, 0, 1, 0, 0}, bb[4], xs = 0, ys = 0;
        numArray(d->get("Matrix"), m6, 6);
        if (!numArray(d->get("BBox"), bb, 4)) return 0;
        if (const Obj* o = d->get("XStep")) xs = doc_.resolve(*o).num();
        if (const Obj* o = d->get("YStep")) ys = doc_.resolve(*o).num();
        if (!(std::fabs(xs) > 1e-9) || !(std::fabs(ys) > 1e-9) || !std::isfinite(xs) || !std::isfinite(ys)) return 0;
        int paintType = d->get("PaintType") ? toInt(doc_.resolve(*d->get("PaintType")).num()) : 1;
        uint32_t colour = paintType == 2 ? ((fill ? c.gs.paint.fill : c.gs.paint.stroke) | 0xff000000u) : 0;
        Mat pm{m6[0], m6[1], m6[2], m6[3], m6[4], m6[5]};
        Mat full = pm.mul(c.baseCtm);
        uint64_t key = ref.t == ObjType::Ref ? ref.ref.num : uint64_t(reinterpret_cast<uintptr_t>(d));
        auto ck = std::make_tuple(key, full.a, full.b, full.c, full.d, full.e, full.f, colour);
        // A pattern drawn within its own cell is cut there, before the cells already made are looked up: the
        // cell would otherwise be found among them and the pattern would contain itself.
        if (std::find(activeForms_.begin(), activeForms_.end(), key) != activeForms_.end()) return 0;
        if (auto it = tileIdx_.find(ck); it != tileIdx_.end()) return it->second;
        Shading S;
        S.type = Shading::kTiling;
        S.m = full;
        S.hasBBox = 1;
        S.bbox[0] = float(std::min(bb[0], bb[2])); S.bbox[1] = float(std::min(bb[1], bb[3]));
        S.bbox[2] = float(std::max(bb[0], bb[2])); S.bbox[3] = float(std::max(bb[1], bb[3]));
        S.xstep = float(xs); S.ystep = float(ys);
        const Dict* fres = c.res;
        if (const Obj* r = d->get("Resources"))
            if (const Dict* rd = doc_.dictOf(*r)) fres = rd;
        uint32_t sub = uint32_t(out_.dls.size());
        out_.dls.emplace_back();
        {
            double w = std::max(S.bbox[2] - S.bbox[0], S.bbox[3] - S.bbox[1]);
            out_.dls[sub].setFrame(S.bbox[0] - w, S.bbox[1] - w, S.bbox[2] + w, S.bbox[3] + w);
        }
        GState g0;  // a pattern starts from the default graphics state (not the current one)
        g0.fillCS = g0.strokeCS = &g_gray;
        defaultColour(g0);
        if (paintType == 2) {
            g0.paint.fill = g0.paint.stroke = colour;
        }
        // The cell is interpreted later, from the top of the stack (drainTiles): it starts from the default
        // graphics state in its own space, so nothing of the current state is needed, and patterns nested
        // dozens of levels deep cost no stack.
        std::vector<uint64_t> chain = activeForms_;
        chain.push_back(key);
        pendingTiles_.push_back({po.s, fres, sub, g0, paintType == 2, tileDepth_ + 1, std::move(chain)});
        S.cell = sub;
        out_.shadings.push_back(std::move(S));
        uint16_t r = uint16_t(out_.shadings.size());
        tileIdx_.emplace(ck, r);
        return r;
    }

    // ------------------------------------------------------------- shadings
    std::map<std::tuple<uint64_t, double, double, double, double, double, double, int>, uint16_t> shadeIdx_;

    template <int N>
    struct MeshV { float x, y; float c[N]; };
    struct MeshE { float x, y; uint32_t c; float t; };  // a mesh vertex as stored
    // Bit reader over mesh data: the whole decoded stream, or a window over a Flate stream inflated as read.
    struct MeshBits {
        const uint8_t* p;
        size_t n, bit = 0;
        InflatePipe* src = nullptr;
        std::vector<uint8_t> win;
        bool has(int k) {
            while (bit + size_t(k) > n * 8 && src && more(size_t(k))) {}
            return bit + size_t(k) <= n * 8;
        }
        // Drops the bytes read and appends more of the stream (at least enough for k bits when there are).
        bool more(size_t k) {
            const size_t used = bit >> 3;
            win.erase(win.begin(), win.begin() + ptrdiff_t(used));
            bit -= used * 8;
            const size_t keep = win.size();
            const size_t want = std::max<size_t>(size_t(1) << 20, (bit + k + 7) / 8 - keep + 4096);
            win.resize(keep + want);
            const size_t got = src->read(win.data() + keep, want);
            win.resize(keep + got);
            p = win.data();
            n = win.size();
            if (got == 0) src = nullptr;
            return got > 0;
        }
        double get(int k) {  // k <= 32, normalized to [0, 1]
            return k ? double(raw(k)) / double((uint64_t(1) << k) - 1) : 0.0;
        }
        uint32_t raw(int k) {  // k <= 32
            if (k <= 0) return 0;
            const size_t at = bit >> 3;
            if (at + 8 <= n) {  // the next 64 bits at once
                uint64_t w = 0;
                for (int i = 0; i < 8; ++i) w = w << 8 | p[at + size_t(i)];
                const uint32_t v = uint32_t((w << (bit & 7)) >> (64 - k));
                bit += size_t(k);
                return v;
            }
            uint32_t v = 0;
            for (int i = 0; i < k; ++i, ++bit) v = v << 1 | ((p[bit >> 3] >> (7 - (bit & 7))) & 1);
            return v;
        }
        void align() { bit = (bit + 7) & ~size_t(7); }
    };

    // Resolves a shading into PageDL::shadings (m: shading space -> DL space). Returns 1 + index, 0 if
    // unsupported. 'pattern': used as a shading pattern (Background applies).
    uint16_t shadingRef(Ctx& c, const Obj& ref, const Mat& m, bool pattern, uint8_t blend = kBlendNormal) {
        Obj sh = doc_.resolve(ref);
        const Dict* d = sh.t == ObjType::Strm ? sh.s->dict : sh.t == ObjType::Dct ? sh.d : nullptr;
        if (!d) return 0;
        uint64_t key = ref.t == ObjType::Ref ? ref.ref.num : uint64_t(reinterpret_cast<uintptr_t>(d));
        auto ck = std::make_tuple(key ^ maskKey(), m.a, m.b, m.c, m.d, m.e, m.f, int(pattern) | blend << 1);
        if (auto it = shadeIdx_.find(ck); it != shadeIdx_.end()) return it->second;
        lastShadeInks_ = ~uint64_t(0);
        lastShadeUse_ = InkUse{};
        uint16_t r = buildShading(c, sh, d, m, pattern);
        if (r) {
            out_.shadings[r - 1u].blend = blend;
            shadeInks_.resize(out_.shadings.size(), ~uint64_t(0));
            shadeInks_[r - 1u] = lastShadeInks_;
            shadeUse_.resize(out_.shadings.size());
            shadeUse_[r - 1u] = lastShadeUse_;
        }
        shadeIdx_.emplace(ck, r);
        return r;
    }

    uint16_t buildShading(Ctx& c, const Obj& sh, const Dict* d, const Mat& m, bool pattern) {
        if (out_.shadings.size() >= 65000) {
            out_.dropped |= kDropShadingCount;
            return 0;
        }
        Shading S;
        S.type = small(d->get("ShadingType") ? doc_.resolve(*d->get("ShadingType")).num() : 0, 255);
        if (S.type < 1 || S.type > 7) return 0;
        S.m = m;
        CSInfo cs;
        if (const Obj* cso = d->get("ColorSpace")) {
            Obj cv = doc_.resolve(*cso);
            if (cv.t == ObjType::Name && cv.str() != "DeviceGray" && cv.str() != "DeviceRGB" && cv.str() != "DeviceCMYK" &&
                cv.str() != "Pattern")
                cs = *colorSpace(c, cv.str());  // non-standard: a resource name
            else
                describe(cv, cs, 0);
            if (cv.t == ObjType::Name) {
                const std::string_view cn = cv.str();
                CSInfo* dev = cn == "DeviceGray" ? &g_gray : cn == "DeviceRGB" ? &g_rgb : cn == "DeviceCMYK" ? &g_cmyk : nullptr;
                if (CSInfo* def = dev ? deviceDefault(c, dev) : nullptr; def && def != dev) cs = *def;
            }
            else defaultBase(c, cv, cs);
        }
        if (cs.kind == CSKind::Pattern) return 0;
        noteSpots(&cs);
        lastShadeUse_ = inkUse(&cs, nullptr);
        lastShadeUse_.leaves[1] = lastShadeUse_.leaves[0];
        if (planar()) lastShadeInks_ = inksOf(&cs, nullptr, false);
        std::unique_ptr<PdfFunction> fn;
        if (const Obj* fo = d->get("Function")) {
            fn = PdfFunction::parse(doc_, *fo);
            // A shading's function takes one input (type 1: two). One of very many is a mistake, which draws nothing.
            if (!fn || fn->nIn > 16) return 0;
            if (S.type == 1 && (opt_.fastPaths & kFastCalculator)) fn = fastCalculator(doc_, *fo, std::move(fn), opt_.fastPaths);
        }
        auto colorOf = [&](const float* comp) -> uint32_t {
            if (!fn) return csToRGB(&cs, comp);
            // One input (t; type 1 has its own path); a function asking for more reads zeros.
            float in[PdfFunction::kMaxIn] = {0}, out[PdfFunction::kMaxOut] = {0};
            in[0] = comp[0];
            fn->eval(in, out);
            return csToRGB(&cs, out);
        };
        double v[kMaxComps];
        if (pattern && cs.comps <= kMaxComps && numArray(d->get("Background"), v, std::max(1, cs.comps))) {
            float f[kMaxComps] = {0};
            for (int i = 0; i < cs.comps; ++i) f[i] = float(v[i]);
            S.hasBackground = 1;
            S.background = csToRGB(&cs, f);
        }
        if (numArray(d->get("BBox"), v, 4)) {
            S.hasBBox = 1;
            S.bbox[0] = float(std::min(v[0], v[2])); S.bbox[1] = float(std::min(v[1], v[3]));
            S.bbox[2] = float(std::max(v[0], v[2])); S.bbox[3] = float(std::max(v[1], v[3]));
        }
        double dom[4] = {0, 1, 0, 1};
        if (S.type == 1) {
            if (!fn || fn->nIn != 2) return 0;
            numArray(d->get("Domain"), dom, 4);
            double fm[6] = {1, 0, 0, 1, 0, 0};
            numArray(d->get("Matrix"), fm, 6);
            S.fmat = {fm[0], fm[1], fm[2], fm[3], fm[4], fm[5]};
            for (int i = 0; i < 4; ++i) S.domain[i] = float(dom[i]);
            struct Fn final : Shading::Func {
                std::shared_ptr<ColorStore> keep;  // the interpreter's own store, when it made one
                const ColorStore* store = nullptr;
                CSInfo cs;
                std::unique_ptr<PdfFunction> fn;
                uint32_t color(const double* in) const override {
                    float out[PdfFunction::kMaxOut] = {0};
                    fn->evalD(in, out);
                    return store->toRGBA(&cs, out);
                }
                void colors(const double* in, int n, uint32_t* out) const override {
                    constexpr int kChunk = 256;
                    float o[kChunk * PdfFunction::kMaxOut + kMaxComps];
                    const int k = fn->nOut;
                    for (int i = 0; i < n; i += kChunk) {
                        const int m = std::min(kChunk, n - i);
                        std::fill(o, o + m * k + kMaxComps, 0.f);  // the space may have more components than outputs
                        fn->evalBatchD(in + 2 * i, o, m);
                        for (int j = 0; j < m; ++j) out[i + j] = store->toRGBA(&cs, o + j * k);
                    }
                }
                double cost() const override { return fn->cost(); }
                bool colorsAccel(const double* in, int n, uint32_t* out) const override {
                    std::vector<float> o(size_t(n) * size_t(fn->nOut) + size_t(kMaxComps), 0.f);
                    if (!fn->evalAccelD(in, o.data(), n)) return false;
                    for (int j = 0; j < n; ++j) out[j] = store->toRGBA(&cs, o.data() + size_t(j) * size_t(fn->nOut));
                    return true;
                }
            };
            auto f = std::make_shared<Fn>();
            f->keep = ownColor_;
            f->store = color_;
            f->cs = cs;
            f->fn = std::move(fn);
            S.func = std::move(f);
        } else if (S.type == 2 || S.type == 3) {
            int nco = S.type == 2 ? 4 : 6;
            if (!numArray(d->get("Coords"), v, nco)) return 0;
            for (int i = 0; i < nco; ++i) S.coords[i] = float(v[i]);
            if (S.type == 3 && v[2] < 0 && v[5] < 0) return 0;  // circles of negative radius are not drawn
            double t01[2] = {0, 1};
            numArray(d->get("Domain"), t01, 2);
            if (const Obj* e = d->get("Extend")) {
                Obj ea = doc_.resolve(*e);
                if (ea.t == ObjType::Arr && ea.a->v.size() >= 2) {
                    Obj e0 = doc_.resolve(ea.a->v[0]), e1 = doc_.resolve(ea.a->v[1]);
                    S.extend0 = e0.t == ObjType::Bool && e0.b;
                    S.extend1 = e1.t == ObjType::Bool && e1.b;
                }
            }
            if (!fn) return 0;
            fillLut(S, colorOf, float(t01[0]), float(t01[1]));
        } else {
            if (sh.t != ObjType::Strm) return 0;
            if (!(fn || cs.comps <= 8 ? decodeMesh<8>(sh.s, d, S, cs, fn.get(), colorOf)
                                      : decodeMesh<kMaxComps>(sh.s, d, S, cs, fn.get(), colorOf))) return 0;
            if (S.tri.empty() && S.lattice.empty()) return 0;
        }
        out_.shadings.push_back(std::move(S));
        return uint16_t(out_.shadings.size());
    }

    template <class F>
    void fillLut(Shading& S, F& colorOf, float t0, float t1) {
        S.lut.resize(512);
        for (int i = 0; i < 512; ++i) {
            float t = t0 + (t1 - t0) * float(i) / 511.f;
            S.lut[size_t(i)] = colorOf(&t);
        }
    }

    // Types 4-7: vertex data -> triangles in shading space. Patches are tessellated on an N x N grid.
    // N: room for the components of a vertex, at least as many as the space has (8 in all but rare files).
    template <int N, class F>
    bool decodeMesh(const Stream* st, const Dict* d, Shading& S, const CSInfo& cs, PdfFunction* fn, F& colorOf) {
        auto inum = [&](const char* k) { const Obj* o = d->get(k); return o ? toInt(doc_.resolve(*o).num()) : 0; };
        int bpc = inum("BitsPerCoordinate"), bpcomp = inum("BitsPerComponent"), bpf = inum("BitsPerFlag");
        int nc = fn ? 1 : cs.comps;
        if (bpc < 1 || bpc > 32 || bpcomp < 1 || bpcomp > 16 || nc < 1 || nc > N) return false;
        if (S.type != 5 && bpf != 2 && bpf != 4 && bpf != 8) return false;
        double dec[4 + 2 * N];
        if (!numArray(d->get("Decode"), dec, 4 + 2 * nc)) return false;
        // A large Flate stream is inflated as it is read (meshes of millions of vertices hold hundreds of MB).
        // Smaller ones are decoded whole, about twice as fast: their vertices take more memory than the data.
        std::vector<uint8_t> data;
        std::unique_ptr<InflatePipe> reader;
        if (st->len >= kMeshPipeMin) reader = InflatePipe::open(doc_, st, true, (opt_.fastPaths & kFastFlateBytes) != 0);
        if (!reader && (!doc_.decode(st, data, false) || data.empty())) return false;
        // Fast path kFastLatticeMesh: a large lattice whose colours may be worked out on several threads (a
        // parametric value, DeviceRGB, or one tint without separations) is read from the same pipe, its rows
        // decoded on several threads while the pipe inflates the next piece.
        const bool fastLattice = reader && S.type == 5 && (opt_.fastPaths & kFastLatticeMesh) && plane_ < 0 &&
                                 (fn || (cs.comps == 1 && (cs.kind == CSKind::Sep || cs.kind == CSKind::N)) || cs.kind == CSKind::RGB);
        MeshBits B{data.data(), data.size(), 0, reader.get(), {}};
        // A single tint (Separation, or DeviceN of one colorant) is interpolated as a tint and only then taken
        // to colour, like a parametric value through a function (8.7.4.5.5: colours are interpolated in the
        // shading's colour space); the tint transform need not be linear.
        const bool byT = fn || (cs.comps == 1 && (cs.kind == CSKind::Sep || cs.kind == CSKind::N));
        float t0 = 0, t1 = 1;
        if (byT) { t0 = float(dec[4]); t1 = float(dec[5]); }  // the parametric (or tint) range of the vertex data
        if (byT) { S.useT = 1; fillLut(S, colorOf, t0, t1); }
        using V = MeshV<N>;
        auto readV = [&](V& o, MeshBits& in) {
            o.x = float(dec[0] + in.get(bpc) * (dec[1] - dec[0]));
            o.y = float(dec[2] + in.get(bpc) * (dec[3] - dec[2]));
            for (int i = 0; i < nc; ++i) o.c[i] = float(dec[4 + 2 * i] + in.get(bpcomp) * (dec[5 + 2 * i] - dec[4 + 2 * i]));
        };
        const size_t maxV = 3u << 21;          // triangle vertices (types 4, 6, 7): 75 MB
        const size_t maxLattice = kMaxLatticeVertices;  // lattice vertices (type 5): 400 MB with its levels
        // A vertex as stored: its colour (or parametric value) worked out once, however many triangles share it.
        auto prep = [&](const V& a) {
            MeshE e{a.x, a.y, 0, 0.f};
            if (byT) e.t = t1 != t0 ? std::clamp((a.c[0] - t0) / (t1 - t0), 0.f, 1.f) : 0.f;
            else e.c = colorOf(a.c);
            return e;
        };
        auto put = [&](const MeshE& e) {
            S.tri.push_back(e.x); S.tri.push_back(e.y);
            if (byT) S.triT.push_back(e.t);
            else S.triC.push_back(e.c);
        };
        auto emit = [&](const V& a) { put(prep(a)); };
        auto triangle = [&](const V& a, const V& b, const V& cc) {
            if (S.tri.size() / 2 >= maxV) {
                out_.dropped |= kDropMeshSize;
                return;
            }
            emit(a); emit(b); emit(cc);
        };
        // Colours are interpolated in the shading's space (8.7.4.5.5). Lab is far from linear in RGB, where triangles
        // are filled, so there a triangle is cut in parts small enough for the two to agree. Each edge is cut or not by
        // its own two ends alone: the triangles on its two sides cut it alike.
        const bool curved = !byT && cs.kind == CSKind::Lab;
        auto between = [nc](const V& a, const V& b, float t) {
            V m{};
            m.x = a.x * (1 - t) + b.x * t;
            m.y = a.y * (1 - t) + b.y * t;
            for (int i = 0; i < nc; ++i) m.c[i] = a.c[i] * (1 - t) + b.c[i] * t;
            return m;
        };
        auto bends = [&](const V& a, const V& b) {
            const uint32_t ca = colorOf(a.c), cb = colorOf(b.c);
            for (const float t : {0.5f, 0.25f, 0.75f}) {
                const uint32_t cm = colorOf(between(a, b, t).c);
                for (int sh = 0; sh < 24; sh += 8) {
                    const float straight = float((ca >> sh) & 255) * (1 - t) + float((cb >> sh) & 255) * t;
                    if (std::fabs(float((cm >> sh) & 255) - straight) > 2.f) return true;
                }
            }
            return false;
        };
        auto cutTriangle = [&](auto&& self, const V& a, const V& b, const V& cc, int depth) -> void {
            const bool more = depth < 6 && S.tri.size() / 2 < maxV / 4;
            const bool ab = more && bends(a, b), bc = more && bends(b, cc), ca = more && bends(cc, a);
            if (!ab && !bc && !ca) return triangle(a, b, cc);
            const V mab = between(a, b, 0.5f), mbc = between(b, cc, 0.5f), mca = between(cc, a, 0.5f);
            const int next = depth + 1;
            if (ab && bc && ca) {
                self(self, a, mab, mca, next);
                self(self, mab, b, mbc, next);
                self(self, mca, mbc, cc, next);
                self(self, mab, mbc, mca, next);
            } else if (ab && bc) {
                self(self, mab, b, mbc, next);
                self(self, a, mab, mbc, next);
                self(self, a, mbc, cc, next);
            } else if (bc && ca) {
                self(self, mbc, cc, mca, next);
                self(self, b, mbc, mca, next);
                self(self, b, mca, a, next);
            } else if (ca && ab) {
                self(self, mca, a, mab, next);
                self(self, cc, mca, mab, next);
                self(self, cc, mab, b, next);
            } else if (ab) {
                self(self, a, mab, cc, next);
                self(self, mab, b, cc, next);
            } else if (bc) {
                self(self, b, mbc, a, next);
                self(self, mbc, cc, a, next);
            } else {
                self(self, cc, mca, b, next);
                self(self, mca, a, b, next);
            }
        };
        auto fillTriangle = [&](const V& a, const V& b, const V& cc) {
            if (curved) cutTriangle(cutTriangle, a, b, cc, 0);
            else triangle(a, b, cc);
        };
        int vbits = 2 * bpc + nc * bpcomp;
        // Fast path kFastMeshSplit: the same triangles, made on several threads. Not the separations' planes, whose
        // colours are worked out on one, nor the triangles of curved colours, cut as the mesh so far allows.
        const bool split = (opt_.fastPaths & kFastMeshSplit) && plane_ < 0 && !curved && ThreadLimit::threads(8) > 1;
        bool wide = false;  // worked on by several threads
        struct Count {
            const bool& on;
            uint64_t& n;
            ~Count() { n += on; }
        } count{wide, out_.st.splitMeshes};
        // More of a large stream after the bits of B not read yet; false when there is none.
        auto refill = [&](size_t bytes) { return B.src && B.more(bytes * 8); };
        if (S.type == 4 && split) {
            // Every record begins on a byte: a flag and a vertex. The vertices are worked out on the threads, and the
            // flags tell which three make each triangle.
            const size_t rec = (size_t(bpf + vbits) + 7) / 8, need = size_t(bpf + vbits);
            std::vector<MeshE> v(3);  // the last three so far, then those of the records at hand
            std::vector<uint32_t> tri;
            uint32_t a = 0, b = 1, e = 2;
            int have = 0;
            for (bool any = B.has(int(need)); any && !(out_.dropped & kDropMeshSize);) {
                const size_t left = B.n - (B.bit >> 3);
                const size_t n = left * 8 < need ? 0 : (left * 8 - need) / (rec * 8) + 1;
                const uint8_t* p0 = B.p + (B.bit >> 3);
                v.resize(3 + n);
                const int nt = MeshSplit::threads(n);
                wide = wide || nt > 1;
                forkJoin(nt, [&](int i) {
                    MeshBits in{p0, left, 0, nullptr, {}};
                    for (size_t k = n * size_t(i) / size_t(nt), k1 = n * size_t(i + 1) / size_t(nt); k < k1; ++k) {
                        in.bit = k * rec * 8 + size_t(bpf);
                        V nv{};
                        readV(nv, in);
                        v[3 + k] = prep(nv);
                    }
                });
                tri.clear();
                const size_t room = (maxV - std::min(maxV, S.tri.size() / 2) + 2) / 3;
                MeshBits in{p0, left, 0, nullptr, {}};
                for (size_t k = 0; k < n; ++k) {
                    in.bit = k * rec * 8;
                    const int f = int(in.raw(bpf) & 3);
                    const uint32_t at = uint32_t(3 + k);
                    if (f != 0 && have == 0) continue;
                    if (f == 0 || have < 3) {
                        if (f == 0 && have >= 3) have = 0;
                        (have == 0 ? a : have == 1 ? b : e) = at;
                        if (++have < 3) continue;
                    } else if (f == 1) {
                        a = b; b = e; e = at;
                    } else {
                        b = e; e = at;
                    }
                    if (tri.size() / 3 >= room) {
                        out_.dropped |= kDropMeshSize;
                        break;
                    }
                    tri.insert(tri.end(), {a, b, e});
                }
                const size_t base = S.tri.size() / 2;
                S.tri.resize((base + tri.size()) * 2);
                if (byT) S.triT.resize(base + tri.size());
                else S.triC.resize(base + tri.size());
                forkJoin(nt, [&](int i) {
                    for (size_t k = tri.size() * size_t(i) / size_t(nt), k1 = tri.size() * size_t(i + 1) / size_t(nt); k < k1; ++k) {
                        const MeshE& q = v[tri[k]];
                        S.tri[(base + k) * 2] = q.x; S.tri[(base + k) * 2 + 1] = q.y;
                        if (byT) S.triT[base + k] = q.t;
                        else S.triC[base + k] = q.c;
                    }
                });
                const MeshE last[3] = {v[a], v[b], v[e]};
                std::copy(last, last + 3, v.begin());
                a = 0, b = 1, e = 2;
                B.bit += n * rec * 8;
                any = B.bit <= B.n * 8 && refill(size_t(4) << 20) && B.has(int(need));
            }
        } else if (S.type == 4) {
            // other readers start each vertex on a byte boundary
            V va{}, vb{}, vc{};
            int have = 0;
            while (B.has(bpf + vbits)) {
                int f = int(B.raw(bpf) & 3);  // only the two low bits count
                V nv{};
                readV(nv, B);
                B.align();
                if (have < 3 && f != 0 && have == 0) continue;  // must start with a free vertex
                if (f == 0 || have < 3) {
                    if (f == 0 && have >= 3) have = 0;
                    (have == 0 ? va : have == 1 ? vb : vc) = nv;
                    if (++have == 3) fillTriangle(va, vb, vc);
                    continue;
                }
                if (f == 1) { va = vb; vb = vc; vc = nv; }
                else { vb = vc; vc = nv; }  // f == 2: (va, vc, new)
                fillTriangle(va, vb, vc);
            }
        } else if (S.type == 5 && curved) {  // as triangles, to be cut
            const int vpr = inum("VerticesPerRow");
            if (vpr < 2 || size_t(vpr) > maxV) return false;
            std::vector<V> above, row;
            while (B.has(vbits)) {
                row.clear();
                for (int i = 0; i < vpr && B.has(vbits); ++i) {
                    row.emplace_back();
                    readV(row.back(), B);
                }
                if (row.size() < size_t(vpr)) break;
                for (size_t i = 0; i + 1 < above.size(); ++i) {
                    fillTriangle(above[i], above[i + 1], row[i]);
                    fillTriangle(above[i + 1], row[i + 1], row[i]);
                }
                if (out_.dropped & kDropMeshSize) break;
                std::swap(above, row);
            }
        } else if (S.type == 5) {
            int vpr = inum("VerticesPerRow");
            if (vpr < 2) return false;
            S.lattice.emplace_back();
            Shading::Lattice& L = S.lattice[0];
            L.w = vpr;
            const size_t rowBits = size_t(vpr) * size_t(vbits);
            if (fastLattice && rowBits <= (size_t(1) << 30)) {
                LatticeRows in;
                in.vpr = vpr; in.bpc = bpc; in.bpcomp = bpcomp; in.nc = nc; in.dec = dec;
                in.byT = byT; in.t0 = t0; in.t1 = t1;
                in.prepare([&](const float* comp) { return colorOf(comp); });
                const size_t cap = maxLattice / size_t(vpr);  // rows kept at most
                const size_t piece = std::max<size_t>(size_t(4) << 20, (rowBits + 7) / 8 * 64);
                size_t rows = 0;
                bool more = true;
                {  // room for about as many bytes as the stream holds compressed (they hardly compress)
                    const size_t guess = std::min(st->len + piece, (cap + 1) * ((rowBits + 7) / 8) + piece);
                    data.reserve(guess);
                    const size_t nv = std::min(cap, guess * 8 / rowBits) * size_t(vpr);
                    L.xy.reserve(nv * 2);
                    if (byT) L.t.reserve(nv);
                    else L.c.reserve(nv);
                }
                while (more) {
                    const size_t at = data.size();
                    data.resize(at + piece);
                    const size_t got = reader->read(data.data() + at, piece);
                    data.resize(at + got);
                    more = got != 0;
                    // whole rows so far (data.size() * 8 / rowBits without overflow), one more than kept at most
                    size_t have = data.size() / rowBits * 8 + (data.size() % rowBits) * 8 / rowBits;
                    if (have > cap) {
                        out_.dropped |= kDropMeshSize;
                        have = cap;
                        more = false;
                    }
                    if (have <= rows) continue;
                    const size_t nv = have * size_t(vpr);
                    L.xy.resize(nv * 2);
                    if (byT) L.t.resize(nv);
                    else L.c.resize(nv);
                    in.read(data.data(), data.size(), rows, have, L.xy, L.c, L.t, [&](const float* comp) { return colorOf(comp); });
                    rows = have;
                }
                reader.reset();
                L.h = int(rows);
                std::copy(in.box, in.box + 4, S.latBox);
                if (L.h < 2) {
                    S.lattice.clear();
                    return true;
                }
                buildLatticeLevels(S);
                return true;
            }
            if (split && !reader && nc <= 8 && data.size() * 8 / size_t(vbits) >= kSplitVertices) {
                LatticeRows in;
                in.vpr = vpr; in.bpc = bpc; in.bpcomp = bpcomp; in.nc = nc; in.dec = dec;
                in.byT = byT; in.t0 = t0; in.t1 = t1;
                size_t rows = data.size() * 8 / rowBits;
                if (rows > maxLattice / size_t(vpr)) {
                    out_.dropped |= kDropMeshSize;
                    rows = maxLattice / size_t(vpr);
                }
                if (rows < 2) {
                    S.lattice.clear();
                    return true;
                }
                wide = true;
                L.h = int(rows);
                L.xy.resize(rows * size_t(vpr) * 2);
                if (byT) L.t.resize(rows * size_t(vpr));
                else L.c.resize(rows * size_t(vpr));
                in.read(data.data(), data.size(), 0, rows, L.xy, L.c, L.t, [&](const float* comp) { return colorOf(comp); });
                std::copy(in.box, in.box + 4, S.latBox);
                buildLatticeLevels(S);
                return true;
            }
            float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;
            if (!reader) {  // the row count is known from the data size: no regrowth
                const size_t rows = std::min(data.size() * 8 / rowBits, maxLattice / size_t(vpr));
                L.xy.reserve(rows * size_t(vpr) * 2);
                if (byT) L.t.reserve(rows * size_t(vpr));
                else L.c.reserve(rows * size_t(vpr));
            }
            while (B.has(int(std::min<size_t>(rowBits, size_t(1) << 30)))) {
                if (size_t(L.h + 1) * size_t(vpr) > maxLattice) {
                    out_.dropped |= kDropMeshSize;
                    break;
                }
                for (int i = 0; i < vpr; ++i) {
                    V nv{};
                    readV(nv, B);
                    L.xy.push_back(nv.x);
                    L.xy.push_back(nv.y);
                    bx0 = std::min(bx0, nv.x); bx1 = std::max(bx1, nv.x);
                    by0 = std::min(by0, nv.y); by1 = std::max(by1, nv.y);
                    if (byT) L.t.push_back(t1 != t0 ? std::clamp((nv.c[0] - t0) / (t1 - t0), 0.f, 1.f) : 0.f);
                    else L.c.push_back(colorOf(nv.c));
                }
                ++L.h;
            }
            if (L.h < 2) {
                S.lattice.clear();
                return true;
            }
            S.latBox[0] = bx0; S.latBox[1] = by0; S.latBox[2] = bx1; S.latBox[3] = by1;
            buildLatticeLevels(S);
        } else {  // 6 Coons, 7 tensor
            const bool tensor = S.type == 7;
            struct P { float x, y; };
            bool havePrev = false;
            // stream order of the 12 boundary points and 4 interior points
            static const int ord[16][2] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {1, 3}, {2, 3}, {3, 3}, {3, 2},
                                           {3, 1}, {3, 0}, {2, 0}, {1, 0}, {1, 1}, {1, 2}, {2, 2}, {2, 1}};
            auto readP = [&](P& o, MeshBits& in) {
                o.x = float(dec[0] + in.get(bpc) * (dec[1] - dec[0]));
                o.y = float(dec[2] + in.get(bpc) * (dec[3] - dec[2]));
            };
            auto readC = [&](float* o, MeshBits& in) {
                for (int i = 0; i < nc; ++i) o[i] = float(dec[4 + 2 * i] + in.get(bpcomp) * (dec[5 + 2 * i] - dec[4 + 2 * i]));
            };
            // The edge of the patch before that one of flag f shares, as its points and its corners.
            static const int e[4][4][2] = {{}, {{0, 3}, {1, 3}, {2, 3}, {3, 3}},
                                           {{3, 3}, {3, 2}, {3, 1}, {3, 0}},
                                           {{3, 0}, {2, 0}, {1, 0}, {0, 0}}};
            static const int ec[4][2] = {{0, 0}, {1, 2}, {2, 3}, {3, 0}};
            auto points = [&](int f) { return (f == 0 ? 12 : 8) + (tensor ? 4 : 0); };
            auto bitsAfterFlag = [&](int f) { return points(f) * 2 * bpc + (f == 0 ? 4 : 2) * nc * bpcomp; };
            // One patch after its flag, given the one before it.
            auto readPatch = [&](MeshBits& in, int f, P (&pt)[4][4], float (&col)[4][N], const P (&beforeP)[4][4], const float (&beforeC)[4][N]) {
                int first = 0;
                if (f != 0) {
                    // shared edge of the previous patch becomes p00..p03 and the colours c00, c03
                    for (int k = 0; k < 4; ++k) pt[0][k] = beforeP[e[f][k][0]][e[f][k][1]];
                    std::copy(beforeC[ec[f][0]], beforeC[ec[f][0]] + nc, col[0]);
                    std::copy(beforeC[ec[f][1]], beforeC[ec[f][1]] + nc, col[1]);
                    first = 4;
                }
                for (int k = first; k < 12; ++k) readP(pt[ord[k][0]][ord[k][1]], in);
                if (tensor) for (int k = 12; k < 16; ++k) readP(pt[ord[k][0]][ord[k][1]], in);
                for (int k = f == 0 ? 0 : 2; k < 4; ++k) readC(col[k], in);
                if (!tensor) {  // Coons: interior points of the equivalent tensor patch
                    auto I = [&](int a0, int a1, int b0, int b1, int c0, int c1, int d0, int d1, int e0, int e1,
                                 int f0, int f1, int g0, int g1, int h0, int h1, int j0, int j1) {
                        P r;
                        r.x = (-4 * pt[a0][a1].x + 6 * (pt[b0][b1].x + pt[c0][c1].x) - 2 * (pt[d0][d1].x + pt[e0][e1].x) +
                               3 * (pt[f0][f1].x + pt[g0][g1].x) - pt[h0][h1].x) / 9;
                        r.y = (-4 * pt[a0][a1].y + 6 * (pt[b0][b1].y + pt[c0][c1].y) - 2 * (pt[d0][d1].y + pt[e0][e1].y) +
                               3 * (pt[f0][f1].y + pt[g0][g1].y) - pt[h0][h1].y) / 9;
                        (void)j0; (void)j1;
                        return r;
                    };
                    pt[1][1] = I(0, 0, 0, 1, 1, 0, 0, 3, 3, 0, 3, 1, 1, 3, 3, 3, 0, 0);
                    pt[1][2] = I(0, 3, 0, 2, 1, 3, 0, 0, 3, 3, 3, 2, 1, 0, 3, 0, 0, 0);
                    pt[2][1] = I(3, 0, 3, 1, 2, 0, 3, 3, 0, 0, 0, 1, 2, 3, 0, 3, 0, 0);
                    pt[2][2] = I(3, 3, 3, 2, 2, 3, 3, 0, 0, 3, 0, 2, 2, 0, 0, 0, 0, 0);
                }
            };
            if (split) {
                struct Before { P p[4][4] = {}; float c[4][N] = {}; } before;  // the last patch of the bits dropped
                std::vector<size_t> pos;    // where each patch at hand begins, and its flag
                std::vector<uint8_t> flag;
                for (bool any = B.has(bpf); any && S.tri.size() / 2 < maxV;) {
                    pos.clear();
                    flag.clear();
                    MeshBits in{B.p, B.n, B.bit, nullptr, {}};
                    bool over = false;  // nothing after this is drawn
                    while (in.has(bpf)) {
                        const size_t at = in.bit;
                        const int f = int(in.raw(bpf) & 3);
                        if (!in.has(bitsAfterFlag(f))) {
                            in.bit = at;
                            break;
                        }
                        if (f != 0 && !havePrev) {
                            over = true;
                            break;
                        }
                        in.bit += size_t(bitsAfterFlag(f));
                        pos.push_back(at);
                        flag.push_back(uint8_t(f));
                        havePrev = true;
                    }
                    // The point (r, c) of a boundary, or the colour of a corner, of patch k: read where it is stored,
                    // in that patch or in the one it takes its edge from.
                    auto boundary = [&](size_t k, int r, int c) {  // k: 1 + the patch's place, 0 the one before all
                        for (; k > 0; --k) {
                            const int f = flag[k - 1];
                            if (f == 0 || r != 0) {
                                int i = 0;
                                while (ord[i][0] != r || ord[i][1] != c) ++i;
                                MeshBits b{B.p, B.n, pos[k - 1] + size_t(bpf) + size_t(i - (f ? 4 : 0)) * 2 * size_t(bpc), nullptr, {}};
                                P q;
                                readP(q, b);
                                return q;
                            }
                            const int* to = e[f][c];
                            r = to[0], c = to[1];
                        }
                        return before.p[r][c];
                    };
                    auto corner = [&](size_t k, int i, float* o) {
                        for (; k > 0; --k) {
                            const int f = flag[k - 1];
                            if (f == 0 || i >= 2) {
                                MeshBits b{B.p, B.n, pos[k - 1] + size_t(bpf) + size_t(points(f)) * 2 * size_t(bpc) +
                                                         size_t(i - (f ? 2 : 0)) * size_t(nc) * size_t(bpcomp), nullptr, {}};
                                readC(o, b);
                                return;
                            }
                            i = ec[f][i];
                        }
                        std::copy(before.c[i], before.c[i] + nc, o);
                    };
                    auto upTo = [&](size_t k) {  // the boundary and the corners of the patch before k
                        Before b;
                        for (int i = 0; i < 12; ++i) b.p[ord[i][0]][ord[i][1]] = boundary(k, ord[i][0], ord[i][1]);
                        for (int i = 0; i < 4; ++i) corner(k, i, b.c[i]);
                        return b;
                    };
                    const size_t n = pos.size();
                    const int nt = MeshSplit::threads(n);
                    wide = wide || nt > 1;
                    auto next = [&](size_t k, Before& b) {  // patch k, from the one before it
                        MeshBits at{B.p, B.n, pos[k] + size_t(bpf), nullptr, {}};
                        Before q;
                        readPatch(at, flag[k], q.p, q.c, b.p, b.c);
                        b = q;
                    };
                    const bool full = MeshSplit::append(S, n, maxV, nt, upTo,
                        [&](size_t k, Before& b) {
                            next(k, b);
                            return patchGrid(b.p, b.c, nc, false, S).vertices();
                        },
                        [&](size_t k, Before& b, size_t at) {
                            next(k, b);
                            auto store = [&](const MeshE& v) {
                                S.tri[at * 2] = v.x; S.tri[at * 2 + 1] = v.y;
                                if (byT) S.triT[at] = v.t;
                                else S.triC[at] = v.c;
                                ++at;
                            };
                            tessellate(patchGrid(b.p, b.c, nc, false, S), b.p, b.c, nc, false, fillTriangle, prep, store);
                        });
                    if (over || full) break;
                    before = upTo(n);
                    B.bit = in.bit;
                    any = refill(size_t(4) << 20) && B.has(bpf);
                }
                return true;
            }
            P pt[4][4] = {}, prevP[4][4] = {};
            float col[4][N] = {}, prevC[4][N] = {};  // corners: 0 = p00, 1 = p03, 2 = p33, 3 = p30
            while (B.has(bpf)) {
                int f = int(B.raw(bpf) & 3);  // only the two low bits count
                if (!B.has(bitsAfterFlag(f))) break;
                if (f != 0 && !havePrev) break;
                readPatch(B, f, pt, col, prevP, prevC);
                tessellate(patchGrid(pt, col, nc, curved, S), pt, col, nc, curved, fillTriangle, prep, put);
                std::copy(&pt[0][0], &pt[0][0] + 16, &prevP[0][0]);
                std::copy(&col[0][0], &col[0][0] + 4 * N, &prevC[0][0]);
                havePrev = true;
                if (S.tri.size() / 2 >= maxV) break;
            }
        }
        return true;
    }

    // Coarser lattice levels: every second row and column, always keeping the last ones (the mesh edge).
    static void buildLatticeLevels(Shading& S) {
        auto pick = [](int n) {
            std::vector<int> v;
            for (int i = 0; i < n; i += 2) v.push_back(i);
            if (v.back() != n - 1) v.push_back(n - 1);
            return v;
        };
        while (S.lattice.back().w > 2 || S.lattice.back().h > 2) {
            const Shading::Lattice& a = S.lattice.back();
            Shading::Lattice b;
            std::vector<int> cols = pick(a.w), rows = pick(a.h);
            b.w = int(cols.size());
            b.h = int(rows.size());
            if (b.w == a.w && b.h == a.h) break;
            b.xy.reserve(size_t(b.w) * size_t(b.h) * 2);
            for (int r : rows)
                for (int c : cols) {
                    size_t k = size_t(r) * size_t(a.w) + size_t(c);
                    b.xy.push_back(a.xy[2 * k]);
                    b.xy.push_back(a.xy[2 * k + 1]);
                    if (!a.c.empty()) b.c.push_back(a.c[k]);
                    if (!a.t.empty()) b.t.push_back(a.t[k]);
                }
            S.lattice.push_back(std::move(b));
        }
    }

    // The grid a patch is cut in: its steps each way, and those its four edges need by themselves.
    struct PatchGrid {
        int NU, NV, eV0, eV1, eU0, eU1;
        size_t vertices() const { return size_t(NU) * size_t(NV) * 6; }  // of its triangles
    };
    template <class P, int N>
    static PatchGrid patchGrid(const P (&pt)[4][4], const float (&col)[4][N], int nc, bool curved, const Shading& S) {
        // Grid density from each boundary curve alone (the extent of its four control points, in DL units after
        // the shading matrix): the patch on the other side of an edge works out the same number from the same
        // points. Each way takes the larger of its two edges; an edge that needs fewer steps keeps its own
        // sampling, the patch's extra points along it laid on its chords (below), so that the two sides of an edge
        // draw one polyline and leave no gap. A long thin patch takes few steps across.
        const double sc = S.m.scale();
        auto steps = [](double ext) { return std::clamp(int(std::sqrt(std::max(0.0, ext)) * 1.5), 2, 24); };
        auto edgeSteps = [&](const P& a, const P& b, const P& c, const P& d) {
            const float ex = std::max({a.x, b.x, c.x, d.x}) - std::min({a.x, b.x, c.x, d.x});
            const float ey = std::max({a.y, b.y, c.y, d.y}) - std::min({a.y, b.y, c.y, d.y});
            return steps(double(std::max(ex, ey)) * sc);
        };
        // edges: v = 0 and v = 1 run along u; u = 0 and u = 1 along v
        PatchGrid r;
        r.eV0 = edgeSteps(pt[0][0], pt[1][0], pt[2][0], pt[3][0]), r.eV1 = edgeSteps(pt[0][3], pt[1][3], pt[2][3], pt[3][3]);
        r.eU0 = edgeSteps(pt[0][0], pt[0][1], pt[0][2], pt[0][3]), r.eU1 = edgeSteps(pt[3][0], pt[3][1], pt[3][2], pt[3][3]);
        r.NU = std::max(r.eV0, r.eV1);
        r.NV = std::max(r.eU0, r.eU1);
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        for (auto& line : pt) for (auto& q : line) { x0 = std::min(x0, q.x); x1 = std::max(x1, q.x); y0 = std::min(y0, q.y); y1 = std::max(y1, q.y); }
        // A parallelogram with its control points at the thirds and colours that vary linearly is drawn exactly by
        // two triangles, unless the space is not linear in RGB.
        if (!curved) {
            const double tol = 1e-5 * std::max(double(std::max(x1 - x0, y1 - y0)), 1e-30);
            bool affine = true;
            for (int a = 0; a < 4 && affine; ++a)
                for (int b = 0; b < 4 && affine; ++b) {
                    const double ex = pt[0][0].x + (pt[3][0].x - pt[0][0].x) * a / 3.0 + (pt[0][3].x - pt[0][0].x) * b / 3.0;
                    const double ey = pt[0][0].y + (pt[3][0].y - pt[0][0].y) * a / 3.0 + (pt[0][3].y - pt[0][0].y) * b / 3.0;
                    affine = std::abs(ex - pt[a][b].x) <= tol && std::abs(ey - pt[a][b].y) <= tol;
                }
            if (affine && std::abs(double(pt[3][3].x) - (pt[3][0].x + pt[0][3].x - pt[0][0].x)) <= tol &&
                std::abs(double(pt[3][3].y) - (pt[3][0].y + pt[0][3].y - pt[0][0].y)) <= tol) {
                bool linear = true;
                for (int k = 0; k < nc && linear; ++k)
                    linear = col[0][k] + col[2][k] == col[1][k] + col[3][k];
                if (linear) r.NU = r.NV = 1;
            }
        }
        return r;
    }

    template <class P, int N, class Fill, class Prep, class Put>
    static void tessellate(const PatchGrid& grid, const P (&pt)[4][4], const float (&col)[4][N], int nc, bool curved, Fill& fill,
                           Prep& prep, Put& put) {
        const int NU = grid.NU, NV = grid.NV;
        auto bern = [](float t, float* b) { float u = 1 - t; b[0] = u * u * u; b[1] = 3 * u * u * t; b[2] = 3 * u * t * t; b[3] = t * t * t; };
        using V = MeshV<N>;
        std::vector<V> g(size_t((NU + 1) * (NV + 1)));
        for (int j = 0; j <= NV; ++j)
            for (int i = 0; i <= NU; ++i) {
                float u = float(i) / NU, v = float(j) / NV, bu[4], bv[4];
                bern(u, bu); bern(v, bv);
                V& o = g[size_t(j * (NU + 1) + i)];
                o.x = o.y = 0;
                for (int a = 0; a < 4; ++a)
                    for (int b = 0; b < 4; ++b) { o.x += pt[a][b].x * bu[a] * bv[b]; o.y += pt[a][b].y * bu[a] * bv[b]; }
                for (int k = 0; k < nc; ++k)  // bilinear in (u, v): c00 at (0,0), c03 (0,1), c33 (1,1), c30 (1,0)
                    o.c[k] = (1 - u) * (1 - v) * col[0][k] + (1 - u) * v * col[1][k] + u * v * col[2][k] + u * (1 - v) * col[3][k];
            }
        // A point of a boundary curve at k/m along it, worked out from the curve's lesser end (the lower x, then
        // y) whichever way this patch runs it: the patch beyond the edge gets the very same bits.
        auto edgePoint = [&](int side, int k, int m, float& x, float& y) {  // side 0: v = 0, 1: v = 1, 2: u = 0, 3: u = 1
            P q[4];
            for (int a = 0; a < 4; ++a) q[a] = side == 0 ? pt[a][0] : side == 1 ? pt[a][3] : side == 2 ? pt[0][a] : pt[3][a];
            if (q[3].x < q[0].x || (q[3].x == q[0].x && q[3].y < q[0].y)) {
                std::swap(q[0], q[3]);
                std::swap(q[1], q[2]);
                k = m - k;
            }
            float bt[4];
            bern(float(k) / m, bt);
            x = (q[0].x * bt[0] + q[1].x * bt[1]) + (q[2].x * bt[2] + q[3].x * bt[3]);
            y = (q[0].y * bt[0] + q[1].y * bt[1]) + (q[2].y * bt[2] + q[3].y * bt[3]);
        };
        // The patch's points along an edge: the edge's own samples, and between them (the patch sampling it more
        // finely than the edge alone needs) points on the chords, where the patch beyond draws its side.
        auto snap = [&](int side, int m, int n) {
            if (NU == 1) return;
            m = std::min(m, n);
            for (int i = 0; i <= n; ++i) {
                V& o = side == 0 ? g[size_t(i)] : side == 1 ? g[size_t(NV * (NU + 1) + i)]
                     : side == 2 ? g[size_t(i * (NU + 1))] : g[size_t(i * (NU + 1) + NU)];
                if (m == n || i * m % n == 0) {
                    edgePoint(side, i * m / n, m, o.x, o.y);
                    continue;
                }
                const int k = i * m / n;
                const float f = float(i * m - k * n) / n;
                float ax, ay, bx, by;
                edgePoint(side, k, m, ax, ay);
                edgePoint(side, k + 1, m, bx, by);
                o.x = ax + (bx - ax) * f;
                o.y = ay + (by - ay) * f;
            }
        };
        snap(0, grid.eV0, NU);
        snap(1, grid.eV1, NU);
        snap(2, grid.eU0, NV);
        snap(3, grid.eU1, NV);
        if (curved) {
            for (int j = 0; j < NV; ++j)
                for (int i = 0; i < NU; ++i) {
                    const V* q = &g[size_t(j * (NU + 1) + i)];
                    const V* r = q + (NU + 1);
                    fill(q[0], q[1], r[0]);
                    fill(q[1], r[1], r[0]);
                }
            return;
        }
        std::vector<MeshE> e(g.size());
        for (size_t k = 0; k < g.size(); ++k) e[k] = prep(g[k]);
        for (int j = 0; j < NV; ++j)
            for (int i = 0; i < NU; ++i) {
                const MeshE& a = e[size_t(j * (NU + 1) + i)];
                const MeshE& b = e[size_t(j * (NU + 1) + i + 1)];
                const MeshE& c2 = e[size_t((j + 1) * (NU + 1) + i)];
                const MeshE& d2 = e[size_t((j + 1) * (NU + 1) + i + 1)];
                put(a); put(b); put(c2);
                put(b); put(d2); put(c2);
            }
    }

    uint32_t colorFromOperands(const CSInfo* cs, double alpha, bool& pattern) {
        pattern = false;
        int nn = 0;
        float fv[32] = {0};
        for (int i = 0; i < nops_ && nn < 32; ++i)
            if (ops_[i].k == 0) fv[nn++] = float(ops_[i].n);
            else if (ops_[i].k == 1) pattern = true;
        if (!cs) cs = &g_gray;
        lastInks_[0] = lastInks_[1] = ~uint64_t(0);
        useColor(cs, fv);
        if (cs->kind == CSKind::Pattern) {
            pattern = true;
            if (cs->alt && nn > 0) return withAlpha(csToRGB(cs->alt.get(), fv), alpha);  // uncoloured pattern colour
            return withAlpha(packRGBA(0.6, 0.6, 0.6, 1), alpha);
        }
        if (planar()) {
            lastInks_[0] = inksOf(cs, fv, false);
            lastInks_[1] = inksOf(cs, fv, true);
            lastN_ = nn <= 4 && nn == cs->comps ? nn : 0;
            std::copy(fv, fv + 4, lastV_);
        }
        return withAlpha(csToRGB(cs, fv), marksNothing(cs) ? 0 : alpha);
    }

    // Colorant None (8.6.6.4): its colours never mark the page, whatever its tint transform gives.
    static bool marksNothing(const CSInfo* cs) {
        return cs && !cs->names.empty() && std::all_of(cs->names.begin(), cs->names.end(), [](const std::string& n) { return n == "None"; });
    }
    static uint32_t withAlpha(uint32_t c, double a) { return (c & 0x00ffffff) | (uint32_t(std::clamp(a, 0.0, 1.0) * 255 + 0.5) << 24); }

    // ------------------------------------------------------------- text
    FontInfo* font(const Ctx& c, std::string_view name) {
        // Text often sets the same font again and again (a Tf in every BT ... ET).
        if (c.res == lastFontRes_ && name == lastFontName_ && lastFont_) return lastFont_;
        FontInfo* f = findFont(c, name);
        if (f) {
            lastFontRes_ = c.res;
            lastFontName_.assign(name);
            lastFont_ = f;
        }
        return f;
    }
    const Dict* lastFontRes_ = nullptr;
    std::string lastFontName_;
    FontInfo* lastFont_ = nullptr;
    FontInfo* findFont(const Ctx& c, std::string_view name) {
        const Dict* fd = nullptr;
        if (c.res)
            if (const Obj* f = c.res->get("Font"))
                if (const Dict* fonts = doc_.resourceDictOf(*f))
                    if (const Obj* e = fonts->get(name)) fd = doc_.resourceDictOf(*e);
        if (!fd) {
            problem(kProblemResource);
            return nullptr;
        }
        return fontOf(fd);
    }
    // The font of a font dictionary, loaded on first use.
    FontInfo* fontOf(const Dict* fd) {
        if (mode_ == Mode::Worker) {  // the copies its segment was given
            auto it = segFonts_->find(fd);
            if (it == segFonts_->end()) {
                abort_ = true;
                return nullptr;
            }
            return it->second;
        }
        auto it = fonts_.find(fd);
        if (it != fonts_.end()) return it->second.get();
        auto fi = std::make_unique<FontInfo>();
        fi->dict = fd;
        const Obj* st = fd->get("Subtype");
        if (st && st->isName("Type0")) {
            fi->cid = true;
            if (const Obj* df = fd->get("DescendantFonts")) {
                Obj arr = doc_.resolve(*df);
                const Dict* d = arr.t == ObjType::Arr && !arr.a->v.empty() ? doc_.dictOf(arr.a->v[0]) : nullptr;
                if (d) {
                    if (const Obj* dw = d->get("DW")) fi->dw = float(doc_.resolve(*dw).num(1000));
                    Obj dw2 = d->get("DW2") ? doc_.resolve(*d->get("DW2")) : Obj();
                    if (dw2.t == ObjType::Arr && dw2.a->v.size() >= 2) {
                        fi->dw2vy = float(doc_.resolve(dw2.a->v[0]).num(880));
                        fi->dw2w1 = float(doc_.resolve(dw2.a->v[1]).num(-1000));
                    }
                    Obj w2 = d->get("W2") ? doc_.resolve(*d->get("W2")) : Obj();
                    if (w2.t == ObjType::Arr) {  // c [w1 vx vy ...]  or  cfirst clast w1 vx vy
                        auto& v = w2.a->v;
                        auto num = [&](size_t i) { return float(doc_.resolve(v[i]).num()); };
                        for (size_t i = 0; i + 1 < v.size() && fi->cidW2.size() < 65536;) {
                            const double c0 = doc_.resolve(v[i]).num(-1);
                            Obj nx = doc_.resolve(v[i + 1]);
                            if (nx.t == ObjType::Arr) {
                                auto& a = nx.a->v;
                                for (size_t k = 0; k + 2 < a.size() && c0 >= 0 && c0 + double(k / 3) <= 65535; k += 3)
                                    fi->cidW2[uint32_t(c0) + uint32_t(k / 3)] = {float(doc_.resolve(a[k]).num()),
                                                                                 float(doc_.resolve(a[k + 1]).num()),
                                                                                 float(doc_.resolve(a[k + 2]).num())};
                                i += 2;
                            } else if (i + 4 < v.size()) {
                                const double c1 = nx.num(-1);
                                const FontInfo::VMetrics m{num(i + 2), num(i + 3), num(i + 4)};
                                if (c0 >= 0 && c1 >= c0 && c1 <= 65535)
                                    for (uint32_t cc = uint32_t(c0); cc <= uint32_t(c1); ++cc) fi->cidW2[cc] = m;
                                i += 5;
                            } else {
                                break;
                            }
                        }
                    }
                    Obj w = d->get("W") ? doc_.resolve(*d->get("W")) : Obj();
                    if (w.t == ObjType::Arr) {
                        auto& v = w.a->v;
                        // CIDs are 0..65535; other values are skipped.
                        auto cidOf = [](double x, uint32_t& out) {
                            if (!(x >= 0 && x <= 65535)) return false;
                            out = uint32_t(x);
                            return true;
                        };
                        for (size_t i = 0; i + 1 < v.size();) {
                            uint32_t c0 = 0;
                            const bool ok0 = cidOf(doc_.resolve(v[i]).num(), c0);
                            Obj nx = doc_.resolve(v[i + 1]);
                            if (nx.t == ObjType::Arr) {
                                for (size_t k = 0; ok0 && k < nx.a->v.size() && c0 + k <= 65535; ++k)
                                    fi->cidW[c0 + uint32_t(k)] = float(doc_.resolve(nx.a->v[k]).num());
                                i += 2;
                            } else if (i + 2 < v.size()) {
                                uint32_t c1 = 0;
                                const bool ok1 = cidOf(nx.num(), c1);
                                float wv = float(doc_.resolve(v[i + 2]).num());
                                if (ok0 && ok1)
                                    for (uint32_t cc = c0; cc <= c1; ++cc) fi->cidW[cc] = wv;
                                i += 3;
                            } else {
                                break;
                            }
                        }
                    }
                }
            }
        } else {
            if (const Obj* fc = fd->get("FirstChar")) fi->firstChar = toInt(doc_.resolve(*fc).num());
            Obj w = fd->get("Widths") ? doc_.resolve(*fd->get("Widths")) : Obj();
            if (w.t == ObjType::Arr)
                for (auto& e : w.a->v) fi->widths.push_back(float(doc_.resolve(e).num()));
            if (const Obj* desc = fd->get("FontDescriptor"))
                if (const Dict* dd = doc_.dictOf(*desc))
                    if (const Obj* mw = dd->get("MissingWidth")) fi->missing = float(doc_.resolve(*mw).num());
            if (st && st->isName("Type3")) {
                auto t3 = std::make_unique<FontInfo::Type3>();
                if (const Obj* fm = fd->get("FontMatrix")) {
                    Obj m = doc_.resolve(*fm);
                    if (m.t == ObjType::Arr && !m.a->v.empty()) fi->scale = float(doc_.resolve(m.a->v[0]).num(0.001) * 1000);
                    if (m.t == ObjType::Arr && m.a->v.size() >= 6) {
                        double v[6];
                        for (int i = 0; i < 6; ++i) v[i] = doc_.resolve(m.a->v[size_t(i)]).num();
                        t3->m = {v[0], v[1], v[2], v[3], v[4], v[5]};
                    }
                }
                if (const Obj* b = fd->get("FontBBox")) {
                    Obj a = doc_.resolve(*b);
                    if (a.t == ObjType::Arr && a.a->v.size() >= 4) {
                        for (int i = 0; i < 4; ++i) t3->box[i] = doc_.resolve(a.a->v[size_t(i)]).num();
                        t3->hasBox = t3->box[2] > t3->box[0] && t3->box[3] > t3->box[1];
                    }
                }
                if (const Obj* cp = fd->get("CharProcs")) t3->procs = doc_.dictOf(*cp);
                if (const Obj* r = fd->get("Resources")) t3->res = doc_.dictOf(*r);
                if (t3->procs) fi->t3 = std::move(t3);
            }
        }
        if (opt_.fonts) {
            std::shared_ptr<FontProgram> held = opt_.fonts->get(doc_, fd);
            fi->prog = held.get();
            if (fi->prog && fi->prog->embeddedDamaged()) problem(kProblemFont);
            fi->vertical = fi->cid && fi->prog && fi->prog->vertical();
            fi->pageIdx = uint16_t(std::min<size_t>(out_.fonts.size(), 65535));
            out_.fonts.push_back(std::move(held));
        }
        FontInfo* r = fi.get();
        fonts_.emplace(fd, std::move(fi));
        return r;
    }

    void showText(Ctx& c, std::string_view raw, bool hex) {
        ++textShown_;
        strokes_ += c.gs.tr == 1 || c.gs.tr == 2 || c.gs.tr == 5 || c.gs.tr == 6;
        if (hex) decodeHex(raw, sbuf_);
        else decodeLiteral(raw, sbuf_);
        if (c.gs.font && c.gs.font->t3) {
            showType3(c);
            return;
        }
        notePaint(c.gs, c.gs.tr % 4 == 0 || c.gs.tr % 4 == 2, c.gs.tr % 4 == 1 || c.gs.tr % 4 == 2);
        if ((c.gs.tr & 3) != 3) knockText(c);
        GState& g = c.gs;
        DL& dl = out_.dls[c.dl];
        bool cid = g.font && g.font->cid;
        const bool vert = g.font && g.font->vertical;
        FontProgram* prog = g.font ? g.font->prog : nullptr;
        uint32_t g0 = uint32_t(dl.glyphs.size());
        const uint32_t p0 = uint32_t(dl.glyphPos.size());
        dl.glyphPos.push_back(0.f);  // run header: matrix index, set below
        float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
        float reach = 1;  // the furthest any glyph outline reaches from its origin, in em
        Mat base{g.fs * g.th, 0, 0, g.fs, 0, g.ts};
        Mat run = base.mul(c.tm).mul(g.ctm);  // the 2x2 part is constant within the string
        TextSink* text = opt_.text;
        const int tr3 = g.tr & 3;
        const bool clipMode = (g.tr & 4) && g.tr <= 7 && c.inText;
        if (clipMode) c.clipText = true;
        const float runSize = text ? float(std::hypot(run.c, run.d)) : 0.f;
        const auto* sb = reinterpret_cast<const uint8_t*>(sbuf_.data());
        const size_t sn = sbuf_.size();
        for (size_t i = 0; i < sn && dl.glyphs.size() - g0 < 65535;) {
            uint32_t code;
            size_t k;
            if (prog) {
                k = prog->nextCode(sb + i, sn - i, code);
            } else if (cid) {
                k = sn - i >= 2 ? 2 : 0;
                code = k ? uint32_t(sb[i]) << 8 | sb[i + 1] : 0;
            } else {
                k = 1;
                code = sb[i];
            }
            if (!k) break;
            i += k;
            uint32_t wkey = cid && prog ? prog->cidFor(code) : code;
            double w0 = (g.font ? g.font->width(wkey) : 500) / 1000.0;
            FontInfo::VMetrics vm{0, 0, 0};
            Mat trm = base.mul(c.tm).mul(g.ctm);
            if (vert) {  // the glyph's vertical origin, at (vx, vy) of its horizontal one, is the current point
                vm = g.font->vmetrics(wkey, float(w0 * 1000.0));
                Mat b2 = base;
                b2.e -= vm.vx / 1000.0 * g.fs * g.th;
                b2.f -= vm.vy / 1000.0 * g.fs;
                trm = b2.mul(c.tm).mul(g.ctm);
            }
            float px = float(trm.e), py = float(trm.f);
            if (text) {
                char32_t u[8];
                int nu = 0;
                if (prog) nu = prog->unicode(code, u, 8);
                else if (code >= 0x20 && code < 0x7f) u[nu++] = char32_t(code);
                const double asc = prog ? prog->ascent() : 0.8, des = prog ? prog->descent() : -0.2;
                const double w = w0 > 0 ? w0 : 0.5;
                // Written vertically, the text runs down the glyph's cell from its vertical origin, by its vertical
                // advance; the quad's "up" is then to the right, towards the column read before.
                const double top = vm.vy / 1000.0, bottom = (vm.vy + vm.w1) / 1000.0;
                const double hx[4] = {0, w, w, 0}, hy[4] = {des, des, asc, asc};
                const double vx[4] = {0, 0, w, w}, vy[4] = {top, bottom, bottom, top};
                const double* xs = vert ? vx : hx;
                const double* ys = vert ? vy : hy;
                Quad q;
                for (int j = 0; j < 4; ++j) {
                    q.p[2 * j] = float(trm.a * xs[j] + trm.c * ys[j] + trm.e);
                    q.p[2 * j + 1] = float(trm.b * xs[j] + trm.d * ys[j] + trm.f);
                }
                if (g.font && g.font->textFont < 0)
                    g.font->textFont = text->font(g.font, prog ? prog->name() : std::string(), prog ? prog->style() : 0);
                text->glyph(textDl(c), q, runSize, u, nu, uint8_t((tr3 == 3 ? kTextInvisible : 0) | coveredFlag(c)), c.ocg,
                            g.font ? uint16_t(g.font->textFont) : 0, c.depth == 0 && textDl(c) == 0 ? c.mcid : -1);
            }
            dl.glyphPos.push_back(px);
            dl.glyphPos.push_back(py);
            // Text without a font draws nothing: its codes are not slots of whichever font the page has first.
            dl.glyphs.push_back(prog         ? g.font->slot(code, float(w0 * 1000.0))
                                : opt_.fonts ? FontProgram::kNoSlot
                                             : uint16_t(code));
            if (clipMode && prog) {  // the outline as placed: the run's matrix, then the glyph's origin
                const GlyphOutline& o = prog->outline(dl.glyphs.back());
                if (o.verbs.empty() && !c.clipTextLost) {
                    char32_t u[8];
                    const int nu = prog->unicode(code, u, 8);
                    bool blank = nu > 0 || code == 32;
                    for (int j = 0; j < nu; ++j)
                        blank = blank && (u[j] == 0x20 || u[j] == 0xa0 || (u[j] >= 0x2000 && u[j] <= 0x200b) || u[j] == 0x3000);
                    c.clipTextLost = !blank;
                }
                if (c.clipTextPts.size() + o.pts.size() <= kMaxClipTextPts) {
                    c.clipTextVerbs.insert(c.clipTextVerbs.end(), o.verbs.begin(), o.verbs.end());
                    for (size_t j = 0; j + 1 < o.pts.size(); j += 2) {
                        const double gx = o.pts[j], gy = o.pts[j + 1];
                        c.clipTextPts.push_back(float(run.a * gx + run.c * gy + px));
                        c.clipTextPts.push_back(float(run.b * gx + run.d * gy + py));
                    }
                }
            }
            if (prog) {  // glyphs reaching further than an em from their origin widen the run's box
                const float* ob = prog->outline(dl.glyphs.back()).bbox;
                reach = std::max({reach, std::fabs(ob[0]), std::fabs(ob[1]), std::fabs(ob[2]), std::fabs(ob[3])});
            }
            x0 = std::min(x0, px);
            y0 = std::min(y0, py);
            x1 = std::max(x1, px);
            y1 = std::max(y1, py);
            if (vert) {
                const double ty = vm.w1 / 1000.0 * g.fs + g.tc + (k == 1 && code == 32 ? g.tw : 0);
                c.tm = Mat{1, 0, 0, 1, 0, ty}.mul(c.tm);
            } else {
                double tx = (w0 * g.fs + g.tc + (k == 1 && code == 32 ? g.tw : 0)) * g.th;
                c.tm = Mat{1, 0, 0, 1, tx, 0}.mul(c.tm);
            }
        }
        uint32_t n = uint32_t(dl.glyphs.size()) - g0;
        if (!n) {
            dl.glyphPos.resize(p0);
            return;
        }
        // Text on one baseline (the usual case) keeps its y once: [y, x0, x1, ...] instead of n pairs.
        bool oneBaseline = true;
        float* gp = dl.glyphPos.data() + p0 + 1;
        for (uint32_t k = 1; k < n && oneBaseline; ++k) oneBaseline = memcmp(&gp[2 * k + 1], &gp[1], sizeof(float)) == 0;
        if (oneBaseline) {
            const float y = gp[1];
            for (uint32_t k = 0; k < n; ++k) gp[1 + k] = gp[2 * k];  // never overwrites an x not yet moved
            gp[0] = y;
            dl.glyphPos.resize(size_t(p0) + 2 + n);
        }
        float sz = float(std::max(std::hypot(run.a, run.b), std::hypot(run.c, run.d)));
        Paint p = g.paint;
        int tr = g.tr & 7;
        uint8_t fl = 0;
        if (tr == 0 || tr == 2 || tr == 4 || tr == 6) fl |= kFill;
        if (tr == 1 || tr == 2 || tr == 5 || tr == 6) fl |= kStroke;
        p.width = (fl & kStroke) ? g.lineWidthUser * float(g.ctm.scale()) : 0;
        if ((fl & kStroke) && g.dashUser) p.dash = dashIndex(*g.dashUser, g.dashPhaseUser, float(g.ctm.scale()));
        if (!(fl & kFill)) p.fill = 0;
        if (!(fl & kStroke)) p.stroke = 0;
        if (!(fl & kFill) || !g.fillPattern) p.fillShade = 0;
        if (!(fl & kStroke) || !g.strokePattern) p.strokeShade = 0;
        const uint32_t mi = matIndex(c.dl, Mat{run.a, run.b, run.c, run.d, 0, 0});
        memcpy(&dl.glyphPos[p0], &mi, sizeof mi);
        if (oneBaseline) fl |= kOneBaseline;
        uint32_t fi = g.font ? g.font->pageIdx : 0;
        Cmd cmd{Op::Glyphs, fl, c.ocg, paintIndex(p), g0, n | fi << 16, p0, {}};
        // Outlines lie within [-reach, reach]^2 em of their origin: their image under run within reach times the
        // sums of its rows' magnitudes (a rotated glyph's corner reaches further than an em from its origin).
        sz = std::max(sz, reach * float(std::max(std::fabs(run.a) + std::fabs(run.c), std::fabs(run.b) + std::fabs(run.d))));
        // A stroked run reaches half its line width past its outlines, further at its joins (as a path's box does).
        if (fl & kStroke) sz += std::max(p.width, 0.f) * 0.5f * strokeReach(p);
        dl.setBox(cmd, x0 - sz, y0 - sz, x1 + sz, y1 + sz);
        dl.cmds.push_back(cmd);
        out_.st.glyphs += n;
    }

    // Type 3 text: each glyph's content stream drawn as a form in glyph space.
    void showType3(Ctx& c) {
        const std::string s = sbuf_;  // glyphs may show text themselves
        GState& g = c.gs;
        FontInfo& f = *g.font;
        FontProgram* prog = f.prog;
        TextSink* text = opt_.text;
        const Mat base{g.fs * g.th, 0, 0, g.fs, 0, g.ts};
        const float runSize = text ? float(std::hypot(base.mul(c.tm).mul(g.ctm).c, base.mul(c.tm).mul(g.ctm).d)) : 0.f;
        const bool draw = (g.tr & 7) != 3;  // only the invisible mode applies to Type 3 glyphs (9.3.6)
        if (draw) knockText(c);
        for (size_t i = 0; i < s.size(); ++i) {
            const uint32_t code = uint8_t(s[i]);
            const double w0 = f.width(code) / 1000.0;
            const Mat trm = base.mul(c.tm).mul(g.ctm);
            if (text) {
                char32_t u[8];
                int nu = prog ? prog->unicode(code, u, 8) : 0;
                const double w = w0 > 0 ? w0 : 0.5;
                const double xs[4] = {0, w, w, 0}, ys[4] = {-0.2, -0.2, 0.8, 0.8};
                Quad q;
                for (int j = 0; j < 4; ++j) {
                    q.p[2 * j] = float(trm.a * xs[j] + trm.c * ys[j] + trm.e);
                    q.p[2 * j + 1] = float(trm.b * xs[j] + trm.d * ys[j] + trm.f);
                }
                if (f.textFont < 0) f.textFont = text->font(&f, prog ? prog->name() : std::string(), prog ? prog->style() : 0);
                text->glyph(textDl(c), q, runSize, u, nu, uint8_t((draw ? 0 : kTextInvisible) | coveredFlag(c)), c.ocg,
                            uint16_t(f.textFont),
                            c.depth == 0 && textDl(c) == 0 ? c.mcid : -1);
            }
            if (draw && prog) {
                const std::string& name = prog->glyphName(code);
                if (const Obj* proc = name.empty() ? nullptr : f.t3->procs->get(name)) type3Glyph(c, *proc, *f.t3, trm);
            }
            const double tx = (w0 * g.fs + g.tc + (code == 32 ? g.tw : 0)) * g.th;
            c.tm = Mat{1, 0, 0, 1, tx, 0}.mul(c.tm);
        }
        sbuf_ = s;
    }

    void type3Glyph(Ctx& c, const Obj& proc, const FontInfo::Type3& t, const Mat& trm) {
        Obj so = doc_.resolve(proc);
        if (so.t != ObjType::Strm) return;
        if (c.depth > maxDepth_ || deepSpent(c)) {
            out_.dropped |= kDropFormDepth;
            return;
        }
        const uint64_t key = proc.t == ObjType::Ref ? proc.ref.num : uint64_t(reinterpret_cast<uintptr_t>(so.s));
        if (std::find(activeForms_.begin(), activeForms_.end(), key) != activeForms_.end()) return;  // a cycle
        const Dict* res = t.res ? t.res : c.res;
        double bb[4] = {-1e9, -1e9, 1e9, 1e9};
        if (t.hasBox) std::copy(t.box, t.box + 4, bb);
        activeForms_.push_back(key);
        if (opt_.instanceForms && !inlineDeep(c)) {
            const Paint& gp = c.gs.paint;
            auto ck = std::make_tuple(key ^ maskKey(), gp.fill, gp.stroke, c.gs.lineWidthUser);
            uint32_t sub;
            auto it = glyphCache_.find(ck);
            if (it != glyphCache_.end()) {
                sub = it->second;
            } else {
                sub = uint32_t(out_.dls.size());
                out_.dls.emplace_back();
                if (t.hasBox) {  // FontBBox is a hint: glyphs drawn beyond the frame are made again (below)
                    float tb[4];
                    transformBox(t.m, bb[0], bb[1], bb[2], bb[3], tb);
                    const double m = 0.5 * std::max(tb[2] - tb[0], tb[3] - tb[1]);
                    out_.dls[sub].setFrame(tb[0] - m, tb[1] - m, tb[2] + m, tb[3] + m);
                }
                GState g0 = c.gs;
                g0.ctm = t.m;
                g0.clipDepth = 0;
                g0.clipLevel = 0;
                g0.smaskDepth = 0;
                g0.ocgBase = 0;
                glyphRun_ = true;
                runForm(so.s, res, sub, g0, c.depth + 1, nullptr, t.m);
                if (out_.dls[sub].beyondFrame()) {  // drawn far beyond FontBBox: again, framed by what it draws
                    const float* e = out_.dls[sub].ext;
                    const double m = 0.25 * std::max(double(e[2]) - e[0], double(e[3]) - e[1]);
                    const double f[4] = {e[0] - m, e[1] - m, e[2] + m, e[3] + m};
                    out_.dls[sub] = DL{};
                    if (sub < matSlots_.size()) matSlots_[sub].fill(0);  // its matrices are gone
                    out_.dls[sub].setFrame(f[0], f[1], f[2], f[3]);
                    runForm(so.s, res, sub, g0, c.depth + 1, nullptr, t.m);
                }
                glyphCache_.emplace(ck, sub);
            }
            DL& dl = out_.dls[c.dl];
            Cmd cmd{Op::Instance, 0, c.ocg, 0, matIndex(c.dl, trm), sub, 0, {}};
            {   // the box of what the glyph draws (in text space)
                const DL& g = out_.dls[sub];
                double x0 = g.ext[0], y0 = g.ext[1], x1 = g.ext[2], y1 = g.ext[3];
                for (const Cmd& k : g.cmds) {
                    if (k.op == Op::ClipPush || k.op == Op::ClipPop || k.bb[0] > k.bb[2] || k.bb[1] > k.bb[3]) continue;
                    const auto b = g.box(k);
                    x0 = std::min(x0, double(b[0])); y0 = std::min(y0, double(b[1]));
                    x1 = std::max(x1, double(b[2])); y1 = std::max(y1, double(b[3]));
                }
                float tb[4];
                if (x0 <= x1) transformBox(trm, x0, y0, x1, y1, tb);
                else tb[0] = tb[1] = 1, tb[2] = tb[3] = 0;  // draws nothing
                dl.setBox(cmd, tb);
            }
            dl.cmds.push_back(cmd);
            out_.st.instances++;
        } else {
            GState g0 = c.gs;
            g0.ctm = t.m.mul(trm);
            g0.clipLevel = c.gs.clipDepth;
            g0.ocgBase = c.ocg;
            glyphRun_ = true;
            runForm(so.s, res, c.dl, g0, c.depth + 1, nullptr, g0.ctm);
        }
        activeForms_.pop_back();
    }

    // ------------------------------------------------------------- xobjects
    void transformBox(const Mat& m, double x0, double y0, double x1, double y1, float* out) {
        double xs[4] = {x0, x1, x0, x1}, ys[4] = {y0, y0, y1, y1};
        double a = DBL_MAX, b = DBL_MAX, cc = -DBL_MAX, d = -DBL_MAX;
        for (int i = 0; i < 4; ++i) {
            double X = m.a * xs[i] + m.c * ys[i] + m.e, Y = m.b * xs[i] + m.d * ys[i] + m.f;
            a = std::min(a, X);
            b = std::min(b, Y);
            cc = std::max(cc, X);
            d = std::max(d, Y);
        }
        out[0] = float(a);
        out[1] = float(b);
        out[2] = float(cc);
        out[3] = float(d);
    }

    void doXObject(Ctx& c, std::string_view name) {
        const Obj* xo = c.res ? c.res->get("XObject") : nullptr;
        const Dict* xd = xo ? doc_.resourceDictOf(*xo) : nullptr;
        const Obj* e = xd ? xd->get(name) : nullptr;
        Obj so = e && doc_.resourceDictOf(*e) ? doc_.resolve(*e) : Obj();
        if (so.t != ObjType::Strm) {
            problem(kProblemResource);
            return;
        }
        uint64_t key = e->t == ObjType::Ref ? e->ref.num : uint64_t(reinterpret_cast<uintptr_t>(e));
        const Dict* sd = so.s->dict;
        const Obj* st = sd->get("Subtype");
        uint16_t xocg = c.ocg;
        if (const Obj* oc = sd->get("OC")) xocg = ocgNest(c.ocg, ocgForEntry(*oc));
        if (st && st->isName("Image")) {
            // An image's own soft mask overrides the one in the graphics state (11.6.5.3): its clip is left
            // while the image is drawn, when nothing was clipped after it.
            const Obj* ism = sd->get("SMask");
            const bool own = ism && doc_.resolve(*ism).t == ObjType::Strm && c.gs.smaskDepth > 0 &&
                             c.gs.smaskDepth == c.gs.clipDepth;
            if (own) popClips(c, c.gs.clipDepth - 1);
            emitImage(c, so.s, uint32_t(key), xocg);
            if (own) {
                out_.dls[c.dl].cmds.push_back(c.gs.smaskCmd);
                c.gs.clipDepth++;
                out_.st.clips++;
            }
            out_.st.images++;
            return;
        }
        if (!st || !st->isName("Form")) return;
        formXObject(c, key, so, sd, xocg);
    }

    void emitImage(Ctx& c, const Stream* is, uint32_t key, uint16_t ocg) {
        is = defaultImage(c, is);
        {
            DL& dl = out_.dls[c.dl];
            uint32_t mi = matIndex(c.dl, c.gs.ctm);
            Cmd cmd{Op::Image, 0, ocg, 0, mi, key, 0, {}};
            if (images_) {
                ImageEntry* ie = images_->get(doc_, is);
                if (ie->w <= 0 || ie->h <= 0) problem(kProblemImage);
                cmd.b = uint32_t(out_.images.size());
                out_.images.push_back(ie);
                if (ie->stencil) {
                    cmd.flags |= kStencil;
                    notePaint(c.gs, true, false);
                    Paint p = c.gs.paint;
                    p.stroke = 0; p.width = 0;
                    cmd.paint = paintIndex(p);
                } else {
                    Paint p{};
                    const CSInfo* ics = imageSpace(c, is);
                    noteSpots(ics);
                    {
                        InkUse iu = inkUse(ics, nullptr);
                        if (!ics) iu.marks = 0xf, iu.leaves[0] = ~uint64_t(0xf);  // JPX: its own colours
                        iu.leaves[1] = iu.leaves[0];
                        GState ig = c.gs;
                        ig.paint.fill = withAlpha(0xffffffu, c.gs.fillAlpha);
                        notePaint(ig, true, false, iu);
                    }
                    const bool skip = planar() && skips(ics ? inksOf(ics, nullptr, false) : 0xf, c.gs.opFill);
                    p.fill = withAlpha(0xffffffu, skip ? 0 : c.gs.fillAlpha);  // carries the fill alpha (ca)
                    p.blend = c.gs.paint.blend;
                    cmd.paint = paintIndex(p);
                }
            }
            { float tb[4]; transformBox(c.gs.ctm, 0, 0, 1, 1, tb); dl.setBox(cmd, tb); }
            dl.cmds.push_back(cmd);
        }
    }

    // An image's colour space (inline images: abbreviated, or a resource name); null when it has none (JPX).
    const CSInfo* imageSpace(Ctx& c, const Stream* is) {
        const Obj* o = is->dict->get("ColorSpace");
        if (!o) o = is->dict->get("CS");
        if (!o) return nullptr;
        const Obj v = doc_.resolve(*o);
        if (v.t == ObjType::Name) {
            const std::string_view n = v.str();
            if (n == "G") return &g_gray;
            if (n == "RGB") return &g_rgb;
            if (n == "CMYK") return &g_cmyk;
            if (n != "DeviceGray" && n != "DeviceRGB" && n != "DeviceCMYK" && n != "Pattern") return colorSpace(c, n);
        }
        return color_->resolve(*o);
    }

    // Q: back to the state last saved, and to its clips.
    void restoreState(Ctx& c) {
        if (c.stack.empty()) return;
        if (const auto rb = c.stack.back().rebuild) {  // the clips it had, below which a mask was replaced
            popClips(c, rb->from);
            DL& dl = out_.dls[c.dl];
            dl.cmds.push_back(rb->smask);
            out_.st.clips++;
            c.gs.clipDepth = rb->from + 1;
            for (const ClipCopy& cp : rb->clips) pushCopy(c, cp);
            c.stack.back().rebuild = nullptr;
        }
        popClips(c, c.stack.back().clipDepth);
        c.gs = c.stack.back();
        c.stack.pop_back();
    }

    // Whether content with these resources may set a soft mask or end the one it inherits: an ExtGState with /SMask,
    // here or in a form without a group drawn from here (a group's own is its own affair).
    bool setsMask(const Dict* res, int depth = 0) {
        if (!res || depth > 64) return false;
        if (auto it = setsMask_.find(res); it != setsMask_.end()) return it->second;
        if (setsMask_.size() >= 4096) return false;
        setsMask_.emplace(res, false);  // also what a cycle finds
        bool sets = false;
        const Obj* eg = res->get("ExtGState");
        if (const Dict* egd = eg ? doc_.resourceDictOf(*eg) : nullptr)
            for (const auto& [name, v] : egd->v) {
                const Dict* d = doc_.resourceDictOf(v);
                if ((sets = d && d->get("SMask"))) break;
            }
        const Obj* xo = sets ? nullptr : res->get("XObject");
        if (const Dict* xod = xo ? doc_.resourceDictOf(*xo) : nullptr)
            for (const auto& [name, v] : xod->v) {
                const Obj f = doc_.resolve(v);
                const Obj* sub = f.t == ObjType::Strm ? f.s->dict->get("Subtype") : nullptr;
                if (!sub || !doc_.resolve(*sub).isName("Form") || f.s->dict->get("Group")) continue;
                const Obj* fr = f.s->dict->get("Resources");
                if ((sets = fr && setsMask(doc_.dictOf(*fr), depth + 1))) break;
            }
        setsMask_[res] = sets;
        return sets;
    }
    std::unordered_map<const Dict*, bool> setsMask_;

    // A form without a group that may end or replace the soft mask in effect where it is placed (it inherits the
    // graphics state): drawn in place, with the mask taken from under the clips and pushed again inside the form's
    // own, where its content can end it. False, having done nothing, when the mask cannot be taken out, or once such
    // forms have run kMaskFormOps operators (drawn in place, forms that each draw the next many times multiply).
    static constexpr uint64_t kMaskFormOps = uint64_t(1) << 18;
    uint64_t maskFormOps_ = 0, maskFormStart_ = 0;
    int maskForms_ = 0;                  // such forms being drawn
    const Cmd* formMask_ = nullptr;      // for run(): the mask to push first
    LEYENDA_NOINLINE bool formUnderMask(Ctx& c, const Stream* s, const Dict* fres, const double* bb, const Mat& fm, uint16_t xocg) {
        if (maskFormOps_ + (maskForms_ ? out_.st.ops - maskFormStart_ : 0) > kMaskFormOps) return false;
        const Cmd mask = c.gs.smaskCmd;
        c.stack.push_back(c.gs);
        replaceBuriedMask(c);
        if (c.gs.smaskDepth > 0) {
            c.stack.pop_back();
            return false;
        }
        if (!maskForms_++) maskFormStart_ = out_.st.ops;
        {
            auto g0 = std::make_unique<GState>(c.gs);  // not on the stack: a level of nesting
            g0->ctm = fm.mul(c.gs.ctm);
            g0->clipLevel = g0->clipDepth;
            g0->ocgBase = xocg;
            coverRun_ = coveredFlag(c) != 0;
            formMask_ = &mask;
            runForm(s, fres, c.dl, *g0, c.depth + 1, bb, g0->ctm);
            formMask_ = nullptr;
            coverRun_ = false;
        }
        if (!--maskForms_) maskFormOps_ += out_.st.ops - maskFormStart_;
        restoreState(c);
        return true;
    }

    void formXObject(Ctx& c, uint64_t key, const Obj& so, const Dict* sd, uint16_t xocg) {
        if (c.depth > maxDepth_ || deepSpent(c)) {
            out_.dropped |= kDropFormDepth;
            return;
        }
        if (std::find(activeForms_.begin(), activeForms_.end(), key) != activeForms_.end()) return;  // a cycle
        out_.st.forms++;
        Mat fm;
        if (const Obj* m = sd->get("Matrix")) {
            Obj a = doc_.resolve(*m);
            if (a.t == ObjType::Arr && a.a->v.size() >= 6) {
                double v[6];
                for (int i = 0; i < 6; ++i) v[i] = doc_.resolve(a.a->v[size_t(i)]).num();
                fm = {v[0], v[1], v[2], v[3], v[4], v[5]};
            }
        }
        double bb[4] = {-1e9, -1e9, 1e9, 1e9};
        bool hasBB = false;
        if (const Obj* b = sd->get("BBox")) {
            Obj a = doc_.resolve(*b);
            if (a.t == ObjType::Arr && a.a->v.size() >= 4) {
                for (int i = 0; i < 4; ++i) bb[i] = doc_.resolve(a.a->v[size_t(i)]).num();
                hasBB = true;
            }
        }
        const Dict* fres = c.res;
        if (const Obj* r = sd->get("Resources"))
            if (const Dict* rd = doc_.dictOf(*r)) fres = rd;
        bool group = false;
        GroupInfo gi;
        struct KeepSpace {
            bool& at;
            bool was;
            ~KeepSpace() { at = was; }
        } keepSpace{cmykSpace_, cmykSpace_};
        if (const Dict* gd = sd->get("Group") ? doc_.dictOf(*sd->get("Group")) : nullptr) {
            cmykSpace_ = cmykGroup(gd, cmykSpace_);
            const Obj* s = gd->get("S");
            group = s && doc_.resolve(*s).isName("Transparency");
            if (group) {
                gi.alpha = float(std::clamp(c.gs.fillAlpha, 0.0, 1.0));
                gi.blend = c.gs.paint.blend;
                if (const Obj* i = gd->get("I")) gi.isolated = doc_.resolve(*i).t == ObjType::Bool && doc_.resolve(*i).b;
                if (const Obj* k = gd->get("K")) gi.knockout = doc_.resolve(*k).t == ObjType::Bool && doc_.resolve(*k).b;
            }
        }
        if (!group && c.gs.smaskDepth > 0 && mode_ == Mode::Normal && setsMask(fres)) {
            activeForms_.push_back(key);
            const bool drawn = formUnderMask(c, so.s, fres, hasBB ? bb : nullptr, fm, xocg);
            activeForms_.pop_back();
            if (drawn) return;
        }
        // A group composites as a whole with the alpha and blend mode in effect at the Do; inside it they
        // start at 1 / Normal (11.6.6). Inlined forms keep the per-object approximation.
        GState inner = c.gs;
        if (group && opt_.instanceForms) {
            inner.fillAlpha = inner.strokeAlpha = 1;
            inner.paint.fill = withAlpha(inner.paint.fill, 1);
            inner.paint.stroke = withAlpha(inner.paint.stroke, 1);
            inner.paint.blend = kBlendNormal;
        }

        // Deep nesting: a group drawn whole at opacity 1, in Normal blend, without knockout or a soft mask, is drawn in
        // place as other forms are.
        const bool inPlace = inlineDeep(c) && (!group || (gi.alpha >= 1 && gi.blend == kBlendNormal && !gi.knockout &&
                                                          c.gs.smaskDepth == 0));
        activeForms_.push_back(key);
        if (opt_.instanceForms && !inPlace) {
            std::string tk = formTextKey(inner), sk = formStrokeKey(inner);
            std::vector<FormRecord>& recs = formCache_[formKey(key ^ maskKey(), inner)];
            auto it = std::find_if(recs.begin(), recs.end(), [&](const FormRecord& r) {
                return (!r.text || r.textKey == tk) && (!r.stroke || r.strokeKey == sk);
            });
            uint32_t sub;
            if (it != recs.end()) {
                sub = it->sub;
                textShown_ += it->text;  // what it used counts for a form being recorded around it
                strokes_ += it->stroke;
            } else {
                const uint64_t text0 = textShown_, strokes0 = strokes_;
                sub = uint32_t(out_.dls.size());
                out_.dls.emplace_back();
                if (hasBB) {
                    float tb[4];
                    transformBox(fm, bb[0], bb[1], bb[2], bb[3], tb);
                    double m = 0.05 * std::max(tb[2] - tb[0], tb[3] - tb[1]);
                    out_.dls[sub].setFrame(tb[0] - m, tb[1] - m, tb[2] + m, tb[3] + m);
                }
                GState& g0 = inner;  // not used after this: no second copy on the stack
                g0.ctm = fm;
                g0.clipDepth = 0;
                g0.clipLevel = 0;
                g0.smaskDepth = 0;
                g0.ocgBase = 0;  // the Instance command carries the enclosing group
                knockoutDepth_ += group && gi.knockout;
                runForm(so.s, fres, sub, g0, c.depth + 1, hasBB ? bb : nullptr, fm);
                knockoutDepth_ -= group && gi.knockout;
                const bool text = textShown_ != text0, stroke = strokes_ != strokes0;
                recs.push_back({text, stroke, text ? std::move(tk) : std::string(), stroke ? std::move(sk) : std::string(), sub});
            }
            DL& dl = out_.dls[c.dl];
            uint32_t mi = matIndex(c.dl, c.gs.ctm);
            uint32_t gidx = 0;
            if (group) {
                out_.groups.push_back(gi);
                gidx = uint32_t(out_.groups.size());
            }
            if (opt_.text)
                opt_.text->instance(c.dl, sub, c.gs.ctm, xocg, c.depth == 0 && c.dl == 0 ? c.mcid : -1, coveredFlag(c));
            Cmd cmd{Op::Instance, uint8_t(group ? kGroup : 0), xocg, gidx, mi, sub, 0, {}};
            { float tb[4]; transformBox(fm.mul(c.gs.ctm), bb[0], bb[1], bb[2], bb[3], tb); dl.setBox(cmd, tb); }
            if (!repeatsLast(c, dl, cmd)) {
                dl.cmds.push_back(cmd);
                out_.st.instances++;
            }
        } else {
            GState& g0 = inner;  // c.gs: forms not instanced leave it as it is
            g0.ctm = fm.mul(c.gs.ctm);
            g0.clipDepth = c.gs.clipDepth;
            g0.clipLevel = c.gs.clipDepth;
            g0.ocgBase = xocg;
            int before = c.gs.clipDepth;
            coverRun_ = coveredFlag(c) != 0;
            runForm(so.s, fres, c.dl, g0, c.depth + 1, hasBB ? bb : nullptr, g0.ctm);
            coverRun_ = false;
            (void)before;
        }
        activeForms_.pop_back();
    }

    // A form drawn again just as the instance before it, with nothing in between (same list, matrix, optional
    // content, clip and frame): what it draws is opaque and in Normal blend, so a second pass changes nothing but
    // the edges it darkens, and it is drawn once, as a shape over itself is. Not under a soft mask or in a
    // knockout group, where drawing again does change the result, nor for a transparency group. Repeats nested
    // this way (forms that each draw the next ten times) then cost one pass per level, not ten to the power.
    int knockoutDepth_ = 0;
    // Deep nesting: a form or Type 3 glyph placed at kMaxDepth or deeper is drawn into the placing list, so that
    // lists nest no deeper than without it. Those levels stop once the page has run deepOps_ operators.
public:
    static constexpr uint64_t kDeepOps = uint64_t(1) << 27;       // kStrictDeepNesting
    static constexpr uint64_t kDeepOpsAgain = uint64_t(1) << 24;  // a page read again for its depth
    uint64_t deepOps_ = kDeepOps;
private:
    bool inlineDeep(const Ctx& c) const { return deep_ && c.depth >= kMaxDepth; }
    bool deepSpent(const Ctx& c) const { return inlineDeep(c) && out_.st.ops > deepOps_; }

    // Text knockout (TK, 9.3.8): from the first glyph of a text object painted with transparency (an opacity below
    // 1, a blend mode other than Normal, or a soft mask) until ET, glyphs go to a list of their own, drawn as a
    // non-isolated knockout group. An operator other than text, colour or graphics state ends it. A segment's
    // worker leaves such a text object to the page's thread.
    const Ctx* knockCtx_ = nullptr;  // the run whose text object is in a group
    uint32_t knockOuter_ = 0;        // the list the group is drawn in
    uint32_t textDl(const Ctx& c) const { return knockCtx_ == &c ? knockOuter_ : c.dl; }
    void knockText(Ctx& c) {
        // Inside a knockout group each glyph is an element already, and knocks out those before it.
        if (knockCtx_ || !c.inText || mode_ == Mode::Scan || c.depth >= kMaxDepth || !c.gs.tk || knockoutDepth_ > 0)
            return;
        const GState& g = c.gs;
        const int tr = g.tr & 3;
        const bool fill = tr == 0 || tr == 2, stroke = tr == 1 || tr == 2;
        if (!((fill && g.fillAlpha < 1) || (stroke && g.strokeAlpha < 1) || g.paint.blend != kBlendNormal ||
              g.smaskDepth > 0 || c.knockAhead))
            return;
        if (mode_ == Mode::Worker) {
            abort_ = true;
            return;
        }
        const uint32_t sub = uint32_t(out_.dls.size());
        out_.dls.emplace_back();
        const DL& outer = out_.dls[c.dl];
        DL& d = out_.dls[sub];
        d.fcx = outer.fcx;
        d.fcy = outer.fcy;
        d.fs = outer.fs;
        knockCtx_ = &c;
        knockOuter_ = c.dl;
        c.dl = sub;
    }
    void endTextGroup(Ctx& c) {
        const uint32_t sub = c.dl;
        c.dl = knockOuter_;
        knockCtx_ = nullptr;
        const DL& g = out_.dls[sub];
        if (g.cmds.empty() || !(g.ext[0] <= g.ext[2] && g.ext[1] <= g.ext[3])) return;
        GroupInfo gi;
        gi.knockout = 1;
        out_.groups.push_back(gi);
        const uint32_t gidx = uint32_t(out_.groups.size());
        const uint32_t mi = matIndex(c.dl, Mat());
        Cmd cmd{Op::Instance, kGroup, 0, gidx, mi, sub, 0, {}};
        const float e[4] = {g.ext[0], g.ext[1], g.ext[2], g.ext[3]};
        DL& dl = out_.dls[c.dl];
        dl.setBox(cmd, e);
        dl.cmds.push_back(cmd);
        out_.st.instances++;
    }
    // Operators that leave a text object's group open.
    bool keepsTextGroup(const Ctx& c, uint32_t k) {
        if (k == K("gs")) return nops_ > 0 && ops_[0].k == 1 && !gsMasks(c, ops_[0].s);
        return textGroupOperator(k);
    }
    static bool textGroupOperator(uint32_t k) {
        switch (k) {
            case K("Tj"): case K("TJ"): case K("'"): case K("\""): case K("Tc"): case K("Tw"): case K("Tz"):
            case K("TL"): case K("Ts"): case K("Tr"): case K("Tf"): case K("Td"): case K("TD"): case K("Tm"):
            case K("T*"): case K("ET"):
            case K("G"): case K("g"): case K("RG"): case K("rg"): case K("K"): case K("k"):
            case K("CS"): case K("cs"): case K("SC"): case K("SCN"): case K("sc"): case K("scn"):
            case K("w"): case K("J"): case K("j"): case K("M"): case K("d"): case K("ri"): case K("i"):
            case K("BMC"): case K("BDC"): case K("EMC"): case K("MP"): case K("DP"): case K("BX"): case K("EX"):
                return true;
            default: return false;
        }
    }
    std::vector<int8_t> opaqueDL_;  // per DL: 0 not known, 1 opaque, -1 not, 2 being looked at
    bool opaqueDL(uint32_t i) {
        if (opaqueDL_.size() < out_.dls.size()) opaqueDL_.resize(out_.dls.size(), 0);
        if (opaqueDL_[i]) return opaqueDL_[i] == 1;
        opaqueDL_[i] = 2;
        bool ok = true;
        for (const Cmd& k : out_.dls[i].cmds) {
            if (k.op == Op::Path || k.op == Op::Glyphs) {
                const Paint& p = out_.paints[k.paint];
                const bool fill = k.op == Op::Glyphs || (k.flags & kFill), stroke = k.op == Op::Path && (k.flags & kStroke);
                ok = p.blend == kBlendNormal && !(k.flags & kPatternFill) && p.fillShade == 0 &&
                     p.strokeShade == 0 && (!fill || (p.fill >> 24) == 255) && (!stroke || (p.stroke >> 24) == 255);
            } else if (k.op == Op::ClipPush) {
                ok = !(k.flags & kSoftMask);
            } else if (k.op == Op::Instance) {
                ok = !(k.flags & kGroup) && k.b < out_.dls.size() && opaqueDL_.size() > k.b && opaqueDL_[k.b] != 2 &&
                     opaqueDL(k.b);
            } else {
                ok = k.op == Op::ClipPop;  // images and shadings: not looked into
            }
            if (!ok) break;
        }
        opaqueDL_[i] = ok ? 1 : -1;
        return ok;
    }
    bool repeatsLast(const Ctx& c, const DL& dl, const Cmd& cmd) {
        if (dl.cmds.empty() || cmd.flags != 0 || c.gs.smaskDepth > 0 || knockoutDepth_ > 0) return false;
        const Cmd& l = dl.cmds.back();
        return l.op == Op::Instance && l.flags == 0 && l.ocg == cmd.ocg && l.paint == cmd.paint && l.a == cmd.a &&
               l.b == cmd.b && std::equal(l.bb, l.bb + 4, cmd.bb) && opaqueDL(cmd.b);
    }

    void runForm(const Stream* s, const Dict* res, uint32_t dl, const GState& g0, int depth, const double* bb,
                 const Mat& bbm, bool uncolored = false) {
        if (stackSpent()) {
            // A segment's worker leaves it to the page's thread, which cuts it from the same origin as an
            // interpretation without workers: the page does not depend on the number of threads.
            if (mode_ == Mode::Worker) abort_ = true;
            else out_.dropped |= kDropFormDepth;
            return;
        }
        const bool split = formParallel(s, dl, g0, uncolored);
        std::vector<uint8_t> buf;
        if (!split) {
            auto t0 = std::chrono::steady_clock::now();
            bool damaged = false;
            doc_.decode(s, buf, true, &damaged);
            if (damaged) problem(kProblemStreamData);
            out_.st.decodeMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            out_.st.contentBytes += buf.size();
        }
        // No copy of g0 here: every byte of this frame is taken again at each level of nesting.
        const int baseDepth = g0.clipDepth;
        if (bb) {  // clip to BBox
            DL& d = out_.dls[dl];
            uint32_t v0 = uint32_t(d.verbs.size()), p0 = uint32_t(d.pts.size() / 2);
            double xs[4] = {bb[0], bb[2], bb[2], bb[0]}, ys[4] = {bb[1], bb[1], bb[3], bb[3]};
            for (int i = 0; i < 4; ++i) {
                d.verbs.push_back(uint8_t(i == 0 ? Verb::Move : Verb::Line));
                d.pts.push_back(float(bbm.a * xs[i] + bbm.c * ys[i] + bbm.e));
                d.pts.push_back(float(bbm.b * xs[i] + bbm.d * ys[i] + bbm.f));
            }
            d.verbs.push_back(uint8_t(Verb::Close));
            Cmd cmd{Op::ClipPush, 0, 0, 0, v0, 5, p0, {}};
            { float tb[4]; transformBox(bbm, bb[0], bb[1], bb[2], bb[3], tb); d.setBox(cmd, tb); }
            d.cmds.push_back(cmd);
        }
        if (split) {
            const bool in = inContents_;
            inContents_ = false;  // progress is the page's contents'
            out_.st.splitForms++;
            runParallel({s}, s->len < ParallelLexer::kLarge, res, g0, dl, depth, bb != nullptr);
            inContents_ = in;
            return;
        }
        run(buf.data(), buf.size(), res, dl, g0, depth, baseDepth, uncolored, nullptr, bb != nullptr);
    }

    // The last scan of asciiDataEnd over the content being read: from 'from', every byte the filter's up to 'stop'
    // (its marker, a byte it cannot hold, or the end). Forgotten when the content or its window changes.
    struct AsciiScan {
        const uint8_t* end = nullptr;
        const uint8_t* from = nullptr;
        const uint8_t* stop = nullptr;
        const uint8_t* ret = nullptr;
        int kind = 0;
        bool ascii = false;
    };
    AsciiScan asciiScan_;

    // An inline image whose first filter is ASCII hex or ASCII base-85 (from just after BI): its data ends at the
    // filter's end-of-data marker, which may be followed by white space and EI only. Returns that marker's end
    // (null when the filter is another, or the marker is not in [p, end)); 'ascii' tells whether it is one.
    const uint8_t* asciiDataEnd(const uint8_t* p, const uint8_t* end, bool& ascii) {
        ascii = false;
        Parser ps{p, end, &tmp_};
        int kind = 0;  // 1 hex, 2 base 85
        for (;;) {
            ps.skipWs();
            if (ps.p >= end) return nullptr;
            if (ps.p + 2 <= end && ps.p[0] == 'I' && ps.p[1] == 'D' && (ps.p + 2 == end || !isRegular(ps.p[2]))) {
                ps.p += 2;
                break;
            }
            Obj k = ps.parse();
            if (k.t != ObjType::Name) {
                if (ps.p < end && k.isNull()) ++ps.p;
                continue;
            }
            Obj v = ps.parse();
            if (k.str() != "F" && k.str() != "Filter") continue;
            if (v.t == ObjType::Arr && !v.a->v.empty()) v = v.a->v[0];
            const std::string_view f = v.t == ObjType::Name ? v.str() : std::string_view();
            kind = (f == "AHx" || f == "ASCIIHexDecode") ? 1 : (f == "A85" || f == "ASCII85Decode") ? 2 : 0;
        }
        if (!kind) return nullptr;
        // The data runs until the end-of-data marker; a byte the filter cannot hold first means there is none
        // (ascii false: no marker to wait for). In base 85 '~' ends the data even without its '>'.
        // Content where the filter's bytes run on for long (base 85 holds most operators) would be read again for
        // every inline image in it: a scan that starts where an earlier one went through ends where that one did.
        AsciiScan& m = asciiScan_;
        if (m.end == end && m.kind == kind && m.from <= ps.p && ps.p <= m.stop) {
            ascii = m.ascii;
            return m.ret;
        }
        auto done = [&](const uint8_t* stop, const uint8_t* ret, bool a) {
            m = AsciiScan{end, ps.p, stop, ret, kind, a};
            ascii = a;
            return ret;
        };
        for (const uint8_t* t = ps.p; t < end; ++t) {
            const uint8_t b = *t;
            if (isWs(b)) continue;
            if (kind == 1) {
                if (b == '>') return done(t, t + 1, true);
                if ((b >= '0' && b <= '9') || ((b | 0x20) >= 'a' && (b | 0x20) <= 'f')) continue;
            } else {
                if (b == '~') {
                    const uint8_t* u = t + 1;
                    while (u < end && isWs(*u)) ++u;
                    return done(t, u < end && *u == '>' ? u + 1 : t + 1, true);
                }
                if ((b >= '!' && b <= 'u') || b == 'z') continue;
            }
            return done(t, nullptr, false);
        }
        return done(end, nullptr, true);
    }

    // Where an inline image's parts are (from just after BI).
    struct InlineImage {
        const uint8_t *dictBeg, *dictEnd, *data, *dataEnd, *after;  // 'after': past its EI
        bool cut = false;  // what follows 'end' could change them: to be found again with more bytes
    };

    // With 'more', the content goes on after 'end', and the search stops as soon as it is known to be cut.
    LEYENDA_NOINLINE InlineImage findInline(const uint8_t* p, const uint8_t* end, bool more) {
        constexpr ptrdiff_t kAhead = 32;  // bytes looked at from an EI on
        InlineImage r{p, p, end, end, end};
        // Whether what follows the data (white space, EI and what comes after it) is not all there.
        auto cutAfter = [&](const uint8_t* at) {
            if (!more) return false;
            while (at < end && isWs(*at)) ++at;
            return end - at < kAhead;
        };
        bool ascii;
        const uint8_t* eod = asciiDataEnd(p, end, ascii);
        Parser ps{p, end, &tmp_};
        int64_t w = 0, h = 0, bpc = 8, comps = 1, len = -1;
        bool filtered = false, mask = false, flate = false, lzw = false;
        int early = 1;  // LZW /EarlyChange
        for (;;) {
            ps.skipWs();
            if (ps.p >= end) break;
            if (ps.p + 2 <= end && ps.p[0] == 'I' && ps.p[1] == 'D' && (ps.p + 2 == end || !isRegular(ps.p[2]))) {
                r.dictEnd = ps.p;
                ps.p += 2;
                break;
            }
            Obj k = ps.parse();
            if (k.t != ObjType::Name) {
                if (ps.p < end && k.isNull()) ++ps.p;
                continue;
            }
            Obj v = ps.parse();
            std::string_view kn = k.str();
            auto whole = [](double x) { return int64_t(std::clamp(std::isfinite(x) ? x : 0.0, -1e15, 1e15)); };
            if (kn == "W" || kn == "Width") w = whole(v.num());
            else if (kn == "H" || kn == "Height") h = whole(v.num());
            else if (kn == "BPC" || kn == "BitsPerComponent") bpc = whole(v.num(8));
            else if (kn == "F" || kn == "Filter") {
                filtered = !v.isNull();
                const Obj first = v.t == ObjType::Arr && !v.a->v.empty() ? v.a->v[0] : v;
                flate = first.t == ObjType::Name && (first.str() == "Fl" || first.str() == "FlateDecode");
                lzw = first.t == ObjType::Name && (first.str() == "LZW" || first.str() == "LZWDecode");
            } else if (kn == "DP" || kn == "DecodeParms") {
                const Obj first = v.t == ObjType::Arr && !v.a->v.empty() ? v.a->v[0] : v;
                if (first.t == ObjType::Dct)
                    if (const Obj* e = first.d->get("EarlyChange"))
                        early = toInt(e->num(1));  // as the decoder reads it
            } else if (kn == "L" || kn == "Length") len = v.isNum() ? whole(v.num()) : -1;
            else if (kn == "IM" || kn == "ImageMask") mask = v.t == ObjType::Bool && v.b;
            else if (kn == "CS" || kn == "ColorSpace") {
                std::string_view cn = v.str();
                comps = (cn == "RGB" || cn == "DeviceRGB") ? 3 : (cn == "CMYK" || cn == "DeviceCMYK") ? 4 : 1;
            }
        }
        const uint8_t* q = ps.p;
        if (more && (end - q < kAhead || (ascii && !eod))) {
            r.cut = true;
            return r;
        }
        if (q < end && isWs(*q)) ++q;
        if (mask) {
            comps = 1;
            bpc = 1;
        }
        const uint8_t* stop = nullptr;
        if (!filtered && w > 0 && h > 0 && w <= (int64_t(1) << 31) && bpc > 0 && bpc <= 32) {
            const uint64_t row = (uint64_t(w) * uint64_t(comps) * uint64_t(bpc) + 7) / 8;
            const bool held = q <= end && uint64_t(h) <= uint64_t(end - q) / row;
            if (more && (!held || cutAfter(q + size_t(uint64_t(h) * row)))) {
                r.cut = true;
                return r;
            }
            if (held) {
                Parser chk{q + size_t(uint64_t(h) * row), end, &tmp_};
                if (chk.keyword("EI")) stop = chk.p;
            }
        }
        const uint8_t* dataEnd = stop ? stop - 2 : nullptr;
        // Where the data says it ends, when EI follows there: the length given (/L, PDF 2.0), or the end of the
        // zlib stream of Flate data (whose bytes may hold " EI " anywhere, in stored blocks as they are).
        auto endsAt = [&](const uint8_t* at) {
            if (stop || at < q || at > end) return;
            Parser chk{at, end, &tmp_};
            if (chk.keyword("EI")) {
                stop = chk.p;
                dataEnd = at;
            }
        };
        if (len >= 0 && !stop) {
            const bool held = uint64_t(len) <= uint64_t(end - q);
            if (more && (!held || cutAfter(q + size_t(len)))) {
                r.cut = true;
                return r;
            }
            if (held) endsAt(q + size_t(len));
        }
        if (flate && !stop && q < end) {
            bool cut = false;
            const size_t n = zlibStreamLength(q, size_t(end - q), kMaxDecoded, &cut);
            if (more && (cut || (n && cutAfter(q + n)))) {
                r.cut = true;
                return r;
            }
            if (n) endsAt(q + n);
        }
        if (lzw && !stop && q < end) {  // the end of LZW data: its end-of-data code
            bool cut = false;
            const size_t n = lzwStreamLength(q, size_t(end - q), early, kMaxDecoded, &cut);
            if (more && (cut || (n && cutAfter(q + n)))) {
                r.cut = true;
                return r;
            }
            if (n) endsAt(q + n);
        }
        if (!stop && eod) {  // ASCII data: EI only after its end-of-data marker
            if (cutAfter(eod)) {
                r.cut = true;
                return r;
            }
            Parser chk{eod, end, &tmp_};
            if (chk.keyword("EI")) {
                stop = chk.p;
                dataEnd = eod;
            }
        }
        if (!stop) {
            // "EI" preceded by white space, followed by a delimiter, and then by text that looks like content
            // (binary filter output can contain " EI " by chance).
            auto looksLikeContent = [&](const uint8_t* t) {
                for (int i = 0; i < 24 && t < end; ++i, ++t) {
                    if (t + 2 < end && t[0] == 'I' && t[1] == 'D' && isWs(t[2])) return true;  // next inline image
                    if (!(isWs(*t) || (*t >= 0x20 && *t < 0x7f))) return false;
                }
                return true;
            };
            for (const uint8_t* s = q; s + 2 <= end; ++s)
                if (s[0] == 'E' && s[1] == 'I' && (s == q || isWs(s[-1])) && (s + 2 == end || !isRegular(s[2])) &&
                    looksLikeContent(s + 2)) {
                    stop = s + 2;
                    dataEnd = s;
                    break;
                }
            if (more && (!stop || end - dataEnd < kAhead)) {
                r.cut = true;
                return r;
            }
        }
        r.data = q;
        r.after = stop ? stop : end;
        r.dataEnd = std::max(dataEnd ? dataEnd : end, q);
        return r;
    }

    void inlineImage(Ctx& c, const InlineImage& im) {
        const Stream* is = doc_.internInline(im.dictBeg, im.dictEnd, im.data, size_t(im.dataEnd - im.data), c.res);
        emitImage(c, is, uint32_t(reinterpret_cast<uintptr_t>(is)), c.ocg);
        out_.st.inlineImages++;
    }

    // The MCID of a BDC property list (inline or named in /Properties), or -1.
    int32_t mcidFor(const Ctx& c, const Operand& props) {
        const Dict* d = nullptr;
        Obj o;
        if (props.k == 1 && c.res) {
            if (const Obj* pr = c.res->get("Properties"))
                if (const Dict* pd = doc_.resourceDictOf(*pr))
                    if (const Obj* e = pd->get(props.s)) d = doc_.resourceDictOf(*e);
        } else if (props.k == 5) {
            d = doc_.dictOf(props.obj);
        }
        const Obj* m = d ? d->get("MCID") : nullptr;
        if (!m) return -1;
        o = doc_.resolve(*m);
        return o.isNum() && o.num() >= 0 && o.num() < 2147483647.0 ? int32_t(o.num()) : -1;
    }

    static uint8_t coveredFlag(const Ctx& c) { return c.atDepth >= 0 || c.covered ? kTextCovered : 0; }

    // Whether a BDC property list (inline or named in /Properties) holds /ActualText; its text in 'out'.
    bool actualTextFor(const Ctx& c, const Operand& props, std::u32string& out) {
        const Dict* d = nullptr;
        if (props.k == 1 && c.res) {
            if (const Obj* pr = c.res->get("Properties"))
                if (const Dict* pd = doc_.resourceDictOf(*pr))
                    if (const Obj* e = pd->get(props.s)) d = doc_.resourceDictOf(*e);
        } else if (props.k == 5) {
            d = doc_.dictOf(props.obj);
        }
        const Obj* a = d ? d->get("ActualText") : nullptr;
        if (!a) return false;
        const Obj o = doc_.resolve(*a);
        if (o.t != ObjType::Str && o.t != ObjType::HexStr) return false;
        const std::string u8 = textString(o);
        out = utf8ToUtf32(u8.data(), u8.size());
        out.erase(std::remove(out.begin(), out.end(), char32_t(0xFEFF)), out.end());  // a byte order mark written twice
        return true;
    }

    void setMcid(Ctx& c, int32_t id) {
        if (id == c.mcid) return;
        c.mcid = id;
        if (c.depth != 0 || c.dl != 0 || mode_ == Mode::Scan) return;  // ids inside forms are not the page's
        const uint32_t at = uint32_t(out_.dls[0].cmds.size());
        auto& r = out_.mcidRuns;
        if (!r.empty() && r.back().first == at) r.back().second = id;
        else if (r.size() < (1u << 24)) r.emplace_back(at, id);
    }

    uint16_t ocgFor(const Ctx& c, const Operand& props) {
        Obj o;
        uint64_t num = 0;
        if (props.k == 1 && c.res) {
            if (const Obj* pr = c.res->get("Properties"))
                if (const Dict* pd = doc_.dictOf(*pr))
                    if (const Obj* e = pd->get(props.s)) {
                        if (e->t == ObjType::Ref) num = e->ref.num;
                        o = doc_.resolve(*e);
                    }
        } else if (props.k == 5) {
            o = props.obj;
        }
        return ocgForRef(num, o);
    }

    // Combines the enclosing group with a nested one: the content is visible only when both are.
    uint16_t ocgNest(uint16_t outer, uint16_t inner) {
        if (!inner || inner == outer) return outer;
        if (!outer) return inner;
        const uint32_t key = uint32_t(outer) << 16 | inner;
        auto it = ocgPair_.find(key);
        if (it != ocgPair_.end()) return it->second;
        if (out_.ocgTerms.size() >= 65535) return out_.ocgHidden[outer - 1] ? outer : inner;  // out of indices
        std::vector<PageDL::OcTerm> terms = out_.ocgTerms[outer - 1];
        terms.insert(terms.end(), out_.ocgTerms[inner - 1].begin(), out_.ocgTerms[inner - 1].end());
        out_.ocgTerms.push_back(std::move(terms));
        out_.ocgNames.push_back(out_.ocgNames[inner - 1]);
        out_.ocgHidden.push_back(out_.ocgHidden[outer - 1] || out_.ocgHidden[inner - 1]);
        const uint16_t idx = uint16_t(out_.ocgTerms.size());
        ocgPair_.emplace(key, idx);
        return idx;
    }

    uint16_t ocgForEntry(const Obj& e) {
        if (e.t != ObjType::Ref) return ocgForRef(0, e);  // a direct membership dictionary, or nothing
        return ocgForRef(e.ref.num, doc_.resolve(e));
    }

    // A visibility expression (/VE): [/And|/Or operands...] or [/Not operand], each operand a group or a nested
    // expression, nested to any depth. Appends it in prefix order; false when it is not a valid one or has more
    // than kMaxVeNodes terms (then it is ignored).
    bool visibilityExpr(const Obj& root, std::vector<PageDL::OcTerm::Ve>& out) {
        using Ve = PageDL::OcTerm::Ve;
        constexpr size_t kMaxVeNodes = 4096;
        std::vector<Obj> todo{root};  // operands still to read, the next one last
        while (!todo.empty()) {
            const Obj e = todo.back();
            todo.pop_back();
            const Obj v = doc_.resolve(e);
            if (v.t == ObjType::Dct) {
                if (e.t != ObjType::Ref) return false;
                out.push_back({Ve::Group, 0, uint32_t(e.ref.num)});
                continue;
            }
            if (v.t != ObjType::Arr || v.a->v.empty()) return false;
            const Obj op = doc_.resolve(v.a->v[0]);
            const size_t n = v.a->v.size() - 1;
            Ve node;
            if (op.isName("And")) node.op = Ve::And;
            else if (op.isName("Or")) node.op = Ve::Or;
            else if (op.isName("Not")) node.op = Ve::Not;
            else return false;
            if (n == 0 || (node.op == Ve::Not && n != 1) || n > 0xffff) return false;
            // Every pending operand adds at least one term.
            if (out.size() + 1 + todo.size() + n > kMaxVeNodes) return false;
            node.n = uint16_t(n);
            out.push_back(node);
            for (size_t i = n; i >= 1; --i) todo.push_back(v.a->v[i]);
        }
        return true;
    }

    uint16_t ocgForRef(uint64_t num, const Obj& o) {
        // A group is an indirect object; a membership dictionary may also be written directly (no number).
        const bool direct = !num && o.t == ObjType::Dct && isOcmd(o.d);
        if (!num && !direct) return 0;
        if (direct) {
            auto it = ocmdIdx_.find(o.d);
            if (it != ocmdIdx_.end()) return it->second;
        } else {
            auto it = ocgIdx_.find(uint32_t(num));
            if (it != ocgIdx_.end()) return it->second;
        }
        if (out_.ocgTerms.size() >= 65535) return 0;  // out of indices: shown
        uint16_t idx = uint16_t(out_.ocgNames.size() + 1);
        std::string nm;
        bool hid = doc_.ocgHidden(uint32_t(num), opt_.intent);
        PageDL::OcTerm term;
        term.groups.push_back(uint32_t(num));
        if (o.t == ObjType::Dct) {
            if (const Obj* n = o.d->get("Name")) {
                Obj nv = doc_.resolve(*n);
                if (nv.t == ObjType::Str) decodeLiteral(nv.str(), nm);
            }
            if (isOcmd(o.d)) {
                // Membership dictionary: /P AnyOn (default), AllOn, AnyOff, AllOff over /OCGs.
                term.groups.clear();
                // Named by its groups' names.
                auto member = [&](const Obj& r) {
                    term.groups.push_back(r.ref.num);
                    const Obj gd = doc_.resolve(r);
                    if (gd.t != ObjType::Dct || nm.size() > 256) return;
                    if (const Obj* n = gd.d->get("Name")) {
                        const Obj nv = doc_.resolve(*n);
                        std::string one;
                        if (nv.t == ObjType::Str) decodeLiteral(nv.str(), one);
                        if (!one.empty()) nm += (nm.empty() ? "" : ", ") + one;
                    }
                };
                if (const Obj* g = o.d->get("OCGs")) {
                    Obj gv = doc_.resolve(*g);
                    if (g->t == ObjType::Ref && gv.t == ObjType::Dct) {  // one group
                        member(*g);
                    } else if (gv.t == ObjType::Arr) {
                        for (const Obj& e : gv.a->v)
                            if (e.t == ObjType::Ref) member(e);
                    }
                }
                std::string_view pol = "AnyOn";
                if (const Obj* pp = o.d->get("P")) { Obj pv = doc_.resolve(*pp); if (pv.t == ObjType::Name) pol = pv.str(); }
                term.policy = pol == "AllOn"    ? PageDL::OcTerm::AllOn
                              : pol == "AnyOff" ? PageDL::OcTerm::AnyOff
                              : pol == "AllOff" ? PageDL::OcTerm::AllOff
                                                : PageDL::OcTerm::AnyOn;
                // A visibility expression, when valid, decides instead of /OCGs and /P.
                if (const Obj* ve = o.d->get("VE")) {
                    std::vector<PageDL::OcTerm::Ve> expr;
                    if (visibilityExpr(*ve, expr)) {
                        term.ve = std::move(expr);
                        for (const PageDL::OcTerm::Ve& x : term.ve)
                            if (x.op == PageDL::OcTerm::Ve::Group && term.groups.size() < 64 &&
                                std::find(term.groups.begin(), term.groups.end(), x.group) == term.groups.end())
                            {
                                Obj r;
                                r.t = ObjType::Ref;
                                r.ref = {x.group, 0};
                                member(r);
                            }
                    }
                }
                hid = !PageDL::ocVisible(term, [&](uint32_t g) { return !doc_.ocgHidden(g, opt_.intent); });
            }
        }
        out_.ocgNames.push_back(nm);
        out_.ocgHidden.push_back(hid);
        out_.ocgTerms.push_back({std::move(term)});
        if (direct) ocmdIdx_.emplace(o.d, idx);
        else ocgIdx_.emplace(uint32_t(num), idx);
        return idx;
    }

    bool isOcmd(const Dict* d) {
        const Obj* ty = d->get("Type");
        return ty && doc_.resolve(*ty).isName("OCMD");
    }

    // ------------------------------------------------------------- main loop
    // The lexer over one window of contents. kWindow: the window may be followed by more of the same stream
    // (ContentChain::partial), and a token cut by its end is read again from its start once more is in. Without
    // it, the loop does no bookkeeping at all (a separate instance keeps the common case as fast as it can be).
    template <bool kWindow, class Chain = ContentChain>
    void lex(Ctx& c, const uint8_t* p, const uint8_t* end, Chain* chain) {
        asciiScan_ = {};
        struct Forget {  // the content read after this (an enclosing stream's) is another
            AsciiScan& m;
            ~Forget() { m = {}; }
        } forget{asciiScan_};
        // start of the token being read and the operands before it
        const uint8_t* tok = p;
        int tokN = nops_;
        size_t tokA = arr_.size();
        bool win = kWindow;
        if (cancelled_) return;
        for (;;) {
            if (p >= end) {
                if (!kWindow || !win) break;
                p = tok;
                nops_ = tokN;
                arr_.resize(tokA);
                // The window at least doubles: a token longer than it (a string of many MB) is read again
                // from its start only as many times as its size doubles.
                const auto w = chain->refill(tok, p, end, size_t(end - p) * 2 + ContentChain::kPiece,
                                             nops_ > 0 || !arr_.empty());
                asciiScan_ = {};
                tok = w.from, p = w.p, end = w.end;
                win = chain->partial();
                continue;
            }
            uint8_t ch = *p;
            if (isWs(ch)) {
                do ++p;
                while (p < end && isWs(*p));
                if (kWindow && win) {
                    tok = p;
                    tokN = nops_;
                    tokA = arr_.size();
                }
                continue;
            }
            if (kWindow && win) {
                tok = p;
                tokN = nops_;
                tokA = arr_.size();
            }
            if (unsigned(ch - '0') < 10 || ch == '-' || ch == '+' || ch == '.') {
                bool isInt;
                int64_t iv;
                const uint8_t* const at = p;
                double v = parseNumber(p, end, isInt, iv);
                // A number run into other characters ("1.2.3", "12l"): one token, an unknown operator (below).
                if (malformedNumber(at, p, end)) [[unlikely]] {
                    p = at;
                } else {
                    if (nops_ < 64) {
                        ops_[nops_].k = 0;
                        ops_[nops_].s = {};
                        ops_[nops_].n = v;
                        ++nops_;
                    }
                    continue;
                }
            }
            switch (ch) {
                case '/': {
                    const uint8_t* s = ++p;
                    while (p < end && isRegular(*p)) ++p;
                    if (nops_ < 64) {
                        ops_[nops_].k = 1;
                        ops_[nops_].s = keptName(s, p, &tmp_);
                        ++nops_;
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
                    if (nops_ < 64) {
                        ops_[nops_].k = 2;
                        ops_[nops_].s = {reinterpret_cast<const char*>(s), size_t(std::min(p, end) - s)};
                        ++nops_;
                    }
                    if (p < end) ++p;
                    continue;
                }
                case '<': {
                    if (p + 1 < end && p[1] == '<') {
                        Parser ps{p, end, &tmp_};
                        Obj o = ps.parse();
                        p = ps.p;
                        if (nops_ < 64) {
                            ops_[nops_].k = 5;
                            ops_[nops_].s = {};
                            ops_[nops_].obj = o;
                            ++nops_;
                        }
                        continue;
                    }
                    const uint8_t* s = ++p;
                    while (p < end && *p != '>') ++p;
                    if (nops_ < 64) {
                        ops_[nops_].k = 3;
                        ops_[nops_].s = {reinterpret_cast<const char*>(s), size_t(p - s)};
                        ++nops_;
                    }
                    if (p < end) ++p;
                    continue;
                }
                case '[': {
                    ++p;
                    uint32_t a0 = uint32_t(arr_.size());
                    while (p < end && *p != ']') {
                        uint8_t e = *p;
                        if (isWs(e)) {
                            ++p;
                        } else if (unsigned(e - '0') < 10 || e == '-' || e == '+' || e == '.') {
                            bool isInt;
                            int64_t iv;
                            Operand o{};
                            o.k = 0;
                            o.n = parseNumber(p, end, isInt, iv);
                            arr_.push_back(o);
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
                            Operand o{};
                            o.k = 2;
                            o.s = {reinterpret_cast<const char*>(s), size_t(std::min(p, end) - s)};
                            arr_.push_back(o);
                            if (p < end) ++p;
                        } else if (e == '<') {
                            const uint8_t* s = ++p;
                            while (p < end && *p != '>') ++p;
                            Operand o{};
                            o.k = 3;
                            o.s = {reinterpret_cast<const char*>(s), size_t(p - s)};
                            arr_.push_back(o);
                            if (p < end) ++p;
                        } else if (e == '/') {
                            const uint8_t* s = ++p;
                            while (p < end && isRegular(*p)) ++p;
                            Operand o{};
                            o.k = 1;
                            o.s = keptName(s, p, &tmp_);
                            arr_.push_back(o);
                        } else if (e == '%') {  // a comment, up to the end of the line
                            while (p < end && *p != '\n' && *p != '\r') ++p;
                        } else {
                            ++p;  // nested arrays/junk ignored
                        }
                    }
                    if (p < end) ++p;
                    if (nops_ < 64) {
                        ops_[nops_].k = 4;
                        ops_[nops_].s = {};
                        ops_[nops_].a0 = a0;
                        ops_[nops_].an = uint32_t(arr_.size()) - a0;
                        ++nops_;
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
                    problem(kProblemSyntax);
                    continue;
                default:
                    break;
            }
            const uint8_t* s = p;
            while (p < end && isRegular(*p)) ++p;
            if (kWindow && win && p >= end) continue;  // the operator may go on: read it again
            size_t len = size_t(p - s);
            if (len == 0) {
                ++p;
                continue;
            }
            if (len <= 3) {
                uint32_t k = 0;
                for (size_t i = 0; i < len; ++i) k |= uint32_t(s[i]) << (8 * i);
                if (k == K("BI")) {
                    // the whole inline image (up to EI) must be in the window: its data may hold " EI " too
                    InlineImage im = findInline(p, end, kWindow && win);
                    while (kWindow && im.cut) {
                        const auto w = chain->refill(tok, p, end, size_t(end - p) * 2 + ContentChain::kPiece, true);
                        asciiScan_ = {};
                        tok = w.from, p = w.p, end = w.end;
                        win = chain->partial();
                        im = findInline(p, end, win);
                    }
                    p = im.after;
                    inlineImage(c, im);
                } else if (!g_lexOnly) {
                    if (k == K("BT")) {
                        // whether a later glyph of this text object may be painted with transparency: up to its ET
                        // or kKnockAhead bytes, whatever the window
                        c.knockAhead = false;
                        if (c.gs.tk && mode_ != Mode::Scan && knockoutDepth_ == 0 && transparentGsIn(c.res)) {
                            int ahead = textKnocksAhead(c, p, end, kWindow && win);
                            while (kWindow && ahead < 0) {
                                const auto w = chain->refill(tok, p, end, size_t(end - p) * 2 + ContentChain::kPiece, true);
                                asciiScan_ = {};
                                tok = w.from, p = w.p, end = w.end;
                                win = chain->partial();
                                ahead = textKnocksAhead(c, p, end, win);
                            }
                            c.knockAhead = ahead > 0;
                        }
                    }
                    exec(c, k);
                }
                if ((++cancelTick_ & 1023) == 0 && poll(chain ? chain->at(p) : kNoPosition)) {
                    cancelled_ = true;
                    return;
                }
            } else {
                longToken(std::string_view(reinterpret_cast<const char*>(s), len));
            }
            nops_ = 0;
            arr_.clear();
            if constexpr (std::is_same_v<Chain, ParWindow>) {
                if (chain->agrees(p)) {  // the workers' reading takes over from here
                    parAt_ = chain->at(p);
                    parSynced_ = true;
                    return;
                }
            }
            if (kWindow && win) {
                tok = p;
                tokN = 0;
                tokA = 0;
                // nothing read from the window is pending now: move it on before reaching its end
                if (size_t(end - p) < ContentChain::kMargin) {
                    const auto w = chain->refill(tok, p, end, ContentChain::kPiece, false);
                    asciiScan_ = {};
                    tok = w.from, p = w.p, end = w.end;
                    win = chain->partial();
                }
            }
        }
    }

    // Page contents read by ParallelLexer: its workers' groups are run where their reading agrees with the
    // interpreter's; elsewhere the interpreter reads the bytes itself (lex) until they agree again.
    // ---- parallel interpretation (see Mode) ------------------------------------------------------------------
    static bool deviceSpaceName(std::string_view n) {
        return n == "DeviceGray" || n == "DeviceRGB" || n == "DeviceCMYK";  // abbreviations may name resources
    }
    static bool isDeviceCS(const CSInfo* cs) { return cs == &g_gray || cs == &g_rgb || cs == &g_cmyk; }
    bool nameOperand() const {
        for (int i = 0; i < nops_; ++i)
            if (ops_[i].k == 1) return true;
        return false;
    }
    // An ExtGState with a soft mask: it draws the mask's group and pushes a clip.
    bool gsMasks(const Ctx& c, std::string_view name) {
        const Obj* eg = c.res ? c.res->get("ExtGState") : nullptr;
        const Dict* egd = eg ? doc_.resourceDictOf(*eg) : nullptr;
        const Dict* d = egd && egd->get(name) ? doc_.resourceDictOf(*egd->get(name)) : nullptr;
        return d && d->get("SMask");
    }

    // Whether a graphics state parameter dictionary brings transparency to what is painted after it: an opacity
    // below 1 or a blend mode other than Normal.
    bool gsTransparent(const Dict* d) {
        if (!d) return false;
        for (const char* key : {"ca", "CA"})
            if (const Obj* o = d->get(key)) {
                const Obj v = doc_.resolve(*o);
                if (v.isNum() && v.num() < 1) return true;
            }
        if (const Obj* o = d->get("BM")) {
            Obj v = doc_.resolve(*o);
            if (v.t == ObjType::Arr) v = v.a->v.empty() ? Obj() : doc_.resolve(v.a->v[0]);
            if (v.t == ObjType::Name && !v.isName("Normal") && !v.isName("Compatible")) return true;
        }
        return false;
    }
    // Whether some graphics state in the resources brings transparency (cached per resource dictionary).
    std::unordered_map<const Dict*, bool> transparentGsIn_;
    const Dict* lastGsRes_ = nullptr;
    bool lastGsAny_ = false;
    bool transparentGsIn(const Dict* res) {
        if (!res) return false;
        if (res == lastGsRes_) return lastGsAny_;
        lastGsRes_ = res;
        lastGsAny_ = transparentGsIn1(res);
        return lastGsAny_;
    }
    bool transparentGsIn1(const Dict* res) {
        auto it = transparentGsIn_.find(res);
        if (it != transparentGsIn_.end()) return it->second;
        bool any = false;
        const Obj* eg = res->get("ExtGState");
        if (const Dict* egd = eg ? doc_.resourceDictOf(*eg) : nullptr)
            for (const auto& e : egd->v)
                if ((any = gsTransparent(doc_.resourceDictOf(e.second)))) break;
        transparentGsIn_.emplace(res, any);
        return any;
    }
    // From just after a BT: whether a gs bringing transparency comes before its ET, with no operator on the way
    // that ends the text object's group (keepsTextGroup). 1 yes, 0 no, -1 not known yet: the content goes on
    // after 'end' ('more') and more of it is needed. Looks at kKnockAhead bytes at most.
    static constexpr size_t kKnockAhead = 256 * 1024;
    int textKnocksAhead(const Ctx& c, const uint8_t* p, const uint8_t* end, bool more) {
        const uint8_t* const stop = size_t(end - p) > kKnockAhead ? p + kKnockAhead : end;
        const int atEnd = stop < end || !more ? 0 : -1;  // what running out of bytes means
        const uint8_t *name0 = nullptr, *name1 = nullptr;  // the last name operand
        while (p < stop) {
            const uint8_t ch = *p;
            if (isWs(ch)) {
                ++p;
            } else if (ch == '%') {
                while (p < stop && *p != '\n' && *p != '\r') ++p;
            } else if (ch == '(') {  // as the lexer reads strings
                int d = 1;
                for (++p; p < stop; ++p) {
                    if (*p == '\\') {
                        if (++p >= stop) break;
                    } else if (*p == '(') {
                        ++d;
                    } else if (*p == ')' && --d == 0) {
                        break;
                    }
                }
                if (p >= stop) return atEnd;
                ++p;
            } else if (ch == '<' && !(p + 1 < stop && p[1] == '<')) {
                while (p < stop && *p != '>') ++p;
                if (p >= stop) return atEnd;
                ++p;
            } else if (ch == '[' || ch == '<') {  // an array (TJ) or a dictionary (BDC): whole, or not known
                Parser ps{p, stop, &tmp_};
                ps.parse();
                if (ps.p >= stop) return atEnd;
                p = ps.p;
            } else if (ch == '/') {
                const uint8_t* s = ++p;
                while (p < stop && isRegular(*p)) ++p;
                if (p >= stop) return atEnd;
                name0 = s, name1 = p;
            } else if (!isRegular(ch)) {
                ++p;  // a stray delimiter
            } else {
                const uint8_t* s = p;
                while (p < stop && isRegular(*p)) ++p;
                if (p >= stop) return atEnd;
                const bool number = unsigned(ch - '0') < 10 || ch == '-' || ch == '+' || ch == '.';
                if (number) continue;
                const size_t len = size_t(p - s);
                uint32_t k = 0;
                if (len <= 3)
                    for (size_t i = 0; i < len; ++i) k |= uint32_t(s[i]) << (8 * i);
                if (len > 3 || k == K("ET")) return 0;
                if (k == K("gs")) {
                    const Obj* eg = c.res ? c.res->get("ExtGState") : nullptr;
                    const Dict* egd = eg ? doc_.resourceDictOf(*eg) : nullptr;
                    const Obj* e = egd && name0 ? egd->get(keptName(name0, name1, &tmp_)) : nullptr;  // as keys are kept
                    const Dict* d = e ? doc_.resourceDictOf(*e) : nullptr;
                    if (d && d->get("SMask")) return 0;  // ends the group
                    if (gsTransparent(d)) return 1;
                    continue;
                }
                if (!textGroupOperator(k)) return 0;
            }
        }
        return atEnd;
    }

    // Worker: whether a segment's thread runs operator k here. Others (forms, images, shadings, patterns, colour
    // spaces other than the device ones, soft masks, optional content, Type 3 text) need the page's tables: the
    // segment is then run by the page's interpreter instead.
    bool workerRuns(const Ctx& c, uint32_t k) {
        const GState& g = c.gs;
        switch (k) {
            case K("m"): case K("l"): case K("c"): case K("v"): case K("y"): case K("h"): case K("re"):
            case K("S"): case K("s"): case K("f"): case K("F"): case K("f*"): case K("B"): case K("B*"):
            case K("b"): case K("b*"): case K("n"): case K("W"): case K("W*"):
            case K("q"): case K("Q"): case K("cm"): case K("w"): case K("J"): case K("j"): case K("d"):
            case K("M"): case K("ri"): case K("i"):
            case K("G"): case K("g"): case K("RG"): case K("rg"): case K("K"): case K("k"):
            case K("BT"): case K("ET"): case K("Tc"): case K("Tw"): case K("Tz"): case K("TL"): case K("Ts"):
            case K("Td"): case K("TD"): case K("Tm"): case K("T*"): case K("Tf"):
            case K("BMC"): case K("EMC"): case K("BX"): case K("EX"):
                return true;
            case K("Tr"): return num(0) >= 0 && num(0) < 4;
            // text that clips is the page thread's: the scan does not follow the clip ET pushes
            case K("Tj"): case K("TJ"): case K("'"): case K("\""): return !(g.font && g.font->t3) && !(g.tr & 4);
            case K("CS"): case K("cs"): return nops_ > 0 && ops_[0].k == 1 && deviceSpaceName(ops_[0].s);
            case K("SC"): case K("SCN"): return isDeviceCS(g.strokeCS) && !nameOperand();
            case K("sc"): case K("scn"): return isDeviceCS(g.fillCS) && !nameOperand();
            case K("BDC"): return !(nops_ >= 2 && ops_[0].k == 1 && ops_[0].s == "OC");
            case K("gs"): return nops_ > 0 && ops_[0].k == 1 && !gsMasks(c, ops_[0].s);
            default: return false;
        }
    }

    // Scan: follows one group's effect on the state without drawing (the segment's thread draws it). Returns
    // false, having done nothing, for an operator a segment's thread does not run (workerRuns): it is run by
    // the page's interpreter, after every segment before it is in place.
    bool scanGroup(Ctx& c, const ParallelLexer::Chunk& ch, const ParallelLexer::Group& g) {
        switch (g.op) {
            case 0: return true;  // a long token: reported by its segment
            case K("m"): case K("re"):
                lastMoveCh_ = &ch;
                lastMoveG_ = &g;
                [[fallthrough]];
            case K("l"): case K("c"): case K("v"): case K("y"):
                c.scanPath = true;
                lastPathCh_ = &ch;
                lastPathG_ = &g;
                return true;
            case K("h"):  // closes a path being built: the current point goes back to the subpath's start
                if (c.scanPath) {
                    lastPathCh_ = &ch;
                    lastPathG_ = &g;
                }
                return true;
            // the text matrices matter inside BT ... ET only, and segments start outside
            case K("Td"): case K("Tm"): case K("T*"):
                return true;
            case K("Tj"): case K("TJ"): case K("'"):
                return !(c.gs.font && c.gs.font->t3) && !(c.gs.tr & 4);
            case K("BT"):
                c.inText = true;
                return true;
            case K("ET"):
                c.inText = false;
                return true;
            case K("S"): case K("s"): case K("f"): case K("F"): case K("f*"): case K("B"): case K("B*"):
            case K("b"): case K("b*"): case K("n"):
                if (c.clipPending && c.scanPath) c.gs.clipDepth++;  // as emitPath does
                c.clipPending = false;
                c.scanPath = false;
                return true;
            case K("W"): case K("W*"):
                // Above a soft mask the page's thread keeps a copy of each clip, to push it again when the mask is
                // replaced: it draws them itself, unless the segments hand them over.
                if (c.gs.smaskDepth > 0 && !(opt_.fastPaths & kFastMaskClips)) return false;
                c.clipPending = true;
                c.clipEO = g.op == K("W*");
                return true;
            case K("Q"):  // the clips it pops are popped by the segment
                // Back to a state whose soft mask was replaced: its mask and clips are pushed again, from and to
                // copies the page's thread keeps.
                if (!c.stack.empty() && c.stack.back().rebuild) return false;
                if (!c.stack.empty()) {
                    c.gs = c.stack.back();
                    c.stack.pop_back();
                }
                return true;
            case K("BI"): case K("Do"): case K("sh"): case K("d0"): case K("d1"): return false;
            default: break;
        }
        loadOperands(ch, g);
        const bool here = !workerRuns(c, g.op);
        if (!here) {
            if (g.op == K("TD")) {
                c.gs.tl = float(-num(1));
            } else if (g.op == K("\"")) {  // its text is drawn by the segment; Tw and Tc stay set
                if (nops_ >= 3 && (ops_[2].k == 2 || ops_[2].k == 3)) {
                    c.gs.tw = float(ops_[0].n);
                    c.gs.tc = float(ops_[1].n);
                }
            } else {
                exec(c, g.op);
                if (g.op == K("Tf")) noteFont(c.gs.font);
            }
        }
        nops_ = 0;
        arr_.clear();
        return !here;
    }

    struct Segment {
        struct Piece {
            const ParallelLexer::Chunk* ch;
            uint32_t g0, g1;
        };
        std::vector<Piece> pieces;
        Ctx start;  // the state it starts in
        int compat = 0;
        uint64_t keep = ~uint64_t(0);  // contents position of its first chunk: kept until it is in place
        uint32_t ops = 0;
        std::vector<FontInfo*> used;   // the page interpreter's fonts it may draw with
        std::vector<std::unique_ptr<FontInfo>> copies;  // and its own copies of them
        std::unordered_map<const Dict*, FontInfo*> fonts;
        std::unordered_map<const FontInfo*, FontInfo*> byInfo;
        PageDL frag;
        std::unique_ptr<TextSink> text;  // its glyphs, when the page's text is collected
        bool aborted = false;
        // Its paths encoded on its thread, with the page DL's compaction grid (cq 0: none).
        float cq = 0;
        int32_t cox = 0, coy = 0;
        CompactPiece piece;
        uint64_t textShown = 0, strokes = 0;
        bool compacted = false;
        bool done = false;  // under SegPool::mu
        uint64_t seq = 0;   // its place among the segments given out
        // Cut in the middle of a path: contIn, it starts inside a path begun before it; contOut, it ends inside
        // one, built as far as tailVerbs and tailPts, which continue the path before it when tailExtends.
        bool contIn = false, contOut = false, tailExtends = false;
        SysVec<uint8_t> tailVerbs;
        SysVec<float> tailPts;
        std::vector<double> tailWide;  // see Ctx::wide
        MaskClipCopies maskClips;  // the clips above a soft mask it leaves on the stack
        void add(const ParallelLexer::Chunk* ch, uint32_t gi, uint32_t n = 1) {
            if (pieces.empty()) keep = ch->start;
            if (!pieces.empty() && pieces.back().ch == ch && pieces.back().g1 == gi) pieces.back().g1 = gi + n;
            else pieces.push_back({ch, gi, gi + n});
            ops += n;
        }
    };
    struct SegPool {
        std::mutex mu;
        std::condition_variable work, finished, placed;
        std::deque<Segment*> queue;
        bool stop = false;
        bool stuck = false;  // the oldest segment is to be run by the page's thread (see placer)
        std::exception_ptr error;  // what stopped the placer, thrown again on the page's thread
        std::vector<std::thread> threads;
        ~SegPool() {
            {
                std::lock_guard<std::mutex> lk(mu);
                stop = true;
            }
            work.notify_all();
            finished.notify_all();
            for (std::thread& t : threads) t.join();
        }
    };
    std::unique_ptr<Segment> seg_;               // being scanned
    std::deque<std::unique_ptr<Segment>> segs_;  // given to the threads, in order (under SegPool::mu)
    // What placed segments add to the page's counts and flags, which the scan also sets: added when every
    // segment is in place.
    struct Placed {
        Stats st;
        uint32_t problems = 0, dropped = 0;
        bool overprint = false, cmykBlend = false, rgbBlend = false;
        uint64_t inkMarks = 0, inkLeaves = 0;
        uint64_t text = 0, strokes = 0;  // see textShown_
    } placed_;
    // The path left unfinished by the segments in place (see takeCarry): changed by the placer, or by this
    // thread when it runs a segment the placer left to it or no segment waits.
    SysVec<uint8_t> carryVerbs_;
    SysVec<float> carryPts_;
    std::vector<double> carryWide_;
    uint64_t placedSeq_ = 0;  // segments in place (under SegPool::mu)
    uint64_t segSeq_ = 0;     // segments given out
    Interp* parent_ = nullptr;  // Worker: the page's interpreter
    Segment* curSeg_ = nullptr; // Worker: its segment
    // Scan: the last path construction operator and the last moveto or re since the segment began, read when
    // a segment is cut for the current point and subpath start the next one begins with.
    const ParallelLexer::Chunk* lastPathCh_ = nullptr;
    const ParallelLexer::Group* lastPathG_ = nullptr;
    const ParallelLexer::Chunk* lastMoveCh_ = nullptr;
    const ParallelLexer::Group* lastMoveG_ = nullptr;
    // The page DL's compaction grid, read while no segment waits to be placed (see closeSegment).
    bool gridOk_ = false;
    float gridQ_ = 0;
    int32_t gridOx_ = 0, gridOy_ = 0;
    SegPool* pool_ = nullptr;
    bool parInterp_ = false;  // segments may be cut
    uint32_t segOps_ = 32768;  // operators per segment
    uint32_t serialRun_ = 0;   // operators run here since the last segment
    // Contents that need this thread every few hundred operators (optional content, pattern colours) would wait
    // for a tiny segment each time: after one that ends early the next takes twice the operators to begin.
    uint32_t serialWait_ = 1;
    uint32_t parDl_ = 0;       // the list the contents read on several threads draw in: the page's or a form's
    float parFrame_[3] = {};   // its frame (fcx, fcy, fs)
    bool ofForm_ = false;      // Worker: its list is a piece of a form's
    MaskClipCopies maskClips_;  // left by the segments in place, until the page's thread takes them
    int aborts_ = 0;           // segments in a row that had to be run here
    size_t maxSegs_ = 4;

    bool canCut(const Ctx& c) const {
        return !c.inText && c.verbs.empty() && !c.scanPath && !c.clipPending && nops_ == 0 && arr_.empty();
    }
    // Scan: a segment may also be cut inside a path that has gone on for a segment's worth of operators,
    // outside text objects and with no clip pending; the next segment builds the rest of the path and gets
    // its beginning from the carry when it paints it (after every segment before it is in place, so shorter
    // paths wait for a clean cut instead).
    uint64_t pathOps_ = 0;  // Scan: operators since the path being built began
    bool canCutPath(const Ctx& c) const {
        return pathOps_ >= segOps_ && !c.inText && c.verbs.empty() && c.scanPath && !c.clipPending && nops_ == 0 &&
               arr_.empty();
    }
    // Scan, at a cut: the current point and subpath start, as the operators since the segment began left them
    // (the scan follows them only here, from their operands).
    void resolvePoints(Ctx& c) {
        if (lastMoveG_) {
            loadOperands(*lastMoveCh_, *lastMoveG_);
            c.sx = num(0);
            c.sy = num(1);
        }
        if (lastPathG_) {
            loadOperands(*lastPathCh_, *lastPathG_);
            switch (lastPathG_->op) {
                case K("l"): c.cx = num(0); c.cy = num(1); break;
                case K("c"): c.cx = num(4); c.cy = num(5); break;
                case K("v"): case K("y"): c.cx = num(2); c.cy = num(3); break;
                default: c.cx = c.sx; c.cy = c.sy; break;  // m, re, h
            }
        }
        nops_ = 0;
        arr_.clear();
        lastPathG_ = lastMoveG_ = nullptr;
    }
    void noteFont(FontInfo* f) {
        if (seg_ && f && std::find(seg_->used.begin(), seg_->used.end(), f) == seg_->used.end()) seg_->used.push_back(f);
    }
    void openSegment(const Ctx& c) {
        lastPathG_ = lastMoveG_ = nullptr;
        if (!c.scanPath) pathOps_ = 0;
        seg_ = std::make_unique<Segment>();
        seg_->start = c;
        seg_->compat = compat_;
        noteFont(c.gs.font);
        for (const GState& s : c.stack) noteFont(s.font);
    }
    void closeSegment() {
        std::unique_ptr<Segment> s = std::move(seg_);
        if (!s || s->pieces.empty()) return;
        for (FontInfo* f : s->used) {
            s->copies.push_back(std::make_unique<FontInfo>(*f));
            s->fonts[f->dict] = s->copies.back().get();
            s->byInfo[f] = s->copies.back().get();
        }
        Segment* sp = s.get();
        s->seq = segSeq_++;
        ++out_.st.contentSegs;
        {
            std::lock_guard<std::mutex> lk(pool_->mu);
            if (opt_.compact) {
                // The placer changes the page DL's compaction state: its grid is read when the placer is idle
                // (no segment waiting). The grid does not change once made; when compaction is given up later,
                // a piece encoded with it is not used and its raw paths are placed instead.
                if (segs_.empty()) gridOk_ = parDl_ == 0 && compactGrid(out_.dls[0], gridQ_, gridOx_, gridOy_);
                if (gridOk_) {
                    s->cq = gridQ_;
                    s->cox = gridOx_;
                    s->coy = gridOy_;
                } else {
                    s->cq = 0;
                }
            }
            segs_.push_back(std::move(s));
            pool_->queue.push_back(sp);
        }
        pool_->work.notify_one();
        waitPlaced(maxSegs_);
    }
    // Waits until at most 'limit' segments are not in place, running here those the placer leaves to this
    // thread.
    void waitPlaced(size_t limit) {
        std::unique_lock<std::mutex> lk(pool_->mu);
        for (;;) {
            if (pool_->error) std::rethrow_exception(pool_->error);
            if (pool_->stuck) {
                std::unique_ptr<Segment> s = std::move(segs_.front());
                segs_.pop_front();
                lk.unlock();
                if (!cancelled_) rerun(*s);
                s.reset();
                lk.lock();
                pool_->stuck = false;
                ++placedSeq_;
                pool_->finished.notify_all();
                pool_->placed.notify_all();
                continue;
            }
            if (segs_.size() <= limit) return;
            pool_->placed.wait(lk);
        }
    }
    // Every segment in place, and the counts and flags they carry added to the page's.
    void joinAll() {
        if (!pool_) return;  // nothing given out
        waitPlaced(0);
        Stats& a = out_.st;
        const Stats& b = placed_.st;
        a.paths += b.paths; a.segments += b.segments; a.curves += b.curves; a.clips += b.clips;
        a.glyphs += b.glyphs; a.ops += b.ops; a.qOps += b.qOps; a.tinyShapes += b.tinyShapes;
        a.fillRuns += b.fillRuns;
        out_.problems |= placed_.problems;
        out_.dropped |= placed_.dropped;
        out_.overprint |= placed_.overprint;
        out_.cmykBlend |= placed_.cmykBlend;
        out_.rgbBlend |= placed_.rgbBlend;
        out_.inkMarks |= placed_.inkMarks;
        out_.inkLeaves |= placed_.inkLeaves;
        textShown_ += placed_.text;
        strokes_ += placed_.strokes;
        placed_ = Placed{};
    }
    uint64_t keepFrom(uint64_t at) {
        if (pool_) {
            std::lock_guard<std::mutex> lk(pool_->mu);
            if (!segs_.empty()) at = std::min(at, segs_.front()->keep);
        }
        if (seg_) at = std::min(at, seg_->keep);
        return at;
    }

    // The placer's thread: puts each segment in place, in order, as soon as its thread has run it. While the
    // page's thread scans, the placer alone changes the page's display list, tables and text; the page's
    // thread changes them only when no segment waits (joinAll). A segment to be run on the page's thread
    // (see placeable) stops the placer until that thread has run it.
    void placer(SegPool& pool) {
        std::unique_lock<std::mutex> lk(pool.mu);
        for (;;) {
            pool.finished.wait(lk, [&] { return pool.stop || (!segs_.empty() && segs_.front()->done && !pool.stuck); });
            if (segs_.empty() || !segs_.front()->done || pool.stuck) return;  // stopped
            Segment& s = *segs_.front();
            if (!placeable(s)) {
                pool.stuck = true;
                pool.placed.notify_all();
                continue;
            }
            lk.unlock();
            try {
                place(s);
                carryOn(s.contOut, s.tailExtends, s.tailVerbs, s.tailPts, s.tailWide);
                maskClips_.append(s.maskClips);
            } catch (...) {  // out of memory, mostly: the page's thread throws it, and the placer stops
                lk.lock();
                pool.error = std::current_exception();
                pool.stuck = true;
                pool.placed.notify_all();
                return;
            }
            lk.lock();
            ++placedSeq_;
            aborts_ = 0;
            std::unique_ptr<Segment> gone = std::move(segs_.front());
            segs_.pop_front();
            pool.placed.notify_all();
            lk.unlock();
            gone.reset();
            lk.lock();
        }
    }

    void segmentWorker(SegPool& pool) {
        for (;;) {
            Segment* s;
            {
                std::unique_lock<std::mutex> lk(pool.mu);
                pool.work.wait(lk, [&] { return pool.stop || !pool.queue.empty(); });
                if (pool.queue.empty()) return;
                s = pool.queue.front();
                pool.queue.pop_front();
            }
            try {
                runSegment(*s);
            } catch (...) {  // out of memory, mostly: the page's thread runs the segment instead
                s->aborted = true;
            }
            {
                std::lock_guard<std::mutex> lk(pool.mu);
                s->done = true;
            }
            pool.finished.notify_all();
        }
    }
    // On a segment's thread: runs it from its state into its own display list, with copies of its fonts.
    void runSegment(Segment& s) {
        InterpOptions o = opt_;
        o.compact = false;
        o.progress = nullptr;
        if (opt_.text) {
            s.text = std::make_unique<TextSink>();
            for (auto& f : s.copies) f->textFont = -1;  // added to the segment's text: see place
        }
        o.text = s.text.get();
        o.color = color_;
        s.frag.dls.emplace_back();
        s.frag.dls[0].fcx = parFrame_[0];
        s.frag.dls[0].fcy = parFrame_[1];
        s.frag.dls[0].fs = parFrame_[2];
        Interp w(doc_, s.frag, o);
        w.stackTop_ = interpStackHere();  // this thread's own stack
        w.mode_ = Mode::Worker;
        w.parent_ = this;
        w.ofForm_ = parDl_ != 0;
        w.curSeg_ = &s;
        w.segFonts_ = &s.fonts;
        w.compat_ = s.compat;
        w.cmykSpace_ = cmykSpace_;
        memcpy(w.pageFrame_, pageFrame_, sizeof pageFrame_);
        Ctx c = s.start;
        c.dl = 0;  // its own
        const auto mine = [&s](FontInfo* f) -> FontInfo* {
            auto it = s.byInfo.find(f);
            return it == s.byInfo.end() ? nullptr : it->second;
        };
        c.gs.font = mine(c.gs.font);
        for (GState& g : c.stack) g.font = mine(g.font);
        const bool runs = opt_.fastPaths & kFastDotCloud, fills = opt_.fastPaths & kFastScanRuns;
        for (const Segment::Piece& pc : s.pieces)
            for (uint32_t i = pc.g0; i < pc.g1 && !w.abort_ && !w.cancelled_;) {
                if (const uint32_t n = runs ? fastpath::ShapeRun::draw(w, c, *pc.ch, i, pc.g1) : 0) {
                    i += n;
                    continue;
                }
                if (const uint32_t n = fills ? fastpath::FillRun::draw(w, c, *pc.ch, i, pc.g1) : 0) {
                    i += n;
                    continue;
                }
                w.replay(c, *pc.ch, pc.ch->groups[i++]);
            }
        s.aborted = w.abort_ || w.cancelled_;
        s.textShown = w.textShown_;
        s.strokes = w.strokes_;
        for (const Cmd& cmd : s.frag.dls[0].cmds)  // runs of shapes are not counted one by one
            if ((cmd.op == Op::Path || cmd.op == Op::Glyphs) && (cmd.flags & kStroke)) {
                ++s.strokes;
                break;
            }
        if (!s.aborted) {
            s.contOut = !c.verbs.empty() || c.contPath;
            s.tailExtends = c.contPath;
            s.tailVerbs = std::move(c.verbs);
            s.tailPts = std::move(c.pts);
            s.tailWide = std::move(c.wide);
        }
        if (!s.aborted && c.gs.smaskDepth > 0) s.maskClips.keep(s.frag.dls[0], c.gs.smaskDepth, c.gs.clipDepth);
        if (!s.aborted && s.cq > 0) s.compacted = compactPiece(s.frag.dls[0], s.cq, s.cox, s.coy, s.piece,
                                                               (opt_.fastPaths & kFastShortPaths) != 0);
    }

    // Puts a segment's display list after the page's so far: its paths, glyphs and clips, with its paints,
    // dashes and matrices found in the page's tables. A segment its thread could not run, or that drew more
    // than paths, glyphs and clips, is not placeable: the page's thread runs it (rerun).
    static bool placeable(const Segment& s) {
        const PageDL& f = s.frag;
        bool ok = !s.aborted && f.dls.size() == 1 && f.shadings.empty() && f.fonts.empty() && f.groups.empty() &&
                  f.softMasks.empty() && f.ocgNames.empty() && f.images.empty();
        if (ok)
            for (const Cmd& cmd : f.dls[0].cmds)
                if (cmd.op != Op::Path && cmd.op != Op::ClipPush && cmd.op != Op::ClipPop && cmd.op != Op::Glyphs) ok = false;
        return ok;
    }
    static bool paints(uint32_t k) {
        switch (k) {
            case K("S"): case K("s"): case K("f"): case K("F"): case K("f*"): case K("B"): case K("B*"):
            case K("b"): case K("b*"): case K("n"):
                return true;
            default:
                return false;
        }
    }
    // Worker, about to paint a path begun in earlier segments: waits until they are all in place and puts the
    // path they left (the carry) before what this segment built of it.
    void takeCarry(Ctx& c) {
        Interp& p = *parent_;
        {
            std::unique_lock<std::mutex> lk(p.pool_->mu);
            p.pool_->placed.wait(lk, [&] { return p.placedSeq_ >= curSeg_->seq || p.pool_->stop; });
        }
        // The carry stays as it is until this segment is in place.
        SysVec<uint8_t> v(p.carryVerbs_.begin(), p.carryVerbs_.end());
        SysVec<float> q(p.carryPts_.begin(), p.carryPts_.end());
        v.insert(v.end(), c.verbs.begin(), c.verbs.end());
        std::vector<double> wide = p.carryWide_;
        addWide(wide, q, c.wide, c.pts);
        q.insert(q.end(), c.pts.begin(), c.pts.end());
        c.verbs.swap(v);
        c.pts.swap(q);
        c.wide.swap(wide);
        c.contPath = false;
    }
    // Puts the wide points of a path's next part ('w', of the points 'q') after those so far ('wide', of 'pts').
    static void addWide(std::vector<double>& wide, const SysVec<float>& pts, const std::vector<double>& w, const SysVec<float>& q) {
        if (wide.empty() && w.empty()) return;
        if (wide.empty()) wide.assign(pts.begin(), pts.end());
        if (w.empty()) wide.insert(wide.end(), q.begin(), q.end());
        else wide.insert(wide.end(), w.begin(), w.end());
    }
    // The carry after a segment in place that ends inside a path ('out'), built as far as 'v' and 'q', which
    // continue the carry when 'extends'.
    void carryOn(bool out, bool extends, const SysVec<uint8_t>& v, const SysVec<float>& q,
                 const std::vector<double>& wide) {
        if (!out || !extends) {
            carryVerbs_.clear();
            carryPts_.clear();
            carryWide_.clear();
        }
        if (out) {
            carryVerbs_.insert(carryVerbs_.end(), v.begin(), v.end());
            addWide(carryWide_, carryPts_, wide, q);
            carryPts_.insert(carryPts_.end(), q.begin(), q.end());
        }
    }
    // On the placer's thread, a placeable segment.
    void place(Segment& s) {
        PageDL& f = s.frag;
        DL& fd = f.dls[0];
        DL& d = out_.dls[parDl_];
        const uint32_t cmd0 = uint32_t(d.cmds.size()), v0 = uint32_t(d.verbs.size()), p0 = uint32_t(d.pts.size() / 2),
                       g0 = uint32_t(d.glyphs.size()), q0 = uint32_t(d.glyphPos.size());
        // The segment's paints follow the page's (a paint used by two segments is listed twice).
        const uint32_t paint0 = uint32_t(out_.paints.size());
        std::vector<uint16_t> dm(f.dashes.size());
        for (size_t i = 0; i < f.dashes.size(); ++i) {
            const DashPattern& dp = f.dashes[i];
            std::vector<float> key;
            key.reserve(dp.len.size() + 1);
            key.push_back(dp.phase);
            key.insert(key.end(), dp.len.begin(), dp.len.end());
            dm[i] = internDash(std::move(key));
        }
        std::vector<uint16_t> pm(f.pens.size());
        for (size_t i = 0; i < f.pens.size(); ++i) pm[i] = internPen(f.pens[i]);
        for (Paint p : f.paints) {
            if (p.dash) p.dash = p.dash <= dm.size() ? dm[p.dash - 1] : 0;
            if (p.pen) p.pen = p.pen <= pm.size() ? pm[p.pen - 1] : 0;
            out_.paints.push_back(p);
        }

        if (parDl_ != 0) {  // what a form covers, as setBox keeps it
            for (int k = 0; k < 2; ++k) {
                d.ext[k] = std::min(d.ext[k], fd.ext[k]);
                d.ext[k + 2] = std::max(d.ext[k + 2], fd.ext[k + 2]);
            }
        }
        d.glyphs.insert(d.glyphs.end(), fd.glyphs.begin(), fd.glyphs.end());
        d.glyphPos.insert(d.glyphPos.end(), fd.glyphPos.begin(), fd.glyphPos.end());
        // Paints and glyphs as the page's; path geometry (raw only) after the page's raw paths.
        const auto remap = [&](Cmd& cmd, bool raw) {
            switch (cmd.op) {
                case Op::Path:
                case Op::ClipPush:
                    if (cmd.op == Op::Path) cmd.paint += paint0;
                    if (raw) {
                        cmd.a += v0;
                        cmd.c += p0;
                    }
                    break;
                case Op::Glyphs: {  // a run starts with the index of its matrix
                    cmd.paint += paint0;
                    uint32_t mi;
                    memcpy(&mi, &fd.glyphPos[cmd.c], sizeof mi);
                    const uint32_t gm = matIndex(parDl_, fd.mats[mi]);
                    memcpy(&d.glyphPos[q0 + cmd.c], &gm, sizeof gm);
                    cmd.a += g0;
                    cmd.c += q0;
                    break;
                }
                default: break;
            }
        };
        bool encoded = false;
        if (s.compacted) {
            for (Cmd& cmd : s.piece.cmds) remap(cmd, false);
            encoded = appendPiece(d, s.piece);
        }
        if (!encoded) {
            d.verbs.insert(d.verbs.end(), fd.verbs.begin(), fd.verbs.end());
            d.pts.insert(d.pts.end(), fd.pts.begin(), fd.pts.end());
            for (Cmd cmd : fd.cmds) {
                remap(cmd, true);
                d.cmds.push_back(cmd);
            }
        }
        if (opt_.text && s.text) {
            opt_.text->appendPiece(parDl_, std::move(s.text), [&s](const void* k) -> const void* {
                for (const auto& [mine, copy] : s.byInfo)
                    if (copy == k) return mine;
                return k;
            });
        }
        auto& r = out_.mcidRuns;
        for (auto [at, id] : f.mcidRuns) {
            at += cmd0;
            if (!r.empty() && r.back().first == at) r.back().second = id;
            else if (r.size() < (1u << 24)) r.emplace_back(at, id);
        }
        Stats& a = placed_.st;
        const Stats& b = f.st;
        a.paths += b.paths; a.segments += b.segments; a.curves += b.curves; a.clips += b.clips;
        a.glyphs += b.glyphs; a.ops += b.ops; a.qOps += b.qOps; a.tinyShapes += b.tinyShapes;
        a.fillRuns += b.fillRuns;
        placed_.text += s.textShown;
        placed_.strokes += s.strokes;
        placed_.problems |= f.problems;
        placed_.dropped |= f.dropped;
        placed_.overprint |= f.overprint;
        placed_.cmykBlend |= f.cmykBlend;
        placed_.rgbBlend |= f.rgbBlend;
        placed_.inkMarks |= f.inkMarks;
        placed_.inkLeaves |= f.inkLeaves;
        if (!encoded && opt_.compact && parDl_ == 0 && d.pts.size() >= opt_.compactBatchPts) compactPartial(d);
    }
    // A segment run here after all, from the state it starts in (the page's fonts and tables).
    // With 'into', the segment is the open one and the state it leaves is wanted (in the middle of a path or
    // a text object, where the scan does not follow it).
    void rerun(Segment& s, Ctx* into = nullptr) {
        if (!into && ++aborts_ >= 4) parInterp_ = false;  // its contents keep needing this thread: stop cutting
        const Mode m = mode_;
        const int compat = compat_;
        const bool in = inContents_;
        mode_ = Mode::Normal;
        compat_ = s.compat;
        inContents_ = false;  // progress is reported by the scan
        Ctx c = s.start;
        const uint32_t gen0 = clipGen_;
        if (into) out_.st.maskClips += maskClips_.take(c.clipCopies, clipGen_);
        if (s.contIn) {  // every segment before is in place: the carry is the path so far
            c.verbs.assign(carryVerbs_.begin(), carryVerbs_.end());
            c.pts.assign(carryPts_.begin(), carryPts_.end());
            c.wide = carryWide_;
            c.contPath = false;
        }
        for (const Segment::Piece& pc : s.pieces)
            for (uint32_t i = pc.g0; i < pc.g1 && !cancelled_; ++i) replay(c, *pc.ch, pc.ch->groups[i]);
        if (!into) {
            carryOn(!c.verbs.empty(), false, c.verbs, c.pts, c.wide);
            if (c.gs.smaskDepth > 0)  // the clips it leaves, for the state the scan follows
                for (int d = c.gs.smaskDepth; d < c.gs.clipDepth && size_t(d) < c.clipCopies.size(); ++d)
                    if (c.clipCopies[size_t(d)].gen > gen0) maskClips_.add(d, c.clipCopies[size_t(d)]);
        }
        mode_ = m;
        if (!into) compat_ = compat;
        inContents_ = in;
        if (into) *into = std::move(c);
    }
    // Every segment in place, and c the state the contents so far leave: from here on this thread interprets.
    void settleSegments(Ctx& c) {
        if (seg_ && !canCut(c)) {
            joinAll();
            std::unique_ptr<Segment> s = std::move(seg_);
            if (!cancelled_) rerun(*s, &c);
        } else {
            if (seg_) resolvePoints(c);  // this thread goes on from the scan's state
            closeSegment();
        }
        joinAll();
        out_.st.maskClips += maskClips_.take(c.clipCopies, clipGen_);
        carryVerbs_ = {};
        carryPts_ = {};
        carryWide_ = {};
        serialRun_ = 0;
    }

    // ---- what the scan of runs (fastpath::ScanRun) asks about the state
    // No default colour space stands for a device one.
    bool scanDevice(const Ctx& c) {
        if (c.res != scanRes_ || scanDevice_ < 0) {
            scanRes_ = c.res;
            scanDevice_ = deviceDefault(c, &g_gray) == &g_gray && deviceDefault(c, &g_rgb) == &g_rgb &&
                          deviceDefault(c, &g_cmyk) == &g_cmyk;
        }
        return scanDevice_ > 0;
    }
    const Dict* scanRes_ = nullptr;
    int scanDevice_ = -1;
    static int scanFillComps(const Ctx& c) {  // 0: not a device space
        return c.gs.fillCS == &g_rgb ? 3 : c.gs.fillCS == &g_gray ? 1 : c.gs.fillCS == &g_cmyk ? 4 : 0;
    }
    static bool scanText(const Ctx& c) { return !(c.gs.font && c.gs.font->t3) && !(c.gs.tr & 4); }
    bool scanSameFont(const Ctx& c, const uint8_t* name, size_t n) const {
        return c.gs.font && c.gs.font == lastFont_ && c.res == lastFontRes_ && lastFontName_.size() == n &&
               memcmp(lastFontName_.data(), name, n) == 0;
    }
    // Scans a run of groups from i on into the open segment, short of filling it; returns how many.
    uint32_t stepRun(Ctx& c, const ParallelLexer::Chunk& ch, size_t i) {
        if (!seg_ || seg_->ops + 1 >= segOps_) return 0;
        mode_ = Mode::Scan;
        const uint32_t n = fastpath::ScanRun::scan(*this, c, ch, i, std::min(segOps_ - 1 - seg_->ops, 4096u));
        mode_ = Mode::Normal;
        if (n == 0) return 0;
        seg_->add(&ch, uint32_t(i), n);
        cancelTick_ += n;
        if ((seen_ += n) > g_maxPageOps) spend();
        if (poll(ch.endOf(ch.groups[i + n - 1]))) cancelled_ = true;
        return n;
    }

    // In the parallel reading: textKnocksAhead on the contents from 'at' (just after a BT), read as far as needed.
    ParallelLexer* parLex_ = nullptr;
    uint64_t knockAt_ = ~uint64_t(0);  // the last position asked about, and the answer
    bool knockWas_ = false;
    std::vector<uint8_t> knockBuf_;
    bool knocksAheadAt(const Ctx& c, const ParallelLexer::Chunk& ch, uint64_t at) {
        if (at == knockAt_) return knockWas_;
        knockAt_ = at;
        if (at >= ch.start && at <= ch.start + ch.data.size()) {  // in the chunk's bytes, mostly: read there
            const uint8_t* p = ch.data.data() + (at - ch.start);
            const int r = textKnocksAhead(c, p, ch.data.data() + ch.data.size(), true);
            if (r >= 0) return knockWas_ = r > 0;
        }
        std::vector<uint8_t>& b = knockBuf_;
        for (size_t want = size_t(64) * 1024;; want = std::min(want * 2, kKnockAhead + 1)) {
            b.clear();
            parLex_->copy(at, want, b);
            const uint8_t* p = b.data();
            const int r = textKnocksAhead(c, p, p + b.size(), parLex_->more(at + b.size()));
            if (r >= 0 || want > kKnockAhead) return knockWas_ = r > 0;
        }
    }
    // Whether the text object of a BT ending at 'at' has its group start at its first glyph: it is run by the page's
    // thread then, not scanned into a segment.
    bool knockBTAt(const Ctx& c, const ParallelLexer::Chunk& ch, const ParallelLexer::Group& g) {
        return parLex_ && c.gs.tk && knockoutDepth_ == 0 && transparentGsIn(c.res) && knocksAheadAt(c, ch, ch.endOf(g));
    }

    // One group of the contents, in order: scanned into the open segment, or run here.
    void step(Ctx& c, const ParallelLexer::Chunk& ch, size_t i) {
        const ParallelLexer::Group& g = ch.groups[i];
        // A text object whose group starts at its first glyph (see textKnocksAhead) is run here: the segments'
        // threads do not look ahead.
        bool knockBT = false;
        if (g.op == K("BT") && !g_lexOnly) knockBT = knockBTAt(c, ch, g);
        if (seg_ && !knockBT) {
            mode_ = Mode::Scan;
            const bool scanned = scanGroup(c, ch, g);
            mode_ = Mode::Normal;
            if (scanned) {
                pathOps_ = c.scanPath ? pathOps_ + 1 : 0;
                seg_->add(&ch, uint32_t(i));
                if ((++cancelTick_ & 1023) == 0 && poll(ch.endOf(g))) cancelled_ = true;
                if (seg_->ops >= segOps_) {
                    serialWait_ = 1;
                    const bool clean = canCut(c);
                    if (clean || canCutPath(c)) {
                        resolvePoints(c);
                        closeSegment();
                        if (parInterp_ || !clean) {
                            openSegment(c);
                            if (!clean) {
                                seg_->contIn = true;
                                seg_->start.contPath = true;
                            }
                        }
                        // No more cuts (see rerun): this thread draws from here on, after every segment given out.
                        if (!parInterp_) settleSegments(c);
                    }
                }
                return;
            }
        }
        if (seg_) {
            if (seg_->ops < segOps_ / 8) serialWait_ = std::min(serialWait_ * 2, 32u);
            settleSegments(c);
        }
        if (g.op == K("BT")) c.knockAhead = knockBT;
        replay(c, ch, g);
        if (parInterp_ && ++serialRun_ >= std::max(1u, segOps_ / 32) * serialWait_ && canCut(c) && !cancelled_) {
            serialRun_ = 0;
            openSegment(c);
        }
    }

    // Whether a form's contents, drawn into a list of their own, are read on several threads: of a page's size
    // (ParallelLexer::wanted), outside any other contents read so, and with nothing around that the segments'
    // threads do not know of (a knockout group, a soft mask to begin with, a pattern's colour).
    bool formParallel(const Stream* s, uint32_t dl, const GState& g0, bool uncolored) const {
        return (opt_.fastPaths & kFastFormThreads) && dl != 0 && mode_ == Mode::Normal && !pool_ && !parLex_ && !uncolored && plane_ < 0 &&
               !g_lexOnly && knockoutDepth_ == 0 && !knockCtx_ && !formMask_ && !glyphRun_ && !coverRun_ && g0.clipDepth == 0 &&
               g0.smaskDepth == 0 && out_.dls[dl].cmds.empty() && ParallelLexer::wanted(s->len, g_parLexMode);
    }

    // mid: contents under ParallelLexer::kLarge, cut smaller. The page's contents, or those of a form (dl not 0).
    // 'clipped': the form's box is pushed as its first clip.
    void runParallel(std::vector<const Stream*> streams, bool mid, const Dict* res, const GState& g0, uint32_t dl = 0, int depth = 0,
                     bool clipped = false) {
        const OperandScope scope(*this);
        parDl_ = dl;
        {
            const DL& d = out_.dls[dl];
            parFrame_[0] = d.fcx;
            parFrame_[1] = d.fcy;
            parFrame_[2] = d.fs;
        }
        lastPathCh_ = lastMoveCh_ = nullptr;
        lastPathG_ = lastMoveG_ = nullptr;
        pathOps_ = 0;
        serialRun_ = 0;
        serialWait_ = 1;
        aborts_ = 0;
        const size_t chunk = g_parLexChunk ? g_parLexChunk : mid ? ParallelLexer::kMidChunk : 0;
        ParallelLexer pl(doc_, std::move(streams), chunk, opt_.progress && dl == 0 ? &contentProgress_ : nullptr,
                         (opt_.fastPaths & kFastNumbers) != 0, (opt_.fastPaths & kFastFlateBytes) != 0);
        ParWindow win(pl);
        parLex_ = &pl;
        Ctx c;
        c.uncolored = false;
        c.dl = dl;
        c.res = res;
        c.gs = g0;
        c.gs.clipDepth += clipped;
        c.baseCtm = g0.ctm;
        c.ocg = g0.ocgBase;
        c.depth = depth;
        nops_ = 0;
        arr_.clear();
        // Segments interpreted on other threads (see Mode); not for a separation plane, whose inks the page's
        // interpreter keeps.
        SegPool pool;
        parInterp_ = !serial_ && g_parInterpMode != 2 && plane_ < 0 && !g_lexOnly;
        if (parInterp_) {
            pool_ = &pool;
            segOps_ = mid ? 16384 : 32768;
            if (g_parInterpOps) segOps_ = g_parInterpOps;
            const unsigned hw = unsigned(ThreadLimit::threads(1024));
            const unsigned n = g_parInterpMode == 1 ? std::max(2u, std::min(4u, hw / 2)) : std::min(4u, hw / 2);
            maxSegs_ = size_t(n) * 4 + 2;
            for (unsigned k = 0; k < n; ++k) pool.threads.emplace_back([this, &pool] { segmentWorker(pool); });
            if (n > 0) pool.threads.emplace_back([this, &pool] { placer(pool); });
            parInterp_ = n > 0;
            parUsed_ = parUsed_ || parInterp_;
        }
        const bool scanRuns = opt_.fastPaths & kFastScanRuns;
        uint64_t cur = 0;
        bool trailing = false;
        while (!cancelled_) {
            pl.release(keepFrom(cur));
            ParallelLexer::Chunk* ch = pl.chunkAt(cur);
            if (!ch) break;
            const long gi = ParallelLexer::resumeAt(*ch, cur);
            if (gi >= 0) {
                const uint64_t chEnd = ch->start + ch->mainLen;
                ParallelLexer::Chunk* nx = nullptr;
                bool looked = false, moved = false;
                size_t i = size_t(gi);
                for (; i < ch->groups.size() && !cancelled_; ++i) {
                    if (const uint32_t n = scanRuns ? stepRun(c, *ch, i) : 0) {
                        i += n - 1;  // all of them end inside the chunk's own part
                        cur = ch->endOf(ch->groups[i]);
                        continue;
                    }
                    step(c, *ch, i);
                    cur = ch->endOf(ch->groups[i]);
                    if (cur >= chEnd && !ch->last) {  // into the next chunk: go on with its reading where it agrees
                        if (!looked) {
                            nx = pl.after(ch);
                            looked = true;
                        }
                        if (nx && ParallelLexer::resumeAt(*nx, cur) >= 0) {
                            moved = true;
                            break;
                        }
                    }
                }
                if (moved || cancelled_) continue;
                if (ch->last && ch->complete) {
                    trailing = ch->trailing;
                    break;
                }
            }
            // The interpreter reads from cur itself, after every segment before.
            settleSegments(c);
            const uint8_t* p = nullptr;
            const uint8_t* end = nullptr;
            if (!win.start(cur, p, end)) break;
            parSynced_ = false;
            if (win.partial()) lex<true>(c, p, end, &win);
            else lex<false>(c, p, end, &win);
            if (!parSynced_) break;  // the end of the contents
            cur = parAt_;
        }
        if (pool_) {
            settleSegments(c);
            pool_ = nullptr;
        }
        parInterp_ = false;
        if ((nops_ > 0 || !arr_.empty() || trailing) && !cancelled_) problem(kProblemSyntax);
        nops_ = 0;
        arr_.clear();
        if (knockCtx_ == &c) endTextGroup(c);
        pl.finish();
        parLex_ = nullptr;
        parDl_ = 0;
        knockAt_ = ~uint64_t(0);
        out_.st.decodeMs += pl.ms;
        out_.st.contentBytes += pl.bytes;
        if (pl.cut) out_.dropped |= kDropContentSize;
        if (pl.missing) problem(kProblemMissingContent);
        if (pl.damaged) problem(kProblemStreamData);
        while (!c.stack.empty()) {
            int d = c.stack.back().clipDepth;
            popClips(c, d);
            c.gs = c.stack.back();
            c.stack.pop_back();
        }
        popClips(c, 0);
    }

    // One group read by a worker: its operands as the lexer would have read them, then its operator.
    void replay(Ctx& c, const ParallelLexer::Chunk& ch, const ParallelLexer::Group& g) {
        loadOperands(ch, g);
        if (g.syntax) problem(kProblemSyntax);
        if (g.op) {
            if (!g_lexOnly) exec(c, g.op);
            if ((++cancelTick_ & 1023) == 0 && poll(ch.endOf(g))) cancelled_ = true;
        } else {
            using PL = ParallelLexer;
            const PL::Tok t = ch.toks[g.t0 + g.tn];
            longToken(std::string_view(reinterpret_cast<const char*>(ch.data.data() + PL::offOf(t)), PL::lenOf(t)));
        }
        nops_ = 0;
        arr_.clear();
    }

    void loadOperands(const ParallelLexer::Chunk& ch, const ParallelLexer::Group& g) {
        using PL = ParallelLexer;
        const uint8_t* base = ch.data.data();
        auto view = [base](PL::Tok t) {
            return std::string_view(reinterpret_cast<const char*>(base + PL::offOf(t)), PL::lenOf(t));
        };
        auto name = [&](PL::Tok t) {
            const uint8_t* s = base + PL::offOf(t);
            return keptName(s, s + PL::lenOf(t), &tmp_);
        };
        arr_.clear();
        for (uint32_t i = 0; i < g.tn; ++i) {
            const PL::Tok t = ch.toks[g.t0 + i];
            Operand& o = ops_[i];
            o.k = ch.kinds[g.t0 + i];
            o.s = {};
            switch (o.k) {
                case 0:
                    o.n = t.n;
                    break;
                case 4: {
                    const uint32_t e0 = PL::offOf(t), en = PL::lenOf(t);
                    o.a0 = uint32_t(arr_.size());
                    o.an = en;
                    for (uint32_t e = e0; e < e0 + en; ++e) {
                        Operand eo{};
                        eo.k = ch.elemKinds[e];
                        if (eo.k == 0) eo.n = ch.elems[e].n;
                        else eo.s = eo.k == 1 ? name(ch.elems[e]) : view(ch.elems[e]);
                        arr_.push_back(eo);
                    }
                    break;
                }
                case 5: {
                    Parser ps{base + PL::offOf(t), base + ch.data.size(), &tmp_};
                    o.obj = ps.parse();
                    break;
                }
                case 1:
                    o.s = name(t);
                    break;
                default:
                    o.s = view(t);
                    break;
            }
        }
        nops_ = g.tn;
    }

    // clipped: a clip was pushed for this content (a form's BBox), one level above g0's.
    // Nested runs (forms, patterns, soft masks) may start while the caller is still reading its
    // operands, e.g. a TJ array whose glyphs are filled with a tiling pattern: keep them intact.
    // A few operands are kept in place (a Do has one); more go to the heap: a nested run is a level of
    // recursion, and every byte of this frame is taken again at each level.
    struct OperandScope {
        Interp& in;
        int n;
        Operand few[4];
        std::vector<Operand> many;
        std::vector<Operand> arr;
        explicit OperandScope(Interp& i) : in(i), n(i.nops_) {
            if (n <= 4) std::copy(i.ops_, i.ops_ + n, few);
            else many.assign(i.ops_, i.ops_ + n);
            arr.swap(i.arr_);
        }
        ~OperandScope() {
            if (n <= 4) std::copy(few, few + n, in.ops_);
            else std::copy(many.begin(), many.end(), in.ops_);
            in.nops_ = n;
            in.arr_.swap(arr);
        }
    };
    void run(const uint8_t* p, size_t n, const Dict* res, uint32_t dl, const GState& g0, int depth, int baseClip = 0,
             bool uncolored = false, ContentChain* chain = nullptr, bool clipped = false) {
        Ctx c;
        c.uncolored = uncolored;
        c.glyph = glyphRun_;
        glyphRun_ = false;
        c.covered = coverRun_;
        coverRun_ = false;
        c.dl = dl;
        c.res = res;
        c.gs = g0;
        c.gs.clipDepth += clipped;
        c.baseCtm = g0.ctm;
        c.ocg = g0.ocgBase;
        c.depth = depth;
        c.baseClip = baseClip;
        if (formMask_) {
            c.gs.smaskCmd = *formMask_;
            formMask_ = nullptr;
            out_.dls[dl].cmds.push_back(c.gs.smaskCmd);
            out_.st.clips++;
            c.gs.smaskGen = ++clipGen_;
            c.gs.smaskDepth = ++c.gs.clipDepth;
        }
        const uint8_t* end = p + n;
        const OperandScope scope(*this);
        nops_ = 0;
        arr_.clear();
        for (;;) {
            if (chain && chain->partial()) lex<true>(c, p, end, chain);
            else lex<false>(c, p, end, chain);
            // Page contents in several streams: the next one, read when this one ends (operands may carry over).
            {
                const uint8_t* np = nullptr;
                size_t nn = 0;
                if (!chain || !chain->next(np, nn, nops_ > 0 || !arr_.empty())) break;
                p = np;
                end = np + nn;
            }
        }
        if ((nops_ > 0 || !arr_.empty()) && !cancelled_) problem(kProblemSyntax);  // operands without an operator
        if (knockCtx_ == &c) endTextGroup(c);
        // unwind
        while (!c.stack.empty()) {
            int d = c.stack.back().clipDepth;
            popClips(c, d);
            c.gs = c.stack.back();
            c.stack.pop_back();
        }
        popClips(c, baseClip);
    }

    // Operators taking a fixed count of numbers: that count, else 0.
    static int numericArity(uint32_t k) {
        switch (k) {
            case K("w"): case K("J"): case K("j"): case K("M"): case K("i"): case K("G"): case K("g"):
            case K("Tc"): case K("Tw"): case K("Tz"): case K("TL"): case K("Ts"): case K("Tr"): return 1;
            case K("m"): case K("l"): case K("Td"): case K("TD"): case K("d0"): return 2;
            case K("RG"): case K("rg"): return 3;
            case K("v"): case K("y"): case K("re"): case K("K"): case K("k"): return 4;
            case K("c"): case K("cm"): case K("Tm"): case K("d1"): return 6;
            default: return 0;
        }
    }
    // An operator short of numbers (or given other objects) is skipped; one given more uses the last n.
    bool takeOperands(int n) {
        if (nops_ < n) return false;
        const int from = nops_ - n;
        for (int i = from; i < nops_; ++i)
            if (ops_[i].k != 0) return false;
        if (from > 0) {
            for (int i = 0; i < n; ++i) ops_[i] = ops_[from + i];
            nops_ = n;
        }
        return true;
    }

    // Inlined into the lexer loops: one call per operator otherwise shows on slower cores.
    LEYENDA_ALWAYS_INLINE void exec(Ctx& c, uint32_t k) {
        if (mode_ != Mode::Worker) {
            if (spent_) return;
            if (++seen_ > g_maxPageOps) {
                spend();
                return;
            }
        }
        if (mode_ != Mode::Normal) {
            if (mode_ == Mode::Worker && !workerRuns(c, k)) {
                abort_ = true;
                return;
            }
            if (mode_ == Mode::Scan) --out_.st.ops;  // counted where the segment is drawn
            if (c.contPath && paints(k)) takeCarry(c);
        }
        out_.st.ops++;
        if (const int n = numericArity(k); n > 0 && !takeOperands(n)) {
            problem(kProblemSyntax);
            nops_ = 0;
            return;
        }
        if (knockCtx_ == &c && !keepsTextGroup(c, k)) endTextGroup(c);
        GState& g = c.gs;
        if (plane_ >= 0 && g.intent != inkIntent_) syncIntent(g);
        if (c.uncolored)
            switch (k) {
                case K("CS"): case K("cs"): case K("SC"): case K("SCN"): case K("sc"): case K("scn"):
                case K("G"): case K("g"): case K("RG"): case K("rg"): case K("K"): case K("k"): return;
                default: break;
            }
        switch (k) {
            // ---- path construction
            case K("m"):
                c.cx = c.sx = num(0);
                c.cy = c.sy = num(1);
                c.verbs.push_back(uint8_t(Verb::Move));
                addPt(c, c.cx, c.cy);
                break;
            case K("l"):
                if (c.verbs.empty() && !c.contPath) {
                    c.verbs.push_back(uint8_t(Verb::Move));
                    addPt(c, num(0), num(1));
                }
                c.cx = num(0);
                c.cy = num(1);
                c.verbs.push_back(uint8_t(Verb::Line));
                addPt(c, c.cx, c.cy);
                break;
            case K("c"):
                c.verbs.push_back(uint8_t(Verb::Cubic));
                addPt(c, num(0), num(1));
                addPt(c, num(2), num(3));
                c.cx = num(4);
                c.cy = num(5);
                addPt(c, c.cx, c.cy);
                break;
            case K("v"):
                c.verbs.push_back(uint8_t(Verb::Cubic));
                addPt(c, c.cx, c.cy);
                addPt(c, num(0), num(1));
                c.cx = num(2);
                c.cy = num(3);
                addPt(c, c.cx, c.cy);
                break;
            case K("y"):
                c.verbs.push_back(uint8_t(Verb::Cubic));
                addPt(c, num(0), num(1));
                c.cx = num(2);
                c.cy = num(3);
                addPt(c, c.cx, c.cy);
                addPt(c, c.cx, c.cy);
                break;
            case K("h"):
                if (!c.verbs.empty() || c.contPath) {
                    c.verbs.push_back(uint8_t(Verb::Close));
                    c.cx = c.sx;
                    c.cy = c.sy;
                }
                break;
            case K("re"): {
                double x = num(0), y = num(1), w = num(2), h = num(3);
                c.verbs.push_back(uint8_t(Verb::Move));
                addPt(c, x, y);
                c.verbs.push_back(uint8_t(Verb::Line));
                addPt(c, x + w, y);
                c.verbs.push_back(uint8_t(Verb::Line));
                addPt(c, x + w, y + h);
                c.verbs.push_back(uint8_t(Verb::Line));
                addPt(c, x, y + h);
                c.verbs.push_back(uint8_t(Verb::Close));
                c.cx = c.sx = x;
                c.cy = c.sy = y;
                break;
            }
            // ---- painting
            case K("S"): emitPath(c, kStroke); break;
            case K("s"):
                if (!c.verbs.empty()) c.verbs.push_back(uint8_t(Verb::Close));
                emitPath(c, kStroke);
                break;
            case K("f"):
            case K("F"): emitPath(c, kFill); break;
            case K("f*"): emitPath(c, kFill | kEvenOdd); break;
            case K("B"): emitPath(c, kFill | kStroke); break;
            case K("B*"): emitPath(c, kFill | kEvenOdd | kStroke); break;
            case K("b"):
                if (!c.verbs.empty()) c.verbs.push_back(uint8_t(Verb::Close));
                emitPath(c, kFill | kStroke);
                break;
            case K("b*"):
                if (!c.verbs.empty()) c.verbs.push_back(uint8_t(Verb::Close));
                emitPath(c, kFill | kEvenOdd | kStroke);
                break;
            case K("n"): emitPath(c, 0); break;
            case K("W"):
                c.clipPending = true;
                c.clipEO = false;
                break;
            case K("W*"):
                c.clipPending = true;
                c.clipEO = true;
                break;
            // ---- state
            case K("q"):
                if (mode_ != Mode::Worker && ++saves_ > g_maxPageSaves) {
                    spend();
                    break;
                }
                if (mode_ != Mode::Scan) out_.st.qOps++;
                if (c.stack.size() < 256) {
                    c.stack.push_back(g);
                    g.clipLevel = g.clipDepth;
                }
                break;
            case K("Q"):
                restoreState(c);
                break;
            case K("cm"): {
                Mat m{num(0), num(1), num(2), num(3), num(4), num(5)};
                g.ctm = m.mul(g.ctm);
                break;
            }
            case K("w"): g.lineWidthUser = float(num(0)); break;
            case K("J"): g.paint.cap = small(num(0), 2); break;
            case K("j"): g.paint.join = small(num(0), 2); break;
            case K("d"): {
                std::vector<float> arr;
                if (nops_ > 0 && ops_[0].k == 4)
                    for (uint32_t i = 0; i < ops_[0].an && i < kMaxDashLengths; ++i)
                        if (arr_[ops_[0].a0 + i].k == 0) arr.push_back(float(arr_[ops_[0].a0 + i].n));
                setDash(g, dashLengths(std::move(arr)), float(num(1)));
                break;
            }
            case K("M"): g.paint.miter = std::max(1.f, float(num(0))); break;
            case K("ri"):
                if (nops_ > 0 && ops_[0].k == 1) setIntent(g, ops_[0].s);
                break;
            case K("i"): break;
            case K("gs"): extGState(c, nops_ > 0 ? ops_[0].s : std::string_view()); break;
            // ---- color
            case K("CS"):
                g.strokeCS = deviceDefault(c, colorSpace(c, nops_ > 0 ? ops_[0].s : "DeviceGray"));
                noteSpots(g.strokeCS);
                g.paint.stroke = withAlpha(initialColor(g.strokeCS), marksNothing(g.strokeCS) ? 0 : g.strokeAlpha);
                g.strokePattern = g.strokeCS->kind == CSKind::Pattern;
                g.paint.strokeShade = 0;
                setInks(g, false);
                break;
            case K("cs"):
                g.fillCS = deviceDefault(c, colorSpace(c, nops_ > 0 ? ops_[0].s : "DeviceGray"));
                noteSpots(g.fillCS);
                g.paint.fill = withAlpha(initialColor(g.fillCS), marksNothing(g.fillCS) ? 0 : g.fillAlpha);
                g.fillPattern = g.fillCS->kind == CSKind::Pattern;
                g.paint.fillShade = 0;
                setInks(g, true);
                break;
            case K("SC"):
            case K("SCN"): {
                bool pat;
                g.paint.stroke = colorFromOperands(g.strokeCS, g.strokeAlpha, pat);
                g.strokePattern = pat;
                g.paint.strokeShade = pat ? patternShade(c, false) : 0;
                if (pat && !g.paint.strokeShade) g.paint.stroke &= 0x00ffffffu;  // a pattern that cannot be made: nothing
                if (pat) lastInks_[0] = lastInks_[1] = shadeInks(g.paint.strokeShade);
                if (pat) useColor(nullptr, nullptr);
                setInks(g, false);
                break;
            }
            case K("sc"):
            case K("scn"): {
                bool pat;
                g.paint.fill = colorFromOperands(g.fillCS, g.fillAlpha, pat);
                g.fillPattern = pat;
                g.paint.fillShade = pat ? patternShade(c) : 0;
                if (pat && !g.paint.fillShade) g.paint.fill &= 0x00ffffffu;  // a pattern that cannot be made: nothing
                if (pat) lastInks_[0] = lastInks_[1] = shadeInks(g.paint.fillShade);
                if (pat) useColor(nullptr, nullptr);
                setInks(g, true);
                break;
            }
            case K("G"):
                if (CSInfo* d = deviceDefault(c, &g_gray); d != &g_gray) {
                    setDefaultColor(c, d, false);
                    break;
                }
                g.strokePattern = false;
                g.paint.strokeShade = 0;
                g.strokeCS = &g_gray;
                g.paint.stroke = plane_ < 0 && !color_->grayAsInk() ? packRGBA(num(0), num(0), num(0), g.strokeAlpha)
                                                                     : deviceColor(&g_gray, g.strokeAlpha);
                if (plane_ < 0) {
                    const float v[3] = {float(num(0)), float(num(1)), float(num(2))};
                    useColor(&g_gray, v);
                }
                setInks(g, false);
                break;
            case K("g"):
                if (CSInfo* d = deviceDefault(c, &g_gray); d != &g_gray) {
                    setDefaultColor(c, d, true);
                    break;
                }
                g.fillCS = &g_gray;
                g.fillPattern = false;
                g.paint.fillShade = 0;
                g.paint.fill = plane_ < 0 && !color_->grayAsInk() ? packRGBA(num(0), num(0), num(0), g.fillAlpha)
                                                                 : deviceColor(&g_gray, g.fillAlpha);
                if (plane_ < 0) {
                    const float v[3] = {float(num(0)), float(num(1)), float(num(2))};
                    useColor(&g_gray, v);
                }
                setInks(g, true);
                break;
            case K("RG"):
                if (CSInfo* d = deviceDefault(c, &g_rgb); d != &g_rgb) {
                    setDefaultColor(c, d, false);
                    break;
                }
                g.strokePattern = false;
                g.paint.strokeShade = 0;
                g.strokeCS = &g_rgb;
                g.paint.stroke = plane_ < 0 ? packRGBA(num(0), num(1), num(2), g.strokeAlpha) : deviceColor(&g_rgb, g.strokeAlpha);
                if (plane_ < 0) {
                    const float v[3] = {float(num(0)), float(num(1)), float(num(2))};
                    useColor(&g_rgb, v);
                }
                setInks(g, false);
                break;
            case K("rg"):
                if (CSInfo* d = deviceDefault(c, &g_rgb); d != &g_rgb) {
                    setDefaultColor(c, d, true);
                    break;
                }
                g.fillCS = &g_rgb;
                g.fillPattern = false;
                g.paint.fillShade = 0;
                g.paint.fill = plane_ < 0 ? packRGBA(num(0), num(1), num(2), g.fillAlpha) : deviceColor(&g_rgb, g.fillAlpha);
                if (plane_ < 0) {
                    const float v[3] = {float(num(0)), float(num(1)), float(num(2))};
                    useColor(&g_rgb, v);
                }
                setInks(g, true);
                break;
            case K("K"): {
                if (CSInfo* d = deviceDefault(c, &g_cmyk); d != &g_cmyk) {
                    setDefaultColor(c, d, false);
                    break;
                }
                bool pat;
                g.strokePattern = false;
                g.paint.strokeShade = 0;
                g.strokeCS = &g_cmyk;
                g.paint.stroke = colorFromOperands(&g_cmyk, g.strokeAlpha, pat);
                setInks(g, false);
                break;
            }
            case K("k"): {
                if (CSInfo* d = deviceDefault(c, &g_cmyk); d != &g_cmyk) {
                    setDefaultColor(c, d, true);
                    break;
                }
                bool pat;
                g.fillCS = &g_cmyk;
                g.fillPattern = false;
                g.paint.fillShade = 0;
                g.paint.fill = colorFromOperands(&g_cmyk, g.fillAlpha, pat);
                setInks(g, true);
                break;
            }
            // ---- text
            case K("BT"):
                c.inText = true;
                c.tm = c.tlm = Mat();
                c.clipText = c.clipTextLost = false;
                c.clipTextVerbs.clear();
                c.clipTextPts.clear();
                break;
            case K("ET"):
                c.inText = false;
                c.knockAhead = false;
                if (knockCtx_ == &c) endTextGroup(c);
                if (c.clipText) clipToText(c);
                break;
            case K("Tc"): g.tc = float(num(0)); break;
            case K("Tw"): g.tw = float(num(0)); break;
            case K("Tz"): g.th = float(num(0) / 100.0); break;
            case K("TL"): g.tl = float(num(0)); break;
            case K("Ts"): g.ts = float(num(0)); break;
            case K("Tr"): g.tr = toInt(num(0)); break;
            case K("Tf"):
                if (nops_ >= 2) {
                    g.font = font(c, ops_[0].s);
                    g.fs = float(ops_[1].n);
                }
                break;
            case K("Td"):
                c.tlm = Mat{1, 0, 0, 1, num(0), num(1)}.mul(c.tlm);
                c.tm = c.tlm;
                break;
            case K("TD"):
                g.tl = float(-num(1));
                c.tlm = Mat{1, 0, 0, 1, num(0), num(1)}.mul(c.tlm);
                c.tm = c.tlm;
                break;
            case K("Tm"):
                c.tm = c.tlm = Mat{num(0), num(1), num(2), num(3), num(4), num(5)};
                break;
            case K("T*"):
                c.tlm = Mat{1, 0, 0, 1, 0, -g.tl}.mul(c.tlm);
                c.tm = c.tlm;
                break;
            case K("Tj"):
                if (nops_ > 0 && (ops_[0].k == 2 || ops_[0].k == 3)) showText(c, ops_[0].s, ops_[0].k == 3);
                break;
            case K("'"):
                c.tlm = Mat{1, 0, 0, 1, 0, -g.tl}.mul(c.tlm);
                c.tm = c.tlm;
                if (nops_ > 0 && (ops_[nops_ - 1].k == 2 || ops_[nops_ - 1].k == 3))
                    showText(c, ops_[nops_ - 1].s, ops_[nops_ - 1].k == 3);
                break;
            case K("\""):
                if (nops_ >= 3 && (ops_[2].k == 2 || ops_[2].k == 3)) {
                    g.tw = float(ops_[0].n);
                    g.tc = float(ops_[1].n);
                    c.tlm = Mat{1, 0, 0, 1, 0, -g.tl}.mul(c.tlm);
                    c.tm = c.tlm;
                    showText(c, ops_[2].s, ops_[2].k == 3);
                }
                break;
            case K("TJ"):
                if (nops_ > 0 && ops_[0].k == 4) {
                    uint32_t a0 = ops_[0].a0, an = ops_[0].an;
                    for (uint32_t i = 0; i < an; ++i) {
                        const Operand& e = arr_[a0 + i];
                        if (e.k == 0 && g.font && g.font->vertical) {
                            c.tm = Mat{1, 0, 0, 1, 0, -e.n / 1000.0 * g.fs}.mul(c.tm);
                        } else if (e.k == 0) {
                            double tx = -e.n / 1000.0 * g.fs * g.th;
                            c.tm = Mat{1, 0, 0, 1, tx, 0}.mul(c.tm);
                        } else if (e.k == 2 || e.k == 3) {
                            std::string_view sv = e.s;
                            showText(c, sv, e.k == 3);
                        }
                    }
                }
                break;
            // ---- xobjects, shading
            case K("Do"):
                if (nops_ > 0 && ops_[0].k == 1) doXObject(c, ops_[0].s);
                break;
            case K("sh"): {
                if (nops_ < 1 || ops_[0].k != 1) break;
                const Obj* so = c.res ? c.res->get("Shading") : nullptr;
                const Dict* sd = so ? doc_.resourceDictOf(*so) : nullptr;
                const Obj* e = sd ? sd->get(ops_[0].s) : nullptr;
                if (!e) {
                    problem(kProblemResource);
                    break;
                }
                uint16_t si = shadingRef(c, *e, g.ctm, false);
                if (!si) break;
                DL& dl = out_.dls[c.dl];
                uint32_t mi = matIndex(c.dl, g.ctm);
                {
                    GState sg = g;
                    sg.paint.fill = withAlpha(0xffffffu, g.fillAlpha);
                    notePaint(sg, true, false, size_t(si - 1u) < shadeUse_.size() ? shadeUse_[si - 1u] : InkUse{});
                }
                Paint p{};
                p.fill = withAlpha(0xffffffu, skips(shadeInks(si), g.opFill) ? 0 : g.fillAlpha);
                p.blend = g.paint.blend;
                p.fillShade = si;
                Cmd cmd{Op::Shading, kFill, c.ocg, paintIndex(p), mi, uint32_t(si - 1), 0, {-32768, -32768, 32767, 32767}};
                if (const Shading& S = out_.shadings[si - 1]; S.hasBBox) {
                    float tb[4];
                    transformBox(g.ctm, S.bbox[0], S.bbox[1], S.bbox[2], S.bbox[3], tb);
                    dl.setBox(cmd, tb);
                }
                dl.cmds.push_back(cmd);
                out_.st.shadings++;
                break;
            }
            // ---- marked content
            case K("BMC"):
                pushMarked(c, 0, -1);
                break;
            case K("BDC"): {
                uint16_t o = 0;
                if (nops_ >= 2 && ops_[0].k == 1 && ops_[0].s == "OC") o = ocgFor(c, ops_[1]);
                const int32_t id = nops_ >= 2 ? mcidFor(c, ops_[1]) : -1;
                std::u32string at;
                const bool span = opt_.text && nops_ >= 2 && c.atDepth < 0 && !c.covered && actualTextFor(c, ops_[1], at);
                pushMarked(c, o, id);
                if (id >= 0) setMcid(c, id);
                if (span) {  // the outermost span's text wins
                    c.atDepth = int(c.mc.size()) - 1;
                    if (mode_ != Mode::Scan) {
                        Quad q{};
                        const int32_t m = c.depth == 0 && textDl(c) == 0 ? c.mcid : -1;
                        for (size_t i = 0; i == 0 || i < at.size(); i += 255) {
                            const int n = int(std::min<size_t>(255, at.size() - i));
                            opt_.text->glyph(textDl(c), q, 0, at.data() + i, n, uint8_t(i ? kTextActual | kTextCovered : kTextActual),
                                             c.ocg, 0, m);
                        }
                    }
                }
                break;
            }
            case K("EMC"): {
                if (c.atDepth >= 0 && int(c.mc.size()) - 1 == c.atDepth) c.atDepth = -1;
                if (!c.mc.empty()) {
                    c.mc.pop_back();
                    c.mcOcg.pop_back();
                    c.mcBase.pop_back();
                }
                if (c.mc.empty()) {
                    c.ocg = c.gs.ocgBase;
                } else if (c.mcBase.back() == c.gs.ocgBase) {
                    c.ocg = c.mcOcg.back();
                } else {  // the base changed inside: build again from it
                    c.ocg = c.gs.ocgBase;
                    for (size_t i = 0; i < c.mc.size(); ++i) {
                        c.ocg = ocgNest(c.ocg, c.mc[i]);
                        c.mcOcg[i] = c.ocg;
                        c.mcBase[i] = c.gs.ocgBase;
                    }
                }
                if (!c.mcids.empty()) {
                    c.mcids.pop_back();
                    c.mcEff.pop_back();
                    setMcid(c, c.mcEff.empty() ? -1 : c.mcEff.back());
                }
                break;
            }
            case K("d1"):  // a glyph that takes the colour of the text
                if (c.glyph) c.uncolored = true;
                break;
            case K("d0"): break;
            default: otherOperator(k); break;
        }
    }

    void pushMarked(Ctx& c, uint16_t o, int32_t id) {
        const uint16_t base = c.mcBase.empty() ? c.gs.ocgBase : c.mcBase.back();
        if (c.mc.empty() || base == c.gs.ocgBase) {
            if (o) c.ocg = ocgNest(c.ocg, o);
        } else {  // the base changed since the levels below were built
            c.ocg = c.gs.ocgBase;
            for (size_t i = 0; i < c.mc.size(); ++i) {
                c.ocg = ocgNest(c.ocg, c.mc[i]);
                c.mcOcg[i] = c.ocg;
                c.mcBase[i] = c.gs.ocgBase;
            }
            c.ocg = ocgNest(c.ocg, o);
        }
        c.mc.push_back(o);
        c.mcOcg.push_back(c.ocg);
        c.mcBase.push_back(c.gs.ocgBase);
        c.mcids.push_back(id);
        c.mcEff.push_back(id >= 0 ? id : (c.mcEff.empty() ? -1 : c.mcEff.back()));
    }

    // Whether transparency group 'gd' blends in CMYK: its /CS, or without one 'outer' (the enclosing space).
    bool cmykGroup(const Dict* gd, bool outer) {
        const Obj* s = gd ? gd->get("S") : nullptr;
        if (!s || !doc_.resolve(*s).isName("Transparency")) return outer;
        const Obj* cso = gd->get("CS");
        if (!cso) return outer;
        Obj cs = doc_.resolve(*cso);
        if (cs.isName("DeviceCMYK")) return true;
        if (cs.t == ObjType::Arr && cs.a->v.size() >= 2 && doc_.resolve(cs.a->v[0]).isName("ICCBased")) {
            Obj st = doc_.resolve(cs.a->v[1]);
            const Obj* n = st.t == ObjType::Strm && st.s->dict ? st.s->dict->get("N") : nullptr;
            return n && doc_.resolve(*n).num() == 4;
        }
        return false;
    }

    uint8_t blendMode(const Obj& v) {
        static const char* names[] = {"Normal", "Multiply", "Screen", "Overlay", "Darken", "Lighten", "ColorDodge",
                                      "ColorBurn", "HardLight", "SoftLight", "Difference", "Exclusion", "Hue",
                                      "Saturation", "Color", "Luminosity"};
        auto one = [&](const Obj& n) -> int {
            if (n.t != ObjType::Name) return -1;
            if (n.str() == "Compatible") return 0;
            for (int i = 0; i < 16; ++i)
                if (n.str() == names[i]) return i;
            return -1;
        };
        if (v.t == ObjType::Arr) {  // first recognised entry
            for (const Obj& e : v.a->v)
                if (int m = one(doc_.resolve(e)); m >= 0) return uint8_t(m);
            return 0;
        }
        return uint8_t(std::max(0, one(v)));
    }

    // ExtGState /SMask: /None ends the active soft mask; a mask dictionary renders its group into a
    // sub-DL and pushes a soft-mask clip, popped by Q like any clip (11.6.5.2).
    // A clip kept by ClipCopy, pushed again.
    void pushCopy(Ctx& c, const ClipCopy& k) {
        DL& dl = out_.dls[c.dl];
        ClipCopy n = k;
        const size_t nv = n.path->verbs.size(), np = n.path->pts.size();
        if (!(dl.raw == n.raw && size_t(n.v0) + nv <= dl.verbs.size() && 2 * size_t(n.p0) + np <= dl.pts.size())) {
            n.raw = dl.raw.v;
            n.v0 = uint32_t(dl.verbs.size()), n.p0 = uint32_t(dl.pts.size() / 2);
            dl.verbs.insert(dl.verbs.end(), n.path->verbs.begin(), n.path->verbs.end());
            dl.pts.insert(dl.pts.end(), n.path->pts.begin(), n.path->pts.end());
        }
        Cmd cmd{Op::ClipPush, n.flags, n.ocg, 0, n.v0, uint32_t(nv), n.p0, {}};
        dl.setBox(cmd, n.box[0], n.box[1], n.box[2], n.box[3]);
        dl.cmds.push_back(cmd);
        if (c.clipCopies.size() <= size_t(c.gs.clipDepth)) c.clipCopies.resize(size_t(c.gs.clipDepth) + 1);
        c.clipCopies[size_t(c.gs.clipDepth)] = std::move(n);
        c.gs.clipDepth++;
        out_.st.clips++;
    }

    // A soft mask set or ended (/None) while another is active: the old mask is taken out of the clip stack and
    // the clips pushed after it (q, W n, then gs) pushed again, so that the two masks are not combined and /None
    // ends it under clips too. States saved since it was set keep it, pushed again at their Q: without that, a
    // Q would come back to a state that counts a mask no longer on the stack. Left as it is where that cannot be
    // done.
    void replaceBuriedMask(Ctx& c) {
        GState& g = c.gs;
        const int S = g.smaskDepth, D = g.clipDepth;
        if (mode_ != Mode::Normal || S <= 0 || S > D || S <= c.baseClip || (D > S && c.clipCopies.size() < size_t(D)))
            return;
        for (int k = S; k < D; ++k)
            if (c.clipCopies[size_t(k)].gen <= g.smaskGen) return;  // pushed in a way not kept
        // (a state rebuilt from the same depth already stays right: what is below it does not change)
        for (const GState& e : c.stack)
            if (e.clipDepth >= S && (e.clipDepth > D || (e.rebuild && e.rebuild->from != S - 1) || e.smaskDepth != S ||
                                     e.smaskGen != g.smaskGen))
                return;
        for (GState& e : c.stack) {
            if (e.clipDepth < S || e.rebuild) continue;
            auto rb = std::make_shared<ClipRebuild>();
            rb->from = S - 1;
            rb->smask = e.smaskCmd;
            if (e.clipDepth > S) rb->clips.assign(c.clipCopies.begin() + S, c.clipCopies.begin() + e.clipDepth);
            e.rebuild = std::move(rb);
        }
        std::vector<ClipCopy> above;
        if (D > S) above.assign(c.clipCopies.begin() + S, c.clipCopies.begin() + D);
        popClips(c, S - 1);
        for (const ClipCopy& k : above) pushCopy(c, k);
        g.smaskDepth = 0;
    }

    void softMask(Ctx& c, const Obj& v) {
        GState& g = c.gs;
        auto endActive = [&] {
            if (g.smaskDepth > 0 && g.smaskDepth == g.clipDepth) popClips(c, g.clipDepth - 1);
            g.smaskDepth = 0;
        };
        if (v.t == ObjType::Name) {  // /None, also under clips pushed while the mask was active
            replaceBuriedMask(c);
            endActive();
            return;
        }
        if (v.t != ObjType::Dct) return;
        const Dict* md = v.d;
        const Obj* go = md->get("G");
        if (!go) return;
        uint64_t key = go->t == ObjType::Ref ? go->ref.num : 0;
        Obj gs = doc_.resolve(*go);
        if (gs.t != ObjType::Strm) return;
        if (c.depth > maxDepth_) {
            out_.dropped |= kDropMaskDepth;
            return;
        }
        if (key && std::find(activeForms_.begin(), activeForms_.end(), key) != activeForms_.end()) return;
        replaceBuriedMask(c);
        endActive();
        const Dict* gd = gs.s->dict;
        SoftMask sm;
        const Obj* so = md->get("S");
        sm.luminosity = !(so && doc_.resolve(*so).isName("Alpha"));
        // BC is in the mask group's colour space (/Group /CS); without one it cannot be read (black is
        // kept, as other readers do). DeviceN/ICC spaces: taken by component count.
        size_t groupComps = 0;
        if (const Dict* grd = gd->get("Group") ? doc_.dictOf(*gd->get("Group")) : nullptr)
            if (const Obj* cso = grd->get("CS")) {
                Obj csv = doc_.resolve(*cso);
                if (csv.isName("DeviceGray") || csv.isName("CalGray")) groupComps = 1;
                else if (csv.isName("DeviceRGB") || csv.isName("CalRGB")) groupComps = 3;
                else if (csv.isName("DeviceCMYK")) groupComps = 4;
                else if (csv.t == ObjType::Arr) groupComps = 99;  // by count
            }
        if (const Obj* bc = md->get("BC"); bc && groupComps) {
            Obj a = doc_.resolve(*bc);
            if (a.t == ObjType::Arr && (groupComps == 99 || a.a->v.size() == groupComps)) {
                double x[4] = {0, 0, 0, 0};
                size_t n = std::min<size_t>(4, a.a->v.size());
                for (size_t i = 0; i < n; ++i) x[i] = doc_.resolve(a.a->v[i]).num();
                if (n == 1) sm.backdrop = packRGBA(x[0], x[0], x[0], 1);
                else if (n == 3) sm.backdrop = packRGBA(x[0], x[1], x[2], 1);
                else if (n == 4) sm.backdrop = packRGBA((1 - x[0]) * (1 - x[3]), (1 - x[1]) * (1 - x[3]), (1 - x[2]) * (1 - x[3]), 1);
            }
        }
        if (const Obj* tr = md->get("TR")) {
            if (auto fn = PdfFunction::parse(doc_, *tr); fn && fn->nIn == 1 && fn->nOut >= 1) {
                sm.transfer.resize(256);
                float out[PdfFunction::kMaxOut];
                for (int i = 0; i < 256; ++i) {
                    float x = i / 255.f;
                    fn->eval(&x, out);
                    sm.transfer[size_t(i)] = uint8_t(std::clamp(out[0], 0.f, 1.f) * 255.f + 0.5f);
                }
            }
        }
        double m6[6] = {1, 0, 0, 1, 0, 0}, bb[4];
        bool hasBB = numArray(gd->get("BBox"), bb, 4);
        numArray(gd->get("Matrix"), m6, 6);
        Mat fm{m6[0], m6[1], m6[2], m6[3], m6[4], m6[5]};
        Mat full = fm.mul(g.ctm);  // mask group space -> this DL's space (the CTM when the gs is set)
        const Dict* fres = c.res;
        if (const Obj* r = gd->get("Resources"))
            if (const Dict* rd = doc_.dictOf(*r)) fres = rd;
        uint32_t sub = uint32_t(out_.dls.size());
        out_.dls.emplace_back();
        {   // same box frame as the host DL: the mask is drawn in its coordinates
            const DL& host = out_.dls[c.dl];
            DL& m = out_.dls[sub];
            m.fcx = host.fcx; m.fcy = host.fcy; m.fs = host.fs;
        }
        GState g0;
        g0.ctm = full;
        g0.fillCS = g0.strokeCS = &g_gray;
        if (key) activeForms_.push_back(key);
        // A plane's soft masks are drawn in full colour: their luminosity or alpha is what masks.
        ColorStore* savedColor = color_;
        ImageStore* savedImages = images_;
        if (plane_ >= 0) {
            color_ = &color_->plain();
            if (opt_.plainImages) images_ = opt_.plainImages;
        }
        // gray as given, not as ink: a mask's luminosity is that of its colours
        if (&color_->forMasks() != color_) {
            color_ = &color_->forMasks();
            if (images_) images_ = images_->forMasks();
        }
        ++maskDepth_;
        runForm(gs.s, fres, sub, g0, c.depth + 1, hasBB ? bb : nullptr, full);
        --maskDepth_;
        color_ = savedColor;
        images_ = savedImages;
        if (key) activeForms_.pop_back();
        sm.dl = sub;
        // The mask's value outside the group's BBox: the backdrop's luminosity, or alpha 0, through /TR (11.6.5.2).
        const uint32_t bd = sm.backdrop;
        uint32_t outside = sm.luminosity ? ((bd & 0xff) * 77u + ((bd >> 8) & 0xff) * 151u + ((bd >> 16) & 0xff) * 28u + 128u) >> 8 : 0;
        if (sm.transfer.size() == 256) outside = sm.transfer[outside];
        out_.softMasks.push_back(std::move(sm));
        DL& dl = out_.dls[c.dl];
        Cmd cmd{Op::ClipPush, kSoftMask, c.ocg, uint32_t(out_.softMasks.size() - 1), uint32_t(dl.verbs.size()), 0,
                uint32_t(dl.pts.size() / 2), {-32768, -32768, 32767, 32767}};
        if (hasBB && outside == 0) {  // the mask is zero outside the group's BBox
            float tb[4];
            transformBox(full, std::min(bb[0], bb[2]), std::min(bb[1], bb[3]), std::max(bb[0], bb[2]), std::max(bb[1], bb[3]), tb);
            dl.setBox(cmd, tb);
        }
        dl.cmds.push_back(cmd);
        g.smaskCmd = cmd;
        g.smaskGen = ++clipGen_;
        g.clipDepth++;
        g.smaskDepth = g.clipDepth;
        out_.st.clips++;
    }

    void extGState(Ctx& c, std::string_view name) {
        const Obj* eg = c.res ? c.res->get("ExtGState") : nullptr;
        const Dict* egd = eg ? doc_.resourceDictOf(*eg) : nullptr;
        const Dict* d = egd && egd->get(name) ? doc_.resourceDictOf(*egd->get(name)) : nullptr;
        if (!d) {
            problem(kProblemResource);
            return;
        }
        GState& g = c.gs;
        bool fillOp = false;
        for (auto& [k, v0] : d->v) {
            Obj v = doc_.resolve(v0);
            if (k == "OP" || k == "op") {  // OP sets both unless op is given too
                const bool on = v.t == ObjType::Bool && v.b;
                if (k == "op") {
                    g.opFill = on;
                    fillOp = true;
                } else {
                    g.opStroke = on;
                    if (!fillOp) g.opFill = on;
                }
                continue;
            }
            if (k == "OPM") {
                g.opm = v.num(0) != 0 ? 1 : 0;
                continue;
            }
            if (k == "TK") {
                g.tk = !(v.t == ObjType::Bool && !v.b);
                continue;
            }
            if (k == "Font") {  // [font size], as Tf sets them (ISO 32000-1 table 58), by reference
                if (v.t == ObjType::Arr && v.a->v.size() >= 2)
                    if (const Dict* fd = doc_.dictOf(v.a->v[0])) {
                        if (FontInfo* f = fontOf(fd)) {
                            g.font = f;
                            g.fs = float(doc_.resolve(v.a->v[1]).num(0));
                        }
                    }
                continue;
            }
            if (k == "LW") g.lineWidthUser = float(v.num(1));
            else if (k == "LC") g.paint.cap = small(v.num(), 2);
            else if (k == "LJ") g.paint.join = small(v.num(), 2);
            else if (k == "ML") g.paint.miter = std::max(1.f, float(v.num(10)));
            else if (k == "CA") {
                g.strokeAlpha = v.num(1);
                g.paint.stroke = withAlpha(g.paint.stroke, marksNothing(g.strokeCS) ? 0 : g.strokeAlpha);
            } else if (k == "ca") {
                g.fillAlpha = v.num(1);
                g.paint.fill = withAlpha(g.paint.fill, marksNothing(g.fillCS) ? 0 : g.fillAlpha);
            } else if (k == "RI" && v.t == ObjType::Name) {
                setIntent(g, v.str());
            } else if (k == "BM") {
                g.paint.blend = blendMode(v);
                if (g.paint.blend != kBlendNormal) (cmykSpace_ ? out_.cmykBlend : out_.rgbBlend) = true;
            } else if (k == "SMask") {
                softMask(c, v);
            } else if (k == "D" && v.t == ObjType::Arr && v.a->v.size() >= 2) {
                Obj da = doc_.resolve(v.a->v[0]);
                setDash(g, da.t == ObjType::Arr ? dashOf(da.a) : nullptr, float(doc_.resolve(v.a->v[1]).num()));
            }
        }
        inkAlpha(g);
    }
};

}  // namespace

namespace {

// Deep nesting: the stack of the thread that interprets the page, and what is kept free of the budget.
constexpr size_t kDeepStack = sizeof(void*) >= 8 ? size_t(256) << 20 : size_t(32) << 20;
constexpr size_t kDeepMargin = size_t(1) << 20;

struct DeepRun {
    Document& doc;
    const Page& page;
    PageDL& out;
    const InterpOptions& opt;
    uint64_t ops = Interp::kDeepOps;
    bool serial = false;
    bool cancelled = false;
    bool again = false;  // reached a budget in segments: to interpret again on one thread
    std::exception_ptr err = nullptr;
};

void deepRun(void* p) {
    DeepRun& r = *static_cast<DeepRun*>(p);
    try {
        Interp in(r.doc, r.out, r.opt);
        in.stackTop_ = interpStackHere();
        in.stackBudget_ = ptrdiff_t(kDeepStack - kDeepMargin);
        in.maxDepth_ = INT_MAX;
        in.deep_ = true;
        in.deepOps_ = r.ops;
        in.serial_ = r.serial;
        in.runPage(r.page);
        r.cancelled = in.cancelled();
        r.again = in.needSerial();
    } catch (...) {
        r.err = std::current_exception();
    }
}

}  // namespace

bool interpretPage(Document& doc, const Page& page, PageDL& out, const InterpOptions& opt) {
    memcpy(out.box, page.box, sizeof(out.box));
    const auto stopped = [&opt](bool c) { return c || (opt.cancel && opt.cancel->load(std::memory_order_relaxed)); };
    bool cancelled = false;
    for (bool serial = false;; serial = true) {
        bool done = false, redo = false;
        if (opt.strict & kStrictDeepNesting) {
            DeepRun deep{doc, page, out, opt};
            deep.serial = serial;
            done = runOnLargeStack(kDeepStack, deepRun, &deep);
            if (deep.err) std::rethrow_exception(deep.err);
            cancelled = stopped(deep.cancelled);
            redo = deep.again;
        }
        if (!done) {
            {
                Interp in(doc, out, opt);
                in.stackTop_ = interpStackHere();
                in.stackBudget_ = Interp::pageStackBudget();
                in.serial_ = serial;
                in.runPage(page);
                cancelled = stopped(in.cancelled());
                redo = in.needSerial();
            }
            // Something nested too deep for this thread's stack: the page is read again on a large one, without the
            // limit. Few pages need it, and the rest do not pay for the thread. What the caller's progress was told
            // stands.
            if (!cancelled && !(opt.strict & kStrictDeepNesting) && (out.dropped & (kDropFormDepth | kDropMaskDepth))) {
                PageDL whole;
                memcpy(whole.box, page.box, sizeof(whole.box));
                TextSink text;
                InterpOptions again = opt;
                again.progress = nullptr;
                if (opt.text) again.text = &text;
                DeepRun deep{doc, page, whole, again, Interp::kDeepOpsAgain};
                deep.serial = serial;
                if (runOnLargeStack(kDeepStack, deepRun, &deep) && !deep.err) {  // else the page stays as it was cut
                    cancelled = stopped(deep.cancelled);
                    redo = deep.again;
                    out = std::move(whole);
                    if (opt.text) *opt.text = std::move(text);
                }
            }
        }
        if (cancelled || !redo || serial) break;
        out = PageDL();  // past a budget in segments: the page again, on one thread, for the exact cut
        memcpy(out.box, page.box, sizeof(out.box));
        if (opt.text) *opt.text = TextSink();
    }
    out.overprint = out.overprint || (out.inkMarks & out.inkLeaves);
    for (DL& d : out.dls) compactSettle(d);
    if (cancelled) return false;
    if (opt.compact) compactDL(out);
    return true;
}

}  // namespace leyenda
