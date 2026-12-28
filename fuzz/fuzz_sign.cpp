// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The signing layer's readers: the input as a certificate, a CRL, CMS SignedData, a time-stamp reply and an
// OCSP response; DER re-encoding of what reads as BER, and re-reading what the writers make from it.
#include <cstdint>
#include <vector>

#include "sign/certinfo.h"
#include "sign/cms.h"
#include "sign/der.h"
#include "sign/ocsp.h"
#include "sign/tsp.h"
#include "sign/x509.h"

using namespace leyenda;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    der::Tlv t;
    if (der::read(data, data + size, t)) {
        // what is read leniently re-encodes as DER, which reads strictly to the same length
        const der::Bytes c = der::canonical(t);
        der::Tlv s;
        if (!der::read(c, s, true) || s.next != c.data() + c.size()) __builtin_trap();
        for (const der::Tlv& k : der::children(t)) {
            std::string str;
            int64_t v;
            der::toText(k, str);
            der::toTime(k, v);
            der::toInt(k, v);
            der::toOid(k, str);
        }
    }
    if (auto cert = x509::parseCertificate(data, size)) {
        if (cert->tbsStart + cert->tbsLength > cert->encoding.size()) __builtin_trap();
        (void)cert->subject.toString();
        (void)x509::summarize(*cert);
        cms::SignedAttributesInput in;
        in.messageDigest.assign(32, 1);
        in.signerCertificate = cert->encoding;
        cms::SignedDataInput sdi;
        sdi.signedAttrs = cms::signedAttributes(in);
        sdi.signatureAlgorithm = cms::signatureAlgorithm(cms::KeyType::Rsa, crypto::Hash::Sha256);
        sdi.signature.assign(16, 2);
        sdi.signerCertificate = cert->encoding;
        const der::Bytes out = cms::signedData(sdi);
        cms::SignedData back;
        // what the writer makes from a certificate it read, it reads back with the same signed attributes
        if (!cms::parseSignedData(out.data(), out.size(), back) || back.signers.size() != 1 ||
            back.signers[0].signedAttrsDer != sdi.signedAttrs)
            __builtin_trap();
        (void)ocsp::request({ocsp::certId(*cert, *cert)}, der::Bytes{1, 2, 3});
    }
    x509::parseCrl(data, size);
    cms::SignedData sd;
    if (cms::parseSignedData(data, size, sd) && !sd.signers.empty()) {
        crypto::Hash::Algorithm a;
        der::Bytes h;
        sd.signers[0].signingCertificateHash(a, h);
        (void)sd.signerCertificate(sd.signers[0]);
        cms::Attribute attr{std::string(cms::oid::kSignatureTimeStamp), {der::Bytes{0x05, 0x00}}};
        (void)cms::addUnsignedAttribute(data, size, attr);
    }
    tsp::Response tr;
    if (tsp::parseResponse(data, size, tr)) (void)tsp::check(tr, tsp::Request{});
    ocsp::Response orr;
    ocsp::parseResponse(data, size, orr);
    ocsp::Response basic;
    ocsp::parseResponse(data, size, basic, true);
    return 0;
}
