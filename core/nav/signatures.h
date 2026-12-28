// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Digital signatures (ISO 32000-2 12.8) as data, without cryptography: who signed, when, which revision, and
// what the document's later updates changed.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace leyenda {

class Document;

enum SignatureChange : uint32_t {
    kSigChangedForm = 1,         // field values, fields added or removed
    kSigChangedAnnotations = 2,  // annotations other than form widgets
    kSigChangedSignatures = 4,   // signature fields, their values and appearances
    kSigChangedDss = 8,          // document security store (validation data)
    kSigChangedContent = 16,     // page contents, resources, sizes or the page tree
    kSigChangedOther = 32,       // anything else
};

struct SignatureInfo {
    enum Kind : uint8_t { Approval, Certification, UsageRights, Timestamp };
    enum Source : uint8_t { Field, PageWidget, Perms };  // PageWidget: on a page, not listed by the form
    enum Verdict : uint8_t { Unchanged, Allowed, NotAllowed };
    Kind kind = Approval;
    Source source = Field;
    std::string field;    // fully qualified name
    bool isSigned = false;
    std::string signer;   // /Name, else the common name of the signing certificate
    std::string time;     // /M as written, else the signing time of the CMS as "D:YYYYMMDDHHmmSSZ"
    std::string reason, location, contact, filter, subFilter;
    std::vector<std::string> certificates;  // as embedded, DER; the signer's first when it is known
    bool timestamped = false;               // a signature time-stamp token in the CMS (PAdES B-T)
    std::vector<std::string> timestampCertificates;  // as that token embeds them, DER
    int mdp = 0;          // certification: DocMDP permission level 1..3
    struct Widget {
        int page = -1;
        double rect[4] = {0, 0, 0, 0};
        bool visible = false;  // a non-empty rectangle, not hidden
    };
    std::vector<Widget> widgets;
    int revision = -1;            // the revision whose end the byte range reaches; -1 when none
    bool byteRangeOk = false;     // two ranges around the /Contents string, from the file start
    int64_t byteRange[4] = {0, 0, 0, 0};  // as written, when byteRangeOk
    bool coversRevision = false;  // byteRangeOk and it reaches the end of a revision
    uint32_t changes = 0;         // SignatureChange bits: what later revisions changed
    Verdict verdict = Unchanged;
};

struct SignatureReport {
    std::vector<SignatureInfo> signatures;
    int revisions = 0;
};

SignatureReport readSignatures(Document& doc);

// Whether the bytes each signature's byte range covers still have the digest its CMS signed (the signed
// attributes' message digest, or the content of an adbe.pkcs7.sha1 signature). No public-key check.
enum class DigestCheck : uint8_t { Unchecked, Match, Mismatch };
// 'data' is the file the report was read from.
std::vector<DigestCheck> checkDigests(const uint8_t* data, size_t size, const SignatureReport& report);

}  // namespace leyenda
