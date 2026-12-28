// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include <string>
#include <vector>

#include "check.h"
#include "fixtures/sign_pki.inc"
#include "sign/cms.h"
#include "sign/der.h"
#include "sign/ocsp.h"
#include "sign/pubkey.h"
#include "sign/tsp.h"
#include "sign/x509.h"

using namespace leyenda;

// Stops the test when a check that later ones need fails.
#define REQUIRE(cond)                       \
    do {                                    \
        const bool required_ = bool(cond);  \
        CHECK(required_);                   \
        if (!required_) return;             \
    } while (0)

namespace {

std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}
std::string hex(const der::Bytes& b) { return hex(b.data(), b.size()); }
der::Bytes unhex(const std::string& s) {
    der::Bytes v;
    for (size_t i = 0; i + 1 < s.size(); i += 2) v.push_back(uint8_t(std::stoi(s.substr(i, 2), nullptr, 16)));
    return v;
}
template <size_t N>
der::Bytes bytes(const unsigned char (&a)[N]) {
    return der::Bytes(a, a + N);
}
template <size_t N>
std::shared_ptr<const x509::Certificate> cert(const unsigned char (&a)[N]) {
    return x509::parseCertificate(a, N);
}

}  // namespace

TEST_CASE("der: known encodings are read and written") {
    der::Writer w;
    w.integer(0);
    w.integer(127);
    w.integer(128);
    w.integer(-128);
    w.integer(-129);
    w.integer(256);
    CHECK(hex(w.bytes()) == "020100" "02017f" "02020080" "020180" "0202ff7f" "02020100");

    der::Writer o;
    o.oid("1.2.840.113549.1.7.2");
    o.oid("2.5.4.3");
    o.oid("2.999.3");
    CHECK(hex(o.bytes()) == "06092a864886f70d010702" "0603550403" "0603883703");
    CHECK(der::oidContents("1.40.1").empty() && der::oidContents("3.1").empty() && der::oidContents("1..2").empty());

    der::Tlv t;
    for (const char* dotted : {"1.2.840.113549.1.7.2", "2.5.4.3", "2.999.3", "0.4.0.1862.1.6.1"}) {
        der::Writer x;
        x.oid(dotted);
        std::string back;
        CHECK(der::read(x.bytes(), t, true) && der::toOid(t, back) && back == dotted);
    }

    int64_t v;
    for (int64_t n : {int64_t(0), int64_t(1), int64_t(-1), int64_t(255), int64_t(-32768), int64_t(1) << 40,
                      INT64_MAX, INT64_MIN}) {
        der::Writer x;
        x.integer(n);
        CHECK(der::read(x.bytes(), t, true) && der::toInt(t, v) && v == n);
    }

    // unsigned magnitudes: leading zeros dropped, a zero byte before a set top bit
    der::Writer u;
    const uint8_t a[] = {0x00, 0x00, 0x80, 0x01}, b[] = {0x7f}, z[] = {0x00, 0x00};
    u.integerUnsigned(a, 4);
    u.integerUnsigned(b, 1);
    u.integerUnsigned(z, 2);
    CHECK(hex(u.bytes()) == "0203008001" "02017f" "020100");

    // long lengths
    der::Writer l;
    std::string big(300, 'x');
    l.octets(big);
    CHECK(hex(l.bytes()).substr(0, 8) == "0482012c" && der::read(l.bytes(), t, true) && t.size() == 300);
}

TEST_CASE("der: strict reading refuses BER forms; lenient reading takes them") {
    der::Tlv t;
    // indefinite length, constructed
    const der::Bytes indef = unhex("3080020101020102" "0000");
    CHECK(!der::read(indef, t, true));
    CHECK(der::read(indef, t) && t.indefinite && der::children(t).size() == 2 && t.next == indef.data() + indef.size());
    CHECK(hex(der::canonical(t)) == "3006020101020102");
    // a length in long form that fits the short form, and one with a leading zero byte
    CHECK(!der::read(unhex("30810100"), t, true) && der::read(unhex("3081010500"), t));
    CHECK(!der::read(unhex("3082000105"), t, true));
    // indefinite length on a primitive element is never allowed
    CHECK(!der::read(unhex("04800000"), t));
    // lengths beyond the data, missing end-of-contents, and deep nesting fail
    CHECK(!der::read(unhex("3005020101"), t));
    CHECK(!der::read(unhex("3080020101"), t));
    der::Bytes deep;
    for (int i = 0; i < 100; ++i) deep.insert(deep.end(), {0x30, 0x80});
    for (int i = 0; i < 100; ++i) deep.insert(deep.end(), {0x00, 0x00});
    CHECK(!der::read(deep, t));
    // high tag numbers
    CHECK(der::read(unhex("9f1f0100"), t) && t.tag == der::context(31, false) && t.size() == 1);
    // a universal tag numbered 31 is not the short-form octet 0x1f
    const der::Bytes u31 = unhex("1f1f0100");
    CHECK(der::read(u31, t) && t.tag == 0x1f00001fu && hex(der::canonical(t)) == "1f1f0100");
    CHECK(!der::read(unhex("9f1e0100"), t, true));  // numbers under 31 must use the short form
    // read leniently, they are the short-form tag, and re-encode as DER
    const der::Bytes longForm = unhex("3f0003020105");
    CHECK(der::read(longForm, t) && t.tag == 0x20);
    const der::Bytes c = der::canonical(t);
    der::Tlv s;
    CHECK(der::read(c, s, true) && hex(c) == "2003020105");
}

TEST_CASE("der: SET OF is sorted by encoding; strings and times decode") {
    der::Writer w;
    const size_t m = w.begin(der::kSet);
    w.integer(300);
    w.octets(std::string_view("b"));
    w.integer(5);
    w.endSetOf(m);
    CHECK(hex(w.bytes()) == "310a" "020105" "0202012c" "040162");

    der::Tlv t;
    std::string s;
    CHECK(der::read(unhex("1e0400e9006e"), t) && der::toText(t, s) && s == "\xc3\xa9n");             // BMPString
    CHECK(der::read(unhex("1e04d83dde00"), t) && der::toText(t, s) && s == "\xf0\x9f\x98\x80");      // surrogates
    CHECK(der::read(unhex("1402e96e"), t) && der::toText(t, s) && s == "\xc3\xa9n");                 // T61, Latin-1
    CHECK(der::read(unhex("1c08000000e90000006e"), t) && der::toText(t, s) && s == "\xc3\xa9n");     // UniversalString
    CHECK(der::read(unhex("0201ff"), t) && !der::toText(t, s));

    int64_t when;
    CHECK(der::secondsFromCivil(2000, 1, 1, 0, 0, 0) == 946684800);
    CHECK(der::secondsFromCivil(1969, 12, 31, 23, 59, 59) == -1);
    CHECK(der::read(der::Bytes{0x17, 13, '9', '9', '1', '2', '3', '1', '2', '3', '5', '9', '5', '9', 'Z'}, t) &&
          der::toTime(t, when) && when == der::secondsFromCivil(1999, 12, 31, 23, 59, 59));
    CHECK(der::read(der::Bytes{0x17, 13, '4', '9', '0', '1', '0', '1', '0', '0', '0', '0', '0', '0', 'Z'}, t) &&
          der::toTime(t, when) && when == der::secondsFromCivil(2049, 1, 1, 0, 0, 0));
    const std::string gt = "20261228123456.789+0130";
    der::Bytes g{0x18, uint8_t(gt.size())};
    g.insert(g.end(), gt.begin(), gt.end());
    CHECK(der::read(g, t) && der::toTime(t, when) && when == der::secondsFromCivil(2026, 12, 28, 11, 4, 56));
    CHECK(der::read(unhex("1806323032363133"), t) && !der::toTime(t, when));  // month 13, and too short

    int y, mo, d, h, mi, sec;
    for (int64_t x : {int64_t(0), int64_t(951782400), int64_t(4107542399), int64_t(-86401)}) {
        der::civilFromSeconds(x, y, mo, d, h, mi, sec);
        CHECK(der::secondsFromCivil(y, mo, d, h, mi, sec) == x);
    }
    der::civilFromSeconds(951782400, y, mo, d, h, mi, sec);  // a leap day
    CHECK(y == 2000 && mo == 2 && d == 29);

    der::Writer tw;
    tw.time(der::secondsFromCivil(2049, 12, 31, 23, 59, 59));
    tw.time(der::secondsFromCivil(2050, 1, 1, 0, 0, 0));
    CHECK(hex(tw.bytes()) == "170d3439313233313233353935395a" "180f32303530303130313030303030305a");
}

TEST_CASE("x509: a signer's certificate with its extensions") {
    auto c = cert(kPkiLeaf);
    REQUIRE(c);
    auto root = cert(kPkiRoot);
    REQUIRE(root);
    CHECK(c->version == 3);
    CHECK(hex(c->serial) == "00a1b2c3d4e5f60718");
    CHECK(c->signatureAlgorithm.oid == x509::oid::kSha256WithRsa && c->signatureAlgorithm == c->outerAlgorithm);
    CHECK(c->issuer == root->subject && c->issuer.toString() == "CN=Leyenda Test Root, O=Leyenda Test, C=ES");
    CHECK(c->subject.get(x509::oid::kCommonName) == "Garc\xc3\xad" "a P\xc3\xa9" "rez Ana - 12345678Z");
    CHECK(c->subject.get(x509::oid::kSerialNumber) == "IDCES-12345678Z");
    CHECK(c->subject.get(x509::oid::kGivenName) == "Ana" && c->subject.get(x509::oid::kSurname) == "Garc\xc3\xad" "a P\xc3\xa9" "rez");
    CHECK(c->notBefore == der::secondsFromCivil(2026, 12, 28, 0, 53, 24));
    CHECK(c->notAfter == der::secondsFromCivil(2029, 9, 23, 0, 53, 24));
    CHECK(c->keyAlgorithm.oid == x509::oid::kEcPublicKey && c->publicKey.size() == 65 && c->publicKey[0] == 4);
    der::Tlv curve;
    std::string curveOid;
    CHECK(der::read(c->keyAlgorithm.params, curve) && der::toOid(curve, curveOid) && curveOid == x509::oid::kP256);
    CHECK(c->hasKeyUsage && c->keyUsage == (x509::kDigitalSignature | x509::kNonRepudiation));
    CHECK(!c->isCa && c->extKeyUsage == std::vector<std::string>{"1.3.6.1.5.5.7.3.4"});
    CHECK(hex(c->subjectKeyId) == "49906fead7dcf33b11d17b31c13f6508b9bb084e");
    CHECK(c->authorityKeyId == root->subjectKeyId && !root->subjectKeyId.empty());
    CHECK(c->subjectAltNames.emails == std::vector<std::string>{"ana@example.test"});
    CHECK(c->subjectAltNames.dns == std::vector<std::string>{"example.test"});
    REQUIRE(c->subjectAltNames.directoryNames.size() == 1);
    CHECK(c->subjectAltNames.directoryNames[0].get(x509::oid::kSerialNumber) == "12345678Z");
    REQUIRE(c->subjectAltNames.others.size() == 1);
    CHECK(c->subjectAltNames.others[0].first == "1.3.6.1.4.1.5734.1.4");
    CHECK(c->ocspUrls == std::vector<std::string>{"http://ocsp.example.test"});
    CHECK(c->caIssuerUrls == std::vector<std::string>{"http://ca.example.test/root.crt"});
    CHECK(c->crlUrls == std::vector<std::string>{"http://crl.example.test/root.crl"});
    CHECK((c->policies == std::vector<std::string>{"0.4.0.194112.1.2", "1.3.6.1.4.1.99999.1"}));
    CHECK((c->qcStatements == std::vector<std::string>{"0.4.0.1862.1.1", "0.4.0.1862.1.4", "0.4.0.1862.1.6"}));
    CHECK(c->qcTypes == std::vector<std::string>{"0.4.0.1862.1.6.1"});
    const x509::Extension* ku = c->extension(x509::oid::kKeyUsage);
    CHECK(ku && ku->critical && !c->extension("1.2.3"));
    // the signed part spans the TBSCertificate
    der::Tlv tbs;
    CHECK(der::read(c->tbs(), c->tbs() + c->tbsLength, tbs, true) && tbs.next == c->tbs() + c->tbsLength);

    CHECK(root->isCa && root->pathLength == 1 && root->selfIssued() && root->keyUsage == (x509::kKeyCertSign | x509::kCrlSign));
    CHECK(root->keyAlgorithm.oid == x509::oid::kRsaEncryption && root->version == 3 && hex(root->serial) == "01");
}

TEST_CASE("x509: damaged certificates are refused, not half read") {
    const der::Bytes good = bytes(kPkiLeaf);
    for (size_t cut : {size_t(0), size_t(1), size_t(10), good.size() / 2, good.size() - 1})
        CHECK(!x509::parseCertificate(good.data(), cut));
    // every byte flipped in turn: either refused or read without crashing
    size_t read = 0;
    for (size_t i = 0; i < good.size(); i += 7) {
        der::Bytes bad = good;
        bad[i] ^= 0x5a;
        if (x509::parseCertificate(bad.data(), bad.size())) ++read;
    }
    CHECK(read < good.size() / 7);
}

TEST_CASE("x509: a CRL and its revoked entries") {
    auto crl = x509::parseCrl(kPkiCrl, sizeof kPkiCrl);
    REQUIRE(crl);
    auto root = cert(kPkiRoot);
    CHECK(crl->issuer == root->subject);
    CHECK(crl->nextUpdate - crl->thisUpdate == 30 * 86400);
    REQUIRE(crl->revoked.size() == 1);
    const auto* r = crl->find(der::Bytes{0x02});
    CHECK(r && r->reason == 1 && r->when == der::secondsFromCivil(2026, 12, 1, 0, 0, 0));
    CHECK(!crl->find(cert(kPkiLeaf)->serial));
    CHECK(crl->signatureAlgorithm.oid == x509::oid::kSha256WithRsa && crl->signature.size() == 256);
    CHECK(!x509::parseCrl(kPkiCrl, sizeof kPkiCrl - 3));
}

TEST_CASE("cms: a detached CAdES signature is read") {
    cms::SignedData sd;
    REQUIRE(cms::parseSignedData(kPkiCmsCades, sizeof kPkiCmsCades, sd));
    CHECK(sd.version == 1 && sd.contentType == cms::oid::kData && !sd.content);
    CHECK(sd.certificates.size() == 2 && sd.signers.size() == 1);
    const cms::SignerInfo& si = sd.signers[0];
    auto signer = sd.signerCertificate(si);
    REQUIRE(signer);
    CHECK(signer->encoding == bytes(kPkiLeaf));
    CHECK(si.digestAlgorithm.oid == x509::oid::kSha256 && si.signatureAlgorithm.oid == x509::oid::kEcdsaSha256);
    CHECK(si.contentType() == cms::oid::kData);
    CHECK(si.messageDigest() == cms::digest(crypto::Hash::Sha256, kPkiContent, sizeof kPkiContent));
    int64_t when;
    CHECK(si.signingTime(when) && when > der::secondsFromCivil(2026, 12, 1, 0, 0, 0));
    crypto::Hash::Algorithm algo;
    der::Bytes h;
    CHECK(si.signingCertificateHash(algo, h) && algo == crypto::Hash::Sha256 &&
          h == cms::digest(crypto::Hash::Sha256, kPkiLeaf, sizeof kPkiLeaf));
    // what the signature covers: the attributes re-tagged as a SET
    CHECK(si.signedAttrsDer.size() > 100 && si.signedAttrsDer[0] == der::kSet);
    der::Tlv t;
    CHECK(der::read(si.signedAttrsDer, t, true) && t.next == si.signedAttrsDer.data() + si.signedAttrsDer.size());
    CHECK(si.unsignedAttrs.empty());
    // the padding after a signature in a PDF does not matter
    der::Bytes padded = bytes(kPkiCmsCades);
    padded.resize(padded.size() + 1000, 0);
    cms::SignedData again;
    CHECK(cms::parseSignedData(padded.data(), padded.size(), again) && again.signers.size() == 1);
}

TEST_CASE("cms: RSA-PSS parameters, and BER with the content inside") {
    cms::SignedData pss;
    REQUIRE(cms::parseSignedData(kPkiCmsPss, sizeof kPkiCmsPss, pss));
    REQUIRE(pss.signers.size() == 1);
    CHECK(pss.signers[0].signatureAlgorithm.oid == x509::oid::kRsaPss);
    CHECK(pss.signers[0].digestAlgorithm.oid == x509::oid::kSha384);
    CHECK(pss.signers[0].messageDigest() == cms::digest(crypto::Hash::Sha384, kPkiContent, sizeof kPkiContent));
    CHECK(pss.signers[0].signature.size() == 256);

    cms::SignedData ber;
    REQUIRE(cms::parseSignedData(kPkiCmsBer, sizeof kPkiCmsBer, ber));
    REQUIRE(ber.content.has_value());
    CHECK(*ber.content == bytes(kPkiContent));
    REQUIRE(ber.signers.size() == 1);
    CHECK(ber.signers[0].messageDigest() == cms::digest(crypto::Hash::Sha256, kPkiContent, sizeof kPkiContent));
    CHECK(ber.signerCertificate(ber.signers[0]) != nullptr);

    for (size_t cut : {size_t(5), sizeof kPkiCmsCades / 2, sizeof kPkiCmsCades - 2}) {
        cms::SignedData bad;
        CHECK(!cms::parseSignedData(kPkiCmsCades, cut, bad));
    }
}

TEST_CASE("pubkey: RSA PKCS#1 v1.5, RSA-PSS and ECDSA values verify; altered ones do not") {
    using pubkey::Result;
    auto check = [](const x509::Certificate& key, const x509::AlgorithmId& alg, crypto::Hash::Algorithm h,
                    const der::Bytes& digest, const der::Bytes& sig) {
        return pubkey::verify(key.keyAlgorithm, key.publicKey, alg, h, digest.data(), digest.size(), sig.data(),
                              sig.size());
    };
    // ECDSA P-256 with SHA-256: a CAdES signature's signed attributes
    cms::SignedData cades;
    REQUIRE(cms::parseSignedData(kPkiCmsCades, sizeof kPkiCmsCades, cades));
    const cms::SignerInfo& si = cades.signers[0];
    auto leaf = cades.signerCertificate(si);
    REQUIRE(leaf);
    const der::Bytes attrs = cms::digest(crypto::Hash::Sha256, si.signedAttrsDer.data(), si.signedAttrsDer.size());
    CHECK(check(*leaf, si.signatureAlgorithm, crypto::Hash::Sha256, attrs, si.signature) == Result::Valid);
    // the key type alone names the algorithm, as some signers write it
    CHECK(check(*leaf, {std::string(x509::oid::kEcPublicKey), {}}, crypto::Hash::Sha256, attrs, si.signature) ==
          Result::Valid);
    der::Bytes other = attrs;
    other[3] ^= 1;
    CHECK(check(*leaf, si.signatureAlgorithm, crypto::Hash::Sha256, other, si.signature) == Result::Invalid);
    der::Bytes sig = si.signature;
    sig[sig.size() - 1] ^= 0x10;
    CHECK(check(*leaf, si.signatureAlgorithm, crypto::Hash::Sha256, attrs, sig) == Result::Invalid);
    sig = si.signature;
    sig.push_back(0);  // not DER
    CHECK(check(*leaf, si.signatureAlgorithm, crypto::Hash::Sha256, attrs, sig) == Result::Invalid);
    // the algorithm names another digest than the one given; a digest of the wrong size
    const der::Bytes attrs384 = cms::digest(crypto::Hash::Sha384, si.signedAttrsDer.data(), si.signedAttrsDer.size());
    CHECK(check(*leaf, si.signatureAlgorithm, crypto::Hash::Sha384, attrs384, si.signature) == Result::Invalid);
    CHECK(check(*leaf, si.signatureAlgorithm, crypto::Hash::Sha384, attrs, si.signature) == Result::Invalid);
    // an RSA algorithm for an EC key
    CHECK(check(*leaf, {std::string(x509::oid::kSha256WithRsa), {}}, crypto::Hash::Sha256, attrs, si.signature) ==
          Result::Invalid);

    // RSA-PSS with SHA-384
    cms::SignedData pss;
    REQUIRE(cms::parseSignedData(kPkiCmsPss, sizeof kPkiCmsPss, pss));
    const cms::SignerInfo& ps = pss.signers[0];
    auto rsaSigner = pss.signerCertificate(ps);
    REQUIRE(rsaSigner);
    const der::Bytes pd = cms::digest(crypto::Hash::Sha384, ps.signedAttrsDer.data(), ps.signedAttrsDer.size());
    CHECK(check(*rsaSigner, ps.signatureAlgorithm, crypto::Hash::Sha384, pd, ps.signature) == Result::Valid);
    sig = ps.signature;
    sig[100] ^= 1;
    CHECK(check(*rsaSigner, ps.signatureAlgorithm, crypto::Hash::Sha384, pd, sig) == Result::Invalid);
    // the same value read as PKCS#1 v1.5 does not verify; PSS parameters naming SHA-256 disagree with SHA-384
    CHECK(check(*rsaSigner, {std::string(x509::oid::kRsaEncryption), {}}, crypto::Hash::Sha384, pd, ps.signature) ==
          Result::Invalid);
    x509::AlgorithmId pss256{std::string(x509::oid::kRsaPss), cms::signatureAlgorithm(cms::KeyType::RsaPss,
                                                                                      crypto::Hash::Sha256).params};
    CHECK(check(*rsaSigner, pss256, crypto::Hash::Sha384, pd, ps.signature) == Result::Invalid);

    // RSA PKCS#1 v1.5 with SHA-256: the root's signature on the signer's certificate
    auto root = x509::parseCertificate(kPkiRoot, sizeof kPkiRoot);
    REQUIRE(root);
    const der::Bytes tbs = cms::digest(crypto::Hash::Sha256, leaf->tbs(), leaf->tbsLength);
    CHECK(leaf->signatureAlgorithm.oid == x509::oid::kSha256WithRsa);
    CHECK(check(*root, leaf->signatureAlgorithm, crypto::Hash::Sha256, tbs, leaf->signature) == Result::Valid);
    CHECK(check(*leaf, leaf->signatureAlgorithm, crypto::Hash::Sha256, tbs, leaf->signature) == Result::Invalid);
    other = tbs;
    other[0] ^= 0x80;
    CHECK(check(*root, leaf->signatureAlgorithm, crypto::Hash::Sha256, other, leaf->signature) == Result::Invalid);

    // keys and algorithms not handled
    x509::Certificate dsa = *root;
    dsa.keyAlgorithm = {"1.2.840.10040.4.1", {}};
    CHECK(check(dsa, leaf->signatureAlgorithm, crypto::Hash::Sha256, tbs, leaf->signature) == Result::Unsupported);
    CHECK(check(*root, {"1.2.840.113549.1.1.14", {}}, crypto::Hash::Sha256, tbs, leaf->signature) ==
          Result::Unsupported);
    x509::Certificate empty = *root;
    empty.publicKey.clear();
    CHECK(check(empty, leaf->signatureAlgorithm, crypto::Hash::Sha256, tbs, leaf->signature) == Result::Invalid);
}

TEST_CASE("cms: signed attributes and SignedData for a PAdES signature") {
    const der::Bytes leaf = bytes(kPkiLeaf), root = bytes(kPkiRoot);
    cms::SignedAttributesInput in;
    in.messageDigest = cms::digest(crypto::Hash::Sha256, kPkiContent, sizeof kPkiContent);
    in.signerCertificate = leaf;
    const der::Bytes attrs = cms::signedAttributes(in);
    der::Tlv t;
    REQUIRE(der::read(attrs, t, true));
    CHECK(t.tag == der::kSet && der::children(t, true).size() == 3);

    // the signing-certificate-v2 value is the same as another implementation writes for this certificate
    cms::SignedData ref;
    REQUIRE(cms::parseSignedData(kPkiCmsCades, sizeof kPkiCmsCades, ref));
    const cms::Attribute* theirs = ref.signers[0].signedAttr(cms::oid::kSigningCertificateV2);
    REQUIRE(theirs);

    // a SignedData around a signature value; read back, it names the same attributes and signer
    const uint8_t raw[64] = {0x80, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21,
                             22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 0, 0, 0x7f, 1, 2, 3, 4, 5, 6, 7, 8, 9,
                             10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};
    cms::SignedDataInput sdi;
    sdi.signedAttrs = attrs;
    sdi.signatureAlgorithm = cms::signatureAlgorithm(cms::KeyType::Ecdsa, crypto::Hash::Sha256);
    sdi.signature = cms::ecdsaRawToDer(raw, sizeof raw);
    sdi.signerCertificate = leaf;
    sdi.chain = {root};
    const der::Bytes out = cms::signedData(sdi);
    cms::SignedData sd;
    REQUIRE(cms::parseSignedData(out.data(), out.size(), sd));
    REQUIRE(sd.signers.size() == 1);
    const cms::SignerInfo& si = sd.signers[0];
    CHECK(si.signedAttrsDer == attrs);
    CHECK(si.messageDigest() == in.messageDigest && si.contentType() == cms::oid::kData);
    int64_t when;
    CHECK(!si.signingTime(when));  // PAdES puts the time in /M, not in the CMS
    const cms::Attribute* ours = si.signedAttr(cms::oid::kSigningCertificateV2);
    CHECK(ours && ours->values == theirs->values);
    CHECK(sd.certificates.size() == 2 && sd.signerCertificate(si) && sd.signerCertificate(si)->encoding == leaf);
    CHECK(!sd.content && sd.digestAlgorithms.size() == 1 && sd.digestAlgorithms[0].params.empty());
    // r gains a zero byte for its top bit; s loses its leading zeros
    CHECK(hex(si.signature) == "3043022100800102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
                               "021e7f0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d");
    CHECK(der::read(out, t, true));  // all of it DER
    CHECK(cms::ecdsaRawToDer(raw, 63).empty());

    // SHA-384: the hash algorithm is named in signing-certificate-v2; with a policy
    cms::SignedAttributesInput in384 = in;
    in384.digestAlgorithm = crypto::Hash::Sha384;
    in384.messageDigest = cms::digest(crypto::Hash::Sha384, kPkiContent, sizeof kPkiContent);
    cms::SignaturePolicy pol;
    pol.oid = "2.16.724.1.3.1.1.2.1.9";
    pol.hash = unhex("1bbae8b9c7fad34f9fd37affa346c0390e9602cd");
    pol.uri = "https://example.test/policy.pdf";
    in384.policy = pol;
    const der::Bytes attrs384 = cms::signedAttributes(in384);
    sdi.signedAttrs = attrs384;
    sdi.digestAlgorithm = crypto::Hash::Sha384;
    const der::Bytes out384 = cms::signedData(sdi);
    cms::SignedData sd384;
    REQUIRE(cms::parseSignedData(out384.data(), out384.size(), sd384));
    crypto::Hash::Algorithm algo;
    der::Bytes h;
    CHECK(sd384.signers[0].signingCertificateHash(algo, h) && algo == crypto::Hash::Sha384 &&
          h == cms::digest(crypto::Hash::Sha384, leaf.data(), leaf.size()));
    const cms::Attribute* p = sd384.signers[0].signedAttr(cms::oid::kSignaturePolicyId);
    REQUIRE(p);
    CHECK(p->values.size() == 1 && hex(p->values[0]).find("060a608554010301010201") != std::string::npos);
    CHECK(sd384.signers[0].signedAttrs.size() == 4);

    // an unsigned attribute added later leaves the signed parts as they were
    cms::Attribute ts{std::string(cms::oid::kSignatureTimeStamp), {bytes(kPkiTsr)}};
    const der::Bytes withTs = cms::addUnsignedAttribute(out.data(), out.size(), ts);
    cms::SignedData sdTs;
    REQUIRE(cms::parseSignedData(withTs.data(), withTs.size(), sdTs));
    CHECK(sdTs.signers[0].signedAttrsDer == attrs && sdTs.signers[0].signature == si.signature);
    REQUIRE(sdTs.signers[0].unsignedAttr(cms::oid::kSignatureTimeStamp));
    CHECK(sdTs.signers[0].unsignedAttr(cms::oid::kSignatureTimeStamp)->values[0] == bytes(kPkiTsr));
    CHECK(cms::addUnsignedAttribute(out.data(), 10, ts).empty());
}

TEST_CASE("cms: signature algorithms and DigestInfo") {
    auto rsa = cms::signatureAlgorithm(cms::KeyType::Rsa, crypto::Hash::Sha512);
    CHECK(rsa.oid == x509::oid::kSha512WithRsa && hex(rsa.params) == "0500");
    auto ec = cms::signatureAlgorithm(cms::KeyType::Ecdsa, crypto::Hash::Sha384);
    CHECK(ec.oid == x509::oid::kEcdsaSha384 && ec.params.empty());
    auto pss = cms::signatureAlgorithm(cms::KeyType::RsaPss, crypto::Hash::Sha256);
    CHECK(pss.oid == x509::oid::kRsaPss);
    // RSASSA-PSS-params: SHA-256, MGF1 with SHA-256, salt 32
    CHECK(hex(pss.params) == "3034a00f300d06096086480165030402010500a11c301a06092a864886f70d010108300d0609608648016503"
                             "0402010500a203020120");
    // DigestInfo for SHA-256 (RFC 8017 9.2 note 1 prefix)
    const der::Bytes d(32, 0xab);
    CHECK(hex(cms::digestInfo(crypto::Hash::Sha256, d)).substr(0, 38) == "3031300d060960864801650304020105000420");
}

TEST_CASE("tsp: a time-stamp request and reply") {
    tsp::Request req;
    req.imprint = cms::digest(crypto::Hash::Sha256, kPkiContent, sizeof kPkiContent);
    req.nonce = unhex("5690ff43ae04a431");
    const der::Bytes q = tsp::request(req);
    der::Tlv t;
    REQUIRE(der::read(q, t, true));
    CHECK(hex(q) == "3041020101302f300b0609608648016503040201" "0420" + hex(req.imprint) + "02085690ff43ae04a4310101ff");

    tsp::Response resp;
    REQUIRE(tsp::parseResponse(kPkiTsr, sizeof kPkiTsr, resp));
    CHECK(resp.status == 0 && !resp.token.empty());
    CHECK(resp.info.policy == "1.3.6.1.4.1.99999.2.1" && resp.info.hashOid == x509::oid::kSha256);
    CHECK(resp.info.imprint == req.imprint && hex(resp.info.serial) == "0b");
    CHECK(resp.info.genTime == der::secondsFromCivil(2026, 12, 28, 0, 53, 46));
    CHECK(resp.info.accuracyMicros == 1000000 + 500000 + 100);
    REQUIRE(resp.info.tsa.directoryNames.size() == 1);
    CHECK(resp.info.tsa.directoryNames[0].get(x509::oid::kCommonName) == "Leyenda Test TSA");
    REQUIRE(resp.signedData.signers.size() == 1);
    auto tsaCert = resp.signedData.signerCertificate(resp.signedData.signers[0]);
    CHECK(tsaCert && tsaCert->encoding == bytes(kPkiTsa));
    CHECK(tsp::check(resp, req) == tsp::Check::Ok);

    tsp::Request other = req;
    other.nonce = unhex("01");
    CHECK(tsp::check(resp, other) == tsp::Check::WrongNonce);
    other = req;
    other.imprint[0] ^= 1;
    CHECK(tsp::check(resp, other) == tsp::Check::WrongImprint);
    other = req;
    other.hashAlgorithm = crypto::Hash::Sha384;
    CHECK(tsp::check(resp, other) == tsp::Check::WrongImprint);
    // the nonce compares as a number, however it is padded
    other = req;
    other.nonce = unhex("005690ff43ae04a431");
    CHECK(tsp::check(resp, other) == tsp::Check::Ok);

    // the token alone, as a signature-time-stamp attribute holds it
    cms::SignedData sd;
    tsp::TstInfo info;
    CHECK(tsp::parseToken(resp.token.data(), resp.token.size(), sd, info) && info.genTime == resp.info.genTime);
    CHECK(!tsp::parseToken(kPkiCmsCades, sizeof kPkiCmsCades, sd, info));

    // a rejection
    const der::Bytes rejected = unhex("3009300702010203020780");  // rejection, badAlg
    tsp::Response no;
    CHECK(tsp::parseResponse(rejected.data(), rejected.size(), no) && no.status == 2 && no.token.empty());
    CHECK(no.failInfo == 1u);
    CHECK(tsp::check(no, req) == tsp::Check::NotGranted);
}

TEST_CASE("ocsp: a request and a response") {
    auto leaf = cert(kPkiLeaf), root = cert(kPkiRoot), tsa = cert(kPkiTsa), responder = cert(kPkiOcsp);
    REQUIRE((leaf && root && tsa && responder));
    // the same request bytes as another implementation sends for these certificates and nonce
    const der::Bytes nonce = unhex("6a50908424a2285ee8dd083a67d1290a");
    const der::Bytes q = ocsp::request({ocsp::certId(*leaf, *root), ocsp::certId(*tsa, *root)}, nonce);
    CHECK(q == bytes(kPkiOcspRequest));

    ocsp::Response r;
    REQUIRE(ocsp::parseResponse(kPkiOcspResponse, sizeof kPkiOcspResponse, r));
    CHECK(r.status == 0 && r.responses.size() == 2);
    CHECK(r.responderName.get(x509::oid::kCommonName) == "Leyenda Test OCSP" && r.responderKeyHash.empty());
    CHECK(r.producedAt == der::secondsFromCivil(2026, 12, 28, 0, 53, 46));
    CHECK(r.nonce == nonce);
    const ocsp::SingleResponse* good = r.find(*leaf, *root);
    REQUIRE(good);
    CHECK(good->status == ocsp::SingleResponse::Good && good->nextUpdate - good->thisUpdate == 7 * 86400);
    const ocsp::SingleResponse* revoked = r.find(*tsa, *root);
    REQUIRE(revoked);
    CHECK(revoked->status == ocsp::SingleResponse::Revoked && revoked->reason == 1 &&
          revoked->revokedAt == der::secondsFromCivil(2026, 12, 1, 0, 0, 0));
    CHECK(!r.find(*responder, *root) && !r.find(*leaf, *leaf));
    CHECK(r.signatureAlgorithm.oid == x509::oid::kEcdsaSha256 && !r.signature.empty());
    REQUIRE(r.certificates.size() >= 1);
    CHECK(r.certificates[0]->encoding == bytes(kPkiOcsp));
    der::Tlv tbs;
    CHECK(der::read(r.tbs(), r.tbs() + r.tbsLength, tbs, true) && tbs.tag == der::kSequence);

    // the BasicOCSPResponse alone, as a DSS holds it
    ocsp::Response basic;
    CHECK(ocsp::parseResponse(r.basic.data(), r.basic.size(), basic, true) && basic.responses.size() == 2);
    // an unsuccessful response carries no body
    const der::Bytes later = unhex("30030a0103");
    ocsp::Response l;
    CHECK(ocsp::parseResponse(later.data(), later.size(), l) && l.status == 3 && l.responses.empty());
    CHECK(!ocsp::parseResponse(kPkiOcspResponse, sizeof kPkiOcspResponse / 2, l));
}
