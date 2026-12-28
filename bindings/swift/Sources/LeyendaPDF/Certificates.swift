// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// What a certificate says about its holder.
import CLeyendaPDF
import Foundation

/// Key usages (RFC 5280).
public struct KeyUsage: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let digitalSignature = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_DIGITAL_SIGNATURE))
    public static let nonRepudiation = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_NON_REPUDIATION))
    public static let keyEncipherment = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_KEY_ENCIPHERMENT))
    public static let dataEncipherment = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_DATA_ENCIPHERMENT))
    public static let keyAgreement = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_KEY_AGREEMENT))
    public static let keyCertSign = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_KEY_CERT_SIGN))
    public static let crlSign = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_CRL_SIGN))
    public static let encipherOnly = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_ENCIPHER_ONLY))
    public static let decipherOnly = KeyUsage(rawValue: UInt32(LP_KEY_USAGE_DECIPHER_ONLY))
}

/// Qualified certificate types (EU).
public struct QualifiedType: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let eSign = QualifiedType(rawValue: UInt32(LP_QC_ESIGN))
    public static let eSeal = QualifiedType(rawValue: UInt32(LP_QC_ESEAL))
    public static let web = QualifiedType(rawValue: UInt32(LP_QC_WEB))
}

/// A certificate profile.
public enum CertificateProfile: Int, Sendable {
    case none = 0
    /// Spanish public sector: a public employee.
    case publicEmployee = 1
    /// An electronic seal (Spanish public sector, or qualified type eSeal).
    case seal = 2
    /// A website or electronic office.
    case website = 3
}

/// What a certificate says about its holder, as a person reads it. Strings are "" when absent.
public struct CertificateInfo: Sendable, Equatable {
    /// RFC 4514: "CN=..., O=..., C=...".
    public var subject: String
    public var issuer: String
    public var commonName: String
    public var issuerCommonName: String
    public var givenName: String
    public var surnames: String
    /// The holder's tax or personal number (a Spanish NIF/NIE, for example), without its "IDCES-" style prefix.
    public var taxId: String
    public var organization: String
    /// The organisation's identifier, without its "VATES-" style prefix.
    public var organizationId: String
    public var email: String
    /// Hexadecimal.
    public var serial: String
    public var notBefore: Date
    public var notAfter: Date
    /// nil when the certificate does not say.
    public var keyUsage: KeyUsage?
    public var isCA: Bool
    public var selfSigned: Bool
    /// nil for other keys.
    public var keyType: SignatureKeyType?
    /// RSA modulus or EC curve size; 0 when not known.
    public var keyBits: Int
    /// A qualified certificate (EU).
    public var qualified: Bool
    /// Its key is on a qualified signature creation device.
    public var qscd: Bool
    public var qualifiedTypes: QualifiedType
    public var profile: CertificateProfile

    /// Reads a certificate, DER or PEM.
    public init(certificate: Data) throws {
        var c: OpaquePointer?
        try certificate.withUnsafeBytes { try check(lp_certificate_open($0.baseAddress, $0.count, &c)) }
        defer { lp_certificate_close(c) }
        var i = lp_certificate_info()
        lp_certificate_info_init(&i)
        try check(lp_certificate_get_info(c, &i))
        subject = string(i.subject)
        issuer = string(i.issuer)
        commonName = string(i.common_name)
        issuerCommonName = string(i.issuer_common_name)
        givenName = string(i.given_name)
        surnames = string(i.surnames)
        taxId = string(i.tax_id)
        organization = string(i.organization)
        organizationId = string(i.organization_id)
        email = string(i.email)
        serial = string(i.serial)
        notBefore = Date(timeIntervalSince1970: TimeInterval(i.not_before))
        notAfter = Date(timeIntervalSince1970: TimeInterval(i.not_after))
        keyUsage = i.has_key_usage != 0 ? KeyUsage(rawValue: i.key_usage) : nil
        isCA = i.is_ca != 0
        selfSigned = i.self_signed != 0
        keyType = i.key_type < 0 ? nil : SignatureKeyType(rawValue: i.key_type)
        keyBits = Int(i.key_bits)
        qualified = i.qualified != 0
        qscd = i.qscd != 0
        qualifiedTypes = QualifiedType(rawValue: i.qc_types)
        profile = CertificateProfile(rawValue: Int(i.profile.rawValue)) ?? .none
    }
}
