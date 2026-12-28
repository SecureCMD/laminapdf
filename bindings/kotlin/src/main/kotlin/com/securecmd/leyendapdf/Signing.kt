// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** The digest a signature is made with. */
enum class SignatureDigest { SHA256, SHA384, SHA512 }

/** What a certification signature allows afterwards. */
enum class Certification(internal val level: Int) {
    NO_CHANGES(1),
    FORM_FILLING(2),

    /** Form filling, signing and annotations. */
    ANNOTATIONS(3),
}

/**
 * What to know before signing: certification, and whether earlier signatures still hold. Indices are those of
 * [Document.signatures]; null when none. Digests and signature values are checked against the signer's
 * certificate; whether that certificate is trusted, in force or revoked is not.
 *
 * @property maySign a further signature is allowed (not certified with no changes allowed)
 * @property mayCertify a certification signature is allowed (nothing signed yet)
 * @property digestMismatches signatures whose signed bytes no longer have the digest they signed
 * @property notAllowed signatures followed by changes they do not allow; with page content changed, a possible
 *   shadow attack
 * @property uncovered signatures whose byte range does not end where a revision ends
 * @property valueFailures signatures whose value does not verify with the signer's certificate
 * @property valuesUnchecked signatures whose value could not be checked (no certificate, an algorithm not handled)
 */
data class SigningCheck(
    val certified: Certification?,
    val maySign: Boolean,
    val mayCertify: Boolean,
    val signedCount: Int,
    val digestMismatches: Int,
    val firstDigestMismatch: Int?,
    val unchecked: Int,
    val notAllowed: Int,
    val firstNotAllowed: Int?,
    val contentChanged: Int,
    val firstContentChanged: Int?,
    val uncovered: Int,
    val firstUncovered: Int?,
    val valueFailures: Int = 0,
    val firstValueFailure: Int? = null,
    val valuesUnchecked: Int = 0,
)

/** What to know before signing (see [SigningCheck]). */
fun Document.signingCheck(): SigningCheck {
    val v = withHandle { Native.signCheck(it) }
    val idx = { i: Int -> v[i].takeIf { it >= 0 } }
    return SigningCheck(
        Certification.entries.firstOrNull { it.level == v[0] }, v[1] != 0, v[2] != 0, v[3], v[4], idx(5), v[6], v[7],
        idx(8), v[9], idx(10), v[11], idx(12), v[13], idx(14), v[15],
    )
}

/** A signature policy. */
enum class SignaturePolicy {
    NONE,

    /** The Spanish government's AGE policy v1.9 (OID 2.16.724.1.3.1.1.2.1.9). */
    AGE_1_9,
}

/** The signer's key type. */
enum class SignatureKeyType {
    /** RSA PKCS#1 v1.5. */
    RSA,

    /** RSASSA-PSS, MGF1 and salt with the signature's digest. */
    RSA_PSS,

    ECDSA,
}

/**
 * What a visible signature shows (a new field with a rectangle, or an existing field's widgets). [text] is a
 * template: $$SUBJECTCN$$, $$ISSUERCN$$, $$CERTSERIAL$$, $$GIVENNAME$$, $$SURNAME$$, $$ORGANIZATION$$, $$TAXID$$,
 * $$REASON$$, $$LOCATION$$, $$CONTACT$$, $$SIGNDATE=pattern$$ (yyyy MM dd HH hh mm ss a XXX Z, 'text'); "\n" breaks
 * lines; null: the subject's name and the date; "": no text. [fontSize] 0: the largest up to 12 that fits. [font]: a
 * TrueType font embedded as a subset (null: the context's Liberation Sans, else Helvetica). [image] is drawn under
 * the text, fitted and centred. [rotation]: 0, 90, 180 or 270 degrees clockwise. [utcOffsetMinutes] for dates shown.
 * [maskTaxIds]: Spanish DNI/NIE numbers shown as ***4567**.
 */
class SignatureAppearance(
    val text: String? = null,
    val fontSize: Float = 0f,
    val textColor: Rgb = Rgb(0f, 0f, 0f),
    val font: ByteArray? = null,
    val image: StampImage? = null,
    val rotation: Int = 0,
    val utcOffsetMinutes: Int = 0,
    val maskTaxIds: Boolean = false,
)

/** The pages a new signature field's widgets go on. */
sealed class SignaturePages {
    /** The page of [SigningOptions.page]. */
    object One : SignaturePages()

    /** These pages, one field with a widget on each. */
    class List(val pages: IntArray) : SignaturePages()

    object All : SignaturePages()

    /** A blank page like the last, appended. */
    object NewPage : SignaturePages()
}

/**
 * What a signature is made with and where it goes: [certificate] is the signer's (DER) and [chain] the further
 * certificates to embed. [field] names an unsigned signature field, or a new field when none has that name; null
 * makes a new field "Signature1" (or the next number free). A new field's widget goes on [page] in [rect]
 * (x0, y0, x1, y1 in page space; null: invisible). [time] is the signing time in seconds since 1970 UTC (0: now);
 * [reserve] the bytes kept for the signature (0: enough for it and a time-stamp). With a [policy] the reason is left
 * out of the signature.
 */
class SigningOptions(
    val certificate: ByteArray,
    val keyType: SignatureKeyType,
    val chain: List<ByteArray> = emptyList(),
    val digest: SignatureDigest = SignatureDigest.SHA256,
    val field: String? = null,
    val page: Int = 0,
    val rect: FloatArray? = null,
    val reason: String? = null,
    val location: String? = null,
    val contactInfo: String? = null,
    val time: Long = 0,
    val reserve: Long = 0,
    val policy: SignaturePolicy = SignaturePolicy.NONE,
    /** A certification signature (only as the document's first); null: an approval signature. */
    val certify: Certification? = null,
    val appearance: SignatureAppearance = SignatureAppearance(),
    val pages: SignaturePages = SignaturePages.One,
    /** The time-stamp policy OID to ask for in [SigningSession.timestampRequest]. */
    val tsaPolicy: String? = null,
)

/**
 * A signature in progress (PAdES baseline B-B): the document prepared with room for it and the bytes to be signed,
 * signed wherever the key is. It can be stored ([stored]) and resumed ([SigningSession.load]) in another process,
 * as long as the file stays the same.
 */
class SigningSession internal constructor(handle: Long) : NativeObject(handle, "SigningSession") {
    override fun destroy(handle: Long) = Native.signSessionClose(handle)

    private fun data(what: Int): ByteArray? = withHandle { Native.signSessionData(it, what) }

    /** The DER signed attributes: the message to sign as it is. */
    val signedAttributes: ByteArray get() = data(0) ?: ByteArray(0)

    /** Their digest, for keys that sign a digest. */
    val digest: ByteArray get() = data(1) ?: ByteArray(0)

    /** The digest in a DigestInfo, for raw RSA PKCS#1 v1.5 keys; null for other keys. */
    val digestInfo: ByteArray? get() = data(2)

    /** The session, to store and resume. */
    val stored: ByteArray get() = data(3) ?: ByteArray(0)

    /** The CMS signature, once the signature value is set. */
    val signature: ByteArray? get() = data(4)

    /**
     * An RFC 3161 request (application/timestamp-query) for a time-stamping authority: over the signature value
     * once set (PAdES B-T), or for a document time-stamp over the document; null before the signature value.
     */
    val timestampRequest: ByteArray? get() = data(5)

    /**
     * The authority's reply (or the token alone): the signature's time-stamp, or the document time-stamp.
     * [Status.ARGUMENT] when it is refused or does not answer the request; the token's signature is not checked.
     */
    fun setTimestamp(reply: ByteArray) = withHandle { Native.signSessionSetTimestamp(it, reply) }

    /**
     * The signature value of the signed attributes. [rawEcdsa]: an ECDSA signature given as r and s, as key stores
     * return it, not in DER.
     */
    fun setSignature(value: ByteArray, rawEcdsa: Boolean = false) =
        withHandle { Native.signSessionSetSignature(it, value, rawEcdsa) }

    /**
     * Writes the signed file to [path], [document] standing for the file prepared: appended in place when it is the
     * document's file, otherwise the whole file. When [document] is the one prepared and was not edited since, it
     * then stands for the file written; otherwise open the file written to see the signature.
     */
    fun write(document: Document, path: String) {
        val p = path.cString()
        withHandle { h -> document.withHandle { d -> Native.signSessionWrite(h, d, p) } }
    }

    companion object {
        /** A session stored before. */
        fun load(stored: ByteArray): SigningSession = SigningSession(Native.signSessionLoad(stored))
    }
}

/**
 * Prepares a signature: the document must have no unsaved edits, and stays as it is until the session writes the
 * signed file. Encrypted documents are not signed ([Status.UNSUPPORTED]).
 */
fun Document.prepareSignature(options: SigningOptions): SigningSession {
    val o = options
    val a = o.appearance
    val rgba = a.image as? StampImage.Rgba
    val jpeg = a.image as? StampImage.Jpeg
    val pages = o.pages
    val ints = intArrayOf(
        a.rotation, a.utcOffsetMinutes, if (a.maskTaxIds) 1 else 0, if (pages is SignaturePages.NewPage) 1 else 0,
        if (pages is SignaturePages.All) -1 else 0,
    )
    val handle = withHandle {
        Native.signPrepare(
            it, o.certificate, o.chain.toTypedArray(), o.keyType.ordinal, o.digest.ordinal, o.field?.cString(), o.page,
            o.rect, o.reason?.cString(), o.location?.cString(), o.contactInfo?.cString(), o.time, o.reserve,
            o.policy.ordinal, o.certify?.level ?: 0, a.text?.cString(),
            floatArrayOf(a.fontSize, a.textColor.r, a.textColor.g, a.textColor.b), a.font, rgba?.pixels,
            intArrayOf(rgba?.width ?: 0, rgba?.height ?: 0, rgba?.stride ?: 0), jpeg?.bytes, ints,
            (pages as? SignaturePages.List)?.pages, o.tsaPolicy?.cString(),
        )
    }
    return SigningSession(handle)
}

/**
 * Prepares a document time-stamp (PAdES B-LTA) in an invisible field: send [SigningSession.timestampRequest], give
 * the reply to [SigningSession.setTimestamp], then [SigningSession.write]. Same conditions as [prepareSignature].
 */
fun Document.prepareTimestamp(
    field: String? = null, digest: SignatureDigest = SignatureDigest.SHA256, reserve: Long = 0, policy: String? = null,
): SigningSession =
    SigningSession(withHandle { Native.timestampPrepare(it, field?.cString(), digest.ordinal, reserve, policy?.cString()) })

/** What the signatures need for a validation without the network (PAdES B-LT); see [ValidationData]. */
fun Document.validationData(): ValidationData = ValidationData(withHandle { Native.validationBegin(it) })

/**
 * Something a signature's certificates need: [Kind.ISSUER] an issuer not in the file ([issuerUrl] where it can be
 * fetched), or [Kind.REVOCATION] its status ([ocspUrl], [crlUrl]); [certificate] indexes
 * [ValidationData.certificates]. URLs are null when unknown.
 */
data class ValidationNeed(
    val kind: Kind, val certificate: Int, val subject: String, val ocspUrl: String?, val crlUrl: String?,
    val issuerUrl: String?,
) {
    enum class Kind { ISSUER, REVOCATION }
}

/**
 * Validation data gathered for a document (PAdES B-LT): fetch what [needs] lists (an issuer from its URL, an OCSP
 * response by POSTing [request] to the responder, a CRL from its URL), give each answer to [add], then [apply] the
 * store to the document and save it (an incremental update: the signatures stay intact). Responses' own
 * signatures are not checked here.
 */
class ValidationData internal constructor(handle: Long) : NativeObject(handle, "ValidationData") {
    override fun destroy(handle: Long) = Native.validationClose(handle)

    /** Certificates known: from the signatures, their time-stamps, the store already in the file, what was added. */
    val certificates: List<ByteArray> get() = withHandle { Native.validationCertificates(it).toList() }

    val needs: List<ValidationNeed>
        get() = withHandle { h ->
            (0 until Native.validationNeedCount(h)).map { i ->
                val p = Native.validationNeed(h, i)
                val kind = if (p.int() == 0) ValidationNeed.Kind.ISSUER else ValidationNeed.Kind.REVOCATION
                val cert = p.int()
                val subject = p.string()
                ValidationNeed(kind, cert, subject, p.string().ifEmpty { null }, p.string().ifEmpty { null },
                    p.string().ifEmpty { null })
            }
        }

    /** The OCSP request (application/ocsp-request) for the revocation need at [index]; null when its issuer is not known. */
    fun request(index: Int): ByteArray? = withHandle { Native.validationRequest(it, index) }

    /**
     * An answer: a certificate (DER or PEM), an OCSP response or a CRL. [Status.FORMAT] when it is none of them,
     * [Status.ARGUMENT] when it answers nothing needed.
     */
    fun add(answer: ByteArray) = withHandle { Native.validationAdd(it, answer) }

    /** Adds the store (/DSS) to [document] as an edit; [Status.ARGUMENT] when there is nothing to add. */
    fun apply(document: Document) = withHandle { h -> document.withHandle { d -> Native.validationApply(h, d) } }
}
