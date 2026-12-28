// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** The kind of a digital signature. */
enum class SignatureKind {
    APPROVAL,

    /** DocMDP: limits what later revisions may change. */
    CERTIFICATION,

    /** /Perms /UR3: enables features in some viewers. */
    USAGE_RIGHTS,

    /** A document time stamp. */
    TIMESTAMP,
}

/** Where a signature was found. */
enum class SignatureSource {
    /** A signature field of the form. */
    FIELD,

    /** A signature widget on a page that the form does not list. */
    PAGE,

    /** Only in the catalog's /Perms. */
    PERMS,
}

/** Whether what changed after a signature is permitted. */
enum class SignatureVerdict {
    /** Nothing changed after it, or it signs no revision. */
    UNCHANGED,

    /** Only what its kind, or the document's certification, permits. */
    CHANGED_ALLOWED,
    CHANGED_NOT_ALLOWED,
}

/**
 * A place where a signature appears.
 *
 * @property page from 0; null when not found
 * @property visible a non-empty rectangle, not hidden
 */
data class SignatureWidget(
    val page: Int?,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val visible: Boolean,
)

/**
 * A digital signature, as data. Absent strings are "".
 *
 * @property fieldName fully qualified; "" for /Perms
 * @property isSigned the field has a signature value
 * @property signer /Name, else the common name of the signing certificate
 * @property time /M as written, else the CMS signing time as "D:YYYYMMDDHHmmSSZ"
 * @property filter e.g. "Adobe.PPKLite"
 * @property subFilter e.g. "adbe.pkcs7.detached", "ETSI.CAdES.detached"
 * @property mdpLevel certification: 1 no changes, 2 form filling and signing, 3 also annotations; 0 otherwise
 * @property revision from 0: the revision the byte range ends with; null when none
 * @property byteRangeOk two ranges from the file start around the /Contents string
 * @property coversRevision [byteRangeOk] and it ends where a revision ends
 * @property changes what revisions after the signed one changed: [CHANGED_FORM], [CHANGED_ANNOTATIONS],
 *   [CHANGED_SIGNATURES], [CHANGED_DSS], [CHANGED_CONTENT], [CHANGED_OTHER]
 */
data class Signature(
    val kind: SignatureKind,
    val source: SignatureSource,
    val fieldName: String,
    val isSigned: Boolean,
    val signer: String,
    val time: String,
    val reason: String,
    val location: String,
    val contact: String,
    val filter: String,
    val subFilter: String,
    val mdpLevel: Int,
    val revision: Int?,
    val byteRangeOk: Boolean,
    val coversRevision: Boolean,
    val changes: Int,
    val verdict: SignatureVerdict,
    val widgets: List<SignatureWidget>,
    /** The certificates the signature embeds, DER, the signer's first (see [CertificateInfo.of]). */
    val certificates: List<ByteArray> = emptyList(),
    /** Its CMS holds a signature time-stamp (PAdES B-T). */
    val timestamped: Boolean = false,
    /** The bytes its byte range covers still have the digest it signed. */
    val digest: CheckResult = CheckResult.NOT_DONE,
    /**
     * Its value verifies with the public key of the signer's certificate (RSA PKCS#1 v1.5, RSA-PSS, ECDSA
     * P-256/P-384/P-521). Whether that certificate is trusted is not checked.
     */
    val value: CheckResult = CheckResult.NOT_DONE,
    /** The signing-certificate attribute names that certificate; [CheckResult.NOT_DONE] when it has none. */
    val signingCertificate: CheckResult = CheckResult.NOT_DONE,
) {
    companion object {
        /** Field values, fields added or removed. */
        const val CHANGED_FORM = 1

        /** Annotations other than form widgets. */
        const val CHANGED_ANNOTATIONS = 2

        /** Signature fields, their values and appearances. */
        const val CHANGED_SIGNATURES = 4

        /** Validation data (document security store). */
        const val CHANGED_DSS = 8

        /** Page contents, resources, sizes or the page tree. */
        const val CHANGED_CONTENT = 16
        const val CHANGED_OTHER = 32
    }
}

/** The outcome of a check of a signature. */
enum class CheckResult {
    /** What the check needs is missing, or uses an algorithm not handled. */
    NOT_DONE,
    PASSED,
    FAILED,
}

/**
 * The digital signatures of a document.
 *
 * @property revisionCount 1 plus the incremental updates; 0 when they could not be read
 * @property signatures ordered by the revision they sign; unsigned fields last
 */
data class SignatureReport(val revisionCount: Int, val signatures: List<Signature>)

internal fun Packed.signatureReport(): SignatureReport {
    val revisionCount = int()
    val signatures = list {
        val kind = SignatureKind.entries.getOrElse(int()) { SignatureKind.APPROVAL }
        val source = SignatureSource.entries.getOrElse(int()) { SignatureSource.FIELD }
        val fieldName = string()
        val isSigned = bool()
        val signer = string()
        val time = string()
        val reason = string()
        val location = string()
        val contact = string()
        val filter = string()
        val subFilter = string()
        val mdpLevel = int()
        val revision = int().takeIf { it >= 0 }
        val byteRangeOk = bool()
        val coversRevision = bool()
        val changes = int()
        val verdict = SignatureVerdict.entries.getOrElse(int()) { SignatureVerdict.UNCHANGED }
        val widgets = list {
            val page = int().takeIf { it >= 0 }
            val visible = bool()
            SignatureWidget(page, double(), double(), double(), double(), visible)
        }
        val timestamped = bool()
        val check = { CheckResult.entries.getOrElse(int()) { CheckResult.NOT_DONE } }
        val digest = check()
        val value = check()
        val signingCertificate = check()
        Signature(
            kind, source, fieldName, isSigned, signer, time, reason, location, contact, filter, subFilter, mdpLevel,
            revision, byteRangeOk, coversRevision, changes, verdict, widgets, timestamped = timestamped,
            digest = digest, value = value, signingCertificate = signingCertificate,
        )
    }
    return SignatureReport(revisionCount, signatures)
}
