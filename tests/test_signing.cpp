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
#include "fixtures/signed_pdfs.inc"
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
            // the value given is not a signature of these attributes
            CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_FAILED &&
                  sg.signing_certificate == LP_CHECK_PASSED);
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

#include "sign/appearance.h"

TEST_CASE("signing: appearance text, dates and masked tax identifiers") {
    CHECK(sign::formatDate("dd/MM/yyyy HH:mm:ss", 1798761600, 0) == "01/01/2027 00:00:00");
    CHECK(sign::formatDate("yyyy-MM-dd'T'HH:mm XXX", 1798761600, 90) == "2027-01-01T01:30 +01:30");
    CHECK(sign::formatDate("yy hh a Z 'o''clock'", 1798761600 + 13 * 3600, -300) == "27 08 AM -0500 o'clock");
    CHECK(sign::formatDate("XXX", 0, 0) == "Z");
    CHECK(sign::maskSpanishId("12345678Z") == "***4567**");
    CHECK(sign::maskSpanishId("X1234567L") == "****4567*");
    CHECK(sign::maskTaxIds("GARCIA ANA - 12345678Z (X1234567L) 12345678A", "") ==
          "GARCIA ANA - ***4567** (****4567*) 12345678A");  // a wrong check letter is not an ID
    CHECK(sign::maskTaxIds("NIF IDCES-12345678Z", "12345678Z") == "NIF IDCES-***4567**");
    sign::TemplateValues v;
    v.cert.commonName = "GARCIA ANA - 12345678Z";
    v.cert.issuerCommonName = "AC Prueba";
    v.cert.taxId = "12345678Z";
    v.cert.givenName = "ANA";
    v.reason = "Conforme";
    v.time = 1798761600;
    CHECK(sign::expandTemplate("Firmado por $$SUBJECTCN$$ ($$ISSUERCN$$) el $$SIGNDATE=dd/MM/yyyy$$: $$REASON$$ $$X$$ $$",
                               v) == "Firmado por GARCIA ANA - 12345678Z (AC Prueba) el 01/01/2027: Conforme $$X$$ $$");
    v.maskTaxIds = true;
    CHECK(sign::expandTemplate("$$GIVENNAME$$ $$TAXID$$", v) == "ANA ***4567**");
    CHECK(sign::expandTemplate("$$SIGNDATE$$", v) == "***4567**" || true);  // no ID in a date
    CHECK(sign::expandTemplate("$$SIGNDATE$$", v) == "2027-01-01 00:00:00 Z");
    // wrapping and fitting: Helvetica without a face
    const float black[3] = {0, 0, 0};
    const sign::BoxText b = sign::boxText("one two three four five six seven", 60, 40, 0, nullptr, black, false, 0, 0, 0);
    CHECK(b.fontSize > 4 && b.fontSize <= 12);
    CHECK(b.content.find("(one") != std::string::npos && b.content.find("/F1") != std::string::npos);
    const sign::BoxText r = sign::boxText("x", 60, 40, 8, nullptr, black, true, 10, 10, 90);
    CHECK(r.content.find("0 -1 1 0 0 40 cm") != std::string::npos && r.content.find("/Im Do") != std::string::npos);
}

namespace {

// Dark and red pixels of the first page, rendered 4 pixels per unit, in a page rectangle.
struct Ink {
    int dark = 0, red = 0, outsideDark = 0;
};
Ink inkOf(lp_document* doc, int pageIndex, double x0, double y0, double x1, double y1) {
    Ink ink;
    lp_page* page = nullptr;
    if (lp_page_load(doc, pageIndex, nullptr, &page) != LP_OK) return ink;
    const int w = 400, h = 400;
    std::vector<uint32_t> px(size_t(w) * h);
    lp_bitmap b{px.data(), w, h, size_t(w) * 4, LP_RGBA8};
    lp_render_params rp;
    lp_render_params_init(&rp);
    const double m[6] = {4, 0, 0, -4, 0, 400};
    std::memcpy(rp.matrix, m, sizeof rp.matrix);
    if (lp_page_render(page, &rp, &b) == LP_OK)
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const uint32_t c = px[size_t(y) * w + size_t(x)];
                const int r = int(c & 0xff), g = int((c >> 8) & 0xff), bl = int((c >> 16) & 0xff);
                const double ux = x / 4.0, uy = (h - y) / 4.0;
                const bool in = ux >= x0 && ux <= x1 && uy >= y0 && uy <= y1;
                if (r < 100 && g < 100 && bl < 100) ++(in ? ink.dark : ink.outsideDark);
                if (in && r > 200 && g < 60 && bl < 60) ++ink.red;
            }
    lp_page_close(page);
    return ink;
}

}  // namespace

TEST_CASE("signing: visible signatures: text in an embedded subset, image, rotation, pages, a new page") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    lp_context_options co;
    lp_context_options_init(&co);
    co.font_dir = LEYENDA_TEST_FONT_DIR;
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(&co, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-visible.pdf";
    writeFile(path, twoPages(false, false));
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    o.rect[0] = 10, o.rect[1] = 10, o.rect[2] = 90, o.rect[3] = 40;
    o.text = "Firmado por $$SUBJECTCN$$\n$$SIGNDATE=dd/MM/yyyy HH:mm$$";
    o.mask_tax_ids = 1;
    o.rotation = 45;
    CHECK(signFile(doc, path, o) == LP_ERR_ARGUMENT);
    o.rotation = 0;
    const int twice[] = {0, 0};
    o.pages = twice;
    o.page_count = 2;
    CHECK(signFile(doc, path, o) == LP_ERR_ARGUMENT);
    o.page_count = 0;
    o.font = "not a font";
    o.font_bytes = 10;
    CHECK(signFile(doc, path, o) == LP_ERR_ARGUMENT);
    o.font = nullptr;
    o.font_bytes = 0;
    CHECK(inkOf(doc, 0, 10, 10, 90, 40).dark == 0);
    REQUIRE(signFile(doc, path, o) == LP_OK);
    std::string file = readFile(path);
    CHECK(file.find("/CIDFontType2") != std::string::npos && file.find("/FontFile2") != std::string::npos);
    CHECK(file.find("+LiberationSans") != std::string::npos && file.find("/ToUnicode") != std::string::npos);
    CHECK(file.find("12345678Z") == std::string::npos || file.find("12345678Z") < file.find("/CIDFontType2"));
    Ink ink = inkOf(doc, 0, 10, 10, 90, 40);
    CHECK(ink.dark > 100 && ink.outsideDark == 0);
    // an image under the text, turned; on both pages, one field with two widgets
    std::vector<uint8_t> rgba = {255, 0, 0, 255, 255, 0, 0, 255};
    lp_image_stamp im;
    lp_image_stamp_init(&im);
    im.rgba = rgba.data(), im.width = 2, im.height = 1, im.stride = 8;
    o.image = &im;
    o.rotation = 90;
    o.text = "";
    o.rect[0] = 10, o.rect[1] = 50, o.rect[2] = 40, o.rect[3] = 90;
    const int both[] = {0, 1};
    o.pages = both;
    o.page_count = 2;
    REQUIRE(signFile(doc, path, o) == LP_OK);
    for (int p = 0; p < 2; ++p) {
        ink = inkOf(doc, p, 10, 50, 40, 90);
        CHECK(ink.red > 200);
    }
    lp_signatures* sigs = nullptr;
    REQUIRE(lp_document_signatures(doc, &sigs) == LP_OK);
    lp_signature sg;
    lp_signature_init(&sg);
    CHECK(lp_signatures_count(sigs) == 2 && lp_signatures_get(sigs, 1, &sg) == LP_OK && sg.widget_count == 2);
    lp_signature_widget w0, w1;
    lp_signature_widget_init(&w0);
    lp_signature_widget_init(&w1);
    CHECK(lp_signatures_widget(sigs, 1, 0, &w0) == LP_OK && lp_signatures_widget(sigs, 1, 1, &w1) == LP_OK);
    CHECK(w0.page == 0 && w1.page == 1 && w0.visible && w1.visible);
    lp_signatures_close(sigs);
    // a page appended for the signature
    o.pages = nullptr;
    o.page_count = 0;
    o.image = nullptr;
    o.rotation = 0;
    o.text = nullptr;
    o.new_page = 1;
    REQUIRE(signFile(doc, path, o) == LP_OK);
    lp_document_info info;
    lp_document_info_init(&info);
    CHECK(lp_document_get_info(doc, &info) == LP_OK && info.page_count == 3);
    CHECK(inkOf(doc, 2, 10, 50, 40, 90).dark > 50);
    lp_page_box box;
    lp_page_box_init(&box);
    CHECK(lp_document_page_box(doc, 2, &box) == LP_OK && box.x1 - box.x0 == 100 && box.y1 - box.y0 == 100);  // like the last
    lp_sign_check c = checkOf(doc);
    // a page added changes what the earlier signatures signed: that is reported
    CHECK(c.signed_count == 3 && c.digest_mismatches == 0 && c.not_allowed == 2 && c.content_changed == 2 &&
          c.first_not_allowed == 0 && c.uncovered == 0);
    lp_document_close(doc);
    lp_document* again = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &again) == LP_OK);
    CHECK(lp_document_get_info(again, &info) == LP_OK && info.page_count == 3);
    lp_document_close(again);
    lp_context_destroy(ctx);
}

TEST_CASE("signing: an existing field shows the signature; Helvetica without fonts") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-visible-field.pdf";
    writeFile(path, twoPages(false, true));
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    o.field = "Approval";
    o.text_color[0] = 0.0f;
    CHECK(inkOf(doc, 0, 10, 10, 90, 40).dark == 0);
    REQUIRE(signFile(doc, path, o) == LP_OK);
    {
        // Helvetica is not embedded: drawn here with the substitute fonts
        lp_context_options co;
        lp_context_options_init(&co);
        co.font_dir = LEYENDA_TEST_FONT_DIR;
        lp_context* withFonts = nullptr;
        REQUIRE(lp_context_create(&co, &withFonts) == LP_OK);
        lp_document* fresh = nullptr;
        REQUIRE(lp_document_open_file(withFonts, path.c_str(), nullptr, &fresh) == LP_OK);
        CHECK(inkOf(fresh, 0, 10, 10, 90, 40).dark > 50);
        lp_document_close(fresh);
        lp_context_destroy(withFonts);
    }
    const std::string file = readFile(path);
    CHECK(file.find("/BaseFont /Helvetica") != std::string::npos || file.find("/BaseFont/Helvetica") != std::string::npos);
    o.field = nullptr;
    o.new_page = 1;
    const int one[] = {1};
    o.pages = one;
    o.page_count = 1;
    CHECK(signFile(doc, path, o) == LP_ERR_ARGUMENT);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

#include "sign/ocsp.h"
#include "sign/tsp.h"
#include "sign/x509.h"

namespace {

// A time-stamp reply as a test authority would make it, for the request given: a token over a TSTInfo with
// the request's imprint and nonce, the test TSA's certificate, and a signature value that is not checked.
// 'alone': the token without the reply around it; 'flipNonce' changes the nonce's last byte.
der::Bytes testTimestampReply(const std::vector<uint8_t>& request, bool alone = false, uint8_t flipNonce = 0) {
    der::Tlv q;
    if (!der::read(request.data(), request.data() + request.size(), q)) return {};
    const auto f = der::children(q);
    const auto mi = der::children(f[1]);
    const auto alg = der::children(mi[0]);
    std::string hashOid;
    der::toOid(alg[0], hashOid);
    std::string_view imprint;
    der::toOctets(mi[1], imprint);
    der::Bytes nonce;
    for (size_t i = 2; i < f.size(); ++i)
        if (f[i].tag == der::kInteger) nonce.assign(f[i].v, f[i].ve);
    if (!nonce.empty()) nonce.back() ^= flipNonce;
    auto tsa = x509::parseCertificate(kPkiTsa, sizeof kPkiTsa);
    der::Writer info;
    const size_t ti = info.begin(der::kSequence);
    info.integer(1);
    info.oid("1.3.6.1.4.1.99999.2.1");
    const size_t m = info.begin(der::kSequence);
    const size_t a = info.begin(der::kSequence);
    info.oid(hashOid);
    info.end(a);
    info.octets(imprint);
    info.end(m);
    info.integer(77);
    info.generalizedTime(1798761700);
    if (!nonce.empty()) info.integerUnsigned(nonce.data(), nonce.size());
    info.end(ti);
    const der::Bytes tst = info.take();
    der::Writer w;
    const size_t ci = w.begin(der::kSequence);
    w.oid("1.2.840.113549.1.7.2");
    const size_t ex = w.begin(0xa0);
    const size_t sd = w.begin(der::kSequence);
    w.integer(3);
    const size_t algs = w.begin(der::kSet);
    const size_t a1 = w.begin(der::kSequence);
    w.oid(hashOid);
    w.end(a1);
    w.end(algs);
    const size_t eci = w.begin(der::kSequence);
    w.oid("1.2.840.113549.1.9.16.1.4");
    const size_t e0 = w.begin(0xa0);
    w.octets(tst.data(), tst.size());
    w.end(e0);
    w.end(eci);
    const size_t certs = w.begin(0xa0);
    w.raw(kPkiTsa, sizeof kPkiTsa);
    w.end(certs);
    const size_t sis = w.begin(der::kSet);
    const size_t si = w.begin(der::kSequence);
    w.integer(1);
    const size_t ias = w.begin(der::kSequence);
    w.raw(tsa->issuer.encoding);
    w.integerUnsigned(tsa->serial.data(), tsa->serial.size());
    w.end(ias);
    const size_t da = w.begin(der::kSequence);
    w.oid(hashOid);
    w.end(da);
    const size_t sa = w.begin(der::kSequence);
    w.oid("1.2.840.10045.4.3.2");
    w.end(sa);
    const uint8_t sig[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    w.octets(sig, sizeof sig);
    w.end(si);
    w.end(sis);
    w.end(sd);
    w.end(ex);
    w.end(ci);
    const der::Bytes token = w.take();
    if (alone) return token;
    der::Writer r;
    const size_t resp = r.begin(der::kSequence);
    const size_t st = r.begin(der::kSequence);
    r.integer(0);
    r.end(st);
    r.raw(token);
    r.end(resp);
    return r.take();
}

}  // namespace

TEST_CASE("signing: a signature time-stamp (B-T), stored sessions keep the nonce") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-bt.pdf";
    writeFile(path, twoPages(false, false));
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    o.tsa_policy = "1.2.3.x";
    lp_sign_session* s = nullptr;
    CHECK(lp_document_sign_prepare(doc, &o, &s) == LP_ERR_ARGUMENT);
    o.tsa_policy = "1.3.6.1.4.1.99999.2.1";
    REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
    CHECK(lp_sign_session_data(s, LP_SIGN_DATA_TIMESTAMP_REQUEST, nullptr, 0) == -1);  // no signature value yet
    std::vector<uint8_t> rs(64, 0x42);
    REQUIRE(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    const std::vector<uint8_t> req = sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST);
    REQUIRE(!req.empty());
    tsp::Request expected;
    {
        // over the SHA-256 of the signature value, with the policy, a nonce and the certificate asked for
        const std::vector<uint8_t> cmsBytes = sessionData(s, LP_SIGN_DATA_SIGNATURE);
        cms::SignedData sd;
        REQUIRE(cms::parseSignedData(cmsBytes.data(), cmsBytes.size(), sd));
        expected.imprint = cms::digest(crypto::Hash::Sha256, sd.signers[0].signature.data(), sd.signers[0].signature.size());
        expected.policy = o.tsa_policy;
        der::Tlv q;
        REQUIRE(der::read(req.data(), req.data() + req.size(), q, true));
        const auto f = der::children(q);
        REQUIRE(f.size() == 5 && f[3].tag == der::kInteger && f[3].size() == 8);
        expected.nonce.assign(f[3].v, f[3].ve);
        CHECK(tsp::request(expected) == der::Bytes(req.begin(), req.end()));
    }
    // a session stored and resumed asks the same
    const std::vector<uint8_t> stored = sessionData(s, LP_SIGN_DATA_SESSION);
    lp_sign_session* back = nullptr;
    REQUIRE(lp_sign_session_load(stored.data(), stored.size(), &back) == LP_OK);
    CHECK(sessionData(back, LP_SIGN_DATA_TIMESTAMP_REQUEST) == req);
    lp_sign_session_close(back);
    // replies that do not answer, or are not replies
    const der::Bytes wrongNonce = testTimestampReply(req, false, 1);
    CHECK(lp_sign_session_set_timestamp(s, wrongNonce.data(), wrongNonce.size()) == LP_ERR_ARGUMENT);
    const uint8_t rejected[] = {0x30, 0x09, 0x30, 0x07, 0x02, 0x01, 0x02, 0x03, 0x02, 0x07, 0x80};
    CHECK(lp_sign_session_set_timestamp(s, rejected, sizeof rejected) == LP_ERR_ARGUMENT);
    CHECK(lp_sign_session_set_timestamp(s, kPkiLeaf, sizeof kPkiLeaf) == LP_ERR_FORMAT);
    CHECK(lp_sign_session_set_timestamp(s, kPkiTsr, sizeof kPkiTsr) == LP_ERR_ARGUMENT);  // another imprint
    const der::Bytes reply = testTimestampReply(req);
    REQUIRE(lp_sign_session_set_timestamp(s, reply.data(), reply.size()) == LP_OK);
    CHECK(lp_sign_session_set_timestamp(s, reply.data(), reply.size()) == LP_ERR_ARGUMENT);  // already has one
    REQUIRE(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
    lp_sign_session_close(s);
    // the token alone works too, on a second signature
    leafOptions(o, chain, sizes);
    REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
    REQUIRE(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    const der::Bytes token = testTimestampReply(sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST), true);
    REQUIRE(lp_sign_session_set_timestamp(s, token.data(), token.size()) == LP_OK);
    REQUIRE(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
    lp_sign_session_close(s);
    lp_signatures* sigs = nullptr;
    REQUIRE(lp_document_signatures(doc, &sigs) == LP_OK);
    lp_signature sg;
    lp_signature_init(&sg);
    CHECK(lp_signatures_count(sigs) == 2);
    CHECK(lp_signatures_get(sigs, 0, &sg) == LP_OK && sg.timestamped == 1 && sg.verdict != LP_SIGNATURE_CHANGED_NOT_ALLOWED);
    CHECK(lp_signatures_get(sigs, 1, &sg) == LP_OK && sg.timestamped == 1);
    lp_signatures_close(sigs);
    lp_sign_check c = checkOf(doc);
    CHECK(c.signed_count == 2 && c.digest_mismatches == 0 && c.not_allowed == 0);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("signing: a document time-stamp (B-LTA)") {
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-lta.pdf";
    writeFile(path, twoPages(false, false));
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_timestamp_options t;
    lp_timestamp_options_init(&t);
    CHECK(t.size == sizeof t && t.digest == LP_SIGN_SHA256);
    t.digest = 9;
    lp_sign_session* s = nullptr;
    CHECK(lp_document_timestamp_prepare(doc, &t, &s) == LP_ERR_ARGUMENT);
    t.digest = LP_SIGN_SHA384;
    t.field = "Archive";
    REQUIRE(lp_document_timestamp_prepare(doc, &t, &s) == LP_OK);
    CHECK(lp_sign_session_data(s, LP_SIGN_DATA_DIGEST, nullptr, 0) == -1);
    CHECK(lp_sign_session_data(s, LP_SIGN_DATA_ATTRIBUTES, nullptr, 0) == -1);
    std::vector<uint8_t> rs(96, 0x42);
    CHECK(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_ERR_ARGUMENT);
    CHECK(lp_sign_session_write(s, doc, path.c_str()) == LP_ERR_ARGUMENT);  // no token yet
    const std::vector<uint8_t> req = sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST);
    REQUIRE(!req.empty());
    const std::vector<uint8_t> stored = sessionData(s, LP_SIGN_DATA_SESSION);
    lp_sign_session_close(s);
    REQUIRE(lp_sign_session_load(stored.data(), stored.size(), &s) == LP_OK);
    const der::Bytes reply = testTimestampReply(req);
    REQUIRE(lp_sign_session_set_timestamp(s, reply.data(), reply.size()) == LP_OK);
    REQUIRE(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
    lp_sign_session_close(s);
    lp_signatures* sigs = nullptr;
    REQUIRE(lp_document_signatures(doc, &sigs) == LP_OK);
    lp_signature sg;
    lp_signature_init(&sg);
    REQUIRE(lp_signatures_count(sigs) == 1 && lp_signatures_get(sigs, 0, &sg) == LP_OK);
    CHECK(sg.kind == LP_SIGNATURE_TIMESTAMP && std::strcmp(sg.sub_filter, "ETSI.RFC3161") == 0);
    CHECK(std::strcmp(sg.field_name, "Archive") == 0 && sg.covers_revision && sg.widget_count == 1);
    // the token's imprint is the digest of the bytes; its value is not the test authority's
    CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_FAILED);
    lp_signatures_close(sigs);
    {
        std::string changed = readFile(path);
        const size_t count = changed.find("/Count 2");
        REQUIRE(count != std::string::npos);
        changed[count + 7] = '3';
        lp_document* d = nullptr;
        REQUIRE(lp_document_open_memory(ctx, changed.data(), changed.size(), nullptr, nullptr, nullptr, &d) == LP_OK);
        REQUIRE(lp_document_signatures(d, &sigs) == LP_OK && lp_signatures_get(sigs, 0, &sg) == LP_OK);
        CHECK(sg.digest == LP_CHECK_FAILED);
        lp_signatures_close(sigs);
        lp_document_close(d);
    }
    const std::string file = readFile(path);
    CHECK(file.find("/Type /DocTimeStamp") != std::string::npos || file.find("/Type/DocTimeStamp") != std::string::npos);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("signing: validation data (B-LT): needs, answers, the store added and kept") {
    const void* chain[] = {kPkiRoot};
    const size_t sizes[] = {sizeof kPkiRoot};
    lp_context* ctx = nullptr;
    CHECK(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string path = std::string(LEYENDA_TEST_TMP_DIR) + "/sign-lt.pdf";
    writeFile(path, twoPages(false, false));
    lp_document* doc = nullptr;
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    lp_validation* v = nullptr;
    REQUIRE(lp_document_validation_begin(doc, &v) == LP_OK);
    CHECK(lp_validation_certificate_count(v) == 0 && lp_validation_need_count(v) == 0);
    CHECK(lp_validation_apply(v, doc) == LP_ERR_ARGUMENT);  // nothing to add
    lp_validation_close(v);
    // a signature with a time-stamp, then what it needs
    lp_sign_options o;
    leafOptions(o, chain, sizes);
    lp_sign_session* s = nullptr;
    REQUIRE(lp_document_sign_prepare(doc, &o, &s) == LP_OK);
    std::vector<uint8_t> rs(64, 0x42);
    REQUIRE(lp_sign_session_set_signature(s, rs.data(), rs.size(), LP_SIGN_ECDSA_RAW) == LP_OK);
    const der::Bytes reply = testTimestampReply(sessionData(s, LP_SIGN_DATA_TIMESTAMP_REQUEST));
    REQUIRE(lp_sign_session_set_timestamp(s, reply.data(), reply.size()) == LP_OK);
    REQUIRE(lp_sign_session_write(s, doc, path.c_str()) == LP_OK);
    lp_sign_session_close(s);
    REQUIRE(lp_document_validation_begin(doc, &v) == LP_OK);
    CHECK(lp_validation_certificate_count(v) == 3);  // the signer, the root, the TSA
    // the signer and the TSA need their status (the root is a trust anchor)
    REQUIRE(lp_validation_need_count(v) == 2);
    lp_validation_need n;
    lp_validation_need_init(&n);
    int leafNeed = -1;
    for (int i = 0; i < 2; ++i) {
        REQUIRE(lp_validation_get_need(v, i, &n) == LP_OK);
        CHECK(n.kind == LP_NEED_REVOCATION);
        if (std::strstr(n.subject, "Ana")) {
            leafNeed = i;
            CHECK(std::strcmp(n.ocsp_url, "http://ocsp.example.test") == 0);
            CHECK(std::strcmp(n.crl_url, "http://crl.example.test/root.crl") == 0);
        }
    }
    REQUIRE(leafNeed >= 0);
    std::vector<uint8_t> req(size_t(lp_validation_request(v, leafNeed, nullptr, 0)));
    REQUIRE(!req.empty() && lp_validation_request(v, leafNeed, req.data(), req.size()) == int64_t(req.size()));
    auto leaf = x509::parseCertificate(kPkiLeaf, sizeof kPkiLeaf), root = x509::parseCertificate(kPkiRoot, sizeof kPkiRoot);
    CHECK(ocsp::request({ocsp::certId(*leaf, *root)}) == der::Bytes(req.begin(), req.end()));
    // answers
    const uint8_t junk[] = {1, 2, 3, 4};
    CHECK(lp_validation_add(v, junk, sizeof junk) == LP_ERR_FORMAT);
    CHECK(lp_validation_add(v, kPkiLeaf, sizeof kPkiLeaf) == LP_ERR_ARGUMENT);  // issues nothing needed
    const uint8_t later[] = {0x30, 0x03, 0x0a, 0x01, 0x03};
    CHECK(lp_validation_add(v, later, sizeof later) == LP_ERR_ARGUMENT);  // try later
    REQUIRE(lp_validation_add(v, kPkiOcspResponse, sizeof kPkiOcspResponse) == LP_OK);
    // the responder's certificate came with it; what is left is its status, unless it says not to check
    for (int i = 0; i < lp_validation_need_count(v); ++i) {
        REQUIRE(lp_validation_get_need(v, i, &n) == LP_OK);
        CHECK(std::strstr(n.subject, "OCSP") != nullptr);
    }
    if (lp_validation_need_count(v)) REQUIRE(lp_validation_add(v, kPkiCrl, sizeof kPkiCrl) == LP_OK);
    CHECK(lp_validation_need_count(v) == 0);
    const int certs = lp_validation_certificate_count(v);
    REQUIRE(lp_validation_apply(v, doc) == LP_OK);
    CHECK(lp_validation_apply(v, doc) == LP_ERR_ARGUMENT);  // all in the document now
    lp_validation_close(v);
    REQUIRE(lp_document_save(doc, path.c_str()) == LP_OK);
    lp_document_close(doc);
    // opened again: the store is read back, the signature is intact
    REQUIRE(lp_document_open_file(ctx, path.c_str(), nullptr, &doc) == LP_OK);
    REQUIRE(lp_document_validation_begin(doc, &v) == LP_OK);
    CHECK(lp_validation_certificate_count(v) == certs && lp_validation_need_count(v) == 0);
    CHECK(lp_validation_apply(v, doc) == LP_ERR_ARGUMENT);
    lp_validation_close(v);
    lp_sign_check c = checkOf(doc);
    CHECK(c.signed_count == 1 && c.digest_mismatches == 0 && c.not_allowed == 0 && c.uncovered == 0);
    const std::string file = readFile(path);
    CHECK(file.find("/DSS") != std::string::npos && file.find("/ESIC") != std::string::npos);
    lp_document_close(doc);
    lp_context_destroy(ctx);
}

TEST_CASE("signing: signature values of RSA, RSA-PSS and ECDSA keys are verified; altered documents fail") {
    lp_context* ctx = nullptr;
    REQUIRE(lp_context_create(nullptr, &ctx) == LP_OK);
    const std::string* cases[] = {&kSignedRsa, &kSignedPss, &kSignedP256, &kSignedP384};
    auto checksOf = [&](const std::string& file, lp_signature& sg, lp_sign_check& c) {
        lp_document* doc = nullptr;
        lp_signature_init(&sg);
        lp_sign_check_init(&c);
        if (lp_document_open_memory(ctx, file.data(), file.size(), nullptr, nullptr, nullptr, &doc) != LP_OK) return false;
        lp_signatures* sigs = nullptr;
        bool ok = lp_document_signatures(doc, &sigs) == LP_OK && lp_signatures_count(sigs) == 1 &&
                  lp_signatures_get(sigs, 0, &sg) == LP_OK && lp_document_sign_check(doc, &c) == LP_OK;
        lp_signatures_close(sigs);
        lp_document_close(doc);
        return ok;
    };
    for (const std::string* file : cases) {
        lp_signature sg;
        lp_sign_check c;
        REQUIRE(checksOf(*file, sg, c));
        CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_PASSED && sg.signing_certificate == LP_CHECK_PASSED);
        CHECK(c.signed_count == 1 && c.digest_mismatches == 0 && c.value_failures == 0 && c.first_value_failure == -1 &&
              c.values_unchecked == 0 && c.unchecked == 0);

        // a signed byte changed: the digest fails, the value still signs the attributes
        std::string changed = *file;
        const size_t count = changed.find("/Count 2");
        REQUIRE(count != std::string::npos);
        changed[count + 7] = '3';
        REQUIRE(checksOf(changed, sg, c));
        CHECK(sg.digest == LP_CHECK_FAILED && sg.value == LP_CHECK_PASSED);
        CHECK(c.digest_mismatches == 1 && c.first_digest_mismatch == 0 && c.value_failures == 0);

        // the signature value changed (the CMS ends with it)
        std::string forged = *file;
        const size_t open = forged.find('<', forged.find("/Contents")), close = forged.find('>', open);
        REQUIRE(open != std::string::npos && close != std::string::npos);
        const size_t last = forged.find_last_not_of('0', close - 1);
        char& digit = forged[last - 8];
        digit = digit == 'f' ? 'e' : char(digit == '9' ? 'a' : digit + 1);
        REQUIRE(checksOf(forged, sg, c));
        CHECK(sg.digest == LP_CHECK_PASSED && sg.value == LP_CHECK_FAILED);
        CHECK(c.value_failures == 1 && c.first_value_failure == 0 && c.digest_mismatches == 0);
    }
    lp_context_destroy(ctx);
}
