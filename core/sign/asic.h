// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// Associated Signature Containers (ETSI EN 319 162-1): ASiC-S and ASiC-E read from a ZIP archive, their data
// objects, manifests and signatures, and the checks of each CAdES signature, counter-signature and time-stamp
// token over what it signs. XAdES signatures and evidence records are listed, not checked.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "io/zip.h"
#include "sign/cms.h"

namespace leyenda::asic {

inline constexpr std::string_view kMimeAsicE = "application/vnd.etsi.asic-e+zip";
inline constexpr std::string_view kMimeAsicS = "application/vnd.etsi.asic-s+zip";
inline constexpr std::string_view kMimeBdocPrefix = "application/vnd.bdoc-";  // legacy BDOC: ASiC-E with XAdES
inline constexpr std::string_view kManifestNs = "http://uri.etsi.org/02918/v1.2.1#";
inline constexpr std::string_view kXmlDsigNs = "http://www.w3.org/2000/09/xmldsig#";

enum class Kind : uint8_t { Simple, Extended };  // ASiC-S, ASiC-E
enum class Format : uint8_t { Cades, Timestamp, Xades, EvidenceRecord };
enum class Level : uint8_t { None, BaselineB, BaselineT, BaselineLT, BaselineLTA };
using cms::Verdict;

// A file of the container outside META-INF.
struct DataObject {
    std::string name;
    std::string mimeType;  // as a manifest gives it, else from the name's extension; "" when unknown
    size_t entry = 0;      // in Container::archive.entries
    int signatures = 0;    // signatures that cover it
};

struct Reference {
    std::string uri;       // as written
    std::string name;      // the entry it names (the URI unescaped)
    std::string mimeType;
    std::string digestMethod;  // the algorithm URI
    der::Bytes digest;
    int entry = -1;        // in Container::archive.entries; -1 when the container has no such entry
    int object = -1;       // in Container::objects; -1 when it names no data object
    bool rootfile = false;
    Verdict check = Verdict::Unchecked;  // its digest against the entry's bytes
};

struct Manifest {
    std::string name;      // META-INF/ASiCManifest*.xml, ASiCArchiveManifest*.xml or ASiCEvidenceRecordManifest*.xml
    bool archive = false;
    bool evidenceRecord = false;
    std::string sigReference;  // the entry name of the signature, time-stamp or evidence record over it
    std::string sigMimeType;
    std::vector<Reference> refs;
    Verdict references = Verdict::Unchecked;  // every reference names an entry with the digest given
    int signature = -1;    // in Container::signatures
    std::string problem;
};

struct Signature {
    std::string name;      // its entry
    Format format = Format::Cades;
    int manifest = -1;     // the manifest it signs (ASiC-E); -1 when none
    int counterSignatureOf = -1;  // a counter-signature: the signature whose value it signs; -1 otherwise
    std::vector<int> covers;  // data objects; none for a counter-signature
    std::vector<der::Bytes> certificates;  // as embedded, the signer's first when it is known
    std::string signer;    // the signer's common name, else its subject
    int64_t signingTime = 0;  // the signing-time attribute, or a time-stamp token's time
    bool hasSigningTime = false;
    std::string digestAlgorithm;  // "SHA-256"...; "" when not known
    bool timestamped = false;     // a signature time-stamp token
    int64_t timestampTime = 0;
    Verdict timestamp = Verdict::Unchecked;  // that token: imprint over the signature value, and its own signature
    Verdict digest = Verdict::Unchecked;     // the message digest (or a token's imprint) over what it signs
    Verdict value = Verdict::Unchecked;
    Verdict signingCertificate = Verdict::Unchecked;
    Verdict references = Verdict::Unchecked;  // ASiC-E: its manifest's references
    Level level = Level::None;
    std::string problem;   // why checks failed or were not done; "" when all passed
};

struct Container {
    Kind kind = Kind::Extended;
    std::string mimeType;  // the mimetype entry's contents, without trailing white space; "" without one
    zip::Archive archive;
    std::vector<std::string> data;  // each entry's bytes
    std::vector<DataObject> objects;
    std::vector<Manifest> manifests;
    std::vector<Signature> signatures;
    int mainObject = -1;   // the single object of ASiC-S, else the root file or the first PDF; -1 when none
    std::string problem;   // what does not conform in the container itself; "" when nothing
};

// Reads a container and checks its signatures. 'nameHint' (a file name, may be empty) tells ASiC-S from ASiC-E
// by its extension when there is no mimetype entry and the content does not. False, with 'error' set, when
// the data is not a ZIP archive the limits accept, an entry cannot be read, or it is not an ASiC container:
// neither its mimetype, nor the files in META-INF, nor the extension of 'nameHint' say it is. Every string
// of the result is valid UTF-8.
bool read(const uint8_t* data, size_t size, std::string_view nameHint, Container& out, std::string& error,
          const zip::Limits& limits = {});

// ---- writing ---------------------------------------------------------------------------------------------

inline constexpr std::string_view kMimeCades = "application/x-pkcs7-signature";
inline constexpr std::string_view kMimeTimestamp = "application/vnd.etsi.timestamp-token";

struct NewObject {
    std::string name;  // a relative path, UTF-8, outside META-INF
    std::string data;
};

// A new container: the mimetype entry first, stored and without an extra field, then the objects deflated, in
// order. ASiC-S takes exactly one object. 'time' (seconds since 1970 UTC, 0 for 1980-01-01) dates the entries.
// Empty, with 'error' set, when a name is not a safe relative path, is reserved, repeats, or the archive would
// need ZIP64.
std::string create(Kind kind, const std::vector<NewObject>& objects, int64_t time, std::string& error);

// An entry kept under another name.
struct Rename {
    std::string from, to;
};

// The archive 'data' rewritten: every entry copied byte for byte except those of 'replaced' (written anew, deflated,
// in their place with their dates) and those of 'renamed' (copied byte for byte but for the name), then 'added' at
// the end (deflated), dated 'time' (seconds since 1970 UTC; 0 for 1980-01-01). Empty, with 'error' set, when 'data'
// is not a ZIP archive, a name of 'added' or 'renamed' is taken, or the result would need ZIP64.
std::string rewrite(const uint8_t* data, size_t size, const std::vector<NewObject>& replaced,
                    const std::vector<NewObject>& added, int64_t time, std::string& error,
                    const std::vector<Rename>& renamed = {});

// What a new signature adds to a container.
struct SignatureParts {
    std::string manifestName;  // ASiC-E: META-INF/ASiCManifest<N>.xml; "" for ASiC-S
    std::string manifest;
    std::string signatureName;  // META-INF/signature<N>.p7s, or META-INF/signature.p7s for ASiC-S
    der::Bytes messageDigest;   // of what the signature signs: the manifest, or the ASiC-S object
    Rename renamed;             // an archive manifest that moves to make room for the new one; empty names if none
};

// The parts of a new CAdES signature over the data objects named ('objects', empty for all; ASiC-E) with the
// digest algorithm given, 'rootfile' marked as the root file ("" for the main object, if any). ASiC-S: the
// container's single object, when it has no signature file yet. False, with 'error' set, otherwise.
bool prepareSignature(const Container& c, const std::vector<std::string>& objects, std::string_view rootfile,
                      crypto::Hash::Algorithm digest, SignatureParts& out, std::string& error);

// The parts of an archive time-stamp (ASiC-E): META-INF/ASiCArchiveManifest.xml over every entry but the mimetype,
// and the name of its time-stamp token, META-INF/timestamp<N>.tst; 'messageDigest' is the manifest's. An archive
// manifest already named so moves to the first free META-INF/ASiCArchiveManifest<N>.xml ('renamed'), and the new
// one names it there. False, with 'error' set, for ASiC-S or a container without signatures.
bool prepareArchive(const Container& c, crypto::Hash::Algorithm digest, SignatureParts& out, std::string& error);

// The parts of an archive-time-stamp-v3 (ASiC-S): 'messageDigest' is the token's imprint over the signature
// META-INF/signature.p7s ('signatureName') and the data object, and 'hashIndex' the ats-hash-index-v3 value the
// token then carries. False, with 'error' set, for ASiC-E, or without a CAdES signature of one signer.
bool prepareArchiveV3(const Container& c, crypto::Hash::Algorithm digest, SignatureParts& out, der::Bytes& hashIndex,
                      std::string& error);

}  // namespace leyenda::asic
