// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Certificate summaries through the C API: names, the holder's tax identifier by profile, uses, key and
// qualified-certificate statements.
#include <leyendapdf/leyendapdf.h>

#include <cstring>
#include <string>

#include "check.h"
#include "fixtures/cert_profiles.inc"
#include "sign/certinfo.h"

using namespace leyenda;

namespace {

struct Info {
    lp_certificate* cert = nullptr;
    lp_certificate_info i;
    Info(const void* p, size_t n) {
        lp_certificate_info_init(&i);
        if (lp_certificate_open(p, n, &cert) == LP_OK) lp_certificate_get_info(cert, &i);
    }
    ~Info() { lp_certificate_close(cert); }
    bool ok() const { return cert != nullptr; }
};

std::string str(const char* s) { return s ? s : "(null)"; }

}  // namespace

TEST_CASE("certificates: a Spanish public employee, the holder's fields in the alternative name") {
    Info c(kCertEmp, sizeof kCertEmp);
    CHECK(c.ok());
    CHECK(str(c.i.tax_id) == "12345678Z");
    CHECK(str(c.i.given_name) == "ANA" && str(c.i.surnames) == "GARCIA LOPEZ");
    CHECK(str(c.i.organization) == "MINISTERIO DE PRUEBAS" && str(c.i.organization_id) == "S2800000A");
    CHECK(str(c.i.email) == "ana@example.es");
    CHECK(c.i.profile == LP_CERT_PROFILE_PUBLIC_EMPLOYEE);
    CHECK(str(c.i.issuer_common_name) == "Test CA" && str(c.i.serial) == "1234");
    CHECK(c.i.has_key_usage &&
          c.i.key_usage == (LP_KEY_USAGE_DIGITAL_SIGNATURE | LP_KEY_USAGE_NON_REPUDIATION));
    CHECK(c.i.key_type == LP_SIGN_ECDSA && c.i.key_bits == 384);
    CHECK(!c.i.is_ca && !c.i.self_signed && !c.i.qualified);
    CHECK(c.i.not_after - c.i.not_before == 1000 * 86400);
}

TEST_CASE("certificates: a citizen's names and NIE in the mint's attributes, an RSA key") {
    Info c(kCertMint, sizeof kCertMint);
    CHECK(c.ok());
    CHECK(str(c.i.tax_id) == "X1234567L");
    CHECK(str(c.i.given_name) == "JUAN" && str(c.i.surnames) == "PEREZ RUIZ");
    CHECK(c.i.key_type == LP_SIGN_RSA && c.i.key_bits == 2048);
    CHECK(c.i.profile == LP_CERT_PROFILE_NONE);
}

TEST_CASE("certificates: the ETSI serial number and qualified-certificate statements") {
    Info c(kCertQc, sizeof kCertQc);
    CHECK(c.ok());
    CHECK(str(c.i.tax_id) == "00000000T");
    CHECK(str(c.i.given_name) == "MARIA" && str(c.i.surnames) == "SANZ");
    CHECK(c.i.qualified && c.i.qscd && c.i.qc_types == LP_QC_ESIGN);
    CHECK(c.i.key_usage == LP_KEY_USAGE_NON_REPUDIATION);
}

TEST_CASE("certificates: a seal, the organisation identifier without its prefix") {
    Info c(kCertSeal, sizeof kCertSeal);
    CHECK(c.ok());
    CHECK(c.i.profile == LP_CERT_PROFILE_SEAL);
    CHECK(str(c.i.organization_id) == "S2800000A" && str(c.i.tax_id).empty());
    CHECK(str(c.i.subject).find("CN=SELLO PRUEBAS") != std::string::npos);
}

TEST_CASE("certificates: a seal named only in the alternative name, an entity in the mint's attributes") {
    Info c(kCertSeal1, sizeof kCertSeal1);
    CHECK(c.ok());
    CHECK(c.i.profile == LP_CERT_PROFILE_SEAL);
    CHECK(str(c.i.organization) == "AGENCIA DE PRUEBAS" && str(c.i.organization_id) == "Q2800000J");
    CHECK(str(c.i.tax_id).empty());  // an organisation's identifier in the serial number is not the holder's
    Info e(kCertEnt, sizeof kCertEnt);
    CHECK(e.ok());
    CHECK(str(e.i.organization) == "ENTIDAD DE PRUEBAS" && str(e.i.organization_id) == "Q2800000J");
    CHECK(e.i.profile == LP_CERT_PROFILE_NONE);
}

TEST_CASE("certificates: PEM, a Spanish ID in the common name, the CA, refusals") {
    Info c(kCertCnPem, std::strlen(kCertCnPem));
    CHECK(c.ok());
    CHECK(str(c.i.tax_id) == "87654321X");
    CHECK(str(c.i.serial) == "0102");
    Info ca(kCertCa, sizeof kCertCa);
    CHECK(ca.ok() && ca.i.is_ca && ca.i.self_signed && ca.i.key_bits == 256 && !ca.i.has_key_usage);
    CHECK(str(ca.i.tax_id).empty());
    lp_certificate* x = nullptr;
    CHECK(lp_certificate_open(kCertCa, sizeof kCertCa - 1, &x) == LP_ERR_FORMAT && !x);
    CHECK(lp_certificate_open("-----BEGIN CERTIFICATE-----\n@@\n-----END CERTIFICATE-----", 55, &x) == LP_ERR_FORMAT);
    CHECK(lp_certificate_open(nullptr, 0, &x) == LP_ERR_ARGUMENT);
    lp_certificate_info small;
    lp_certificate_info_init(&small);
    small.size = 8;
    CHECK(lp_certificate_get_info(c.cert, &small) == LP_ERR_ARGUMENT);
}

TEST_CASE("certificates: tax identifiers written with prefixes and check letters") {
    CHECK(x509::bareTaxId("IDCES-12345678Z") == "12345678Z");
    CHECK(x509::bareTaxId("VATES-B12345678") == "B12345678");
    CHECK(x509::bareTaxId("IDCES12345678Z") == "12345678Z");
    CHECK(x509::bareTaxId("PNODE-1234 5678") == "12345678");
    CHECK(x509::bareTaxId("12345678-z") == "12345678Z");
}
