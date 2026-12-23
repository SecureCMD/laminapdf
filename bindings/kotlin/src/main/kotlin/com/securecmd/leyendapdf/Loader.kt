// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** Bytes [offset] to [offset] + [length] of a file. */
data class ByteRange(val offset: Long, val length: Long)

/**
 * A document whose bytes arrive in pieces, in any order: a remote file read with range requests. The app fetches
 * the ranges in [needed] and hands them to [add]; the document opens ([open]), and each page can be loaded
 * ([Document.isPageReady]), as soon as its own bytes are in. Linearized files open with their first page in one
 * request. Until the whole file is in, document functions that read beyond one page (search, outline, forms,
 * signatures, saving…) throw [LeyendaException] with [Status.PENDING] and ask for the whole file, and loading a page
 * that is not ready throws it too. Created by [Context.loader]. Thread-safe.
 */
class Loader internal constructor(handle: Long, val length: Long) : NativeObject(handle, "Loader") {
    override fun destroy(handle: Long) = Native.loaderDestroy(handle)

    /** Bytes of the file at [offset]; any already received are ignored. */
    fun add(offset: Long, data: ByteArray, from: Int = 0, count: Int = data.size - from) =
        withHandle { Native.loaderAdd(it, offset, data, from, count) }

    /** The ranges asked for and not received yet, in file order. */
    val needed: List<ByteRange>
        get() {
            val v = withHandle { Native.loaderNeeded(it) }
            return List(v.size / 2) { ByteRange(v[2 * it], v[2 * it + 1]) }
        }

    /** Bytes received so far. */
    val received: Long
        get() = withHandle { Native.loaderReceived(it) }

    /** The whole file is in. */
    val isComplete: Boolean
        get() = received == length

    /**
     * Opens the document from the bytes received; null while more are needed ([needed]). Throws
     * [LeyendaException] as [Context.open] does. Documents keep the bytes after the loader is closed.
     */
    fun open(password: String? = null): Document? = withHandle {
        val h = Native.loaderOpen(it, password?.cString())
        if (h == 0L) null else Document(h)
    }
}
