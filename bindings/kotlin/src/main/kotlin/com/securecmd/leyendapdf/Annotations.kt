// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/**
 * An annotation of a page, as data. Indices ([inReplyTo], [popup], [parent]) refer to the list it comes from;
 * absent strings are "".
 *
 * @property type "Text", "Highlight", "Underline", "StrikeOut", "FreeText", "Ink", "Popup", "FileAttachment",
 *   "Link", "Widget", …
 * @property contents the comment text
 * @property name unique name within the page (/NM)
 * @property modified dates as written, e.g. "D:20240131120000+01'00'" (also [created])
 * @property state a review state set by a reply: "Accepted", "Rejected", "Completed", …
 * @property stateModel "Review" or "Marked"
 * @property inReplyTo the annotation this one replies to; null when none
 * @property replyIsGroup grouped with [inReplyTo] rather than replying to it
 * @property popup its popup annotation; null when none
 * @property parent for a popup, the annotation it shows; null otherwise
 * @property flags the annotation flags of interest to a reader: [HIDDEN], [PRINT], [NO_VIEW], [READ_ONLY], [LOCKED]
 * @property color null when the annotation has none
 * @property quads text markup quadrilaterals
 * @property hasFile a file attachment: [fileName], [fileSize] and [Page.annotationFile]
 * @property fileSize as declared; -1 when not given
 * @property layer the layer (optional content) it is in; "" when none
 * @property markupKind the kind [Document.setMarkup] takes for it ([MarkupKind.TAPE] for tape,
 *   [MarkupKind.REPLACE] for a caret with struck-out text grouped with it); null for other annotations
 * @property inkWords the words read in an ink annotation ([Document.setInkText])
 * @property snapped a markup made from ink by [Document.snapInk] ([Document.unsnapInk] turns it back)
 */
data class Annotation(
    val type: String,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val contents: String,
    val author: String,
    val subject: String,
    val name: String,
    val modified: String,
    val created: String,
    val state: String,
    val stateModel: String,
    val inReplyTo: Int?,
    val replyIsGroup: Boolean,
    val popup: Int?,
    val parent: Int?,
    val flags: Int,
    val color: Rgb?,
    val opacity: Float,
    val quads: List<Quad>,
    val hasFile: Boolean,
    val fileName: String,
    val fileSize: Long,
    val layer: String = "",
    val markupKind: MarkupKind? = null,
    val inkWords: List<InkWord> = emptyList(),
    val snapped: Boolean = false,
) {
    companion object {
        const val HIDDEN = 2
        const val PRINT = 4
        const val NO_VIEW = 32
        const val READ_ONLY = 64
        const val LOCKED = 128
    }
}

/**
 * A file attached to the document. Absent strings are "".
 *
 * @property mime e.g. "application/pdf"
 * @property created dates as written (also [modified])
 * @property fileSize as declared; -1 when not given
 */
data class Attachment(
    val name: String,
    val description: String,
    val mime: String,
    val created: String,
    val modified: String,
    val fileSize: Long,
)

/** How ink is laid over the page ([InkStyle.blend]). */
enum class InkBlend {
    /** Painted over: a pen. */
    NORMAL,

    /** Multiplied with what is under it: a highlighter. */
    MULTIPLY,
}

/**
 * The look of an ink annotation ([Document.addInk], [Document.setInkStyle]).
 *
 * @property color components from 0 to 1
 * @property width the stroke width in page units, above 0
 * @property opacity from 0 to 1
 */
data class InkStyle(
    val color: Rgb = Rgb(0f, 0f, 0f),
    val width: Float = 2f,
    val opacity: Float = 1f,
    val blend: InkBlend = InkBlend.NORMAL,
) {
    internal fun values() = floatArrayOf(color.r, color.g, color.b, width, opacity)
}

/**
 * A stroke of an ink annotation.
 *
 * @property points x, y pairs in page units (the space of [Annotation.x0]); at least one point
 * @property widths one width per point (pen pressure), or null for the style's width
 */
class InkStroke(val points: FloatArray, val widths: FloatArray? = null) {
    init {
        require(points.isNotEmpty() && points.size % 2 == 0) { "points must be x, y pairs" }
        require(widths == null || widths.size == points.size / 2) { "one width per point" }
    }

    /** The number of points. */
    val count: Int
        get() = points.size / 2

    override fun toString() = "InkStroke(points=${points.contentToString()}, widths=${widths?.contentToString()})"

    companion object {
        /**
         * Whether a stroke ([points], x, y pairs) looks like a scribble, drawn back and forth over something, so that
         * the app can erase what it covers ([Document.erase] by stroke along it, with annotations) instead of adding
         * it.
         */
        fun isScribble(points: FloatArray): Boolean = Native.strokeIsScribble(points)
    }
}

/** How [Document.erase] erases. */
enum class EraseMode(internal val code: Int) {
    /** The ink strokes the track touches go, whole. */
    STROKE(0),

    /** The parts of strokes within the radius of the track go, splitting strokes. */
    AREA(1),
}

/** What an [InkShape] is. */
enum class InkShapeKind(internal val code: Int) {
    LINE(1),

    /** A line with a head drawn at one end (or both). */
    ARROW(2),

    /** [InkShape.points]: its 4 corners. */
    RECTANGLE(3),

    /** [InkShape.points]: 32 around it. */
    ELLIPSE(4),

    /** Closed, 3 to 8 corners. */
    POLYGON(5),

    /** Open, 3 to 8 vertices. */
    POLYLINE(6),
}

/**
 * A shape fitted to hand-drawn ink ([InkShape.fit]), to be stored as a markup annotation ([Document.addShape]).
 *
 * @property points x, y pairs in page units: line ends (tail first), corners or vertices; at most 32 points
 * @property box a level rectangle or ellipse: its box; otherwise the points' box
 * @property level a rectangle or ellipse with its sides along the page's axes (within 10 degrees)
 * @property error the mean distance of the ink from the shape, as a fraction of its size
 */
data class InkShape(
    val kind: InkShapeKind,
    val points: FloatArray,
    val box: PageRect,
    val level: Boolean = false,
    val arrowStart: Boolean = false,
    val arrowEnd: Boolean = false,
    val error: Double = 0.0,
) {
    companion object {
        /**
         * The line, arrow, rectangle, ellipse, polygon or polyline [strokes] draw, by geometric fitting (for example
         * when the pen is held still at the end of a stroke); null when nothing fits (keep the ink). [tolerance]:
         * how far the ink may stray, as a fraction of the shape's size; 0 for the default.
         */
        fun fit(strokes: List<InkStroke>, tolerance: Double = 0.0): InkShape? {
            if (strokes.isEmpty()) throw LeyendaException(Status.ARGUMENT, "no strokes")
            val xy = FloatArray(64)
            val r = Native.fitShape(Array(strokes.size) { strokes[it].points }, Array(strokes.size) { strokes[it].widths },
                tolerance, xy)
            val kind = InkShapeKind.entries.firstOrNull { it.code == r[0].toInt() } ?: return null
            val n = r[1].toInt().coerceIn(0, 32)
            return InkShape(kind, xy.copyOf(2 * n), PageRect(r[5], r[6], r[7], r[8]), r[2] != 0.0, r[3] != 0.0,
                r[4] != 0.0, r[9])
        }
    }
}

/** The kind of a markup annotation ([Markup.kind]), with the defaults a new one of the kind takes. */
enum class MarkupKind(
    internal val code: Int,
    /** The usual colour of the kind. */
    val defaultColor: Rgb,
    /** The usual line or border width of the kind, in page units. */
    val defaultWidth: Float = 1f,
) {
    /** Text markup over [Markup.quads]. */
    HIGHLIGHT(1, Rgb(1f, 0.9f, 0.2f)),

    /** Text markup over [Markup.quads]. */
    UNDERLINE(2, Rgb(0f, 0.45f, 0.9f)),

    /** Text markup over [Markup.quads]. */
    STRIKE_OUT(3, RED),

    /** Text markup over [Markup.quads]. */
    SQUIGGLY(4, RED),

    /** A sticky note: [Markup.points] holds its icon's top-left corner. */
    NOTE(5, Rgb(1f, 0.85f, 0.25f)),

    /**
     * Text shown on the page: the rectangle, [Markup.text], [Markup.fontSize], [Markup.intent] and
     * [Markup.alignment]; a callout's line: [Markup.points] (its tip, then optionally a knee) and [Markup.lineStart].
     */
    FREE_TEXT(6, Rgb(0f, 0f, 0f), 0f),

    /** A line: [Markup.points] holds its two ends. */
    LINE(7, RED),

    /** A rectangle. */
    SQUARE(8, RED),

    /** The ellipse inscribed in the rectangle. */
    CIRCLE(9, RED),

    /** A closed shape: [Markup.points] holds its vertices (3 or more). */
    POLYGON(10, RED),

    /** An open shape: [Markup.points] holds its vertices (2 or more). */
    POLYLINE(11, RED),

    /** A stamp: the rectangle and [Markup.text]. */
    STAMP(12, Rgb(0.75f, 0.1f, 0.1f), 2f),

    /** Text inserted: a caret after the last of [Markup.quads]; [Markup.text] is what to insert. */
    CARET(13, Rgb(0.1f, 0.35f, 0.85f)),

    /**
     * Text replaced: [Markup.quads] struck out and a caret after them, one annotation for
     * [Document.deleteAnnotation]; [Markup.text] is the replacement.
     */
    REPLACE(14, Rgb(0.1f, 0.35f, 0.85f)),

    /**
     * Tape: an opaque strip of [Markup.color] over the rectangle; [Document.setAnnotationHidden] lifts it and lays
     * it again.
     */
    TAPE(15, Rgb(0.62f, 0.72f, 0.84f), 0f),
    ;

    internal companion object {
        fun ofCode(code: Int): MarkupKind? = entries.firstOrNull { it.code == code }
    }
}

/** The icon of a file attachment annotation ([Document.addFileAttachment]). */
enum class FileAttachmentIcon(internal val code: Int) { PUSH_PIN(0), PAPERCLIP(1), GRAPH(2), TAG(3) }

/** What a free text annotation is ([Markup.intent]). */
enum class FreeTextIntent {
    /** A text box. */
    BOX,

    /** Typewriter text. */
    TYPEWRITER,

    /** A box with a line to a point. */
    CALLOUT,
}

/** How free text lines up in its box ([Markup.alignment]). */
enum class FreeTextAlignment { LEFT, CENTER, RIGHT }

private val RED get() = Rgb(0.85f, 0.1f, 0.1f)

/** How a line or polyline ends ([Markup.lineStart], [Markup.lineEnd]). */
enum class LineEnding {
    /** A plain end. */
    NONE,

    /** An open arrowhead. */
    OPEN_ARROW,

    /** A closed arrowhead, filled with [Markup.fill] when there is one. */
    CLOSED_ARROW,

    /** A circle, filled with [Markup.fill] when there is one. */
    CIRCLE,

    /** A square, filled with [Markup.fill] when there is one. */
    SQUARE,
}

/**
 * A markup annotation other than ink ([Document.addMarkup], [Document.setMarkup]). What a kind uses is described
 * by [MarkupKind]; the rest is ignored. Defaults are the kind's usual ones.
 *
 * @property quads text markup: the text's quadrilaterals, as the text API gives them
 * @property points x, y pairs in page units
 * @property x0 the rectangle in page units (also [y0], [x1], [y1])
 * @property color the mark, the line or border, or the text; components from 0 to 1
 * @property opacity from 0 to 1
 * @property width lines and borders in page units (0: no border on free text and stamps)
 * @property fill shapes, closed line endings and free text are filled with it; null for none
 * @property lineStart lines and polylines (also [lineEnd])
 * @property fontSize free text
 * @property text free text and stamps: the text shown (drawn in Helvetica; characters outside Windows-1252 as '?');
 *   carets and replaced text: the text to put in
 * @property contents the comment, or null
 * @property author or null
 * @property intent free text: a box, typewriter text or a callout
 * @property alignment free text
 */
data class Markup(
    val kind: MarkupKind,
    val quads: List<Quad> = emptyList(),
    val points: FloatArray = FloatArray(0),
    val x0: Double = 0.0,
    val y0: Double = 0.0,
    val x1: Double = 0.0,
    val y1: Double = 0.0,
    val color: Rgb = kind.defaultColor,
    val opacity: Float = 1f,
    val width: Float = kind.defaultWidth,
    val fill: Rgb? = null,
    val lineStart: LineEnding = LineEnding.NONE,
    val lineEnd: LineEnding = LineEnding.NONE,
    val fontSize: Float = 12f,
    val text: String? = if (kind == MarkupKind.STAMP) "Approved" else null,
    val contents: String? = null,
    val author: String? = null,
    val intent: FreeTextIntent = FreeTextIntent.BOX,
    val alignment: FreeTextAlignment = FreeTextAlignment.LEFT,
) {
    init {
        require(points.size % 2 == 0) { "points must be x, y pairs" }
    }

    override fun equals(other: Any?): Boolean =
        this === other || other is Markup && kind == other.kind && quads == other.quads &&
            points.contentEquals(other.points) && x0 == other.x0 && y0 == other.y0 && x1 == other.x1 &&
            y1 == other.y1 && color == other.color && opacity == other.opacity && width == other.width &&
            fill == other.fill && lineStart == other.lineStart && lineEnd == other.lineEnd &&
            fontSize == other.fontSize && text == other.text && contents == other.contents && author == other.author &&
            intent == other.intent && alignment == other.alignment

    override fun hashCode(): Int =
        listOf(kind, quads, points.contentHashCode(), x0, y0, x1, y1, color, opacity, width, fill, lineStart, lineEnd,
            fontSize, text, contents, author, intent, alignment).hashCode()

    override fun toString() =
        "Markup(kind=$kind, quads=$quads, points=${points.contentToString()}, x0=$x0, y0=$y0, x1=$x1, y1=$y1, " +
            "color=$color, opacity=$opacity, width=$width, fill=$fill, lineStart=$lineStart, lineEnd=$lineEnd, " +
            "fontSize=$fontSize, text=$text, contents=$contents, author=$author, intent=$intent, " +
            "alignment=$alignment)"

    companion object {
        /** A markup of [kind] with the kind's defaults. */
        fun of(kind: MarkupKind) = Markup(kind)

        /** The standard stamp names (ISO 32000-2), "Approved" first. */
        val standardStamps: List<String> by lazy {
            generateSequence(0) { it + 1 }.map { Native.standardStamp(it) }.takeWhile { it != null }
                .map { it!!.utf8() }.toList()
        }

        /**
         * A stamp for a standard name (or its label, "Not Approved"), with its label and usual colour; for any other
         * name a stamp showing that text. A second line of [text] (who, when) shows smaller under the first.
         */
        fun stamp(name: String, x0: Double = 0.0, y0: Double = 0.0, x1: Double = 0.0, y1: Double = 0.0): Markup {
            val rgb = FloatArray(3)
            val label = Native.stampLabel(name.cString(), rgb)?.utf8()
            return if (label == null) Markup(MarkupKind.STAMP, x0 = x0, y0 = y0, x1 = x1, y1 = y1, text = name)
            else Markup(MarkupKind.STAMP, x0 = x0, y0 = y0, x1 = x1, y1 = y1, text = label,
                color = Rgb(rgb[0], rgb[1], rgb[2]))
        }
    }

    internal fun ints() =
        intArrayOf(kind.code, if (fill != null) 1 else 0, lineStart.ordinal, lineEnd.ordinal, intent.ordinal, alignment.ordinal)

    internal fun quadValues(): DoubleArray {
        val v = DoubleArray(quads.size * 8)
        quads.forEachIndexed { i, q ->
            doubleArrayOf(q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3).copyInto(v, i * 8)
        }
        return v
    }

    internal fun rect() = doubleArrayOf(x0, y0, x1, y1)

    internal fun floats(): FloatArray {
        val f = fill ?: Rgb(0f, 0f, 0f)
        return floatArrayOf(color.r, color.g, color.b, opacity, width, f.r, f.g, f.b, fontSize)
    }
}

internal fun Packed.annotation(): Annotation {
    val type = string()
    val contents = string()
    val author = string()
    val subject = string()
    val name = string()
    val modified = string()
    val created = string()
    val state = string()
    val stateModel = string()
    val fileName = string()
    val x0 = double()
    val y0 = double()
    val x1 = double()
    val y1 = double()
    val inReplyTo = int().takeIf { it >= 0 }
    val replyIsGroup = bool()
    val popup = int().takeIf { it >= 0 }
    val parent = int().takeIf { it >= 0 }
    val flags = int()
    val hasColor = bool()
    val color = rgb()
    val opacity = float()
    val hasFile = bool()
    val fileSize = long()
    val quads = quads()
    val layer = string()
    val markupKind = MarkupKind.ofCode(int())
    val inkWords = list { InkWord(string(), quad()) }
    val snapped = bool()
    return Annotation(
        type, x0, y0, x1, y1, contents, author, subject, name, modified, created, state, stateModel, inReplyTo,
        replyIsGroup, popup, parent, flags, if (hasColor) color else null, opacity, quads, hasFile, fileName, fileSize,
        layer, markupKind, inkWords, snapped,
    )
}

/** The tool a stroke was drawn with ([InkSnapOptions.tool]). */
enum class InkSnapTool {
    /** Underlines and strike-throughs. */
    PEN,

    /** Covers: highlights. */
    HIGHLIGHTER,
}

/**
 * How a stroke is matched to text ([Text.snapInk], [Page.snapInkToImageText]).
 *
 * @property width the pen's width, page units; a pen as wide as half the letters highlights
 * @property maxAngle degrees between the stroke and the line
 * @property byChar clip to characters rather than whole words (text only)
 */
data class InkSnapOptions(
    val tool: InkSnapTool = InkSnapTool.PEN,
    val width: Double = 1.0,
    val maxAngle: Double = 10.0,
    val byChar: Boolean = false,
) {
    internal fun values() = doubleArrayOf(tool.ordinal.toDouble(), width, maxAngle, if (byChar) 1.0 else 0.0)
}

/**
 * A hand-drawn stroke matched to the line of text it targets, as a text markup ([Document.snapInk]).
 *
 * @property kind [MarkupKind.UNDERLINE], [MarkupKind.STRIKE_OUT], [MarkupKind.SQUIGGLY] or [MarkupKind.HIGHLIGHT]
 * @property first the characters covered ([Text.snapInk]: text indices) or the words ([Page.snapInkToImageText]),
 *   [count] of them
 * @property quads one per line, or per piece of a line mixing directions; at most 16
 * @property margin how clearly the line won over the next reading, 0 to 1
 */
data class InkSnap(val kind: MarkupKind, val first: Int, val count: Int, val quads: List<Quad>, val margin: Double = 1.0) {
    internal companion object {
        // null for kind 0 (keep the ink)
        fun read(v: DoubleArray): InkSnap? {
            val kind = MarkupKind.ofCode(v[0].toInt()) ?: return null
            val quads = List(v[3].toInt()) {
                val d = 5 + 8 * it
                Quad(v[d], v[d + 1], v[d + 2], v[d + 3], v[d + 4], v[d + 5], v[d + 6], v[d + 7])
            }
            return InkSnap(kind, v[1].toInt(), v[2].toInt(), quads, v[4])
        }
    }
}

/** A word read in handwriting, and where it lies (page units, as the text API gives quads). */
data class InkWord(val text: String, val quad: Quad)

/**
 * A match found by [Page.findInInk] in the handwritten notes of a page.
 *
 * @property annotation the annotation's index in [Page.annotations]
 * @property firstWord the words it covers, as indices of the annotation's [Annotation.inkWords] (also [wordCount])
 * @property quad covering those words
 */
data class InkMatch(val annotation: Int, val firstWord: Int, val wordCount: Int, val quad: Quad)

internal fun Packed.attachment(): Attachment =
    Attachment(string(), string(), string(), string(), string(), long())

/** The picture of an image stamp. */
sealed class StampImage {
    /** R G B A bytes (straight alpha), rows [stride] bytes apart; transparent pixels show the page (stickers). */
    class Rgba(val pixels: ByteArray, val width: Int, val height: Int, val stride: Int = width * 4) : StampImage()

    /** A JPEG file, kept as it is. */
    class Jpeg(val bytes: ByteArray) : StampImage()
}

/**
 * What an outline item shows and where it goes ([Document.addOutlineItem], [Document.setOutlineItem]).
 *
 * @property title required when adding; null leaves it unchanged when setting
 * @property page the page it goes to; null: none when adding, unchanged when setting
 * @property top the page height shown at the top of the window, page units; null: the whole page fits
 * @property open its children shown by default
 * @property color null: black
 */
data class OutlineItemEdit(
    val title: String? = null,
    val page: Int? = null,
    val top: Double? = null,
    val open: Boolean = false,
    val bold: Boolean = false,
    val italic: Boolean = false,
    val color: Rgb? = null,
) {
    internal fun ints() = intArrayOf(
        page ?: -1, if (top != null) 1 else 0, if (open) 1 else 0, if (bold) 1 else 0, if (italic) 1 else 0,
    )

    internal fun rgb() = color?.let { floatArrayOf(it.r, it.g, it.b) }
}

/**
 * What [Document.importXfdf] did.
 *
 * @property annotationsReplaced annotations of the same name on the same page, replaced
 * @property annotationsSkipped of a kind not imported, on a page the document does not have, or not drawable
 * @property fieldsSkipped not in the form, or a value the field does not take
 * @property sameDocument whether the XFDF names this document (by its file identifier); null when unknown
 */
data class XfdfImportReport(
    val annotationsAdded: Int,
    val annotationsReplaced: Int,
    val annotationsSkipped: Int,
    val fieldsSet: Int,
    val fieldsSkipped: Int,
    val sameDocument: Boolean?,
)
