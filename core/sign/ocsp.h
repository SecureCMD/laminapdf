// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// OCSP requests and responses (RFC 6960, nonces as in RFC 8954). The engine builds the request and reads the
// response; sending it is the caller's.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "sign/cms.h"

namespace leyenda::ocsp {

inline constexpr std::string_view kBasicResponse = "1.3.6.1.5.5.7.48.1.1";
inline constexpr std::string_view kNonce = "1.3.6.1.5.5.7.48.1.2";

struct CertId {
    x509::AlgorithmId hashAlgorithm;
    der::Bytes issuerNameHash, issuerKeyHash, serial;
    // Whether this names 'cert' issued by 'issuer' (with whatever hash it was made with).
    bool names(const x509::Certificate& cert, const x509::Certificate& issuer) const;
};
CertId certId(const x509::Certificate& cert, const x509::Certificate& issuer,
              crypto::Hash::Algorithm a = crypto::Hash::Sha1);

// An unsigned request for the status of the certificates named; with a nonce when one is given.
der::Bytes request(const std::vector<CertId>& ids, const der::Bytes& nonce = {});

struct SingleResponse {
    enum Status : uint8_t { Good, Revoked, Unknown };
    CertId id;
    Status status = Unknown;
    int64_t revokedAt = 0;
    int reason = -1;  // CRLReason, -1 when not given
    int64_t thisUpdate = 0, nextUpdate = 0;  // nextUpdate 0 when absent
};

struct Response {
    int status = -1;   // 0 successful, 1 malformed request, 2 internal error, 3 try later, 5 sig required, 6 unauthorized
    der::Bytes encoding;  // the whole OCSPResponse
    der::Bytes basic;     // the BasicOCSPResponse, empty when the response carries none
    size_t tbsStart = 0, tbsLength = 0;  // the signed ResponseData within 'basic'
    x509::AlgorithmId signatureAlgorithm;
    der::Bytes signature;
    x509::Name responderName;   // when the responder is named
    der::Bytes responderKeyHash;  // when it is identified by the SHA-1 of its key
    int64_t producedAt = 0;
    std::vector<SingleResponse> responses;
    std::vector<std::shared_ptr<const x509::Certificate>> certificates;
    der::Bytes nonce;  // the nonce extension's value, empty when absent

    const uint8_t* tbs() const { return basic.data() + tbsStart; }
    const SingleResponse* find(const x509::Certificate& cert, const x509::Certificate& issuer) const;
};
// An OCSPResponse; with only a BasicOCSPResponse (as a DSS may hold it) when 'basicOnly'.
bool parseResponse(const uint8_t* p, size_t n, Response& out, bool basicOnly = false);

}  // namespace leyenda::ocsp
