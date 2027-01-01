// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A PDF document: cross-reference loading (tables, streams, hybrid files, incremental updates), repair of
// damaged files, lazy object loading, decryption, stream decoding and the page tree.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "fastpath/fast_paths.h"
#include "io/byte_source.h"
#include "syntax/filters.h"
#include "syntax/object.h"

namespace leyenda {

class Progress;

class StandardSecurity;

// What a page is drawn for: selects annotations by their flags and optional content by its usage.
enum RenderIntent : int { kIntentView = 0, kIntentPrint = 1, kIntentExport = 2 };
// Damage found in a file and worked around. Each is counted once per place found (object, stream, section).
enum class Repair : uint8_t {
    XrefRebuilt,      // the cross-reference was rebuilt by scanning the file
    XrefDamaged,      // a cross-reference section (or the startxref pointer to it) could not be read
    XrefOffset,       // a cross-reference entry does not point to its object
    Truncated,        // the end of the file (startxref, %%EOF) is missing
    TrailerMissing,   // no trailer: the catalog was found by scanning
    ObjectMissing,    // a reference to an object the file does not contain
    ObjectDamaged,    // an object whose syntax ends before its endobj
    StreamLength,     // a stream's /Length is wrong or missing: its end was found by scanning
    ObjectStream,     // an object stream that is unreadable or lacks an object it should hold
    PageTree,         // page tree nodes that are unreadable or repeated, or a /Count that does not match
    StreamData,       // compressed stream data damaged or cut short: decoded up to the damage
    Encryption,       // an unusable encryption dictionary, ignored
    DuplicateObject,  // an object number found more than once while scanning: the last one is used
    PageBox,          // a page box that is not four numbers with an area (ignored), or a crop box outside the media box
};
constexpr size_t kRepairKinds = size_t(Repair::PageBox) + 1;

struct Page {
    const Dict* dict = nullptr;
    const Dict* resources = nullptr;   // inherited
    double box[4] = {0, 0, 612, 792};  // CropBox when present, else the (inherited) MediaBox
    int rotate = 0;                    // inherited /Rotate, as written in the file
};

class Document {
public:
    // Opens a document from 'source'. 'password' is the user or owner password of an encrypted file (the
    // empty password is always tried). Returns null and sets 'err' on failure ("cancelled" when 'progress'
    // was cancelled). 'progress', when given, reports kStageRepair while a damaged file is rebuilt.
    static std::unique_ptr<Document> open(std::unique_ptr<ByteSource> source, std::string& err,
                                          const std::string& password = "", Progress* progress = nullptr);
    static std::unique_ptr<Document> openFile(const std::string& path, std::string& err,
                                              const std::string& password = "");
    // 'data' must outlive the document.
    static std::unique_ptr<Document> openMemory(const uint8_t* data, size_t size, std::string& err,
                                                const std::string& password = "");
    ~Document();
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    // Object access; thread-safe. References to missing, free or cyclic objects resolve to null.
    Obj resolve(const Obj& o);
    Obj resolveRef(RefId r);
    const Dict* dictOf(const Obj& o);  // dictionary, or the dictionary of a stream; null otherwise
    // dictOf for a named resource (or a resource category), which must be a dictionary or a stream: an indirect
    // object that opens an array is not parsed, and is null.
    const Dict* resourceDictOf(const Obj& o);

    // Decrypts and runs the stream's filter chain. With 'stopAtImageFilters', decoding stops before the first
    // image codec that is not handled here (DCT, JPX) and returns the data still encoded with it; otherwise
    // such a filter is an error. CCITT and JBIG2 are decoded here.
    // 'damaged', when given, is set when the stream's data is damaged (it is then decoded up to the damage).
    bool decode(const Stream* s, std::vector<uint8_t>& out, bool stopAtImageFilters = true, bool* damaged = nullptr);
    // The same for an attached file's stream (an EmbeddedFile): decrypted with the method for attachments
    // (/EFF). False while attachments are locked.
    bool decodeEmbedded(const Stream* s, std::vector<uint8_t>& out);
    // Streams the rows of an image stream whose only filter is FlateDecode (with or without a PNG predictor)
    // or none, without holding the decoded data. Returns false, delivering nothing, for any other chain:
    // the caller then uses decode(). 'rows' gets the number of rows delivered.
    // 'fast': the FastPath bits the decoding may use (the rows are the same either way).
    // 'coded', when given, takes the rows of a PNG-predicted Flate stream instead of onRow, 'count' at a time (fewer
    // in the last batch) and still filtered: each is its filter type byte and rowBytes bytes, for the reader to undo
    // in place. 'above' is the row before the batch, undone (zeros before the first); the reader leaves the batch's
    // last row undone in its place.
    struct CodedRows {
        size_t count = 0;
        std::function<bool(uint8_t* rows, size_t n, const uint8_t* above, size_t bpp)> onRows;
    };
    bool decodeRows(const Stream* s, size_t rowBytes, const std::function<bool(const uint8_t*)>& onRow,
                    size_t& rows, uint32_t fast = kFastAll, const CodedRows* coded = nullptr);
    // For a stream whose last filter is FlateDecode without a predictor, after none or ASCII ones: its compressed
    // bytes, decrypted when the file is encrypted and the ASCII filters undone (into 'decrypted', which then
    // holds them). They can be inflated (flateChunks) on any thread, without the document. Returns false for any
    // other stream.
    bool flateSource(const Stream* s, std::vector<uint8_t>& decrypted, const uint8_t*& data, size_t& len);

    // Pages in document order. The index keeps only references and inherited attributes; page(i) resolves the
    // page dictionary and its resources on demand, so opening a document with many pages stays cheap.
    // The page tree is walked as far as needed: opening walks a first part of it, page(i) walks on to page i.
    // While the walk is unfinished, pageCount() is the tree's own /Count (what the file says); once finished
    // (pagesComplete()), it is the number of pages actually found, and page(i) beyond them is empty.
    size_t pageCount();
    Page page(size_t i);
    // The page's box and rotation (as in page(i)) without parsing the page object. False when out of range.
    bool pageBox(size_t i, double box[4], int& rotate);
    bool pagesComplete() const { return walk_ == nullptr; }
    // A document opened from a source whose bytes are still arriving (ByteSource::partial). Objects whose
    // bytes are missing resolve to null, are not cached, and their bytes are asked for (ByteSource::want).
    bool incomplete() const { return sparse_ && source_->partial(); }
    // Whether page i and everything it draws with have been received; asks for what is missing. True for a
    // complete document.
    bool pageAvailable(size_t i);
    // False while bytes are missing, and asks for all of them.
    bool requireComplete();
    // Walks the rest of the page tree (e.g. in idle time, before jumping far into a long document).
    void completePages();
    // The index of the page a destination names: a page reference, a page dictionary, or (in damaged files) a
    // 0-based page number. -1 when it names no page. Walks the whole page tree.
    int pageIndex(const Obj& target);
    // The document catalog, or null.
    const Dict* catalog();
    bool encrypted() const { return security_ != nullptr; }
    // Opened without the password of a file that encrypts only its attached files: those cannot be read.
    bool attachmentsLocked() const { return attachmentsLocked_; }
    // Unlocks them with their password (user or owner): the document is then as if opened with it. False when
    // it is wrong; true when nothing is locked. Not while other threads use the document.
    bool unlockAttachments(const std::string& password);
    // Writers pass every dictionary they reach: the streams a file specification's /EF names are attached
    // files, written with their own method (their /Type is optional).
    void noteFileSpec(const Dict* d);
    // Encrypted and opened without the owner password: the /P permission bits that apply; otherwise -1 (all).
    int32_t permissions() const;
    // The encryption dictionary with its entries resolved, and the trailer's /ID, as read to authenticate (raw,
    // never decrypted); null objects when not encrypted.
    const Obj& encryptionDict() const { return encryptDict_; }
    const Obj& encryptionId() const { return encryptId_; }
    // 'v' as written under object 'num' of an encrypted file: its strings and stream data encrypted; with
    // 'encrypt' false, its stream data decrypted instead (strings are held decrypted). 'v' itself when the
    // document is not encrypted. Under editLock().
    Obj encryptForWrite(const Obj& v, uint32_t num, uint16_t gen, bool encrypt = true);
    bool repaired() const { return repaired_; }
    // How many times each kind of damage has been found so far. Objects and streams are read as they are
    // needed, so counts grow as the document is used. Thread-safe.
    uint32_t repairCount(Repair r) const { return repairs_[size_t(r)].load(std::memory_order_relaxed); }
    // Counts 'r' at 'key' (an object number, offset or address) unless it was counted there before.
    void noteRepair(Repair r, uint64_t key);
    size_t fileSize() const { return size_; }
    const ByteSource& source() const { return *source_; }
    size_t objectCount() const { return xref_.size(); }
    const Obj& trailer() const { return trailer_; }
    // Offset of the newest cross-reference section, as the file's last startxref gives it; 0 when unreadable.
    uint64_t startXref() const { return startXref_; }
    // PDF version: the later of the file header (%PDF-x.y) and the catalog's /Version; 0 when neither says.
    double version();
    // Incremental updates (7.5.6), oldest first: each cross-reference section, where its update ends and the
    // entries it holds (sorted by object number; type 0 frees the object). Sections whose update ends before
    // that of an older one (the first-page section of a linearized file) are merged into it. Built on first
    // use from the /Prev chain; empty when the chain cannot be read.
    struct RevisionEntry {
        uint32_t num = 0;
        uint8_t type = 0;  // 0 free, 1 at a file offset, 2 inside an object stream
        uint32_t idx = 0;  // index inside the object stream
        uint64_t off = 0;  // file offset, or the object stream's number
    };
    struct Revision {
        uint64_t xref = 0;  // offset of the (first) section
        uint64_t eof = 0;   // just past the update's "%%EOF"; the file size when not found
        uint64_t end = 0;   // eof and the end-of-line marker after it
        std::vector<RevisionEntry> entries;
    };
    const std::vector<Revision>& revisions();
    // Object 'num' as revision 'rev' (an index into revisions()) left it; null when it was free or not yet
    // defined. Not cached; references inside it resolve to the current objects.
    Obj objectAt(uint32_t num, size_t rev, bool streamObj = false);
    // Optional content default configuration (/OCProperties /D): whether an OCG starts hidden.
    bool ocgHiddenByDefault(uint32_t num) const { return ocBaseOff_ ? !ocOn_.count(num) : ocOff_.count(num) != 0; }
    // Whether an OCG starts hidden for an intent: the default configuration with its automatic states (/AS) for
    // the intent's event (ISO 32000-2 8.11.4.4) applied.
    bool ocgHidden(uint32_t num, int intent) const;
    // Reads the default configuration again, after an edit of /OCProperties.
    void reloadOptionalContent() {
        if (const Dict* root = catalog()) loadOptionalContent(root);
    }
    // The automatic states of a configuration dictionary for an intent's event, as (group, on) pairs in the
    // order they apply. A group whose usage gives no state for any listed category is not included.
    void autoStates(const Dict* config, int intent, std::vector<std::pair<uint32_t, bool>>& out);
    std::pmr::memory_resource* arena() { return &arena_; }
    // An inline image (BI ... ID data EI) as a document-lifetime image stream: abbreviated keys expanded,
    // named colour spaces resolved through 'res', bytes copied. Identical images are interned.
    const Stream* internInline(const uint8_t* dictBeg, const uint8_t* dictEnd, const uint8_t* data, size_t len,
                               const Dict* res);
    // A document-lifetime stream built by the engine (an appearance drawn for an annotation without one): the
    // dictionary parsed from 'dictText', the data copied, no filters. Identical ones are interned.
    const Stream* internSynthetic(std::string_view dictText, std::string_view data);
    // A document-lifetime copy of stream 's' with its dictionary's entry 'key' set to *value (an object that lives
    // as long as the document), sharing the data. The same copy for the same arguments.
    const Stream* withEntry(const Stream* s, std::string_view key, const Obj* value);

    // ---- edits. Copy on write: an edit publishes new values under object numbers; a published value is never
    // changed, so readers need no lock. Values for an edit are allocated in arena() while editLock() is held.
    std::unique_lock<std::recursive_mutex> editLock() { return std::unique_lock<std::recursive_mutex>(mu_); }
    std::recursive_mutex& editMutex() { return mu_; }  // to lock two documents together (std::lock)
    uint32_t newObjectNumber();                    // under editLock()
    void setObject(uint32_t num, const Obj& value);  // under editLock()
    // Objects set since the last markSaved(), ascending.
    std::vector<uint32_t> unsavedObjects();
    void markSaved();
    // Undo. An edit made between beginStep() and endStep() is a step: the objects it set, each with what it
    // was before. restore() puts them back and returns what they were, which restores the step again.
    struct Prior {
        uint32_t num = 0;
        uint8_t kind = 0;    // 0: an earlier edit's value; 1: the file's object; 2: no object
        Obj value;           // kinds 0 and 1
        uint32_t saves = 0;  // markSaved() calls before it was taken
        bool unsaved = false;  // kind 0: that value was still to be saved
    };
    void beginStep();                       // under editLock()
    std::vector<Prior> endStep();           // under editLock()
    std::vector<Prior> restore(const std::vector<Prior>& priors);  // under editLock()
    // The generation number to write an object under: as the file gives it, 0 for new objects.
    uint16_t objectGeneration(uint32_t num);
    // /Size of the next cross-reference section: one more than the highest object number.
    uint32_t nextSize();
    // The page object's reference; false when the page is not an indirect object of the page tree.
    bool pageRef(size_t i, RefId& out);
    // Indexes the pages again, walking the whole tree, after an edit changed it. Under editLock().
    void reindexPages();

private:
    Document();
    bool load(std::string& err, const std::string& password);
    // While the document opens: progress and cancellation (null after), and whether it was cancelled.
    Progress* progress_ = nullptr;
    bool stopped_ = false;
    // Repair's progress, at 'done' of its stretch of the bytes of the file [from, from + span) out of 'of'
    // (false: cancelled).
    bool repairProgress(uint64_t done, uint64_t of, uint64_t from, uint64_t span);

    struct XEntry {        // 16 bytes: documents may hold millions
        uint64_t off = 0;  // file offset, or the object stream's number
        uint32_t idx = 0;  // index inside the object stream
        uint8_t type = 0;  // 0 free or unknown, 1 at a file offset, 2 inside an object stream, 3 set by an edit
    };
    struct ObjStm {
        explicit ObjStm(std::pmr::memory_resource* r) : data(r) {}
        bool pinned = false;  // an object parsed from it is cached (its strings point into 'data')
        bool walkPool = false;  // 'data' lives in walkPool_
        std::pmr::vector<uint8_t> data;
        std::vector<std::pair<uint32_t, uint32_t>> offs;  // (object number, offset from /First)
        size_t first = 0;
        // Flate data is inflated only as far as its objects reach (with a margin): 'stream' set while more of it
        // remains; an object that runs to the end of 'data' has it inflated further. Earlier buffers are kept
        // while objects parsed from them may point into them.
        const Stream* stream = nullptr;
        std::vector<std::pmr::vector<uint8_t>> retired;
    };
    // Inflates object stream 'os' (whose Flate source is 'src') up to 'limit' bytes into its data; false when the
    // stream is not Flate alone. Sets os->stream when it holds more.
    bool objStmPrefix(ObjStm& os, const Stream* src, size_t limit, bool* damaged);

    bool loadXref(std::string& err);
    bool loadXrefChain(uint64_t first);
    // One section at 'off' (a table with its trailer, or a stream); 'hybridStream': the /XRefStm of a table.
    bool loadXrefSection(uint64_t off, Obj& trailer, bool hybridStream = false);
    // With 'rec', the entries are recorded there and the cross-reference table is left as it is.
    bool loadXrefTable(const uint8_t* p, std::vector<RevisionEntry>* rec = nullptr, const uint8_t* end = nullptr);
    bool loadXrefStream(const Stream* s, std::vector<RevisionEntry>* rec = nullptr);
    bool revisionSection(uint64_t off, Obj& trailer, std::vector<RevisionEntry>& rec, bool hybridStream = false);
    bool repair();
    // Partial sources: missing bytes asked for (counted in misses_), the whole file, the end of the bytes of
    // the object at 'off', the objects reachable from 'from'.
    void want(uint64_t off, uint64_t n);
    void wantAll() { want(0, size_); }
    bool pending(std::string& err);
    void prefetchLinearized();
    uint64_t objectEnd(uint64_t off);
    void reach(const Obj& from, uint32_t page, std::unordered_set<uint32_t>& seen);
    // Calls found(number, offset) for every "num gen obj" header in the file, in file order.
    // 'span': repair's progress over [0, span) of the file's bytes as the scan goes (0: none).
    void scanObjects(const std::function<void(uint32_t, uint64_t)>& found, uint64_t span = 0);
    bool objectHeaderAt(uint64_t off, uint32_t num);
    bool relocateObject(uint32_t num, uint64_t off, uint64_t& at);
    void loadPages();
    bool recoverPages();
    void loadOptionalContent(const Dict* root);
    // Page index entry. 'res' is the /Resources object itself (resKind 1) or the node that holds a direct
    // /Resources dictionary (resKind 2); resKind 0: no resources.
    struct PageEntry {
        RefId page;
        RefId res;
        uint8_t resKind = 0;
        int rotate = 0;
        double box[4];
    };
    struct WalkState;
    // Walks the page tree from w's stack. Lazy (index_): stops once 'until' pages are indexed; returns false
    // if the tree cannot be indexed by reference (a direct node), and the eager walk is used instead.
    bool walkRun(WalkState& w, bool lazy, size_t until);
    void walkPagesEager(const Obj& root);
    bool walkTo(size_t until);  // lazy walk on to 'until' pages (or the end); false once fallen back to eager
    // The entry of page i of a lazily walked tree: walked to, or, in a very large tree far ahead of the walk,
    // found by going down by the nodes' /Count (jumpTo). Null when there is no such page.
    const PageEntry* entryFor(size_t i);
    bool jumpTo(size_t i, PageEntry& out);
    void walkFinish();
    Obj scratchResolve(const Obj& o);
    Obj loadObject(uint32_t num);
    // 'expect': the object number the cross-reference gives for 'off' (checked when not negative).
    Obj parseIndirectAt(uint64_t off, int64_t expect = -1);
    ObjStm* objStm(uint32_t num);
    // Offset from /First of object 'num' (at index 'idx' by the cross-reference) in 'os'; false when absent.
    static bool objStmOffset(const ObjStm& os, uint32_t num, uint32_t idx, uint32_t& off);
    // Whether object 'num' plainly opens an array, read from its first bytes without parsing it.
    bool opensArray(uint32_t num);
    bool setupEncryption(const std::string& password, std::string& err);
    void decryptStrings(Obj& o, uint32_t num, uint32_t gen, int depth = 0);
    void resetCaches();

    std::unique_ptr<ByteSource> source_;
    bool sparse_ = false;                  // opened from a partial source
    uint64_t misses_ = 0;                  // objects or sections found missing (under mu_, or while opening)
    std::vector<uint64_t> bounds_;         // sorted offsets of objects and sections (partial sources)
    std::vector<uint64_t> endstreams_;     // offsets of every "endstream", built on the first damaged length
    size_t endstreamsOf_ = SIZE_MAX;       // the size of the bytes endstreams_ was built from (under mu_)
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    std::pmr::monotonic_buffer_resource arena_;
    std::vector<XEntry> xref_;
    uint64_t startXref_ = 0;  // as the file's last startxref gives it
    bool revisionsBuilt_ = false;
    std::vector<Revision> revisions_;
    // Loaded objects, in blocks allocated on first use: a document may number millions of objects of which a
    // viewer touches few.
    static constexpr size_t kCacheBlock = 4096;
    std::vector<std::unique_ptr<Obj[]>> cache_;
    std::vector<uint8_t> cached_;  // 0 not loaded, 1 loaded, 2 loading (cycle guard)
    Obj& cacheSlot(uint32_t num) {
        auto& b = cache_[num / kCacheBlock];
        if (!b) b = std::make_unique<Obj[]>(kCacheBlock);
        return b[num % kCacheBlock];
    }
    // Object streams decoded during the page walk go to a pool of large blocks, released in one piece afterwards
    // (freed one by one they fragment the heap and the allocator keeps the memory). Declared before objstms_,
    // which must be destroyed first.
    std::unique_ptr<std::pmr::monotonic_buffer_resource> walkPool_;
    bool walking_ = false;               // object streams decoded now go to walkPool_
    std::unique_ptr<WalkState> walk_;    // page tree walk in progress
    size_t countHint_ = 0;               // the page tree's /Count, while the walk is unfinished
    std::unordered_map<size_t, PageEntry> jumped_;  // pages found by jumpTo, ahead of the walk
    std::vector<std::unique_ptr<std::pmr::monotonic_buffer_resource>> keptPools_;
    std::vector<std::unique_ptr<ObjStm>> objstms_;
    std::vector<int32_t> objstmIndex_;
    Obj trailer_;
    bool repaired_ = false;
    std::unique_ptr<StandardSecurity> security_;
    bool attachmentsLocked_ = false;
    // Attachments: their method, and while locked the parameters to authenticate with later.
    uint8_t effMethod_ = 0;
    struct LockedParams;
    std::unique_ptr<LockedParams> lockedParams_;
    mutable std::mutex embeddedMu_;
    std::unordered_set<uint32_t> embeddedNums_;  // object numbers of attached file streams (noteFileSpec)
    bool isEmbeddedFile(const Stream* s) const;
    bool decodeWith(const Stream* s, std::vector<uint8_t>& out, bool stopAtImageFilters, bool* damaged,
                    const StandardSecurity* sec, int method, size_t limit = kMaxDecoded);
    uint32_t encryptNum_ = 0;
    Obj encryptDict_, encryptId_;  // the encryption dictionary's object, which is never decrypted
    std::vector<PageEntry> index_;
    std::vector<Page> eager_;  // used instead of index_ when the tree has direct (unreferenced) nodes
    std::unordered_map<uint32_t, int> pageOfRef_;      // built by pageIndex
    std::unordered_map<const Dict*, int> pageOfDict_;  // built by pageIndex
    bool pageMapBuilt_ = false;
    std::pmr::memory_resource* parse_ = &arena_;  // where parsed objects go: the arena, or a page-walk scratch
    std::unordered_set<uint32_t> ocOff_, ocOn_;
    bool ocBaseOff_ = false;
    std::unordered_map<uint32_t, bool> ocAuto_[3];  // per intent: group -> on, from the default configuration
    // Inline and synthetic streams by a hash of what makes them; a hit counts only when those bytes match.
    struct Interned {
        const Stream* s;
        const uint8_t* dict;  // the dictionary's bytes (a document-lifetime copy)
        size_t dictLen;
        const Dict* res;      // the resources a named colour space was looked up in (inline images)
        bool synthetic;
    };
    std::unordered_multimap<uint64_t, Interned> inline_;
    std::map<std::tuple<const Stream*, std::string, const Obj*>, const Stream*> withEntry_;
    std::recursive_mutex mu_;
    std::atomic<uint32_t> repairs_[kRepairKinds]{};
    std::mutex repairMu_;  // guards repairSeen_ only
    std::unordered_set<uint64_t> repairSeen_;
    bool scanned_ = false;  // scanIndex_ built (by relocateObject)
    std::vector<std::pair<uint32_t, uint64_t>> scanIndex_;  // (object number, header offset), sorted
    std::unordered_map<uint32_t, Obj> edits_;          // values set by edits
    std::unordered_map<uint32_t, XEntry> replaced_;    // the file's entries of objects set by edits
    std::vector<uint32_t> unsaved_;
    uint32_t nextNum_ = 0;
    uint32_t saves_ = 0;
    bool recording_ = false;
    std::vector<Prior> step_;
    std::unordered_set<uint32_t> stepNums_;
    Prior capture(uint32_t num);
    void put(uint32_t num, const Obj& value);
};

}  // namespace leyenda
