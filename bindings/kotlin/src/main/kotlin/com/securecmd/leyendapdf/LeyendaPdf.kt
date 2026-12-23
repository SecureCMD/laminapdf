// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** Outcome of a native call, the C API's lp_status. */
enum class Status(val code: Int, val description: String) {
    OK(0, "success"),
    ARGUMENT(1, "invalid argument"),
    IO(2, "the file cannot be opened or read"),
    FORMAT(3, "not a PDF, or damaged beyond repair"),
    PASSWORD(4, "the password is missing or wrong"),
    UNSUPPORTED(5, "not supported"),
    MEMORY(6, "out of memory"),
    CANCELLED(7, "cancelled"),
    READ_ONLY(8, "the document takes no edits or saves"),
    PENDING(9, "bytes of the document have not arrived yet"),
    UNKNOWN(-1, "unknown error");

    companion object {
        fun of(code: Int): Status = entries.firstOrNull { it.code == code } ?: UNKNOWN
    }
}

/** A failed call: the status and the library's description of the failure. */
class LeyendaException(val status: Status, message: String) : Exception(message) {
    // Thrown by the native side.
    internal constructor(code: Int, message: ByteArray) :
        this(Status.of(code), message.utf8().ifEmpty { Status.of(code).description })
}

/** Library-wide information and the tools for AI agents. */
object LeyendaPdf {
    /** The version of the native library: (major shl 16) or (minor shl 8) or patch. */
    val version: Int
        get() = Native.version()

    /** The version as text, e.g. "0.3.0". */
    val versionString: String
        get() = Native.versionString().utf8()

    /**
     * The catalogue of read-only tools for an AI agent, as a JSON array of {"name", "description", "inputSchema",
     * "annotations"} (the shape of a Model Context Protocol tool). Run them with [Document.callTool]. Pages are
     * numbered from 1 in tool arguments and results.
     */
    fun toolsJson(): String = Native.toolsJson().utf8()
}
