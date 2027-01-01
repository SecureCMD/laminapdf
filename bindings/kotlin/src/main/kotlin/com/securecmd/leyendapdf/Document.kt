// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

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

/** Whether the file a document was opened from changed since it was opened ([Document.fileState]). */
enum class FileState {
    UNCHANGED,

    /** Its size or modification time differs, or another file now has its path. */
    CHANGED,

    /** Nothing has its path any more. */
    MISSING,

    /** Opened from memory or a reader, or the file cannot be examined. */
    UNKNOWN,
}

/** What a new page shows ([Document.insertBlankPages]). */
enum class PageTemplate {
    BLANK,

    /** Lines across, from two rules below the top. */
    LINED,

    /** A square grid, centred. */
    GRID,

    /** Dots on a square grid, centred. */
    DOTTED,
}

/** Margins beyond a page, in points, as the page is shown ([Document.setPageMargins]). */
data class PageMargins(val left: Double = 0.0, val top: Double = 0.0, val right: Double = 0.0, val bottom: Double = 0.0) {
    companion object {
        val ZERO = PageMargins()
    }
}

/** How the file asks its pages to be laid out at first (/PageLayout). */
enum class PageLayout {
    /** The file does not say. */
    UNSET,

    /** One page at a time. */
    SINGLE_PAGE,

    /** Pages in one continuous column. */
    ONE_COLUMN,

    /** Continuous, two pages side by side, odd pages on the left. */
    TWO_COLUMN_LEFT,

    /** Continuous, two pages side by side, odd pages on the right. */
    TWO_COLUMN_RIGHT,

    /** Two pages at a time, odd pages on the left. */
    TWO_PAGE_LEFT,

    /** Two pages at a time, odd pages on the right. */
    TWO_PAGE_RIGHT,
}

/** Which panel the file asks to be open at first (/PageMode). */
enum class PageMode {
    /** The file does not say (UseNone). */
    UNSET,

    /** No panel open. */
    NONE,

    /** The outline (bookmarks) panel. */
    OUTLINES,

    /** The page thumbnails. */
    THUMBNAILS,

    /** Full screen. */
    FULL_SCREEN,

    /** The layers panel. */
    LAYERS,

    /** The attachments panel. */
    ATTACHMENTS,
}

/**
 * How the file asks to be shown at first (/PageLayout, /PageMode, /ViewerPreferences). An app may use these as the
 * document's defaults; the reader's own choice wins. Everything is unset or false when the file says nothing.
 *
 * @property rightToLeft pages are read right to left (/Direction /R2L): spreads and page order
 * @property displayTitle show the document's title rather than the file name (/DisplayDocTitle)
 * @property fitWindow size the window to the first page (/FitWindow)
 * @property hideToolbar /HideToolbar (also [hideMenubar] and [hideWindowUi]: /HideMenubar, /HideWindowUI)
 */
data class ViewerPrefs(
    val rightToLeft: Boolean,
    val pageLayout: PageLayout,
    val pageMode: PageMode,
    val displayTitle: Boolean,
    val fitWindow: Boolean,
    val hideToolbar: Boolean,
    val hideMenubar: Boolean,
    val hideWindowUi: Boolean,
)

/** A size in pixels. */
data class ImageSize(val width: Int, val height: Int)

/**
 * A revision of a document: the file from its start up to the end of the original or of an incremental update.
 *
 * @property length bytes of the file up to the end of the revision
 * @property objects objects the revision writes
 * @property freed objects the revision marks free
 */
data class Revision(val length: Long, val objects: Int, val freed: Int)

/**
 * An outline (bookmark) item. Items are listed in pre-order; children follow their parent directly.
 *
 * @property depth 0 at the top level
 * @property parent index of the parent item, -1 at the top level
 * @property next index of the next sibling, -1 for the last
 * @property open shown expanded by default
 * @property page the target page in this document (from 0); null when the item goes elsewhere or nowhere
 * @property uri the target of a link to a URI; null otherwise
 * @property color the title's colour
 * @property action what the item does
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
    val color: Rgb,
    val action: Action,
)

/** Damage found in the file and worked around. */
enum class RepairCode(val code: Int) {
    /** A code this version of the bindings does not know. */
    UNKNOWN(0),

    /** The cross-reference was rebuilt by scanning the file ([DocumentInfo.repaired]). */
    XREF_REBUILT(1),

    /** A cross-reference section, or the startxref pointer to it, is unreadable. */
    XREF_DAMAGED(2),

    /** A cross-reference entry does not point to its object. */
    XREF_OFFSET(3),

    /** The end of the file is missing (no startxref or %%EOF). */
    TRUNCATED(4),

    /** No trailer: the document catalog was found by scanning. */
    TRAILER_MISSING(5),

    /** A reference to an object the file does not contain. */
    OBJECT_MISSING(6),

    /** An object whose syntax is broken (it ends before its endobj). */
    OBJECT_DAMAGED(7),

    /** A stream's /Length is wrong or missing: its end was found by scanning. */
    STREAM_LENGTH(8),

    /** An object stream that is unreadable or lacks objects it should hold. */
    OBJECT_STREAM(9),

    /** Page tree nodes unreadable or repeated, or a page count that is wrong. */
    PAGE_TREE(10),

    /** Compressed stream data damaged or cut short: decoded up to the damage. */
    STREAM_DATA(11),

    /** An unusable encryption dictionary, ignored. */
    ENCRYPTION(12),

    /** An object found more than once while scanning: the last one is used. */
    DUPLICATE_OBJECT(13),

    /** A page box ignored (not four numbers with an area), or a crop box outside the media box. */
    PAGE_BOX(14);

    companion object {
        fun of(code: Int): RepairCode = entries.firstOrNull { it.code == code } ?: UNKNOWN
    }
}

/**
 * A kind of damage and the number of places (objects, streams, cross-reference sections) where it was found.
 * [rawCode] is the C API's lp_repair_code.
 */
data class Repair(val code: RepairCode, val count: Int, val rawCode: Int)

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
     * Whether the file the document was opened from (by path or descriptor) changed since it was opened. Close the
     * document and open the file again to see the new version.
     */
    val fileState: FileState
        get() = FileState.entries.getOrElse(withHandle { Native.documentFileState(it) }) { FileState.UNKNOWN }

    /**
     * The edit generation of the document: it changes with every edit and save. It can be read from any thread
     * without waiting for the document.
     */
    val generation: Long
        get() = withHandle { Native.documentGeneration(it) }

    /**
     * The edit generation of page [index]: it changes with every edit of that page. A [Page] loaded before an edit
     * keeps showing what it showed: load it again when its [Page.generation] differs. Pages beyond the page count
     * known at open keep generation 0 and cannot be edited.
     */
    fun pageGeneration(index: Int): Long = withHandle { Native.documentPageGeneration(it, index) }

    /** The document has edits not saved yet. */
    val isDirty: Boolean
        get() = withHandle { Native.documentIsDirty(it) }

    /**
     * Limits the groups blended point by point, for the renders that start after the call: the memory their textures
     * may take, in bytes, and their work, in points evaluated (0: the default of each, 512 MB and 4e11). A page that
     * would need more draws them with fewer points or coarser textures. Throws [LeyendaException] with
     * [Status.ARGUMENT] for a negative size or a negative or non-finite work.
     */
    fun setPointLimits(textureBytes: Long, work: Double = 0.0) = withHandle { Native.documentSetPointLimits(it, textureBytes, work) }

    /**
     * Takes back the newest edit (annotations, form field values, pages) and returns the page it changed, or null when
     * it changed none. Throws [LeyendaException] with [Status.ARGUMENT] when there is nothing to take back.
     */
    fun undo(): Int? = withHandle { Native.documentUndo(it) }.takeIf { it >= 0 }

    /**
     * Makes again the edit [undo] took back last and returns the page it changed, or null when it changed none.
     * Throws [LeyendaException] with [Status.ARGUMENT] when there is nothing to make again.
     */
    fun redo(): Int? = withHandle { Native.documentRedo(it) }.takeIf { it >= 0 }

    /** The edits [undo] can take back. */
    val undoCount: Int
        get() = withHandle { Native.documentUndoCount(it) }

    /** The edits [redo] can make again. */
    val redoCount: Int
        get() = withHandle { Native.documentRedoCount(it) }

    /** How the file asks to be shown at first. */
    val viewerPrefs: ViewerPrefs
        get() {
            val v = IntArray(8)
            withHandle { Native.documentViewerPrefs(it, v) }
            return ViewerPrefs(
                v[0] != 0, PageLayout.entries.getOrElse(v[1]) { PageLayout.UNSET },
                PageMode.entries.getOrElse(v[2]) { PageMode.UNSET }, v[3] != 0, v[4] != 0, v[5] != 0, v[6] != 0,
                v[7] != 0,
            )
        }

    /**
     * A tiled view of the pages for a scrolling, zooming viewer (see [View]). The view keeps the document open until
     * it is closed. [wake], when given, is called from the view's render threads when something is ready to take.
     */
    fun createView(options: ViewOptions = ViewOptions(), wake: WakeListener? = null): View = withHandle {
        View.create(it, options, wake)
    }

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

    /**
     * Whether page [index] and all it draws with have arrived (always, for a document not opened from a [Loader]);
     * when not, the missing ranges are added to [Loader.needed].
     */
    fun isPageReady(index: Int): Boolean = withHandle { Native.documentPageReady(it, index) }

    /** Page geometry without interpreting the page. */
    fun pageBox(index: Int): PageBox {
        val v = DoubleArray(5)
        withHandle { Native.documentPageBox(it, index, v) }
        return PageBox.of(v)
    }

    /**
     * Crops of the same size for [count] pages from [first], as [Page.scanCrop] finds them, for the pages of a book:
     * the largest content plus the margins, each placed around its page's content with the tops lined up, and kept
     * within its crop box. Pages that show nothing get their whole crop box.
     */
    fun scanCrops(
        first: Int,
        count: Int,
        resolution: Double = 1.5,
        minSize: Double = 2.0,
        margin: Double = 12.0,
        cancel: CancelToken? = null,
    ): List<PageRect> {
        val v = withHandle { h ->
            withCancel(cancel) { c -> Native.documentScanCrops(h, first, count, resolution, minSize, margin, c) }
        }
        return List(v.size / 4) { PageRect(v[4 * it], v[4 * it + 1], v[4 * it + 2], v[4 * it + 3]) }
    }

    /**
     * The size in pixels of the thumbnail image the file stores for a page, without loading the page; null when
     * the page stores none.
     */
    fun thumbnailSize(index: Int): ImageSize? {
        val v = IntArray(2)
        withHandle { Native.documentThumbnailSize(it, index, v) }
        return if (v[0] > 0 && v[1] > 0) ImageSize(v[0], v[1]) else null
    }

    /**
     * Draws the thumbnail image the file stores for a page, scaled to fill a new [width] x [height] bitmap, on
     * white and opaque, without loading the page; null when the page stores none. [height] defaults to the stored
     * aspect ratio. Throws [LeyendaException] with [Status.FORMAT] when the stored image cannot be read.
     */
    fun thumbnail(
        index: Int,
        width: Int,
        height: Int? = null,
        format: PixelFormat = PixelFormat.RGBA_PREMULTIPLIED,
    ): Bitmap? {
        val size = thumbnailSize(index) ?: return null
        val h = height ?: maxOf(1L, (width.toLong() * size.height + size.width / 2) / size.width)
            .coerceAtMost(Int.MAX_VALUE.toLong()).toInt()
        require(width > 0 && h > 0 && width.toLong() * h * 4 <= Int.MAX_VALUE) { "bad bitmap size" }
        val pixels = ByteArray(width * h * 4)
        withHandle { Native.documentThumbnail(it, index, pixels, width, h, width * 4, format.code) }
        return Bitmap(width, h, width * 4, format, pixels)
    }

    /** The outline (bookmarks) in pre-order; empty when the document has none. */
    fun outline(): List<OutlineItem> = withHandle { Native.documentOutline(it) }.list {
        val title = string()
        val depth = int()
        val parent = int()
        val next = int()
        val childCount = int()
        val open = bool()
        val bold = bool()
        val italic = bool()
        val color = rgb()
        val action = action()
        val page = if (action.kind == ActionKind.GOTO) action.page else null
        val uri = if (action.kind == ActionKind.URI) action.uri else null
        OutlineItem(title, depth, parent, next, childCount, open, bold, italic, page, uri, color, action)
    }

    /** Resolves a named destination to an [ActionKind.GOTO] action with its page and view; null when not found. */
    fun findDest(name: String): Action? = withHandle { Native.documentFindDest(it, name.cString()) }?.action()

    /**
     * Damage found in the file and worked around so far, in code order. Objects and streams are read as they are
     * needed, so the list grows as the document is used. Empty for a file without damage. Per-page effects are
     * in [Page.problems].
     */
    fun repairs(): List<Repair> {
        val v = withHandle { Native.documentRepairs(it) }
        return List(v.size / 2) { Repair(RepairCode.of(v[2 * it]), v[2 * it + 1], v[2 * it]) }
    }

    /** What the document's form needs that the engine does not do: XFA and scripts. */
    val formInfo: FormInfo
        get() {
            val v = withHandle { Native.documentFormInfo(it) }
            return FormInfo(Xfa.entries.getOrElse(v[0]) { Xfa.NONE }, v[1] != 0, v[2] != 0, v[3] != 0, v[4], v[5] != 0)
        }

    /** The interactive form fields in tree order; empty when the document has no form. */
    fun formFields(): List<FormField> = withHandle { Native.documentForm(it) }.list { formField() }

    /**
     * The fonts the document refers to, each once, in the order first found: those named in the resources of its
     * pages (and of what these reach), of its annotations' appearances and of the form's default resources. The
     * resources are read, not the content: a font named there but never drawn is listed too. Reads every page's
     * resources: run it on a worker.
     */
    fun fonts(cancel: CancelToken? = null): List<Font> =
        withHandle { h -> withCancel(cancel) { c -> Native.documentFonts(h, c) } }.list { font() }

    /** The files attached to the document. */
    fun attachments(): List<Attachment> = withHandle { Native.documentAttachments(it) }.list { attachment() }

    /** The contents of attachment [index] of [attachments]; null when it has none or it cannot be read. */
    fun attachmentData(index: Int): ByteArray? = withHandle { Native.documentAttachmentData(it, index) }

    /** The logical structure (tagged PDF); empty when the document is not tagged. */
    fun structure(): Structure = withHandle { Native.documentStructure(it) }.structure()

    /**
     * The document's digital signatures: their data, and whether each one's digest and value still hold (not
     * whether its certificate is trusted, in force or revoked). Ordered by the revision they sign; unsigned fields come last.
     */
    fun signatures(): SignatureReport = withHandle {
        val report = Native.documentSignatures(it).signatureReport()
        val certs = Native.documentSignatureCertificates(it)
        var at = 0
        report.copy(signatures = report.signatures.map { s ->
            val list = mutableListOf<ByteArray>()
            while (at < certs.size && certs[at] != null) list.add(certs[at++]!!)
            ++at
            s.copy(certificates = list)
        })
    }

    /**
     * The document's revisions, oldest first: the original and one per incremental update. Empty when the
     * cross-reference was rebuilt or the chain of updates cannot be followed.
     */
    fun revisions(): List<Revision> = withHandle { Native.documentRevisions(it) }.list {
        Revision(long(), int(), int())
    }

    /**
     * Opens the document as it was at revision [index] of [revisions], as a document of its own. It keeps this
     * document's data alive, so this document may be closed first. [password] as for [Context.open].
     */
    fun openRevision(index: Int, password: String? = null): Document = withHandle {
        Document(Native.documentOpenRevision(it, index, password?.cString()))
    }

    /** The document's layers with a visibility state of their own, for [RenderOptions.layers]. Close it. */
    fun layers(): Layers = withHandle { Layers(Native.documentLayers(it)) }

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
     * Runs the tool [name] of [LeyendaPdf.toolsJson] with [arguments], a JSON object (null for none). Problems
     * with the call that the model should hear about come back as a result with [ToolResult.isError]; an unknown
     * tool or arguments that are not a JSON object throw [LeyendaException] with [Status.ARGUMENT].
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
     * Adds an ink annotation of [strokes] to [page] and returns its id ([Annotation.name]). Edits are kept in
     * memory until saved; load the page again to see them. Throws [LeyendaException] with [Status.READ_ONLY] when the
     * document's permissions do not allow annotations, and with [Status.ARGUMENT] for no strokes, points that are not finite or a
     * width that is not above 0.
     */
    fun addInk(page: Int, strokes: List<InkStroke>, style: InkStyle = InkStyle()): String {
        if (strokes.isEmpty()) throw LeyendaException(Status.ARGUMENT, "no strokes")
        val points = Array(strokes.size) { strokes[it].points }
        val widths = Array(strokes.size) { strokes[it].widths }
        val id = withHandle { Native.documentAddInk(it, page, points, widths, style.values(), style.blend.ordinal) }
        return id.utf8()
    }

    /**
     * Draws the ink annotation [id] of [page] again with [style]; pen pressure is kept, relative to the
     * width. Throws [LeyendaException] with [Status.ARGUMENT] when the page has no ink annotation with that id.
     */
    fun setInkStyle(page: Int, id: String, style: InkStyle) {
        val i = id.cString()
        withHandle { Native.documentSetInkStyle(it, page, i, style.values(), style.blend.ordinal) }
    }

    /**
     * Moves, resizes or turns the annotations [ids] of [page] by [matrix] (page units to page units, as
     * [a, b, c, d, e, f]), one undo step for all of them. Ink is drawn again from its moved points, its width scaled
     * with the area; other kinds keep their appearance, carried along, and their geometry is moved with it.
     */
    fun transformAnnotations(page: Int, ids: List<String>, matrix: DoubleArray) {
        require(matrix.size == 6) { "matrix needs 6 values" }
        val i = Array(ids.size) { ids[it].cString() }
        withHandle { Native.documentTransformAnnots(it, page, i, matrix) }
    }

    /**
     * Recolours, changes the [width] (page units) or the [opacity] (0-1) of the ink annotations [ids] of [page], one
     * undo step for all of them; what is null stays as it is. Throws [LeyendaException] with [Status.UNSUPPORTED],
     * changing nothing, when one is not ink.
     */
    fun restyleAnnotations(
        page: Int,
        ids: List<String>,
        color: Rgb? = null,
        width: Float? = null,
        opacity: Float? = null,
    ) {
        val what = (if (color != null) 1 else 0) or (if (width != null) 2 else 0) or (if (opacity != null) 4 else 0)
        if (what == 0) throw LeyendaException(Status.ARGUMENT, "nothing to restyle")
        val c = color?.let { floatArrayOf(it.r, it.g, it.b) } ?: FloatArray(3)
        val i = Array(ids.size) { ids[it].cString() }
        withHandle { Native.documentRestyleAnnots(it, page, i, what, c, width ?: 0f, opacity ?: 0f) }
    }

    /**
     * Erases ink on [page] along [path] (x, y pairs in page units; one point for a tap) as [mode] says, within
     * [radius] page units; an ink annotation left without strokes is removed. [highlightersOnly]: only highlighter
     * ink; [annotations]: by stroke, also other annotations the track crosses (not form fields or links). One undo
     * step for the whole track. Returns how many annotations changed or went (0: no step).
     */
    fun erase(
        page: Int,
        path: FloatArray,
        mode: EraseMode = EraseMode.STROKE,
        radius: Double = 4.0,
        highlightersOnly: Boolean = false,
        annotations: Boolean = false,
    ): Int {
        require(path.size % 2 == 0) { "path needs x, y pairs" }
        val flags = (if (highlightersOnly) 1 else 0) or (if (annotations) 2 else 0)
        return withHandle { Native.documentErase(it, page, path, mode.code, radius, flags) }
    }

    /**
     * Removes the annotation [id] ([Annotation.name]), with its popup, from [page]. Throws [LeyendaException]
     * with [Status.ARGUMENT] when the page has no annotation with that id.
     */
    fun deleteAnnotation(page: Int, id: String) {
        val i = id.cString()
        withHandle { Native.documentDeleteAnnot(it, page, i) }
    }

    /**
     * Adds a markup annotation to [page], with its appearance, and returns its id ([Annotation.name]). Throws
     * [LeyendaException] with [Status.READ_ONLY] when the document's permissions do not allow annotations, and with
     * [Status.ARGUMENT] for too few quads or points for the kind, an empty rectangle, or values that are not finite.
     */
    fun addMarkup(page: Int, markup: Markup): String {
        val t = markup.text?.cString()
        val c = markup.contents?.cString()
        val a = markup.author?.cString()
        val id = withHandle {
            Native.documentAddMarkup(
                it, page, markup.ints(), markup.quadValues(), markup.points, markup.rect(), markup.floats(), t, c, a,
            )
        }
        return id.utf8()
    }

    /**
     * Replaces the ink annotation [inkId] of [page] with the markup of [snap] (the ink's colour and opacity), in its
     * place among the page's annotations; the ink is kept inside it for [unsnapInk]. One undo step. Returns the
     * markup's id.
     */
    fun snapInk(page: Int, inkId: String, snap: InkSnap): String {
        require(snap.quads.size <= 16) { "at most 16 quads" }
        val i = inkId.cString()
        val quads = DoubleArray(8 * snap.quads.size)
        snap.quads.forEachIndexed { k, q ->
            doubleArrayOf(q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3).copyInto(quads, 8 * k)
        }
        val ints = intArrayOf(snap.kind.code, snap.first, snap.count)
        return withHandle { Native.documentSnapInk(it, page, i, ints, quads, snap.margin) }.utf8()
    }

    /**
     * Turns the markup [id] of [page] made by [snapInk] back into the ink it came from; returns the ink's id. Throws
     * [LeyendaException] with [Status.ARGUMENT] when the markup did not come from ink. One undo step.
     */
    fun unsnapInk(page: Int, id: String): String {
        val i = id.cString()
        return withHandle { Native.documentUnsnapInk(it, page, i) }.utf8()
    }

    /**
     * Stores the words a recogniser read in the ink annotation [id] of [page], replacing earlier ones, as its
     * comment and searchable words ([Page.findInInk]); an empty list takes them away. A comment that did not come
     * from here is kept. One undo step. Throws [LeyendaException] with [Status.ARGUMENT] when the annotation is not
     * ink.
     */
    fun setInkText(page: Int, id: String, words: List<InkWord>) {
        val i = id.cString()
        val texts = Array(words.size) { words[it].text.cString() }
        val quads = DoubleArray(8 * words.size)
        words.forEachIndexed { k, w ->
            val q = w.quad
            doubleArrayOf(q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3).copyInto(quads, 8 * k)
        }
        withHandle { Native.documentSetInkText(it, page, i, texts, quads) }
    }

    /**
     * Adds [shape] to [page] as the markup that stores it: a line with its arrow heads, a square or circle when
     * level, otherwise a polygon or polyline; returns its id.
     */
    fun addShape(
        page: Int, shape: InkShape, color: Rgb = MarkupKind.LINE.defaultColor,
        width: Float = MarkupKind.LINE.defaultWidth, opacity: Float = 1f,
    ): String {
        require(shape.points.size % 2 == 0 && shape.points.size <= 64) { "at most 32 x, y pairs" }
        val ints = intArrayOf(shape.kind.code, shape.points.size / 2, if (shape.level) 1 else 0,
            if (shape.arrowStart) 1 else 0, if (shape.arrowEnd) 1 else 0)
        val box = doubleArrayOf(shape.box.x0, shape.box.y0, shape.box.x1, shape.box.y1, shape.error)
        val style = floatArrayOf(color.r, color.g, color.b, width, opacity)
        return withHandle { Native.documentAddShape(it, page, ints, shape.points, box, style) }.utf8()
    }

    /**
     * Adds a stamp showing [image] stretched over the rectangle ([x0], [y0])-([x1], [y1]) of [page] and returns its
     * id. Throws [LeyendaException] with [Status.ARGUMENT] for an empty rectangle or an image that will not do.
     */
    fun addImageStamp(
        page: Int, x0: Double, y0: Double, x1: Double, y1: Double, image: StampImage, opacity: Float = 1f,
        name: String? = null, contents: String? = null, author: String? = null,
    ): String {
        val n = name?.cString()
        val c = contents?.cString()
        val a = author?.cString()
        val rect = doubleArrayOf(x0, y0, x1, y1)
        val id = withHandle {
            when (image) {
                is StampImage.Rgba -> Native.documentAddImageStamp(
                    it, page, rect, image.pixels, intArrayOf(image.width, image.height, image.stride), null, opacity,
                    n, c, a,
                )
                is StampImage.Jpeg -> Native.documentAddImageStamp(
                    it, page, rect, null, intArrayOf(0, 0, 0), image.bytes, opacity, n, c, a,
                )
            }
        }
        return id.utf8()
    }

    /**
     * Moves and resizes the stamp [id] (text or image) of [page]: its appearance is stretched to the new rectangle.
     * Throws [LeyendaException] with [Status.UNSUPPORTED] for other kinds (use [setMarkup]).
     */
    fun setAnnotationRect(page: Int, id: String, x0: Double, y0: Double, x1: Double, y1: Double) {
        val i = id.cString()
        withHandle { Native.documentSetAnnotRect(it, page, i, doubleArrayOf(x0, y0, x1, y1)) }
    }

    /**
     * Replaces the shape, style and texts of the markup annotation [id] of [page] with [markup]; its id, replies,
     * popup and creation date are kept. Throws [LeyendaException] with [Status.ARGUMENT] when the page has no
     * annotation with that id, it is of another kind than [Markup.kind], or [markup] is not valid for the kind.
     */
    fun setMarkup(page: Int, id: String, markup: Markup) {
        val i = id.cString()
        val t = markup.text?.cString()
        val c = markup.contents?.cString()
        val a = markup.author?.cString()
        withHandle {
            Native.documentSetMarkup(
                it, page, i, markup.ints(), markup.quadValues(), markup.points, markup.rect(), markup.floats(), t, c,
                a,
            )
        }
    }

    /**
     * Sets the comment ([Annotation.contents]) of the annotation [id] of [page], of any kind; null or "" removes
     * it. Free text shows its comment, and is drawn again. Throws [LeyendaException] with [Status.ARGUMENT] when
     * the page has no annotation with that id.
     */
    fun setAnnotationContents(page: Int, id: String, contents: String?) {
        val i = id.cString()
        val c = contents?.cString()
        withHandle { Native.documentSetAnnotContents(it, page, i, c) }
    }

    /**
     * The document's comments and markup and, with [fields], its form values, as XFDF (UTF-8). Appearances are not
     * written: an image stamp comes back as a stamp of its name. [fileName] is written as the PDF the data belongs to.
     */
    fun exportXfdf(annotations: Boolean = true, fields: Boolean = true, fileName: String? = null): ByteArray {
        val f = fileName?.cString()
        return withHandle { Native.documentExportXfdf(it, xfdfWhat(annotations, fields), f) }
    }

    /**
     * Reads XFDF: its annotations are added to their pages (replacing those of the same name on the page) and drawn,
     * and the form fields it names are set. One undo step. What cannot be imported is counted in the report. Throws
     * [LeyendaException] with [Status.FORMAT] when the data is not well-formed XFDF.
     */
    fun importXfdf(data: ByteArray, annotations: Boolean = true, fields: Boolean = true): XfdfImportReport {
        val r = withHandle { Native.documentImportXfdf(it, data, xfdfWhat(annotations, fields)) }
        return XfdfImportReport(r[0], r[1], r[2], r[3], r[4], if (r[5] < 0) null else r[5] == 1)
    }

    private fun xfdfWhat(annotations: Boolean, fields: Boolean) = (if (annotations) 1 else 0) or (if (fields) 2 else 0)

    /**
     * Adds an outline item under the item [parent] (null: the top level) before its child [before] (null: last) and
     * returns its index in [outline]. Items are addressed by their index in [outline] as it is before each edit.
     * One undo step. Throws [LeyendaException] with [Status.ARGUMENT] when [OutlineItemEdit.title] is null or an
     * index is out of range.
     */
    fun addOutlineItem(item: OutlineItemEdit, parent: Int? = null, before: Int? = null): Int {
        val t = item.title?.cString()
        return withHandle {
            Native.documentAddOutlineItem(it, parent ?: -1, before ?: -1, t, item.ints(), item.top ?: 0.0, item.rgb())
        }
    }

    /** Sets the title (when not null), style, open state and, when [OutlineItemEdit.page] is set, where item [index] goes. */
    fun setOutlineItem(index: Int, item: OutlineItemEdit) {
        val t = item.title?.cString()
        withHandle { Native.documentSetOutlineItem(it, index, t, item.ints(), item.top ?: 0.0, item.rgb()) }
    }

    /**
     * Moves the outline item [index], with its children, under [parent] (null: the top level) before its child
     * [before] (null: last). Throws [LeyendaException] with [Status.ARGUMENT] when [parent] is the item or one of its
     * descendants.
     */
    fun moveOutlineItem(index: Int, parent: Int? = null, before: Int? = null) =
        withHandle { Native.documentMoveOutlineItem(it, index, parent ?: -1, before ?: -1) }

    /** Deletes the outline item [index] with its children. */
    fun deleteOutlineItem(index: Int) = withHandle { Native.documentDeleteOutlineItem(it, index) }

    /**
     * Hides or shows the annotation [id] of [page], of any kind: tape is lifted and laid again this way. A hidden
     * annotation is not drawn but is still listed. One undo step. Throws [LeyendaException] with [Status.ARGUMENT]
     * when the page has no annotation with that id.
     */
    fun setAnnotationHidden(page: Int, id: String, hidden: Boolean) {
        val i = id.cString()
        withHandle { Native.documentSetAnnotHidden(it, page, i, hidden) }
    }

    /**
     * Puts the annotation [id] of [page] in the layer named [layer], made when the document has none of that name
     * (visible, listed with [layers]); null or "" takes it out of its layer. Hiding the layer hides every
     * annotation in it. One undo step.
     */
    fun setAnnotationLayer(page: Int, id: String, layer: String?) {
        val i = id.cString()
        val l = layer?.cString()
        withHandle { Native.documentSetAnnotLayer(it, page, i, l) }
    }

    /**
     * Attaches [data] as the file [fileName] in an annotation of [page], shown as [icon] (20 x 20 page units) with
     * its top-left corner at ([x], [y]), and returns its id. [Page.annotationFile] reads the file back. Throws
     * [LeyendaException] with [Status.ARGUMENT] for an empty file name or more than 1 GiB.
     */
    fun addFileAttachment(
        page: Int, x: Double, y: Double, data: ByteArray, fileName: String, mimeType: String? = null,
        description: String? = null, icon: FileAttachmentIcon = FileAttachmentIcon.PUSH_PIN, color: Rgb? = null,
        contents: String? = null, author: String? = null,
    ): String {
        val f = fileName.cString()
        val m = mimeType?.cString()
        val d = description?.cString()
        val c = contents?.cString()
        val a = author?.cString()
        val rgb = color?.let { floatArrayOf(it.r, it.g, it.b) }
        return withHandle { Native.documentAddFileAnnot(it, page, x, y, data, f, m, d, icon.code, rgb, c, a) }.utf8()
    }

    /**
     * Sets the form field [name] (fully qualified) to [value] and draws it again; null or "" clears it. Scripts are
     * not run. Throws [LeyendaException] with [Status.ARGUMENT] for an unknown field or a value it does not take.
     */
    fun setField(name: String, value: String?) {
        val n = name.cString()
        val v = value?.cString()
        withHandle { Native.documentSetField(it, n, v) }
    }

    /**
     * Sets the selections of the list [name] that allows several; an empty list clears it. Scripts are not run.
     * Throws [LeyendaException] with [Status.ARGUMENT] for an unknown field or a value it does not take.
     */
    fun setFieldValues(name: String, values: List<String>) {
        val n = name.cString()
        val v = Array(values.size) { values[it].cString() }
        withHandle { Native.documentSetFieldValues(it, n, v) }
    }

    /**
     * Saves the edits as an incremental update: every byte of the file stays as it was and the edits are appended,
     * so signatures stay valid. The file the document was opened from is appended to in place ([Status.IO] if it
     * changed on disk); any other path gets the whole file. The document then stands for the file written. Throws [LeyendaException]
     * with [Status.READ_ONLY] for a damaged document: save it with [saveCopy].
     */
    fun save(path: String) {
        val p = path.cString()
        withHandle { Native.documentSave(it, p) }
    }

    /**
     * Saves as [save] does to a POSIX file descriptor open for writing, which stays the caller's. With [append],
     * [fd] is the file the document was opened from (its size must still be the document's) and the update is
     * appended; otherwise the whole file is written from offset 0. On Android, pass ParcelFileDescriptor.getFd()
     * of a descriptor opened in "rw" mode. Throws [LeyendaException] with [Status.UNSUPPORTED] on Windows.
     */
    fun saveFd(fd: Int, append: Boolean = false) = withHandle { Native.documentSaveFd(it, fd, append) }

    /**
     * Writes the document with its edits as a new file at [path], without earlier revisions; an encrypted document
     * stays encrypted unless [decrypt]. The document still stands for the file it was opened from, edits unsaved.
     */
    fun saveCopy(path: String, decrypt: Boolean = false) {
        val p = path.cString()
        withHandle { Native.documentSaveCopy(it, p, decrypt) }
    }

    /**
     * Writes a new file at [path] where scanned pages (those [Look.CLEAN_SCAN] changes) become one 1-bit image
     * each, drawn as that look draws them; other pages are copied. The outline, form fields, logical structure and
     * the scanned pages' text layers are left out. [resolution] is in pixels per page unit (300 dpi by default, at
     * most 600 dpi). Needs the document's permission to copy its content.
     */
    fun saveCleanScans(path: String, resolution: Double = 300.0 / 72, cancel: CancelToken? = null) {
        val p = path.cString()
        withHandle { h -> withCancel(cancel) { c -> Native.documentSaveCleanScans(h, p, resolution, c) } }
    }

    /**
     * Recognises [count] pages from [first] with [recognizer] and writes the words it finds as invisible text over
     * each page: search, selection, copy and text extraction then work as on any page. The layer carries its
     * provenance ([ocrInfo]): [name] (not empty), [version] and whether the recogniser is [deterministic]; it is
     * replaced when the page is recognised again. Each page is one undo step; [save] writes the layers as an
     * incremental update. [resolution] is in pixels per page unit of the images (72 to 600 dpi); [languages] are
     * passed to the recogniser, for example "es,en"; [clean]: the images in the clean scan look, black and white and
     * level; words below [minConfidence] are left out; pages done before [cancel] fires stay done. Returns the pages
     * that got a layer.
     */
    fun ocr(
        first: Int,
        count: Int,
        recognizer: TextRecognizer,
        name: String,
        version: String? = null,
        deterministic: Boolean = false,
        resolution: Double = 300.0 / 72,
        languages: String? = null,
        pages: OcrPages = OcrPages.SCANS,
        clean: Boolean = true,
        minConfidence: Float = 0f,
        cancel: CancelToken? = null,
    ): Int {
        val n = name.cString()
        val v = version?.cString()
        val l = languages?.cString()
        val sink = ocrSink(recognizer, languages, cancel)
        return withHandle { h ->
            withCancel(cancel) { c ->
                Native.documentOcr(h, first, count, sink, n, v, deterministic, resolution, l, pages.code, clean,
                    minConfidence, c)
            }
        }
    }

    /** The provenance of [page]'s text layer from [ocr]; null when it has none. */
    fun ocrInfo(page: Int): OcrInfo? {
        val i = IntArray(2)
        val s = withHandle { Native.documentOcrInfo(it, page, i) } ?: return null
        return OcrInfo(s[0].utf8(), s[1].utf8(), s[2].utf8(), s[3].utf8(), i[0] != 0, i[1])
    }

    /** Removes [page]'s text layer from [ocr], one undo step; nothing when it has none. */
    fun removeOcr(page: Int) = withHandle { Native.documentRemoveOcr(it, page) }

    /**
     * The pages become [order]: indices of the current pages in their new order. A page not listed is deleted, a
     * page listed elsewhere moves, and a page listed again is copied there with its annotations (not form fields'
     * widgets). Links, outline items and the open action that lead to a deleted page lose that target; page labels
     * follow their pages. One undo step; load again the pages whose generation changed. Throws [LeyendaException]
     * with [Status.UNSUPPORTED] when the page tree cannot be edited (save a copy and open it).
     */
    fun arrangePages(order: List<Int>) = withHandle { Native.documentArrangePages(it, order.toIntArray()) }

    /** Deletes [pages]; at least one page must stay. */
    fun deletePages(pages: Collection<Int>) {
        val gone = pages.toSet()
        arrangePages((0 until pageCountNow()).filter { it !in gone })
    }

    /** Moves [pages], in the order given, to stand before page [index] (the page count: to the end). */
    fun movePages(pages: List<Int>, index: Int) {
        val moved = pages.toSet()
        val rest = (0 until pageCountNow()).filter { it !in moved }
        val at = rest.count { it < index }
        arrangePages(rest.subList(0, at) + pages + rest.subList(at, rest.size))
    }

    /** Copies each of [pages] to stand right after it. */
    fun duplicatePages(pages: Collection<Int>) {
        val copied = pages.toSet()
        arrangePages((0 until pageCountNow()).flatMap { if (it in copied) listOf(it, it) else listOf(it) })
    }

    /** Turns [pages] by [degrees], a multiple of 90, clockwise as the page is shown. One undo step. */
    fun rotatePages(pages: List<Int>, degrees: Int) =
        withHandle { Native.documentRotatePages(it, pages.toIntArray(), degrees) }

    /**
     * Writes a new file at [path] of the pages listed in [order] (as for [arrangePages]), with the document's edits
     * and without its logical structure; [decrypt] as for [saveCopy]. The document itself does not change.
     */
    fun extractPages(order: List<Int>, path: String, decrypt: Boolean = false) {
        val p = path.cString()
        withHandle { Native.documentExtractPages(it, order.toIntArray(), p, decrypt) }
    }

    /**
     * Inserts [count] new pages before page [index] (the page count: after the last), [width] x [height] points
     * (A4 by default), blank or ruled; [spacing] between rules, grid lines or dots in points (0: 24 for rules,
     * 5 mm otherwise). Page labels continue the numbering of the page before them. One undo step.
     */
    fun insertBlankPages(
        index: Int,
        count: Int = 1,
        width: Double = 595.2756,
        height: Double = 841.8898,
        template: PageTemplate = PageTemplate.BLANK,
        spacing: Double = 0.0,
    ) = withHandle { Native.documentInsertBlankPages(it, index, count, width, height, template.ordinal, spacing) }

    /**
     * Inserts copies of pages of [other] (indices in that order; null: all of them) before page [index] (the page
     * count: to merge the documents). The copies take what they use, their annotations other than form fields'
     * widgets and their layers; links lead to the copies of the pages they led to, and are left out when that page
     * is not copied. [other] is only read and may be closed after. One undo step. Throws [LeyendaException] with
     * [Status.READ_ONLY] when the other document's permissions do not allow copying its content.
     */
    fun insertPages(other: Document, index: Int, pages: List<Int>? = null) = withHandle { h ->
        other.withHandle { s -> Native.documentInsertPages(h, index, s, pages?.toIntArray()) }
    }

    /** Every page of [other] copied after the last page, as [insertPages]. */
    fun append(other: Document) = insertPages(other, pageCountNow())

    /**
     * Margins beyond page [index], to write beside it, in points as the page is shown (after its rotation), measured
     * from its original size. The page grows; its content stays; the trim box stays the original page.
     * [PageMargins.ZERO] gives the page its original size back. Throws [LeyendaException] with [Status.READ_ONLY] on
     * a signed document: save a copy and open it. One undo step; lay the pages out again.
     */
    fun setPageMargins(index: Int, margins: PageMargins) = withHandle {
        Native.documentSetPageMargins(it, index, doubleArrayOf(margins.left, margins.top, margins.right, margins.bottom))
    }

    /** The margins set on page [index]; [PageMargins.ZERO] when none. */
    fun pageMargins(index: Int): PageMargins {
        val m = DoubleArray(4)
        withHandle { Native.documentPageMargins(it, index, m) }
        return PageMargins(m[0], m[1], m[2], m[3])
    }

    private fun pageCountNow(): Int {
        completePages()
        return pageCount
    }

    /**
     * Interprets page [index] once.
     *
     * @param annotations which annotation appearances are drawn
     * @param text collect the page's text for [Page.text]
     * @param intent what the page is loaded for: it selects the annotations drawn by their flags and the initial
     *   visibility of layers (also of renders without [RenderOptions.layers], of the page's text and of its images)
     * @param progress hears of [Stage.CONTENTS] as the page's contents are interpreted
     */
    fun loadPage(
        index: Int,
        annotations: AnnotationFilter = AnnotationFilter.ALL,
        text: Boolean = true,
        intent: RenderIntent = RenderIntent.VIEW,
        cancel: CancelToken? = null,
        progress: ProgressListener? = null,
    ): Page = withHandle { h ->
        withCancel(cancel) { c ->
            Page(Native.pageLoad(h, index, annotations.ordinal, text, intent.ordinal, c, progress.sink()), index)
        }
    }
}
