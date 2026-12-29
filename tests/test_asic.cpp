// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// ZIP archives and signature containers (ASiC-S, ASiC-E): reading, limits, and the checks of their signatures.
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "fixtures/asic_container.inc"
#include "fixtures/sign_pki.inc"
#include "io/zip.h"
#include "sign/asic.h"
#include "sign/cms.h"
#include "sign/tsp.h"

using namespace leyenda;

#define REQUIRE(cond)                       \
    do {                                    \
        const bool required_ = bool(cond);  \
        CHECK(required_);                   \
        if (!required_) return;             \
    } while (0)

namespace {

template <size_t N>
std::string str(const unsigned char (&a)[N]) {
    return std::string(reinterpret_cast<const char*>(a), N);
}
const uint8_t* u8(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }

struct File {
    std::string name, bytes;
    bool compress = true;
};

// A container: the mimetype entry first and stored (unless 'mimetype' is empty), then the files.
std::string container(const std::string& mimetype, const std::vector<File>& files) {
    zip::Writer w;
    if (!mimetype.empty()) w.add("mimetype", mimetype, false);
    for (const File& f : files) w.add(f.name, f.bytes, f.compress);
    return w.finish();
}

void put16(std::string& s, size_t at, uint16_t v) {
    s[at] = char(v & 0xff);
    s[at + 1] = char(v >> 8);
}
void put32(std::string& s, size_t at, uint32_t v) {
    put16(s, at, uint16_t(v & 0xffff));
    put16(s, at + 2, uint16_t(v >> 16));
}
// The offset of the n-th record with that signature ("PK\1\2" central, "PK\3\4" local).
size_t record(const std::string& z, const char* sig, int n = 0) {
    size_t at = 0;
    for (int i = 0; i <= n; ++i) {
        at = z.find(sig, i ? at + 4 : 0);
        if (at == std::string::npos) return at;
    }
    return at;
}

bool readsAs(const std::string& z, std::string& error, const zip::Limits& l = {}) {
    zip::Archive a;
    return zip::read(u8(z), z.size(), a, error, l);
}

uint32_t crc32Of(const std::string& s) {
    uint32_t c = 0xffffffffu;
    for (unsigned char b : s) {
        c ^= b;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

// One stored entry written by hand: with a data descriptor (sizes and CRC only after the data), or with ZIP64
// sizes, offsets and end records.
std::string handZip(const std::string& name, const std::string& data, bool descriptor, bool zip64) {
    std::string z;
    auto p16 = [&](uint16_t v) { z += char(v & 0xff), z += char(v >> 8); };
    auto p32 = [&](uint32_t v) { p16(uint16_t(v & 0xffff)), p16(uint16_t(v >> 16)); };
    auto p64 = [&](uint64_t v) { p32(uint32_t(v)), p32(uint32_t(v >> 32)); };
    const uint32_t crc = crc32Of(data);
    const uint32_t n = uint32_t(data.size());
    p32(0x04034b50);
    p16(zip64 ? 45 : 20);
    p16(descriptor ? 8 : 0);
    p16(0);
    p16(0);
    p16(0x21);
    p32(descriptor ? 0 : crc);
    p32(descriptor ? 0 : zip64 ? 0xffffffffu : n);
    p32(descriptor ? 0 : zip64 ? 0xffffffffu : n);
    p16(uint16_t(name.size()));
    p16(zip64 ? 20 : 0);
    z += name;
    if (zip64) {
        p16(1), p16(16), p64(n), p64(n);
    }
    z += data;
    if (descriptor) {
        p32(0x08074b50), p32(crc), p32(n), p32(n);
    }
    const uint32_t cd = uint32_t(z.size());
    p32(0x02014b50);
    p16(zip64 ? 45 : 20);
    p16(zip64 ? 45 : 20);
    p16(descriptor ? 8 : 0);
    p16(0);
    p16(0);
    p16(0x21);
    p32(crc);
    p32(zip64 ? 0xffffffffu : n);
    p32(zip64 ? 0xffffffffu : n);
    p16(uint16_t(name.size()));
    p16(zip64 ? 28 : 0);
    p16(0), p16(0), p16(0);
    p32(0);
    p32(zip64 ? 0xffffffffu : 0);
    z += name;
    if (zip64) {
        p16(1), p16(24), p64(n), p64(n), p64(0);
    }
    const uint32_t cdSize = uint32_t(z.size()) - cd;
    if (zip64) {
        const uint64_t rec = z.size();
        p32(0x06064b50), p64(44), p16(45), p16(45), p32(0), p32(0), p64(1), p64(1), p64(cdSize), p64(cd);
        p32(0x07064b50), p32(0), p64(rec), p32(1);
    }
    p32(0x06054b50);
    p16(0), p16(0);
    p16(zip64 ? 0xffff : 1), p16(zip64 ? 0xffff : 1);
    p32(zip64 ? 0xffffffffu : cdSize);
    p32(zip64 ? 0xffffffffu : cd);
    p16(0);
    return z;
}

// The ASiC-E container of the fixtures: a PDF and a text file, two manifests signed in parallel (the first
// signature with a signature time-stamp), a manifest with a time-stamp token, and an archive manifest.
std::vector<File> asicEFiles() {
    const std::string s1 = str(kAsicSignature1);
    const cms::Attribute ts{std::string(cms::oid::kSignatureTimeStamp), {der::Bytes(std::begin(kAsicSignature1Timestamp), std::end(kAsicSignature1Timestamp))}};
    const der::Bytes s1ts = cms::addUnsignedAttribute(u8(s1), s1.size(), ts);
    return {
        {"document.pdf", str(kAsicPdf)},
        {"notes.txt", str(kAsicNotes)},
        {"META-INF/ASiCManifest001.xml", str(kAsicManifest1)},
        {"META-INF/signature001.p7s", std::string(s1ts.begin(), s1ts.end())},
        {"META-INF/ASiCManifest002.xml", str(kAsicManifest2)},
        {"META-INF/signature002.p7s", str(kAsicSignature2)},
        {"META-INF/ASiCManifest003.xml", str(kAsicManifest3)},
        {"META-INF/timestamp003.tst", str(kAsicTimestamp3)},
        {"META-INF/ASiCArchiveManifest.xml", str(kAsicArchiveManifest)},
        {"META-INF/timestamp004.tst", str(kAsicTimestamp4)},
    };
}

const asic::Signature* signatureNamed(const asic::Container& c, const std::string& name) {
    for (const auto& s : c.signatures)
        if (s.name == name) return &s;
    return nullptr;
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// The SHA-256 of kAsicNotes, base64.
constexpr const char* kAsicNotesSha256 = "cOW+nmks8/ahU91HiZ/id3M+z44Cyo6e4KHx0pykz6k=";

}  // namespace

TEST_CASE("zip: written and read back; stored mimetype first, other entries deflated, entries copied") {
    const std::string big(20000, 'a');
    const std::string z = container(std::string(asic::kMimeAsicE), {{"a.txt", big}, {"dir/b.bin", "xyz"}});
    zip::Archive a;
    std::string error;
    REQUIRE(zip::read(u8(z), z.size(), a, error));
    REQUIRE(a.entries.size() == 3);
    CHECK(a.entries[0].name == "mimetype" && a.entries[0].method == 0 && a.entries[0].headerOffset == 0);
    CHECK(z.compare(30, 8, "mimetype") == 0 && z.compare(38, asic::kMimeAsicE.size(), asic::kMimeAsicE) == 0);
    CHECK(a.entries[1].method == 8 && a.entries[1].compressedSize < 1000 && a.entries[1].size == big.size());
    CHECK(a.entries[2].method == 0);  // deflating three bytes does not make them smaller
    CHECK(a.find("dir/b.bin") == 2 && a.find("b.bin") == -1);
    std::string out;
    CHECK(zip::extract(u8(z), z.size(), a.entries[1], out, error) && out == big);
    CHECK(zip::extract(u8(z), z.size(), a.entries[2], out, error) && out == "xyz");

    // entries copied into a new archive keep their stored bytes; a new one is added after them
    zip::Writer w;
    for (const zip::Entry& e : a.entries) CHECK(w.copy(u8(z), z.size(), e));
    w.add("META-INF/new.txt", "new", true);
    const std::string z2 = w.finish();
    zip::Archive a2;
    REQUIRE(zip::read(u8(z2), z2.size(), a2, error));
    REQUIRE(a2.entries.size() == 4);
    for (size_t i = 0; i < 3; ++i) {
        CHECK(a2.entries[i].crc == a.entries[i].crc && a2.entries[i].compressedSize == a.entries[i].compressedSize);
        CHECK(z2.compare(a2.entries[i].dataOffset, a2.entries[i].compressedSize, z, a.entries[i].dataOffset,
                         a.entries[i].compressedSize) == 0);
    }
    CHECK(zip::extract(u8(z2), z2.size(), a2.entries[3], out, error) && out == "new");

    // a data descriptor after stored data, and ZIP64 sizes and end records
    for (int k = 0; k < 2; ++k) {
        const std::string h = handZip("x.txt", "hand written", k == 0, k == 1);
        zip::Archive ah;
        REQUIRE(zip::read(u8(h), h.size(), ah, error));
        CHECK(ah.entries.size() == 1 && ah.zip64 == (k == 1));
        CHECK(zip::extract(u8(h), h.size(), ah.entries[0], out, error) && out == "hand written");
    }
    // a descriptor whose CRC is not the central directory's
    std::string h = handZip("x.txt", "hand written", true, false);
    h[30 + 5 + 12 + 4] ^= 1;
    CHECK(!readsAs(h, error) && has(error, "descriptor"));
}

TEST_CASE("zip: unsafe names, duplicates, encryption, bombs, damage and limits are refused") {
    std::string error;
    for (const char* name : {"../evil.txt", "a/../../b", "/etc/passwd", "a\\b.txt", "C:evil", "a//b", "./a", "a/./b"}) {
        const std::string z = container("", {{name, "x"}});
        CHECK_MSG(!readsAs(z, error) && has(error, "safe relative path"), name);
    }
    CHECK(!readsAs(container("", {{"a.txt", "1"}, {"a.txt", "2"}}), error) && has(error, "same name"));

    // encrypted: the flag set in the local header and the central directory
    std::string enc = container("", {{"a.txt", "secret"}});
    enc[record(enc, "PK\3\4") + 6] |= 1;
    enc[record(enc, "PK\1\2") + 8] |= 1;
    CHECK(!readsAs(enc, error) && has(error, "encrypted"));

    // a bomb: four megabytes of zeros deflated far beyond the ratio allowed
    const std::string bomb = container("", {{"zeros.bin", std::string(size_t(4) << 20, '\0')}});
    CHECK(!readsAs(bomb, error) && has(error, "ratio"));
    zip::Limits loose;
    loose.maxRatio = 0;
    CHECK(readsAs(bomb, error, loose));
    zip::Limits tight;
    tight.maxEntrySize = 1000;
    CHECK(!readsAs(container("", {{"a", std::string(1001, 'x'), false}}), error, tight) && has(error, "too large"));
    tight = zip::Limits();
    tight.maxTotalSize = 1500;
    CHECK(!readsAs(container("", {{"a", std::string(1000, 'x'), false}, {"b", std::string(1000, 'y'), false}}), error, tight));
    tight = zip::Limits();
    tight.maxEntries = 2;
    CHECK(!readsAs(container("", {{"a", "1"}, {"b", "2"}, {"c", "3"}}), error, tight) && has(error, "too many"));

    // sizes that lie: an uncompressed size smaller than the data inflates to, a CRC that does not match
    const std::string text(5000, 'q');
    std::string lie = container("", {{"a.txt", text}});
    zip::Archive a;
    REQUIRE(zip::read(u8(lie), lie.size(), a, error));
    put32(lie, record(lie, "PK\3\4") + 22, 4000);
    put32(lie, record(lie, "PK\1\2") + 24, 4000);
    REQUIRE(zip::read(u8(lie), lie.size(), a, error));
    std::string out;
    CHECK(!zip::extract(u8(lie), lie.size(), a.entries[0], out, error) && has(error, "another size") && out.empty());
    std::string badCrc = container("", {{"a.txt", text}});
    put32(badCrc, record(badCrc, "PK\3\4") + 14, 1234);
    put32(badCrc, record(badCrc, "PK\1\2") + 16, 1234);
    REQUIRE(zip::read(u8(badCrc), badCrc.size(), a, error));
    CHECK(!zip::extract(u8(badCrc), badCrc.size(), a.entries[0], out, error) && has(error, "CRC"));

    // the local header disagrees with the central directory: another size, another name
    std::string other = container("", {{"a.txt", "abc", false}});
    put32(other, record(other, "PK\3\4") + 18, 2);
    CHECK(!readsAs(other, error) && has(error, "disagrees"));
    other = container("", {{"a.txt", "abc", false}});
    other[record(other, "PK\3\4") + 30] = 'b';
    CHECK(!readsAs(other, error) && has(error, "names another"));

    // an entry whose local header lies inside another entry's data
    const std::string inner = container("", {{"b.txt", "abc", false}});
    const std::string innerLocal = inner.substr(0, 30 + 5 + 3);
    std::string twice = container("", {{"a.bin", innerLocal, false}, {"b.txt", "abc", false}});
    REQUIRE(readsAs(twice, error));
    put32(twice, record(twice, "PK\1\2", 1) + 42, 30 + 5);
    CHECK(!readsAs(twice, error) && has(error, "overlap"));

    // cut, empty, not a ZIP, offsets past the end
    const std::string good = container("", {{"a.txt", "abc"}});
    for (size_t n : {size_t(0), size_t(10), good.size() / 2, good.size() - 1})
        CHECK(!readsAs(good.substr(0, n), error));
    CHECK(!readsAs("%PDF-1.7 not a zip at all, not even close to one", error));
    std::string past = good;
    put32(past, past.size() - 6, 0x7fffffff);
    CHECK(!readsAs(past, error));
    // every byte changed in turn: never a crash, and what reads still extracts within its sizes
    const std::string sample = container(std::string(asic::kMimeAsicS), {{"a.txt", text}, {"META-INF/signature.p7s", "x"}});
    for (size_t i = 0; i < sample.size(); i += 3) {
        std::string m = sample;
        m[i] = char(m[i] ^ 0x5a);
        zip::Archive am;
        if (!zip::read(u8(m), m.size(), am, error)) continue;
        for (const zip::Entry& e : am.entries) {
            if (zip::extract(u8(m), m.size(), e, out, error)) CHECK(out.size() == e.size);
        }
    }
}

// 'z' with 'n' bytes put before 'at' (an offset before the central directory), and the offsets of the central
// directory and of the local headers from 'at' on moved to match.
std::string insertBytes(std::string z, size_t at, const std::string& bytes) {
    const size_t end = z.rfind("PK\5\6");
    const uint32_t cd = uint32_t(uint8_t(z[end + 16])) | uint32_t(uint8_t(z[end + 17])) << 8 |
                        uint32_t(uint8_t(z[end + 18])) << 16 | uint32_t(uint8_t(z[end + 19])) << 24;
    const auto u32at = [&](size_t k) {
        return uint32_t(uint8_t(z[k])) | uint32_t(uint8_t(z[k + 1])) << 8 | uint32_t(uint8_t(z[k + 2])) << 16 |
               uint32_t(uint8_t(z[k + 3])) << 24;
    };
    for (size_t c = z.find("PK\1\2", cd); c != std::string::npos && c < end; c = z.find("PK\1\2", c + 4))
        if (u32at(c + 42) >= at) put32(z, c + 42, uint32_t(u32at(c + 42) + bytes.size()));
    put32(z, end + 16, uint32_t(cd + bytes.size()));
    z.insert(at, bytes);
    return z;
}

TEST_CASE("zip: names in code page 437 or UTF-8, and every byte belongs to an entry both views agree on") {
    std::string error;
    zip::Archive a;
    // a name without the UTF-8 flag that is not UTF-8 is code page 437: 0x82 is e acute, 0xe1 sharp s
    std::string z = container("", {{"xAx-B.txt", "abc", false}});
    for (const char* sig : {"PK\3\4", "PK\1\2"}) {
        const size_t r = record(z, sig);
        const size_t name = r + (sig[2] == 3 ? 30 : 46);
        z[name + 1] = char(0x82);
        z[name + 4] = char(0xe1);
    }
    REQUIRE(zip::read(u8(z), z.size(), a, error));
    CHECK(a.entries[0].name == "x\xc3\xa9x-\xc3\x9f.txt" && zip::validUtf8(a.entries[0].name));
    // a name without the UTF-8 flag that is well-formed UTF-8 is taken as UTF-8
    {
        std::string u = container("", {{"cAfE.txt", "abc", false}});
        for (const char* sig : {"PK\3\4", "PK\1\2"}) {
            const size_t name = record(u, sig) + (sig[2] == 3 ? 30 : 46);
            u.replace(name, 8, "caf\xc3\xa9.txt", 9);
            put16(u, record(u, sig) + (sig[2] == 3 ? 26 : 28), 9);
            CHECK(!(u[record(u, sig) + (sig[2] == 3 ? 7 : 9)] & 0x08));
        }
        // the central directory moved by one byte
        put32(u, u.size() - 6, uint32_t(record(u, "PK\1\2")));
        put32(u, u.size() - 10, uint32_t(u.size() - 22 - record(u, "PK\1\2")));
        REQUIRE(zip::read(u8(u), u.size(), a, error));
        CHECK(a.entries[0].name == "caf\xc3\xa9.txt");
    }
    // flagged UTF-8 but not UTF-8; the flag in one header only
    std::string flagged = z;
    flagged[record(flagged, "PK\3\4") + 7] |= 0x08;
    flagged[record(flagged, "PK\1\2") + 9] |= 0x08;
    CHECK(!readsAs(flagged, error) && has(error, "not valid UTF-8"));
    std::string one = container("", {{"\xc3\xa9t\xc3\xa9.txt", "abc", false}});
    REQUIRE(readsAs(one, error));
    one[record(one, "PK\3\4") + 7] &= ~0x08;
    CHECK(!readsAs(one, error) && has(error, "disagrees"));
    CHECK(zip::repairUtf8("a\xff" "b\xc3") == "a\xef\xbf\xbd" "b\xef\xbf\xbd" && zip::validUtf8("\xf0\x9f\x98\x80"));
    CHECK(!zip::validUtf8("\xc0\xaf") && !zip::validUtf8("\xed\xa0\x80") && !zip::validUtf8("\xf4\x90\x80\x80"));

    const std::string good = container("", {{"a.txt", "first", false}, {"b.txt", "second", false}});
    REQUIRE(readsAs(good, error));
    const size_t second = record(good, "PK\3\4", 1), cd = record(good, "PK\1\2");
    // bytes before the first entry, between two entries, before the central directory
    CHECK(!readsAs(insertBytes(good, 0, "JUNK"), error) && has(error, "outside its entries"));
    CHECK(!readsAs(insertBytes(good, second, "JUNK"), error) && has(error, "outside its entries"));
    CHECK(!readsAs(insertBytes(good, cd, "JUNK"), error) && has(error, "outside its entries"));
    // a local entry the central directory does not list, between two entries
    const std::string hidden = container("", {{"evil.txt", "hidden", false}});
    CHECK(!readsAs(insertBytes(good, second, hidden.substr(0, record(hidden, "PK\1\2"))), error) &&
          has(error, "outside its entries"));
    // the same with a name the archive already has
    const std::string twin = container("", {{"b.txt", "forged", false}});
    CHECK(!readsAs(insertBytes(good, second, twin.substr(0, record(twin, "PK\1\2"))), error));
    // a whole archive before another, with or without the offsets moved
    CHECK(!readsAs(hidden + good, error));
    CHECK(!readsAs(insertBytes(good, 0, hidden), error) && has(error, "outside its entries"));
    // an end of central directory record in the archive comment
    std::string commented = good;
    const std::string comment = "note PK\5\6 inside";
    put16(commented, commented.size() - 2, uint16_t(comment.size()));
    CHECK(!readsAs(commented + comment, error) && has(error, "comment"));
    put16(commented, commented.size() - 2, 4);
    CHECK(readsAs(commented + "note", error));
    // bytes in the central directory after its entries
    std::string longer = good;
    const size_t end = longer.rfind("PK\5\6");
    longer.insert(end, 4, '\0');
    put32(longer, end + 4 + 12, uint32_t(end + 4 - cd));
    CHECK(!readsAs(longer, error) && has(error, "past its entries"));
    // a data descriptor with sizes other than the central directory's; a ZIP64 record of another length
    std::string h = handZip("x.txt", "hand written", true, false);
    h[30 + 5 + 12 + 8] ^= 1;
    CHECK(!readsAs(h, error) && has(error, "descriptor"));
    h = handZip("x.txt", "hand written", false, true);
    const size_t rec = h.rfind("PK\6\6");
    put32(h, rec + 4, 52);
    CHECK(!readsAs(h, error) && has(error, "ZIP64"));
}

TEST_CASE("asic: an ASiC-S container with a CAdES signature, its data object changed, and a time-stamp token") {
    const std::string content = str(kPkiContent);
    const std::string z = container(std::string(asic::kMimeAsicS),
                                    {{"content.txt", content}, {"META-INF/signature.p7s", str(kPkiCmsCades)}});
    asic::Container c;
    std::string error;
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Simple && c.mimeType == asic::kMimeAsicS && c.problem.empty());
    REQUIRE(c.objects.size() == 1 && c.signatures.size() == 1);
    CHECK(c.objects[0].name == "content.txt" && c.objects[0].mimeType == "text/plain" && c.objects[0].signatures == 1);
    CHECK(c.mainObject == 0 && c.data[c.objects[0].entry] == content);
    const asic::Signature& s = c.signatures[0];
    CHECK_MSG(s.digest == asic::Verdict::Passed && s.value == asic::Verdict::Passed &&
                  s.signingCertificate == asic::Verdict::Passed && s.problem.empty(),
              s.problem);
    CHECK(s.format == asic::Format::Cades && s.covers == std::vector<int>{0} && s.manifest == -1);
    CHECK(s.references == asic::Verdict::Unchecked && !s.timestamped && s.level == asic::Level::BaselineB);
    CHECK(s.digestAlgorithm == "SHA-256" && s.certificates.size() == 2 && !s.signer.empty());
    CHECK(s.certificates[0] == der::Bytes(std::begin(kPkiLeaf), std::end(kPkiLeaf)));

    // the data object changed: its digest is no longer the one signed
    std::string changed = content;
    changed[0] = 'l';
    const std::string z2 = container(std::string(asic::kMimeAsicS),
                                     {{"content.txt", changed}, {"META-INF/signature.p7s", str(kPkiCmsCades)}});
    REQUIRE(asic::read(u8(z2), z2.size(), "", c, error));
    REQUIRE(c.signatures.size() == 1);
    CHECK(c.signatures[0].digest == asic::Verdict::Failed && c.signatures[0].value == asic::Verdict::Passed);
    CHECK(has(c.signatures[0].problem, "message digest"));

    // a time-stamp token over the data object (META-INF/timestamp.tst)
    tsp::Response resp;
    REQUIRE(tsp::parseResponse(kPkiTsr, sizeof kPkiTsr, resp));
    const std::string token(resp.token.begin(), resp.token.end());
    const std::string z3 =
        container(std::string(asic::kMimeAsicS), {{"content.txt", content}, {"META-INF/timestamp.tst", token}});
    REQUIRE(asic::read(u8(z3), z3.size(), "", c, error));
    REQUIRE(c.signatures.size() == 1);
    const asic::Signature& t = c.signatures[0];
    CHECK(t.format == asic::Format::Timestamp && t.digest == asic::Verdict::Passed);
    CHECK_MSG(t.value == asic::Verdict::Passed && t.signingCertificate != asic::Verdict::Failed, t.problem);
    CHECK(t.hasSigningTime && t.signingTime == resp.info.genTime && !t.signer.empty() && t.level == asic::Level::None);
    const std::string z4 =
        container(std::string(asic::kMimeAsicS), {{"content.txt", changed}, {"META-INF/timestamp.tst", token}});
    REQUIRE(asic::read(u8(z4), z4.size(), "", c, error));
    CHECK(c.signatures.size() == 1 && c.signatures[0].digest == asic::Verdict::Failed &&
          has(c.signatures[0].problem, "imprint"));
}

TEST_CASE("asic: an ASiC-E container with parallel signatures over two manifests, a time-stamp and an archive") {
    const std::string z = container(std::string(asic::kMimeAsicE), asicEFiles());
    asic::Container c;
    std::string error;
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK_MSG(c.kind == asic::Kind::Extended && c.problem.empty(), c.problem);
    REQUIRE(c.objects.size() == 2 && c.manifests.size() == 4 && c.signatures.size() == 4);
    CHECK(c.objects[0].name == "document.pdf" && c.objects[0].mimeType == "application/pdf");
    CHECK(c.objects[1].name == "notes.txt" && c.objects[1].mimeType == "text/plain");
    CHECK(c.objects[0].signatures == 4 && c.objects[1].signatures == 3);
    CHECK(c.mainObject == 0);
    for (const asic::Manifest& m : c.manifests) {
        CHECK_MSG(m.references == asic::Verdict::Passed && m.problem.empty() && m.signature >= 0, m.problem);
        CHECK(m.archive == (m.name == "META-INF/ASiCArchiveManifest.xml"));
    }
    CHECK(c.manifests[3].archive && c.manifests[3].refs.size() == 5 && c.manifests[3].refs[2].object == -1);

    const asic::Signature* s1 = signatureNamed(c, "META-INF/signature001.p7s");
    const asic::Signature* s2 = signatureNamed(c, "META-INF/signature002.p7s");
    const asic::Signature* t3 = signatureNamed(c, "META-INF/timestamp003.tst");
    const asic::Signature* t4 = signatureNamed(c, "META-INF/timestamp004.tst");
    REQUIRE(s1 && s2 && t3 && t4);
    for (const asic::Signature* s : {s1, s2, t3, t4}) {
        CHECK_MSG(s->digest == asic::Verdict::Passed && s->value == asic::Verdict::Passed &&
                      s->signingCertificate == asic::Verdict::Passed && s->references == asic::Verdict::Passed &&
                      s->problem.empty(),
                  s->name + ": " + s->problem);
    }
    CHECK(s1->format == asic::Format::Cades && s1->covers == (std::vector<int>{0, 1}) && s1->manifest == 0);
    CHECK(s1->timestamped && s1->timestamp == asic::Verdict::Passed && s1->timestampTime > 0);
    CHECK(s1->level == asic::Level::BaselineT && s1->hasSigningTime && s1->digestAlgorithm == "SHA-256");
    CHECK(s1->signer == "LeyendaPDF Container Signer One" && s1->certificates.size() == 1);
    CHECK(s2->signer == "LeyendaPDF Container Signer Two" && !s2->timestamped && s2->level == asic::Level::BaselineB);
    CHECK(t3->format == asic::Format::Timestamp && t3->covers == std::vector<int>{0} && t3->hasSigningTime);
    CHECK(t3->signer == "LeyendaPDF Container Time Authority");
    CHECK(t4->manifest == 3 && t4->covers == (std::vector<int>{0, 1}));

    // the same container without its mimetype entry is still ASiC-E (it has manifests)
    std::vector<File> files = asicEFiles();
    const std::string bare = container("", files);
    REQUIRE(asic::read(u8(bare), bare.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Extended && c.mimeType.empty() && c.signatures.size() == 4);
}

TEST_CASE("asic: counter-signatures, evidence records, legacy BDOC and containers without signatures") {
    asic::Container c;
    std::string error;
    const der::Bytes counter(std::begin(kAsicCounterSignature1), std::end(kAsicCounterSignature1));
    auto withCounter = [&](const der::Bytes& value, size_t file) {
        std::vector<File> files = asicEFiles();
        const cms::Attribute a{std::string(cms::oid::kCounterSignature), {value}};
        const der::Bytes d = cms::addUnsignedAttribute(u8(files[file].bytes), files[file].bytes.size(), a);
        files[file].bytes.assign(d.begin(), d.end());
        return container(std::string(asic::kMimeAsicE), files);
    };

    // a counter-signature over the first signature's value: checked over that value, covering no data object
    std::string z = withCounter(counter, 3);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    REQUIRE(c.signatures.size() == 5);
    CHECK(c.signatures[0].name == "META-INF/signature001.p7s" && c.signatures[0].counterSignatureOf == -1);
    const asic::Signature& cs = c.signatures[1];
    CHECK(cs.name == "META-INF/signature001.p7s" && cs.counterSignatureOf == 0 && cs.covers.empty());
    CHECK_MSG(cs.digest == asic::Verdict::Passed && cs.value == asic::Verdict::Passed &&
                  cs.signingCertificate == asic::Verdict::Passed && cs.problem.empty(),
              cs.problem);
    CHECK(cs.level == asic::Level::BaselineB && cs.signer == "LeyendaPDF Container Signer One" && cs.hasSigningTime);
    CHECK(c.signatures[0].digest == asic::Verdict::Passed && c.signatures[0].value == asic::Verdict::Passed);
    CHECK(c.objects[0].signatures == 4 && c.problem.empty());
    // its value changed; the same counter-signature on the second signature, whose value it did not sign
    der::Bytes broken = counter;
    broken[broken.size() - 5] ^= 1;
    z = withCounter(broken, 3);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.signatures[1].counterSignatureOf == 0 && c.signatures[1].value == asic::Verdict::Failed);
    CHECK(c.signatures[0].value == asic::Verdict::Passed);
    z = withCounter(counter, 5);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    const asic::Signature* other = nullptr;
    for (const asic::Signature& g : c.signatures)
        if (g.counterSignatureOf >= 0) other = &g;
    REQUIRE(other);
    CHECK(c.signatures[size_t(other->counterSignatureOf)].name == "META-INF/signature002.p7s");
    CHECK(other->digest == asic::Verdict::Failed && has(other->problem, "message digest"));
    // the signature algorithm names SHA-384 while the digest algorithm is SHA-256: the value fails
    {
        std::vector<File> mixed = asicEFiles();
        std::string& sig = mixed[3].bytes;
        sig = str(kAsicSignature1);
        const std::string ecdsaSha256("\x06\x08\x2a\x86\x48\xce\x3d\x04\x03\x02", 10);
        const size_t at = sig.rfind(ecdsaSha256);  // the signer's, after the certificate's
        REQUIRE(at != std::string::npos && at > sig.size() / 2);
        sig[at + 9] = 0x03;
        z = container(std::string(asic::kMimeAsicE), mixed);
        REQUIRE(asic::read(u8(z), z.size(), "", c, error));
        const asic::Signature* g = signatureNamed(c, "META-INF/signature001.p7s");
        REQUIRE(g);
        CHECK(g->digest == asic::Verdict::Passed && g->value == asic::Verdict::Failed);
        CHECK(has(g->problem, "names another digest than the digest algorithm"));
    }
    // not a SignerInfo
    z = withCounter(der::Bytes{0x30, 0x03, 0x02, 0x01, 0x01}, 3);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.signatures.size() == 5 && has(c.signatures[1].problem, "cannot be read"));

    // evidence records: listed with what their manifest covers, not checked; without a manifest in ASiC-S
    const std::string content = str(kPkiContent);
    const std::string erManifest =
        "<?xml version=\"1.0\"?><ASiCManifest xmlns=\"http://uri.etsi.org/02918/v1.2.1#\">"
        "<SigReference URI=\"META-INF/evidencerecord.ers\"/><DataObjectReference URI=\"notes.txt\">"
        "<DigestMethod xmlns=\"http://www.w3.org/2000/09/xmldsig#\" Algorithm=\"http://www.w3.org/2001/04/xmlenc#sha256\"/>"
        "<DigestValue xmlns=\"http://www.w3.org/2000/09/xmldsig#\">" +
        std::string(kAsicNotesSha256) + "</DigestValue></DataObjectReference></ASiCManifest>";
    std::vector<File> files = {{"document.pdf", str(kAsicPdf)}, {"notes.txt", str(kAsicNotes)},
                               {"META-INF/ASiCEvidenceRecordManifest.xml", erManifest},
                               {"META-INF/evidencerecord.ers", std::string("\x30\x03\x02\x01\x01", 5)}};
    z = container("", files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Extended && c.manifests.size() == 1 && c.manifests[0].evidenceRecord);
    CHECK_MSG(c.manifests[0].references == asic::Verdict::Passed && c.manifests[0].signature == 0, c.manifests[0].problem);
    REQUIRE(c.signatures.size() == 1);
    CHECK(c.signatures[0].format == asic::Format::EvidenceRecord && c.signatures[0].covers == std::vector<int>{1});
    CHECK(c.signatures[0].references == asic::Verdict::Passed && has(c.signatures[0].problem, "not validated"));
    CHECK(c.signatures[0].digest == asic::Verdict::Unchecked && has(c.problem, "document.pdf: not covered"));
    z = container("", {{"content.txt", content}, {"META-INF/evidencerecord.xml", "<EvidenceRecord/>"}});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Simple && c.signatures.size() == 1 && c.signatures[0].covers == std::vector<int>{0});
    CHECK(c.signatures[0].format == asic::Format::EvidenceRecord && c.problem.empty());

    // legacy BDOC: ASiC-E with XAdES and an OpenDocument manifest
    z = container("application/vnd.bdoc-1.0", {{"hello.pdf", str(kAsicPdf)},
                                               {"META-INF/manifest.xml", "<manifest:manifest/>"},
                                               {"META-INF/signatures0.xml", "<a/>"}});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Extended && has(c.problem, "legacy BDOC") && c.mainObject == 0);
    CHECK(c.signatures.size() == 1 && c.signatures[0].format == asic::Format::Xades && c.objects.size() == 1);

    // a manifest under another name with its references misplaced: opened, references noted as missing
    const std::string misplaced =
        "<?xml version=\"1.0\"?><asic:ASiCManifest xmlns:asic=\"http://uri.etsi.org/02918/v1.2.1#\">"
        "<asic:SigReference URI=\"META-INF/signature.p7s\"><asic:DataObjectReference URI=\"content.txt\"/>"
        "</asic:SigReference></asic:ASiCManifest>";
    z = container("text/plain", {{"content.txt", content}, {"META-INF/signature.p7s", str(kPkiCmsCades)},
                                 {"META-INF/ASiCManifestsignature.xml", misplaced}});
    REQUIRE(asic::read(u8(z), z.size(), "x.asice", c, error));
    CHECK(c.kind == asic::Kind::Extended && has(c.problem, "text/plain, not an ASiC type"));
    CHECK(c.manifests.size() == 1 && c.manifests[0].refs.empty() && has(c.manifests[0].problem, "no DataObjectReference"));
    CHECK(c.signatures.size() == 1 && c.signatures[0].covers.empty() && has(c.problem, "content.txt: not covered"));

    // bytes that are not UTF-8: a manifest that is not well-formed, a mimetype repaired
    std::string latin = erManifest;
    latin.replace(latin.find("notes.txt"), 9, "n\xf6tes.txt");
    files[2].bytes = latin;
    z = container("", files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    REQUIRE(c.manifests.size() == 1);
    CHECK(has(c.manifests[0].problem, "not well-formed") && zip::validUtf8(c.manifests[0].problem));
    z = container("text/\xff", {{"content.txt", content}, {"META-INF/signature.p7s", str(kPkiCmsCades)}});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.mimeType == "text/\xef\xbf\xbd" && has(c.problem, "text/\xef\xbf\xbd, not an ASiC type"));
    z = container("text/\xff", {{"content.txt", content}});
    CHECK(!asic::read(u8(z), z.size(), "", c, error) && zip::validUtf8(error) && has(error, "mimetype"));
}

TEST_CASE("asic: changed data objects fail the manifests' references; a changed manifest fails its digest") {
    asic::Container c;
    std::string error;
    std::vector<File> files = asicEFiles();
    files[1].bytes[0] = 'n';  // notes.txt
    std::string z = container(std::string(asic::kMimeAsicE), files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    REQUIRE(c.signatures.size() == 4);
    const asic::Signature* s1 = signatureNamed(c, "META-INF/signature001.p7s");
    const asic::Signature* t3 = signatureNamed(c, "META-INF/timestamp003.tst");
    const asic::Signature* t4 = signatureNamed(c, "META-INF/timestamp004.tst");
    REQUIRE(s1 && t3 && t4);
    // the manifest's own digest and value still hold; one of its references does not
    CHECK(s1->digest == asic::Verdict::Passed && s1->value == asic::Verdict::Passed);
    CHECK(s1->references == asic::Verdict::Failed && has(s1->problem, "references"));
    CHECK(c.manifests[0].references == asic::Verdict::Failed && has(c.manifests[0].problem, "notes.txt"));
    CHECK(c.manifests[0].refs[0].check == asic::Verdict::Passed && c.manifests[0].refs[1].check == asic::Verdict::Failed);
    CHECK(t3->references == asic::Verdict::Passed);  // over the PDF only
    CHECK(t4->references == asic::Verdict::Failed);

    // the second manifest changed: its signature's message digest fails, the value over the attributes holds
    files = asicEFiles();
    files[4].bytes.insert(files[4].bytes.size() - 1, " ");
    z = container(std::string(asic::kMimeAsicE), files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    const asic::Signature* s2 = signatureNamed(c, "META-INF/signature002.p7s");
    REQUIRE(s2);
    CHECK(s2->digest == asic::Verdict::Failed && s2->value == asic::Verdict::Passed && has(s2->problem, "message digest"));
    CHECK(s2->references == asic::Verdict::Passed);
    // the archive manifest covers that manifest: its reference to it fails
    CHECK(signatureNamed(c, "META-INF/timestamp004.tst")->references == asic::Verdict::Failed);

    // a signature value changed
    files = asicEFiles();
    files[5].bytes[files[5].bytes.size() - 5] ^= 1;
    z = container(std::string(asic::kMimeAsicE), files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    s2 = signatureNamed(c, "META-INF/signature002.p7s");
    REQUIRE(s2);
    CHECK(s2->digest == asic::Verdict::Passed && s2->value == asic::Verdict::Failed);

    // a signature no manifest names, and a manifest whose signature is missing
    files = asicEFiles();
    files[3].name = "META-INF/signature009.p7s";
    z = container(std::string(asic::kMimeAsicE), files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    const asic::Signature* lone = signatureNamed(c, "META-INF/signature009.p7s");
    REQUIRE(lone);
    CHECK(lone->digest == asic::Verdict::Unchecked && has(lone->problem, "not referenced"));
    CHECK(has(c.problem, "ASiCManifest001.xml: the signature it names is missing"));
}

TEST_CASE("asic: mimetypes, containers without one, XAdES listed, and archives refused") {
    asic::Container c;
    std::string error;
    const std::string content = str(kPkiContent);
    const File sig{"META-INF/signature.p7s", str(kPkiCmsCades)};

    // another mimetype: a container when META-INF or the extension says so, with the mimetype noted
    std::string z = container("application/zip", {{"content.txt", content}, sig});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Simple && has(c.problem, "application/zip, not an ASiC type"));
    CHECK(c.signatures.size() == 1 && c.signatures[0].digest == asic::Verdict::Passed);
    z = container("application/zip", {{"content.txt", content}});
    CHECK(!asic::read(u8(z), z.size(), "", c, error) && has(error, "mimetype is application/zip"));
    z = container("application/vnd.oasis.opendocument.text", {{"content.txt", content}, sig});
    CHECK(!asic::read(u8(z), z.size(), "x.asics", c, error) && has(error, "mimetype"));
    // no mimetype and no signatures: a container only by its extension
    z = container("", {{"content.txt", content}});
    CHECK(!asic::read(u8(z), z.size(), "x.zip", c, error) && has(error, "not an ASiC"));
    REQUIRE(asic::read(u8(z), z.size(), "x.sce", c, error));
    CHECK(c.kind == asic::Kind::Extended && c.signatures.empty() && has(c.problem, "no signatures"));
    CHECK(has(c.problem, "content.txt: not covered by any signature") && c.mainObject == 0);
    // no mimetype: ASiC-S by its signature file and single object
    z = container("", {{"content.txt", content}, sig});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Simple && c.signatures.size() == 1 && c.signatures[0].digest == asic::Verdict::Passed);
    // no mimetype, signature files of ASiC-E naming: the extension decides
    z = container("", {{"content.txt", content}, {"META-INF/signature5.p7s", str(kPkiCmsCades)}});
    REQUIRE(asic::read(u8(z), z.size(), "Contract.ASICS", c, error));
    CHECK(c.kind == asic::Kind::Simple && c.signatures[0].digest == asic::Verdict::Passed);
    REQUIRE(asic::read(u8(z), z.size(), "contract.asice", c, error));
    CHECK(c.kind == asic::Kind::Extended && has(c.signatures[0].problem, "not referenced"));

    // the mimetype entry compressed and not first
    {
        zip::Writer w;
        w.add("content.txt", content, false);
        w.add("mimetype", std::string(10, ' ') + std::string(asic::kMimeAsicS), true);
        w.add(sig.name, sig.bytes, false);
        z = w.finish();
    }
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));  // leading spaces: another mimetype
    CHECK(has(c.problem, "not an ASiC type") && c.kind == asic::Kind::Simple);
    {
        zip::Writer w;
        w.add("content.txt", content, false);
        w.add("mimetype", std::string(asic::kMimeAsicS) + std::string(200, ' '), true);
        w.add(sig.name, sig.bytes, false);
        z = w.finish();
    }
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(has(c.problem, "not the first") && has(c.problem, "compressed") && has(c.problem, "white space"));

    // an ASiC-S container with two data objects
    z = container(std::string(asic::kMimeAsicS), {{"content.txt", content}, {"more.txt", "x"}, sig});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(has(c.problem, "holds 2 data objects") && c.mainObject == -1);
    CHECK(c.signatures.size() == 1 && c.signatures[0].digest == asic::Verdict::Unchecked);

    // XAdES: listed with what it covers and its certificate, not checked
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string cert64;
    for (size_t i = 0; i < sizeof kPkiLeaf; i += 3) {
        const uint32_t v = uint32_t(kPkiLeaf[i]) << 16 | (i + 1 < sizeof kPkiLeaf ? uint32_t(kPkiLeaf[i + 1]) << 8 : 0) |
                           (i + 2 < sizeof kPkiLeaf ? kPkiLeaf[i + 2] : 0);
        cert64 += kB64[v >> 18 & 63];
        cert64 += kB64[v >> 12 & 63];
        cert64 += i + 1 < sizeof kPkiLeaf ? kB64[v >> 6 & 63] : '=';
        cert64 += i + 2 < sizeof kPkiLeaf ? kB64[v & 63] : '=';
    }
    const std::string xades =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<asic:XAdESSignatures xmlns:asic=\"http://uri.etsi.org/02918/v1.2.1#\" "
        "xmlns:ds=\"http://www.w3.org/2000/09/xmldsig#\">"
        "<ds:Signature Id=\"S1\"><ds:SignedInfo><ds:Reference URI=\"content.txt\"/>"
        "<ds:Reference URI=\"#props\" Type=\"http://uri.etsi.org/01903#SignedProperties\"/></ds:SignedInfo>"
        "<ds:SignatureValue>AAAA</ds:SignatureValue><ds:KeyInfo><ds:X509Data><ds:X509Certificate>" +
        cert64 + "</ds:X509Certificate></ds:X509Data></ds:KeyInfo></ds:Signature></asic:XAdESSignatures>";
    z = container(std::string(asic::kMimeAsicS), {{"content.txt", content}, {"META-INF/signatures.xml", xades}});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    REQUIRE(c.signatures.size() == 1);
    const asic::Signature& x = c.signatures[0];
    CHECK(x.format == asic::Format::Xades && x.digest == asic::Verdict::Unchecked && x.value == asic::Verdict::Unchecked);
    CHECK(has(x.problem, "not validated") && x.covers == std::vector<int>{0} && x.certificates.size() == 1 && !x.signer.empty());
    z = container(std::string(asic::kMimeAsicS), {{"content.txt", content}, {"META-INF/signatures.xml", "<a><b></a>"}});
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.signatures.size() == 1 && has(c.signatures[0].problem, "not well-formed"));

    // a manifest that is not one, and one in another namespace
    std::vector<File> files = asicEFiles();
    files[2].bytes = "<?xml version=\"1.0\"?><!DOCTYPE x [<!ENTITY e \"e\">]><x/>";
    z = container(std::string(asic::kMimeAsicE), files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.manifests[0].references == asic::Verdict::Failed && has(c.manifests[0].problem, "not well-formed"));
    files = asicEFiles();
    const size_t ns = files[4].bytes.find("02918/v1.2.1#");
    files[4].bytes.replace(ns, 13, "02918/v9.9.9#");
    z = container(std::string(asic::kMimeAsicE), files);
    REQUIRE(asic::read(u8(z), z.size(), "", c, error));
    CHECK(c.manifests[1].references == asic::Verdict::Failed && has(c.manifests[1].problem, "not an ASiCManifest"));

    // archives the ZIP reader refuses are not containers
    z = container(std::string(asic::kMimeAsicS), {{"../content.txt", content}, sig});
    CHECK(!asic::read(u8(z), z.size(), "", c, error) && has(error, "safe relative path"));
    z = container(std::string(asic::kMimeAsicS), {{"content.txt", content}, {"content.txt", content}, sig});
    CHECK(!asic::read(u8(z), z.size(), "", c, error) && has(error, "same name"));
    z = container(std::string(asic::kMimeAsicS), {{"content.txt", std::string(size_t(8) << 20, 'A')}, sig});
    CHECK(!asic::read(u8(z), z.size(), "", c, error) && has(error, "ratio"));
}
