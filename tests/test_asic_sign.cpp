// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Signature containers written: created, signed in steps (B-B, B-T), signed again in parallel, given validation
// data (B-LT) and archive time-stamps (B-LTA), and read back with every check.
#include <leyendapdf/leyendapdf.h>

#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "fixtures/asic_container.inc"
#include "fixtures/asic_signing.inc"
#include "fixtures/sign_pki.inc"
#include "io/zip.h"
#include "sign/asic.h"
#include "sign/cms.h"
#include "sign/der.h"
#include "sign/tsp.h"
#include "tsa_reply.h"

using namespace leyenda;

#define REQUIRE(cond)                       \
    do {                                    \
        const bool required_ = bool(cond);  \
        CHECK(required_);                   \
        if (!required_) return;             \
    } while (0)

namespace {

constexpr int64_t kCreated = 1798761600;  // 2027-01-01, as the fixtures were made

template <size_t N>
std::string str(const unsigned char (&a)[N]) {
    return std::string(reinterpret_cast<const char*>(a), N);
}
const uint8_t* u8(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }

std::string bytesOf(const lp_asic* a) {
    std::string b(size_t(lp_asic_data(a, nullptr, 0)), '\0');
    lp_asic_data(a, b.data(), b.size());
    return b;
}

std::string sessionData(const lp_asic_sign_session* s, int what) {
    const int64_t n = lp_asic_sign_session_data(s, what, nullptr, 0);
    if (n < 0) return {};
    std::string b(size_t(n), '\0');
    lp_asic_sign_session_data(s, what, b.data(), b.size());
    return b;
}

// The ASiC-E container of the fixtures' files.
lp_asic* fixtureContainer(lp_context* ctx) {
    lp_asic_file f[2];
    lp_asic_file_init(&f[0]);
    lp_asic_file_init(&f[1]);
    f[0].name = "document.pdf";
    f[0].data = kAsicPdf;
    f[0].length = sizeof kAsicPdf;
    f[1].name = "notes/read me.txt";
    f[1].data = kAsicNotes;
    f[1].length = sizeof kAsicNotes;
    lp_asic* a = nullptr;
    return lp_asic_create(ctx, LP_ASIC_E, f, 2, kCreated, &a) == LP_OK ? a : nullptr;
}

void signerOne(lp_asic_sign_options& o) {
    lp_asic_sign_options_init(&o);
    o.key_type = LP_SIGN_ECDSA;
    o.certificate = kAsicSignerOne;
    o.certificate_size = sizeof kAsicSignerOne;
    o.time = 1798765200;
    o.commitment = LP_COMMITMENT_ORIGIN;
    o.country = "ES";
    o.locality = "Madrid";
    o.tsa_policy = "1.3.6.1.4.1.99999.3.1";
}

void signerTwo(lp_asic_sign_options& o, int64_t time) {
    lp_asic_sign_options_init(&o);
    o.key_type = LP_SIGN_RSA;
    o.certificate = kAsicSignerTwo;
    o.certificate_size = sizeof kAsicSignerTwo;
    o.time = time;
}

// The first signer's container (B-T), from the stored session.
lp_asic* signedOnce(const lp_asic* c0) {
    lp_asic_sign_session* s = nullptr;
    if (lp_asic_sign_session_load(kAsicSession1, sizeof kAsicSession1, &s) != LP_OK) return nullptr;
    lp_asic* out = nullptr;
    if (lp_asic_sign_session_set_signature(s, kAsicValue1Raw, sizeof kAsicValue1Raw, LP_SIGN_ECDSA_RAW) ==
            LP_OK &&
        lp_asic_sign_session_set_timestamp(s, kAsicReply1, sizeof kAsicReply1) == LP_OK)
        (void)lp_asic_sign_session_write(s, c0, &out);
    lp_asic_sign_session_close(s);
    return out;
}

// The second signer's signature added to 'c1'.
lp_asic* signedTwice(const lp_asic* c1) {
    lp_asic_sign_options o;
    signerTwo(o, 1798768800);
    o.policy = LP_SIGN_POLICY_AGE_1_9;
    o.commitment = LP_COMMITMENT_APPROVAL;
    lp_asic_sign_session* s = nullptr;
    if (lp_asic_sign_prepare(c1, &o, &s) != LP_OK) return nullptr;
    lp_asic* out = nullptr;
    if (lp_asic_sign_session_set_signature(s, kAsicValue2, sizeof kAsicValue2, 0) == LP_OK)
        (void)lp_asic_sign_session_write(s, c1, &out);
    lp_asic_sign_session_close(s);
    return out;
}

// Every entry of 'before' is in 'after' with the same local header, data and descriptor, in the same order,
// ahead of any new entries.
bool keepsEntries(const std::string& before, const std::string& after) {
    zip::Archive a, b;
    std::string error;
    if (!zip::read(u8(before), before.size(), a, error) || !zip::read(u8(after), after.size(), b, error)) return false;
    if (b.entries.size() < a.entries.size()) return false;
    for (size_t i = 0; i < a.entries.size(); ++i) {
        const zip::Entry& x = a.entries[i];
        const zip::Entry& y = b.entries[i];
        if (x.name != y.name || x.flags != y.flags || x.crc != y.crc ||
            before.compare(size_t(x.headerOffset), size_t(x.endOffset - x.headerOffset), after,
                           size_t(y.headerOffset), size_t(y.endOffset - y.headerOffset)) != 0)
            return false;
    }
    return true;
}

// Every check of every signature and manifest passed, and the container has no problems.
bool allPassed(const std::string& bytes) {
    asic::Container c;
    std::string error;
    if (!asic::read(u8(bytes), bytes.size(), "", c, error) || !c.problem.empty() || c.signatures.empty()) return false;
    for (const asic::Signature& g : c.signatures) {
        if (g.digest != asic::Verdict::Passed || g.value != asic::Verdict::Passed || !g.problem.empty()) return false;
        if (g.format == asic::Format::Cades && g.signingCertificate != asic::Verdict::Passed) return false;
        if (g.manifest >= 0 && g.references != asic::Verdict::Passed) return false;
        if (g.timestamped && g.timestamp != asic::Verdict::Passed) return false;
    }
    for (const asic::Manifest& m : c.manifests)
        if (m.references != asic::Verdict::Passed || !m.problem.empty()) return false;
    return true;
}

}  // namespace

TEST_CASE("asic writing: new containers, their entries and names") {
    std::string error;
    const std::string pdf = str(kAsicPdf);
    const std::string e =
        asic::create(asic::Kind::Extended, {{"document.pdf", pdf}, {"año/ñ.txt", "text"}}, kCreated, error);
    REQUIRE(!e.empty());
    zip::Archive a;
    REQUIRE(zip::read(u8(e), e.size(), a, error));
    REQUIRE(a.entries.size() == 3);
    CHECK(a.entries[0].name == "mimetype" && a.entries[0].method == 0 && a.entries[0].localExtraLength == 0);
    CHECK(a.entries[0].headerOffset == 0);
    CHECK(a.entries[1].method == 8);  // deflated
    CHECK((a.entries[1].flags & 0x800) == 0);
    CHECK(a.entries[2].name == "año/ñ.txt" && (a.entries[2].flags & 0x800) != 0);  // UTF-8, flagged
    CHECK(a.entries[1].dosDate == ((2027 - 1980) << 9 | 1 << 5 | 1));
    asic::Container c;
    REQUIRE(asic::read(u8(e), e.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Extended && c.mimeType == asic::kMimeAsicE);
    CHECK(c.objects.size() == 2 && c.mainObject == 0);
    // nothing to note but that nothing is signed yet
    CHECK(c.problem ==
          "document.pdf: not covered by any signature; año/ñ.txt: not covered by any signature; no signatures");

    const std::string s = asic::create(asic::Kind::Simple, {{"document.pdf", pdf}}, 0, error);
    REQUIRE(asic::read(u8(s), s.size(), "", c, error));
    CHECK(c.kind == asic::Kind::Simple && c.mimeType == asic::kMimeAsicS);

    CHECK(asic::create(asic::Kind::Simple, {{"a.txt", "a"}, {"b.txt", "b"}}, 0, error).empty());
    CHECK(asic::create(asic::Kind::Extended, {}, 0, error).empty());
    for (const char* bad : {"mimetype", "META-INF/signature.p7s", "../up.txt", "/abs.txt", "dir/", "a\\b.txt", "c:x"})
        CHECK(asic::create(asic::Kind::Extended, {{bad, "x"}}, 0, error).empty());
    CHECK(asic::create(asic::Kind::Extended, {{"a.txt", "1"}, {"a.txt", "2"}}, 0, error).empty());
    CHECK(error.find("same name") != std::string::npos);
    CHECK(asic::create(asic::Kind::Extended, {{std::string("bad\xff.txt"), "x"}}, 0, error).empty());

    // entries replaced keep their place; added ones go last; the rest is copied byte for byte
    const std::string r =
        asic::rewrite(u8(e), e.size(), {{"document.pdf", "changed"}}, {{"extra.txt", "more"}}, kCreated + 3600, error);
    REQUIRE(zip::read(u8(r), r.size(), a, error));
    REQUIRE(a.entries.size() == 4);
    CHECK(a.entries[1].name == "document.pdf" && a.entries[3].name == "extra.txt");
    CHECK(a.entries[1].dosDate == ((2027 - 1980) << 9 | 1 << 5 | 1) && a.entries[1].dosTime == 0);  // kept
    CHECK(a.entries[3].dosDate == ((2027 - 1980) << 9 | 1 << 5 | 1) && a.entries[3].dosTime == 1 << 11);  // 01:00
    std::string back;
    CHECK(zip::extract(u8(r), r.size(), a.entries[1], back, error) && back == "changed");
    CHECK(asic::rewrite(u8(e), e.size(), {}, {{"document.pdf", "again"}}, 0, error).empty());
    CHECK(asic::rewrite(u8(e), e.size(), {{"missing.txt", "x"}}, {}, 0, error).empty());
    CHECK(asic::rewrite(u8(e), e.size(), {}, {}, 0, error) == e);
    // an entry renamed: the same bytes under the new name, and nothing else changes
    const std::string n = asic::rewrite(u8(e), e.size(), {}, {}, 0, error, {{"document.pdf", "moved/doc.pdf"}});
    zip::Archive ea, m;
    REQUIRE(zip::read(u8(e), e.size(), ea, error));
    REQUIRE(zip::read(u8(n), n.size(), m, error));
    REQUIRE(m.entries.size() == 3 && m.entries[1].name == "moved/doc.pdf");
    CHECK(zip::extract(u8(n), n.size(), m.entries[1], back, error) && back == pdf);
    CHECK(m.entries[1].crc == ea.entries[1].crc && m.entries[1].dosDate == ea.entries[1].dosDate);
    CHECK(n.compare(size_t(m.entries[1].dataOffset), size_t(m.entries[1].compressedSize), e,
                    size_t(ea.entries[1].dataOffset), size_t(ea.entries[1].compressedSize)) == 0);
    CHECK(n.compare(0, size_t(m.entries[1].headerOffset), e, 0, size_t(ea.entries[1].headerOffset)) == 0);
    CHECK(asic::rewrite(u8(e), e.size(), {}, {}, 0, error, {{"absent.pdf", "x.pdf"}}).empty());
    CHECK(asic::rewrite(u8(e), e.size(), {}, {}, 0, error, {{"document.pdf", "mimetype"}}).empty());
    CHECK(asic::rewrite(u8(e), e.size(), {}, {{"x.pdf", "x"}}, 0, error, {{"document.pdf", "x.pdf"}}).empty());
}

TEST_CASE("asic writing: a copied entry keeps its local header, extra field, descriptor and name bytes") {
    // an entry with an extra field, a data descriptor and a name in code page 437
    std::string z;
    auto put16 = [&](uint32_t v) { z += char(v & 0xff), z += char(v >> 8 & 0xff); };
    auto put32 = [&](uint32_t v) { put16(v & 0xffff), put16(v >> 16); };
    const std::string name = "caf\x82.txt", data = "plain";
    const uint32_t crc = 0x192062cf;  // CRC-32 of "plain"
    put32(0x04034b50), put16(20), put16(8), put16(0), put16(0), put16(0x21), put32(0), put32(0), put32(0);
    put16(uint16_t(name.size())), put16(4);
    z += name;
    z += std::string("\xfe\xca\x00\x00", 4);
    z += data;
    put32(0x08074b50), put32(crc), put32(uint32_t(data.size())), put32(uint32_t(data.size()));
    const size_t cd = z.size();
    put32(0x02014b50), put16(20), put16(20), put16(8), put16(0), put16(0), put16(0x21), put32(crc);
    put32(uint32_t(data.size())), put32(uint32_t(data.size())), put16(uint16_t(name.size())), put16(0), put16(0);
    put16(0), put16(0), put32(0), put32(0);
    z += name;
    const size_t cdSize = z.size() - cd;
    put32(0x06054b50), put16(0), put16(0), put16(1), put16(1), put32(uint32_t(cdSize)), put32(uint32_t(cd)), put16(0);
    std::string error;
    zip::Archive a;
    REQUIRE(zip::read(u8(z), z.size(), a, error));
    REQUIRE(a.entries.size() == 1 && a.entries[0].name == "café.txt");
    const std::string r = asic::rewrite(u8(z), z.size(), {}, {{"next.txt", "n"}}, 0, error);
    REQUIRE(!r.empty());
    CHECK(r.compare(0, cd, z, 0, cd) == 0);
    zip::Archive b;
    REQUIRE(zip::read(u8(r), r.size(), b, error));
    REQUIRE(b.entries.size() == 2);
    CHECK(b.entries[0].name == "café.txt" && b.entries[0].flags == 8);
    CHECK(r.find(name, cd) != std::string::npos);  // the central directory names it with the same bytes
}

TEST_CASE("asic signing: a session resumed from storage, an ECDSA value as r and s, and a time-stamp (B-T)") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic* c0 = fixtureContainer(ctx);
    REQUIRE(c0);
    // the stored session is the one prepare makes over the same container with the same options
    lp_asic_sign_options o;
    signerOne(o);
    lp_asic_sign_session* fresh = nullptr;
    REQUIRE(lp_asic_sign_prepare(c0, &o, &fresh) == LP_OK);
    lp_asic_sign_session* s = nullptr;
    REQUIRE(lp_asic_sign_session_load(kAsicSession1, sizeof kAsicSession1, &s) == LP_OK);
    CHECK(sessionData(fresh, LP_SIGN_DATA_ATTRIBUTES) == sessionData(s, LP_SIGN_DATA_ATTRIBUTES));
    CHECK(sessionData(fresh, LP_SIGN_DATA_MANIFEST) == sessionData(s, LP_SIGN_DATA_MANIFEST));
    CHECK(sessionData(s, LP_SIGN_DATA_DIGEST).size() == 32);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_DIGEST_INFO, nullptr, 0) == -1);  // RSA only
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_SIGNATURE, nullptr, 0) == -1);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_TIMESTAMP_REQUEST, nullptr, 0) == -1);
    CHECK(lp_asic_sign_session_data(s, 99, nullptr, 0) == -1);
    const std::string manifest = sessionData(s, LP_SIGN_DATA_MANIFEST);
    CHECK(manifest.find("URI=\"notes/read%20me.txt\"") != std::string::npos);
    CHECK(manifest.find("Rootfile=\"true\" URI=\"document.pdf\"") != std::string::npos);
    lp_asic_sign_session_close(fresh);

    // damaged sessions are refused
    lp_asic_sign_session* r = nullptr;
    CHECK(lp_asic_sign_session_load(kAsicSession1, sizeof kAsicSession1 - 1, &r) == LP_ERR_FORMAT && !r);
    std::string damaged = str(kAsicSession1);
    damaged[damaged.find("document.pdf")] = 'D';  // the manifest no longer has the digest signed
    CHECK(lp_asic_sign_session_load(damaged.data(), damaged.size(), &r) == LP_ERR_FORMAT && !r);
    CHECK(lp_asic_sign_session_load(kPkiLeaf, sizeof kPkiLeaf, &r) == LP_ERR_FORMAT);

    lp_asic* out = nullptr;
    CHECK(lp_asic_sign_session_write(s, c0, &out) == LP_ERR_ARGUMENT);  // nothing set yet
    CHECK(lp_asic_sign_session_set_timestamp(s, kAsicReply1, sizeof kAsicReply1) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_set_signature(s, kAsicValue1Raw, 63, LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_sign_session_set_signature(s, kAsicValue1Raw, sizeof kAsicValue1Raw, 8) == LP_ERR_ARGUMENT);
    REQUIRE(lp_asic_sign_session_set_signature(s, kAsicValue1Raw, sizeof kAsicValue1Raw, LP_SIGN_ECDSA_RAW) ==
            LP_OK);
    CHECK(!sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST).empty());
    CHECK(lp_asic_sign_session_set_timestamp(s, kPkiTsr, sizeof kPkiTsr) == LP_ERR_ARGUMENT);  // another imprint
    CHECK(lp_asic_sign_session_set_timestamp(s, kPkiLeaf, sizeof kPkiLeaf) == LP_ERR_FORMAT);
    REQUIRE(lp_asic_sign_session_set_timestamp(s, kAsicReply1, sizeof kAsicReply1) == LP_OK);
    CHECK(lp_asic_sign_session_set_timestamp(s, kAsicReply1, sizeof kAsicReply1) == LP_ERR_ARGUMENT);  // has one
    // a stored session keeps the signature set
    const std::string stored = sessionData(s, LP_SIGN_DATA_SESSION);
    REQUIRE(lp_asic_sign_session_load(stored.data(), stored.size(), &r) == LP_OK);
    CHECK(sessionData(r, LP_SIGN_DATA_SIGNATURE) == sessionData(s, LP_SIGN_DATA_SIGNATURE));
    lp_asic_sign_session_close(r);

    // written against another container: refused
    lp_asic_file f;
    lp_asic_file_init(&f);
    f.name = "document.pdf";
    f.data = kAsicPdf;
    f.length = sizeof kAsicPdf;
    lp_asic* other = nullptr;
    REQUIRE(lp_asic_create(ctx, LP_ASIC_E, &f, 1, kCreated, &other) == LP_OK);
    CHECK(lp_asic_sign_session_write(s, other, &out) == LP_ERR_ARGUMENT && !out);
    lp_asic_close(other);
    REQUIRE(lp_asic_sign_session_write(s, c0, &out) == LP_OK && out);
    lp_asic_sign_session_close(s);

    const std::string b0 = bytesOf(c0), b1 = bytesOf(out);
    CHECK(keepsEntries(b0, b1));
    CHECK(allPassed(b1));
    {
        // the entries added are dated with the signing time, 2027-01-01 01:00 UTC
        zip::Archive a;
        std::string error;
        REQUIRE(zip::read(u8(b1), b1.size(), a, error) && a.entries.size() == 5);
        for (size_t i = 3; i < 5; ++i)
            CHECK(a.entries[i].dosDate == ((2027 - 1980) << 9 | 1 << 5 | 1) && a.entries[i].dosTime == 1 << 11);
    }
    lp_asic_signature g;
    lp_asic_signature_init(&g);
    REQUIRE(lp_asic_signature_get(out, 0, &g) == LP_OK);
    CHECK(std::string(g.name) == "META-INF/signature001.p7s" && g.level == LP_ASIC_LEVEL_B_T && g.timestamped);
    CHECK(g.has_signing_time && g.signing_time == 1798765200 && g.cover_count == 2);
    CHECK(std::string(g.signer) == "LeyendaPDF Container Signer One");
    lp_asic_manifest m;
    lp_asic_manifest_init(&m);
    REQUIRE(lp_asic_manifest_get(out, 0, &m) == LP_OK);
    CHECK(std::string(m.name) == "META-INF/ASiCManifest001.xml" && m.reference_count == 2);
    CHECK(lp_asic_main_object(out) == 0);
    // the signed attributes: content type, signing time, commitment, location, digest and signing certificate
    asic::Container c;
    std::string error;
    REQUIRE(asic::read(u8(b1), b1.size(), "", c, error));
    const std::string& p7s = c.data[size_t(c.archive.find("META-INF/signature001.p7s"))];
    cms::SignedData sd;
    REQUIRE(cms::parseSignedData(u8(p7s), p7s.size(), sd) && sd.signers.size() == 1);
    for (std::string_view oid : {cms::oid::kContentType, cms::oid::kSigningTime, cms::oid::kCommitmentType,
                                 cms::oid::kSignerLocation, cms::oid::kMessageDigest, cms::oid::kSigningCertificateV2})
        CHECK(sd.signers[0].signedAttr(oid) != nullptr);
    CHECK(sd.signers[0].signedAttr(cms::oid::kSignaturePolicyId) == nullptr);
    CHECK(!sd.content);
    lp_asic_close(out);
    lp_asic_close(c0);
    lp_context_destroy(ctx);
}

TEST_CASE("asic signing: a second signer in parallel leaves the first one's entries as they were") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic* c0 = fixtureContainer(ctx);
    REQUIRE(c0);
    lp_asic* c1 = signedOnce(c0);
    REQUIRE(c1);
    lp_asic* c2 = signedTwice(c1);
    REQUIRE(c2);
    const std::string b1 = bytesOf(c1), b2 = bytesOf(c2);
    CHECK(keepsEntries(b1, b2));
    CHECK(allPassed(b2));
    CHECK(lp_asic_signature_count(c2) == 2 && lp_asic_manifest_count(c2) == 2);
    lp_asic_signature g;
    lp_asic_signature_init(&g);
    REQUIRE(lp_asic_signature_get(c2, 1, &g) == LP_OK);
    CHECK(std::string(g.name) == "META-INF/signature002.p7s" && g.level == LP_ASIC_LEVEL_B_B && g.manifest == 1);
    CHECK(std::string(g.signer) == "LeyendaPDF Container Signer Two");
    asic::Container c;
    std::string error;
    REQUIRE(asic::read(u8(b2), b2.size(), "", c, error));
    const std::string& p7s = c.data[size_t(c.archive.find("META-INF/signature002.p7s"))];
    cms::SignedData sd;
    REQUIRE(cms::parseSignedData(u8(p7s), p7s.size(), sd));
    CHECK(sd.signers[0].signedAttr(cms::oid::kSignaturePolicyId) != nullptr);
    CHECK(sd.signers[0].signedAttr(cms::oid::kSignerLocation) == nullptr);

    // a subset of the objects, the root file named
    lp_asic_sign_options o;
    signerTwo(o, 0);
    const char* only[] = {"notes/read me.txt"};
    o.objects = only;
    o.object_count = 1;
    lp_asic_sign_session* s = nullptr;
    REQUIRE(lp_asic_sign_prepare(c2, &o, &s) == LP_OK);
    std::string manifest = sessionData(s, LP_SIGN_DATA_MANIFEST);
    CHECK(manifest.find("document.pdf") == std::string::npos && manifest.find("Rootfile") == std::string::npos);
    CHECK(manifest.find("META-INF/signature003.p7s") != std::string::npos);
    CHECK(sessionData(s, LP_SIGN_DATA_DIGEST_INFO).size() == 51);
    lp_asic_sign_session_close(s);
    o.rootfile = "notes/read me.txt";
    REQUIRE(lp_asic_sign_prepare(c2, &o, &s) == LP_OK);
    manifest = sessionData(s, LP_SIGN_DATA_MANIFEST);
    CHECK(manifest.find("Rootfile=\"true\" URI=\"notes/read%20me.txt\"") != std::string::npos);
    lp_asic_sign_session_close(s);
    o.rootfile = "document.pdf";  // not signed
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT && !s);
    o.rootfile = nullptr;
    const char* missing[] = {"absent.txt"};
    o.objects = missing;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    const char* twice[] = {"document.pdf", "document.pdf"};
    o.objects = twice;
    o.object_count = 2;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    signerTwo(o, 0);
    o.digest = 7;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    signerTwo(o, 0);
    o.commitment = 7;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    signerTwo(o, 0);
    o.time = -2;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    signerTwo(o, 0);
    o.tsa_policy = "1.x";
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    signerTwo(o, 0);
    o.certificate_size = 10;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_FORMAT);
    signerTwo(o, -1);  // no signing time
    o.size = 8;
    CHECK(lp_asic_sign_prepare(c2, &o, &s) == LP_ERR_ARGUMENT);
    signerTwo(o, -1);
    o.digest = LP_SIGN_SHA512;
    REQUIRE(lp_asic_sign_prepare(c2, &o, &s) == LP_OK);
    CHECK(sessionData(s, LP_SIGN_DATA_MANIFEST).find("xmlenc#sha512") != std::string::npos);
    const std::string attrs = sessionData(s, LP_SIGN_DATA_ATTRIBUTES);
    der::Tlv t;
    REQUIRE(der::read(u8(attrs), u8(attrs) + attrs.size(), t, true));
    CHECK(der::children(t).size() == 3);  // content type, message digest, signing certificate
    lp_asic_sign_session_close(s);

    lp_asic_close(c2);
    lp_asic_close(c1);
    lp_asic_close(c0);
    lp_context_destroy(ctx);
}

TEST_CASE("asic signing: an archive manifest with its time-stamp (B-LTA) over everything signed") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic* c0 = fixtureContainer(ctx);
    REQUIRE(c0);
    lp_asic_timestamp_options t;
    lp_asic_timestamp_options_init(&t);
    lp_asic_sign_session* s = nullptr;
    CHECK(lp_asic_timestamp_prepare(c0, &t, &s) == LP_ERR_ARGUMENT && !s);  // nothing signed
    lp_asic* c1 = signedOnce(c0);
    REQUIRE(c1);
    lp_asic* c2 = signedTwice(c1);
    REQUIRE(c2);
    t.policy = "x";
    CHECK(lp_asic_timestamp_prepare(c2, &t, &s) == LP_ERR_ARGUMENT);
    t.policy = nullptr;
    REQUIRE(lp_asic_sign_session_load(kAsicSession3, sizeof kAsicSession3, &s) == LP_OK);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_ATTRIBUTES, nullptr, 0) == -1);  // nothing to sign
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_DIGEST, nullptr, 0) == -1);
    CHECK(!sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST).empty());
    const uint8_t value[64] = {};
    CHECK(lp_asic_sign_session_set_signature(s, value, sizeof value, LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
    lp_asic* c3 = nullptr;
    CHECK(lp_asic_sign_session_write(s, c2, &c3) == LP_ERR_ARGUMENT);  // no token yet
    CHECK(lp_asic_sign_session_set_timestamp(s, kAsicReply1, sizeof kAsicReply1) == LP_ERR_ARGUMENT);
    REQUIRE(lp_asic_sign_session_set_timestamp(s, kAsicReply3, sizeof kAsicReply3) == LP_OK);
    CHECK(lp_asic_sign_session_write(s, c1, &c3) == LP_ERR_ARGUMENT);  // another container
    REQUIRE(lp_asic_sign_session_write(s, c2, &c3) == LP_OK && c3);
    lp_asic_sign_session_close(s);
    const std::string b2 = bytesOf(c2), b3 = bytesOf(c3);
    CHECK(keepsEntries(b2, b3));
    CHECK(allPassed(b3));
    REQUIRE(lp_asic_manifest_count(c3) == 3 && lp_asic_signature_count(c3) == 3);
    lp_asic_manifest m;
    lp_asic_manifest_init(&m);
    REQUIRE(lp_asic_manifest_get(c3, 2, &m) == LP_OK);
    CHECK(std::string(m.name) == "META-INF/ASiCArchiveManifest.xml" && m.is_archive);
    CHECK(std::string(m.signature_name) == "META-INF/timestamp001.tst");
    CHECK(m.reference_count == 6);  // the two objects, two manifests and two signatures
    CHECK(m.references == LP_CHECK_PASSED);
    lp_asic_signature g;
    lp_asic_signature_init(&g);
    REQUIRE(lp_asic_signature_get(c3, m.signature, &g) == LP_OK);
    CHECK(g.format == LP_ASIC_TIMESTAMP && g.digest == LP_CHECK_PASSED && g.value == LP_CHECK_PASSED);
    // a renewal: the archive manifest before moves to ASiCArchiveManifest001.xml, where the new one lists it
    REQUIRE(lp_asic_timestamp_prepare(c3, &t, &s) == LP_OK);
    const std::string renewal = sessionData(s, LP_SIGN_DATA_MANIFEST);
    CHECK(renewal.find("URI=\"META-INF/ASiCArchiveManifest001.xml\"") != std::string::npos);
    CHECK(renewal.find("URI=\"META-INF/ASiCArchiveManifest.xml\"") == std::string::npos);
    CHECK(renewal.find("URI=\"META-INF/timestamp001.tst\"") != std::string::npos);
    CHECK(renewal.find("SigReference MimeType=\"application/vnd.etsi.timestamp-token\" "
                       "URI=\"META-INF/timestamp002.tst\"") != std::string::npos);
    const std::string rq = sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST);
    const der::Bytes rreply = test::testTimestampReply(std::vector<uint8_t>(rq.begin(), rq.end()));
    REQUIRE(lp_asic_sign_session_set_timestamp(s, rreply.data(), rreply.size()) == LP_OK);
    lp_asic* r4 = nullptr;
    REQUIRE(lp_asic_sign_session_write(s, c3, &r4) == LP_OK);
    lp_asic_sign_session_close(s);
    {
        const std::string b4 = bytesOf(r4);
        asic::Container c;
        std::string error;
        REQUIRE(asic::read(u8(b4), b4.size(), "", c, error));
        REQUIRE(c.manifests.size() == 4);
        // the earlier archive manifest: the same bytes under the new name, and its token still verifies
        const int moved = c.archive.find("META-INF/ASiCArchiveManifest001.xml");
        REQUIRE(moved >= 0);
        asic::Container before;
        REQUIRE(asic::read(u8(b3), b3.size(), "", before, error));
        CHECK(c.data[size_t(moved)] == before.data[size_t(before.archive.find("META-INF/ASiCArchiveManifest.xml"))]);
        const zip::Entry& x = before.archive.entries[size_t(before.archive.find("META-INF/ASiCArchiveManifest.xml"))];
        const zip::Entry& y = c.archive.entries[size_t(moved)];
        CHECK(x.crc == y.crc && x.dosDate == y.dosDate && x.dosTime == y.dosTime && x.method == y.method);
        CHECK(b3.compare(size_t(x.dataOffset), size_t(x.compressedSize), b4, size_t(y.dataOffset),
                         size_t(y.compressedSize)) == 0);
        for (const asic::Manifest& am : c.manifests) {
            if (!am.archive) continue;
            CHECK(am.references == asic::Verdict::Passed);
            REQUIRE(am.signature >= 0);
            const asic::Signature& token = c.signatures[size_t(am.signature)];
            CHECK(token.digest == asic::Verdict::Passed);
            if (am.name == "META-INF/ASiCArchiveManifest001.xml") CHECK(token.name == "META-INF/timestamp001.tst");
            else CHECK(am.name == "META-INF/ASiCArchiveManifest.xml" && token.name == "META-INF/timestamp002.tst");
        }
        // the entries other than the one moved are as they were
        for (size_t i = 0; i < before.archive.entries.size(); ++i) {
            const zip::Entry& e = before.archive.entries[i];
            if (e.name == "META-INF/ASiCArchiveManifest.xml") continue;
            const int j = c.archive.find(e.name);
            REQUIRE(j >= 0);
            const zip::Entry& f = c.archive.entries[size_t(j)];
            CHECK(b3.compare(size_t(e.headerOffset), size_t(e.endOffset - e.headerOffset), b4, size_t(f.headerOffset),
                             size_t(f.endOffset - f.headerOffset)) == 0);
        }
        // a third: the second moves to the next free name
        lp_asic_sign_session* s3 = nullptr;
        REQUIRE(lp_asic_timestamp_prepare(r4, &t, &s3) == LP_OK);
        const std::string third = sessionData(s3, LP_SIGN_DATA_MANIFEST);
        CHECK(third.find("URI=\"META-INF/ASiCArchiveManifest001.xml\"") != std::string::npos);
        CHECK(third.find("URI=\"META-INF/ASiCArchiveManifest002.xml\"") != std::string::npos);
        CHECK(third.find("URI=\"META-INF/timestamp003.tst\"") != std::string::npos);
        lp_asic_sign_session_close(s3);
    }
    lp_asic_close(r4);
    // validation data no longer goes to a signature an archive manifest covers
    lp_validation* v = nullptr;
    REQUIRE(lp_asic_validation_begin(c3, &v) == LP_OK);
    lp_asic* c4 = nullptr;
    CHECK(lp_asic_validation_apply(v, c3, 0, &c4) == LP_ERR_ARGUMENT && !c4);
    CHECK(lp_asic_validation_apply(v, c3, -1, &c4) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_validation_apply(v, c3, 7, &c4) == LP_ERR_ARGUMENT);
    lp_validation_close(v);
    lp_asic_close(c3);
    lp_asic_close(c2);
    lp_asic_close(c1);
    lp_asic_close(c0);
    lp_context_destroy(ctx);
}

TEST_CASE("asic signing: ASiC-S takes one signature over its data object") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic_file f;
    lp_asic_file_init(&f);
    f.name = "document.pdf";
    f.data = kAsicPdf;
    f.length = sizeof kAsicPdf;
    lp_asic* s0 = nullptr;
    CHECK(lp_asic_create(ctx, LP_ASIC_S, &f, 0, kCreated, &s0) == LP_ERR_ARGUMENT);
    CHECK(lp_asic_create(ctx, lp_asic_kind(5), &f, 1, kCreated, &s0) == LP_ERR_ARGUMENT);
    REQUIRE(lp_asic_create(ctx, LP_ASIC_S, &f, 1, kCreated, &s0) == LP_OK);
    lp_asic_sign_options o;
    signerTwo(o, 1798772400);
    const char* other[] = {"other.pdf"};
    o.objects = other;
    o.object_count = 1;
    lp_asic_sign_session* s = nullptr;
    CHECK(lp_asic_sign_prepare(s0, &o, &s) == LP_ERR_ARGUMENT);
    o.objects = nullptr;
    o.object_count = 0;
    REQUIRE(lp_asic_sign_prepare(s0, &o, &s) == LP_OK);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_MANIFEST, nullptr, 0) == -1);
    REQUIRE(lp_asic_sign_session_set_signature(s, kAsicValue4, sizeof kAsicValue4, 0) == LP_OK);
    lp_asic* s1 = nullptr;
    REQUIRE(lp_asic_sign_session_write(s, s0, &s1) == LP_OK);
    lp_asic_sign_session_close(s);
    const std::string b1 = bytesOf(s1);
    CHECK(keepsEntries(bytesOf(s0), b1));
    CHECK(allPassed(b1));
    lp_asic_signature g;
    lp_asic_signature_init(&g);
    REQUIRE(lp_asic_signature_get(s1, 0, &g) == LP_OK);
    CHECK(std::string(g.name) == "META-INF/signature.p7s" && g.manifest == -1 && g.cover_count == 1);
    // no other signature, and no archive manifest
    CHECK(lp_asic_sign_prepare(s1, &o, &s) == LP_ERR_ARGUMENT && !s);
    lp_asic_timestamp_options t;
    lp_asic_timestamp_options_init(&t);
    REQUIRE(lp_asic_timestamp_prepare(s1, &t, &s) == LP_OK);  // an archive-time-stamp-v3
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_MANIFEST, nullptr, 0) == -1);
    lp_asic_sign_session_close(s);
    lp_asic_close(s1);
    lp_asic_close(s0);
    lp_context_destroy(ctx);
}

TEST_CASE("asic signing: changes after signing fail the checks") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic* c0 = fixtureContainer(ctx);
    REQUIRE(c0);
    lp_asic* c1 = signedOnce(c0);
    REQUIRE(c1);
    const std::string b1 = bytesOf(c1);
    std::string error;
    asic::Container c;
    // a data object changed: its reference fails
    std::string pdf = str(kAsicPdf);
    pdf[pdf.find("160 60")] = '9';
    const std::string t1 = asic::rewrite(u8(b1), b1.size(), {{"document.pdf", pdf}}, {}, 0, error);
    REQUIRE(asic::read(u8(t1), t1.size(), "", c, error));
    REQUIRE(c.signatures.size() == 1 && c.manifests.size() == 1);
    CHECK(c.signatures[0].references == asic::Verdict::Failed && c.manifests[0].references == asic::Verdict::Failed);
    CHECK(c.signatures[0].digest == asic::Verdict::Passed);  // the manifest itself is as signed
    CHECK(!allPassed(t1));
    // the manifest changed: the signature's digest fails
    std::string manifest = c.data[size_t(c.archive.find("META-INF/ASiCManifest001.xml"))];
    manifest.insert(manifest.find("</asic:ASiCManifest>"), "<!-- -->");
    const std::string t2 =
        asic::rewrite(u8(b1), b1.size(), {{"META-INF/ASiCManifest001.xml", manifest}}, {}, 0, error);
    REQUIRE(asic::read(u8(t2), t2.size(), "", c, error));
    CHECK(c.signatures[0].digest == asic::Verdict::Failed);
    // an object added later is not covered
    const std::string t3 = asic::rewrite(u8(b1), b1.size(), {}, {{"late.txt", "late"}}, 0, error);
    REQUIRE(asic::read(u8(t3), t3.size(), "", c, error));
    CHECK(c.problem == "late.txt: not covered by any signature");
    lp_asic_close(c1);
    lp_asic_close(c0);
    lp_context_destroy(ctx);
}

TEST_CASE("asic signing: validation data (B-LT) in the signature, then an archive time-stamp (B-LTA)") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic* c0 = fixtureContainer(ctx);
    REQUIRE(c0);
    // the test PKI's signer, with a value that is not checked here
    lp_asic_sign_options o;
    lp_asic_sign_options_init(&o);
    o.key_type = LP_SIGN_ECDSA;
    o.certificate = kPkiLeaf;
    o.certificate_size = sizeof kPkiLeaf;
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    o.chain = chain;
    o.chain_sizes = sizes;
    o.chain_count = 1;
    lp_asic_sign_session* s = nullptr;
    REQUIRE(lp_asic_sign_prepare(c0, &o, &s) == LP_OK);
    std::vector<uint8_t> rs(64, 0x42);
    REQUIRE(lp_asic_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    const std::string q = sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST);
    const der::Bytes reply = test::testTimestampReply(std::vector<uint8_t>(q.begin(), q.end()));
    REQUIRE(lp_asic_sign_session_set_timestamp(s, reply.data(), reply.size()) == LP_OK);
    lp_asic* c1 = nullptr;
    REQUIRE(lp_asic_sign_session_write(s, c0, &c1) == LP_OK);
    lp_asic_sign_session_close(s);

    lp_validation* v = nullptr;
    REQUIRE(lp_asic_validation_begin(c1, &v) == LP_OK);
    CHECK(lp_validation_certificate_count(v) == 3);  // the signer, the root and the authority
    const int needs = lp_validation_need_count(v);
    CHECK(needs == 2);  // the revocation status of the signer and of the authority
    lp_asic* c2 = nullptr;
    CHECK(lp_validation_add(v, kPkiOcspResponse, sizeof kPkiOcspResponse) == LP_OK);
    CHECK(lp_validation_add(v, kPkiCrl, sizeof kPkiCrl) == LP_OK);
    CHECK(lp_validation_need_count(v) == 0);
    REQUIRE(lp_asic_validation_apply(v, c1, 0, &c2) == LP_OK && c2);
    lp_validation_close(v);
    const std::string b1 = bytesOf(c1), b2 = bytesOf(c2);
    {
        // only the signature file changed
        zip::Archive a1, a2;
        std::string error;
        REQUIRE(zip::read(u8(b1), b1.size(), a1, error) && zip::read(u8(b2), b2.size(), a2, error));
        REQUIRE(a1.entries.size() == a2.entries.size());
        for (size_t i = 0; i < a1.entries.size(); ++i) {
            const zip::Entry& x = a1.entries[i];
            const zip::Entry& y = a2.entries[i];
            CHECK(x.name == y.name);
            const bool same = b1.compare(size_t(x.headerOffset), size_t(x.endOffset - x.headerOffset), b2,
                                         size_t(y.headerOffset), size_t(y.endOffset - y.headerOffset)) == 0;
            CHECK(same == (x.name != "META-INF/signature001.p7s"));
        }
        asic::Container c;
        REQUIRE(asic::read(u8(b2), b2.size(), "", c, error));
        const std::string& p7s = c.data[size_t(c.archive.find("META-INF/signature001.p7s"))];
        cms::SignedData sd;
        REQUIRE(cms::parseSignedData(u8(p7s), p7s.size(), sd));
        CHECK(sd.version == 5);  // other revocation information
        CHECK(sd.crls.size() == 2);
        CHECK(sd.certificates.size() == 4);  // the authority's and the OCSP responder's added
        CHECK(c.signatures[0].digest == asic::Verdict::Passed && c.signatures[0].references == asic::Verdict::Passed);
    }
    lp_asic_signature g;
    lp_asic_signature_init(&g);
    REQUIRE(lp_asic_signature_get(c2, 0, &g) == LP_OK);
    CHECK(g.level == LP_ASIC_LEVEL_B_LT);
    // the store now knows what the signature holds
    REQUIRE(lp_asic_validation_begin(c2, &v) == LP_OK);
    CHECK(lp_validation_need_count(v) == 0);
    lp_asic* again = nullptr;
    CHECK(lp_asic_validation_apply(v, c2, -1, &again) == LP_ERR_ARGUMENT && !again);
    lp_validation_close(v);

    lp_asic_timestamp_options t;
    lp_asic_timestamp_options_init(&t);
    REQUIRE(lp_asic_timestamp_prepare(c2, &t, &s) == LP_OK);
    const std::string aq = sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST);
    const der::Bytes areply = test::testTimestampReply(std::vector<uint8_t>(aq.begin(), aq.end()));
    REQUIRE(lp_asic_sign_session_set_timestamp(s, areply.data(), areply.size()) == LP_OK);
    lp_asic* c3 = nullptr;
    REQUIRE(lp_asic_sign_session_write(s, c2, &c3) == LP_OK);
    lp_asic_sign_session_close(s);
    REQUIRE(lp_asic_signature_get(c3, 0, &g) == LP_OK);
    CHECK(g.level == LP_ASIC_LEVEL_B_LTA);
    CHECK(keepsEntries(b2, bytesOf(c3)));
    lp_asic_close(c3);
    lp_asic_close(c2);
    lp_asic_close(c1);
    lp_asic_close(c0);
    lp_context_destroy(ctx);
}

namespace {

// A time-stamp of the session's request from the test authority, set and written.
lp_asic* timestamped(lp_asic_sign_session* s, const lp_asic* a) {
    const std::string q = sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST);
    const der::Bytes reply = test::testTimestampReply(std::vector<uint8_t>(q.begin(), q.end()));
    lp_asic* out = nullptr;
    if (lp_asic_sign_session_set_timestamp(s, reply.data(), reply.size()) != LP_OK ||
        lp_asic_sign_session_write(s, a, &out) != LP_OK)
        return nullptr;
    return out;
}

// The archive-time-stamp-v3 tokens of the ASiC-S signature, each with the imprint recomputed over its input.
size_t checkedArchiveTokens(const std::string& bytes) {
    asic::Container c;
    std::string error;
    if (!asic::read(u8(bytes), bytes.size(), "", c, error)) return 0;
    const std::string& p7s = c.data[size_t(c.archive.find("META-INF/signature.p7s"))];
    const std::string& object = c.data[c.objects[0].entry];
    cms::SignedData sd;
    if (!cms::parseSignedData(u8(p7s), p7s.size(), sd) || sd.signers.size() != 1) return 0;
    std::vector<der::Bytes> tokens;  // each instance of the attribute
    for (const cms::Attribute& a : sd.signers[0].unsignedAttrs)
        if (a.oid == cms::oid::kArchiveTimestampV3) tokens.insert(tokens.end(), a.values.begin(), a.values.end());
    size_t good = 0;
    for (const der::Bytes& token : tokens) {
        cms::SignedData tsd;
        tsp::TstInfo info;
        if (!tsp::parseToken(token.data(), token.size(), tsd, info)) continue;
        const cms::Attribute* index = tsd.signers[0].unsignedAttr(cms::oid::kAtsHashIndexV3);
        if (!index || index->values.size() != 1) continue;
        const auto alg = cms::hashOf(info.hashOid);
        if (!alg) continue;
        const der::Bytes imprint =
            cms::atsV3Imprint(u8(p7s), p7s.size(), 0, *alg, cms::digest(*alg, u8(object), object.size()),
                              index->values[0]);
        if (imprint == info.imprint) ++good;
    }
    return good;
}

}  // namespace

TEST_CASE("asic signing: ASiC-S archive time-stamps (B-LTA) as archive-time-stamp-v3 attributes") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_asic_file f;
    lp_asic_file_init(&f);
    f.name = "document.pdf";
    f.data = kAsicPdf;
    f.length = sizeof kAsicPdf;
    lp_asic* s0 = nullptr;
    REQUIRE(lp_asic_create(ctx, LP_ASIC_S, &f, 1, kCreated, &s0) == LP_OK);
    lp_asic_timestamp_options t;
    lp_asic_timestamp_options_init(&t);
    lp_asic_sign_session* s = nullptr;
    CHECK(lp_asic_timestamp_prepare(s0, &t, &s) == LP_ERR_ARGUMENT && !s);  // nothing signed
    // the test PKI's signer, with a value that is not checked here, a time-stamp and validation data (B-LT)
    lp_asic_sign_options o;
    lp_asic_sign_options_init(&o);
    o.key_type = LP_SIGN_ECDSA;
    o.certificate = kPkiLeaf;
    o.certificate_size = sizeof kPkiLeaf;
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    o.chain = chain;
    o.chain_sizes = sizes;
    o.chain_count = 1;
    REQUIRE(lp_asic_sign_prepare(s0, &o, &s) == LP_OK);
    std::vector<uint8_t> rs(64, 0x42);
    REQUIRE(lp_asic_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    lp_asic* s1 = timestamped(s, s0);
    lp_asic_sign_session_close(s);
    REQUIRE(s1);
    lp_validation* v = nullptr;
    REQUIRE(lp_asic_validation_begin(s1, &v) == LP_OK);
    CHECK(lp_validation_add(v, kPkiOcspResponse, sizeof kPkiOcspResponse) == LP_OK);
    CHECK(lp_validation_add(v, kPkiCrl, sizeof kPkiCrl) == LP_OK);
    lp_asic* s2 = nullptr;
    REQUIRE(lp_asic_validation_apply(v, s1, 0, &s2) == LP_OK);
    lp_validation_close(v);
    lp_asic_signature g;
    lp_asic_signature_init(&g);
    REQUIRE(lp_asic_signature_get(s2, 0, &g) == LP_OK);
    CHECK(g.level == LP_ASIC_LEVEL_B_LT);

    // the archive time-stamp: nothing to sign, a request, and a session that can be stored
    REQUIRE(lp_asic_timestamp_prepare(s2, &t, &s) == LP_OK);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_ATTRIBUTES, nullptr, 0) == -1);
    CHECK(lp_asic_sign_session_data(s, LP_SIGN_DATA_MANIFEST, nullptr, 0) == -1);
    const std::string stored = sessionData(s, LP_SIGN_DATA_SESSION);
    lp_asic_sign_session_close(s);
    REQUIRE(lp_asic_sign_session_load(stored.data(), stored.size(), &s) == LP_OK);
    lp_asic* s3 = nullptr;
    CHECK(lp_asic_sign_session_write(s, s2, &s3) == LP_ERR_ARGUMENT);  // no token yet
    CHECK(lp_asic_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
    s3 = timestamped(s, s2);
    REQUIRE(s3);
    CHECK(sessionData(s, LP_SIGN_DATA_SIGNATURE).size() > 0);
    lp_asic* wrong = nullptr;
    CHECK(lp_asic_sign_session_write(s, s1, &wrong) == LP_ERR_ARGUMENT && !wrong);  // another container
    lp_asic_sign_session_close(s);
    std::string b3 = bytesOf(s3);
    {
        // only the signature file changed; the token's imprint is over the defined input
        zip::Archive a2, a3;
        std::string error;
        const std::string b2 = bytesOf(s2);
        REQUIRE(zip::read(u8(b2), b2.size(), a2, error) && zip::read(u8(b3), b3.size(), a3, error));
        REQUIRE(a2.entries.size() == a3.entries.size());
        for (size_t i = 0; i < a2.entries.size(); ++i) {
            const zip::Entry& x = a2.entries[i];
            const zip::Entry& y = a3.entries[i];
            const bool same = b2.compare(size_t(x.headerOffset), size_t(x.endOffset - x.headerOffset), b3,
                                         size_t(y.headerOffset), size_t(y.endOffset - y.headerOffset)) == 0;
            CHECK(same == (x.name != "META-INF/signature.p7s"));
        }
        CHECK(checkedArchiveTokens(b3) == 1);
        asic::Container c;
        REQUIRE(asic::read(u8(b3), b3.size(), "", c, error));
        // the test authority's values are not real: only the imprints and the index are checked here
        CHECK(c.signatures[0].level == asic::Level::BaselineLTA && c.signatures[0].digest == asic::Verdict::Passed);
        CHECK(c.signatures[0].problem.find("imprint") == std::string::npos);
        CHECK(c.signatures[0].problem.find("index") == std::string::npos);
    }
    // validation data no longer goes to it; a renewal covers the first token
    REQUIRE(lp_asic_validation_begin(s3, &v) == LP_OK);
    lp_asic* more = nullptr;
    CHECK(lp_asic_validation_apply(v, s3, 0, &more) == LP_ERR_ARGUMENT && !more);
    lp_validation_close(v);
    t.digest = LP_SIGN_SHA512;
    REQUIRE(lp_asic_timestamp_prepare(s3, &t, &s) == LP_OK);
    lp_asic* s4 = timestamped(s, s3);
    lp_asic_sign_session_close(s);
    REQUIRE(s4);
    const std::string b4 = bytesOf(s4);
    CHECK(checkedArchiveTokens(b4) == 2);
    {
        asic::Container c;
        std::string error;
        REQUIRE(asic::read(u8(b4), b4.size(), "", c, error));
        CHECK(c.signatures[0].level == asic::Level::BaselineLTA);
        CHECK(c.signatures[0].problem.find("imprint") == std::string::npos);
        CHECK(c.signatures[0].problem.find("index") == std::string::npos);
        // the data object changed: the archive time-stamps fail with the signature
        std::string pdf = str(kAsicPdf);
        pdf[pdf.find("160 60")] = '9';
        const std::string t1 = asic::rewrite(u8(b4), b4.size(), {{"document.pdf", pdf}}, {}, 0, error);
        REQUIRE(asic::read(u8(t1), t1.size(), "", c, error));
        CHECK(c.signatures[0].digest == asic::Verdict::Failed && c.signatures[0].level == asic::Level::BaselineLT);
        CHECK(c.signatures[0].problem.find("archive time-stamp: the message imprint") != std::string::npos);
        // a certificate the index lists removed: the archive time-stamps fail, the signature does not
        asic::Container d;
        REQUIRE(asic::read(u8(b4), b4.size(), "", d, error));
        const std::string& p7s = d.data[size_t(d.archive.find("META-INF/signature.p7s"))];
        cms::SignedData sd;
        REQUIRE(cms::parseSignedData(u8(p7s), p7s.size(), sd) && sd.certificates.size() > 2);
        // the SignedData written again without its last certificate
        der::Tlv ci;
        REQUIRE(der::read(u8(p7s), u8(p7s) + p7s.size(), ci));
        const der::Bytes rebuilt = [&] {
            der::Writer w;
            const auto top = der::children(ci);
            der::Tlv sdt;
            der::read(top[1].v, top[1].ve, sdt);
            const size_t m0 = w.begin(der::kSequence);
            w.raw(top[0].encoding());
            const size_t m1 = w.begin(der::context(0, true));
            const size_t m2 = w.begin(der::kSequence);
            for (const der::Tlv& k : der::children(sdt)) {
                if (k.tag != der::context(0, true)) {
                    w.raw(k.encoding());
                    continue;
                }
                const size_t m3 = w.begin(der::context(0, true));
                const auto certs = der::children(k);
                for (size_t i = 0; i + 1 < certs.size(); ++i) w.raw(certs[i].encoding());
                w.end(m3);
            }
            w.end(m2);
            w.end(m1);
            w.end(m0);
            return w.take();
        }();
        const std::string t2 = asic::rewrite(u8(b4), b4.size(),
                                             {{"META-INF/signature.p7s", std::string(rebuilt.begin(), rebuilt.end())}},
                                             {}, 0, error);
        REQUIRE(asic::read(u8(t2), t2.size(), "", c, error));
        CHECK(c.signatures[0].digest == asic::Verdict::Passed && c.signatures[0].level == asic::Level::BaselineLT);
        CHECK(c.signatures[0].problem.find("indexes is missing") != std::string::npos);
    }
    lp_asic_close(s4);
    lp_asic_close(s3);
    lp_asic_close(s2);
    lp_asic_close(s1);
    lp_asic_close(s0);
    lp_context_destroy(ctx);
}
