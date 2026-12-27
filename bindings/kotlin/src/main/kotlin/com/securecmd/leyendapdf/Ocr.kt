// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/**
 * A word a [TextRecognizer] found in an image: its [text] and its [quad] in image pixels from the top left, y down,
 * corners along the text's direction: (x0, y0) top left, (x1, y1) top right, (x2, y2) bottom right, (x3, y3) bottom
 * left; [confidence] 0-1, null when the recogniser does not say.
 */
data class OcrWord(val text: String, val quad: Quad, val confidence: Float? = null)

/**
 * Finds the words in an image of a page, for [Document.ocr]: [image] in [PixelFormat.RGBA], opaque; [languages] and
 * [cancel] as [Document.ocr] was given them. Called on the thread that called [Document.ocr], one page after
 * another; what it throws, [Document.ocr] throws.
 */
fun interface TextRecognizer {
    fun recognize(image: Bitmap, languages: String?, cancel: CancelToken?): List<OcrWord>
}

/** Which pages [Document.ocr] recognises. */
enum class OcrPages(internal val code: Int) {
    /** Scanned pages without text of their own, and pages recognised before. */
    SCANS(0),

    /** Any page without text of its own. */
    NO_TEXT(1),

    /** Every page. */
    ALL(2),
}

/** The provenance of a page's text layer from [Document.ocr]; [date] is a PDF date. */
data class OcrInfo(
    val provider: String,
    val version: String,
    val languages: String,
    val date: String,
    val deterministic: Boolean,
    val words: Int,
)

internal fun ocrSink(recognizer: TextRecognizer, languages: String?, cancel: CancelToken?) =
    OcrSink { pixels, width, height ->
        val words = recognizer.recognize(Bitmap(width, height, width * 4, PixelFormat.RGBA, pixels), languages, cancel)
        val quads = DoubleArray(8 * words.size)
        words.forEachIndexed { i, w ->
            val q = w.quad
            doubleArrayOf(q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3).copyInto(quads, 8 * i)
        }
        arrayOf(
            Array(words.size) { words[it].text.cString() }, quads,
            FloatArray(words.size) { words[it].confidence ?: -1f },
        )
    }
