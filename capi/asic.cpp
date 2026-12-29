// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Signature containers (lp_asic_*).
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <new>
#include <string>

#include "internal.h"
#include "sign/asic.h"
#include "sign/x509.h"

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg);  // sets lp_error_message
}
using leyenda::capi::fail;
using namespace leyenda;

struct lp_asic {
    std::string bytes;  // the ZIP file
    asic::Container c;
};

// A signature or archive time-stamp being added to a container.
struct lp_asic_sign_session {
    enum Mode : uint8_t { Signature, Archive, ArchiveV3 };
    Mode mode = Signature;  // Archive: a new archive manifest; ArchiveV3: an archive-time-stamp-v3 attribute (ASiC-S)
    crypto::Hash::Algorithm digest = crypto::Hash::Sha256;
    cms::KeyType key = cms::KeyType::Rsa;
    uint64_t containerSize = 0;  // the container prepared: its size and SHA-256
    der::Bytes containerDigest;
    std::string manifestName;    // "" for ASiC-S
    std::string manifest;
    std::string signatureName;
    der::Bytes messageDigest;    // of the manifest, or of the ASiC-S data object
    der::Bytes signedAttrs;      // none for an archive time-stamp
    der::Bytes certificate;
    std::vector<der::Bytes> chain;
    der::Bytes signature;        // the CMS or the token, once set
    std::string tsaPolicy;
    der::Bytes nonce;
    int64_t entryTime = 0;       // the date of the entries added
    asic::Rename renamed;        // an archive manifest moved aside
    der::Bytes hashIndex;        // ArchiveV3: the ats-hash-index-v3 value
    bool timestampOnly() const { return mode != Signature; }
};

namespace {

template <class T>
bool sized(const T* p) {
    return p && p->size >= sizeof(T);
}

lp_check checkOf(asic::Verdict v) {
    return v == asic::Verdict::Passed ? LP_CHECK_PASSED : v == asic::Verdict::Failed ? LP_CHECK_FAILED : LP_CHECK_NOT_DONE;
}

template <class T>
void clear(T* p) {
    std::memset(p, 0, sizeof *p);
    p->size = sizeof *p;
}

}  // namespace

lp_status lp_asic_open_memory(lp_context* ctx, const void* data, size_t size, const char* name_hint, lp_asic** out) {
    if (!ctx || !out || (!data && size)) return fail(LP_ERR_ARGUMENT, "null argument");
    try {
        auto a = std::make_unique<lp_asic>();
        std::string error;
        if (!asic::read(static_cast<const uint8_t*>(data), size, name_hint ? name_hint : "", a->c, error))
            return fail(LP_ERR_FORMAT, error.c_str());
        if (size) a->bytes.assign(static_cast<const char*>(data), size);
        *out = a.release();
        return LP_OK;
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    } catch (...) {
        return fail(LP_ERR_FORMAT, "internal error");
    }
}

void lp_asic_close(lp_asic* a) { delete a; }

void lp_asic_info_init(lp_asic_info* info) {
    if (!info) return;
    clear(info);
    info->main_object = -1;
}

lp_status lp_asic_get_info(const lp_asic* a, lp_asic_info* out) {
    if (!a || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or info size too small");
    const asic::Container& c = a->c;
    out->kind = c.kind == asic::Kind::Simple ? LP_ASIC_S : LP_ASIC_E;
    out->mime_type = c.mimeType.c_str();
    out->object_count = int(c.objects.size());
    out->signature_count = int(c.signatures.size());
    out->manifest_count = int(c.manifests.size());
    out->main_object = c.mainObject;
    out->problems = c.problem.c_str();
    return LP_OK;
}

int lp_asic_object_count(const lp_asic* a) { return a ? int(a->c.objects.size()) : 0; }

int lp_asic_signature_count(const lp_asic* a) { return a ? int(a->c.signatures.size()) : 0; }

int lp_asic_manifest_count(const lp_asic* a) { return a ? int(a->c.manifests.size()) : 0; }

int lp_asic_main_object(const lp_asic* a) { return a ? a->c.mainObject : -1; }

void lp_asic_object_init(lp_asic_object* o) {
    if (o) clear(o);
}

lp_status lp_asic_object_get(const lp_asic* a, int i, lp_asic_object* out) {
    if (!a || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or object size too small");
    if (i < 0 || size_t(i) >= a->c.objects.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const asic::DataObject& o = a->c.objects[size_t(i)];
    out->name = o.name.c_str();
    out->length = a->c.data[o.entry].size();
    out->mime_type = o.mimeType.c_str();
    out->signature_count = o.signatures;
    return LP_OK;
}

int64_t lp_asic_object_data(const lp_asic* a, int i, void* buf, size_t cap) {
    if (!a || i < 0 || size_t(i) >= a->c.objects.size()) return -1;
    const std::string& d = a->c.data[a->c.objects[size_t(i)].entry];
    if (buf && cap) std::memcpy(buf, d.data(), std::min(cap, d.size()));
    return int64_t(d.size());
}

void lp_asic_signature_init(lp_asic_signature* s) {
    if (!s) return;
    clear(s);
    s->manifest = -1;
    s->counter_signature_of = -1;
}

lp_status lp_asic_signature_get(const lp_asic* a, int i, lp_asic_signature* out) {
    if (!a || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or signature size too small");
    if (i < 0 || size_t(i) >= a->c.signatures.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const asic::Signature& s = a->c.signatures[size_t(i)];
    out->name = s.name.c_str();
    out->format = s.format == asic::Format::Cades       ? LP_ASIC_CADES
                  : s.format == asic::Format::Timestamp ? LP_ASIC_TIMESTAMP
                  : s.format == asic::Format::Xades     ? LP_ASIC_XADES
                                                        : LP_ASIC_EVIDENCE_RECORD;
    out->manifest = s.manifest;
    out->cover_count = int(s.covers.size());
    out->certificate_count = int(s.certificates.size());
    out->signer = s.signer.c_str();
    out->has_signing_time = s.hasSigningTime;
    out->signing_time = s.hasSigningTime ? s.signingTime : 0;
    out->digest_algorithm = s.digestAlgorithm.c_str();
    out->level = lp_asic_level(s.level);
    out->timestamped = s.timestamped;
    out->timestamp_time = s.timestampTime;
    out->timestamp = checkOf(s.timestamp);
    out->digest = checkOf(s.digest);
    out->value = checkOf(s.value);
    out->signing_certificate = checkOf(s.signingCertificate);
    out->references = checkOf(s.references);
    out->problems = s.problem.c_str();
    out->counter_signature_of = s.counterSignatureOf;
    return LP_OK;
}

int64_t lp_asic_signature_certificate(const lp_asic* a, int i, int k, void* buf, size_t cap) {
    if (!a || i < 0 || size_t(i) >= a->c.signatures.size()) return -1;
    const auto& certs = a->c.signatures[size_t(i)].certificates;
    if (k < 0 || size_t(k) >= certs.size()) return -1;
    const der::Bytes& e = certs[size_t(k)];
    if (buf && cap) std::memcpy(buf, e.data(), std::min(cap, e.size()));
    return int64_t(e.size());
}

int lp_asic_signature_covers(const lp_asic* a, int i, int k) {
    if (!a || i < 0 || size_t(i) >= a->c.signatures.size()) return -1;
    const auto& covers = a->c.signatures[size_t(i)].covers;
    return k < 0 || size_t(k) >= covers.size() ? -1 : covers[size_t(k)];
}

void lp_asic_manifest_init(lp_asic_manifest* m) {
    if (!m) return;
    clear(m);
    m->signature = -1;
}

lp_status lp_asic_manifest_get(const lp_asic* a, int i, lp_asic_manifest* out) {
    if (!a || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or manifest size too small");
    if (i < 0 || size_t(i) >= a->c.manifests.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const asic::Manifest& m = a->c.manifests[size_t(i)];
    out->name = m.name.c_str();
    out->is_archive = m.archive;
    out->signature_name = m.sigReference.c_str();
    out->signature = m.signature;
    out->reference_count = int(m.refs.size());
    out->references = checkOf(m.references);
    out->problems = m.problem.c_str();
    out->is_evidence_record = m.evidenceRecord;
    return LP_OK;
}

void lp_asic_reference_init(lp_asic_reference* r) {
    if (!r) return;
    clear(r);
    r->object = -1;
}

lp_status lp_asic_manifest_reference(const lp_asic* a, int i, int k, lp_asic_reference* out) {
    if (!a || !sized(out)) return fail(LP_ERR_ARGUMENT, "null argument or reference size too small");
    if (i < 0 || size_t(i) >= a->c.manifests.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const auto& refs = a->c.manifests[size_t(i)].refs;
    if (k < 0 || size_t(k) >= refs.size()) return fail(LP_ERR_ARGUMENT, "index out of range");
    const asic::Reference& r = refs[size_t(k)];
    out->uri = r.uri.c_str();
    out->mime_type = r.mimeType.c_str();
    out->object = r.object;
    out->found = r.entry >= 0;
    out->rootfile = r.rootfile;
    out->digest = checkOf(r.check);
    return LP_OK;
}

// ---- writing ---------------------------------------------------------------------------------------------

namespace {

constexpr char kAsicSessionMagic[8] = {'L', 'P', 'A', 'S', 'I', 'C', 2, '\n'};
constexpr size_t kMaxSessionPart = size_t(64) << 20;

der::Bytes sha256Of(const std::string& b) {
    return cms::digest(crypto::Hash::Sha256, reinterpret_cast<const uint8_t*>(b.data()), b.size());
}

der::Bytes digestOf(crypto::Hash::Algorithm a, const der::Bytes& b) { return cms::digest(a, b.data(), b.size()); }

// A container opened from bytes written here.
lp_status opened(std::string bytes, lp_asic** out) {
    auto a = std::make_unique<lp_asic>();
    std::string error;
    if (!asic::read(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), "", a->c, error))
        return fail(LP_ERR_FORMAT, error.c_str());
    a->bytes = std::move(bytes);
    *out = a.release();
    return LP_OK;
}

bool validText(const char* v, size_t max) {
    return !v || (std::strlen(v) <= max && zip::validUtf8(v));
}

void putU64(std::string& o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o += char(v >> (8 * i) & 0xff);
}

template <class T>
void putBlob(std::string& o, const T& b) {
    putU64(o, b.size());
    o.append(reinterpret_cast<const char*>(b.data()), b.size());
}

struct Reader {
    const uint8_t* p;
    const uint8_t* e;
    bool ok = true;
    uint64_t u64() {
        if (e - p < 8) {
            ok = false;
            return 0;
        }
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
        p += 8;
        return v;
    }
    template <class T>
    void blob(T& out) {
        const uint64_t n = u64();
        if (!ok || n > uint64_t(e - p) || n > kMaxSessionPart) {
            ok = false;
            return;
        }
        using V = typename T::value_type;
        out.assign(reinterpret_cast<const V*>(p), reinterpret_cast<const V*>(p + n));
        p += n;
    }
};

std::string serialise(const lp_asic_sign_session& s) {
    std::string o(kAsicSessionMagic, sizeof kAsicSessionMagic);
    o += char(s.mode);
    o += char(s.digest);
    o += char(s.key);
    putU64(o, s.containerSize);
    putBlob(o, s.containerDigest);
    putBlob(o, s.manifestName);
    putBlob(o, s.manifest);
    putBlob(o, s.signatureName);
    putBlob(o, s.messageDigest);
    putBlob(o, s.signedAttrs);
    putBlob(o, s.certificate);
    putU64(o, s.chain.size());
    for (const der::Bytes& c : s.chain) putBlob(o, c);
    putBlob(o, s.signature);
    putBlob(o, s.tsaPolicy);
    putBlob(o, s.nonce);
    putU64(o, uint64_t(s.entryTime));
    putBlob(o, s.renamed.from);
    putBlob(o, s.renamed.to);
    putBlob(o, s.hashIndex);
    return o;
}

bool metaName(const std::string& n) {
    return n.size() > 9 && n.compare(0, 9, "META-INF/") == 0 && zip::safeName(n) && n.back() != '/';
}

// A session prepare could have made.
bool consistent(const lp_asic_sign_session& s) {
    if (s.containerDigest.size() != 32 || s.messageDigest.size() != crypto::Hash::size(s.digest) ||
        !metaName(s.signatureName) || s.nonce.size() > 32 || s.tsaPolicy.size() > 256 || s.chain.size() > 64)
        return false;
    if (s.manifestName.empty() != s.manifest.empty() || (!s.manifestName.empty() && !metaName(s.manifestName)))
        return false;
    if (s.entryTime < 0 || s.renamed.from.empty() != s.renamed.to.empty() ||
        (!s.renamed.from.empty() && (s.mode != lp_asic_sign_session::Archive || !metaName(s.renamed.from) ||
                                     !metaName(s.renamed.to))))
        return false;
    if (s.mode == lp_asic_sign_session::ArchiveV3)
        return s.manifest.empty() && !s.hashIndex.empty() && s.hashIndex.size() < kMaxSessionPart &&
               s.signedAttrs.empty() && s.certificate.empty();
    if (!s.hashIndex.empty()) return false;
    if (!s.manifest.empty() &&
        digestOf(s.digest, der::Bytes(s.manifest.begin(), s.manifest.end())) != s.messageDigest)
        return false;
    if (s.mode == lp_asic_sign_session::Archive)
        return !s.manifest.empty() && s.signedAttrs.empty() && s.certificate.empty();
    return !s.signedAttrs.empty() && x509::parseCertificate(s.certificate.data(), s.certificate.size());
}

// The time-stamp request of a session: over the signature value, or for an archive time-stamp over its manifest.
bool timestampRequest(const lp_asic_sign_session& s, tsp::Request& r) {
    r.hashAlgorithm = s.digest;
    r.policy = s.tsaPolicy;
    r.nonce = s.nonce;
    r.certReq = true;
    if (s.timestampOnly()) {
        r.imprint = s.messageDigest;
        return true;
    }
    cms::SignedData sd;
    if (s.signature.empty() || !cms::parseSignedData(s.signature.data(), s.signature.size(), sd) || sd.signers.empty())
        return false;
    r.imprint = digestOf(s.digest, sd.signers[0].signature);
    return true;
}

std::string_view commitmentOid(int c) {
    switch (c) {
        case LP_COMMITMENT_ORIGIN: return "1.2.840.113549.1.9.16.6.1";
        case LP_COMMITMENT_RECEIPT: return "1.2.840.113549.1.9.16.6.2";
        case LP_COMMITMENT_DELIVERY: return "1.2.840.113549.1.9.16.6.3";
        case LP_COMMITMENT_SENDER: return "1.2.840.113549.1.9.16.6.4";
        case LP_COMMITMENT_APPROVAL: return "1.2.840.113549.1.9.16.6.5";
        case LP_COMMITMENT_CREATION: return "1.2.840.113549.1.9.16.6.6";
        default: return {};
    }
}

lp_status guarded(const std::function<lp_status()>& f) {
    try {
        return f();
    } catch (const std::bad_alloc&) {
        return fail(LP_ERR_MEMORY, "out of memory");
    } catch (...) {
        return fail(LP_ERR_FORMAT, "internal error");
    }
}

}  // namespace

int64_t lp_asic_data(const lp_asic* a, void* buf, size_t cap) {
    if (!a) return -1;
    if (buf && cap) std::memcpy(buf, a->bytes.data(), std::min(cap, a->bytes.size()));
    return int64_t(a->bytes.size());
}

void lp_asic_file_init(lp_asic_file* f) {
    if (f) clear(f);
}

lp_status lp_asic_create(lp_context* ctx, lp_asic_kind kind, const lp_asic_file* files, int count, int64_t time,
                         lp_asic** out) {
    if (out) *out = nullptr;
    if (!ctx || !out || !files || count <= 0 || count > 4096) return fail(LP_ERR_ARGUMENT, "null argument or no files");
    if (kind != LP_ASIC_S && kind != LP_ASIC_E) return fail(LP_ERR_ARGUMENT, "unknown container kind");
    if (time < 0) return fail(LP_ERR_ARGUMENT, "time before 1970");
    for (int i = 0; i < count; ++i)
        if (!sized(&files[i]) || !files[i].name || (!files[i].data && files[i].length))
            return fail(LP_ERR_ARGUMENT, "a file is uninitialised or has no name");
    return guarded([&] {
        std::vector<asic::NewObject> objects;
        for (int i = 0; i < count; ++i)
            objects.push_back({files[i].name, std::string(static_cast<const char*>(files[i].data), files[i].length)});
        std::string error;
        const asic::Kind k = kind == LP_ASIC_S ? asic::Kind::Simple : asic::Kind::Extended;
        std::string bytes = asic::create(k, objects, time, error);
        if (bytes.empty()) return fail(LP_ERR_ARGUMENT, error.c_str());
        return opened(std::move(bytes), out);
    });
}

void lp_asic_sign_options_init(lp_asic_sign_options* o) {
    if (!o) return;
    clear(o);
    o->digest = LP_SIGN_SHA256;
    o->key_type = LP_SIGN_RSA;
}

lp_status lp_asic_sign_prepare(const lp_asic* a, const lp_asic_sign_options* o, lp_asic_sign_session** out) {
    if (out) *out = nullptr;
    if (!a || !sized(o) || !out) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    crypto::Hash::Algorithm alg;
    cms::KeyType key;
    if (!capi::signDigestOf(o->digest, alg) || !capi::signKeyOf(o->key_type, key))
        return fail(LP_ERR_ARGUMENT, "unknown digest or key type");
    if (o->chain_count < 0 || o->chain_count > 64 || (o->chain_count && (!o->chain || !o->chain_sizes)))
        return fail(LP_ERR_ARGUMENT, "bad certificate chain");
    if (o->object_count < 0 || o->object_count > 4096 || (o->object_count && !o->objects))
        return fail(LP_ERR_ARGUMENT, "bad list of data objects");
    for (int i = 0; i < o->object_count; ++i)
        if (!o->objects[i]) return fail(LP_ERR_ARGUMENT, "bad list of data objects");
    if (o->policy != LP_SIGN_POLICY_NONE && o->policy != LP_SIGN_POLICY_AGE_1_9)
        return fail(LP_ERR_ARGUMENT, "unknown signature policy");
    if (o->commitment < LP_COMMITMENT_NONE || o->commitment > LP_COMMITMENT_CREATION)
        return fail(LP_ERR_ARGUMENT, "unknown commitment type");
    if (!validText(o->country, 64) || !validText(o->locality, 1024) || !validText(o->rootfile, 4096))
        return fail(LP_ERR_ARGUMENT, "the location or root file is not UTF-8 or too long");
    if (o->time < -1) return fail(LP_ERR_ARGUMENT, "bad signing time");
    if (o->tsa_policy && (std::strlen(o->tsa_policy) > 256 || !capi::validOid(o->tsa_policy)))
        return fail(LP_ERR_ARGUMENT, "the time-stamp policy is not an OID");
    return guarded([&] {
        auto s = std::make_unique<lp_asic_sign_session>();
        s->digest = alg;
        s->key = key;
        if (lp_status st = capi::checkedCertificate(o->certificate, o->certificate_size, s->certificate); st != LP_OK)
            return st;
        for (int i = 0; i < o->chain_count; ++i) {
            s->chain.emplace_back();
            if (lp_status st = capi::checkedCertificate(o->chain[i], o->chain_sizes[i], s->chain.back()); st != LP_OK)
                return st;
        }
        std::vector<std::string> objects;
        for (int i = 0; i < o->object_count; ++i) objects.emplace_back(o->objects[i]);
        asic::SignatureParts parts;
        std::string error;
        if (!asic::prepareSignature(a->c, objects, o->rootfile ? o->rootfile : "", alg, parts, error))
            return fail(LP_ERR_ARGUMENT, error.c_str());
        s->manifestName = std::move(parts.manifestName);
        s->manifest = std::move(parts.manifest);
        s->signatureName = std::move(parts.signatureName);
        s->messageDigest = std::move(parts.messageDigest);
        s->containerSize = a->bytes.size();
        s->containerDigest = sha256Of(a->bytes);
        s->tsaPolicy = o->tsa_policy ? o->tsa_policy : "";
        s->nonce = capi::newNonce();
        cms::SignedAttributesInput ai;
        ai.digestAlgorithm = alg;
        ai.messageDigest = s->messageDigest;
        ai.signerCertificate = s->certificate;
        if (cms::SignaturePolicy pol; capi::signPolicy(o->policy, pol)) ai.policy = pol;
        s->entryTime = o->time > 0 ? o->time : int64_t(std::time(nullptr));
        if (o->time >= 0) ai.signingTime = s->entryTime;
        ai.commitmentType = std::string(commitmentOid(o->commitment));
        ai.signerCountry = o->country ? o->country : "";
        ai.signerLocality = o->locality ? o->locality : "";
        s->signedAttrs = cms::signedAttributes(ai);
        if (s->signedAttrs.empty()) return fail(LP_ERR_FORMAT, "the certificate cannot be read");
        *out = s.release();
        return LP_OK;
    });
}

void lp_asic_timestamp_options_init(lp_asic_timestamp_options* o) {
    if (!o) return;
    clear(o);
    o->digest = LP_SIGN_SHA256;
}

lp_status lp_asic_timestamp_prepare(const lp_asic* a, const lp_asic_timestamp_options* o, lp_asic_sign_session** out) {
    if (out) *out = nullptr;
    if (!a || !sized(o) || !out) return fail(LP_ERR_ARGUMENT, "null argument or options size too small");
    crypto::Hash::Algorithm alg;
    if (!capi::signDigestOf(o->digest, alg)) return fail(LP_ERR_ARGUMENT, "unknown digest");
    if (o->policy && (std::strlen(o->policy) > 256 || !capi::validOid(o->policy)))
        return fail(LP_ERR_ARGUMENT, "the time-stamp policy is not an OID");
    return guarded([&] {
        auto s = std::make_unique<lp_asic_sign_session>();
        s->digest = alg;
        asic::SignatureParts parts;
        std::string error;
        if (a->c.kind == asic::Kind::Extended) {
            s->mode = lp_asic_sign_session::Archive;
            if (!asic::prepareArchive(a->c, alg, parts, error)) return fail(LP_ERR_ARGUMENT, error.c_str());
        } else {
            s->mode = lp_asic_sign_session::ArchiveV3;
            if (!asic::prepareArchiveV3(a->c, alg, parts, s->hashIndex, error))
                return fail(LP_ERR_ARGUMENT, error.c_str());
        }
        s->renamed = std::move(parts.renamed);
        s->entryTime = int64_t(std::time(nullptr));
        s->manifestName = std::move(parts.manifestName);
        s->manifest = std::move(parts.manifest);
        s->signatureName = std::move(parts.signatureName);
        s->messageDigest = std::move(parts.messageDigest);
        s->containerSize = a->bytes.size();
        s->containerDigest = sha256Of(a->bytes);
        s->tsaPolicy = o->policy ? o->policy : "";
        s->nonce = capi::newNonce();
        *out = s.release();
        return LP_OK;
    });
}

int64_t lp_asic_sign_session_data(const lp_asic_sign_session* s, int what, void* buf, size_t cap) {
    if (!s) return -1;
    try {
        der::Bytes b;
        std::string text;
        bool isText = false;
        if (s->timestampOnly() &&
            (what == LP_SIGN_DATA_ATTRIBUTES || what == LP_SIGN_DATA_DIGEST || what == LP_SIGN_DATA_DIGEST_INFO))
            return -1;  // nothing to sign
        switch (what) {
            case LP_SIGN_DATA_ATTRIBUTES: b = s->signedAttrs; break;
            case LP_SIGN_DATA_DIGEST: b = digestOf(s->digest, s->signedAttrs); break;
            case LP_SIGN_DATA_DIGEST_INFO:
                if (s->key != cms::KeyType::Rsa) return -1;
                b = cms::digestInfo(s->digest, digestOf(s->digest, s->signedAttrs));
                break;
            case LP_SIGN_DATA_SESSION: text = serialise(*s); isText = true; break;
            case LP_SIGN_DATA_SIGNATURE:
                if (s->signature.empty()) return -1;
                b = s->signature;
                break;
            case LP_SIGN_DATA_TIMESTAMP_REQUEST: {
                tsp::Request r;
                if (!timestampRequest(*s, r)) return -1;
                b = tsp::request(r);
                break;
            }
            case LP_SIGN_DATA_MANIFEST:
                if (s->manifest.empty()) return -1;
                text = s->manifest;
                isText = true;
                break;
            default: return -1;
        }
        const uint8_t* p = isText ? reinterpret_cast<const uint8_t*>(text.data()) : b.data();
        const size_t n = isText ? text.size() : b.size();
        if (buf && cap) std::memcpy(buf, p, std::min(cap, n));
        return int64_t(n);
    } catch (...) {
        return -1;
    }
}

lp_status lp_asic_sign_session_load(const void* data, size_t size, lp_asic_sign_session** out) {
    if (out) *out = nullptr;
    if (!data || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    const uint8_t* p = static_cast<const uint8_t*>(data);
    if (size < sizeof kAsicSessionMagic + 3 || std::memcmp(p, kAsicSessionMagic, sizeof kAsicSessionMagic) != 0)
        return fail(LP_ERR_FORMAT, "not a container signing session");
    return guarded([&] {
        auto s = std::make_unique<lp_asic_sign_session>();
        const uint8_t mode = p[sizeof kAsicSessionMagic], dg = p[sizeof kAsicSessionMagic + 1],
                      key = p[sizeof kAsicSessionMagic + 2];
        if (mode > lp_asic_sign_session::ArchiveV3 || dg < crypto::Hash::Sha256 || dg > crypto::Hash::Sha512 ||
            key > uint8_t(cms::KeyType::Ecdsa))
            return fail(LP_ERR_FORMAT, "not a container signing session");
        s->mode = lp_asic_sign_session::Mode(mode);
        s->digest = crypto::Hash::Algorithm(dg);
        s->key = cms::KeyType(key);
        Reader r{p + sizeof kAsicSessionMagic + 3, p + size};
        s->containerSize = r.u64();
        r.blob(s->containerDigest);
        r.blob(s->manifestName);
        r.blob(s->manifest);
        r.blob(s->signatureName);
        r.blob(s->messageDigest);
        r.blob(s->signedAttrs);
        r.blob(s->certificate);
        const uint64_t chains = r.u64();
        if (chains > 64) r.ok = false;
        for (uint64_t i = 0; r.ok && i < chains; ++i) {
            s->chain.emplace_back();
            r.blob(s->chain.back());
        }
        r.blob(s->signature);
        r.blob(s->tsaPolicy);
        r.blob(s->nonce);
        s->entryTime = int64_t(r.u64());
        r.blob(s->renamed.from);
        r.blob(s->renamed.to);
        r.blob(s->hashIndex);
        if (!r.ok || r.p != r.e || !consistent(*s))
            return fail(LP_ERR_FORMAT, "not a container signing session, or a damaged one");
        *out = s.release();
        return LP_OK;
    });
}

lp_status lp_asic_sign_session_set_signature(lp_asic_sign_session* s, const void* signature, size_t size,
                                             uint32_t flags) {
    if (!s || !signature || !size || size > 65536 || (flags & ~uint32_t(LP_SIGN_ECDSA_RAW)))
        return fail(LP_ERR_ARGUMENT, "null argument, no signature, or unknown flags");
    if (s->timestampOnly())
        return fail(LP_ERR_ARGUMENT, "an archive time-stamp is set with lp_asic_sign_session_set_timestamp");
    return guarded([&] {
        der::Bytes cmsBytes;
        if (lp_status st = capi::signatureFrom(s->digest, s->key, s->signedAttrs, s->certificate, s->chain, signature,
                                               size, flags, cmsBytes);
            st != LP_OK)
            return st;
        s->signature = std::move(cmsBytes);
        return LP_OK;
    });
}

lp_status lp_asic_sign_session_set_timestamp(lp_asic_sign_session* s, const void* reply, size_t size) {
    if (!s || !reply || !size || size > (size_t(1) << 20)) return fail(LP_ERR_ARGUMENT, "null argument or no reply");
    return guarded([&] {
        tsp::Request req;
        if (!timestampRequest(*s, req)) return fail(LP_ERR_ARGUMENT, "no signature value set yet");
        der::Bytes token;
        if (lp_status st = capi::timestampToken(reply, size, req, token); st != LP_OK) return st;
        if (s->timestampOnly()) {
            if (!s->signature.empty()) return fail(LP_ERR_ARGUMENT, "the archive time-stamp is already set");
            if (s->mode == lp_asic_sign_session::ArchiveV3) {
                // the token carries the hash index its imprint covers
                const cms::Attribute index{std::string(cms::oid::kAtsHashIndexV3), {s->hashIndex}};
                token = cms::addUnsignedAttribute(token.data(), token.size(), index);
                if (token.empty()) return fail(LP_ERR_FORMAT, "the time-stamp token cannot be extended");
            }
            s->signature = std::move(token);
            return LP_OK;
        }
        der::Bytes withToken;
        if (lp_status st = capi::withSignatureTimestamp(s->signature, token, withToken); st != LP_OK) return st;
        s->signature = std::move(withToken);
        return LP_OK;
    });
}

lp_status lp_asic_sign_session_write(const lp_asic_sign_session* s, const lp_asic* a, lp_asic** out) {
    if (out) *out = nullptr;
    if (!s || !a || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (s->signature.empty())
        return fail(LP_ERR_ARGUMENT, s->timestampOnly() ? "no time-stamp set" : "no signature value set");
    return guarded([&] {
        if (a->bytes.size() != s->containerSize || sha256Of(a->bytes) != s->containerDigest)
            return fail(LP_ERR_ARGUMENT, "the container is not the one prepared");
        const auto* data = reinterpret_cast<const uint8_t*>(a->bytes.data());
        std::string error, bytes;
        if (s->mode == lp_asic_sign_session::ArchiveV3) {
            const int e = a->c.archive.find(s->signatureName);
            if (e < 0) return fail(LP_ERR_ARGUMENT, "the container has no such signature");
            const std::string& file = a->c.data[size_t(e)];
            const der::Bytes b =
                cms::addUnsignedAttribute(reinterpret_cast<const uint8_t*>(file.data()), file.size(),
                                          cms::Attribute{std::string(cms::oid::kArchiveTimestampV3), {s->signature}});
            if (b.empty()) return fail(LP_ERR_FORMAT, "the signature cannot be read");
            bytes = asic::rewrite(data, a->bytes.size(), {{s->signatureName, std::string(b.begin(), b.end())}}, {},
                                  s->entryTime, error);
        } else {
            std::vector<asic::NewObject> added;
            if (!s->manifest.empty()) added.push_back({s->manifestName, s->manifest});
            added.push_back({s->signatureName, std::string(s->signature.begin(), s->signature.end())});
            std::vector<asic::Rename> renamed;
            if (!s->renamed.from.empty()) renamed.push_back(s->renamed);
            bytes = asic::rewrite(data, a->bytes.size(), {}, added, s->entryTime, error, renamed);
        }
        if (bytes.empty()) return fail(LP_ERR_ARGUMENT, error.c_str());
        return opened(std::move(bytes), out);
    });
}

void lp_asic_sign_session_close(lp_asic_sign_session* s) { delete s; }

// ---- validation data -------------------------------------------------------------------------------------

namespace {

// The certificates of a signature file (and of its time-stamp tokens) and the revocation data it holds.
void gather(const std::string& file, std::vector<der::Bytes>& certs, std::vector<der::Bytes>& held) {
    cms::SignedData sd;
    if (!cms::parseSignedData(reinterpret_cast<const uint8_t*>(file.data()), file.size(), sd)) return;
    for (const auto& c : sd.certificates) certs.push_back(c->encoding);
    for (const der::Bytes& r : sd.crls) {
        der::Tlv t;
        if (!der::read(r.data(), r.data() + r.size(), t)) continue;
        if (t.tag == der::kSequence) {
            held.push_back(r);  // a CRL
            continue;
        }
        // OtherRevocationInfoFormat: an OCSP response
        const auto f = der::children(t);
        std::string type;
        if (t.tag == der::context(1, true) && f.size() == 2 && der::toOid(f[0], type) &&
            type == cms::oid::kOcspResponseInfo)
            held.push_back(f[1].encodingBytes());
    }
    for (const cms::SignerInfo& si : sd.signers)
        if (const cms::Attribute* ts = si.unsignedAttr(cms::oid::kSignatureTimeStamp))
            for (const der::Bytes& token : ts->values) {
                cms::SignedData tsd;
                if (cms::parseSignedData(token.data(), token.size(), tsd))
                    for (const auto& c : tsd.certificates) certs.push_back(c->encoding);
            }
}

// The signatures validation data goes to: CAdES signatures, not counter-signatures, that no archive manifest covers.
bool augmentable(const asic::Container& c, size_t g) {
    const asic::Signature& s = c.signatures[g];
    if (s.format != asic::Format::Cades || s.counterSignatureOf >= 0 || s.level == asic::Level::BaselineLTA)
        return false;
    for (const asic::Manifest& m : c.manifests)
        if (m.archive)
            for (const asic::Reference& r : m.refs)
                if (r.name == s.name) return false;
    return true;
}

}  // namespace

lp_status lp_asic_validation_begin(const lp_asic* a, lp_validation** out) {
    if (out) *out = nullptr;
    if (!a || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    return guarded([&] {
        std::vector<der::Bytes> certs, held;
        for (const asic::Signature& s : a->c.signatures) {
            if (s.counterSignatureOf >= 0 || (s.format != asic::Format::Cades && s.format != asic::Format::Timestamp))
                continue;
            const int e = a->c.archive.find(s.name);
            if (e >= 0) gather(a->c.data[size_t(e)], certs, held);
        }
        *out = capi::validationFor(certs, held);
        return LP_OK;
    });
}

lp_status lp_asic_validation_apply(const lp_validation* v, const lp_asic* a, int signature, lp_asic** out) {
    if (out) *out = nullptr;
    if (!v || !a || !out) return fail(LP_ERR_ARGUMENT, "null argument");
    if (signature < -1 || signature >= int(a->c.signatures.size())) return fail(LP_ERR_ARGUMENT, "index out of range");
    if (signature >= 0 && !augmentable(a->c, size_t(signature)))
        return fail(LP_ERR_ARGUMENT, "not a CAdES signature outside every archive manifest");
    return guarded([&] {
        std::vector<der::Bytes> certs, ocsps, crls;
        capi::validationItems(v, certs, ocsps, crls);
        std::vector<asic::NewObject> replaced;
        for (size_t g = 0; g < a->c.signatures.size(); ++g) {
            if ((signature >= 0 && g != size_t(signature)) || !augmentable(a->c, g)) continue;
            const int e = a->c.archive.find(a->c.signatures[g].name);
            if (e < 0) continue;
            const std::string& file = a->c.data[size_t(e)];
            const der::Bytes b = cms::addValidationData(reinterpret_cast<const uint8_t*>(file.data()), file.size(),
                                                        certs, crls, ocsps);
            if (b.empty()) {
                if (signature >= 0) return fail(LP_ERR_FORMAT, "the signature cannot be read");
                continue;
            }
            std::string changed(b.begin(), b.end());
            if (changed != file) replaced.push_back({a->c.signatures[g].name, std::move(changed)});
        }
        if (replaced.empty()) return fail(LP_ERR_ARGUMENT, "nothing to add to the signatures");
        std::string error;
        std::string bytes =
            asic::rewrite(reinterpret_cast<const uint8_t*>(a->bytes.data()), a->bytes.size(), replaced, {}, 0, error);
        if (bytes.empty()) return fail(LP_ERR_ARGUMENT, error.c_str());
        return opened(std::move(bytes), out);
    });
}
