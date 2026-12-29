// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/cms.h"

#include <algorithm>

#include "sign/pubkey.h"

namespace leyenda::cms {

using der::Bytes;
using der::Tlv;

namespace {

Bytes bytesOf(std::string_view s) { return Bytes(s.begin(), s.end()); }

bool readAttributes(const Tlv& set, std::vector<Attribute>& out) {
    der::Children c(set);
    Tlv a;
    while (c.next(a)) {
        const auto kv = der::children(a);
        Attribute at;
        if (kv.size() != 2 || !der::toOid(kv[0], at.oid) || kv[1].tag != der::kSet) return false;
        for (const Tlv& v : der::children(kv[1])) at.values.push_back(v.encodingBytes());
        out.push_back(std::move(at));
    }
    return c.ok();
}

const Attribute* findAttr(const std::vector<Attribute>& v, std::string_view o) {
    for (const auto& a : v)
        if (a.oid == o) return &a;
    return nullptr;
}

// The contents of an OCTET STRING, joined from its pieces when it is constructed (BER).
bool octetsJoined(const Tlv& t, Bytes& out, int depth = 0) {
    if (t.tag == der::kOctetString) {
        out.insert(out.end(), t.v, t.ve);
        return true;
    }
    if (t.tag != (der::kOctetString | der::kConstructed) || depth > 8) return false;
    for (const Tlv& k : der::children(t))
        if (!octetsJoined(k, out, depth + 1)) return false;
    return true;
}

bool readSignerInfo(const Tlv& t, SignerInfo& s) {
    const auto f = der::children(t);
    if (f.size() < 5) return false;
    size_t i = 0;
    int64_t v;
    if (!der::toInt(f[i++], v)) return false;
    s.version = int(v);
    if (f[i].tag == der::kSequence) {
        const auto is = der::children(f[i]);
        std::string_view serial;
        if (is.size() != 2 || !x509::readName(is[0], s.issuer) || !der::toIntBytes(is[1], serial)) return false;
        s.serial = bytesOf(serial);
    } else if (f[i].tag == der::context(0, false)) {
        s.subjectKeyId = bytesOf(f[i].contents());
    } else {
        return false;
    }
    ++i;
    if (!x509::readAlgorithm(f[i++], s.digestAlgorithm)) return false;
    if (i < f.size() && f[i].tag == der::context(0, true)) {
        s.hasSignedAttrs = true;
        if (!readAttributes(f[i], s.signedAttrs)) return false;
        // what the signature covers: the attributes with a SET OF tag, in DER
        s.signedAttrsDer = f[i].indefinite ? der::canonical(f[i]) : f[i].encodingBytes();
        s.signedAttrsDer[0] = der::kSet;
        ++i;
    }
    if (i >= f.size()) return false;
    if (!x509::readAlgorithm(f[i++], s.signatureAlgorithm)) return false;
    std::string_view sig;
    if (i >= f.size() || !der::toOctets(f[i++], sig)) return false;
    s.signature = bytesOf(sig);
    if (i < f.size() && f[i].tag == der::context(1, true) && !readAttributes(f[i], s.unsignedAttrs)) return false;
    return true;
}

void writeAlgorithm(der::Writer& w, const x509::AlgorithmId& a) {
    const size_t m = w.begin(der::kSequence);
    w.oid(a.oid);
    w.raw(a.params);
    w.end(m);
}

void writeAttribute(der::Writer& w, const Attribute& a) {
    const size_t m = w.begin(der::kSequence);
    w.oid(a.oid);
    const size_t s = w.begin(der::kSet);
    for (const auto& v : a.values) w.raw(v);
    w.endSetOf(s);
    w.end(m);
}

x509::AlgorithmId hashAlgorithm(crypto::Hash::Algorithm a, bool nullParams) {
    x509::AlgorithmId id{std::string(hashOid(a)), {}};
    if (nullParams) id.params = {der::kNull, 0};
    return id;
}

}  // namespace

std::optional<crypto::Hash::Algorithm> hashOf(std::string_view o) {
    if (o == x509::oid::kSha256) return crypto::Hash::Sha256;
    if (o == x509::oid::kSha384) return crypto::Hash::Sha384;
    if (o == x509::oid::kSha512) return crypto::Hash::Sha512;
    if (o == x509::oid::kSha1) return crypto::Hash::Sha1;
    return std::nullopt;
}

std::string_view hashOid(crypto::Hash::Algorithm a) {
    switch (a) {
        case crypto::Hash::Sha1: return x509::oid::kSha1;
        case crypto::Hash::Sha256: return x509::oid::kSha256;
        case crypto::Hash::Sha384: return x509::oid::kSha384;
        case crypto::Hash::Sha512: return x509::oid::kSha512;
    }
    return {};
}

Bytes digest(crypto::Hash::Algorithm a, const uint8_t* p, size_t n) {
    Bytes out(crypto::Hash::size(a));
    crypto::Hash h(a);
    h.update(p, n);
    h.finish(out.data());
    return out;
}

const Attribute* SignerInfo::signedAttr(std::string_view o) const { return findAttr(signedAttrs, o); }
const Attribute* SignerInfo::unsignedAttr(std::string_view o) const { return findAttr(unsignedAttrs, o); }

Bytes SignerInfo::messageDigest() const {
    const Attribute* a = signedAttr(oid::kMessageDigest);
    Tlv t;
    std::string_view s;
    if (!a || a->values.size() != 1 || !der::read(a->values[0], t) || !der::toOctets(t, s)) return {};
    return bytesOf(s);
}

std::string SignerInfo::contentType() const {
    const Attribute* a = signedAttr(oid::kContentType);
    Tlv t;
    std::string o;
    if (!a || a->values.size() != 1 || !der::read(a->values[0], t) || !der::toOid(t, o)) return {};
    return o;
}

bool SignerInfo::signingTime(int64_t& out) const {
    const Attribute* a = signedAttr(oid::kSigningTime);
    Tlv t;
    return a && a->values.size() == 1 && der::read(a->values[0], t) && der::toTime(t, out);
}

bool SignerInfo::signingCertificateHash(crypto::Hash::Algorithm& algo, Bytes& hash) const {
    const Attribute* v2 = signedAttr(oid::kSigningCertificateV2);
    const Attribute* v1 = v2 ? nullptr : signedAttr(oid::kSigningCertificate);
    const Attribute* a = v2 ? v2 : v1;
    Tlv t;
    if (!a || a->values.empty() || !der::read(a->values[0], t)) return false;
    const auto top = der::children(t);
    if (top.empty()) return false;
    const auto ids = der::children(top[0]);
    if (ids.empty()) return false;
    const auto f = der::children(ids[0]);
    size_t i = 0;
    algo = v2 ? crypto::Hash::Sha256 : crypto::Hash::Sha1;  // the default of ESSCertIDv2, and ESSCertID's only one
    if (v2 && !f.empty() && f[0].tag == der::kSequence) {
        x509::AlgorithmId id;
        if (!x509::readAlgorithm(f[0], id)) return false;
        const auto h = hashOf(id.oid);
        if (!h) return false;
        algo = *h;
        ++i;
    }
    std::string_view s;
    if (i >= f.size() || !der::toOctets(f[i], s)) return false;
    hash = bytesOf(s);
    return true;
}

bool SignerInfo::identifies(const x509::Certificate& cert) const {
    if (!subjectKeyId.empty()) return subjectKeyId == cert.subjectKeyId;
    return serial == cert.serial && issuer == cert.issuer;
}

std::shared_ptr<const x509::Certificate> SignedData::signerCertificate(const SignerInfo& s) const {
    for (const auto& c : certificates)
        if (s.identifies(*c)) return c;
    return nullptr;
}

bool parseSignedData(const uint8_t* p, size_t n, SignedData& out) {
    Tlv ci;
    if (!der::read(p, p + n, ci) || ci.tag != der::kSequence) return false;
    const auto top = der::children(ci);
    std::string type;
    if (top.size() < 2 || !der::toOid(top[0], type) || type != oid::kSignedData || top[1].tag != der::context(0, true))
        return false;
    Tlv sdt;
    if (!der::read(top[1].v, top[1].ve, sdt) || sdt.tag != der::kSequence) return false;
    const auto f = der::children(sdt);
    if (f.size() < 4) return false;
    size_t i = 0;
    int64_t v;
    if (!der::toInt(f[i++], v)) return false;
    out.version = int(v);
    if (f[i].tag != der::kSet) return false;
    for (const Tlv& a : der::children(f[i])) {
        x509::AlgorithmId id;
        if (x509::readAlgorithm(a, id)) out.digestAlgorithms.push_back(std::move(id));
    }
    ++i;
    const auto eci = der::children(f[i++]);
    if (eci.empty() || !der::toOid(eci[0], out.contentType)) return false;
    if (eci.size() > 1 && eci[1].tag == der::context(0, true)) {
        Tlv oc;
        Bytes content;
        if (!der::read(eci[1].v, eci[1].ve, oc) || !octetsJoined(oc, content)) return false;
        out.content = std::move(content);
    }
    for (; i < f.size(); ++i) {
        if (f[i].tag == der::context(0, true)) {
            for (const Tlv& c : der::children(f[i]))
                if (c.tag == der::kSequence)  // other certificate formats are skipped
                    if (auto cert = x509::parseCertificate(c)) out.certificates.push_back(std::move(cert));
        } else if (f[i].tag == der::context(1, true)) {
            for (const Tlv& c : der::children(f[i])) out.crls.push_back(c.encodingBytes());
        } else if (f[i].tag == der::kSet) {
            for (const Tlv& s : der::children(f[i])) {
                SignerInfo si;
                if (!readSignerInfo(s, si)) return false;
                out.signers.push_back(std::move(si));
            }
        }
    }
    return true;
}

// ---- writing ------------------------------------------------------------------------------------------

SignerCheck checkSigner(const SignedData& sd, const SignerInfo& s, const uint8_t* content, size_t n) {
    if (!content && sd.content) {
        content = sd.content->data();
        n = sd.content->size();
    }
    if (!content) return checkSigner(sd, s, ContentDigest());
    return checkSigner(sd, s, [content, n](crypto::Hash::Algorithm a) { return digest(a, content, n); });
}

namespace {
SignerCheck check(const SignedData& sd, const SignerInfo& s, const ContentDigest& digestOf, bool counter);
}  // namespace

SignerCheck checkSigner(const SignedData& sd, const SignerInfo& s, const ContentDigest& digestOf) {
    return check(sd, s, digestOf, false);
}

SignerCheck checkCounterSigner(const SignedData& sd, const SignerInfo& s, const SignerInfo& parent) {
    const Bytes& value = parent.signature;
    return check(sd, s, [&value](crypto::Hash::Algorithm a) { return digest(a, value.data(), value.size()); }, true);
}

bool parseSignerInfo(const uint8_t* p, size_t n, SignerInfo& out) {
    Tlv t;
    out = SignerInfo();
    return der::read(p, p + n, t) && t.tag == der::kSequence && readSignerInfo(t, out);
}

namespace {

SignerCheck check(const SignedData& sd, const SignerInfo& s, const ContentDigest& digestOf, bool counter) {
    SignerCheck c;
    auto note = [&c](const char* what) {
        if (!c.problem.empty()) c.problem += "; ";
        c.problem += what;
    };
    const bool content = bool(digestOf);
    const auto alg = hashOf(s.digestAlgorithm.oid);
    if (!alg) {
        note("digest algorithm not supported");
        return c;
    }
    Bytes signedDigest;
    if (s.hasSignedAttrs) {
        const Bytes md = s.messageDigest();
        if (md.empty()) {
            c.digest = Verdict::Failed;
            note("no message-digest attribute");
        } else if (!content) {
            note("the signed content is missing");
        } else if (md != digestOf(*alg)) {
            c.digest = Verdict::Failed;
            note("the message digest does not match the signed content");
        } else {
            c.digest = Verdict::Passed;
        }
        if (counter && s.signedAttr(oid::kContentType)) {
            c.digest = Verdict::Failed;
            note("a counter-signature has a content-type attribute");
        } else if (!counter && c.digest == Verdict::Passed && s.contentType() != sd.contentType) {
            c.digest = Verdict::Failed;
            note("the content-type attribute differs from the content type");
        }
        signedDigest = digest(*alg, s.signedAttrsDer.data(), s.signedAttrsDer.size());
    } else if (content) {
        signedDigest = digestOf(*alg);  // the value signs the content's digest itself
    } else {
        note("the signed content is missing");
    }
    const auto cert = sd.signerCertificate(s);
    if (!cert) {
        note("the signer's certificate is not in the signature");
        return c;
    }
    const auto named = pubkey::namedDigest(s.signatureAlgorithm);
    if (named && *named != *alg) {
        c.value = Verdict::Failed;
        note("the signature algorithm names another digest than the digest algorithm");
    } else if (!signedDigest.empty()) {
        const pubkey::Result v = pubkey::verify(cert->keyAlgorithm, cert->publicKey, s.signatureAlgorithm, *alg,
                                                signedDigest.data(), signedDigest.size(), s.signature.data(),
                                                s.signature.size());
        if (v == pubkey::Result::Unsupported) {
            note("signature algorithm or key not supported");
        } else if (v == pubkey::Result::Valid) {
            c.value = Verdict::Passed;
            if (!s.hasSignedAttrs) c.digest = Verdict::Passed;
        } else {
            c.value = Verdict::Failed;
            note("the signature value does not verify with the signer's certificate");
        }
    }
    crypto::Hash::Algorithm ha;
    Bytes h;
    if (s.signingCertificateHash(ha, h)) {
        if (h == digest(ha, cert->encoding.data(), cert->encoding.size())) {
            c.signingCertificate = Verdict::Passed;
        } else {
            c.signingCertificate = Verdict::Failed;
            note("the signing-certificate attribute names another certificate");
        }
    }
    return c;
}

}  // namespace

Bytes signedAttributes(const SignedAttributesInput& in) {
    auto cert = x509::parseCertificate(in.signerCertificate.data(), in.signerCertificate.size());
    der::Writer w;
    const size_t set = w.begin(der::kSet);
    {  // content-type
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kContentType);
        const size_t s = w.begin(der::kSet);
        w.oid(in.contentType);
        w.end(s);
        w.end(a);
    }
    {  // message-digest
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kMessageDigest);
        const size_t s = w.begin(der::kSet);
        w.octets(in.messageDigest.data(), in.messageDigest.size());
        w.end(s);
        w.end(a);
    }
    {  // signing-certificate-v2: the certificate's hash, and its issuer and serial number
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kSigningCertificateV2);
        const size_t s = w.begin(der::kSet);
        const size_t scv2 = w.begin(der::kSequence);
        const size_t certs = w.begin(der::kSequence);
        const size_t id = w.begin(der::kSequence);
        if (in.digestAlgorithm != crypto::Hash::Sha256) writeAlgorithm(w, hashAlgorithm(in.digestAlgorithm, false));
        const Bytes h = digest(in.digestAlgorithm, in.signerCertificate.data(), in.signerCertificate.size());
        w.octets(h.data(), h.size());
        if (cert) {
            const size_t is = w.begin(der::kSequence);
            const size_t gn = w.begin(der::kSequence);
            const size_t dn = w.begin(der::context(4, true));
            w.raw(cert->issuer.encoding);
            w.end(dn);
            w.end(gn);
            w.octets(cert->serial.data(), cert->serial.size(), der::kInteger);  // as encoded in the certificate
            w.end(is);
        }
        w.end(id);
        w.end(certs);
        w.end(scv2);
        w.end(s);
        w.end(a);
    }
    if (in.signingTime) {  // signing-time
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kSigningTime);
        const size_t s = w.begin(der::kSet);
        w.time(*in.signingTime);
        w.end(s);
        w.end(a);
    }
    if (!in.commitmentType.empty()) {  // commitment-type-indication
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kCommitmentType);
        const size_t s = w.begin(der::kSet);
        const size_t cti = w.begin(der::kSequence);
        w.oid(in.commitmentType);
        w.end(cti);
        w.end(s);
        w.end(a);
    }
    if (!in.signerCountry.empty() || !in.signerLocality.empty()) {  // signer-location, explicit tags
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kSignerLocation);
        const size_t s = w.begin(der::kSet);
        const size_t sl = w.begin(der::kSequence);
        if (!in.signerCountry.empty()) {
            const size_t c = w.begin(der::context(0, true));
            w.utf8(in.signerCountry);
            w.end(c);
        }
        if (!in.signerLocality.empty()) {
            const size_t l = w.begin(der::context(1, true));
            w.utf8(in.signerLocality);
            w.end(l);
        }
        w.end(sl);
        w.end(s);
        w.end(a);
    }
    if (in.policy) {  // signature-policy-identifier
        const size_t a = w.begin(der::kSequence);
        w.oid(oid::kSignaturePolicyId);
        const size_t s = w.begin(der::kSet);
        const size_t spi = w.begin(der::kSequence);
        w.oid(in.policy->oid);
        const size_t hv = w.begin(der::kSequence);
        writeAlgorithm(w, hashAlgorithm(in.policy->hashAlgorithm, false));
        w.octets(in.policy->hash.data(), in.policy->hash.size());
        w.end(hv);
        if (!in.policy->uri.empty()) {
            const size_t qs = w.begin(der::kSequence);
            const size_t q = w.begin(der::kSequence);
            w.oid(oid::kSpUri);
            w.ia5(in.policy->uri);
            w.end(q);
            w.end(qs);
        }
        w.end(spi);
        w.end(s);
        w.end(a);
    }
    w.endSetOf(set);
    return w.take();
}

x509::AlgorithmId signatureAlgorithm(KeyType key, crypto::Hash::Algorithm d) {
    using namespace x509::oid;
    switch (key) {
        case KeyType::Rsa: {
            std::string_view o = d == crypto::Hash::Sha384 ? kSha384WithRsa
                                 : d == crypto::Hash::Sha512 ? kSha512WithRsa
                                 : d == crypto::Hash::Sha1   ? kSha1WithRsa
                                                             : kSha256WithRsa;
            return {std::string(o), {der::kNull, 0}};
        }
        case KeyType::Ecdsa: {
            std::string_view o = d == crypto::Hash::Sha384 ? kEcdsaSha384 : d == crypto::Hash::Sha512 ? kEcdsaSha512 : kEcdsaSha256;
            return {std::string(o), {}};
        }
        case KeyType::RsaPss: {
            der::Writer w;
            const size_t p = w.begin(der::kSequence);
            const size_t h = w.begin(der::context(0, true));
            writeAlgorithm(w, hashAlgorithm(d, true));
            w.end(h);
            const size_t m = w.begin(der::context(1, true));
            const size_t mg = w.begin(der::kSequence);
            w.oid(kMgf1);
            writeAlgorithm(w, hashAlgorithm(d, true));
            w.end(mg);
            w.end(m);
            const size_t sl = w.begin(der::context(2, true));
            w.integer(int64_t(crypto::Hash::size(d)));
            w.end(sl);
            w.end(p);
            return {std::string(kRsaPss), w.take()};
        }
    }
    return {};
}

Bytes ecdsaRawToDer(const uint8_t* p, size_t n) {
    if (n == 0 || n % 2 || n > 264) return {};
    der::Writer w;
    const size_t m = w.begin(der::kSequence);
    w.integerUnsigned(p, n / 2);
    w.integerUnsigned(p + n / 2, n / 2);
    w.end(m);
    return w.take();
}

Bytes digestInfo(crypto::Hash::Algorithm a, const Bytes& d) {
    der::Writer w;
    const size_t m = w.begin(der::kSequence);
    writeAlgorithm(w, hashAlgorithm(a, true));
    w.octets(d.data(), d.size());
    w.end(m);
    return w.take();
}

Bytes signedData(const SignedDataInput& in) {
    auto cert = x509::parseCertificate(in.signerCertificate.data(), in.signerCertificate.size());
    if (!cert || in.signedAttrs.empty() || in.signedAttrs[0] != der::kSet) return {};
    der::Writer w;
    const size_t ci = w.begin(der::kSequence);
    w.oid(oid::kSignedData);
    const size_t ex = w.begin(der::context(0, true));
    const size_t sd = w.begin(der::kSequence);
    w.integer(1);
    const size_t algs = w.begin(der::kSet);
    writeAlgorithm(w, hashAlgorithm(in.digestAlgorithm, false));
    w.end(algs);
    const size_t eci = w.begin(der::kSequence);
    w.oid(oid::kData);
    w.end(eci);
    const size_t certs = w.begin(der::context(0, true));
    w.raw(in.signerCertificate);
    for (const auto& c : in.chain) w.raw(c);
    w.end(certs);
    const size_t infos = w.begin(der::kSet);
    const size_t si = w.begin(der::kSequence);
    w.integer(1);
    const size_t ias = w.begin(der::kSequence);
    w.raw(cert->issuer.encoding);
    w.octets(cert->serial.data(), cert->serial.size(), der::kInteger);
    w.end(ias);
    writeAlgorithm(w, hashAlgorithm(in.digestAlgorithm, false));
    Bytes attrs = in.signedAttrs;
    attrs[0] = der::context(0, true);
    w.raw(attrs);
    writeAlgorithm(w, in.signatureAlgorithm);
    w.octets(in.signature.data(), in.signature.size());
    if (!in.unsignedAttrs.empty()) {
        const size_t ua = w.begin(der::context(1, true));
        for (const auto& a : in.unsignedAttrs) writeAttribute(w, a);
        w.endSetOf(ua);
    }
    w.end(si);
    w.end(infos);
    w.end(sd);
    w.end(ex);
    w.end(ci);
    return w.take();
}

Bytes addUnsignedAttribute(const uint8_t* p, size_t n, const Attribute& attr) {
    Tlv ci;
    if (!der::read(p, p + n, ci) || ci.tag != der::kSequence) return {};
    const auto top = der::children(ci);
    std::string type;
    if (top.size() < 2 || !der::toOid(top[0], type) || type != oid::kSignedData || top[1].tag != der::context(0, true))
        return {};
    Tlv sdt;
    if (!der::read(top[1].v, top[1].ve, sdt) || sdt.tag != der::kSequence) return {};
    const auto f = der::children(sdt);
    if (f.empty() || f.back().tag != der::kSet) return {};
    const auto signers = der::children(f.back());
    if (signers.size() != 1) return {};
    const auto sf = der::children(signers[0]);
    if (sf.size() < 5) return {};

    der::Writer w;
    const size_t mci = w.begin(der::kSequence);
    w.raw(top[0].encoding());
    const size_t mex = w.begin(der::context(0, true));
    const size_t msd = w.begin(der::kSequence);
    for (size_t i = 0; i + 1 < f.size(); ++i) w.raw(f[i].encoding());
    const size_t mset = w.begin(der::kSet);
    const size_t msi = w.begin(der::kSequence);
    std::vector<Attribute> unsignedAttrs;
    for (const Tlv& k : sf) {
        if (k.tag == der::context(1, true)) {
            if (!readAttributes(k, unsignedAttrs)) return {};
        } else {
            w.raw(k.encoding());
        }
    }
    unsignedAttrs.push_back(attr);
    const size_t mua = w.begin(der::context(1, true));
    for (const auto& a : unsignedAttrs) writeAttribute(w, a);
    w.endSetOf(mua);
    w.end(msi);
    w.end(mset);
    w.end(msd);
    w.end(mex);
    w.end(mci);
    return w.take();
}

Bytes addValidationData(const uint8_t* p, size_t n, const std::vector<Bytes>& certificates,
                        const std::vector<Bytes>& crls, const std::vector<Bytes>& ocspResponses) {
    Tlv ci;
    if (!der::read(p, p + n, ci) || ci.tag != der::kSequence) return {};
    const auto top = der::children(ci);
    std::string type;
    if (top.size() < 2 || !der::toOid(top[0], type) || type != oid::kSignedData || top[1].tag != der::context(0, true))
        return {};
    Tlv sdt;
    if (!der::read(top[1].v, top[1].ve, sdt) || sdt.tag != der::kSequence) return {};
    const auto f = der::children(sdt);
    if (f.size() < 4 || f.back().tag != der::kSet) return {};
    std::vector<Bytes> certs, revs;
    for (const Tlv& k : f) {
        if (k.tag == der::context(0, true))
            for (const Tlv& c : der::children(k)) certs.push_back(c.encodingBytes());
        else if (k.tag == der::context(1, true))
            for (const Tlv& c : der::children(k)) revs.push_back(c.encodingBytes());
    }
    auto addUnique = [](std::vector<Bytes>& to, const Bytes& b) {
        if (!b.empty() && std::find(to.begin(), to.end(), b) == to.end()) to.push_back(b);
    };
    for (const Bytes& c : certificates) addUnique(certs, c);
    for (const Bytes& c : crls) addUnique(revs, c);
    bool other = false;
    for (const Bytes& o : ocspResponses) {
        der::Writer ow;
        const size_t m = ow.begin(der::context(1, true));  // OtherRevocationInfoFormat
        ow.oid(oid::kOcspResponseInfo);
        ow.raw(o);
        ow.end(m);
        addUnique(revs, ow.take());
        other = true;
    }
    for (const Bytes& r : revs) other |= !r.empty() && r[0] == der::context(1, true);

    der::Writer w;
    const size_t mci = w.begin(der::kSequence);
    w.raw(top[0].encoding());
    const size_t mex = w.begin(der::context(0, true));
    const size_t msd = w.begin(der::kSequence);
    int64_t version = 1;
    if (!der::toInt(f[0], version)) return {};
    if (other && version < 5) w.integer(5);  // RFC 5652 5.1: other revocation information formats
    else w.raw(f[0].encoding());
    w.raw(f[1].encoding());
    w.raw(f[2].encoding());
    if (!certs.empty()) {
        const size_t m = w.begin(der::context(0, true));
        for (const Bytes& c : certs) w.raw(c);  // those it had in their order, then the new ones
        w.end(m);
    }
    if (!revs.empty()) {
        const size_t m = w.begin(der::context(1, true));
        for (const Bytes& r : revs) w.raw(r);
        w.end(m);
    }
    w.raw(f.back().encoding());
    w.end(msd);
    w.end(mex);
    w.end(mci);
    return w.take();
}

// ---- archive-time-stamp-v3 ----------------------------------------------------------------------------

namespace {

// The parts of a ContentInfo with SignedData that the archive-time-stamp-v3 input names.
struct RawSignedData {
    Tlv contentType;  // encapContentInfo.eContentType
    std::vector<Tlv> certificates, crls, signers;
};

bool rawSignedData(const uint8_t* p, size_t n, RawSignedData& out) {
    Tlv ci;
    if (!der::read(p, p + n, ci) || ci.tag != der::kSequence) return false;
    const auto top = der::children(ci);
    std::string type;
    if (top.size() < 2 || !der::toOid(top[0], type) || type != oid::kSignedData || top[1].tag != der::context(0, true))
        return false;
    Tlv sdt;
    if (!der::read(top[1].v, top[1].ve, sdt) || sdt.tag != der::kSequence) return false;
    const auto f = der::children(sdt);
    if (f.size() < 4 || f[2].tag != der::kSequence || f.back().tag != der::kSet) return false;
    const auto eci = der::children(f[2]);
    if (eci.empty() || eci[0].tag != der::kOid) return false;
    out.contentType = eci[0];
    for (size_t i = 3; i + 1 < f.size(); ++i) {
        if (f[i].tag == der::context(0, true)) out.certificates = der::children(f[i]);
        else if (f[i].tag == der::context(1, true)) out.crls = der::children(f[i]);
    }
    out.signers = der::children(f.back());
    return true;
}

Bytes hashBytes(crypto::Hash::Algorithm a, std::string_view s) {
    return digest(a, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

}  // namespace

bool atsHashes(const uint8_t* p, size_t n, size_t signer, crypto::Hash::Algorithm a, AtsHashes& out) {
    out = AtsHashes();
    RawSignedData sd;
    if (!rawSignedData(p, n, sd) || signer >= sd.signers.size()) return false;
    for (const Tlv& c : sd.certificates) out.certificates.push_back(hashBytes(a, c.encoding()));
    for (const Tlv& c : sd.crls) out.crls.push_back(hashBytes(a, c.encoding()));
    for (const Tlv& k : der::children(sd.signers[signer])) {
        if (k.tag != der::context(1, true)) continue;
        for (const Tlv& attr : der::children(k)) {
            const auto af = der::children(attr);
            if (af.size() != 2 || af[0].tag != der::kOid || af[1].tag != der::kSet) return false;
            for (const Tlv& v : der::children(af[1])) {
                std::string both(af[0].encoding());
                both += v.encoding();
                out.unsignedAttrValues.push_back(hashBytes(a, both));
            }
        }
    }
    return true;
}

Bytes atsHashIndexV3(const AtsHashes& h, crypto::Hash::Algorithm a) {
    der::Writer w;
    const size_t m = w.begin(der::kSequence);
    if (a != crypto::Hash::Sha256) {  // DEFAULT {algorithm id-sha256}
        const size_t ma = w.begin(der::kSequence);
        w.oid(hashOid(a));
        w.end(ma);
    }
    for (const auto* list : {&h.certificates, &h.crls, &h.unsignedAttrValues}) {
        const size_t ml = w.begin(der::kSequence);
        for (const Bytes& b : *list) w.octets(b.data(), b.size());
        w.end(ml);
    }
    w.end(m);
    return w.take();
}

bool parseAtsHashIndexV3(const uint8_t* p, size_t n, crypto::Hash::Algorithm& a, AtsHashes& out) {
    out = AtsHashes();
    a = crypto::Hash::Sha256;
    Tlv t;
    if (!der::read(p, p + n, t) || t.tag != der::kSequence) return false;
    auto f = der::children(t);
    if (f.size() == 4) {
        const auto alg = der::children(f[0]);
        std::string o;
        if (alg.empty() || !der::toOid(alg[0], o)) return false;
        const auto h = cms::hashOf(o);
        if (!h) return false;
        a = *h;
        f.erase(f.begin());
    }
    if (f.size() != 3) return false;
    std::vector<Bytes>* lists[] = {&out.certificates, &out.crls, &out.unsignedAttrValues};
    for (size_t i = 0; i < 3; ++i) {
        if (f[i].tag != der::kSequence) return false;
        for (const Tlv& o : der::children(f[i])) {
            std::string_view b;
            if (!der::toOctets(o, b)) return false;
            lists[i]->emplace_back(b.begin(), b.end());
        }
    }
    return true;
}

Bytes atsV3Imprint(const uint8_t* p, size_t n, size_t signer, crypto::Hash::Algorithm a, const Bytes& contentDigest,
                   const Bytes& hashIndex) {
    RawSignedData sd;
    if (!rawSignedData(p, n, sd) || signer >= sd.signers.size()) return {};
    std::string input(sd.contentType.encoding());
    input.append(reinterpret_cast<const char*>(contentDigest.data()), contentDigest.size());
    for (const Tlv& k : der::children(sd.signers[signer]))
        if (k.tag != der::context(1, true)) input += k.encoding();
    input.append(reinterpret_cast<const char*>(hashIndex.data()), hashIndex.size());
    return hashBytes(a, input);
}

}  // namespace leyenda::cms
