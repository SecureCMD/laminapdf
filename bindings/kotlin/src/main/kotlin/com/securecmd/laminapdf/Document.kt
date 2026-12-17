// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.laminapdf

/**
 * @property pageCount as the file declares it until [pagesComplete]; then the pages actually found
 * @property pagesComplete the whole page tree has been read
 * @property repaired the cross-reference was rebuilt from a damaged file
 * @property permissions the /P permission bits of an encrypted file; -1 (all) when not encrypted
 * @property pdfVersion e.g. 1.7 or 2.0; 0 when the file does not say
 */
data class DocumentInfo(
    val pageCount: Int,
    val pagesComplete: Boolean,
    val encrypted: Boolean,
    val repaired: Boolean,
    val permissions: Int,
    val pdfVersion: Double,
)

/**
 * An outline (bookmark) item. Items are listed in pre-order; children follow their parent directly.
 *
 * @property depth 0 at the top level
 * @property parent index of the parent item, -1 at the top level
 * @property next index of the next sibling, -1 for the last
 * @property open shown expanded by default
 * @property page the target page in this document (from 0); null when the item goes elsewhere or nowhere
 * @property uri the target of a link to a URI; null otherwise
 */
data class OutlineItem(
    val title: String,
    val depth: Int,
    val parent: Int,
    val next: Int,
    val childCount: Int,
    val open: Boolean,
    val bold: Boolean,
    val italic: Boolean,
    val page: Int?,
    val uri: String?,
)

data class SearchOptions(
    val matchCase: Boolean = false,
    /** false: "e" also finds "é" */
    val matchDiacritics: Boolean = false,
    val wholeWord: Boolean = false,
)

/**
 * A search match: characters [index, index + count) of the text of [page] (see [Page.text]), and the text
 * around it on its line, where the match is at [matchOffset] with [matchLength] (string indices).
 */
data class SearchHit(
    val page: Int,
    val index: Int,
    val count: Int,
    val snippet: String,
    val matchOffset: Int,
    val matchLength: Int,
)

/** The kind of a block of page text. */
enum class BlockKind { PARAGRAPH, HEADING, LIST_ITEM, CAPTION, HEADER, FOOTER, TABLE_CELL }

enum class ChunkMode {
    /** One chunk per block; a table is one. */
    BLOCKS,

    /** One chunk per section: from a heading to the next, across pages. */
    SECTIONS,
}

/**
 * @property maxChars 0: no limit. Sections are cut between blocks, longer blocks between words
 * @property markdown the text as Markdown
 * @property headersFooters include running headers and footers
 */
data class ChunkOptions(
    val mode: ChunkMode = ChunkMode.BLOCKS,
    val maxChars: Int = 0,
    val markdown: Boolean = false,
    val headersFooters: Boolean = false,
)

/**
 * A piece of a document's text for indexing.
 *
 * @property headings the headings it is under, outermost first, joined with " > "
 * @property kind the block kind in [ChunkMode.BLOCKS]; null in [ChunkMode.SECTIONS]
 * @property level the heading level of a heading block or of the section's heading; 0 for none
 * @property firstChar where it starts on [firstPage] (an index into that page's [Text])
 * @property endChar one past its last character on [lastPage]
 * @property continued a later piece of a section or block cut at maxChars
 */
data class Chunk(
    val text: String,
    val headings: String,
    val kind: BlockKind?,
    val level: Int,
    val firstPage: Int,
    val firstChar: Int,
    val lastPage: Int,
    val endChar: Int,
    val continued: Boolean,
)

/**
 * The result of a tool call for the model.
 *
 * @property text JSON, Markdown or a message
 * @property isError the text tells the model what was wrong with its call
 * @property image an image that goes with the text (PNG), or null
 * @property imageMime the image's media type, "image/png"; null without an image
 */
class ToolResult(val text: String, val isError: Boolean, val image: ByteArray?, val imageMime: String?)

/**
 * A PDF document, opened with [Context.open]. Pages are numbered from 0. Any number of threads may use a
 * document at once. Loaded pages and their text keep the document alive until they are closed.
 */
class Document internal constructor(handle: Long) : NativeObject(handle, "Document") {
    override fun destroy(handle: Long) = Native.documentClose(handle)

    val info: DocumentInfo
        get() {
            val v = DoubleArray(6)
            withHandle { Native.documentInfo(it, v) }
            return DocumentInfo(v[0].toInt(), v[1] != 0.0, v[2] != 0.0, v[3] != 0.0, v[4].toInt(), v[5])
        }

    /** [DocumentInfo.pageCount]. */
    val pageCount: Int
        get() = info.pageCount

    /** Reads the rest of the page tree, so that the page count is final. */
    fun completePages() = withHandle { Native.documentCompletePages(it) }

    /**
     * An identity of the file as 64 hexadecimal digits: the same for the same bytes wherever the file is; an
     * incremental save changes it. It is not a checksum of the whole file.
     */
    val fingerprint: String
        get() = withHandle { Native.documentFingerprint(it).utf8() }

    /**
     * A document information entry ("Title", "Author", "Subject", "Keywords", "Creator", "Producer",
     * "CreationDate", "ModDate", or any other key); null when absent. Dates as written, e.g. "D:20240131120000Z".
     */
    fun metadata(key: String): String? = withHandle { Native.documentMetadata(it, key.cString())?.utf8() }

    /** The XMP metadata packet, or null. */
    val xmp: String?
        get() = withHandle { Native.documentXmp(it)?.utf8() }

    /** The label of a page ("iv", "A-3", …); null when the document defines none for it. */
    fun pageLabel(index: Int): String? = withHandle { Native.documentPageLabel(it, index)?.utf8() }

    /** The first page whose label is [label], or null. */
    fun pageIndex(label: String): Int? =
        withHandle { Native.documentPageFromLabel(it, label.cString()) }.takeIf { it >= 0 }

    /** Page geometry without interpreting the page. */
    fun pageBox(index: Int): PageBox {
        val v = DoubleArray(5)
        withHandle { Native.documentPageBox(it, index, v) }
        return PageBox.of(v)
    }

    /** The outline (bookmarks) in pre-order; empty when the document has none. */
    fun outline(): List<OutlineItem> {
        val items = ArrayList<OutlineItem>()
        withHandle { h ->
            Native.documentOutline(h) { title, depth, parent, next, childCount, open, bold, italic, kind, page, uri ->
                val target = if (kind == ACTION_GOTO && page >= 0) page else null
                items += OutlineItem(title.utf8(), depth, parent, next, childCount, open, bold, italic, target, uri?.utf8())
            }
        }
        return items
    }

    /**
     * Calls [onHit] for each match of [query] on pages [firstPage]..[lastPage] (inclusive; -1: the last page), in
     * page order, until it returns false. Spaces match any run of white space; a hyphen that breaks a word
     * across lines is skipped. Snippets have about [context] characters on each side of the match.
     */
    fun searchEach(
        query: String,
        options: SearchOptions = SearchOptions(),
        firstPage: Int = 0,
        lastPage: Int = -1,
        context: Int = 40,
        cancel: CancelToken? = null,
        onHit: (SearchHit) -> Boolean,
    ) {
        val q = query.cString()
        withHandle { h ->
            withCancel(cancel) { c ->
                Native.documentSearch(
                    h, q, options.matchCase, options.matchDiacritics, options.wholeWord, firstPage, lastPage, context, c,
                ) { page, index, count, snippet, offset, length ->
                    val start = snippet.charOffset(offset)
                    onHit(SearchHit(page, index, count, snippet.utf8(), start, snippet.charOffset(offset + length) - start))
                }
            }
        }
    }

    /** The matches of [query], at most [limit]; see [searchEach]. */
    fun search(
        query: String,
        options: SearchOptions = SearchOptions(),
        firstPage: Int = 0,
        lastPage: Int = -1,
        context: Int = 40,
        cancel: CancelToken? = null,
        limit: Int = Int.MAX_VALUE,
    ): List<SearchHit> {
        val hits = ArrayList<SearchHit>()
        if (limit <= 0) return hits
        searchEach(query, options, firstPage, lastPage, context, cancel) {
            hits += it
            hits.size < limit
        }
        return hits
    }

    /**
     * Calls [onChunk] for each piece of the text of pages [firstPage]..[lastPage] (-1: to the end), in reading
     * order, until it returns false.
     */
    fun chunksEach(
        options: ChunkOptions = ChunkOptions(),
        firstPage: Int = 0,
        lastPage: Int = -1,
        cancel: CancelToken? = null,
        onChunk: (Chunk) -> Boolean,
    ) {
        withHandle { h ->
            withCancel(cancel) { c ->
                Native.documentChunks(
                    h, options.mode.ordinal, options.maxChars, options.markdown, options.headersFooters, firstPage,
                    lastPage, c,
                ) { text, headings, kind, level, firstP, firstChar, lastP, endChar, continued ->
                    val k = BlockKind.entries.getOrNull(kind)
                    onChunk(Chunk(text.utf8(), headings.utf8(), k, level, firstP, firstChar, lastP, endChar, continued))
                }
            }
        }
    }

    /** The text of pages [firstPage]..[lastPage] in pieces for indexing; see [chunksEach]. */
    fun chunks(
        options: ChunkOptions = ChunkOptions(),
        firstPage: Int = 0,
        lastPage: Int = -1,
        cancel: CancelToken? = null,
    ): List<Chunk> {
        val chunks = ArrayList<Chunk>()
        chunksEach(options, firstPage, lastPage, cancel) {
            chunks += it
            true
        }
        return chunks
    }

    /**
     * Runs the tool [name] of [LaminaPdf.toolsJson] with [arguments], a JSON object (null for none). Problems
     * with the call that the model should hear about come back as a result with [ToolResult.isError]; an unknown
     * tool or arguments that are not a JSON object throw [LaminaException] with [Status.ARGUMENT].
     */
    fun callTool(name: String, arguments: String? = null, cancel: CancelToken? = null): ToolResult {
        var result: ToolResult? = null
        val n = name.cString()
        val a = arguments?.cString()
        withHandle { h ->
            withCancel(cancel) { c ->
                Native.toolCall(h, n, a, c) { text, isError, image, mime ->
                    result = ToolResult(text.utf8(), isError, image, mime?.utf8())
                }
            }
        }
        return checkNotNull(result) { "no tool result" }
    }

    /**
     * Interprets page [index] once.
     *
     * @param annotations draw annotation appearances
     * @param text collect the page's text for [Page.text]
     */
    fun loadPage(index: Int, annotations: Boolean = true, text: Boolean = true, cancel: CancelToken? = null): Page =
        withHandle { h -> withCancel(cancel) { c -> Page(Native.pageLoad(h, index, annotations, text, c), index) } }

    private companion object {
        const val ACTION_GOTO = 1
    }
}
