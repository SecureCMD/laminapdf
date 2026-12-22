// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/**
 * An object that owns a native handle.
 *
 * Any number of threads may call it at once. close() may be called from any thread at any time, also more than
 * once: calls that start after it throw IllegalStateException, and the native handle is released when the
 * calls in progress have returned.
 */
sealed class NativeObject(handle: Long, private val kind: String) : AutoCloseable {
    private val lock = Any()
    private var handle = handle
    private var users = 0
    private var closed = false

    /** close() has been called. */
    val isClosed: Boolean
        get() = synchronized(lock) { closed }

    internal abstract fun destroy(handle: Long)

    internal fun acquire(): Long = synchronized(lock) {
        check(!closed) { "$kind is closed" }
        ++users
        handle
    }

    internal fun release() {
        val h = synchronized(lock) {
            --users
            if (closed && users == 0) take() else 0L
        }
        if (h != 0L) destroy(h)
    }

    override fun close() {
        val h = synchronized(lock) {
            if (closed) return
            closed = true
            if (users == 0) take() else 0L
        }
        if (h != 0L) destroy(h)
    }

    private fun take(): Long {
        val h = handle
        handle = 0L
        return h
    }

    internal inline fun <R> withHandle(block: (Long) -> R): R {
        val h = acquire()
        try {
            return block(h)
        } finally {
            release()
        }
    }
}

// The handle of an optional cancel token, 0 for none, held for the duration of block.
internal inline fun <R> withCancel(cancel: CancelToken?, block: (Long) -> R): R =
    if (cancel == null) block(0L) else cancel.withHandle(block)
