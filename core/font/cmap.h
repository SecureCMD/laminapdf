// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMaps (PDF 32000-1 9.7.5, 9.10.3): codespace ranges, code -> CID and code -> Unicode mappings.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace leyenda {

class CMap {
public:
    // Parses a CMap program. Unknown operators are skipped; returns false when nothing usable was found.
    bool parse(const uint8_t* p, size_t n);
    // The two-byte Identity-H / Identity-V mapping.
    static CMap identity(bool vertical = false);

    // Splits the next character code off a string: returns the bytes it takes (at least 1 while n > 0).
    size_t next(const uint8_t* p, size_t n, uint32_t& code) const;
    bool hasCodespace() const { return !spaces_.empty() || (parent_ && parent_->hasCodespace()); }
    bool hasCid() const { return !cidSingle_.empty() || !cidRanges_.empty() || (parent_ && parent_->hasCid()); }
    bool hasUnicode() const { return !uniSingle_.empty() || !uniRanges_.empty() || (parent_ && parent_->hasUnicode()); }
    bool vertical() const { return vertical_; }
    const std::string& useCMap() const { return use_; }
    // The CMap named by usecmap: codes this one does not map (and its codespace, when it has none) come from it.
    void setParent(std::shared_ptr<const CMap> parent) { parent_ = std::move(parent); }
    // CID of a code; 'found' says whether a CID mapping covered it. Else the CID of its notdef mapping, or 0
    // (ISO 32000-1 9.7.6.3).
    uint32_t cid(uint32_t code, bool* found = nullptr) const;
    // UTF-32 of a code into out (up to cap); returns the count, 0 when unmapped.
    int unicode(uint32_t code, char32_t* out, int cap) const;

private:
    struct Space { uint8_t n; uint8_t lo[4], hi[4]; };
    struct CidRange { uint32_t lo, hi, cid; };
    struct UniRange { uint32_t lo, hi; std::u32string base; };  // last char increments
    std::vector<Space> spaces_;
    std::unordered_map<uint32_t, uint32_t> cidSingle_;
    std::vector<CidRange> cidRanges_;
    std::unordered_map<uint32_t, uint32_t> notdefSingle_;  // notdefchar / notdefrange: the CID of codes unmapped
    std::vector<CidRange> notdefRanges_;
    std::unordered_map<uint32_t, std::u32string> uniSingle_;
    std::vector<UniRange> uniRanges_;
    std::string use_;
    std::shared_ptr<const CMap> parent_;
    bool vertical_ = false;
    size_t minLen_ = 1;
    void addSpace(const std::string& lo, const std::string& hi);
    bool notdefCid(uint32_t code, uint32_t& cid) const;
};

// UTF-16BE bytes (a ToUnicode destination) to UTF-32.
std::u32string utf16beToUtf32(const std::string& b);

}  // namespace leyenda
