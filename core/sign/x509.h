// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// X.509 certificates and CRLs (RFC 5280) read from DER, with the extensions signatures and their checks use.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "sign/der.h"

namespace leyenda::x509 {

// Object identifiers used across the signing code.
namespace oid {
inline constexpr std::string_view kCommonName = "2.5.4.3";
inline constexpr std::string_view kSurname = "2.5.4.4";
inline constexpr std::string_view kSerialNumber = "2.5.4.5";
inline constexpr std::string_view kCountry = "2.5.4.6";
inline constexpr std::string_view kLocality = "2.5.4.7";
inline constexpr std::string_view kState = "2.5.4.8";
inline constexpr std::string_view kOrganization = "2.5.4.10";
inline constexpr std::string_view kOrganizationalUnit = "2.5.4.11";
inline constexpr std::string_view kTitle = "2.5.4.12";
inline constexpr std::string_view kGivenName = "2.5.4.42";
inline constexpr std::string_view kPseudonym = "2.5.4.65";
inline constexpr std::string_view kOrganizationIdentifier = "2.5.4.97";
inline constexpr std::string_view kEmailAddress = "1.2.840.113549.1.9.1";

inline constexpr std::string_view kSubjectKeyId = "2.5.29.14";
inline constexpr std::string_view kKeyUsage = "2.5.29.15";
inline constexpr std::string_view kSubjectAltName = "2.5.29.17";
inline constexpr std::string_view kBasicConstraints = "2.5.29.19";
inline constexpr std::string_view kCrlNumber = "2.5.29.20";
inline constexpr std::string_view kCrlReason = "2.5.29.21";
inline constexpr std::string_view kCrlDistributionPoints = "2.5.29.31";
inline constexpr std::string_view kCertificatePolicies = "2.5.29.32";
inline constexpr std::string_view kAuthorityKeyId = "2.5.29.35";
inline constexpr std::string_view kExtKeyUsage = "2.5.29.37";
inline constexpr std::string_view kAuthorityInfoAccess = "1.3.6.1.5.5.7.1.1";
inline constexpr std::string_view kQcStatements = "1.3.6.1.5.5.7.1.3";
inline constexpr std::string_view kOcspNoCheck = "1.3.6.1.5.5.7.48.1.5";
inline constexpr std::string_view kAccessOcsp = "1.3.6.1.5.5.7.48.1";
inline constexpr std::string_view kAccessCaIssuers = "1.3.6.1.5.5.7.48.2";
inline constexpr std::string_view kQcType = "0.4.0.1862.1.6";

inline constexpr std::string_view kRsaEncryption = "1.2.840.113549.1.1.1";
inline constexpr std::string_view kRsaPss = "1.2.840.113549.1.1.10";
inline constexpr std::string_view kSha1WithRsa = "1.2.840.113549.1.1.5";
inline constexpr std::string_view kSha256WithRsa = "1.2.840.113549.1.1.11";
inline constexpr std::string_view kSha384WithRsa = "1.2.840.113549.1.1.12";
inline constexpr std::string_view kSha512WithRsa = "1.2.840.113549.1.1.13";
inline constexpr std::string_view kMgf1 = "1.2.840.113549.1.1.8";
inline constexpr std::string_view kEcPublicKey = "1.2.840.10045.2.1";
inline constexpr std::string_view kEcdsaSha256 = "1.2.840.10045.4.3.2";
inline constexpr std::string_view kEcdsaSha384 = "1.2.840.10045.4.3.3";
inline constexpr std::string_view kEcdsaSha512 = "1.2.840.10045.4.3.4";
inline constexpr std::string_view kP256 = "1.2.840.10045.3.1.7";
inline constexpr std::string_view kP384 = "1.3.132.0.34";
inline constexpr std::string_view kP521 = "1.3.132.0.35";
inline constexpr std::string_view kSha1 = "1.3.14.3.2.26";
inline constexpr std::string_view kSha256 = "2.16.840.1.101.3.4.2.1";
inline constexpr std::string_view kSha384 = "2.16.840.1.101.3.4.2.2";
inline constexpr std::string_view kSha512 = "2.16.840.1.101.3.4.2.3";
}  // namespace oid

struct AlgorithmId {
    std::string oid;
    der::Bytes params;  // the parameters' encoding; empty when absent
    bool operator==(const AlgorithmId&) const = default;
};
bool readAlgorithm(const der::Tlv& t, AlgorithmId& out);

// An X.501 name: its relative distinguished names in order, each attribute with its value as text.
struct Name {
    struct Attribute {
        std::string oid;
        std::string value;  // UTF-8; empty when the value is not a string
    };
    std::vector<std::vector<Attribute>> rdns;
    der::Bytes encoding;  // the Name as it was encoded, for comparisons

    // The first value of an attribute type, or "".
    std::string get(std::string_view oid) const;
    std::vector<std::string> getAll(std::string_view oid) const;
    // RFC 4514 style, most significant last as written there: "CN=..., O=..., C=...".
    std::string toString() const;
    bool operator==(const Name& o) const { return encoding == o.encoding; }
};
bool readName(const der::Tlv& t, Name& out);

struct GeneralNames {
    std::vector<std::string> emails, dns, uris;
    std::vector<Name> directoryNames;
    std::vector<std::pair<std::string, der::Bytes>> others;  // otherName: type and value encoding
};

// The general names inside a constructed element (a GeneralNames SEQUENCE, or an explicit tag around one name).
bool readGeneralNames(const der::Tlv& t, GeneralNames& out);

struct Extension {
    std::string oid;
    bool critical = false;
    der::Bytes value;  // the OCTET STRING's contents
};

enum KeyUsage : uint16_t {
    kDigitalSignature = 1 << 0,
    kNonRepudiation = 1 << 1,  // contentCommitment
    kKeyEncipherment = 1 << 2,
    kDataEncipherment = 1 << 3,
    kKeyAgreement = 1 << 4,
    kKeyCertSign = 1 << 5,
    kCrlSign = 1 << 6,
    kEncipherOnly = 1 << 7,
    kDecipherOnly = 1 << 8,
};

struct Certificate {
    der::Bytes encoding;             // the whole certificate
    size_t tbsStart = 0, tbsLength = 0;  // the signed part within it
    int version = 1;
    der::Bytes serial;               // the INTEGER's contents as encoded
    AlgorithmId signatureAlgorithm;  // as in the signed part
    Name issuer, subject;
    int64_t notBefore = 0, notAfter = 0;  // seconds since 1970 UTC
    der::Bytes subjectPublicKeyInfo;      // the SubjectPublicKeyInfo element's encoding
    AlgorithmId keyAlgorithm;
    der::Bytes publicKey;                 // the subject public key's bit string bytes
    std::vector<Extension> extensions;
    AlgorithmId outerAlgorithm;           // as outside the signed part (must equal signatureAlgorithm)
    der::Bytes signature;                 // the signature value's bytes

    // Extensions, decoded when present.
    bool hasKeyUsage = false;
    uint16_t keyUsage = 0;                // KeyUsage bits
    bool isCa = false;
    int pathLength = -1;                  // -1: no limit
    std::vector<std::string> extKeyUsage;
    der::Bytes subjectKeyId, authorityKeyId;
    GeneralNames subjectAltNames;
    std::vector<std::string> policies;
    std::vector<std::string> qcStatements;  // statement OIDs
    std::vector<std::string> qcTypes;       // QcType values
    std::vector<std::string> ocspUrls, caIssuerUrls, crlUrls;

    const uint8_t* tbs() const { return encoding.data() + tbsStart; }
    const Extension* extension(std::string_view oid) const;
    bool selfIssued() const { return issuer == subject; }
};

// A certificate from its DER (BER lengths are accepted); null when it cannot be read.
std::shared_ptr<const Certificate> parseCertificate(const uint8_t* p, size_t n);
std::shared_ptr<const Certificate> parseCertificate(const der::Tlv& t);

struct Crl {
    der::Bytes encoding;
    size_t tbsStart = 0, tbsLength = 0;
    AlgorithmId signatureAlgorithm;
    Name issuer;
    int64_t thisUpdate = 0, nextUpdate = 0;  // nextUpdate 0 when absent
    struct Revoked {
        der::Bytes serial;
        int64_t when = 0;
        int reason = -1;  // CRLReason, -1 when not given
    };
    std::vector<Revoked> revoked;
    std::vector<Extension> extensions;
    der::Bytes signature;

    const uint8_t* tbs() const { return encoding.data() + tbsStart; }
    const Revoked* find(const der::Bytes& serial) const;
};
std::shared_ptr<const Crl> parseCrl(const uint8_t* p, size_t n);

}  // namespace leyenda::x509
