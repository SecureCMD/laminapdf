// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.laminapdf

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
    return Annotation(
        type, x0, y0, x1, y1, contents, author, subject, name, modified, created, state, stateModel, inReplyTo,
        replyIsGroup, popup, parent, flags, if (hasColor) color else null, opacity, quads, hasFile, fileName, fileSize,
    )
}

internal fun Packed.attachment(): Attachment =
    Attachment(string(), string(), string(), string(), string(), long())
