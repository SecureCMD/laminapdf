// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.laminapdf

import java.nio.ByteBuffer

// Receivers of results that the native side delivers one at a time. Returning false stops the call.
internal fun interface SearchSink {
    fun hit(page: Int, index: Int, count: Int, snippet: ByteArray, matchOffset: Int, matchLength: Int): Boolean
}

internal fun interface ChunkSink {
    fun chunk(
        text: ByteArray, headings: ByteArray, kind: Int, level: Int, firstPage: Int, firstChar: Int,
        lastPage: Int, endChar: Int, continued: Boolean,
    ): Boolean
}

internal fun interface OutlineSink {
    fun item(
        title: ByteArray, depth: Int, parent: Int, next: Int, childCount: Int, open: Boolean, bold: Boolean,
        italic: Boolean, actionKind: Int, page: Int, uri: ByteArray?,
    )
}

internal fun interface ToolSink {
    fun result(text: ByteArray, isError: Boolean, image: ByteArray?, mime: ByteArray?)
}

/**
 * The JNI functions of liblaminapdf_jni. The library is loaded with System.loadLibrary("laminapdf_jni"), or
 * from the absolute path in the system property "laminapdf.library" when it is set.
 */
internal object Native {
    init {
        val path = System.getProperty("laminapdf.library")
        if (path.isNullOrEmpty()) System.loadLibrary("laminapdf_jni") else System.load(path)
    }

    @JvmStatic external fun version(): Int
    @JvmStatic external fun versionString(): ByteArray
    @JvmStatic external fun toolsJson(): ByteArray

    @JvmStatic external fun contextCreate(threads: Int, fontDir: ByteArray?, cacheBudget: Long): Long
    @JvmStatic external fun contextDestroy(handle: Long)
    @JvmStatic external fun contextTrim(handle: Long, targetBytes: Long)

    @JvmStatic external fun cancelCreate(): Long
    @JvmStatic external fun cancelFire(handle: Long)
    @JvmStatic external fun cancelReset(handle: Long)
    @JvmStatic external fun cancelDestroy(handle: Long)

    @JvmStatic external fun documentOpenFile(context: Long, path: ByteArray, password: ByteArray?): Long
    @JvmStatic external fun documentOpenMemory(context: Long, data: ByteArray, password: ByteArray?): Long
    @JvmStatic external fun documentClose(handle: Long)
    @JvmStatic external fun documentInfo(handle: Long, out: DoubleArray)
    @JvmStatic external fun documentCompletePages(handle: Long)
    @JvmStatic external fun documentFingerprint(handle: Long): ByteArray
    @JvmStatic external fun documentMetadata(handle: Long, key: ByteArray): ByteArray?
    @JvmStatic external fun documentXmp(handle: Long): ByteArray?
    @JvmStatic external fun documentPageLabel(handle: Long, index: Int): ByteArray?
    @JvmStatic external fun documentPageFromLabel(handle: Long, label: ByteArray): Int
    @JvmStatic external fun documentPageBox(handle: Long, index: Int, out: DoubleArray)
    @JvmStatic external fun documentOutline(handle: Long, sink: OutlineSink)
    @JvmStatic external fun documentSearch(
        handle: Long, query: ByteArray, matchCase: Boolean, matchDiacritics: Boolean, wholeWord: Boolean,
        first: Int, last: Int, context: Int, cancel: Long, sink: SearchSink,
    )
    @JvmStatic external fun documentChunks(
        handle: Long, mode: Int, maxChars: Int, markdown: Boolean, headersFooters: Boolean, first: Int, last: Int,
        cancel: Long, sink: ChunkSink,
    )
    @JvmStatic external fun toolCall(handle: Long, name: ByteArray, arguments: ByteArray?, cancel: Long, sink: ToolSink)

    @JvmStatic external fun pageLoad(document: Long, index: Int, annotations: Boolean, text: Boolean, cancel: Long): Long
    @JvmStatic external fun pageClose(handle: Long)
    @JvmStatic external fun pageBox(handle: Long, out: DoubleArray)
    @JvmStatic external fun pageDropped(handle: Long): Int
    @JvmStatic external fun fitMatrix(box: DoubleArray, width: Int, zoom: Double, out: DoubleArray)
    @JvmStatic external fun fitHeight(box: DoubleArray, width: Int): Int
    @JvmStatic external fun regionMatrix(
        box: DoubleArray, x0: Double, y0: Double, x1: Double, y1: Double, width: Int, out: DoubleArray,
    ): Int
    @JvmStatic external fun pageRender(
        handle: Long, pixels: ByteArray, width: Int, height: Int, stride: Int, format: Int, matrix: DoubleArray,
        background: Int, threads: Int, thinLines: Boolean, cancel: Long,
    )
    @JvmStatic external fun pageRenderBuffer(
        handle: Long, buffer: ByteBuffer, width: Int, height: Int, stride: Int, format: Int, matrix: DoubleArray,
        background: Int, threads: Int, thinLines: Boolean, cancel: Long,
    )

    @JvmStatic external fun pageText(page: Long): Long
    @JvmStatic external fun textClose(handle: Long)
    @JvmStatic external fun textCount(handle: Long): Int
    @JvmStatic external fun textUtf8(handle: Long, index: Int, count: Int): ByteArray
    @JvmStatic external fun textPlain(handle: Long, index: Int, count: Int): ByteArray
    @JvmStatic external fun textMarkdown(handle: Long, flags: Int): ByteArray
    @JvmStatic external fun textJson(handle: Long): ByteArray
    @JvmStatic external fun textSnippet(handle: Long, index: Int, count: Int, context: Int, out: IntArray): ByteArray
    @JvmStatic external fun textFind(
        handle: Long, query: ByteArray, matchCase: Boolean, matchDiacritics: Boolean, wholeWord: Boolean, start: Int,
        out: IntArray,
    ): Boolean
}

internal fun ByteArray.utf8(): String = String(this, Charsets.UTF_8)

// UTF-8 for a C string; a string with a NUL character cannot be passed.
internal fun String.cString(): ByteArray {
    require(indexOf('\u0000') < 0) { "string contains a NUL character" }
    return toByteArray(Charsets.UTF_8)
}

// A byte offset into UTF-8 bytes as an offset into the decoded string.
internal fun ByteArray.charOffset(byteOffset: Int): Int =
    String(this, 0, byteOffset.coerceIn(0, size), Charsets.UTF_8).length
