// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/x509.h"

namespace leyenda::x509 {

using der::Bytes;
using der::Tlv;

namespace {

Bytes bytesOf(std::string_view s) { return Bytes(s.begin(), s.end()); }

// Short names for the attribute types RFC 4514 and common practice print.
std::string_view shortName(std::string_view o) {
    if (o == oid::kCommonName) return "CN";
    if (o == oid::kSurname) return "SN";
    if (o == oid::kSerialNumber) return "serialNumber";
    if (o == oid::kCountry) return "C";
    if (o == oid::kLocality) return "L";
    if (o == oid::kState) return "ST";
    if (o == oid::kOrganization) return "O";
    if (o == oid::kOrganizationalUnit) return "OU";
    if (o == oid::kTitle) return "title";
    if (o == oid::kGivenName) return "GN";
    if (o == oid::kPseudonym) return "pseudonym";
    if (o == oid::kOrganizationIdentifier) return "organizationIdentifier";
    if (o == oid::kEmailAddress) return "emailAddress";
    return {};
}

std::string escapeValue(const std::string& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        const char c = v[i];
        const bool edge = (i == 0 && (c == ' ' || c == '#')) || (i + 1 == v.size() && c == ' ');
        if (edge || c == ',' || c == '+' || c == '"' || c == '\\' || c == '<' || c == '>' || c == ';' || c == '=')
            out += '\\';
        out += c;
    }
    return out;
}

}  // namespace

bool readGeneralNames(const Tlv& seq, GeneralNames& out) {
    der::Children c(seq);
    Tlv g;
    while (c.next(g)) {
        switch (g.tag) {
            case der::context(1, false): out.emails.emplace_back(g.contents()); break;
            case der::context(2, false): out.dns.emplace_back(g.contents()); break;
            case der::context(6, false): out.uris.emplace_back(g.contents()); break;
            case der::context(4, true): {  // directoryName, explicitly tagged (a CHOICE)
                Tlv n;
                Name name;
                if (der::read(g.v, g.ve, n) && readName(n, name)) out.directoryNames.push_back(std::move(name));
                break;
            }
            case der::context(0, true): {  // otherName: type-id, [0] EXPLICIT value
                const auto kv = der::children(g);
                std::string type;
                if (kv.size() >= 2 && der::toOid(kv[0], type) && kv[1].tag == der::context(0, true)) {
                    Tlv v;
                    if (der::read(kv[1].v, kv[1].ve, v)) out.others.emplace_back(type, v.encodingBytes());
                }
                break;
            }
            default: break;
        }
    }
    return c.ok();
}

namespace {

// The URIs of the general names of the full names in CRL distribution points.
void readDistributionPoints(const Tlv& seq, std::vector<std::string>& urls) {
    for (const Tlv& dp : der::children(seq)) {
        for (const Tlv& f : der::children(dp)) {
            if (f.tag != der::context(0, true)) continue;  // distributionPoint
            for (const Tlv& name : der::children(f)) {
                if (name.tag != der::context(0, true)) continue;  // fullName
                GeneralNames g;
                readGeneralNames(name, g);
                for (auto& u : g.uris) urls.push_back(std::move(u));
            }
        }
    }
}

void decodeExtension(Certificate& c, const Extension& x) {
    Tlv v;
    if (!der::read(x.value.data(), x.value.data() + x.value.size(), v)) return;
    if (x.oid == oid::kKeyUsage) {
        std::string_view bits;
        int unused;
        if (!der::toBits(v, bits, unused)) return;
        c.hasKeyUsage = true;
        uint16_t ku = 0;
        for (int i = 0; i < 9; ++i)
            if (size_t(i / 8) < bits.size() && (uint8_t(bits[size_t(i / 8)]) & (0x80 >> (i % 8)))) ku |= uint16_t(1 << i);
        c.keyUsage = ku;
    } else if (x.oid == oid::kBasicConstraints) {
        der::Children k(v);
        Tlv t;
        while (k.next(t)) {
            bool b;
            int64_t n;
            if (der::toBool(t, b)) c.isCa = b;
            else if (der::toInt(t, n) && n >= 0 && n < 1000) c.pathLength = int(n);
        }
    } else if (x.oid == oid::kExtKeyUsage) {
        for (const Tlv& t : der::children(v)) {
            std::string o;
            if (der::toOid(t, o)) c.extKeyUsage.push_back(std::move(o));
        }
    } else if (x.oid == oid::kSubjectKeyId) {
        std::string_view s;
        if (der::toOctets(v, s)) c.subjectKeyId = bytesOf(s);
    } else if (x.oid == oid::kAuthorityKeyId) {
        for (const Tlv& t : der::children(v))
            if (t.tag == der::context(0, false)) c.authorityKeyId = bytesOf(t.contents());
    } else if (x.oid == oid::kSubjectAltName) {
        readGeneralNames(v, c.subjectAltNames);
    } else if (x.oid == oid::kCertificatePolicies) {
        for (const Tlv& pi : der::children(v)) {
            const auto f = der::children(pi);
            std::string o;
            if (!f.empty() && der::toOid(f[0], o)) c.policies.push_back(std::move(o));
        }
    } else if (x.oid == oid::kQcStatements) {
        for (const Tlv& st : der::children(v)) {
            const auto f = der::children(st);
            std::string o;
            if (f.empty() || !der::toOid(f[0], o)) continue;
            if (o == oid::kQcType && f.size() > 1)
                for (const Tlv& t : der::children(f[1])) {
                    std::string q;
                    if (der::toOid(t, q)) c.qcTypes.push_back(std::move(q));
                }
            c.qcStatements.push_back(std::move(o));
        }
    } else if (x.oid == oid::kAuthorityInfoAccess) {
        for (const Tlv& ad : der::children(v)) {
            const auto f = der::children(ad);
            std::string o;
            if (f.size() < 2 || !der::toOid(f[0], o) || f[1].tag != der::context(6, false)) continue;
            if (o == oid::kAccessOcsp) c.ocspUrls.emplace_back(f[1].contents());
            else if (o == oid::kAccessCaIssuers) c.caIssuerUrls.emplace_back(f[1].contents());
        }
    } else if (x.oid == oid::kCrlDistributionPoints) {
        readDistributionPoints(v, c.crlUrls);
    }
}

bool readExtensions(const Tlv& seq, std::vector<Extension>& out) {
    der::Children c(seq);
    Tlv e;
    while (c.next(e)) {
        const auto f = der::children(e);
        Extension x;
        size_t i = 0;
        if (f.empty() || !der::toOid(f[i++], x.oid)) return false;
        bool crit;
        if (i < f.size() && der::toBool(f[i], crit)) {
            x.critical = crit;
            ++i;
        }
        std::string_view val;
        if (i >= f.size() || !der::toOctets(f[i], val)) return false;
        x.value = bytesOf(val);
        out.push_back(std::move(x));
    }
    return c.ok();
}

bool readSignatureValue(const Tlv& t, Bytes& out) {
    std::string_view b;
    int unused;
    if (!der::toBits(t, b, unused)) return false;
    out = bytesOf(b);
    return true;
}

}  // namespace

bool readAlgorithm(const Tlv& t, AlgorithmId& out) {
    if (t.tag != der::kSequence) return false;
    der::Children c(t);
    Tlv o, p;
    if (!c.next(o) || !der::toOid(o, out.oid)) return false;
    out.params.clear();
    if (c.next(p)) out.params = p.encodingBytes();
    return c.ok();
}

bool readName(const Tlv& t, Name& out) {
    if (t.tag != der::kSequence) return false;
    out.rdns.clear();
    out.encoding = t.encodingBytes();
    der::Children sets(t);
    Tlv set;
    while (sets.next(set)) {
        if (set.tag != der::kSet) return false;
        std::vector<Name::Attribute> rdn;
        der::Children atvs(set);
        Tlv atv;
        while (atvs.next(atv)) {
            const auto kv = der::children(atv);
            Name::Attribute a;
            if (kv.size() < 2 || !der::toOid(kv[0], a.oid)) return false;
            der::toText(kv[1], a.value);
            rdn.push_back(std::move(a));
        }
        if (!atvs.ok()) return false;
        out.rdns.push_back(std::move(rdn));
    }
    return sets.ok();
}

std::string Name::get(std::string_view o) const {
    for (const auto& rdn : rdns)
        for (const auto& a : rdn)
            if (a.oid == o) return a.value;
    return {};
}

std::vector<std::string> Name::getAll(std::string_view o) const {
    std::vector<std::string> out;
    for (const auto& rdn : rdns)
        for (const auto& a : rdn)
            if (a.oid == o) out.push_back(a.value);
    return out;
}

std::string Name::toString() const {
    std::string out;
    for (size_t i = rdns.size(); i-- > 0;) {
        if (!out.empty()) out += ", ";
        for (size_t k = 0; k < rdns[i].size(); ++k) {
            if (k) out += "+";
            const auto& a = rdns[i][k];
            const std::string_view s = shortName(a.oid);
            out += s.empty() ? a.oid : std::string(s);
            out += "=";
            out += escapeValue(a.value);
        }
    }
    return out;
}

const Extension* Certificate::extension(std::string_view o) const {
    for (const auto& x : extensions)
        if (x.oid == o) return &x;
    return nullptr;
}

std::shared_ptr<const Certificate> parseCertificate(const Tlv& top) {
    if (top.tag != der::kSequence) return nullptr;
    auto c = std::make_shared<Certificate>();
    c->encoding = top.encodingBytes();
    Tlv cert;
    if (!der::read(c->encoding, cert)) return nullptr;
    const auto parts = der::children(cert);
    if (parts.size() != 3 || parts[0].tag != der::kSequence) return nullptr;
    c->tbsStart = size_t(parts[0].start - c->encoding.data());
    c->tbsLength = size_t(parts[0].next - parts[0].start);
    if (!readAlgorithm(parts[1], c->outerAlgorithm) || !readSignatureValue(parts[2], c->signature)) return nullptr;

    const auto f = der::children(parts[0]);
    size_t i = 0;
    if (i < f.size() && f[i].tag == der::context(0, true)) {
        Tlv v;
        int64_t n;
        if (!der::read(f[i].v, f[i].ve, v) || !der::toInt(v, n) || n < 0 || n > 2) return nullptr;
        c->version = int(n) + 1;
        ++i;
    }
    std::string_view serial;
    if (f.size() < i + 6 || !der::toIntBytes(f[i], serial)) return nullptr;
    c->serial = bytesOf(serial);
    if (!readAlgorithm(f[i + 1], c->signatureAlgorithm) || !readName(f[i + 2], c->issuer)) return nullptr;
    const auto validity = der::children(f[i + 3]);
    if (validity.size() != 2 || !der::toTime(validity[0], c->notBefore) || !der::toTime(validity[1], c->notAfter))
        return nullptr;
    if (!readName(f[i + 4], c->subject)) return nullptr;
    const auto spki = der::children(f[i + 5]);
    std::string_view key;
    int unused;
    if (spki.size() != 2 || !readAlgorithm(spki[0], c->keyAlgorithm) || !der::toBits(spki[1], key, unused))
        return nullptr;
    c->subjectPublicKeyInfo = f[i + 5].encodingBytes();
    c->publicKey = bytesOf(key);
    for (size_t k = i + 6; k < f.size(); ++k) {
        if (f[k].tag != der::context(3, true)) continue;  // issuer and subject unique IDs are skipped
        Tlv seq;
        if (!der::read(f[k].v, f[k].ve, seq) || !readExtensions(seq, c->extensions)) return nullptr;
    }
    for (const auto& x : c->extensions) decodeExtension(*c, x);
    return c;
}

std::shared_ptr<const Certificate> parseCertificate(const uint8_t* p, size_t n) {
    Tlv t;
    if (!der::read(p, p + n, t)) return nullptr;
    return parseCertificate(t);
}

const Crl::Revoked* Crl::find(const Bytes& serial) const {
    for (const auto& r : revoked)
        if (r.serial == serial) return &r;
    return nullptr;
}

std::shared_ptr<const Crl> parseCrl(const uint8_t* p, size_t n) {
    Tlv top;
    if (!der::read(p, p + n, top) || top.tag != der::kSequence) return nullptr;
    auto c = std::make_shared<Crl>();
    c->encoding = top.encodingBytes();
    Tlv crl;
    if (!der::read(c->encoding, crl)) return nullptr;
    const auto parts = der::children(crl);
    AlgorithmId outer;
    if (parts.size() != 3 || parts[0].tag != der::kSequence || !readAlgorithm(parts[1], outer) ||
        !readSignatureValue(parts[2], c->signature))
        return nullptr;
    c->tbsStart = size_t(parts[0].start - c->encoding.data());
    c->tbsLength = size_t(parts[0].next - parts[0].start);
    const auto f = der::children(parts[0]);
    size_t i = 0;
    int64_t version;
    if (i < f.size() && der::toInt(f[i], version)) ++i;
    if (f.size() < i + 3 || !readAlgorithm(f[i], c->signatureAlgorithm) || !readName(f[i + 1], c->issuer) ||
        !der::toTime(f[i + 2], c->thisUpdate))
        return nullptr;
    i += 3;
    if (i < f.size() && der::toTime(f[i], c->nextUpdate)) ++i;
    if (i < f.size() && f[i].tag == der::kSequence) {
        for (const Tlv& r : der::children(f[i])) {
            const auto rf = der::children(r);
            std::string_view s;
            Crl::Revoked rv;
            if (rf.size() < 2 || !der::toIntBytes(rf[0], s) || !der::toTime(rf[1], rv.when)) return nullptr;
            rv.serial = bytesOf(s);
            if (rf.size() > 2) {
                std::vector<Extension> ext;
                if (readExtensions(rf[2], ext))
                    for (const auto& x : ext) {
                        Tlv v;
                        int64_t reason;
                        if (x.oid == oid::kCrlReason && der::read(x.value, v) && der::toInt(v, reason)) rv.reason = int(reason);
                    }
            }
            c->revoked.push_back(std::move(rv));
        }
        ++i;
    }
    if (i < f.size() && f[i].tag == der::context(0, true)) {
        Tlv seq;
        if (der::read(f[i].v, f[i].ve, seq)) readExtensions(seq, c->extensions);
    }
    return c;
}

}  // namespace leyenda::x509
