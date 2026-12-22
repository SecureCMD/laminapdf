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
 */
class Context(
    threads: Int = 0,
    fontDir: String? = null,
    cacheBudget: Long = 0,
    diskCacheDir: String? = null,
    diskCacheLimit: Long = 0,
) : NativeObject(
    Native.contextCreate(threads, fontDir?.cString(), cacheBudget, diskCacheDir?.cString(), diskCacheLimit),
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

    /** Opens a file. Throws [LeyendaException] with [Status.PASSWORD] when the password is missing or wrong. */
    fun open(path: String, password: String? = null): Document = withHandle {
        Document(Native.documentOpenFile(it, path.cString(), password?.cString()))
    }

    /** Opens a document from bytes; they are copied. */
    fun open(data: ByteArray, password: String? = null): Document = withHandle {
        Document(Native.documentOpenMemory(it, data, password?.cString()))
    }

    /**
     * Opens a file from a POSIX file descriptor. The descriptor stays the caller's and may be closed after the call;
     * on Android, pass ParcelFileDescriptor.getFd() and close the ParcelFileDescriptor afterwards. Throws
     * [LeyendaException] with [Status.UNSUPPORTED] on Windows.
     */
    fun openFd(fd: Int, password: String? = null): Document = withHandle {
        Document(Native.documentOpenFd(it, fd, password?.cString()))
    }

    /** A [Loader] for a file of [length] bytes that arrives in pieces. */
    fun loader(length: Long): Loader = withHandle { Loader(Native.loaderCreate(it, length), length) }

    /** Opens a document from [reader], read whole into memory. The reader is closed in every case. */
    fun open(reader: DocumentReader, password: String? = null): Document {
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
            return Document(Native.documentOpenReader(h, reader, length, pw))
        } finally {
            release()
        }
    }
}

/** Stops calls that were given it, from any thread. */
class CancelToken : NativeObject(Native.cancelCreate(), "CancelToken") {
    override fun destroy(handle: Long) = Native.cancelDestroy(handle)

    /** Calls using the token throw [LeyendaException] with [Status.CANCELLED] as soon as they notice. */
    fun fire() = withHandle { Native.cancelFire(it) }

    /** Makes the token usable again. */
    fun reset() = withHandle { Native.cancelReset(it) }
}
