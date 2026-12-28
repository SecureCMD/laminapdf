// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Signing: a PAdES baseline B-B signature in two steps, the key staying wherever it is.
import CLeyendaPDF
import Foundation

/// The digest a signature is made with.
public enum SignatureDigest: Int32, Sendable {
    case sha256 = 0
    case sha384 = 1
    case sha512 = 2
}

/// The signer's key type.
public enum SignatureKeyType: Int32, Sendable {
    /// RSA PKCS#1 v1.5.
    case rsa = 0
    /// RSASSA-PSS, MGF1 and salt with the signature's digest.
    case rsaPss = 1
    case ecdsa = 2
}

/// A signature policy.
public enum SignaturePolicy: Int32, Sendable {
    /// The Spanish government's AGE policy v1.9 (OID 2.16.724.1.3.1.1.2.1.9).
    case age1_9 = 1
}

/// What a certification signature allows afterwards.
public enum Certification: Int32, Sendable {
    case noChanges = 1
    case formFilling = 2
    /// Form filling, signing and annotations.
    case annotations = 3
}

/// What to know before signing: certification, and whether earlier signatures still hold. Indices are those of
/// `Document.signatures()`. Digests and signature values are checked against the signer's certificate; whether that
/// certificate is trusted, in force or revoked is not.
public struct SigningCheck: Sendable, Equatable {
    /// The certification signature's level; nil when the document is not certified.
    public var certified: Certification?
    /// A further signature is allowed (not certified with no changes allowed).
    public var maySign: Bool
    /// A certification signature is allowed (nothing signed yet).
    public var mayCertify: Bool
    public var signedCount: Int
    /// Signatures whose signed bytes no longer have the digest they signed.
    public var digestMismatchCount: Int
    /// Signatures whose digest could not be checked.
    public var uncheckedCount: Int
    /// Signatures followed by changes they do not allow; with page content changed, a possible shadow attack.
    public var notAllowedCount: Int
    public var firstNotAllowed: Int?
    /// Signatures followed by changes to page contents.
    public var contentChangedCount: Int
    public var firstContentChanged: Int?
    /// Signatures whose byte range does not end where a revision ends.
    public var uncoveredCount: Int
    public var firstUncovered: Int?
    public var firstDigestMismatch: Int?
    /// Signatures whose value does not verify with the signer's certificate.
    public var valueFailureCount: Int = 0
    public var firstValueFailure: Int?
    /// Signatures whose value could not be checked (no certificate, an algorithm not handled).
    public var valuesUncheckedCount: Int = 0
}

/// What a visible signature shows (a new field with a rectangle, or an existing field's widgets).
public struct SignatureAppearance: Sendable {
    /// A template: $$SUBJECTCN$$, $$ISSUERCN$$, $$CERTSERIAL$$, $$GIVENNAME$$, $$SURNAME$$, $$ORGANIZATION$$,
    /// $$TAXID$$, $$REASON$$, $$LOCATION$$, $$CONTACT$$, $$SIGNDATE=pattern$$ (yyyy MM dd HH hh mm ss a XXX Z,
    /// 'text'); "\n" breaks lines. nil: the subject's name and the date; "": no text.
    public var text: String?
    /// Points; 0: the largest up to 12 that fits.
    public var fontSize: Float
    public var textColor: RGBColor
    /// A TrueType font for the text, embedded as a subset; nil: the context's Liberation Sans, else Helvetica.
    public var font: Data?
    /// Drawn under the text, fitted and centred.
    public var image: StampImage?
    /// 0, 90, 180 or 270 degrees clockwise.
    public var rotation: Int
    /// For dates shown.
    public var timeZone: TimeZone
    /// Spanish DNI/NIE numbers in the text shown as ***4567**.
    public var maskTaxIds: Bool

    public init(text: String? = nil, fontSize: Float = 0, textColor: RGBColor = RGBColor(red: 0, green: 0, blue: 0),
                font: Data? = nil, image: StampImage? = nil, rotation: Int = 0,
                timeZone: TimeZone = TimeZone(secondsFromGMT: 0)!, maskTaxIds: Bool = false) {
        self.text = text
        self.fontSize = fontSize
        self.textColor = textColor
        self.font = font
        self.image = image
        self.rotation = rotation
        self.timeZone = timeZone
        self.maskTaxIds = maskTaxIds
    }
}

/// The pages a new signature field's widgets go on.
public enum SignaturePages: Sendable, Equatable {
    /// The page of `SigningOptions.page`.
    case one
    /// These pages, one field with a widget on each.
    case list([Int])
    case all
    /// A blank page like the last, appended.
    case newPage
}

/// What a signature is made with and where it goes.
public struct SigningOptions: Sendable {
    /// The signer's certificate, DER.
    public var certificate: Data
    public var keyType: SignatureKeyType
    /// Further certificates to embed (the issuers), DER.
    public var chain: [Data]
    public var digest: SignatureDigest
    /// An unsigned signature field's full name; when no field has it, a new field of that name. nil: a new
    /// field named "Signature1" (or the next number free).
    public var field: String?
    /// A new field's widget: its page, and its rectangle there (nil: invisible).
    public var page: Int
    public var rect: PageRect?
    public var reason: String?
    public var location: String?
    public var contactInfo: String?
    /// The signing time; nil: now.
    public var time: Date?
    /// Bytes kept for the signature; 0: enough for it and a time-stamp.
    public var reserve: Int
    /// The signature policy; with one, the reason is left out of the signature.
    public var policy: SignaturePolicy?
    /// A certification signature (only as the document's first); nil: an approval signature.
    public var certify: Certification?
    public var appearance: SignatureAppearance
    public var pages: SignaturePages
    /// The time-stamp policy OID to ask for in `SigningSession.timestampRequest`.
    public var tsaPolicy: String?

    public init(certificate: Data, keyType: SignatureKeyType, chain: [Data] = [], digest: SignatureDigest = .sha256,
                field: String? = nil, page: Int = 0, rect: PageRect? = nil, reason: String? = nil,
                location: String? = nil, contactInfo: String? = nil, time: Date? = nil, reserve: Int = 0,
                policy: SignaturePolicy? = nil, certify: Certification? = nil,
                appearance: SignatureAppearance = SignatureAppearance(), pages: SignaturePages = .one) {
        self.certificate = certificate
        self.keyType = keyType
        self.chain = chain
        self.digest = digest
        self.field = field
        self.page = page
        self.rect = rect
        self.reason = reason
        self.location = location
        self.contactInfo = contactInfo
        self.time = time
        self.reserve = reserve
        self.policy = policy
        self.certify = certify
        self.appearance = appearance
        self.pages = pages
    }
}

/// A signature in progress: the document prepared with room for it, and the bytes to be signed. It can be
/// stored (`stored`) and resumed (`init(stored:)`) in another process, as long as the file stays the same.
/// Not to be used from two threads at once.
public final class SigningSession {
    let pointer: OpaquePointer

    init(_ pointer: OpaquePointer) {
        self.pointer = pointer
    }

    deinit {
        lp_sign_session_close(pointer)
    }

    /// A session stored before.
    public convenience init(stored: Data) throws {
        var out: OpaquePointer?
        try stored.withUnsafeBytes { try check(lp_sign_session_load($0.baseAddress, $0.count, &out)) }
        guard let out else { throw argumentError("no session") }
        self.init(out)
    }

    private func data(_ what: Int32) -> Data? {
        let n = lp_sign_session_data(pointer, what, nil, 0)
        guard n >= 0 else { return nil }
        var d = Data(count: Int(n))
        d.withUnsafeMutableBytes { _ = lp_sign_session_data(pointer, what, $0.baseAddress, $0.count) }
        return d
    }

    /// The DER signed attributes: the message to sign as it is.
    public var signedAttributes: Data { data(Int32(LP_SIGN_DATA_ATTRIBUTES)) ?? Data() }
    /// Their digest, for keys that sign a digest.
    public var digest: Data { data(Int32(LP_SIGN_DATA_DIGEST)) ?? Data() }
    /// The digest in a DigestInfo, for raw RSA PKCS#1 v1.5 keys; nil for other keys.
    public var digestInfo: Data? { data(Int32(LP_SIGN_DATA_DIGEST_INFO)) }
    /// The session, to store and resume.
    public var stored: Data { data(Int32(LP_SIGN_DATA_SESSION)) ?? Data() }
    /// The CMS signature, once the signature value is set.
    public var signature: Data? { data(Int32(LP_SIGN_DATA_SIGNATURE)) }
    /// An RFC 3161 request (application/timestamp-query) for a time-stamping authority: over the signature value
    /// once set (PAdES B-T), or for a document time-stamp over the document. nil before the signature value.
    public var timestampRequest: Data? { data(Int32(LP_SIGN_DATA_TIMESTAMP_REQUEST)) }

    /// The authority's reply (or the token alone): the signature's time-stamp, or the document time-stamp.
    /// `.argument` when it is refused or does not answer the request; the token's signature is not checked.
    public func setTimestamp(_ reply: Data) throws {
        try reply.withUnsafeBytes { try check(lp_sign_session_set_timestamp(pointer, $0.baseAddress, $0.count)) }
    }

    /// The signature value of the signed attributes. `rawECDSA`: an ECDSA signature given as r and s, as key
    /// stores return it, not in DER.
    public func setSignature(_ value: Data, rawECDSA: Bool = false) throws {
        try value.withUnsafeBytes {
            try check(lp_sign_session_set_signature(pointer, $0.baseAddress, $0.count,
                                                    rawECDSA ? UInt32(LP_SIGN_ECDSA_RAW) : 0))
        }
    }

    /// Writes the signed file to `url`, `document` standing for the file prepared: appended in place when it is
    /// the document's file, otherwise the whole file. When `document` is the one prepared and was not edited
    /// since, it then stands for the file written; otherwise open the file written to see the signature.
    public func write(document: Document, to url: URL) throws {
        try check(lp_sign_session_write(pointer, try document.handle.get(), url.path))
    }
}

extension Document {
    /// What to know before signing (see `SigningCheck`).
    public func signingCheck() throws -> SigningCheck {
        var c = lp_sign_check()
        lp_sign_check_init(&c)
        try check(lp_document_sign_check(try handle.get(), &c))
        return SigningCheck(
            certified: Certification(rawValue: c.certified), maySign: flag(c.may_sign), mayCertify: flag(c.may_certify),
            signedCount: Int(c.signed_count), digestMismatchCount: Int(c.digest_mismatches),
            uncheckedCount: Int(c.unchecked), notAllowedCount: Int(c.not_allowed),
            firstNotAllowed: optionalIndex(c.first_not_allowed), contentChangedCount: Int(c.content_changed),
            firstContentChanged: optionalIndex(c.first_content_changed), uncoveredCount: Int(c.uncovered),
            firstUncovered: optionalIndex(c.first_uncovered), firstDigestMismatch: optionalIndex(c.first_digest_mismatch),
            valueFailureCount: Int(c.value_failures), firstValueFailure: optionalIndex(c.first_value_failure),
            valuesUncheckedCount: Int(c.values_unchecked))
    }

    /// Prepares a signature: the document must have no unsaved edits, and stays as it is until the session
    /// writes the signed file. Encrypted documents are not signed (`.unsupported`).
    public func prepareSignature(_ options: SigningOptions) throws -> SigningSession {
        let d = try handle.get()
        var o = lp_sign_options()
        lp_sign_options_init(&o)
        o.page = try cInt(options.page, "page")
        if let r = options.rect { o.rect = (Float(r.x0), Float(r.y0), Float(r.x1), Float(r.y1)) }
        if let t = options.time { o.time = Int64(t.timeIntervalSince1970.rounded(.down)) }
        o.digest = options.digest.rawValue
        o.key_type = options.keyType.rawValue
        o.reserve = max(options.reserve, 0)
        o.policy = options.policy?.rawValue ?? 0
        o.certify = options.certify?.rawValue ?? 0
        // the appearance, its buffers kept until the call returns
        let a = options.appearance
        guard [0, 90, 180, 270].contains(a.rotation) else { throw argumentError("rotation not 0, 90, 180 or 270") }
        o.rotation = Int32(a.rotation)
        o.font_size = a.fontSize
        o.text_color = (a.textColor.red, a.textColor.green, a.textColor.blue)
        o.utc_offset = Int32(a.timeZone.secondsFromGMT(for: options.time ?? Date()) / 60)
        o.mask_tax_ids = a.maskTaxIds ? 1 : 0
        var keep: [UnsafeMutableRawPointer] = []
        defer { keep.forEach { $0.deallocate() } }
        func copy(_ data: Data) -> UnsafeMutableRawPointer {
            let p = UnsafeMutableRawPointer.allocate(byteCount: max(data.count, 1), alignment: 8)
            data.copyBytes(to: p.assumingMemoryBound(to: UInt8.self), count: data.count)
            keep.append(p)
            return p
        }
        if let t = a.text { o.text = UnsafePointer(copy(Data(t.utf8) + [0]).assumingMemoryBound(to: CChar.self)) }
        if let f = a.font {
            o.font = UnsafeRawPointer(copy(f))
            o.font_bytes = f.count
        }
        var stamp = lp_image_stamp()
        lp_image_stamp_init(&stamp)
        let stampMemory = UnsafeMutablePointer<lp_image_stamp>.allocate(capacity: 1)
        defer { stampMemory.deallocate() }
        if let image = a.image {
            switch image {
            case let .rgba(data, width, height, stride):
                guard stride >= 0, data.count >= stride * max(height - 1, 0) + width * 4 else {
                    throw argumentError("the pixels are fewer than width, height and stride say")
                }
                stamp.rgba = UnsafePointer(copy(data).assumingMemoryBound(to: UInt8.self))
                stamp.width = try cInt(width, "width")
                stamp.height = try cInt(height, "height")
                stamp.stride = stride
            case let .jpeg(data):
                stamp.jpeg = UnsafeRawPointer(copy(data))
                stamp.jpeg_size = data.count
            }
            stampMemory.initialize(to: stamp)
            o.image = UnsafePointer(stampMemory)
        }
        switch options.pages {
        case .one: break
        case .all: o.page_count = -1
        case .newPage: o.new_page = 1
        case let .list(list):
            let ints = list.map { Int32(clamping: $0) }
            let p = copy(ints.withUnsafeBytes { Data($0) })
            o.pages = UnsafePointer(p.assumingMemoryBound(to: Int32.self))
            o.page_count = try cInt(list.count, "pages")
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
        var out: OpaquePointer?
        try options.certificate.withUnsafeBytes { cert in
            o.certificate = cert.baseAddress
            o.certificate_size = cert.count
            try pointers.withUnsafeBufferPointer { pp in
                try sizes.withUnsafeBufferPointer { sp in
                    o.chain = pp.count > 0 ? pp.baseAddress : nil
                    o.chain_sizes = sp.count > 0 ? sp.baseAddress : nil
                    try withOptionalCString(options.field) { field in
                        try withOptionalCString(options.reason) { reason in
                            try withOptionalCString(options.location) { location in
                                try withOptionalCString(options.contactInfo) { contact in
                                    o.field = field
                                    o.reason = reason
                                    o.location = location
                                    o.contact_info = contact
                                    try withOptionalCString(options.tsaPolicy) { policy in
                                        o.tsa_policy = policy
                                        try check(lp_document_sign_prepare(d, &o, &out))
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        guard let out else { throw argumentError("no session") }
        return SigningSession(out)
    }
}

extension Document {
    /// Prepares a document time-stamp (PAdES B-LTA) in an invisible field: send `timestampRequest`, give the reply
    /// to `setTimestamp`, then `write`. Same conditions as `prepareSignature`.
    public func prepareTimestamp(field: String? = nil, digest: SignatureDigest = .sha256, reserve: Int = 0,
                                 policy: String? = nil) throws -> SigningSession {
        let d = try handle.get()
        var o = lp_timestamp_options()
        lp_timestamp_options_init(&o)
        o.digest = digest.rawValue
        o.reserve = max(reserve, 0)
        var out: OpaquePointer?
        try withOptionalCString(field) { f in
            try withOptionalCString(policy) { p in
                o.field = f
                o.policy = p
                try check(lp_document_timestamp_prepare(d, &o, &out))
            }
        }
        guard let out else { throw argumentError("no session") }
        return SigningSession(out)
    }

    /// What the signatures need for a validation without the network (PAdES B-LT); see `ValidationData`.
    public func validationData() throws -> ValidationData {
        var out: OpaquePointer?
        try check(lp_document_validation_begin(try handle.get(), &out))
        guard let out else { throw argumentError("no validation data") }
        return ValidationData(out)
    }
}

/// Something a signature's certificates need before the store is complete.
public struct ValidationNeed: Sendable, Equatable {
    public enum Kind: Int32, Sendable { case issuer = 0, revocation = 1 }
    public var kind: Kind
    /// Index into `ValidationData.certificates`.
    public var certificate: Int
    /// Its subject's common name.
    public var subject: String
    /// `.revocation`: its OCSP responder and first CRL distribution point; nil when none.
    public var ocspURL: String?
    public var crlURL: String?
    /// `.issuer`: where the issuer's certificate can be fetched; nil when unknown.
    public var issuerURL: String?
}

/// Validation data gathered for a document (PAdES B-LT): fetch what `needs` lists (an issuer from its URL, an OCSP
/// response by POSTing `request(for:)` to the responder, a CRL from its URL), give each answer to `add`, then
/// `apply` the store to the document and save it (an incremental update, the signatures stay intact).
/// Responses' own signatures are not checked here.
public final class ValidationData: @unchecked Sendable {
    let pointer: OpaquePointer

    init(_ p: OpaquePointer) { pointer = p }
    deinit { lp_validation_close(pointer) }

    /// Certificates known: from the signatures, their time-stamps, the store already in the file, what was added.
    public var certificates: [Data] {
        (0..<lp_validation_certificate_count(pointer)).map { i in
            let n = lp_validation_certificate(pointer, i, nil, 0)
            var d = Data(count: Int(max(n, 0)))
            d.withUnsafeMutableBytes { _ = lp_validation_certificate(pointer, i, $0.baseAddress, $0.count) }
            return d
        }
    }

    public var needs: [ValidationNeed] {
        (0..<lp_validation_need_count(pointer)).compactMap { i in
            var n = lp_validation_need()
            lp_validation_need_init(&n)
            guard lp_validation_get_need(pointer, i, &n) == LP_OK else { return nil }
            func text<T>(_ t: T) -> String {
                withUnsafeBytes(of: t) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
            }
            func url<T>(_ t: T) -> String? { let s = text(t); return s.isEmpty ? nil : s }
            return ValidationNeed(kind: ValidationNeed.Kind(rawValue: n.kind) ?? .revocation, certificate: Int(n.certificate),
                                  subject: text(n.subject), ocspURL: url(n.ocsp_url), crlURL: url(n.crl_url),
                                  issuerURL: url(n.issuer_url))
        }
    }

    /// The OCSP request (application/ocsp-request) for the revocation need at `index` in `needs`; nil when its
    /// issuer is not known.
    public func request(for index: Int) -> Data? {
        guard let i = Int32(exactly: index) else { return nil }
        let n = lp_validation_request(pointer, i, nil, 0)
        guard n >= 0 else { return nil }
        var d = Data(count: Int(n))
        d.withUnsafeMutableBytes { _ = lp_validation_request(pointer, i, $0.baseAddress, $0.count) }
        return d
    }

    /// An answer: a certificate (DER or PEM), an OCSP response or a CRL. `.format` when it is none of them,
    /// `.argument` when it answers nothing needed.
    public func add(_ answer: Data) throws {
        try answer.withUnsafeBytes { try check(lp_validation_add(pointer, $0.baseAddress, $0.count)) }
    }

    /// Adds the store (/DSS) to `document` as an edit; `.argument` when there is nothing to add.
    public func apply(to document: Document) throws {
        try check(lp_validation_apply(pointer, try document.handle.get()))
    }
}
