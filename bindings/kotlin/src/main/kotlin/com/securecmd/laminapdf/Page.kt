// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.laminapdf

import java.nio.ByteBuffer

/**
 * A page's crop box (or media box) in page units, 1/72 inch, and its clockwise rotation (0, 90, 180 or 270).
 * The matrices map page units to bitmap pixels: x' = a x + c y + e, y' = b x + d y + f, as [a, b, c, d, e, f].
 */
data class PageBox(val x0: Double, val y0: Double, val x1: Double, val y1: Double, val rotate: Int) {
    /** Width as displayed, with the rotation. */
    val width: Double
        get() = if (rotate % 180 == 0) x1 - x0 else y1 - y0

    /** Height as displayed, with the rotation. */
    val height: Double
        get() = if (rotate % 180 == 0) y1 - y0 else x1 - x0

    /**
     * The matrix that fits the rotated page to [widthPx] pixels wide, magnified [zoom] times around the centre
     * (zoom <= 1: no magnification). The bitmap height for it is [fitHeight].
     */
    fun fitMatrix(widthPx: Int, zoom: Double = 1.0): DoubleArray =
        DoubleArray(6).also { Native.fitMatrix(values(), widthPx, zoom, it) }

    fun fitHeight(widthPx: Int): Int = Native.fitHeight(values(), widthPx)

    /**
     * The matrix that draws the region x0,y0-x1,y1 (page units) of the page [widthPx] pixels wide, with the
     * page's rotation, and the bitmap height for it (0 for an empty region).
     */
    fun regionMatrix(x0: Double, y0: Double, x1: Double, y1: Double, widthPx: Int): RegionMatrix {
        val m = DoubleArray(6)
        val h = Native.regionMatrix(values(), x0, y0, x1, y1, widthPx, m)
        return RegionMatrix(m, h)
    }

    private fun values() = doubleArrayOf(x0, y0, x1, y1, rotate.toDouble())

    internal companion object {
        fun of(v: DoubleArray) = PageBox(v[0], v[1], v[2], v[3], v[4].toInt())
    }
}

/** A matrix from [PageBox.regionMatrix] and the bitmap height it needs. */
class RegionMatrix(val matrix: DoubleArray, val height: Int)

/** Byte order of rendered pixels, 4 bytes per pixel. */
enum class PixelFormat(internal val code: Int) {
    /** BGRA premultiplied on Apple platforms and Windows, else RGBA premultiplied. */
    NATIVE(0),

    /** The layout of Android's Bitmap.Config.ARGB_8888 (copyPixelsFromBuffer). */
    RGBA_PREMULTIPLIED(1),
    BGRA_PREMULTIPLIED(2),

    /** Straight alpha. */
    RGBA(3),

    /** Straight alpha. */
    BGRA(4),
}

/**
 * @property background 0xAARRGGBB painted first (default opaque white). With alpha 0 the bitmap's current
 *   pixels are the backdrop ([Page.renderInto] only); they must then be opaque.
 * @property threads 0 = the context's default; 1 = the calling thread only
 * @property thinLines false: lines thinner than a pixel are drawn 1 px opaque; true: by coverage
 */
data class RenderOptions(
    val background: Int = 0xFFFFFFFF.toInt(),
    val threads: Int = 0,
    val thinLines: Boolean = false,
    val format: PixelFormat = PixelFormat.RGBA_PREMULTIPLIED,
    val cancel: CancelToken? = null,
)

/** Rendered pixels: [height] rows of [stride] bytes, 4 bytes per pixel in [format]. */
class Bitmap(val width: Int, val height: Int, val stride: Int, val format: PixelFormat, val pixels: ByteArray) {
    /** The pixels as 0xAARRGGBB with straight alpha, row after row (for Android's Bitmap.createBitmap or setRGB). */
    fun argb(): IntArray {
        val out = IntArray(width * height)
        val bgr = format == PixelFormat.BGRA || format == PixelFormat.BGRA_PREMULTIPLIED ||
            (format == PixelFormat.NATIVE && nativeIsBgra)
        val premultiplied = format != PixelFormat.RGBA && format != PixelFormat.BGRA
        for (y in 0 until height) {
            var at = y * stride
            for (x in 0 until width) {
                var r = pixels[at].toInt() and 0xFF
                val g = pixels[at + 1].toInt() and 0xFF
                var b = pixels[at + 2].toInt() and 0xFF
                val a = pixels[at + 3].toInt() and 0xFF
                if (bgr) r = b.also { b = r }
                if (premultiplied && a in 1..254) {
                    out[y * width + x] = (a shl 24) or (unpremultiply(r, a) shl 16) or (unpremultiply(g, a) shl 8) or
                        unpremultiply(b, a)
                } else {
                    out[y * width + x] = (a shl 24) or (r shl 16) or (g shl 8) or b
                }
                at += 4
            }
        }
        return out
    }

    private fun unpremultiply(c: Int, a: Int) = minOf(255, (c * 255 + a / 2) / a)

    private companion object {
        val nativeIsBgra: Boolean = System.getProperty("os.name").orEmpty().let {
            it.startsWith("Mac") || it.startsWith("Windows")
        }
    }
}

/**
 * A page interpreted once by [Document.loadPage]. It is immutable: any number of threads may render it at the
 * same time. It keeps its document alive until it is closed.
 */
class Page internal constructor(handle: Long, val index: Int) : NativeObject(handle, "Page") {
    override fun destroy(handle: Long) = Native.pageClose(handle)

    val box: PageBox
        get() {
            val v = DoubleArray(5)
            withHandle { Native.pageBox(it, v) }
            return PageBox.of(v)
        }

    /** Content that limits left out while loading or rendering (the C API's LP_DROP_* bits); 0 when none. */
    val dropped: Int
        get() = withHandle { Native.pageDropped(it) }

    /** Renders the page fitted to [width] pixels wide (see [PageBox.fitMatrix]). */
    fun render(width: Int, zoom: Double = 1.0, options: RenderOptions = RenderOptions()): Bitmap {
        val b = box
        return render(b.fitMatrix(width, zoom), width, b.fitHeight(width), options)
    }

    /** Renders the region x0,y0-x1,y1 (page units) [width] pixels wide (see [PageBox.regionMatrix]). */
    fun renderRegion(
        x0: Double, y0: Double, x1: Double, y1: Double, width: Int, options: RenderOptions = RenderOptions(),
    ): Bitmap {
        val r = box.regionMatrix(x0, y0, x1, y1, width)
        if (r.height <= 0) throw LaminaException(Status.ARGUMENT, "empty region")
        return render(r.matrix, width, r.height, options)
    }

    /** Renders with [matrix] (page units to pixels) into a new [width] x [height] bitmap. */
    fun render(matrix: DoubleArray, width: Int, height: Int, options: RenderOptions = RenderOptions()): Bitmap {
        require(matrix.size == 6) { "matrix needs 6 values" }
        require(width > 0 && height > 0 && width.toLong() * height * 4 <= Int.MAX_VALUE) { "bad bitmap size" }
        val pixels = ByteArray(width * height * 4)
        withHandle { h ->
            withCancel(options.cancel) { c ->
                Native.pageRender(
                    h, pixels, width, height, width * 4, options.format.code, matrix, options.background,
                    options.threads, options.thinLines, c,
                )
            }
        }
        return Bitmap(width, height, width * 4, options.format, pixels)
    }

    /**
     * Renders with [matrix] into [buffer], a direct ByteBuffer of [height] rows of [stride] bytes from its start
     * (its position is ignored), for example memory shared with a surface or a platform bitmap.
     */
    fun renderInto(
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        matrix: DoubleArray,
        stride: Int = width * 4,
        options: RenderOptions = RenderOptions(),
    ) {
        require(buffer.isDirect) { "the buffer must be direct" }
        require(matrix.size == 6) { "matrix needs 6 values" }
        withHandle { h ->
            withCancel(options.cancel) { c ->
                Native.pageRenderBuffer(
                    h, buffer, width, height, stride, options.format.code, matrix, options.background,
                    options.threads, options.thinLines, c,
                )
            }
        }
    }

    /**
     * The page's text in reading order. It lives on after the page is closed. Throws [LaminaException] with
     * [Status.UNSUPPORTED] when the page was loaded without text.
     */
    fun text(): Text = withHandle { Text(Native.pageText(it)) }
}
