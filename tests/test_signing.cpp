// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Signing through the C API: a session prepared, stored and resumed, its signature set and the file written.
#include <leyendapdf/leyendapdf.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "check.h"
#include "fixtures/sign_pki.inc"
#include "pdf_builder.h"
#include "sign/cms.h"
#include "sign/der.h"
#include "syntax/crypto.h"

using namespace leyenda;
using namespace leyenda::test;

#define REQUIRE(cond)                       \
    do {                                    \
        const bool required_ = bool(cond);  \
        CHECK(required_);                   \
        if (!required_) return;             \
    } while (0)

namespace {

std::string readFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

void writeFile(const std::string& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// Two 100 x 100 pages; with 'field', an unsigned signature field "Approval" with a widget on the first.
std::string twoPages(bool compressed, bool field) {
    PdfBuilder b;
    b.add(field ? "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R] >> >>" : "<< /Type /Catalog /Pages 2 0 R >>");
    b.add("<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 /MediaBox [0 0 100 100] >>");
    b.add(field ? "<< /Type /Page /Parent 2 0 R /Annots [5 0 R] >>" : "<< /Type /Page /Parent 2 0 R >>");
    b.add("<< /Type /Page /Parent 2 0 R >>");
    if (field) b.add("<< /Type /Annot /Subtype /Widget /FT /Sig /T (Approval) /Rect [10 10 90 40] /P 3 0 R /F 4 >>");
    return compressed ? b.buildCompressed() : b.build();
}

std::vector<uint8_t> sessionData(const lp_sign_session* s, int what) {
    const int64_t n = lp_sign_session_data(s, what, nullptr, 0);
    if (n < 0) return {};
    std::vector<uint8_t> v(static_cast<size_t>(n));
    lp_sign_session_data(s, what, v.data(), v.size());
    return v;
}

void leafOptions(lp_sign_options& o, const void* const* chain, const size_t* sizes) {
    lp_sign_options_init(&o);
    o.key_type = LP_SIGN_ECDSA;
    o.certificate = kPkiLeaf;
    o.certificate_size = sizeof kPkiLeaf;
    o.chain = chain;
    o.chain_sizes = sizes;
    o.chain_count = 1;
}

// The last signature dictionary of the file: its byte range covers the file but for /Contents, whose CMS names
// the digest of that range and the signed attributes 'attrs'.
void checkSigned(const std::string& file, const std::vector<uint8_t>& attrs, size_t certificates) {
    const size_t at = file.rfind("/ByteRange");
    REQUIRE(at != std::string::npos);
    const char* p = file.c_str() + file.find('[', at) + 1;
    uint64_t r[4];
    for (uint64_t& v : r) v = std::strtoull(p, const_cast<char**>(&p), 10);
    CHECK(r[0] == 0);
    REQUIRE(r[1] < r[2] && r[2] + r[3] == file.size());
    CHECK(file[r[1]] == '<' && file[r[2] - 1] == '>');
    crypto::Hash h(crypto::Hash::Sha256);
    h.update(reinterpret_cast<const uint8_t*>(file.data()), r[1]);
    h.update(reinterpret_cast<const uint8_t*>(file.data()) + r[2], r[3]);
    der::Bytes digest(32);
    h.finish(digest.data());
    std::string bytes;
    for (uint64_t i = r[1] + 1; i + 1 < r[2] - 1; i += 2)
        bytes += char(std::strtoul(file.substr(i, 2).c_str(), nullptr, 16));
    cms::SignedData sd;
    REQUIRE(cms::parseSignedData(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), sd));
    REQUIRE(sd.signers.size() == 1);
    CHECK(sd.signers[0].messageDigest() == digest);
    CHECK(sd.signers[0].signedAttrsDer == attrs);
    CHECK(sd.certificates.size() == certificates);
    CHECK(sd.signerCertificate(sd.signers[0]) != nullptr);
    CHECK(!sd.content);
}

}  // namespace

TEST_CASE("signing: prepared, signed, written in place, and the document stands for the signed file") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    for (bool compressed : {false, true}) {
        const std::string original = twoPages(compressed, false);
        const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-new.pdf";
        writeFile(path, original);
        lp_context* ctx = nullptr;
        CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
        lp_document* doc = nullptr;
        REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);

        lp_sign_options o;
        leafOptions(o, chain, sizes);
        o.rect[0] = 10;
        o.rect[1] = 60;
        o.rect[2] = 90;
        o.rect[3] = 90;
        o.reason = "Aprobado";
        o.location = "Madrid";
        o.time = 1798761600;  // 2027-01-01
        lp_sign_session* s = nullptr;
        REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK && s);
        CHECK(!lp_document_is_dirty(doc));
        CHECK(readFile(path) == original);  // nothing written yet
        const std::vector<uint8_t> attrs = sessionData(s, LP_SIGN_DATA_ATTRIBUTES);
        CHECK(attrs.size() > 100 && attrs[0] == 0x31);
        CHECK(sessionData(s, LP_SIGN_DATA_DIGEST).size() == 32);
        CHECK(lp_sign_session_data(s, LP_SIGN_DATA_DIGEST_INFO, nullptr, 0) == -1);  // RSA only
        CHECK(lp_sign_session_data(s, LP_SIGN_DATA_SIGNATURE, nullptr, 0) == -1);    // not yet
        CHECK(lp_sign_session_data(s, 99, nullptr, 0) == -1);

        // r and s as a key store gives them; a raw form is refused for keys other than ECDSA
        std::vector<uint8_t> rs(64, 0x11);
        std::fill(rs.begin() + 32, rs.end(), 0x82);
        CHECK(lp_sign_session_write(s, doc, path.c_str()) == LP_ERR_ARGUMENT);  // no signature value yet
        CHECK(lp_sign_session_set_signature(s, rs.data(), 63, LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
        CHECK(lp_sign_session_set_signature(s, rs.data(), rs.size(), 4) == LP_ERR_ARGUMENT);
        CHECK(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
        CHECK(sessionData(s, LP_SIGN_DATA_SIGNATURE).size() > 1000);
        CHECK(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
        lp_sign_session_close(s);

        const std::string signedFile = readFile(path);
        CHECK(signedFile.size() > original.size() && signedFile.compare(0, original.size(), original) == 0);
        checkSigned(signedFile, attrs, 2);
        CHECK(!lp_document_is_dirty(doc));
        CHECK(lp_document_file_state(doc) == LP_FILE_UNCHANGED);
        // the document open, and the file opened again, show the signature
        lp_document* again = nullptr;
        REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &again) == LP_OK);
        for (lp_document* d : {doc, again}) {
            lp_signatures* sigs = nullptr;
            REQUIRE(lp_document_signatures(d, &sigs) == LP_OK);
            REQUIRE(lp_signatures_count(sigs) == 1);
            lp_signature sg;
            lp_signature_init(&sg);
            CHECK(lp_signatures_get(sigs, 0, &sg) == LP_OK);
            CHECK(std::string(sg.field_name) == "Signature1");
            CHECK(sg.is_signed && sg.byte_range_ok && sg.covers_revision && sg.revision == 1);
            CHECK(std::string(sg.sub_filter) == "ETSI.CAdES.detached" && std::string(sg.filter) == "Adobe.PPKLite");
            CHECK(std::string(sg.reason) == "Aprobado" && std::string(sg.location) == "Madrid");
            CHECK(std::string(sg.time) == "D:20270101000000Z");
            CHECK(sg.verdict == LP_SIGNATURE_UNCHANGED);
            lp_signature_widget w;
            lp_signature_widget_init(&w);
            CHECK(lp_signatures_widget(sigs, 0, 0, &w) == LP_OK && w.page == 0 && w.visible && w.x0 == 10 && w.y1 == 90);
            lp_signatures_close(sigs);
        }
        lp_document_close(again);

        // a second signature keeps the first, which still covers its revision
        REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
        const std::vector<uint8_t> attrs2 = sessionData(s, LP_SIGN_DATA_ATTRIBUTES);
        CHECK(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
        CHECK(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
        lp_sign_session_close(s);
        CHECK(lp_document_file_state(doc) == LP_FILE_UNCHANGED);  // it stands for the file written
        const std::string twice = readFile(path);
        CHECK(twice.compare(0, signedFile.size(), signedFile) == 0);
        checkSigned(twice, attrs2, 2);
        lp_signatures* sigs = nullptr;
        REQUIRE(lp_document_signatures(doc, &sigs) == LP_OK);
        CHECK(lp_signatures_count(sigs) == 2);
        lp_signature sg;
        lp_signature_init(&sg);
        CHECK(lp_signatures_get(sigs, 0, &sg) == LP_OK && sg.covers_revision && sg.revision == 1 &&
              sg.verdict != LP_SIGNATURE_CHANGED_NOT_ALLOWED);
        CHECK(lp_signatures_get(sigs, 1, &sg) == LP_OK && std::string(sg.field_name) == "Signature2" && sg.revision == 2);
        lp_signatures_close(sigs);
        lp_document_close(doc);
        lp_context_destroy(ctx);
    }
}

TEST_CASE("signing: an existing field, a session stored and resumed with another document, and refusals") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    const std::string original = twoPages(false, true);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-field.pdf";
    const std::string out = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-field-signed.pdf";
    writeFile(path, original);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    lp_sign_session* s = nullptr;
    // refusals
    CHECK(lp_document_sign_prepare(doc, nullptr, &s) == LP_ERR_ARGUMENT && !s);
    o.digest = 7;
    CHECK(lp_document_sign_prepare(doc, &o, &s) == LP_ERR_ARGUMENT);
    o.digest = LP_SIGN_SHA256;
    o.certificate_size = 10;
    CHECK(lp_document_sign_prepare(doc, &o, &s) == LP_ERR_FORMAT);
    o.certificate_size = sizeof kPkiLeaf;
    o.field = "New.Name";
    CHECK(lp_document_sign_prepare(doc, &o, &s) == LP_ERR_ARGUMENT);
    o.field = nullptr;
    o.page = 5;
    CHECK(lp_document_sign_prepare(doc, &o, &s) == LP_ERR_ARGUMENT);
    o.page = 0;

    // into the existing field, the session stored and the first session closed unused
    o.field = "Approval";
    o.digest = LP_SIGN_SHA384;
    REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
    const std::vector<uint8_t> stored = sessionData(s, LP_SIGN_DATA_SESSION);
    const std::vector<uint8_t> attrs = sessionData(s, LP_SIGN_DATA_ATTRIBUTES);
    CHECK(sessionData(s, LP_SIGN_DATA_DIGEST).size() == 48);
    lp_sign_session_close(s);
    lp_document_close(doc);

    lp_sign_session* r = nullptr;
    CHECK(lp_sign_session_load(stored.data(), stored.size() - 1, &r) == LP_ERR_FORMAT && !r);
    std::vector<uint8_t> damaged = stored;
    damaged[damaged.size() / 2] ^= 1;
    if (lp_sign_session_load(damaged.data(), damaged.size(), &r) == LP_OK) lp_sign_session_close(r);
    r = nullptr;
    REQUIRE(lp_sign_session_load(stored.data(), stored.size(), &r) == LP_OK && r);
    CHECK(sessionData(r, LP_SIGN_DATA_ATTRIBUTES) == attrs);
    CHECK(sessionData(r, LP_SIGN_DATA_SESSION) == stored);
    std::vector<uint8_t> rs(64, 0x21);
    CHECK(lp_sign_session_set_signature(r, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    // the stored session has the signature now: stored again and loaded, it writes the same
    const std::vector<uint8_t> withSignature = sessionData(r, LP_SIGN_DATA_SESSION);

    // another document of other bytes is refused; one opened from the same file is signed to another path
    lp_document* other = nullptr;
    const std::string plain = twoPages(false, false);
    REQUIRE(lp_document_open_memory(ctx, plain.data(), plain.size(), nullptr, nullptr, nullptr, &other) == LP_OK);
    CHECK(lp_sign_session_write(r, other, out.c_str()) == LP_ERR_ARGUMENT);
    lp_document_close(other);
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    CHECK(lp_sign_session_write(r, doc, out.c_str()) == LP_OK);
    lp_sign_session_close(r);
    CHECK(readFile(path) == original);
    // the document, though not the one prepared, stands for the file written
    CHECK(!lp_document_is_dirty(doc));
    {
        lp_signatures* now = nullptr;
        REQUIRE(lp_document_signatures(doc, &now) == LP_OK);
        CHECK(lp_signatures_count(now) == 1);
        lp_signatures_close(now);
    }
    const std::string signedFile = readFile(out);
    CHECK(signedFile.compare(0, original.size(), original) == 0);
    {
        const size_t at = signedFile.rfind("/ByteRange");
        REQUIRE(at != std::string::npos);
        // SHA-384: checked by its length in the CMS, the range as for SHA-256
        cms::SignedData sd;
        const size_t lt = signedFile.find('<', at), gt = signedFile.find('>', lt);
        std::string bytes;
        for (size_t i = lt + 1; i + 1 < gt; i += 2) bytes += char(std::strtoul(signedFile.substr(i, 2).c_str(), nullptr, 16));
        REQUIRE(cms::parseSignedData(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), sd));
        CHECK(sd.signers.size() == 1 && sd.signers[0].messageDigest().size() == 48 && sd.signers[0].signedAttrsDer == attrs);
    }
    lp_document* again = nullptr;
    REQUIRE(lp_document_open_file(ctx, out.c_str(), nullptr, &again) == LP_OK);
    lp_signatures* sigs = nullptr;
    REQUIRE(lp_document_signatures(again, &sigs) == LP_OK);
    REQUIRE(lp_signatures_count(sigs) == 1);
    lp_signature sg;
    lp_signature_init(&sg);
    CHECK(lp_signatures_get(sigs, 0, &sg) == LP_OK && std::string(sg.field_name) == "Approval" && sg.is_signed &&
          sg.covers_revision);
    lp_signature_widget w;
    lp_signature_widget_init(&w);
    CHECK(lp_signatures_widget(sigs, 0, 0, &w) == LP_OK && w.page == 0 && w.x0 == 10);
    lp_signatures_close(sigs);
    // the signed field is not signed again
    CHECK(lp_document_sign_prepare(again, &o, &s) == LP_ERR_ARGUMENT);
    lp_document_close(again);

    // the session with its signature, loaded again, writes the same file from the unsigned one, not the signed one
    REQUIRE(lp_sign_session_load(withSignature.data(), withSignature.size(), &r) == LP_OK);
    const std::string out2 = out + "2";
    CHECK(lp_sign_session_write(r, doc, out2.c_str()) == LP_ERR_ARGUMENT);
    lp_document* fresh = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &fresh) == LP_OK);
    CHECK(lp_sign_session_write(r, fresh, out2.c_str()) == LP_OK);
    CHECK(readFile(out2) == signedFile);
    lp_sign_session_close(r);
    lp_document_close(fresh);

    // unsaved edits are saved first; a signature too large for the space kept is refused
    CHECK(lp_document_set_annot_contents(doc, 0, "nothing", "x") != LP_OK);
    o.field = nullptr;
    o.reserve = 64;
    REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
    CHECK(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
    lp_sign_session_close(s);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("signing: the AGE signature policy, without a reason in the signature dictionary") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    const std::string original = twoPages(false, false);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-policy.pdf";
    writeFile(path, original);
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    o.reason = "Aprobado";
    o.policy = 7;
    lp_sign_session* s = nullptr;
    CHECK(lp_document_sign_prepare(doc, &o, &s) == LP_ERR_ARGUMENT && !s);
    o.policy = LP_SIGN_POLICY_AGE_1_9;
    REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
    const std::vector<uint8_t> attrs = sessionData(s, LP_SIGN_DATA_ATTRIBUTES);
    std::vector<uint8_t> rs(64, 0x41);
    CHECK(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    CHECK(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
    lp_sign_session_close(s);
    const std::string file = readFile(path);
    checkSigned(file, attrs, 2);
    CHECK(file.find("/Reason", original.size()) == std::string::npos);
    // the policy: its OID, the SHA-1 of its document and where it is
    const size_t lt = file.find('<', file.rfind("/Contents")), gt = file.find('>', lt);
    std::string bytes;
    for (size_t i = lt + 1; i + 1 < gt; i += 2) bytes += char(std::strtoul(file.substr(i, 2).c_str(), nullptr, 16));
    cms::SignedData sd;
    REQUIRE(cms::parseSignedData(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), sd) && sd.signers.size() == 1);
    const cms::Attribute* pol = sd.signers[0].signedAttr(cms::oid::kSignaturePolicyId);
    REQUIRE(pol && pol->values.size() == 1);
    const std::string v(pol->values[0].begin(), pol->values[0].end());
    CHECK(v.find("\x06\x0a\x60\x85\x54\x01\x03\x01\x01\x02\x01\x09") != std::string::npos);  // 2.16.724.1.3.1.1.2.1.9
    CHECK(v.find("\x1b\xba\xe8\xb9\xc7\xfa\xd3\x4f\x9f\xd3\x7a\xff\xa3\x46\xc0\x39\x0e\x96\x02\xcd") != std::string::npos);
    CHECK(v.find("https://sede.administracion.gob.es/politica_de_firma_anexo_1.pdf") != std::string::npos);
    lp_signatures* sigs = nullptr;
    REQUIRE(lp_document_signatures(doc, &sigs) == LP_OK);
    lp_signature sg;
    lp_signature_init(&sg);
    CHECK(lp_signatures_count(sigs) == 1 && lp_signatures_get(sigs, 0, &sg) == LP_OK && std::string(sg.reason).empty());
    // the certificates it embeds, the signer's first
    CHECK(lp_signatures_certificate(sigs, 0, 0, nullptr, 0) == int64_t(sizeof kPkiLeaf));
    std::vector<uint8_t> cert(sizeof kPkiRoot);
    CHECK(lp_signatures_certificate(sigs, 0, 1, cert.data(), cert.size()) == int64_t(sizeof kPkiRoot));
    CHECK(std::memcmp(cert.data(), kPkiRoot, sizeof kPkiRoot) == 0);
    CHECK(lp_signatures_certificate(sigs, 0, 2, nullptr, 0) == -1 && lp_signatures_certificate(sigs, 1, 0, nullptr, 0) == -1);
    lp_signatures_close(sigs);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

namespace {

// Signs 'path' in place with 'o' (a fake ECDSA value: digests hold, the signature value does not).
lp_status signFile(lp_document* doc, const std::string& path, const lp_sign_options& o) {
    lp_sign_session* s = nullptr;
    if (lp_status st = lp_document_sign_prepare(doc, &o, &s); st != LP_OK) return st;
    std::vector<uint8_t> rs(64, 0x42);
    lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW);
    const lp_status st = lp_sign_session_write(s, doc, path.c_str());
    lp_sign_session_close(s);
    return st;
}

lp_sign_check checkOf(lp_document* doc) {
    lp_sign_check c;
    lp_sign_check_init(&c);
    CHECK(lp_document_sign_check(doc, &c) == LP_OK);
    return c;
}

}  // namespace

TEST_CASE("signing: certification signatures, and what to know before signing") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-certify.pdf";
    writeFile(path, twoPages(false, false));
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_sign_check c = checkOf(doc);
    CHECK(c.size == sizeof c && c.certified == 0 && c.may_sign && c.may_certify && c.signed_count == 0);
    CHECK(c.first_digest_mismatch == -1 && c.first_not_allowed == -1 && c.first_uncovered == -1);
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    o.certify = 4;
    CHECK(signFile(doc, path, o) == LP_ERR_ARGUMENT);
    o.certify = 2;  // form filling and signing
    REQUIRE(signFile(doc, path, o) == LP_OK);
    const std::string once = readFile(path);
    CHECK(once.find("/TransformMethod /DocMDP") != std::string::npos || once.find("/TransformMethod/DocMDP") != std::string::npos);
    CHECK(once.find("/Perms") != std::string::npos);
    lp_signatures* sigs = nullptr;
    REQUIRE(lp_document_signatures(doc, &sigs) == LP_OK);
    lp_signature sg;
    lp_signature_init(&sg);
    CHECK(lp_signatures_get(sigs, 0, &sg) == LP_OK && sg.kind == LP_SIGNATURE_CERTIFICATION && sg.mdp_level == 2);
    lp_signatures_close(sigs);
    c = checkOf(doc);
    CHECK(c.certified == 2 && c.may_sign && !c.may_certify && c.signed_count == 1);
    CHECK(c.digest_mismatches == 0 && c.unchecked == 0 && c.not_allowed == 0 && c.uncovered == 0);
    // a second certification is refused; an approval signature is allowed by P=2
    CHECK(signFile(doc, path, o) == LP_ERR_ARGUMENT);
    o.certify = 0;
    REQUIRE(signFile(doc, path, o) == LP_OK);
    c = checkOf(doc);
    CHECK(c.certified == 2 && c.signed_count == 2 && c.digest_mismatches == 0 && c.not_allowed == 0 && c.uncovered == 0);
    // a page rotated afterwards: changes neither signature allows
    const int first = 0;
    REQUIRE(lp_document_rotate_pages(doc, &first, 1, 90) == LP_OK);
    REQUIRE(lp_document_save(doc, path.c_str()) == LP_OK);
    c = checkOf(doc);
    CHECK(c.not_allowed == 2 && c.first_not_allowed == 0 && c.digest_mismatches == 0);
    lp_document_close(doc);

    // bytes changed under the signatures: their digests no longer hold
    std::string bad = readFile(path);
    const size_t mb = bad.find("/MediaBox [0 0 100 100]");
    REQUIRE(mb != std::string::npos);
    bad[mb + 18] = '9';  // 100 -> 900, inside both byte ranges
    const std::string badPath = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-certify-bad.pdf";
    writeFile(badPath, bad);
    REQUIRE(lp_document_open_file(ctx, badPath.c_str(), nullptr, &doc) == LP_OK);
    c = checkOf(doc);
    CHECK(c.signed_count == 2 && c.digest_mismatches == 2 && c.first_digest_mismatch == 0);
    lp_document_close(doc);

    // certified with no changes allowed: no further signature
    writeFile(path, twoPages(false, false));
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    o.certify = 1;
    REQUIRE(signFile(doc, path, o) == LP_OK);
    c = checkOf(doc);
    CHECK(c.certified == 1 && !c.may_sign && !c.may_certify);
    o.certify = 0;
    CHECK(signFile(doc, path, o) == LP_ERR_READ_ONLY);
    lp_sign_check small;
    lp_sign_check_init(&small);
    small.size = 4;
    CHECK(lp_document_sign_check(doc, &small) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}
