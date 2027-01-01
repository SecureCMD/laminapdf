// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
#include "sign/asic.h"

#include <algorithm>
#include <map>
#include <optional>
#include <unordered_map>

#include "nav/xml.h"
#include "sign/tsp.h"
#include "sign/x509.h"

namespace leyenda::asic {

namespace {

constexpr std::string_view kMetaInf = "META-INF/";
constexpr size_t kMaxSigners = 16;        // per CMS signature file, counter-signatures included
constexpr int kMaxCounterDepth = 4;       // counter-signatures of counter-signatures
constexpr size_t kMaxCertificates = 64;   // per signature
constexpr size_t kMaxXmlSignatures = 64;  // per XAdES file
constexpr size_t kMaxReferences = 4096;   // per manifest
constexpr size_t kMaxAllReferences = size_t(1) << 16;  // over all manifests
constexpr size_t kMaxSignatureFiles = 256;
constexpr size_t kMaxMetaSize = size_t(16) << 20;  // bytes of a manifest or signature file that is read

void note(std::string& to, std::string_view what) {
    if (!to.empty()) to += "; ";
    to += what;
}

bool startsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }
bool endsWith(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}
std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return o;
}

// A file directly inside META-INF whose name starts with 'prefix' and ends with 'suffix' ("ASiCManifest" and
// ".xml" take "ASiCManifest.xml", "ASiCManifest001.xml"...).
bool metaFile(std::string_view name, std::string_view prefix, std::string_view suffix) {
    if (!startsWith(name, kMetaInf)) return false;
    const std::string_view base = name.substr(kMetaInf.size());
    return base.find('/') == std::string_view::npos && base.size() >= prefix.size() + suffix.size() &&
           startsWith(base, prefix) && endsWith(base, suffix);
}
// A file directly inside META-INF whose name contains 'part' and ends with 'suffix'.
bool metaFileWith(std::string_view name, std::string_view part, std::string_view suffix) {
    if (!startsWith(name, kMetaInf)) return false;
    const std::string_view base = name.substr(kMetaInf.size());
    return base.find('/') == std::string_view::npos && endsWith(base, suffix) &&
           base.substr(0, base.size() - suffix.size()).find(part) != std::string_view::npos;
}

std::string mimeOfName(std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> kTypes[] = {
        {".pdf", "application/pdf"}, {".xml", "text/xml"},        {".txt", "text/plain"},
        {".htm", "text/html"},       {".html", "text/html"},      {".csv", "text/csv"},
        {".json", "application/json"}, {".png", "image/png"},     {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},     {".tif", "image/tiff"},      {".tiff", "image/tiff"},
        {".gif", "image/gif"},       {".zip", "application/zip"}, {".p7s", "application/pkcs7-signature"},
        {".odt", "application/vnd.oasis.opendocument.text"},
        {".ods", "application/vnd.oasis.opendocument.spreadsheet"},
        {".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
    };
    const std::string n = lower(name);
    for (const auto& [ext, type] : kTypes)
        if (endsWith(n, ext)) return std::string(type);
    return {};
}

std::optional<crypto::Hash::Algorithm> digestOfUri(std::string_view uri) {
    if (uri == "http://www.w3.org/2000/09/xmldsig#sha1") return crypto::Hash::Sha1;
    if (uri == "http://www.w3.org/2001/04/xmlenc#sha256" || uri == "http://www.w3.org/2001/04/xmldsig-more#sha256")
        return crypto::Hash::Sha256;
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#sha384") return crypto::Hash::Sha384;
    if (uri == "http://www.w3.org/2001/04/xmlenc#sha512" || uri == "http://www.w3.org/2001/04/xmldsig-more#sha512")
        return crypto::Hash::Sha512;
    return std::nullopt;
}

std::string hashName(std::string_view oid) {
    const auto a = cms::hashOf(oid);
    if (!a) return {};
    switch (*a) {
        case crypto::Hash::Sha1: return "SHA-1";
        case crypto::Hash::Sha256: return "SHA-256";
        case crypto::Hash::Sha384: return "SHA-384";
        case crypto::Hash::Sha512: return "SHA-512";
    }
    return {};
}

// Base64 with any white space; false on other characters or a bad end.
bool base64(std::string_view in, der::Bytes& out) {
    out.clear();
    uint32_t acc = 0;
    int bits = 0, pad = 0;
    for (const char ch : in) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+') v = 62;
        else if (ch == '/') v = 63;
        else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        else if (ch == '=') {
            ++pad;
            continue;
        } else return false;
        if (pad) return false;
        acc = (acc << 6) | uint32_t(v);
        if ((bits += 6) >= 8) out.push_back(uint8_t((acc >> (bits -= 8)) & 0xff));
    }
    return pad <= 2 && bits < 6;
}

// A URI reference with its %XX escapes decoded.
std::string unescape(std::string_view uri) {
    auto hex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::string o;
    for (size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size() && hex(uri[i + 1]) >= 0 && hex(uri[i + 2]) >= 0) {
            o += char(hex(uri[i + 1]) * 16 + hex(uri[i + 2]));
            i += 2;
        } else {
            o += uri[i];
        }
    }
    if (startsWith(o, "./")) o.erase(0, 2);
    return o;
}

// Namespaces in scope while walking an XML tree: each element's xmlns declarations over its parent's.
class Scope {
public:
    void push(const XmlNode& n) {
        marks_.push_back(decls_.size());
        for (const auto& [k, v] : n.attrs)
            if (k == "xmlns") decls_.emplace_back(std::string(), v);
            else if (startsWith(k, "xmlns:")) decls_.emplace_back(k.substr(6), v);
    }
    void pop() {
        decls_.resize(marks_.back());
        marks_.pop_back();
    }
    // The namespace of an element in scope (after push).
    std::string_view ns(const XmlNode& n) const {
        const size_t c = n.name.find(':');
        const std::string_view prefix = c == std::string::npos ? std::string_view() : std::string_view(n.name).substr(0, c);
        for (size_t i = decls_.size(); i-- > 0;)
            if (decls_[i].first == prefix) return decls_[i].second;
        return {};
    }
    bool is(const XmlNode& n, std::string_view space, std::string_view local) const {
        return n.local() == local && ns(n) == space;
    }

private:
    std::vector<std::pair<std::string, std::string>> decls_;
    std::vector<size_t> marks_;
};

XmlLimits xmlLimits() {
    XmlLimits l;
    l.maxDepth = 64;
    l.maxNodes = size_t(1) << 18;
    return l;
}

std::string subjectName(const x509::Certificate& c) {
    std::string cn = c.subject.get(x509::oid::kCommonName);
    return cn.empty() ? c.subject.toString() : cn;
}

// The container being read, with its entries by name, the data object of each entry, and the digests of entries
// already computed.
struct Work {
    Container& c;
    std::unordered_map<std::string_view, int> byName;
    std::vector<int> objectOf;  // per entry; -1 for entries that are not data objects
    std::map<std::pair<size_t, int>, der::Bytes> digests;
    size_t references = 0;

    explicit Work(Container& container) : c(container) {}
    int find(std::string_view name) const {
        const auto it = byName.find(name);
        return it == byName.end() ? -1 : it->second;
    }
    const der::Bytes& digestOf(size_t entry, crypto::Hash::Algorithm a) {
        der::Bytes& d = digests[{entry, int(a)}];
        if (d.empty()) d = cms::digest(a, reinterpret_cast<const uint8_t*>(c.data[entry].data()), c.data[entry].size());
        return d;
    }
    cms::ContentDigest digestFunction(size_t entry) {
        return [this, entry](crypto::Hash::Algorithm a) { return digestOf(entry, a); };
    }
};

// ---- manifests -------------------------------------------------------------------------------------------

enum class ManifestKind { Plain, Archive, EvidenceRecord };

void readManifest(Work& w, size_t entry, ManifestKind kind) {
    Container& c = w.c;
    Manifest m;
    m.name = c.archive.entries[entry].name;
    m.archive = kind == ManifestKind::Archive;
    m.evidenceRecord = kind == ManifestKind::EvidenceRecord;
    XmlNode root;
    std::string err;
    const std::string& text = c.data[entry];
    if (text.size() > kMaxMetaSize) {
        m.references = Verdict::Failed;
        m.problem = "too large to be read";
        c.manifests.push_back(std::move(m));
        return;
    }
    if (!parseXml(text, root, err, xmlLimits())) {
        m.references = Verdict::Failed;
        m.problem = "not well-formed XML: " + err;
        c.manifests.push_back(std::move(m));
        return;
    }
    Scope scope;
    scope.push(root);
    if (!scope.is(root, kManifestNs, "ASiCManifest")) {
        m.references = Verdict::Failed;
        m.problem = "not an ASiCManifest";
        c.manifests.push_back(std::move(m));
        return;
    }
    int sigRefs = 0;
    for (const XmlNode& k : root.kids) {
        scope.push(k);
        if (scope.is(k, kManifestNs, "SigReference")) {
            if (++sigRefs == 1) {
                if (const std::string* u = k.attr("URI")) m.sigReference = unescape(*u);
                if (const std::string* t = k.attr("MimeType")) m.sigMimeType = *t;
            }
        } else if (scope.is(k, kManifestNs, "DataObjectReference")) {
            if (m.refs.size() >= kMaxReferences || w.references >= kMaxAllReferences) {
                note(m.problem, "too many references: the rest are not read");
                scope.pop();
                break;
            }
            ++w.references;
            Reference r;
            if (const std::string* u = k.attr("URI")) r.uri = *u;
            r.name = unescape(r.uri);
            if (const std::string* t = k.attr("MimeType")) r.mimeType = *t;
            if (const std::string* f = k.attr("Rootfile")) r.rootfile = *f == "true" || *f == "1";
            bool haveMethod = false, haveValue = false;
            for (const XmlNode& d : k.kids) {
                scope.push(d);
                if (scope.is(d, kXmlDsigNs, "DigestMethod")) {
                    if (const std::string* a = d.attr("Algorithm")) r.digestMethod = *a;
                    haveMethod = true;
                } else if (scope.is(d, kXmlDsigNs, "DigestValue")) {
                    haveValue = base64(d.text, r.digest);
                    if (!haveValue) r.digest.clear();
                }
                scope.pop();
            }
            r.entry = w.find(r.name);
            if (r.entry >= 0) r.object = w.objectOf[size_t(r.entry)];
            if (r.uri.empty()) {
                r.check = Verdict::Failed;
                note(m.problem, "a reference has no URI");
            } else if (r.entry < 0) {
                r.check = Verdict::Failed;
                note(m.problem, "reference " + r.uri + ": no such file in the container");
            } else if (!haveMethod || !haveValue) {
                r.check = Verdict::Failed;
                note(m.problem, "reference " + r.uri + ": no digest method or value");
            } else if (const auto a = digestOfUri(r.digestMethod)) {
                r.check = w.digestOf(size_t(r.entry), *a) == r.digest ? Verdict::Passed : Verdict::Failed;
                if (r.check == Verdict::Failed) note(m.problem, "reference " + r.uri + ": digest does not match");
            } else {
                note(m.problem, "reference " + r.uri + ": digest method not supported");
            }
            m.refs.push_back(std::move(r));
        }
        scope.pop();
    }
    if (sigRefs != 1) note(m.problem, sigRefs ? "more than one SigReference" : "no SigReference");
    if (m.refs.empty()) note(m.problem, "no DataObjectReference");
    bool any = false, failed = sigRefs != 1, all = !m.refs.empty();
    for (const Reference& r : m.refs) {
        any = true;
        if (r.check == Verdict::Failed) failed = true;
        if (r.check != Verdict::Passed) all = false;
    }
    m.references = failed ? Verdict::Failed : any && all ? Verdict::Passed : Verdict::Unchecked;
    c.manifests.push_back(std::move(m));
}

// ---- signatures ------------------------------------------------------------------------------------------

// What a signature file signs: a manifest's bytes, or the single data object of ASiC-S.
struct Signed {
    int content = -1;  // the entry signed
    int manifest = -1;
    std::vector<int> covers;
};

Level levelOf(const cms::SignedData& sd, const cms::SignerInfo& si, bool archived) {
    if (!si.hasSignedAttrs ||
        (!si.signedAttr(cms::oid::kSigningCertificateV2) && !si.signedAttr(cms::oid::kSigningCertificate)))
        return Level::None;
    if (!si.unsignedAttr(cms::oid::kSignatureTimeStamp)) return Level::BaselineB;
    // validation data: revocation values in the SignedData or the revocation-values attribute
    if (sd.crls.empty() && !si.unsignedAttr("1.2.840.113549.1.9.16.2.24")) return Level::BaselineT;
    // an archive time-stamp: the archive-time-stamp-v3 attribute, or an archive manifest over the signature
    if (!archived && !si.unsignedAttr("0.4.0.1733.2.4")) return Level::BaselineLT;
    return Level::BaselineLTA;
}

void timestampOf(const cms::SignerInfo& si, Signature& g) {
    if (const cms::Attribute* ts = si.unsignedAttr(cms::oid::kSignatureTimeStamp); ts && !ts->values.empty()) {
        g.timestamped = true;
        const tsp::TokenCheck t =
            tsp::checkToken(ts->values[0].data(), ts->values[0].size(), si.signature.data(), si.signature.size());
        g.timestamp = t.overall();
        g.timestampTime = t.time;
        if (g.timestamp != Verdict::Passed)
            note(g.problem, "signature time-stamp: " + (t.problem.empty() ? std::string("not checked") : t.problem));
    }
}

// The archive-time-stamp-v3 tokens of signer 'k' of 'file' (ETSI EN 319 122-1 5.5.3): each imprint over its input,
// its hash index naming only items still there, and its own signature, what fails noted in 'problem'. False when a
// token does not cover the signature as it is (its index or imprint does not match).
bool archiveTimestampsV3(const std::string& file, size_t k, const cms::SignerInfo& si,
                            const cms::ContentDigest& digestOf, std::string& problem) {
    std::vector<const der::Bytes*> tokens;  // every instance of the attribute, each value
    for (const cms::Attribute& a : si.unsignedAttrs)
        if (a.oid == cms::oid::kArchiveTimestampV3)
            for (const der::Bytes& v : a.values) tokens.push_back(&v);
    const auto* p = reinterpret_cast<const uint8_t*>(file.data());
    bool covers = true;
    for (const der::Bytes* each : tokens) {
        const der::Bytes& token = *each;
        cms::SignedData tsd;
        const cms::Attribute* index = nullptr;
        if (cms::parseSignedData(token.data(), token.size(), tsd) && !tsd.signers.empty())
            index = tsd.signers[0].unsignedAttr(cms::oid::kAtsHashIndexV3);
        crypto::Hash::Algorithm indexAlg;
        cms::AtsHashes listed, present;
        if (!index || index->values.size() != 1 ||
            !cms::parseAtsHashIndexV3(index->values[0].data(), index->values[0].size(), indexAlg, listed) ||
            !cms::atsHashes(p, file.size(), k, indexAlg, present)) {
            note(problem, "archive time-stamp: no hash index that can be read");
            covers = false;
            continue;
        }
        auto within = [](const std::vector<der::Bytes>& part, const std::vector<der::Bytes>& whole) {
            for (const der::Bytes& h : part)
                if (std::find(whole.begin(), whole.end(), h) == whole.end()) return false;
            return true;
        };
        if (!within(listed.certificates, present.certificates) || !within(listed.crls, present.crls) ||
            !within(listed.unsignedAttrValues, present.unsignedAttrValues)) {
            note(problem, "archive time-stamp: an item it indexes is missing or changed");
            covers = false;
            continue;
        }
        const der::Bytes& indexValue = index->values[0];
        const tsp::TokenCheck t = tsp::checkToken(token.data(), token.size(), [&](crypto::Hash::Algorithm alg) {
            const der::Bytes d = digestOf(alg);
            return d.empty() ? d : cms::atsV3Imprint(p, file.size(), k, alg, d, indexValue);
        });
        if (t.overall() != Verdict::Passed)
            note(problem, "archive time-stamp: " + (t.problem.empty() ? std::string("not checked") : t.problem));
        if (t.imprint == Verdict::Failed) covers = false;
    }
    return covers;
}

void signerOf(const cms::SignedData& sd, const cms::SignerInfo& si, Signature& g) {
    const auto cert = sd.signerCertificate(si);
    if (cert) {
        g.certificates.push_back(cert->encoding);
        g.signer = subjectName(*cert);
    }
    for (const auto& x : sd.certificates)
        if (x != cert && g.certificates.size() < kMaxCertificates) g.certificates.push_back(x->encoding);
    g.hasSigningTime = si.signingTime(g.signingTime);
    g.digestAlgorithm = hashName(si.digestAlgorithm.oid);
}

// The counter-signatures of signer 'parent' (signature 'parentIndex'), each checked over the parent's value.
void readCounterSignatures(Container& c, const cms::SignedData& sd, const cms::SignerInfo& parent, int parentIndex,
                           const std::string& name, size_t& signers, int depth) {
    const cms::Attribute* a = parent.unsignedAttr(cms::oid::kCounterSignature);
    if (!a) return;
    for (const der::Bytes& v : a->values) {
        if (signers >= kMaxSigners) return;
        ++signers;
        Signature g;
        g.name = name;
        g.format = Format::Cades;
        g.counterSignatureOf = parentIndex;
        cms::SignerInfo si;
        if (!cms::parseSignerInfo(v.data(), v.size(), si)) {
            g.digest = g.value = Verdict::Failed;
            g.problem = "a counter-signature cannot be read";
            c.signatures.push_back(std::move(g));
            continue;
        }
        signerOf(sd, si, g);
        const cms::SignerCheck r = cms::checkCounterSigner(sd, si, parent);
        g.digest = r.digest;
        g.value = r.value;
        g.signingCertificate = r.signingCertificate;
        if (!r.problem.empty()) note(g.problem, r.problem);
        timestampOf(si, g);
        g.level = levelOf(sd, si, false);
        const int index = int(c.signatures.size());
        c.signatures.push_back(std::move(g));
        if (depth < kMaxCounterDepth) readCounterSignatures(c, sd, si, index, name, signers, depth + 1);
    }
}

void readCades(Work& w, size_t entry, const Signed& s, bool archived) {
    Container& c = w.c;
    const std::string& file = c.data[entry];
    const auto* p = reinterpret_cast<const uint8_t*>(file.data());
    cms::SignedData sd;
    Signature base;
    base.name = c.archive.entries[entry].name;
    base.format = Format::Cades;
    base.manifest = s.manifest;
    base.covers = s.covers;
    if (s.manifest >= 0) base.references = c.manifests[size_t(s.manifest)].references;
    if (file.size() > kMaxMetaSize || !cms::parseSignedData(p, file.size(), sd) || sd.signers.empty()) {
        base.digest = base.value = Verdict::Failed;
        base.problem = file.size() > kMaxMetaSize ? "too large to be read" : "not a CMS signature";
        c.signatures.push_back(std::move(base));
        return;
    }
    size_t signers = 0;
    for (size_t k = 0; k < sd.signers.size() && signers < kMaxSigners; ++k) {
        ++signers;
        const cms::SignerInfo& si = sd.signers[k];
        Signature g = base;
        signerOf(sd, si, g);
        if (s.content >= 0) {
            const cms::SignerCheck r = cms::checkSigner(sd, si, w.digestFunction(size_t(s.content)));
            g.digest = r.digest;
            g.value = r.value;
            g.signingCertificate = r.signingCertificate;
            if (!r.problem.empty()) note(g.problem, r.problem);
        } else {
            note(g.problem, c.kind == Kind::Extended ? "not referenced by any manifest" : "no data object to check against");
        }
        timestampOf(si, g);
        if (g.references == Verdict::Failed) note(g.problem, "the manifest's references do not all match");
        g.level = levelOf(sd, si, archived);
        // an archive-time-stamp-v3 that does not cover the signature as it is does not make it B-LTA
        if (si.unsignedAttr(cms::oid::kArchiveTimestampV3) && s.content >= 0 &&
            !archiveTimestampsV3(file, k, si, w.digestFunction(size_t(s.content)), g.problem) && !archived &&
            g.level == Level::BaselineLTA)
            g.level = Level::BaselineLT;
        const int index = int(c.signatures.size());
        c.signatures.push_back(std::move(g));
        readCounterSignatures(c, sd, si, index, base.name, signers, 1);
    }
}

void readTimestamp(Work& w, size_t entry, const Signed& s) {
    Container& c = w.c;
    const std::string& file = c.data[entry];
    Signature g;
    g.name = c.archive.entries[entry].name;
    g.format = Format::Timestamp;
    g.manifest = s.manifest;
    g.covers = s.covers;
    if (s.manifest >= 0) g.references = c.manifests[size_t(s.manifest)].references;
    cms::SignedData sd;
    tsp::TstInfo info;
    const auto* p = reinterpret_cast<const uint8_t*>(file.data());
    if (file.size() > kMaxMetaSize || !tsp::parseToken(p, file.size(), sd, info) || sd.signers.empty()) {
        g.digest = g.value = Verdict::Failed;
        g.problem = file.size() > kMaxMetaSize ? "too large to be read" : "not a time-stamp token";
        c.signatures.push_back(std::move(g));
        return;
    }
    const auto cert = sd.signerCertificate(sd.signers[0]);
    if (cert) {
        g.certificates.push_back(cert->encoding);
        g.signer = subjectName(*cert);
    }
    for (const auto& x : sd.certificates)
        if (x != cert && g.certificates.size() < kMaxCertificates) g.certificates.push_back(x->encoding);
    g.hasSigningTime = true;
    g.signingTime = info.genTime;
    if (const auto a = cms::hashOf(info.hashOid)) g.digestAlgorithm = hashName(cms::hashOid(*a));
    if (s.content >= 0) {
        const tsp::TokenCheck t = tsp::checkToken(p, file.size(), w.digestFunction(size_t(s.content)));
        g.digest = t.imprint;
        g.value = t.signer.digest == Verdict::Failed ? Verdict::Failed : t.signer.value;
        g.signingCertificate = t.signer.signingCertificate;
        if (!t.problem.empty()) note(g.problem, t.problem);
    } else {
        note(g.problem, c.kind == Kind::Extended ? "not referenced by any manifest" : "no data object to check against");
    }
    if (g.references == Verdict::Failed) note(g.problem, "the manifest's references do not all match");
    c.signatures.push_back(std::move(g));
}

struct XmlSignature {
    std::vector<std::string> uris;  // the entries its references name
    std::string certificate;        // the first X509Certificate, base64
};

void xmlSignatureParts(const XmlNode& n, Scope& scope, XmlSignature& out, int depth) {
    if (depth > 64) return;
    scope.push(n);
    if (scope.is(n, kXmlDsigNs, "Reference")) {
        if (const std::string* u = n.attr("URI"); u && !u->empty() && (*u)[0] != '#' && out.uris.size() < kMaxReferences)
            out.uris.push_back(unescape(*u));
    } else if (scope.is(n, kXmlDsigNs, "X509Certificate") && out.certificate.empty()) {
        out.certificate = n.text;
    }
    for (const XmlNode& k : n.kids) xmlSignatureParts(k, scope, out, depth + 1);
    scope.pop();
}

void collectXmlSignatures(const XmlNode& n, Scope& scope, std::vector<XmlSignature>& out, int depth) {
    if (out.size() >= kMaxXmlSignatures || depth > 64) return;
    scope.push(n);
    if (scope.is(n, kXmlDsigNs, "Signature")) {
        out.emplace_back();
        for (const XmlNode& k : n.kids) xmlSignatureParts(k, scope, out.back(), depth + 1);
    } else {
        for (const XmlNode& k : n.kids) collectXmlSignatures(k, scope, out, depth + 1);
    }
    scope.pop();
}

void readXades(Work& w, size_t entry) {
    Container& c = w.c;
    Signature base;
    base.name = c.archive.entries[entry].name;
    base.format = Format::Xades;
    base.problem = "XAdES signatures are not validated";
    XmlNode root;
    std::string err;
    if (c.data[entry].size() > kMaxMetaSize || !parseXml(c.data[entry], root, err, xmlLimits())) {
        note(base.problem, c.data[entry].size() > kMaxMetaSize ? "too large to be read" : "not well-formed XML: " + err);
        c.signatures.push_back(std::move(base));
        return;
    }
    Scope scope;
    std::vector<XmlSignature> sigs;
    collectXmlSignatures(root, scope, sigs, 0);
    if (sigs.empty()) {
        note(base.problem, "no XML signature in it");
        c.signatures.push_back(std::move(base));
        return;
    }
    for (const XmlSignature& sig : sigs) {
        Signature g = base;
        for (const std::string& u : sig.uris) {
            const int e = w.find(u);
            const int o = e >= 0 ? w.objectOf[size_t(e)] : -1;
            if (o >= 0 && std::find(g.covers.begin(), g.covers.end(), o) == g.covers.end()) g.covers.push_back(o);
        }
        der::Bytes der;
        if (!sig.certificate.empty() && base64(sig.certificate, der))
            if (const auto cert = x509::parseCertificate(der.data(), der.size())) {
                g.signer = subjectName(*cert);
                g.certificates.push_back(std::move(der));
            }
        c.signatures.push_back(std::move(g));
    }
}

void readEvidenceRecord(Work& w, size_t entry, const Signed& s) {
    Container& c = w.c;
    Signature g;
    g.name = c.archive.entries[entry].name;
    g.format = Format::EvidenceRecord;
    g.manifest = s.manifest;
    g.covers = s.covers;
    if (s.manifest >= 0) g.references = c.manifests[size_t(s.manifest)].references;
    g.problem = "evidence records are not validated";
    if (g.references == Verdict::Failed) note(g.problem, "the manifest's references do not all match");
    c.signatures.push_back(std::move(g));
}

void repair(std::string& s) {
    if (!zip::validUtf8(s)) s = zip::repairUtf8(s);
}

// Every string of the container made valid UTF-8 (entry names already are).
void repairStrings(Container& c) {
    repair(c.mimeType);
    repair(c.problem);
    for (DataObject& o : c.objects) repair(o.mimeType);
    for (Manifest& m : c.manifests) {
        repair(m.sigReference);
        repair(m.sigMimeType);
        repair(m.problem);
        for (Reference& r : m.refs) {
            repair(r.uri);
            repair(r.name);
            repair(r.mimeType);
            repair(r.digestMethod);
        }
    }
    for (Signature& g : c.signatures) {
        repair(g.signer);
        repair(g.problem);
    }
}

bool readContainer(const uint8_t* data, size_t size, std::string_view nameHint, Container& out, std::string& error,
                   const zip::Limits& limits) {
    out = Container();
    Container& c = out;
    if (!zip::read(data, size, c.archive, error, limits)) return false;
    const auto& entries = c.archive.entries;
    c.data.resize(entries.size());
    for (size_t i = 0; i < entries.size(); ++i)
        if (!entries[i].directory() && !zip::extract(data, size, entries[i], c.data[i], error)) {
            error = entries[i].name + ": " + error;
            return false;
        }

    // the mimetype entry: first, stored, without an extra field
    const int mt = c.archive.find("mimetype");
    if (mt >= 0) {
        std::string_view t = c.data[size_t(mt)];
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.remove_suffix(1);
        c.mimeType = std::string(t.substr(0, 256));
        if (t.size() != c.data[size_t(mt)].size()) note(c.problem, "the mimetype entry ends with white space");
        bool first = true;
        for (const zip::Entry& e : entries)
            if (e.headerOffset < entries[size_t(mt)].headerOffset) first = false;
        if (!first || mt != 0) note(c.problem, "the mimetype entry is not the first");
        if (entries[size_t(mt)].method != 0) note(c.problem, "the mimetype entry is compressed");
        if (entries[size_t(mt)].localExtraLength) note(c.problem, "the mimetype entry has an extra field");
    }

    // data objects and the files of META-INF
    Work w(c);
    w.objectOf.assign(entries.size(), -1);
    for (size_t i = 0; i < entries.size(); ++i) w.byName.emplace(entries[i].name, int(i));
    std::vector<size_t> manifests, archiveManifests, evidenceManifests, cades, tokens, xades, records;
    for (size_t i = 0; i < entries.size(); ++i) {
        const std::string& n = entries[i].name;
        if (entries[i].directory() || int(i) == mt) continue;
        if (startsWith(n, kMetaInf)) {
            if (metaFile(n, "ASiCArchiveManifest", ".xml")) archiveManifests.push_back(i);
            else if (metaFile(n, "ASiCEvidenceRecordManifest", ".xml")) evidenceManifests.push_back(i);
            else if (metaFile(n, "ASiCManifest", ".xml")) manifests.push_back(i);
            else if (metaFileWith(n, "evidencerecord", ".ers") || metaFileWith(n, "evidencerecord", ".xml"))
                records.push_back(i);
            else if (metaFileWith(n, "signatures", ".xml")) xades.push_back(i);
            else if (metaFileWith(n, "signature", ".p7s")) cades.push_back(i);
            else if (metaFileWith(n, "timestamp", ".tst")) tokens.push_back(i);
            continue;
        }
        DataObject o;
        o.name = n;
        o.entry = i;
        o.mimeType = mimeOfName(n);
        w.objectOf[i] = int(c.objects.size());
        c.objects.push_back(std::move(o));
    }

    // ASiC-S or ASiC-E: the mimetype, else what META-INF holds, else the file name's extension
    const bool anySignature = !cades.empty() || !tokens.empty() || !xades.empty() || !records.empty();
    const bool anyAsic = anySignature || !manifests.empty() || !archiveManifests.empty() || !evidenceManifests.empty();
    const std::string ext = lower(nameHint.substr(std::min(nameHint.size(), nameHint.rfind('.'))));
    const bool simpleName = ext == ".asics" || ext == ".scs", extendedName = ext == ".asice" || ext == ".sce";
    const bool bdoc = startsWith(c.mimeType, kMimeBdocPrefix) || (mt < 0 && ext == ".bdoc");
    if (mt >= 0 && c.mimeType != kMimeAsicS && c.mimeType != kMimeAsicE) {
        // documents of other formats that are ZIP files with a mimetype entry
        const bool otherFormat = startsWith(c.mimeType, "application/vnd.oasis.opendocument.") ||
                                 startsWith(c.mimeType, "application/epub+zip");
        if (bdoc) {
            note(c.problem, "a legacy BDOC container");
        } else if (!otherFormat && (anyAsic || simpleName || extendedName)) {
            note(c.problem, "the mimetype entry is " + c.mimeType.substr(0, 80) + ", not an ASiC type");
        } else {
            error = "not an ASiC container: mimetype is " + c.mimeType.substr(0, 80);
            return false;
        }
    }
    if (c.mimeType == kMimeAsicS) {
        c.kind = Kind::Simple;
    } else if (c.mimeType == kMimeAsicE || bdoc || !manifests.empty()) {
        c.kind = Kind::Extended;
    } else if (w.find("META-INF/signature.p7s") >= 0 || w.find("META-INF/timestamp.tst") >= 0 ||
               w.find("META-INF/signatures.xml") >= 0 || w.find("META-INF/evidencerecord.ers") >= 0 ||
               w.find("META-INF/evidencerecord.xml") >= 0) {
        c.kind = (c.objects.size() == 1 && !extendedName) || simpleName ? Kind::Simple : Kind::Extended;
    } else if (simpleName) {
        c.kind = Kind::Simple;
    } else if (extendedName || anyAsic) {
        c.kind = Kind::Extended;
    } else {
        error = "not an ASiC container: no mimetype entry and no signatures";
        return false;
    }
    if (c.kind == Kind::Simple && c.objects.size() != 1)
        note(c.problem, "an ASiC-S container holds " + std::to_string(c.objects.size()) + " data objects");
    if (c.kind == Kind::Simple && !manifests.empty()) note(c.problem, "an ASiC-S container holds an ASiCManifest");

    // manifests, archive manifests after the others
    for (size_t m : manifests) readManifest(w, m, ManifestKind::Plain);
    for (size_t m : evidenceManifests) readManifest(w, m, ManifestKind::EvidenceRecord);
    for (size_t m : archiveManifests) readManifest(w, m, ManifestKind::Archive);
    for (const Manifest& m : c.manifests)
        for (const Reference& r : m.refs)
            if (r.object >= 0 && !r.mimeType.empty()) c.objects[size_t(r.object)].mimeType = r.mimeType;
    // signature files a manifest names under another name than usual: by their extension
    for (const Manifest& m : c.manifests) {
        const int e = w.find(m.sigReference);
        if (e < 0 || !startsWith(m.sigReference, kMetaInf)) continue;
        const size_t i = size_t(e);
        if (std::find(cades.begin(), cades.end(), i) != cades.end() ||
            std::find(tokens.begin(), tokens.end(), i) != tokens.end() ||
            std::find(records.begin(), records.end(), i) != records.end())
            continue;
        const std::string n = lower(m.sigReference);
        if (endsWith(n, ".p7s") || endsWith(n, ".p7m")) cades.push_back(i);
        else if (endsWith(n, ".tst") || endsWith(n, ".tsr")) tokens.push_back(i);
        else if (endsWith(n, ".ers") || (m.evidenceRecord && endsWith(n, ".xml"))) records.push_back(i);
    }

    // what each signature file signs
    auto signedBy = [&](size_t entry) {
        Signed s;
        const std::string& n = entries[entry].name;
        for (size_t m = 0; m < c.manifests.size(); ++m)
            if (c.manifests[m].sigReference == n) {
                s.content = w.find(c.manifests[m].name);
                s.manifest = int(m);
                for (const Reference& r : c.manifests[m].refs)
                    if (r.object >= 0 && std::find(s.covers.begin(), s.covers.end(), r.object) == s.covers.end())
                        s.covers.push_back(r.object);
                return s;
            }
        if (c.kind == Kind::Simple && c.objects.size() == 1) {
            s.content = int(c.objects[0].entry);
            s.covers.push_back(0);
        }
        return s;
    };
    // signature files an archive manifest covers
    auto archived = [&](size_t entry) {
        for (const Manifest& m : c.manifests)
            if (m.archive && w.find(m.sigReference) >= 0)
                for (const Reference& r : m.refs)
                    if (r.entry == int(entry)) return true;
        return false;
    };
    if (cades.size() + tokens.size() + xades.size() + records.size() > kMaxSignatureFiles)
        note(c.problem, "too many signature files: the rest are not read");
    size_t files = 0;
    for (size_t e : cades)
        if (files++ < kMaxSignatureFiles) readCades(w, e, signedBy(e), archived(e));
    for (size_t e : tokens)
        if (files++ < kMaxSignatureFiles) readTimestamp(w, e, signedBy(e));
    for (size_t e : xades)
        if (files++ < kMaxSignatureFiles) readXades(w, e);
    for (size_t e : records)
        if (files++ < kMaxSignatureFiles) readEvidenceRecord(w, e, signedBy(e));

    for (size_t g = 0; g < c.signatures.size(); ++g) {
        const int m = c.signatures[g].manifest;
        if (m >= 0 && c.manifests[size_t(m)].signature < 0) c.manifests[size_t(m)].signature = int(g);
    }
    for (const Manifest& mf : c.manifests)
        if (mf.signature < 0) note(c.problem, mf.name + ": the signature it names is missing");
    for (const Signature& g : c.signatures)
        for (int o : g.covers) ++c.objects[size_t(o)].signatures;
    for (const DataObject& o : c.objects)
        if (!o.signatures) note(c.problem, o.name + ": not covered by any signature");
    if (c.signatures.empty()) note(c.problem, "no signatures");

    // the main object: the single object of ASiC-S, else a root file, else the first PDF, else the only object
    if (c.objects.size() == 1) c.mainObject = 0;
    if (c.kind == Kind::Extended) {
        for (const Manifest& m : c.manifests)
            for (const Reference& r : m.refs)
                if (r.rootfile && r.object >= 0 && c.mainObject < 0) c.mainObject = r.object;
        for (size_t i = 0; i < c.objects.size() && c.mainObject < 0; ++i)
            if (c.objects[i].mimeType == "application/pdf") c.mainObject = int(i);
    }
    return true;
}

}  // namespace

bool read(const uint8_t* data, size_t size, std::string_view nameHint, Container& out, std::string& error,
          const zip::Limits& limits) {
    const bool ok = readContainer(data, size, nameHint, out, error, limits);
    if (ok) repairStrings(out);
    else repair(error);
    return ok;
}

}  // namespace leyenda::asic
