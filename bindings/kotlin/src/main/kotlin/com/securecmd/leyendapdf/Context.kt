// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

import java.nio.ByteBuffer

/**
 * A source of document bytes for files that cannot be opened by path, descriptor or byte array. The whole
 * document is read when it is opened ([Context.open]).
 */
interface DocumentReader : AutoCloseable {
    /** The total number of bytes. */
    val length: Long

    /**
     * Reads bytes from [offset] into [buffer], from its position up to its limit, and returns how many were read
     * (fewer is allowed; 0 or less on error). [buffer] is valid during the call only. An exception thrown here
     * fails the opening and is thrown by [Context.open].
     */
    fun read(offset: Long, buffer: ByteBuffer): Int

    /** Called once when the reader is no longer needed, also when opening fails. Exceptions are ignored. */
    override fun close() {}
}

/**
 * Shared state for documents: worker threads, substitute fonts, the image cache and the disk cache of views.
 * Documents opened in it keep it alive until they are closed. Thread-safe.
 *
 * @param threads default threads per call; 0 = number of cores
 * @param fontDir a folder of substitutes for fonts that are not embedded; null = none
 * @param cacheBudget bytes of decoded images kept per document; 0 = keep all until [trim]
 * @param diskCacheDir a folder where views keep page images between runs, created if missing; null = none. Best
 *   in a folder the system may clear and does not back up (on Android, Context.getCacheDir())
 * @param diskCacheLimit bytes the disk cache may use; 0 = 1 GB. The least recently used images go first
 * @param systemFonts draw a font that is not embedded with the same font installed on the device when there is
 *   one, before the substitutes; off, the output is the same on every device
 */
class Context(
    threads: Int = 0,
    fontDir: String? = null,
    cacheBudget: Long = 0,
    diskCacheDir: String? = null,
    diskCacheLimit: Long = 0,
    systemFonts: Boolean = false,
) : NativeObject(
    Native.contextCreate(threads, fontDir?.cString(), cacheBudget, diskCacheDir?.cString(), diskCacheLimit, systemFonts),
    "Context",
) {

    override fun destroy(handle: Long) = Native.contextDestroy(handle)

    /** Frees decoded images until each open document keeps at most targetBytes (for a memory warning). */
    fun trim(targetBytes: Long = 0) = withHandle { Native.contextTrim(it, targetBytes) }

    /**
     * Empties the disk cache, after the writes in progress. Throws [LeyendaException] with [Status.UNSUPPORTED]
     * when the context has no disk cache.
     */
    fun clearDiskCache() = withHandle { Native.contextClearDiskCache(it) }

    /** Bytes the disk cache uses, after the writes in progress; 0 without a disk cache. */
    val diskCacheUsage: Long
        get() = withHandle { Native.contextDiskCacheUsage(it) }

    /**
     * Opens a file. Throws [LeyendaException] with [Status.PASSWORD] when the password is missing or wrong, and with
     * [Status.CANCELLED] when [cancel] fires. [progress] hears of [Stage.REPAIR] while a damaged file is rebuilt.
     */
    fun open(
        path: String,
        password: String? = null,
        cancel: CancelToken? = null,
        progress: ProgressListener? = null,
    ): Document = withHandle { h ->
        withCancel(cancel) { c ->
            Document(Native.documentOpenFile(h, path.cString(), password?.cString(), c, progress.sink()))
        }
    }

    /** Opens a document from bytes; they are copied. [cancel] and [progress] as for [open]. */
    fun open(
        data: ByteArray,
        password: String? = null,
        cancel: CancelToken? = null,
        progress: ProgressListener? = null,
    ): Document = withHandle { h ->
        withCancel(cancel) { c ->
            Document(Native.documentOpenMemory(h, data, password?.cString(), c, progress.sink()))
        }
    }

    /**
     * Reads an associated signature container (ASiC-S, ASiC-E) from bytes and checks its signatures. [nameHint], its
     * file name, tells ASiC-S from ASiC-E by the extension when there is no mimetype entry. Throws
     * [LeyendaException] with [Status.FORMAT] when it is not a ZIP archive the limits accept or not a container.
     */
    fun openContainer(data: ByteArray, nameHint: String? = null): SignatureContainer = withHandle { h ->
        val a = Native.asicOpen(h, data, nameHint?.cString())
        try {
            readContainer(a)
        } finally {
            Native.asicClose(a)
        }
    }

    /**
     * Opens a file from a POSIX file descriptor. The descriptor stays the caller's and may be closed after the call;
     * on Android, pass ParcelFileDescriptor.getFd() and close the ParcelFileDescriptor afterwards. Throws
     * [LeyendaException] with [Status.UNSUPPORTED] on Windows.
     */
    fun openFd(
        fd: Int,
        password: String? = null,
        cancel: CancelToken? = null,
        progress: ProgressListener? = null,
    ): Document = withHandle { h ->
        withCancel(cancel) { c -> Document(Native.documentOpenFd(h, fd, password?.cString(), c, progress.sink())) }
    }

    /** A [Loader] for a file of [length] bytes that arrives in pieces. */
    fun loader(length: Long): Loader = withHandle { Loader(Native.loaderCreate(it, length), length) }

    /**
     * Opens a document from [reader], read whole into memory. The reader is closed in every case. [progress] hears of
     * [Stage.READ] as the bytes are read, then as for [open].
     */
    fun open(
        reader: DocumentReader,
        password: String? = null,
        cancel: CancelToken? = null,
        progress: ProgressListener? = null,
    ): Document {
        val h: Long
        val pw: ByteArray?
        val length: Long
        try {
            pw = password?.cString()
            length = reader.length
            h = acquire()
        } catch (e: Throwable) {
            try {
                reader.close()
            } catch (_: Exception) {
            }
            throw e
        }
        try {
            return withCancel(cancel) { c ->
                Document(Native.documentOpenReader(h, reader, length, pw, c, progress.sink()))
            }
        } finally {
            release()
        }
    }
}

/** What long work is doing, for a [ProgressListener]. */
enum class Stage(val code: Int) {
    /** The document's bytes read from a [DocumentReader]: bytes. */
    READ(1),

    /** A damaged document rebuilt from its objects: bytes of the file. */
    REPAIR(2),

    /** A page's contents interpreted: stored (compressed) bytes of its content streams. */
    CONTENTS(3),
    ;

    internal companion object {
        fun of(code: Int): Stage = entries.first { it.code == code }
    }
}

/**
 * Progress of an open or a page load: [done] out of [total] in the [stage]'s units. Called on the calling thread,
 * at most about every 30 ms while a stage goes on, and once with [done] equal to [total] when it ends. It should
 * return quickly and not use the document or page being opened or loaded. What it throws is thrown by the call
 * when the work is over; to stop the work, fire a [CancelToken].
 */
fun interface ProgressListener {
    fun onProgress(stage: Stage, done: Long, total: Long)
}

/** Stops calls that were given it, from any thread. */
class CancelToken : NativeObject(Native.cancelCreate(), "CancelToken") {
    override fun destroy(handle: Long) = Native.cancelDestroy(handle)

    /** Calls using the token throw [LeyendaException] with [Status.CANCELLED] as soon as they notice. */
    fun fire() = withHandle { Native.cancelFire(it) }

    /** Makes the token usable again. */
    fun reset() = withHandle { Native.cancelReset(it) }
}
