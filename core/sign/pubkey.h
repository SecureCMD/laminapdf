// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Signature values checked against a public key: RSA PKCS#1 v1.5, RSA-PSS (RFC 8017) and ECDSA on P-256, P-384
// and P-521. The digest is computed by the caller.
#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>

#include "sign/der.h"
#include "sign/x509.h"
#include "syntax/crypto.h"

namespace leyenda::pubkey {

enum class Result : uint8_t {
    Valid,
    Invalid,      // the value does not verify, or the algorithms disagree with the key or the digest
    Unsupported,  // a key or algorithm not handled here
};

// Whether 'signature', made with 'algorithm', is a signature of 'digest' (of algorithm 'hash') by the key a
// certificate gives as 'keyAlgorithm' and 'publicKey' (its subject public key's bits). 'algorithm' may name the
// digest itself (sha256WithRSAEncryption, ecdsa-with-SHA384, RSASSA-PSS parameters), which must then be 'hash',
// or only the key type (rsaEncryption, ecPublicKey), as CMS signer infos often do. ECDSA values are DER.
// The digest a signature algorithm names (sha256WithRSAEncryption, ecdsa-with-SHA384, the hash of RSASSA-PSS
// parameters); none for algorithms that name only the key type (rsaEncryption, ecPublicKey), digests not
// handled here, or unreadable PSS parameters.
std::optional<crypto::Hash::Algorithm> namedDigest(const x509::AlgorithmId& algorithm);

Result verify(const x509::AlgorithmId& keyAlgorithm, const der::Bytes& publicKey, const x509::AlgorithmId& algorithm,
              crypto::Hash::Algorithm hash, const uint8_t* digest, size_t digestSize, const uint8_t* signature,
              size_t signatureSize);

}  // namespace leyenda::pubkey
