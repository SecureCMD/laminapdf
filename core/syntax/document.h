// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A PDF document: cross-reference loading (tables, streams, hybrid files, incremental updates), repair of
// damaged files, lazy object loading, decryption, stream decoding and the page tree.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "io/byte_source.h"
#include "syntax/object.h"

namespace lamina {

class StandardSecurity;

struct Page {
    const Dict* dict = nullptr;
    const Dict* resources = nullptr;   // inherited
    double box[4] = {0, 0, 612, 792};  // CropBox when present, else the (inherited) MediaBox
    int rotate = 0;                    // inherited /Rotate, as written in the file
};

class Document {
public:
    // Opens a document from 'source'. 'password' is the user or owner password of an encrypted file (the
    // empty password is always tried). Returns null and sets 'err' on failure.
    static std::unique_ptr<Document> open(std::unique_ptr<ByteSource> source, std::string& err,
                                          const std::string& password = "");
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

    // Decrypts and runs the stream's filter chain. With 'stopAtImageFilters', decoding stops before the first
    // image codec that is not handled here (DCT, JPX) and returns the data still encoded with it; otherwise
    // such a filter is an error. CCITT and JBIG2 are decoded here.
    bool decode(const Stream* s, std::vector<uint8_t>& out, bool stopAtImageFilters = true);

    const std::vector<Page>& pages() const { return pages_; }
    bool encrypted() const { return security_ != nullptr; }
    bool repaired() const { return repaired_; }
    size_t fileSize() const { return size_; }
    size_t objectCount() const { return xref_.size(); }
    const Obj& trailer() const { return trailer_; }
    // Optional content default configuration (/OCProperties /D): whether an OCG starts hidden.
    bool ocgHiddenByDefault(uint32_t num) const { return ocBaseOff_ ? !ocOn_.count(num) : ocOff_.count(num) != 0; }
    std::pmr::memory_resource* arena() { return &arena_; }
    // An inline image (BI ... ID data EI) as a document-lifetime image stream: abbreviated keys expanded,
    // named colour spaces resolved through 'res', bytes copied. Identical images are interned.
    const Stream* internInline(const uint8_t* dictBeg, const uint8_t* dictEnd, const uint8_t* data, size_t len,
                               const Dict* res);

private:
    Document();
    bool load(std::string& err, const std::string& password);

    struct XEntry {
        uint8_t type = 0;  // 0 free or unknown, 1 at a file offset, 2 inside an object stream
        uint32_t gen = 0;
        uint64_t off = 0;  // file offset, or the object stream's number
        uint32_t idx = 0;  // index inside the object stream
    };
    struct ObjStm {
        std::vector<uint8_t> data;
        std::vector<std::pair<uint32_t, uint32_t>> offs;  // (object number, offset from /First)
        size_t first = 0;
    };

    bool loadXref(std::string& err);
    bool loadXrefAt(uint64_t off, int depth);
    bool loadXrefTable(const uint8_t* p);
    bool loadXrefStream(const Stream* s);
    bool repair();
    void loadPages();
    void loadOptionalContent(const Dict* root);
    void walkPages(const Obj& node, const Dict* res, const double* box, int rot, int depth);
    Obj loadObject(uint32_t num);
    Obj parseIndirectAt(uint64_t off);
    ObjStm* objStm(uint32_t num);
    bool setupEncryption(const std::string& password, std::string& err);
    void decryptStrings(Obj& o, uint32_t num, uint32_t gen, int depth = 0);
    void resetCaches();

    std::unique_ptr<ByteSource> source_;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    std::pmr::monotonic_buffer_resource arena_;
    std::vector<XEntry> xref_;
    std::vector<Obj> cache_;
    std::vector<uint8_t> cached_;  // 0 not loaded, 1 loaded, 2 loading (cycle guard)
    std::vector<std::unique_ptr<ObjStm>> objstms_;
    std::vector<int32_t> objstmIndex_;
    Obj trailer_;
    bool repaired_ = false;
    std::unique_ptr<StandardSecurity> security_;
    uint32_t encryptNum_ = 0;  // the encryption dictionary's object, which is never decrypted
    std::vector<Page> pages_;
    std::unordered_set<const Dict*> walking_;  // page tree nodes on the current path
    std::unordered_set<uint32_t> ocOff_, ocOn_;
    bool ocBaseOff_ = false;
    std::unordered_map<uint64_t, const Stream*> inline_;
    std::recursive_mutex mu_;
};

}  // namespace lamina
