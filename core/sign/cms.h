// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// CMS SignedData (RFC 5652) read from DER or BER, and written in DER for detached signatures with the signed
// attributes of CAdES baseline signatures (ETSI EN 319 122-1): content-type, message-digest,
// signing-certificate-v2 (RFC 5035) and, optionally, signature-policy-identifier.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sign/der.h"
#include "sign/x509.h"
#include "syntax/crypto.h"

namespace leyenda::cms {

namespace oid {
inline constexpr std::string_view kData = "1.2.840.113549.1.7.1";
inline constexpr std::string_view kSignedData = "1.2.840.113549.1.7.2";
inline constexpr std::string_view kContentType = "1.2.840.113549.1.9.3";
inline constexpr std::string_view kMessageDigest = "1.2.840.113549.1.9.4";
inline constexpr std::string_view kSigningTime = "1.2.840.113549.1.9.5";
inline constexpr std::string_view kCounterSignature = "1.2.840.113549.1.9.6";
inline constexpr std::string_view kSigningCertificate = "1.2.840.113549.1.9.16.2.12";
inline constexpr std::string_view kSigningCertificateV2 = "1.2.840.113549.1.9.16.2.47";
inline constexpr std::string_view kSignaturePolicyId = "1.2.840.113549.1.9.16.2.15";
inline constexpr std::string_view kSignatureTimeStamp = "1.2.840.113549.1.9.16.2.14";
inline constexpr std::string_view kContentTimeStamp = "1.2.840.113549.1.9.16.2.20";
inline constexpr std::string_view kCommitmentType = "1.2.840.113549.1.9.16.2.16";
inline constexpr std::string_view kTstInfo = "1.2.840.113549.1.9.16.1.4";
inline constexpr std::string_view kSpUri = "1.2.840.113549.1.9.16.5.1";
inline constexpr std::string_view kSignerLocation = "1.2.840.113549.1.9.16.2.17";
inline constexpr std::string_view kOcspResponseInfo = "1.3.6.1.5.5.7.16.2";  // id-ri-ocsp-response
inline constexpr std::string_view kArchiveTimestampV3 = "0.4.0.1733.2.4";
inline constexpr std::string_view kAtsHashIndexV3 = "0.4.0.19122.1.5";
}  // namespace oid

// A digest algorithm by OID, and the other way round.
std::optional<crypto::Hash::Algorithm> hashOf(std::string_view oid);
std::string_view hashOid(crypto::Hash::Algorithm a);
der::Bytes digest(crypto::Hash::Algorithm a, const uint8_t* p, size_t n);

struct Attribute {
    std::string oid;
    std::vector<der::Bytes> values;  // each value's encoding
};

struct SignerInfo {
    int version = 1;
    // Signer identifier: issuer and serial number, or subject key identifier.
    x509::Name issuer;
    der::Bytes serial;
    der::Bytes subjectKeyId;
    x509::AlgorithmId digestAlgorithm;
    std::vector<Attribute> signedAttrs;
    bool hasSignedAttrs = false;
    der::Bytes signedAttrsDer;  // the signed attributes as the signature covers them: a DER SET OF
    x509::AlgorithmId signatureAlgorithm;
    der::Bytes signature;
    std::vector<Attribute> unsignedAttrs;

    const Attribute* signedAttr(std::string_view oid) const;
    const Attribute* unsignedAttr(std::string_view oid) const;
    // Decoded signed attributes; empty or false when absent or malformed.
    der::Bytes messageDigest() const;
    std::string contentType() const;
    bool signingTime(int64_t& out) const;
    // signing-certificate-v2 (or v1, SHA-1): the hash of the first certificate named and its algorithm.
    bool signingCertificateHash(crypto::Hash::Algorithm& algo, der::Bytes& hash) const;
    // Whether this signer is identified as 'cert'.
    bool identifies(const x509::Certificate& cert) const;
};

struct SignedData {
    int version = 1;
    std::vector<x509::AlgorithmId> digestAlgorithms;
    std::string contentType;          // eContentType
    std::optional<der::Bytes> content;  // eContent; absent for detached signatures
    std::vector<std::shared_ptr<const x509::Certificate>> certificates;
    std::vector<der::Bytes> crls;     // each revocation entry's encoding
    std::vector<SignerInfo> signers;

    // The certificate a signer names, or null.
    std::shared_ptr<const x509::Certificate> signerCertificate(const SignerInfo& s) const;
};

// A ContentInfo holding SignedData; false when it is not one or cannot be read. Trailing bytes after the
// ContentInfo (the zero padding of a signature's /Contents) are ignored.
bool parseSignedData(const uint8_t* p, size_t n, SignedData& out);
// A SignerInfo alone, as a counter-signature attribute holds it; false when it cannot be read.
bool parseSignerInfo(const uint8_t* p, size_t n, SignerInfo& out);

// ---- checking ----------------------------------------------------------------------------------------

enum class Verdict : uint8_t { Unchecked, Passed, Failed };
struct SignerCheck {
    Verdict digest = Verdict::Unchecked;              // the message digest signed is the content's digest
    Verdict value = Verdict::Unchecked;               // the value verifies with the signer's certificate's key
    Verdict signingCertificate = Verdict::Unchecked;  // the signing-certificate attribute names that certificate
    std::string problem;  // why a check failed or was not done; empty when all passed
};
// The checks of signer 's' of 'sd' over the content it signs: 'content' for a detached signature, or the
// eContent when 'content' is null. Unchecked when what a check needs is missing or an algorithm is not handled.
SignerCheck checkSigner(const SignedData& sd, const SignerInfo& s, const uint8_t* content, size_t n);
// The same with the content's digest given by 'digestOf' (none: the content is missing).
using ContentDigest = std::function<der::Bytes(crypto::Hash::Algorithm)>;
SignerCheck checkSigner(const SignedData& sd, const SignerInfo& s, const ContentDigest& digestOf);
// A counter-signature 's' (RFC 5652 11.4) found in 'sd': it signs the value of 'parent', and has no
// content-type attribute.
SignerCheck checkCounterSigner(const SignedData& sd, const SignerInfo& s, const SignerInfo& parent);

// ---- writing ------------------------------------------------------------------------------------------

struct SignaturePolicy {
    std::string oid;
    crypto::Hash::Algorithm hashAlgorithm = crypto::Hash::Sha1;
    der::Bytes hash;
    std::string uri;  // optional SPuri qualifier
};

struct SignedAttributesInput {
    crypto::Hash::Algorithm digestAlgorithm = crypto::Hash::Sha256;
    der::Bytes messageDigest;     // the digest of the signed content (for PDF, of the byte range)
    der::Bytes signerCertificate;  // the signer's certificate encoding
    std::optional<SignaturePolicy> policy;
    std::string contentType = std::string(oid::kData);
    std::optional<int64_t> signingTime;  // signing-time, seconds since 1970 UTC
    std::string commitmentType;          // commitment-type-indication: the type's OID; "" for none
    std::string signerCountry;           // signer-location: an ISO 3166 country code and a locality, UTF-8;
    std::string signerLocality;          // both "" for none
};
// The DER SET OF signed attributes: the bytes whose digest is signed.
der::Bytes signedAttributes(const SignedAttributesInput& in);

enum class KeyType { Rsa, RsaPss, Ecdsa };
// The signatureAlgorithm a SignerInfo names for a key type and digest (PSS with MGF1 of the same digest and a
// salt as long as the digest).
x509::AlgorithmId signatureAlgorithm(KeyType key, crypto::Hash::Algorithm digest);
// An ECDSA signature given as r and s of equal length, as key stores return it, in the DER form CMS wants;
// empty when the input is not two halves.
der::Bytes ecdsaRawToDer(const uint8_t* p, size_t n);
// What the key signs when the key store expects a digest wrapped for PKCS#1 v1.5 (DigestInfo).
der::Bytes digestInfo(crypto::Hash::Algorithm a, const der::Bytes& digest);

struct SignedDataInput {
    crypto::Hash::Algorithm digestAlgorithm = crypto::Hash::Sha256;
    der::Bytes signedAttrs;  // from signedAttributes()
    x509::AlgorithmId signatureAlgorithm;
    der::Bytes signature;
    der::Bytes signerCertificate;
    std::vector<der::Bytes> chain;  // further certificates to embed, in order
    std::vector<Attribute> unsignedAttrs;
};
// A ContentInfo with a detached SignedData and one signer, identified by issuer and serial number.
// Empty when the signer's certificate cannot be read.
der::Bytes signedData(const SignedDataInput& in);
// The same SignedData with one unsigned attribute added to its signer (a signature time-stamp, for example).
// Empty when it cannot be read.
der::Bytes addUnsignedAttribute(const uint8_t* p, size_t n, const Attribute& attr);
// The same SignedData with validation data added (CAdES B-LT): the certificates it lacks to its certificates, CRLs
// and OCSP responses (as id-ri-ocsp-response) to its revocation information. Empty when it cannot be read.
der::Bytes addValidationData(const uint8_t* p, size_t n, const std::vector<der::Bytes>& certificates,
                             const std::vector<der::Bytes>& crls, const std::vector<der::Bytes>& ocspResponses);

// ---- archive-time-stamp-v3 (ETSI EN 319 122-1 5.5.2, 5.5.3) --------------------------------------------

// The hashes an ats-hash-index-v3 lists: of each certificate and revocation entry of the SignedData, and of each
// unsigned attribute value of the signer (its type's encoding followed by the value's).
struct AtsHashes {
    std::vector<der::Bytes> certificates, crls, unsignedAttrValues;
};
// The hashes of signer 'signer' of the ContentInfo 'p' with algorithm 'a'; false when it cannot be read.
bool atsHashes(const uint8_t* p, size_t n, size_t signer, crypto::Hash::Algorithm a, AtsHashes& out);
// The ATSHashIndexV3 value listing 'h', made with algorithm 'a'.
der::Bytes atsHashIndexV3(const AtsHashes& h, crypto::Hash::Algorithm a);
// An ATSHashIndexV3 value read; false when it is not one or names an unknown algorithm.
bool parseAtsHashIndexV3(const uint8_t* p, size_t n, crypto::Hash::Algorithm& a, AtsHashes& out);
// The message imprint of an archive-time-stamp-v3 of signer 'signer', with algorithm 'a': over the eContentType,
// 'contentDigest' (the signed content's digest with 'a'), the signer's fields but its unsigned attributes, and
// 'hashIndex'. Empty when the ContentInfo cannot be read.
der::Bytes atsV3Imprint(const uint8_t* p, size_t n, size_t signer, crypto::Hash::Algorithm a,
                        const der::Bytes& contentDigest, const der::Bytes& hashIndex);

}  // namespace leyenda::cms
