// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// ASN.1 encodings (ITU-T X.690): a reader for DER and BER, and a DER writer.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace leyenda::der {

using Bytes = std::vector<uint8_t>;

// Identifier octets of the tags used here; context tags are kContext | n, with kConstructed when they hold
// other elements.
inline constexpr uint32_t kBoolean = 0x01;
inline constexpr uint32_t kInteger = 0x02;
inline constexpr uint32_t kBitString = 0x03;
inline constexpr uint32_t kOctetString = 0x04;
inline constexpr uint32_t kNull = 0x05;
inline constexpr uint32_t kOid = 0x06;
inline constexpr uint32_t kEnumerated = 0x0a;
inline constexpr uint32_t kUtf8String = 0x0c;
inline constexpr uint32_t kPrintableString = 0x13;
inline constexpr uint32_t kT61String = 0x14;
inline constexpr uint32_t kIa5String = 0x16;
inline constexpr uint32_t kUtcTime = 0x17;
inline constexpr uint32_t kGeneralizedTime = 0x18;
inline constexpr uint32_t kVisibleString = 0x1a;
inline constexpr uint32_t kUniversalString = 0x1c;
inline constexpr uint32_t kBmpString = 0x1e;
inline constexpr uint32_t kSequence = 0x30;
inline constexpr uint32_t kSet = 0x31;
inline constexpr uint32_t kConstructed = 0x20;
inline constexpr uint32_t kContext = 0x80;

// A context-specific tag: [n] IMPLICIT primitive, or constructed for [n] EXPLICIT and implicit SEQUENCE/SET.
constexpr uint32_t context(uint32_t n, bool constructed) {
    return n < 31 ? (kContext | (constructed ? kConstructed : 0) | n)
                  : ((kContext | (constructed ? kConstructed : 0) | 0x1f) << 24 | n);
}

// One element. The tag is the first identifier octet for tag numbers under 31; for larger numbers it is that
// octet (its low five bits all set) in the top byte, with the number below.
struct Tlv {
    uint32_t tag = 0;
    const uint8_t* start = nullptr;  // the identifier octets
    const uint8_t* v = nullptr;      // contents
    const uint8_t* ve = nullptr;     // end of the contents
    const uint8_t* next = nullptr;   // after the element (after its end-of-contents marker when indefinite)
    bool indefinite = false;

    size_t size() const { return size_t(ve - v); }
    bool constructed() const { return (tag > 0xff ? tag >> 24 : tag) & kConstructed; }
    std::string_view contents() const { return {reinterpret_cast<const char*>(v), size()}; }
    // The whole element as encoded: identifier, length and contents.
    std::string_view encoding() const { return {reinterpret_cast<const char*>(start), size_t(next - start)}; }
    Bytes encodingBytes() const { return Bytes(start, next); }
    bool sameEncoding(const Tlv& o) const { return encoding() == o.encoding(); }
};

// Reads one element from [p, e). With strict, only DER is accepted: definite lengths in their shortest form.
// Lengths beyond what is left and nesting deeper than 64 fail.
bool read(const uint8_t* p, const uint8_t* e, Tlv& out, bool strict = false);
bool read(std::string_view s, Tlv& out, bool strict = false);
bool read(const Bytes& b, Tlv& out, bool strict = false);

// The elements inside a constructed element, in order; stops at the first that cannot be read (ok() then false).
class Children {
public:
    explicit Children(const Tlv& parent, bool strict = false);
    // The next element, if any; false at the end or on damage.
    bool next(Tlv& out);
    bool ok() const { return ok_; }
    bool atEnd() const { return p_ >= e_; }

private:
    const uint8_t* p_;
    const uint8_t* e_;
    bool strict_, ok_ = true;
};
std::vector<Tlv> children(const Tlv& parent, bool strict = false);

// Values. Each returns false when the element is not of that type or is malformed.
bool toBool(const Tlv& t, bool& out);
bool toInt(const Tlv& t, int64_t& out);  // INTEGER or ENUMERATED that fits
// The two's complement bytes of an INTEGER, leading zero and sign bytes kept as encoded.
bool toIntBytes(const Tlv& t, std::string_view& out);
bool toOid(const Tlv& t, std::string& dotted);
// A BIT STRING's bytes and the count of unused bits in its last byte.
bool toBits(const Tlv& t, std::string_view& bytes, int& unused);
bool toOctets(const Tlv& t, std::string_view& out);  // primitive OCTET STRING
// Character strings as UTF-8: UTF8String, PrintableString, IA5String, VisibleString, T61String (read as Latin-1),
// BMPString and UniversalString.
bool toText(const Tlv& t, std::string& out);
// UTCTime or GeneralizedTime as seconds since 1970-01-01 00:00:00 UTC; fractions dropped, offsets applied.
bool toTime(const Tlv& t, int64_t& out);

// The encoding of a dotted OID's contents (without tag and length); empty when it is not a valid OID.
Bytes oidContents(std::string_view dotted);
// The DER form of an element read as BER: definite lengths, indefinite and long-form lengths shortened.
// Constructed strings and other BER-only forms inside are copied as they are.
Bytes canonical(const Tlv& t);

// Calendar conversions (proleptic Gregorian, UTC).
int64_t secondsFromCivil(int year, int month, int day, int hour, int minute, int second);
void civilFromSeconds(int64_t t, int& year, int& month, int& day, int& hour, int& minute, int& second);

// A DER writer. Constructed elements are opened with begin() and closed with end(), which writes their length.
class Writer {
public:
    size_t begin(uint32_t tag);
    void end(size_t mark);
    // Closes a SET OF: its elements sorted by their encodings, as DER requires.
    void endSetOf(size_t mark);

    void boolean(bool v);
    void integer(int64_t v);
    // An unsigned big-endian magnitude as an INTEGER: leading zeros dropped, a zero byte added when the top bit is set.
    void integerUnsigned(const uint8_t* p, size_t n);
    void oid(std::string_view dotted);
    void null();
    void octets(const uint8_t* p, size_t n, uint32_t tag = kOctetString);
    void octets(std::string_view s, uint32_t tag = kOctetString) {
        octets(reinterpret_cast<const uint8_t*>(s.data()), s.size(), tag);
    }
    void bits(const uint8_t* p, size_t n, int unused = 0);
    void utf8(std::string_view s) { octets(s, kUtf8String); }
    void printable(std::string_view s) { octets(s, kPrintableString); }
    void ia5(std::string_view s) { octets(s, kIa5String); }
    void utcTime(int64_t t);
    void generalizedTime(int64_t t);
    // A time as RFC 5280 asks: UTCTime through 2049, GeneralizedTime after.
    void time(int64_t t);
    // An element already encoded.
    void raw(const uint8_t* p, size_t n) { out_.insert(out_.end(), p, p + n); }
    void raw(std::string_view s) { raw(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
    void raw(const Bytes& b) { raw(b.data(), b.size()); }

    const Bytes& bytes() const { return out_; }
    Bytes take() { return std::move(out_); }

private:
    void tag(uint32_t t);
    void length(size_t n);
    Bytes out_;
};

}  // namespace leyenda::der
