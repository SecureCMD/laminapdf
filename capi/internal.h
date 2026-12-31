// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Calls between the C API's own files that are not part of the public API.
#pragma once

#include <leyendapdf/leyendapdf.h>

extern "C" {

// A page's annotations, read without interpreting the page; close them with lp_annots_close.
lp_status lpDocumentPageAnnots(lp_document* doc, int index, lp_annots** out);
// lp_page_render with lines of width 0 drawn 'hairline' device pixels wide under coverage (0: one pixel).
lp_status lpPageRender(const lp_page* page, const lp_render_params* params, lp_bitmap* dst, float hairline);
// Whether the token has been fired; false for none.
bool lpCancelFired(const lp_cancel* cancel);
}

#ifdef __cplusplus
#include <vector>

#include "sign/cms.h"
#include "sign/tsp.h"

extern "C++" {
namespace leyenda::capi {

// Signing steps shared by documents and containers.
// The digest and key type of lp_sign_options' values; false for others.
bool signDigestOf(int digest, crypto::Hash::Algorithm& out);
bool signKeyOf(int keyType, cms::KeyType& out);
// A signer's certificate, or one of a chain: LP_ERR_ARGUMENT when missing or over 1 MiB, LP_ERR_FORMAT when it
// cannot be read.
lp_status checkedCertificate(const void* p, size_t n, der::Bytes& out);
// Whether 'v' is a dotted object identifier.
bool validOid(const char* v);
// The signature policy of LP_SIGN_POLICY_*; false for none.
bool signPolicy(int policy, cms::SignaturePolicy& out);
// A time-stamp request's nonce.
der::Bytes newNonce();
// The CMS signature made from the signature value of 'signedAttrs' (LP_SIGN_ECDSA_RAW in 'flags': r and s).
lp_status signatureFrom(crypto::Hash::Algorithm digest, cms::KeyType key, const der::Bytes& signedAttrs,
                        const der::Bytes& certificate, const std::vector<der::Bytes>& chain, const void* signature,
                        size_t size, uint32_t flags, der::Bytes& out);
// The token of an authority's reply (or of a token alone) that answers 'req'; LP_ERR_FORMAT when it is not a reply,
// LP_ERR_ARGUMENT when refused or for another request.
lp_status timestampToken(const void* reply, size_t size, const tsp::Request& req, der::Bytes& token);
// The CMS with 'token' as its signer's signature time-stamp: LP_ERR_ARGUMENT when it already has one.
lp_status withSignatureTimestamp(const der::Bytes& cmsBytes, const der::Bytes& token, der::Bytes& out);

// Validation data gathered for signatures outside a document: the certificates found, and revocation data
// already held (OCSP responses and CRLs, kept as known).
lp_validation* validationFor(const std::vector<der::Bytes>& certificates, const std::vector<der::Bytes>& held);
// Every certificate, OCSP response and CRL the store knows.
void validationItems(const lp_validation* v, std::vector<der::Bytes>& certificates, std::vector<der::Bytes>& ocsps,
                     std::vector<der::Bytes>& crls);

}  // namespace leyenda::capi
}
#endif
