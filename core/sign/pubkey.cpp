// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Backend: TF-PSA-Crypto (Mbed TLS), configured for verification only. Its key store is global, so every use is
// serialised; a check takes microseconds.
#include "sign/pubkey.h"

#include <mutex>
#include <optional>
#include <string_view>

#include <psa/crypto.h>

// Verification needs no random numbers; the library asks for a source all the same.
extern "C" psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t*, uint8_t*, size_t,
                                                        size_t* length) {
    *length = 0;
    return PSA_ERROR_INSUFFICIENT_ENTROPY;
}

namespace leyenda::pubkey {

namespace {

namespace o = x509::oid;
constexpr std::string_view kEcdsaSha1 = "1.2.840.10045.4.1";
constexpr std::string_view kEcdsaSha224 = "1.2.840.10045.4.3.1";
constexpr std::string_view kSha224WithRsa = "1.2.840.113549.1.1.14";

psa_algorithm_t psaHash(crypto::Hash::Algorithm h) {
    switch (h) {
        case crypto::Hash::Sha1: return PSA_ALG_SHA_1;
        case crypto::Hash::Sha256: return PSA_ALG_SHA_256;
        case crypto::Hash::Sha384: return PSA_ALG_SHA_384;
        case crypto::Hash::Sha512: return PSA_ALG_SHA_512;
    }
    return PSA_ALG_NONE;
}

// The digest an AlgorithmIdentifier names (with or without parameters), if it is one of ours.
std::optional<crypto::Hash::Algorithm> digestOf(const der::Bytes& algorithmIdentifier) {
    der::Tlv t;
    x509::AlgorithmId a;
    if (!der::read(algorithmIdentifier, t) || !x509::readAlgorithm(t, a)) return std::nullopt;
    if (!a.params.empty() && a.params != der::Bytes{der::kNull, 0}) return std::nullopt;
    if (a.oid == o::kSha1) return crypto::Hash::Sha1;
    if (a.oid == o::kSha256) return crypto::Hash::Sha256;
    if (a.oid == o::kSha384) return crypto::Hash::Sha384;
    if (a.oid == o::kSha512) return crypto::Hash::Sha512;
    return std::nullopt;
}

// RSASSA-PSS-params (RFC 8017 A.2.3): the digest when MGF1 uses the same one and the trailer is the usual one.
// The salt length is not checked: PSA verifies with any.
std::optional<crypto::Hash::Algorithm> pssDigest(const der::Bytes& params) {
    crypto::Hash::Algorithm hash = crypto::Hash::Sha1, mgf = crypto::Hash::Sha1;  // the defaults
    der::Tlv seq;
    if (!der::read(params, seq) || seq.tag != der::kSequence) return std::nullopt;
    der::Children c(seq);
    der::Tlv f;
    while (c.next(f)) {
        der::Tlv in;
        if (!der::read(f.v, f.ve, in)) return std::nullopt;
        if (f.tag == der::context(0, true)) {
            const auto h = digestOf(in.encodingBytes());
            if (!h) return std::nullopt;
            hash = *h;
        } else if (f.tag == der::context(1, true)) {
            x509::AlgorithmId m;
            if (!x509::readAlgorithm(in, m) || m.oid != o::kMgf1) return std::nullopt;
            const auto h = digestOf(m.params);
            if (!h) return std::nullopt;
            mgf = *h;
        } else if (f.tag == der::context(3, true)) {
            int64_t trailer = 0;
            if (!der::toInt(in, trailer) || trailer != 1) return std::nullopt;
        } else if (f.tag != der::context(2, true)) {
            return std::nullopt;
        }
    }
    if (!c.ok() || hash != mgf) return std::nullopt;
    return hash;
}

// An ECDSA-Sig-Value (SEQUENCE of r and s) as r and s of 'n' bytes each.
bool rawEcdsa(const uint8_t* p, size_t size, size_t n, der::Bytes& out) {
    der::Tlv seq;
    if (!der::read(p, p + size, seq, true) || seq.tag != der::kSequence || seq.next != p + size) return false;
    der::Children c(seq, true);
    out.assign(2 * n, 0);
    for (int k = 0; k < 2; ++k) {
        der::Tlv i;
        std::string_view v;
        if (!c.next(i) || i.tag != der::kInteger || !der::toIntBytes(i, v) || v.empty() || (v[0] & 0x80)) return false;
        while (v.size() > 1 && v[0] == 0) v.remove_prefix(1);
        if (v.size() > n) return false;
        std::copy(v.begin(), v.end(), out.begin() + ptrdiff_t(k * n + n - v.size()));
    }
    return c.atEnd() && c.ok();
}

std::mutex& lock() {
    static std::mutex m;
    return m;
}

}  // namespace

std::optional<crypto::Hash::Algorithm> namedDigest(const x509::AlgorithmId& algorithm) {
    const std::string_view a = algorithm.oid;
    if (a == o::kRsaPss) return pssDigest(algorithm.params);
    if (a == o::kSha1WithRsa || a == kEcdsaSha1) return crypto::Hash::Sha1;
    if (a == o::kSha256WithRsa || a == o::kEcdsaSha256) return crypto::Hash::Sha256;
    if (a == o::kSha384WithRsa || a == o::kEcdsaSha384) return crypto::Hash::Sha384;
    if (a == o::kSha512WithRsa || a == o::kEcdsaSha512) return crypto::Hash::Sha512;
    return std::nullopt;
}

Result verify(const x509::AlgorithmId& keyAlgorithm, const der::Bytes& publicKey, const x509::AlgorithmId& algorithm,
              crypto::Hash::Algorithm hash, const uint8_t* digest, size_t digestSize, const uint8_t* signature,
              size_t signatureSize) {
    if (digestSize != crypto::Hash::size(hash) || publicKey.empty()) return Result::Invalid;
    const std::string_view a = algorithm.oid;
    // The digest the signature algorithm names must be the one given.
    auto names = [&](crypto::Hash::Algorithm h) { return h == hash; };
    psa_key_type_t type;
    size_t bits = 0;
    psa_algorithm_t alg;
    der::Bytes value(signature, signature + signatureSize);
    if (keyAlgorithm.oid == o::kRsaEncryption || keyAlgorithm.oid == o::kRsaPss) {
        type = PSA_KEY_TYPE_RSA_PUBLIC_KEY;
        if (a == o::kRsaPss) {
            const auto h = pssDigest(algorithm.params);
            if (!h) return Result::Unsupported;
            if (!names(*h)) return Result::Invalid;
            alg = PSA_ALG_RSA_PSS_ANY_SALT(psaHash(hash));
        } else if (keyAlgorithm.oid == o::kRsaPss) {
            return Result::Invalid;  // a key restricted to PSS
        } else if (a == o::kRsaEncryption || a == o::kSha1WithRsa || a == o::kSha256WithRsa || a == o::kSha384WithRsa ||
                   a == o::kSha512WithRsa) {
            if ((a == o::kSha1WithRsa && !names(crypto::Hash::Sha1)) ||
                (a == o::kSha256WithRsa && !names(crypto::Hash::Sha256)) ||
                (a == o::kSha384WithRsa && !names(crypto::Hash::Sha384)) ||
                (a == o::kSha512WithRsa && !names(crypto::Hash::Sha512)))
                return Result::Invalid;
            alg = PSA_ALG_RSA_PKCS1V15_SIGN(psaHash(hash));
        } else if (a == kSha224WithRsa) {
            return Result::Unsupported;
        } else {
            return Result::Invalid;
        }
    } else if (keyAlgorithm.oid == o::kEcPublicKey) {
        der::Tlv curve;
        std::string c;
        if (!der::read(keyAlgorithm.params, curve) || !der::toOid(curve, c)) return Result::Unsupported;
        bits = c == o::kP256 ? 256 : c == o::kP384 ? 384 : c == o::kP521 ? 521 : 0;
        if (!bits) return Result::Unsupported;
        if (publicKey[0] != 0x04) return Result::Unsupported;  // a compressed point
        type = PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1);
        if (a == o::kEcdsaSha256 || a == o::kEcdsaSha384 || a == o::kEcdsaSha512 || a == kEcdsaSha1) {
            if ((a == kEcdsaSha1 && !names(crypto::Hash::Sha1)) ||
                (a == o::kEcdsaSha256 && !names(crypto::Hash::Sha256)) ||
                (a == o::kEcdsaSha384 && !names(crypto::Hash::Sha384)) ||
                (a == o::kEcdsaSha512 && !names(crypto::Hash::Sha512)))
                return Result::Invalid;
        } else if (a == kEcdsaSha224) {
            return Result::Unsupported;
        } else if (a != o::kEcPublicKey) {
            return Result::Invalid;
        }
        if (!rawEcdsa(signature, signatureSize, (bits + 7) / 8, value)) return Result::Invalid;
        alg = PSA_ALG_ECDSA(psaHash(hash));
    } else {
        return Result::Unsupported;
    }

    std::lock_guard<std::mutex> g(lock());
    static const psa_status_t init = psa_crypto_init();
    if (init != PSA_SUCCESS) return Result::Unsupported;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, type);
    if (bits) psa_set_key_bits(&attr, bits);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&attr, alg);
    psa_key_id_t key = PSA_KEY_ID_NULL;
    const psa_status_t imported = psa_import_key(&attr, publicKey.data(), publicKey.size(), &key);
    psa_reset_key_attributes(&attr);
    if (imported != PSA_SUCCESS) return imported == PSA_ERROR_NOT_SUPPORTED ? Result::Unsupported : Result::Invalid;
    const psa_status_t st = psa_verify_hash(key, alg, digest, digestSize, value.data(), value.size());
    psa_destroy_key(key);
    if (st == PSA_SUCCESS) return Result::Valid;
    return st == PSA_ERROR_NOT_SUPPORTED ? Result::Unsupported : Result::Invalid;
}

}  // namespace leyenda::pubkey
