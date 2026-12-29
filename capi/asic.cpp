// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Signature containers (lp_asic_*).
#include <leyendapdf/leyendapdf.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <string>

#include "sign/asic.h"

namespace leyenda::capi {
lp_status fail(lp_status s, const char* msg);  // sets lp_error_message
}
using leyenda::capi::fail;
using namespace leyenda;

struct lp_asic {
    asic::Container c;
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
