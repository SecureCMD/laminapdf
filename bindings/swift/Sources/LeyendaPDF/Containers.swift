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
    /// The container's bytes (its ZIP file).
    public var data: Data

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
        self.data = data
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

// ---- writing ---------------------------------------------------------------------------------------------

/// Commitment types (ETSI EN 319 122-1).
public enum CommitmentType: Int32, Sendable {
    case proofOfOrigin = 1
    case proofOfReceipt = 2
    case proofOfDelivery = 3
    case proofOfSender = 4
    case proofOfApproval = 5
    case proofOfCreation = 6
}

/// What a container signature is made with (CAdES baseline B-B).
public struct ContainerSigningOptions: Sendable {
    /// The signer's certificate, DER.
    public var certificate: Data
    public var keyType: SignatureKeyType
    /// Further certificates to embed (the issuers), DER.
    public var chain: [Data]
    /// For the signature and the manifest's digests.
    public var digest: SignatureDigest
    /// ASiC-E: the names of the data objects to sign; nil: all of them.
    public var objects: [String]?
    /// The object marked as the root file; nil: the main object when it is signed.
    public var rootfile: String?
    /// The signing-time attribute: nil for now.
    public var time: Date?
    /// Leaves the signing-time attribute out.
    public var omitSigningTime: Bool
    public var policy: SignaturePolicy?
    public var commitment: CommitmentType?
    /// The signer's location: a country code (ISO 3166) and a locality.
    public var country: String?
    public var locality: String?
    /// The time-stamp policy OID to ask for in `ContainerSigningSession.timestampRequest`.
    public var tsaPolicy: String?

    public init(certificate: Data, keyType: SignatureKeyType, chain: [Data] = [], digest: SignatureDigest = .sha256,
                objects: [String]? = nil, rootfile: String? = nil, time: Date? = nil, omitSigningTime: Bool = false,
                policy: SignaturePolicy? = nil, commitment: CommitmentType? = nil, country: String? = nil,
                locality: String? = nil, tsaPolicy: String? = nil) {
        self.certificate = certificate
        self.keyType = keyType
        self.chain = chain
        self.digest = digest
        self.objects = objects
        self.rootfile = rootfile
        self.time = time
        self.omitSigningTime = omitSigningTime
        self.policy = policy
        self.commitment = commitment
        self.country = country
        self.locality = locality
        self.tsaPolicy = tsaPolicy
    }
}

/// A signature or archive time-stamp being added to a container: the bytes to be signed, then the signature
/// value (and a time-stamp) and the signed container. It can be stored (`stored`) and resumed (`init(stored:)`)
/// as long as the container stays the same. Not to be used from two threads at once.
public final class ContainerSigningSession {
    let pointer: OpaquePointer

    init(_ pointer: OpaquePointer) {
        self.pointer = pointer
    }

    deinit {
        lp_asic_sign_session_close(pointer)
    }

    /// A session stored before.
    public convenience init(stored: Data) throws {
        var out: OpaquePointer?
        try stored.withUnsafeBytes { try check(lp_asic_sign_session_load($0.baseAddress, $0.count, &out)) }
        guard let out else { throw argumentError("no session") }
        self.init(out)
    }

    private func data(_ what: Int32) -> Data? {
        readData { lp_asic_sign_session_data(pointer, what, $0, $1) }
    }

    /// The DER signed attributes: the message to sign as it is; nil for an archive time-stamp.
    public var signedAttributes: Data? { data(Int32(LP_SIGN_DATA_ATTRIBUTES)) }
    /// Their digest, for keys that sign a digest.
    public var digest: Data? { data(Int32(LP_SIGN_DATA_DIGEST)) }
    /// The digest in a DigestInfo, for raw RSA PKCS#1 v1.5 keys; nil for other keys.
    public var digestInfo: Data? { data(Int32(LP_SIGN_DATA_DIGEST_INFO)) }
    /// The session, to store and resume.
    public var stored: Data { data(Int32(LP_SIGN_DATA_SESSION)) ?? Data() }
    /// The signature file: the CMS once the value is set, or the archive time-stamp's token.
    public var signature: Data? { data(Int32(LP_SIGN_DATA_SIGNATURE)) }
    /// The manifest signed or time-stamped; nil for ASiC-S.
    public var manifest: Data? { data(Int32(LP_SIGN_DATA_MANIFEST)) }
    /// An RFC 3161 request: over the signature value once set (B-T), or over the archive manifest.
    public var timestampRequest: Data? { data(Int32(LP_SIGN_DATA_TIMESTAMP_REQUEST)) }

    /// The signature value of the signed attributes. `rawECDSA`: an ECDSA signature given as r and s.
    public func setSignature(_ value: Data, rawECDSA: Bool = false) throws {
        try value.withUnsafeBytes {
            try check(lp_asic_sign_session_set_signature(pointer, $0.baseAddress, $0.count,
                                                         rawECDSA ? UInt32(LP_SIGN_ECDSA_RAW) : 0))
        }
    }

    /// The authority's reply (or the token alone) to `timestampRequest`. `.argument` when it is refused or does
    /// not answer the request; the token's signature is not checked here.
    public func setTimestamp(_ reply: Data) throws {
        try reply.withUnsafeBytes { try check(lp_asic_sign_session_set_timestamp(pointer, $0.baseAddress, $0.count)) }
    }

    /// The signed container, from the container prepared: its entries as they are and the new ones after them.
    public func write(container: SignatureContainer, context: Context) throws -> SignatureContainer {
        let bytes: Data = try container.withHandle(context) { a in
            var out: OpaquePointer?
            try check(lp_asic_sign_session_write(pointer, a, &out))
            defer { lp_asic_close(out) }
            return readData { lp_asic_data(out, $0, $1) } ?? Data()
        }
        return try SignatureContainer(context: context, data: bytes)
    }
}

extension SignatureContainer {
    /// A container of the bytes given, open for the duration of `body`.
    func withHandle<R>(_ context: Context, _ body: (OpaquePointer?) throws -> R) throws -> R {
        let ctx = try context.handle.get()
        var out: OpaquePointer?
        let status = data.withUnsafeBytes { lp_asic_open_memory(ctx, $0.baseAddress, $0.count, nil, &out) }
        try withExtendedLifetime(context) { try check(status) }
        defer { lp_asic_close(out) }
        return try body(out)
    }

    /// A new container of the files given, in order: ASiC-S takes exactly one. `date` dates the entries.
    /// `.argument` for a name that is not a relative file path, is reserved ("mimetype", META-INF) or repeats.
    public static func create(context: Context, kind: ContainerKind, files: [(name: String, data: Data)],
                              date: Date? = nil) throws -> SignatureContainer {
        let ctx = try context.handle.get()
        let time = Int64(max(date?.timeIntervalSince1970 ?? 0, 0).rounded(.down))
        let buffers = files.map { f -> UnsafeMutableRawPointer in
            let p = UnsafeMutableRawPointer.allocate(byteCount: max(f.data.count, 1), alignment: 1)
            f.data.copyBytes(to: p.assumingMemoryBound(to: UInt8.self), count: f.data.count)
            return p
        }
        defer { buffers.forEach { $0.deallocate() } }
        let bytes: Data = try withCStrings(files.map { $0.name }) { names in
            var list: [lp_asic_file] = []
            for (i, f) in files.enumerated() {
                var file = lp_asic_file()
                lp_asic_file_init(&file)
                file.name = names[i]
                file.data = UnsafeRawPointer(buffers[i])
                file.length = f.data.count
                list.append(file)
            }
            var out: OpaquePointer?
            let k = lp_asic_kind(rawValue: UInt32(kind.rawValue))
            try check(lp_asic_create(ctx, k, list, try cInt(list.count, "files"), time, &out))
            defer { lp_asic_close(out) }
            return readData { lp_asic_data(out, $0, $1) } ?? Data()
        }
        return try SignatureContainer(context: context, data: bytes)
    }

    /// Prepares a signature: ASiC-E, a new manifest of the objects signed and a signature over it beside any
    /// already there; ASiC-S, the one signature over its data object.
    public func prepareSignature(context: Context, _ options: ContainerSigningOptions) throws
        -> ContainerSigningSession {
        var o = lp_asic_sign_options()
        lp_asic_sign_options_init(&o)
        o.digest = options.digest.rawValue
        o.key_type = options.keyType.rawValue
        o.policy = options.policy?.rawValue ?? 0
        o.commitment = options.commitment?.rawValue ?? 0
        if options.omitSigningTime {
            o.time = -1
        } else if let t = options.time {
            o.time = max(Int64(t.timeIntervalSince1970.rounded(.down)), 1)
        }
        let chain = options.chain.map { c -> UnsafeMutableRawPointer in
            let p = UnsafeMutableRawPointer.allocate(byteCount: max(c.count, 1), alignment: 1)
            c.copyBytes(to: p.assumingMemoryBound(to: UInt8.self), count: c.count)
            return p
        }
        defer { chain.forEach { $0.deallocate() } }
        let pointers: [UnsafeRawPointer?] = chain.map { UnsafeRawPointer($0) }
        let sizes = options.chain.map { $0.count }
        o.chain_count = try cInt(chain.count, "chain")
        let objects = options.objects ?? []
        o.object_count = try cInt(objects.count, "objects")
        var out: OpaquePointer?
        try withHandle(context) { a in
            try options.certificate.withUnsafeBytes { cert in
                o.certificate = cert.baseAddress
                o.certificate_size = cert.count
                try pointers.withUnsafeBufferPointer { pp in
                    try sizes.withUnsafeBufferPointer { sp in
                        o.chain = pp.count > 0 ? pp.baseAddress : nil
                        o.chain_sizes = sp.count > 0 ? sp.baseAddress : nil
                        try withCStrings(objects) { np in
                            o.objects = np.count > 0 ? np.baseAddress : nil
                            try withOptionalCString(options.rootfile) { root in
                                try withOptionalCString(options.country) { country in
                                    try withOptionalCString(options.locality) { locality in
                                        try withOptionalCString(options.tsaPolicy) { policy in
                                            o.rootfile = root
                                            o.country = country
                                            o.locality = locality
                                            o.tsa_policy = policy
                                            try check(lp_asic_sign_prepare(a, &o, &out))
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        guard let out else { throw argumentError("no session") }
        return ContainerSigningSession(out)
    }

    /// Prepares an archive time-stamp (B-LTA), whose token is the reply to the session's `timestampRequest`:
    /// ASiC-E, a new archive manifest over every file; ASiC-S, an archive-time-stamp-v3 attribute of the signature.
    public func prepareTimestamp(context: Context, digest: SignatureDigest = .sha256, policy: String? = nil) throws
        -> ContainerSigningSession {
        var o = lp_asic_timestamp_options()
        lp_asic_timestamp_options_init(&o)
        o.digest = digest.rawValue
        var out: OpaquePointer?
        try withHandle(context) { a in
            try withOptionalCString(policy) { p in
                o.policy = p
                try check(lp_asic_timestamp_prepare(a, &o, &out))
            }
        }
        guard let out else { throw argumentError("no session") }
        return ContainerSigningSession(out)
    }

    /// What the CAdES signatures' certificates need (B-LT); see `ValidationData`, then `apply(_:signature:context:)`.
    public func validationData(context: Context) throws -> ValidationData {
        var out: OpaquePointer?
        try withHandle(context) { a in try check(lp_asic_validation_begin(a, &out)) }
        guard let out else { throw argumentError("no validation data") }
        return ValidationData(out)
    }

    /// A new container where signature `signature` (nil: each CAdES signature no archive manifest covers) holds
    /// every certificate, OCSP response and CRL `validation` knows. `.argument` when nothing would change.
    public func apply(_ validation: ValidationData, signature: Int? = nil, context: Context) throws
        -> SignatureContainer {
        let index = try cInt(signature ?? -1, "signature")
        let bytes: Data = try withHandle(context) { a in
            var out: OpaquePointer?
            try check(lp_asic_validation_apply(validation.pointer, a, index, &out))
            defer { lp_asic_close(out) }
            return readData { lp_asic_data(out, $0, $1) } ?? Data()
        }
        return try SignatureContainer(context: context, data: bytes)
    }
}
