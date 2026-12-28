// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** The digest a signature is made with. */
enum class SignatureDigest { SHA256, SHA384, SHA512 }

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
    val handle = withHandle {
        Native.signPrepare(
            it, o.certificate, o.chain.toTypedArray(), o.keyType.ordinal, o.digest.ordinal, o.field?.cString(), o.page,
            o.rect, o.reason?.cString(), o.location?.cString(), o.contactInfo?.cString(), o.time, o.reserve,
            o.policy.ordinal,
        )
    }
    return SigningSession(handle)
}
