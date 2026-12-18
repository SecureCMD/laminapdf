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
