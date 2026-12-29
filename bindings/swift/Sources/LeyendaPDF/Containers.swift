// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Signature containers (ASiC-S, ASiC-E).
import CLeyendaPDF
import Foundation

/// ASiC-S signs one data object; ASiC-E signs manifests that list data objects.
public enum ContainerKind: Int, Sendable {
    case simple = 0
    case extended
}

public enum ContainerSignatureFormat: Int, Sendable {
    /// A CMS signature file (.p7s).
    case cades = 0
    /// A time-stamp token file (.tst).
    case timestamp
    /// An XML signature, listed but not checked.
    case xades
    /// An evidence record (RFC 4998 or RFC 6283), listed but not checked.
    case evidenceRecord
}

/// What a signature holds; each level needs the ones before it.
public enum ContainerSignatureLevel: Int, Sendable {
    /// No signing-certificate attribute, or not CAdES.
    case none = 0
    case baselineB
    /// A signature time-stamp.
    case baselineT
    /// Revocation values.
    case baselineLT
    /// An archive time-stamp: the attribute, or an archive manifest over the signature.
    case baselineLTA
}

/// A file of the container outside META-INF.
public struct ContainerObject: Sendable, Equatable {
    /// Its path in the container.
    public var name: String
    /// As a manifest gives it, else from the name's extension; "" when unknown.
    public var mimeType: String
    public var data: Data
    /// Signatures that cover it.
    public var signatureCount: Int
}

/// A signature file of the container and its checks (not whether its certificate is trusted, in force or
/// revoked).
public struct ContainerSignature: Sendable, Equatable {
    /// Its file, e.g. "META-INF/signature.p7s".
    public var name: String
    public var format: ContainerSignatureFormat
    /// The manifest it signs (ASiC-E).
    public var manifest: Int?
    /// A counter-signature: the signature whose value it signs (its digest check is over that value).
    public var counterSignatureOf: Int?
    /// The data objects it covers, by index in `SignatureContainer.objects`; none for a counter-signature.
    public var covers: [Int]
    /// The certificates it embeds, DER, the signer's first (see `CertificateInfo`).
    public var certificates: [Data]
    /// The common name of the signer's certificate (the authority's for a token).
    public var signer: String
    /// The signing-time attribute, or a token's time.
    public var signingTime: Date?
    /// "SHA-256", "SHA-384"...; "" when not known.
    public var digestAlgorithm: String
    public var level: ContainerSignatureLevel
    /// The time of its signature time-stamp token, if it has one.
    public var timestampTime: Date?
    /// That token's imprint is the digest of the signature value, and its own signature verifies.
    public var timestamp: CheckResult
    /// The digest it signs (a token's imprint) is that of what it signs: the data object or its manifest.
    public var digest: CheckResult
    /// Its value verifies with the public key of the signer's certificate.
    public var value: CheckResult
    /// The signing-certificate attribute names that certificate.
    public var signingCertificate: CheckResult
    /// ASiC-E: each reference of its manifest has the digest of its file.
    public var references: CheckResult
    /// Why checks failed or were not done; "" when none.
    public var problems: String
}

/// A reference of a manifest to a file of the container.
public struct ContainerReference: Sendable, Equatable {
    public var uri: String
    public var mimeType: String
    /// The data object it names; nil for files in META-INF or missing ones.
    public var object: Int?
    /// The container has the file it names.
    public var found: Bool
    public var rootfile: Bool
    /// The digest given is that of the file.
    public var digest: CheckResult
}

public struct ContainerManifest: Sendable, Equatable {
    public var name: String
    /// An ASiCArchiveManifest.
    public var isArchive: Bool
    /// An ASiCEvidenceRecordManifest: `signatureName` is an evidence record.
    public var isEvidenceRecord: Bool
    /// The file its SigReference names.
    public var signatureName: String
    /// That file's signature; nil when the container lacks it.
    public var signature: Int?
    public var references: [ContainerReference]
    /// Each reference names a file of the container with the digest given.
    public var referencesCheck: CheckResult
    public var problems: String
}

/// An associated signature container (ETSI EN 319 162-1), read and checked: its data objects, manifests and
/// signatures. A PDF inside opens with `Document(context:data:)` on `objects[mainObject].data`.
public struct SignatureContainer: Sendable, Equatable {
    public var kind: ContainerKind
    /// The mimetype entry; "" without one.
    public var mimeType: String
    public var objects: [ContainerObject]
    public var signatures: [ContainerSignature]
    public var manifests: [ContainerManifest]
    /// The data object to show: the single object of ASiC-S, else the root file a manifest names, else the first
    /// PDF, else the only object.
    public var mainObject: Int?
    /// What does not conform in the container itself; "" when nothing.
    public var problems: String

    /// Reads a container. `nameHint`, its file name, tells ASiC-S from ASiC-E by the extension when there is no
    /// mimetype entry. Throws `.format` when it is not a ZIP archive the limits accept or not a container.
    public init(context: Context, data: Data, nameHint: String? = nil) throws {
        let ctx = try context.handle.get()
        var out: OpaquePointer?
        let status = data.withUnsafeBytes { bytes in
            withOptionalCString(nameHint) { lp_asic_open_memory(ctx, bytes.baseAddress, bytes.count, $0, &out) }
        }
        try withExtendedLifetime(context) { try check(status) }
        let a = out
        defer { lp_asic_close(a) }
        var info = lp_asic_info()
        lp_asic_info_init(&info)
        try check(lp_asic_get_info(a, &info))
        kind = ContainerKind(rawValue: Int(info.kind.rawValue)) ?? .extended
        mimeType = string(info.mime_type)
        mainObject = optionalIndex(info.main_object)
        problems = string(info.problems)
        objects = []
        for i in 0..<max(info.object_count, 0) {
            var o = lp_asic_object()
            lp_asic_object_init(&o)
            try check(lp_asic_object_get(a, i, &o))
            objects.append(ContainerObject(name: string(o.name), mimeType: string(o.mime_type),
                                           data: readData { lp_asic_object_data(a, i, $0, $1) } ?? Data(),
                                           signatureCount: Int(o.signature_count)))
        }
        signatures = []
        for i in 0..<max(info.signature_count, 0) {
            var s = lp_asic_signature()
            lp_asic_signature_init(&s)
            try check(lp_asic_signature_get(a, i, &s))
            var certificates: [Data] = []
            for k in 0..<max(s.certificate_count, 0) {
                if let d = readData({ lp_asic_signature_certificate(a, i, k, $0, $1) }) { certificates.append(d) }
            }
            let covers = (0..<max(s.cover_count, 0)).map { Int(lp_asic_signature_covers(a, i, $0)) }
            signatures.append(ContainerSignature(
                name: string(s.name), format: ContainerSignatureFormat(rawValue: Int(s.format.rawValue)) ?? .cades,
                manifest: optionalIndex(s.manifest), counterSignatureOf: optionalIndex(s.counter_signature_of),
                covers: covers, certificates: certificates,
                signer: string(s.signer),
                signingTime: flag(s.has_signing_time) ? Date(timeIntervalSince1970: TimeInterval(s.signing_time)) : nil,
                digestAlgorithm: string(s.digest_algorithm),
                level: ContainerSignatureLevel(rawValue: Int(s.level.rawValue)) ?? .none,
                timestampTime: flag(s.timestamped) ? Date(timeIntervalSince1970: TimeInterval(s.timestamp_time)) : nil,
                timestamp: CheckResult(rawValue: Int(s.timestamp.rawValue)) ?? .notDone,
                digest: CheckResult(rawValue: Int(s.digest.rawValue)) ?? .notDone,
                value: CheckResult(rawValue: Int(s.value.rawValue)) ?? .notDone,
                signingCertificate: CheckResult(rawValue: Int(s.signing_certificate.rawValue)) ?? .notDone,
                references: CheckResult(rawValue: Int(s.references.rawValue)) ?? .notDone,
                problems: string(s.problems)))
        }
        manifests = []
        for i in 0..<max(info.manifest_count, 0) {
            var m = lp_asic_manifest()
            lp_asic_manifest_init(&m)
            try check(lp_asic_manifest_get(a, i, &m))
            var refs: [ContainerReference] = []
            for k in 0..<max(m.reference_count, 0) {
                var r = lp_asic_reference()
                lp_asic_reference_init(&r)
                try check(lp_asic_manifest_reference(a, i, k, &r))
                refs.append(ContainerReference(uri: string(r.uri), mimeType: string(r.mime_type),
                                               object: optionalIndex(r.object), found: flag(r.found),
                                               rootfile: flag(r.rootfile),
                                               digest: CheckResult(rawValue: Int(r.digest.rawValue)) ?? .notDone))
            }
            manifests.append(ContainerManifest(
                name: string(m.name), isArchive: flag(m.is_archive), isEvidenceRecord: flag(m.is_evidence_record),
                signatureName: string(m.signature_name),
                signature: optionalIndex(m.signature), references: refs,
                referencesCheck: CheckResult(rawValue: Int(m.references.rawValue)) ?? .notDone,
                problems: string(m.problems)))
        }
    }
}
