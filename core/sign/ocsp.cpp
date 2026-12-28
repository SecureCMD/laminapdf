// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/ocsp.h"

namespace leyenda::ocsp {

using der::Bytes;
using der::Tlv;

namespace {

Bytes bytesOf(std::string_view s) { return Bytes(s.begin(), s.end()); }

bool readCertId(const Tlv& t, CertId& id) {
    const auto f = der::children(t);
    std::string_view nh, kh, serial;
    if (f.size() != 4 || !x509::readAlgorithm(f[0], id.hashAlgorithm) || !der::toOctets(f[1], nh) ||
        !der::toOctets(f[2], kh) || !der::toIntBytes(f[3], serial))
        return false;
    id.issuerNameHash = bytesOf(nh);
    id.issuerKeyHash = bytesOf(kh);
    id.serial = bytesOf(serial);
    return true;
}

bool readSingle(const Tlv& t, SingleResponse& r) {
    const auto f = der::children(t);
    if (f.size() < 3 || !readCertId(f[0], r.id)) return false;
    if (f[1].tag == der::context(0, false)) {
        r.status = SingleResponse::Good;
    } else if (f[1].tag == der::context(1, true)) {
        r.status = SingleResponse::Revoked;
        const auto ri = der::children(f[1]);
        if (ri.empty() || !der::toTime(ri[0], r.revokedAt)) return false;
        if (ri.size() > 1 && ri[1].tag == der::context(0, true)) {
            Tlv e;
            int64_t reason;
            if (der::read(ri[1].v, ri[1].ve, e) && der::toInt(e, reason)) r.reason = int(reason);
        }
    } else if (f[1].tag == der::context(2, false)) {
        r.status = SingleResponse::Unknown;
    } else {
        return false;
    }
    if (!der::toTime(f[2], r.thisUpdate)) return false;
    for (size_t i = 3; i < f.size(); ++i)
        if (f[i].tag == der::context(0, true)) {
            Tlv tt;
            if (der::read(f[i].v, f[i].ve, tt)) der::toTime(tt, r.nextUpdate);
        }
    return true;
}

void readNonce(const Tlv& exts, Bytes& nonce) {
    Tlv seq;
    if (!der::read(exts.v, exts.ve, seq)) return;
    for (const Tlv& e : der::children(seq)) {
        const auto f = der::children(e);
        std::string o;
        if (f.size() < 2 || !der::toOid(f[0], o) || o != kNonce) continue;
        std::string_view v;
        if (!der::toOctets(f.back(), v)) continue;
        Tlv inner;
        std::string_view n;
        // RFC 8954: the value is an OCTET STRING; some responders put the bare bytes
        if (der::read(v, inner) && inner.next == reinterpret_cast<const uint8_t*>(v.data() + v.size()) && der::toOctets(inner, n))
            nonce = bytesOf(n);
        else
            nonce = bytesOf(v);
    }
}

bool readBasic(Response& out) {
    Tlv t;
    if (!der::read(out.basic, t) || t.tag != der::kSequence) return false;
    const auto f = der::children(t);
    if (f.size() < 3 || f[0].tag != der::kSequence) return false;
    out.tbsStart = size_t(f[0].start - out.basic.data());
    out.tbsLength = size_t(f[0].next - f[0].start);
    std::string_view sig;
    int unused;
    if (!x509::readAlgorithm(f[1], out.signatureAlgorithm) || !der::toBits(f[2], sig, unused)) return false;
    out.signature = bytesOf(sig);
    if (f.size() > 3 && f[3].tag == der::context(0, true)) {
        Tlv seq;
        if (der::read(f[3].v, f[3].ve, seq))
            for (const Tlv& c : der::children(seq))
                if (auto cert = x509::parseCertificate(c)) out.certificates.push_back(std::move(cert));
    }
    const auto rd = der::children(f[0]);
    size_t i = 0;
    if (i < rd.size() && rd[i].tag == der::context(0, true)) ++i;  // version
    if (rd.size() < i + 3) return false;
    if (rd[i].tag == der::context(1, true)) {
        Tlv n;
        if (!der::read(rd[i].v, rd[i].ve, n) || !x509::readName(n, out.responderName)) return false;
    } else if (rd[i].tag == der::context(2, true)) {
        Tlv k;
        std::string_view kh;
        if (!der::read(rd[i].v, rd[i].ve, k) || !der::toOctets(k, kh)) return false;
        out.responderKeyHash = bytesOf(kh);
    } else {
        return false;
    }
    if (!der::toTime(rd[i + 1], out.producedAt) || rd[i + 2].tag != der::kSequence) return false;
    for (const Tlv& s : der::children(rd[i + 2])) {
        SingleResponse r;
        if (!readSingle(s, r)) return false;
        out.responses.push_back(std::move(r));
    }
    for (size_t k = i + 3; k < rd.size(); ++k)
        if (rd[k].tag == der::context(1, true)) readNonce(rd[k], out.nonce);
    return true;
}

}  // namespace

CertId certId(const x509::Certificate& cert, const x509::Certificate& issuer, crypto::Hash::Algorithm a) {
    CertId id;
    id.hashAlgorithm = {std::string(cms::hashOid(a)), {}};
    if (a == crypto::Hash::Sha1) id.hashAlgorithm.params = {der::kNull, 0};
    id.issuerNameHash = cms::digest(a, issuer.subject.encoding.data(), issuer.subject.encoding.size());
    id.issuerKeyHash = cms::digest(a, issuer.publicKey.data(), issuer.publicKey.size());
    id.serial = cert.serial;
    return id;
}

bool CertId::names(const x509::Certificate& cert, const x509::Certificate& issuer) const {
    const auto a = cms::hashOf(hashAlgorithm.oid);
    if (!a || serial != cert.serial) return false;
    return issuerNameHash == cms::digest(*a, issuer.subject.encoding.data(), issuer.subject.encoding.size()) &&
           issuerKeyHash == cms::digest(*a, issuer.publicKey.data(), issuer.publicKey.size());
}

Bytes request(const std::vector<CertId>& ids, const Bytes& nonce) {
    der::Writer w;
    const size_t req = w.begin(der::kSequence);
    const size_t tbs = w.begin(der::kSequence);
    const size_t list = w.begin(der::kSequence);
    for (const CertId& id : ids) {
        const size_t r = w.begin(der::kSequence);
        const size_t c = w.begin(der::kSequence);
        const size_t a = w.begin(der::kSequence);
        w.oid(id.hashAlgorithm.oid);
        w.raw(id.hashAlgorithm.params);
        w.end(a);
        w.octets(id.issuerNameHash.data(), id.issuerNameHash.size());
        w.octets(id.issuerKeyHash.data(), id.issuerKeyHash.size());
        w.octets(id.serial.data(), id.serial.size(), der::kInteger);
        w.end(c);
        w.end(r);
    }
    w.end(list);
    if (!nonce.empty()) {
        const size_t ext = w.begin(der::context(2, true));
        const size_t exts = w.begin(der::kSequence);
        const size_t e = w.begin(der::kSequence);
        w.oid(kNonce);
        der::Writer v;
        v.octets(nonce.data(), nonce.size());
        w.octets(v.bytes().data(), v.bytes().size());
        w.end(e);
        w.end(exts);
        w.end(ext);
    }
    w.end(tbs);
    w.end(req);
    return w.take();
}

const SingleResponse* Response::find(const x509::Certificate& cert, const x509::Certificate& issuer) const {
    for (const auto& r : responses)
        if (r.id.names(cert, issuer)) return &r;
    return nullptr;
}

bool parseResponse(const uint8_t* p, size_t n, Response& out, bool basicOnly) {
    Tlv t;
    if (!der::read(p, p + n, t) || t.tag != der::kSequence) return false;
    out.encoding = t.encodingBytes();
    if (basicOnly) {
        out.status = 0;
        out.basic = out.encoding;
        return readBasic(out);
    }
    const auto f = der::children(t);
    int64_t status;
    if (f.empty() || f[0].tag != der::kEnumerated || !der::toInt(f[0], status)) return false;
    out.status = int(status);
    if (f.size() < 2) return out.status != 0;
    if (f[1].tag != der::context(0, true)) return false;
    Tlv rb;
    if (!der::read(f[1].v, f[1].ve, rb)) return false;
    const auto rf = der::children(rb);
    std::string type;
    std::string_view body;
    if (rf.size() != 2 || !der::toOid(rf[0], type) || type != kBasicResponse || !der::toOctets(rf[1], body)) return false;
    out.basic = bytesOf(body);
    return readBasic(out);
}

}  // namespace leyenda::ocsp
