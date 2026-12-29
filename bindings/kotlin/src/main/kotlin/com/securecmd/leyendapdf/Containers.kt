// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** ASiC-S signs one data object; ASiC-E signs manifests that list data objects. */
enum class ContainerKind { SIMPLE, EXTENDED }

enum class ContainerSignatureFormat {
    /** A CMS signature file (.p7s). */
    CADES,

    /** A time-stamp token file (.tst). */
    TIMESTAMP,

    /** An XML signature, listed but not checked. */
    XADES,

    /** An evidence record (RFC 4998 or RFC 6283), listed but not checked. */
    EVIDENCE_RECORD,
}

/** What a signature holds; each level needs the ones before it. */
enum class ContainerSignatureLevel {
    /** No signing-certificate attribute, or not CAdES. */
    NONE,
    BASELINE_B,

    /** A signature time-stamp. */
    BASELINE_T,

    /** Revocation values. */
    BASELINE_LT,

    /** An archive time-stamp: the attribute, or an archive manifest over the signature. */
    BASELINE_LTA,
}

/**
 * A file of the container outside META-INF.
 *
 * @property name its path in the container
 * @property mimeType as a manifest gives it, else from the name's extension; "" when unknown
 * @property signatureCount signatures that cover it
 */
class ContainerObject(val name: String, val mimeType: String, val data: ByteArray, val signatureCount: Int)

/**
 * A signature file of the container and its checks (not whether its certificate is trusted, in force or revoked).
 *
 * @property name its file, e.g. "META-INF/signature.p7s"
 * @property manifest the manifest it signs (ASiC-E); null when none
 * @property counterSignatureOf a counter-signature: the signature whose value it signs (its digest check is over that
 *   value); null otherwise
 * @property covers the data objects it covers, by index in [SignatureContainer.objects]; none for a counter-signature
 * @property certificates the certificates it embeds, DER, the signer's first (see [CertificateInfo.of])
 * @property signer the common name of the signer's certificate (the authority's for a token)
 * @property signingTime seconds since 1970 UTC: the signing-time attribute, or a token's time; null when none
 * @property digestAlgorithm "SHA-256", "SHA-384"...; "" when not known
 * @property timestampTime seconds since 1970 UTC of its signature time-stamp token; null without one
 * @property timestamp that token's imprint is the digest of the signature value, and its own signature verifies
 * @property digest the digest it signs (a token's imprint) is that of what it signs: the data object or its manifest
 * @property value its value verifies with the public key of the signer's certificate
 * @property signingCertificate the signing-certificate attribute names that certificate
 * @property references ASiC-E: each reference of its manifest has the digest of its file
 * @property problems why checks failed or were not done; "" when none
 */
class ContainerSignature(
    val name: String,
    val format: ContainerSignatureFormat,
    val manifest: Int?,
    val counterSignatureOf: Int?,
    val covers: List<Int>,
    val certificates: List<ByteArray>,
    val signer: String,
    val signingTime: Long?,
    val digestAlgorithm: String,
    val level: ContainerSignatureLevel,
    val timestampTime: Long?,
    val timestamp: CheckResult,
    val digest: CheckResult,
    val value: CheckResult,
    val signingCertificate: CheckResult,
    val references: CheckResult,
    val problems: String,
)

/**
 * A reference of a manifest to a file of the container.
 *
 * @property dataObject the data object it names; null for files in META-INF or missing ones
 * @property found the container has the file it names
 * @property digest the digest given is that of the file
 */
data class ContainerReference(
    val uri: String,
    val mimeType: String,
    val dataObject: Int?,
    val found: Boolean,
    val rootfile: Boolean,
    val digest: CheckResult,
)

/**
 * A manifest of an ASiC-E container.
 *
 * @property isArchive an ASiCArchiveManifest
 * @property isEvidenceRecord an ASiCEvidenceRecordManifest: [signatureName] is an evidence record
 * @property signatureName the file its SigReference names
 * @property signature that file's signature; null when the container lacks it
 * @property referencesCheck each reference names a file of the container with the digest given
 */
data class ContainerManifest(
    val name: String,
    val isArchive: Boolean,
    val isEvidenceRecord: Boolean,
    val signatureName: String,
    val signature: Int?,
    val references: List<ContainerReference>,
    val referencesCheck: CheckResult,
    val problems: String,
)

/**
 * An associated signature container (ETSI EN 319 162-1), read and checked ([Context.openContainer]). A PDF inside
 * opens with [Context.open] on the data of [mainObject].
 *
 * @property mimeType the mimetype entry; "" without one
 * @property mainObject the data object to show: the single object of ASiC-S, else the root file a manifest names,
 *   else the first PDF, else the only object; null when none
 * @property problems what does not conform in the container itself; "" when nothing
 */
class SignatureContainer internal constructor(
    val kind: ContainerKind,
    val mimeType: String,
    val objects: List<ContainerObject>,
    val signatures: List<ContainerSignature>,
    val manifests: List<ContainerManifest>,
    val mainObject: Int?,
    val problems: String,
)

internal fun readContainer(handle: Long): SignatureContainer {
    val blobs = Native.asicBlobs(handle)
    var at = 0
    val p = Native.asicInfo(handle)
    val check = { CheckResult.entries.getOrElse(p.int()) { CheckResult.NOT_DONE } }
    val kind = ContainerKind.entries.getOrElse(p.int()) { ContainerKind.EXTENDED }
    val mimeType = p.string()
    val mainObject = p.int().takeIf { it >= 0 }
    val problems = p.string()
    val objects = p.list {
        val name = string()
        val mime = string()
        ContainerObject(name, mime, blobs[at++] ?: ByteArray(0), int())
    }
    val signatures = p.list {
        val name = string()
        val format = ContainerSignatureFormat.entries.getOrElse(int()) { ContainerSignatureFormat.CADES }
        val manifest = int().takeIf { it >= 0 }
        val counterSignatureOf = int().takeIf { it >= 0 }
        val signer = string()
        val hasTime = bool()
        val time = long()
        val digestAlgorithm = string()
        val level = ContainerSignatureLevel.entries.getOrElse(int()) { ContainerSignatureLevel.NONE }
        val timestamped = bool()
        val timestampTime = long()
        val timestamp = check()
        val digest = check()
        val value = check()
        val signingCertificate = check()
        val references = check()
        val sigProblems = string()
        val covers = list { int() }
        val certificates = mutableListOf<ByteArray>()
        while (at < blobs.size && blobs[at] != null) certificates.add(blobs[at++]!!)
        ++at
        ContainerSignature(
            name, format, manifest, counterSignatureOf, covers, certificates, signer, time.takeIf { hasTime },
            digestAlgorithm, level, timestampTime.takeIf { timestamped }, timestamp, digest, value, signingCertificate,
            references, sigProblems,
        )
    }
    val manifests = p.list {
        val name = string()
        val isArchive = bool()
        val isEvidenceRecord = bool()
        val signatureName = string()
        val signature = int().takeIf { it >= 0 }
        val referencesCheck = check()
        val manifestProblems = string()
        val refs = list {
            val uri = string()
            val mime = string()
            val obj = int().takeIf { it >= 0 }
            val found = bool()
            val rootfile = bool()
            ContainerReference(uri, mime, obj, found, rootfile, check())
        }
        ContainerManifest(
            name, isArchive, isEvidenceRecord, signatureName, signature, refs, referencesCheck, manifestProblems,
        )
    }
    return SignatureContainer(kind, mimeType, objects, signatures, manifests, mainObject, problems)
}
