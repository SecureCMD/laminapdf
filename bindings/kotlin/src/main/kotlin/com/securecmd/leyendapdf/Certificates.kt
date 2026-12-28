// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** A certificate profile. */
enum class CertificateProfile {
    NONE,

    /** Spanish public sector: a public employee. */
    PUBLIC_EMPLOYEE,

    /** An electronic seal (Spanish public sector, or qualified type eSeal). */
    SEAL,

    /** A website or electronic office. */
    WEBSITE,
}

/**
 * What a certificate says about its holder, as a person reads it. Strings are "" when absent.
 *
 * @property subject RFC 4514: "CN=..., O=..., C=..."
 * @property taxId the holder's tax or personal number (a Spanish NIF/NIE, for example), without its "IDCES-" style
 *   prefix
 * @property organizationId the organisation's identifier, without its "VATES-" style prefix
 * @property serial hexadecimal
 * @property notBefore seconds since 1970 UTC
 * @property keyUsage [KEY_USAGE_DIGITAL_SIGNATURE] and the other bits; null when the certificate does not say
 * @property keyType null for other keys
 * @property keyBits RSA modulus or EC curve size; 0 when not known
 * @property qualified a qualified certificate (EU)
 * @property qscd its key is on a qualified signature creation device
 * @property qualifiedTypes [QC_ESIGN], [QC_ESEAL], [QC_WEB]
 */
data class CertificateInfo(
    val subject: String,
    val issuer: String,
    val commonName: String,
    val issuerCommonName: String,
    val givenName: String,
    val surnames: String,
    val taxId: String,
    val organization: String,
    val organizationId: String,
    val email: String,
    val serial: String,
    val notBefore: Long,
    val notAfter: Long,
    val keyUsage: Int?,
    val isCa: Boolean,
    val selfSigned: Boolean,
    val keyType: SignatureKeyType?,
    val keyBits: Int,
    val qualified: Boolean,
    val qscd: Boolean,
    val qualifiedTypes: Int,
    val profile: CertificateProfile,
) {
    companion object {
        const val KEY_USAGE_DIGITAL_SIGNATURE = 1
        const val KEY_USAGE_NON_REPUDIATION = 2
        const val KEY_USAGE_KEY_ENCIPHERMENT = 4
        const val KEY_USAGE_DATA_ENCIPHERMENT = 8
        const val KEY_USAGE_KEY_AGREEMENT = 16
        const val KEY_USAGE_KEY_CERT_SIGN = 32
        const val KEY_USAGE_CRL_SIGN = 64
        const val KEY_USAGE_ENCIPHER_ONLY = 128
        const val KEY_USAGE_DECIPHER_ONLY = 256
        const val QC_ESIGN = 1
        const val QC_ESEAL = 2
        const val QC_WEB = 4

        /** Reads a certificate, DER or PEM. */
        fun of(certificate: ByteArray): CertificateInfo = Native.certificateInfo(certificate).run {
            val subject = string()
            val issuer = string()
            val commonName = string()
            val issuerCommonName = string()
            val givenName = string()
            val surnames = string()
            val taxId = string()
            val organization = string()
            val organizationId = string()
            val email = string()
            val serial = string()
            val notBefore = long()
            val notAfter = long()
            val hasKeyUsage = bool()
            val keyUsage = int()
            val isCa = bool()
            val selfSigned = bool()
            val keyType = int()
            val keyBits = int()
            val qualified = bool()
            val qscd = bool()
            val qcTypes = int()
            val profile = CertificateProfile.entries.getOrElse(int()) { CertificateProfile.NONE }
            CertificateInfo(
                subject, issuer, commonName, issuerCommonName, givenName, surnames, taxId, organization,
                organizationId, email, serial, notBefore, notAfter, keyUsage.takeIf { hasKeyUsage }, isCa, selfSigned,
                SignatureKeyType.entries.getOrNull(keyType), keyBits, qualified, qscd, qcTypes, profile,
            )
        }
    }
}
