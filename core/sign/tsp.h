// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Time-stamp requests and replies (RFC 3161, RFC 5816). The engine builds the request and reads the reply;
// sending it is the caller's.
#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "sign/cms.h"

namespace leyenda::tsp {

struct Request {
    crypto::Hash::Algorithm hashAlgorithm = crypto::Hash::Sha256;
    der::Bytes imprint;  // the digest of what is time-stamped
    std::string policy;  // optional
    der::Bytes nonce;    // optional, an unsigned big-endian number
    bool certReq = true;  // ask for the authority's certificate in the token
};
der::Bytes request(const Request& r);

struct TstInfo {
    std::string policy;
    std::string hashOid;
    der::Bytes imprint;
    der::Bytes serial;
    int64_t genTime = 0;       // seconds since 1970 UTC
    int64_t accuracyMicros = -1;  // -1 when not given
    der::Bytes nonce;          // the INTEGER's contents as encoded; empty when absent
    x509::GeneralNames tsa;
};

// A time-stamp token (a ContentInfo with SignedData over TSTInfo), as in a signature-time-stamp attribute or a
// document time-stamp's /Contents. False when it is not one.
bool parseToken(const uint8_t* p, size_t n, cms::SignedData& sd, TstInfo& info);

// The checks of a time-stamp token over the bytes it time-stamps: its message imprint is their digest, and its
// own signature holds over its TSTInfo ('signer'). Unchecked when the token cannot be read or uses an algorithm
// not handled.
struct TokenCheck {
    cms::Verdict imprint = cms::Verdict::Unchecked;
    cms::SignerCheck signer;
    int64_t time = 0;  // genTime; 0 when the token cannot be read
    std::shared_ptr<const x509::Certificate> authority;  // the certificate that signed it, when embedded
    std::string problem;  // why a check failed or was not done; empty when all passed
    // Failed when any check failed; Passed when the imprint, the digest and the value passed.
    cms::Verdict overall() const;
};
TokenCheck checkToken(const uint8_t* token, size_t n, const uint8_t* data, size_t dataSize);
// The same with the data's digest given by 'digestOf'.
TokenCheck checkToken(const uint8_t* token, size_t n, const cms::ContentDigest& digestOf);

struct Response {
    int status = -1;    // PKIStatus: 0 granted, 1 granted with modifications, 2 rejection, ...
    uint32_t failInfo = 0;  // PKIFailureInfo bits (bit 0 first), 0 when absent
    std::string statusText;
    der::Bytes token;   // the time-stamp token's encoding, empty when there is none
    cms::SignedData signedData;
    TstInfo info;
};
bool parseResponse(const uint8_t* p, size_t n, Response& out);

enum class Check { Ok, NotGranted, NoToken, WrongContent, WrongImprint, WrongNonce };
// Whether a reply answers a request: granted, a token over TSTInfo, the same imprint and the same nonce.
// The token's signature is checked elsewhere.
Check check(const Response& resp, const Request& req);

}  // namespace leyenda::tsp
