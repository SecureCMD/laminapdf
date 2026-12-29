// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/tsp.h"

namespace leyenda::tsp {

using der::Bytes;
using der::Tlv;

namespace {

Bytes bytesOf(std::string_view s) { return Bytes(s.begin(), s.end()); }

// The value of an unsigned INTEGER as minimal big-endian bytes, to compare nonces however they were padded.
Bytes magnitude(const uint8_t* p, size_t n) {
    while (n > 1 && *p == 0) {
        ++p;
        --n;
    }
    return Bytes(p, p + n);
}

bool readImprint(const Tlv& t, std::string& hashOid, Bytes& imprint) {
    const auto f = der::children(t);
    x509::AlgorithmId a;
    std::string_view h;
    if (f.size() != 2 || !x509::readAlgorithm(f[0], a) || !der::toOctets(f[1], h)) return false;
    hashOid = a.oid;
    imprint = bytesOf(h);
    return true;
}

bool readTstInfo(const Bytes& content, TstInfo& info) {
    Tlv t;
    if (!der::read(content, t) || t.tag != der::kSequence) return false;
    const auto f = der::children(t);
    if (f.size() < 5) return false;
    int64_t version;
    std::string_view serial;
    if (!der::toInt(f[0], version) || !der::toOid(f[1], info.policy) || !readImprint(f[2], info.hashOid, info.imprint) ||
        !der::toIntBytes(f[3], serial) || f[4].tag != der::kGeneralizedTime || !der::toTime(f[4], info.genTime))
        return false;
    info.serial = bytesOf(serial);
    for (size_t i = 5; i < f.size(); ++i) {
        if (f[i].tag == der::kSequence) {  // accuracy
            int64_t micros = 0;
            for (const Tlv& a : der::children(f[i])) {
                int64_t v;
                // seconds beyond a day are not an accuracy and are left out
                if (a.tag == der::kInteger && der::toInt(a, v) && v >= 0 && v <= 86400) micros += v * 1000000;
                else if (a.tag == der::context(0, false) && a.size() <= 2) {
                    v = 0;
                    for (const uint8_t* p = a.v; p < a.ve; ++p) v = v << 8 | *p;
                    micros += v * 1000;
                } else if (a.tag == der::context(1, false) && a.size() <= 2) {
                    v = 0;
                    for (const uint8_t* p = a.v; p < a.ve; ++p) v = v << 8 | *p;
                    micros += v;
                }
            }
            info.accuracyMicros = micros;
        } else if (f[i].tag == der::kInteger) {
            info.nonce = bytesOf(f[i].contents());
        } else if (f[i].tag == der::context(0, true)) {  // tsa: one GeneralName, explicitly tagged
            x509::readGeneralNames(f[i], info.tsa);
        }
    }
    return true;
}

}  // namespace

Bytes request(const Request& r) {
    der::Writer w;
    const size_t m = w.begin(der::kSequence);
    w.integer(1);
    const size_t mi = w.begin(der::kSequence);
    const size_t al = w.begin(der::kSequence);
    w.oid(cms::hashOid(r.hashAlgorithm));
    w.end(al);
    w.octets(r.imprint.data(), r.imprint.size());
    w.end(mi);
    if (!r.policy.empty()) w.oid(r.policy);
    if (!r.nonce.empty()) w.integerUnsigned(r.nonce.data(), r.nonce.size());
    if (r.certReq) w.boolean(true);
    w.end(m);
    return w.take();
}

bool parseToken(const uint8_t* p, size_t n, cms::SignedData& sd, TstInfo& info) {
    if (!cms::parseSignedData(p, n, sd) || sd.contentType != cms::oid::kTstInfo || !sd.content) return false;
    return readTstInfo(*sd.content, info);
}

cms::Verdict TokenCheck::overall() const {
    using cms::Verdict;
    if (imprint == Verdict::Failed || signer.digest == Verdict::Failed || signer.value == Verdict::Failed ||
        signer.signingCertificate == Verdict::Failed)
        return Verdict::Failed;
    return imprint == Verdict::Passed && signer.digest == Verdict::Passed && signer.value == Verdict::Passed
               ? Verdict::Passed
               : Verdict::Unchecked;
}

TokenCheck checkToken(const uint8_t* token, size_t n, const uint8_t* data, size_t dataSize) {
    return checkToken(token, n, [data, dataSize](crypto::Hash::Algorithm a) { return cms::digest(a, data, dataSize); });
}

TokenCheck checkToken(const uint8_t* token, size_t n, const cms::ContentDigest& digestOf) {
    TokenCheck c;
    cms::SignedData sd;
    TstInfo info;
    if (!parseToken(token, n, sd, info) || sd.signers.empty()) {
        c.problem = "not a time-stamp token";
        return c;
    }
    c.time = info.genTime;
    c.authority = sd.signerCertificate(sd.signers[0]);
    const auto ia = cms::hashOf(info.hashOid);
    if (!ia || info.imprint.size() != crypto::Hash::size(*ia)) {
        c.problem = "message imprint algorithm not supported";
    } else if (!digestOf) {
        c.problem = "the time-stamped data is missing";
    } else if (info.imprint != digestOf(*ia)) {
        c.imprint = cms::Verdict::Failed;
        c.problem = "the message imprint does not match the time-stamped data";
    } else {
        c.imprint = cms::Verdict::Passed;
    }
    c.signer = cms::checkSigner(sd, sd.signers[0], nullptr, 0);
    if (!c.signer.problem.empty()) c.problem += (c.problem.empty() ? "" : "; ") + c.signer.problem;
    return c;
}

bool parseResponse(const uint8_t* p, size_t n, Response& out) {
    Tlv t;
    if (!der::read(p, p + n, t) || t.tag != der::kSequence) return false;
    const auto f = der::children(t);
    if (f.empty() || f[0].tag != der::kSequence) return false;
    const auto st = der::children(f[0]);
    int64_t status;
    if (st.empty() || !der::toInt(st[0], status)) return false;
    out.status = int(status);
    for (size_t i = 1; i < st.size(); ++i) {
        if (st[i].tag == der::kSequence) {
            for (const Tlv& s : der::children(st[i])) {
                std::string text;
                if (der::toText(s, text)) out.statusText += (out.statusText.empty() ? "" : "; ") + text;
            }
        } else if (st[i].tag == der::kBitString) {
            std::string_view bits;
            int unused;
            if (der::toBits(st[i], bits, unused))
                for (size_t b = 0; b < 32 && b / 8 < bits.size(); ++b)
                    if (uint8_t(bits[b / 8]) & (0x80 >> (b % 8))) out.failInfo |= 1u << b;
        }
    }
    if (f.size() > 1) {
        out.token = f[1].encodingBytes();
        if (!parseToken(out.token.data(), out.token.size(), out.signedData, out.info)) return false;
    }
    return true;
}

Check check(const Response& resp, const Request& req) {
    if (resp.status != 0 && resp.status != 1) return Check::NotGranted;
    if (resp.token.empty()) return Check::NoToken;
    if (resp.signedData.contentType != cms::oid::kTstInfo || resp.signedData.signers.size() != 1) return Check::WrongContent;
    const auto algo = cms::hashOf(resp.info.hashOid);
    if (!algo || *algo != req.hashAlgorithm || resp.info.imprint != req.imprint) return Check::WrongImprint;
    if (!req.nonce.empty() &&
        magnitude(resp.info.nonce.data(), resp.info.nonce.size()) != magnitude(req.nonce.data(), req.nonce.size()))
        return Check::WrongNonce;
    return Check::Ok;
}

}  // namespace leyenda::tsp
