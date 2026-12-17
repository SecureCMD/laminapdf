// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.laminapdf

/**
 * Shared state for documents: worker threads, substitute fonts and the image cache. Documents opened in it keep
 * it alive until they are closed. Thread-safe.
 *
 * @param threads default threads per call; 0 = number of cores
 * @param fontDir a folder of substitutes for fonts that are not embedded; null = none
 * @param cacheBudget bytes of decoded images kept per document; 0 = keep all until [trim]
 */
class Context(threads: Int = 0, fontDir: String? = null, cacheBudget: Long = 0) :
    NativeObject(Native.contextCreate(threads, fontDir?.cString(), cacheBudget), "Context") {

    override fun destroy(handle: Long) = Native.contextDestroy(handle)

    /** Frees decoded images until each open document keeps at most targetBytes (for a memory warning). */
    fun trim(targetBytes: Long = 0) = withHandle { Native.contextTrim(it, targetBytes) }

    /** Opens a file. Throws [LaminaException] with [Status.PASSWORD] when the password is missing or wrong. */
    fun open(path: String, password: String? = null): Document = withHandle {
        Document(Native.documentOpenFile(it, path.cString(), password?.cString()))
    }

    /** Opens a document from bytes; they are copied. */
    fun open(data: ByteArray, password: String? = null): Document = withHandle {
        Document(Native.documentOpenMemory(it, data, password?.cString()))
    }
}

/** Stops calls that were given it, from any thread. */
class CancelToken : NativeObject(Native.cancelCreate(), "CancelToken") {
    override fun destroy(handle: Long) = Native.cancelDestroy(handle)

    /** Calls using the token throw [LaminaException] with [Status.CANCELLED] as soon as they notice. */
    fun fire() = withHandle { Native.cancelFire(it) }

    /** Makes the token usable again. */
    fun reset() = withHandle { Native.cancelReset(it) }
}
