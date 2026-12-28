// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/certinfo.h"

#include <cctype>

namespace leyenda::x509 {
namespace {

// Spanish public-sector certificate profiles: an arc per profile and assurance level (2.16.724.1.3.5.P.L), as a
// certificate policy or as the prefix of the attributes in a directory name of the subject alternative name:
// .2 organisation, .3 its tax identifier and, for public employees, .4 the employee's NIF/NIE, .6 given name,
// .7 and .8 surnames, .9 e-mail. P is 5 (website), 6 (seal) or 7 (employee); the first profiles used 1, 2, 3.
constexpr std::string_view kSpanishProfiles = "2.16.724.1.3.5.";
// The national mint's certificates: given name (.1), first and second surname (.2, .3) and NIF (.4) of a citizen,
// an entity's name (.14) and tax identifier (.15), in the same way.
constexpr std::string_view kMintAttrs = "1.3.6.1.4.1.5734.1.";
constexpr std::string_view kQcCompliance = "0.4.0.1862.1.1";
constexpr std::string_view kQcSscd = "0.4.0.1862.1.4";
constexpr std::string_view kQcTypeESign = "0.4.0.1862.1.6.1";
constexpr std::string_view kQcTypeESeal = "0.4.0.1862.1.6.2";
constexpr std::string_view kQcTypeWeb = "0.4.0.1862.1.6.3";

bool startsWith(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

std::string hex(const der::Bytes& b) {
    static const char d[] = "0123456789ABCDEF";
    std::string s;
    for (uint8_t c : b) s += d[c >> 4], s += d[c & 15];
    return s;
}

// The value of the attribute 'oid' in the subject alternative name's directory names.
std::string sanAttr(const Certificate& c, std::string_view oid) {
    for (const Name& n : c.subjectAltNames.directoryNames)
        if (std::string v = n.get(oid); !v.empty()) return v;
    return {};
}

// "2.16.724.1.3.5.P.L" when 'oid' starts with it (P and L single digits).
std::string profileArc(std::string_view oid) {
    if (!startsWith(oid, kSpanishProfiles)) return {};
    const std::string_view rest = oid.substr(kSpanishProfiles.size());
    if (rest.size() < 3 || !std::isdigit(static_cast<unsigned char>(rest[0])) || rest[1] != '.' ||
        !std::isdigit(static_cast<unsigned char>(rest[2])) || (rest.size() > 3 && rest[3] != '.'))
        return {};
    return std::string(oid.substr(0, kSpanishProfiles.size() + 3));
}

// The Spanish public-sector profile arc of a certificate: from its policies, else from the alternative name.
std::string spanishArc(const Certificate& c) {
    for (const std::string& p : c.policies)
        if (std::string a = profileArc(p); !a.empty()) return a;
    for (const Name& n : c.subjectAltNames.directoryNames)
        for (const auto& rdn : n.rdns)
            for (const Name::Attribute& a : rdn)
                if (std::string arc = profileArc(a.oid); !arc.empty()) return arc;
    return {};
}

int rsaBits(const der::Bytes& key) {
    der::Tlv seq, n;
    if (!der::read(key, seq) || seq.tag != 0x30) return 0;
    der::Children kids(seq);
    std::string_view m;
    if (!kids.next(n) || !der::toIntBytes(n, m)) return 0;
    size_t i = 0;
    while (i < m.size() && m[i] == 0) ++i;
    if (i == m.size()) return 0;
    int bits = int(m.size() - i) * 8;
    for (uint8_t top = uint8_t(m[i]); !(top & 0x80); top <<= 1) --bits;
    return bits;
}

}  // namespace

// A Spanish DNI/NIF (8 digits and a letter) or NIE (X, Y or Z, 7 digits and a letter) with its check letter
// right, at s[i].
bool spanishIdAt(std::string_view s, size_t i) {
    if (i + 9 > s.size()) return false;
    uint32_t n = 0;
    size_t k = i;
    if (s[k] == 'X' || s[k] == 'Y' || s[k] == 'Z')
        n = uint32_t(s[k++] - 'X');
    for (; k < i + 8; ++k) {
        if (!std::isdigit(static_cast<unsigned char>(s[k]))) return false;
        n = n * 10 + uint32_t(s[k] - '0');
    }
    return s[i + 8] == "TRWAGMYFPDXBNJZSQVHLCKE"[n % 23];
}

std::string bareTaxId(std::string_view s) {
    // ETSI EN 319 412-1 semantics: three letters for the kind, two for the country, a hyphen
    if (s.size() > 6 && s[5] == '-' && std::isalpha(static_cast<unsigned char>(s[0])) &&
        std::isalpha(static_cast<unsigned char>(s[3])) && std::isalpha(static_cast<unsigned char>(s[4])))
        s.remove_prefix(6);
    else if (s.size() > 5 && (startsWith(s, "IDCES") || startsWith(s, "VATES")))
        s.remove_prefix(5);
    std::string out;
    for (char ch : s)
        if (ch != ' ' && ch != '-') out += char(std::toupper(static_cast<unsigned char>(ch)));
    return out;
}

Summary summarize(const Certificate& c) {
    Summary s;
    s.subject = c.subject.toString();
    s.issuer = c.issuer.toString();
    s.commonName = c.subject.get(oid::kCommonName);
    s.issuerCommonName = c.issuer.get(oid::kCommonName);
    s.organization = c.subject.get(oid::kOrganization);
    if (std::string o = c.subject.get(oid::kOrganizationIdentifier); !o.empty()) s.organizationId = bareTaxId(o);
    s.email = c.subject.get(oid::kEmailAddress);
    if (s.email.empty() && !c.subjectAltNames.emails.empty()) s.email = c.subjectAltNames.emails[0];
    s.serial = hex(c.serial);
    s.notBefore = c.notBefore, s.notAfter = c.notAfter;
    s.hasKeyUsage = c.hasKeyUsage, s.keyUsage = c.keyUsage;
    s.isCa = c.isCa;
    s.selfSigned = c.selfIssued();
    if (c.keyAlgorithm.oid == oid::kRsaEncryption || c.keyAlgorithm.oid == oid::kRsaPss) {
        s.key = Summary::Rsa;
        s.keyBits = rsaBits(c.publicKey);
    } else if (c.keyAlgorithm.oid == oid::kEcPublicKey) {
        s.key = Summary::Ec;
        der::Tlv t;
        std::string curve;
        if (der::read(c.keyAlgorithm.params, t) && der::toOid(t, curve))
            s.keyBits = curve == oid::kP256 ? 256 : curve == oid::kP384 ? 384 : curve == oid::kP521 ? 521 : 0;
    }
    for (const std::string& q : c.qcStatements) {
        if (q == kQcCompliance) s.qualified = true;
        if (q == kQcSscd) s.qscd = true;
    }
    for (const std::string& t : c.qcTypes)
        s.qcTypes |= t == kQcTypeESign ? Summary::QcESign : t == kQcTypeESeal ? Summary::QcESeal
                   : t == kQcTypeWeb   ? Summary::QcWeb   : 0;

    // the holder's names
    s.givenName = c.subject.get(oid::kGivenName);
    s.surnames = c.subject.get(oid::kSurname);
    if (const std::string arc = spanishArc(c); !arc.empty()) {
        const char p = arc[kSpanishProfiles.size()];
        s.profile = p == '7' || p == '3' ? Summary::PublicEmployee
                  : p == '6' || p == '2' ? Summary::Seal
                  : p == '5' || p == '1' ? Summary::Website : Summary::NoProfile;
        auto attr = [&](int k) { return sanAttr(c, arc + "." + std::to_string(k)); };
        if (s.organization.empty()) s.organization = attr(2);
        if (s.organizationId.empty()) s.organizationId = bareTaxId(attr(3));
        if (s.profile == Summary::PublicEmployee) {
            if (std::string v = bareTaxId(attr(4)); !v.empty()) s.taxId = v;
            if (s.givenName.empty()) s.givenName = attr(6);
            if (s.surnames.empty()) {
                s.surnames = attr(7);
                if (std::string second = attr(8); !second.empty())
                    s.surnames += (s.surnames.empty() ? "" : " ") + second;
            }
            if (s.email.empty()) s.email = attr(9);
        }
    }
    if (s.profile == Summary::NoProfile)
        s.profile = (s.qcTypes & Summary::QcESeal) ? Summary::Seal
                  : (s.qcTypes & Summary::QcWeb)   ? Summary::Website : Summary::NoProfile;
    if (s.organization.empty()) s.organization = sanAttr(c, std::string(kMintAttrs) + "14");
    if (s.organizationId.empty()) s.organizationId = bareTaxId(sanAttr(c, std::string(kMintAttrs) + "15"));
    if (s.taxId.empty()) s.taxId = bareTaxId(sanAttr(c, std::string(kMintAttrs) + "4"));
    if (s.givenName.empty()) s.givenName = sanAttr(c, std::string(kMintAttrs) + "1");
    if (s.surnames.empty()) {
        s.surnames = sanAttr(c, std::string(kMintAttrs) + "2");
        if (std::string second = sanAttr(c, std::string(kMintAttrs) + "3"); !second.empty())
            s.surnames += (s.surnames.empty() ? "" : " ") + second;
    }
    // the subject's serial number: with the ETSI semantics prefix of a personal or tax number, or a Spanish ID
    if (s.taxId.empty()) {
        const std::string sn = c.subject.get(oid::kSerialNumber);
        const std::string bare = bareTaxId(sn);
        const bool etsi = sn.size() > 6 && sn[5] == '-' &&
                          (startsWith(sn, "IDC") || startsWith(sn, "PNO") || startsWith(sn, "TIN") ||
                           startsWith(sn, "TAX"));
        if (etsi || startsWith(sn, "IDCES") || (bare.size() == 9 && spanishIdAt(bare, 0))) s.taxId = bare;
    }
    // last, a Spanish ID written in the common name ("SURNAMES NAME - 12345678Z")
    if (s.taxId.empty() && s.profile != Summary::Seal && s.profile != Summary::Website)
        for (size_t i = 0; i + 9 <= s.commonName.size(); ++i)
            if ((i == 0 || !std::isalnum(static_cast<unsigned char>(s.commonName[i - 1]))) &&
                (i + 9 == s.commonName.size() || !std::isalnum(static_cast<unsigned char>(s.commonName[i + 9]))) &&
                spanishIdAt(s.commonName, i)) {
                s.taxId = s.commonName.substr(i, 9);
                break;
            }
    return s;
}

}  // namespace leyenda::x509
