// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.laminapdf

/** The text around a range on one line; the range is at [matchOffset] with [matchLength] (string indices). */
data class Snippet(val text: String, val matchOffset: Int, val matchLength: Int)

/** Characters [index, index + count) of a [Text]. */
data class TextRange(val index: Int, val count: Int)

/**
 * A page's text in reading order: lines joined by "\n", blocks separated by an empty line. Indices count
 * characters (code points) from 0 to [count] - 1, synthetic spaces and line breaks included; they are the same
 * as in [SearchHit] and [Chunk]. It keeps the document alive until it is closed. Thread-safe.
 */
class Text internal constructor(handle: Long) : NativeObject(handle, "Text") {
    override fun destroy(handle: Long) = Native.textClose(handle)

    /** The number of characters. */
    val count: Int
        get() = withHandle { Native.textCount(it) }

    /** Characters [index, index + count) as they are on the page. */
    fun string(index: Int = 0, count: Int = this.count): String =
        withHandle { Native.textUtf8(it, index, count).utf8() }

    /** Characters [index, index + count) as plain text: lines joined with spaces, hyphenated words joined. */
    fun plain(index: Int = 0, count: Int = this.count): String =
        withHandle { Native.textPlain(it, index, count).utf8() }

    /** The page as Markdown (headings, lists, bold and italic); [flags]: [MARKDOWN_HEADERS_FOOTERS]. */
    fun markdown(flags: Int = 0): String = withHandle { Native.textMarkdown(it, flags).utf8() }

    /**
     * The page as JSON: {"page", "width", "height", "rotate", "body_font_size", "blocks": [{"kind", "level",
     * "first", "count", "bbox", "font_size", "bold", "italic", "text"}]}.
     */
    fun json(): String = withHandle { Native.textJson(it).utf8() }

    /**
     * The text around characters [index, index + count) on one line: about [context] characters on each side,
     * cut at words and marked "…" where cut.
     */
    fun snippet(index: Int, count: Int, context: Int = 40): Snippet {
        val at = IntArray(2)
        val bytes = withHandle { Native.textSnippet(it, index, count, context, at) }
        val start = bytes.charOffset(at[0])
        return Snippet(bytes.utf8(), start, bytes.charOffset(at[0] + at[1]) - start)
    }

    /** The first match of [query] at or after character [start], or null. */
    fun find(query: String, options: SearchOptions = SearchOptions(), start: Int = 0): TextRange? {
        val q = query.cString()
        val out = IntArray(2)
        val found = withHandle {
            Native.textFind(it, q, options.matchCase, options.matchDiacritics, options.wholeWord, start, out)
        }
        return if (found) TextRange(out[0], out[1]) else null
    }

    /** Every match of [query], in order. */
    fun findAll(query: String, options: SearchOptions = SearchOptions()): Sequence<TextRange> =
        generateSequence({ find(query, options, 0) }) { find(query, options, it.index + 1) }

    companion object {
        /** [markdown] flag: include running headers and footers. */
        const val MARKDOWN_HEADERS_FOOTERS = 1
    }
}
