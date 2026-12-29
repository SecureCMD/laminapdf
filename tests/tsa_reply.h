// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Time-stamp replies for tests, from the test PKI (fixtures/sign_pki.inc, included before this header).
#pragma once
#include <string>
#include <vector>

#include "sign/der.h"
#include "sign/x509.h"

namespace leyenda::test {

// A time-stamp reply as a test authority would make it, for the request given: a token over a TSTInfo with
// the request's imprint and nonce, the test TSA's certificate, and a signature value that is not checked.
// 'alone': the token without the reply around it; 'flipNonce' changes the nonce's last byte.
inline leyenda::der::Bytes testTimestampReply(const std::vector<uint8_t>& request, bool alone = false,
                                              uint8_t flipNonce = 0) {
    leyenda::der::Tlv q;
    if (!leyenda::der::read(request.data(), request.data() + request.size(), q)) return {};
    const auto f = leyenda::der::children(q);
    const auto mi = leyenda::der::children(f[1]);
    const auto alg = leyenda::der::children(mi[0]);
    std::string hashOid;
    leyenda::der::toOid(alg[0], hashOid);
    std::string_view imprint;
    leyenda::der::toOctets(mi[1], imprint);
    leyenda::der::Bytes nonce;
    for (size_t i = 2; i < f.size(); ++i)
        if (f[i].tag == leyenda::der::kInteger) nonce.assign(f[i].v, f[i].ve);
    if (!nonce.empty()) nonce.back() ^= flipNonce;
    auto tsa = leyenda::x509::parseCertificate(kPkiTsa, sizeof kPkiTsa);
    leyenda::der::Writer info;
    const size_t ti = info.begin(leyenda::der::kSequence);
    info.integer(1);
    info.oid("1.3.6.1.4.1.99999.2.1");
    const size_t m = info.begin(leyenda::der::kSequence);
    const size_t a = info.begin(leyenda::der::kSequence);
    info.oid(hashOid);
    info.end(a);
    info.octets(imprint);
    info.end(m);
    info.integer(77);
    info.generalizedTime(1798761700);
    if (!nonce.empty()) info.integerUnsigned(nonce.data(), nonce.size());
    info.end(ti);
    const leyenda::der::Bytes tst = info.take();
    leyenda::der::Writer w;
    const size_t ci = w.begin(leyenda::der::kSequence);
    w.oid("1.2.840.113549.1.7.2");
    const size_t ex = w.begin(0xa0);
    const size_t sd = w.begin(leyenda::der::kSequence);
    w.integer(3);
    const size_t algs = w.begin(leyenda::der::kSet);
    const size_t a1 = w.begin(leyenda::der::kSequence);
    w.oid(hashOid);
    w.end(a1);
    w.end(algs);
    const size_t eci = w.begin(leyenda::der::kSequence);
    w.oid("1.2.840.113549.1.9.16.1.4");
    const size_t e0 = w.begin(0xa0);
    w.octets(tst.data(), tst.size());
    w.end(e0);
    w.end(eci);
    const size_t certs = w.begin(0xa0);
    w.raw(kPkiTsa, sizeof kPkiTsa);
    w.end(certs);
    const size_t sis = w.begin(leyenda::der::kSet);
    const size_t si = w.begin(leyenda::der::kSequence);
    w.integer(1);
    const size_t ias = w.begin(leyenda::der::kSequence);
    w.raw(tsa->issuer.encoding);
    w.integerUnsigned(tsa->serial.data(), tsa->serial.size());
    w.end(ias);
    const size_t da = w.begin(leyenda::der::kSequence);
    w.oid(hashOid);
    w.end(da);
    const size_t sa = w.begin(leyenda::der::kSequence);
    w.oid("1.2.840.10045.4.3.2");
    w.end(sa);
    const uint8_t sig[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    w.octets(sig, sizeof sig);
    w.end(si);
    w.end(sis);
    w.end(sd);
    w.end(ex);
    w.end(ci);
    const leyenda::der::Bytes token = w.take();
    if (alone) return token;
    leyenda::der::Writer r;
    const size_t resp = r.begin(leyenda::der::kSequence);
    const size_t st = r.begin(leyenda::der::kSequence);
    r.integer(0);
    r.end(st);
    r.raw(token);
    r.end(resp);
    return r.take();
}

}  // namespace leyenda::test
