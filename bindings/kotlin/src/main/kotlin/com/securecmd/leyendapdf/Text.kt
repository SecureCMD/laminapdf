// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** The text around a range on one line; the range is at [matchOffset] with [matchLength] (string indices). */
data class Snippet(val text: String, val matchOffset: Int, val matchLength: Int)

/** Characters [index, index + count) of a [Text]. */
data class TextRange(val index: Int, val count: Int)

/**
 * A character of a [Text].
 *
 * @property codePoint the Unicode code point
 * @property quad where it is on the page; a point for line breaks
 * @property fontSize in page units
 * @property block the block ([Text.blocks]) it belongs to; -1 for a break between blocks
 * @property flags [INVISIBLE], [SYNTHETIC]
 * @property font index for [Text.font]; 0 when unknown
 * @property mcid marked-content id in the page's content ([StructItem.mcid]); -1 when none
 */
data class TextChar(
    val codePoint: Int,
    val quad: Quad,
    val fontSize: Double,
    val line: Int,
    val block: Int,
    val flags: Int,
    val font: Int,
    val mcid: Int,
) {
    companion object {
        /** Not painted (render mode 3, an OCR layer for example). */
        const val INVISIBLE = 1

        /** A space or line break between words, lines and blocks that the page lacks. */
        const val SYNTHETIC = 2
    }
}

/**
 * A block of page text: a typed unit in reading order; in tagged documents its kind comes from the structure
 * tree. Character ranges are stable: for the same file and library version, (page, first, count) names the same
 * text.
 *
 * @property level headings: 1 (largest) to 6
 * @property first its characters are [first, first + count)
 * @property fontSize the most common in the block
 * @property bold most of its characters (also [italic])
 * @property table table cells: the page's table, [row] and [col] from 0; -1 otherwise
 * @property element tagged documents: the structure element ([Structure.elements]); -1 when none
 * @property rtl most of its lines run right to left
 */
data class TextBlock(
    val kind: BlockKind,
    val level: Int,
    val first: Int,
    val count: Int,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val fontSize: Double,
    val bold: Boolean,
    val italic: Boolean,
    val table: Int,
    val row: Int,
    val col: Int,
    val element: Int,
    val rtl: Boolean,
)

/** A font of the page's text: its name ("" when unknown) and style. */
data class TextFont(
    val name: String,
    val bold: Boolean,
    val italic: Boolean,
    val monospaced: Boolean,
    val serif: Boolean,
)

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
     * "first", "count", "bbox", "font_size", "bold", "italic", "rtl", "text"}]}.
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

    /** Character [index]. */
    fun char(index: Int): TextChar =
        chars(index, 1).firstOrNull() ?: throw LeyendaException(Status.ARGUMENT, "character index out of range")

    /** Characters [index, index + count), clipped to the text. */
    fun chars(index: Int = 0, count: Int = this.count): List<TextChar> =
        withHandle { Native.textChars(it, index, count) }.list {
            val codePoint = int()
            val line = int()
            val block = int()
            val flags = int()
            val font = int()
            val mcid = int()
            val fontSize = double()
            TextChar(codePoint, quad(), fontSize, line, block, flags, font, mcid)
        }

    /** The blocks of the page text in reading order. */
    fun blocks(): List<TextBlock> = withHandle { Native.textBlocks(it) }.list {
        val kind = BlockKind.entries.getOrElse(int()) { BlockKind.PARAGRAPH }
        val level = int()
        val first = int()
        val count = int()
        val bold = bool()
        val italic = bool()
        val table = int()
        val row = int()
        val col = int()
        val element = int()
        val rtl = bool()
        TextBlock(
            kind, level, first, count, double(), double(), double(), double(), double(), bold, italic, table, row, col,
            element, rtl,
        )
    }

    /** Font [font] of [TextChar.font]; null when out of range. */
    fun font(font: Int): TextFont? {
        val style = IntArray(1)
        val name = withHandle { Native.textFont(it, font, style) } ?: return null
        val s = style[0]
        return TextFont(name.utf8(), s and 1 != 0, s and 2 != 0, s and 4 != 0, s and 8 != 0)
    }

    /** The character at page point (x, y), else the nearest within [tolerance] page units; null when none. */
    fun hit(x: Double, y: Double, tolerance: Double = 0.0): Int? =
        withHandle { Native.textHit(it, x, y, tolerance) }.takeIf { it >= 0 }

    /**
     * A hand-drawn underline, strike-through or highlight stroke ([points]: x, y pairs in page units), shaky or
     * crooked, matched to the line of text it targets and clipped to whole words (or characters); null when it is
     * not drawn along one line, or two lines could claim it about equally (keep the ink).
     */
    fun snapInk(points: FloatArray, options: InkSnapOptions = InkSnapOptions()): InkSnap? =
        InkSnap.read(withHandle { Native.textSnapInk(it, points, options.values()) })

    /** The characters whose centres lie inside [polygon] (x, y pairs in page units, closed), as runs. */
    fun lasso(polygon: DoubleArray): List<TextRange> {
        require(polygon.size % 2 == 0) { "polygon needs x, y pairs" }
        val r = withHandle { Native.textLasso(it, polygon) }
        return List(r.size / 2) { TextRange(r[2 * it], r[2 * it + 1]) }
    }

    /** The word around character [index]; null when it is not in a word. */
    fun word(index: Int): TextRange? {
        val first = IntArray(1)
        val n = withHandle { Native.textWord(it, index, first) }
        return if (n > 0) TextRange(first[0], n) else null
    }

    /**
     * Quadrilaterals covering characters [index, index + count), one per line, or one per piece of a line where
     * right-to-left and left-to-right text mix.
     */
    fun selection(index: Int, count: Int): List<Quad> {
        val v = withHandle { Native.textSelection(it, index, count) }
        return List(v.size / 8) { k ->
            val o = 8 * k
            Quad(v[o], v[o + 1], v[o + 2], v[o + 3], v[o + 4], v[o + 5], v[o + 6], v[o + 7])
        }
    }

    /** The next run of characters with marked-content id [mcid] at or after character [start]; null when none. */
    fun findMcid(mcid: Int, start: Int = 0): TextRange? {
        val out = IntArray(2)
        return if (withHandle { Native.textFindMcid(it, mcid, start, out) }) TextRange(out[0], out[1]) else null
    }

    /** Every match of [query], in order. */
    fun findAll(query: String, options: SearchOptions = SearchOptions()): Sequence<TextRange> =
        generateSequence({ find(query, options, 0) }) { find(query, options, it.index + 1) }

    companion object {
        /** [markdown] flag: include running headers and footers. */
        const val MARKDOWN_HEADERS_FOOTERS = 1
    }
}
