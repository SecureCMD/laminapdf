// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

import java.nio.ByteBuffer

/**
 * A page's crop box (or media box) in page units, 1/72 inch, and its clockwise rotation (0, 90, 180 or 270).
 * The matrices map page units to bitmap pixels: x' = a x + c y + e, y' = b x + d y + f, as [a, b, c, d, e, f].
 */
/** A rectangle in page units, 1/72 inch. */
data class PageRect(val x0: Double, val y0: Double, val x1: Double, val y1: Double)

/** How a viewport measures: nothing (page units), a scale, or a map's coordinates. */
enum class MeasureKind(val code: Int) {
    NONE(0), SCALE(1), GEO(2);

    companion object {
        fun of(code: Int) = entries.firstOrNull { it.code == code } ?: NONE
    }
}

/**
 * A region of a page with its own measurement ([Page.viewports]). [ratio]: a scale as the file writes it;
 * [units]: a scale's coordinate units; [crs]: a map's coordinate system (WKT or EPSG:n).
 */
data class PageViewport(
    val index: Int,
    val name: String,
    val kind: MeasureKind,
    val bounds: PageRect,
    val ratio: String,
    val units: String,
    val lengthUnits: String,
    val areaUnits: String,
    val crs: String,
)

/** A page point in its viewport's measurement ([Page.measurePoint]): [x], [y] for a scale, degrees for a map. */
data class MeasurePoint(val viewport: Int?, val kind: MeasureKind, val x: Double, val y: Double, val latitude: Double, val longitude: Double)

/** A length or an area ([Page.measureLength], [Page.measureArea]); [viewport] null: page units. */
data class Measurement(val viewport: Int?, val kind: MeasureKind, val value: Double, val units: String)

/**
 * How [Page.diff] compares: [resolution] pixels per page unit; [threshold] 1-255, the channel difference that
 * counts; [antialias]: edges moved by less than a pixel and smoothing are not differences; differences about [merge]
 * page units apart form one region; regions under [minPixels] are left out; [maxShift] page units the second page
 * may be moved by, as a whole, to line it up.
 */
data class DiffOptions(
    val resolution: Double = 2.0,
    val threshold: Int = 32,
    val antialias: Boolean = true,
    val merge: Double = 6.0,
    val minPixels: Int = 3,
    val maxShift: Double = 0.0,
    val cancel: CancelToken? = null,
)

/** What changed in a region ([PageDiff.regions]); also the values of [PageDiff.mask]. */
enum class DiffKind(val code: Int) {
    SAME(0),

    /** Darker in the first page: drawn there, gone from the second. */
    REMOVED(1),

    /** Darker in the second page. */
    ADDED(2),

    /** A colour changed, or a region with both. */
    CHANGED(3),
    ;

    internal companion object {
        fun of(code: Int) = entries.firstOrNull { it.code == code } ?: CHANGED
    }
}

/** A region that differs, in the first page's units; [pixels] that differ in it. */
data class DiffRegion(val x0: Double, val y0: Double, val x1: Double, val y1: Double, val kind: DiffKind, val pixels: Int)

/**
 * Two pages compared as drawn ([Page.diff]). [mask] holds [width] x [height] [DiffKind] codes, rows top to bottom,
 * starting at the first page's crop box corner [x0], [y1] (left, top), [resolution] pixels per page unit; the second
 * page was moved by [dx], [dy] page units; [regions] largest first.
 */
class PageDiff internal constructor(
    val width: Int,
    val height: Int,
    val resolution: Double,
    val x0: Double,
    val y1: Double,
    val dx: Double,
    val dy: Double,
    val pixels: Long,
    val regions: List<DiffRegion>,
    val mask: ByteArray,
)

/**
 * A region of ink on a page ([Page.handwriting]): its [rect] in page units, [handwritten] or printed, with a
 * [confidence] of 0.5 to 1.
 */
data class WritingRegion(val rect: PageRect, val handwritten: Boolean, val confidence: Float)

/**
 * A line of text found in an image ([ImageTextLines]): its ink [quad], the bottom along the lowest descender,
 * turned with the line; the [box] of its ink; the baseline from where the line starts ([bx0], [by0]) to where it
 * ends ([bx1], [by1]); [xHeight] above the baseline; its words, [ImageTextLines.words] from [firstWord], [wordCount]
 * of them.
 */
data class ImageTextLine(
    val quad: Quad,
    val box: PageRect,
    val bx0: Double,
    val by0: Double,
    val bx1: Double,
    val by1: Double,
    val xHeight: Double,
    val firstWord: Int,
    val wordCount: Int,
)

/** A word of a line found in an image: its [quad], its [box], and the index of its [line] in [ImageTextLines.lines]. */
data class ImageTextWord(val quad: Quad, val box: PageRect, val line: Int)

/**
 * The lines and words of text a page or an image shows, found from their shapes without recognising them
 * ([Page.imageTextLines], [fromGrey]): for scanned pages and other images of text. [lines] top to bottom, then left
 * to right; [words] line by line, left to right.
 */
data class ImageTextLines(val lines: List<ImageTextLine>, val words: List<ImageTextWord>) {
    companion object {
        /**
         * The lines and words of text in [grey] pixels (0 black, 255 white), [width] x [height], rows [stride] bytes
         * apart, top to bottom. Coordinates in pixels from the top left, y down; the quads' bottom edge has the
         * larger y.
         */
        fun fromGrey(grey: ByteArray, width: Int, height: Int, stride: Int): ImageTextLines =
            read(Native.greyLines(grey, width, height, stride))

        internal fun read(h: Long): ImageTextLines {
            try {
                val d = Native.linesData(h)
                val n = d[0].toInt()
                val m = d[1].toInt()
                fun quad(o: Int) = Quad(d[o], d[o + 1], d[o + 2], d[o + 3], d[o + 4], d[o + 5], d[o + 6], d[o + 7])
                val lines = (0 until n).map { i ->
                    val o = 2 + 19 * i
                    ImageTextLine(
                        quad(o), PageRect(d[o + 8], d[o + 9], d[o + 10], d[o + 11]), d[o + 12], d[o + 13], d[o + 14],
                        d[o + 15], d[o + 16], d[o + 17].toInt(), d[o + 18].toInt(),
                    )
                }
                val words = (0 until m).map { i ->
                    val o = 2 + 19 * n + 13 * i
                    ImageTextWord(quad(o), PageRect(d[o + 8], d[o + 9], d[o + 10], d[o + 11]), d[o + 12].toInt())
                }
                return ImageTextLines(lines, words)
            } finally {
                Native.linesClose(h)
            }
        }
    }
}

/** A point to snap to ([Page.snap]), in page units; [distance] from the point asked about. */
data class SnapPoint(val kind: Kind, val x: Double, val y: Double, val distance: Double) {
    enum class Kind(val code: Int) { ENDPOINT(1), INTERSECTION(2), MIDPOINT(4), ON_PATH(8) }
}

/**
 * What a page shows at a point ([Page.objectAt]). Colours are 0xAARRGGBB as drawn (A: opacity); [lineWidth] is in
 * page units (0: the thinnest line the device can draw); [layer] is the innermost layer the object is in; [font] the
 * font of text; [mcid] the marked-content id in the page's content.
 */
data class PageObject(
    val kind: Kind,
    val filled: Boolean,
    val stroked: Boolean,
    val fillColor: Int,
    val strokeColor: Int,
    val lineWidth: Double,
    val bounds: PageRect,
    val layer: String?,
    val font: String?,
    val mcid: Int?,
) {
    enum class Kind(val code: Int) { PATH(1), TEXT(2), IMAGE(3), SHADING(4) }
}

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
 * What a page is loaded for ([Document.loadPage]) or layers are shown for ([Layers.applyIntent]). The intent
 * selects the annotations drawn by their flags and the initial visibility of layers: the default configuration
 * with its automatic states for the intent's event.
 */
enum class RenderIntent {
    /** Annotations without the Hidden and NoView flags; automatic layer states for the View event. */
    VIEW,

    /** Annotations with the Print flag and without Hidden; automatic layer states for the Print event. */
    PRINT,

    /** Annotations as for [PRINT]; automatic layer states for the Export event. */
    EXPORT,
}

/** Which annotations [Document.loadPage] draws, among those the intent selects. Popups are never drawn. */
enum class AnnotationFilter {
    NONE,
    ALL,

    /** Only form fields (widget annotations). */
    FORMS,
}

/**
 * An image the page draws. An image drawn twice is listed twice.
 *
 * @property matrix the image's unit square to page units, [a, b, c, d, e, f]
 * @property width samples (also [height])
 * @property stencil a mask painted with a colour
 * @property mcid marked-content id in the page's content ([StructItem.mcid]); -1 when none
 */
class PageImage(
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val matrix: DoubleArray,
    val width: Int,
    val height: Int,
    val stencil: Boolean,
    val mcid: Int,
) {
    override fun toString() = "PageImage($x0, $y0, $x1, $y1, matrix=${matrix.contentToString()}, " +
        "$width x $height, stencil=$stencil, mcid=$mcid)"
}

/**
 * @property background 0xAARRGGBB painted first (default opaque white). With alpha 0 the bitmap's current
 *   pixels are the backdrop ([Page.renderInto] only); they must then be opaque.
 * @property threads 0 = the context's default; 1 = the calling thread only
 * @property thinLines how lines thinner than a pixel are drawn
 * @property layers which layers are shown; null: those of the intent the page was loaded with
 * @property looks how the page looks. Images keep their colours under [looks] and [paper], except on a
 *   page mostly covered by images (a scan); [contrast] and [levels] act on the finished pixels, images included.
 * @property paper 0xRRGGBB the page's white becomes, every other colour scaled with it (0xFFFFFF: none); also
 *   applied to the background
 * @property textDarken 0-100: text drawn darker (0: as the file says)
 * @property contrast 0-100: contrast raised
 * @property levels 0: full colour; 2-256: levels of grey (with [Look.COLOR_PANEL]: per channel, 0 meaning 16)
 * @property dither how colours between levels are drawn
 * @property ditherX where the bitmap's top-left pixel lies in the whole page image at this scale (also
 *   [ditherY]): ordered dither and the colour panel's layer then line up across tiles
 * @property nightImages which images [Look.NIGHT] and [paper] act on
 * @property scanBold 0-100: on a scanned page shown inverted, dark strokes widened by up to one pixel first, so
 *   that light text on the dark page keeps its weight
 * @property display the colours converted for this display ([DisplayProfile]); null: sRGB
 * @property overprint whether inks set to overprint mix with those below them, as they do on press
 * @property glyphs precision or speed in drawing text
 *
 * Values out of range make rendering throw [LeyendaException] with [Status.ARGUMENT].
 */
data class RenderOptions(
    val background: Int = 0xFFFFFFFF.toInt(),
    val threads: Int = 0,
    val thinLines: ThinLines = ThinLines.OPAQUE,
    val format: PixelFormat = PixelFormat.RGBA_PREMULTIPLIED,
    val cancel: CancelToken? = null,
    val layers: Layers? = null,
    val looks: Set<Look> = emptySet(),
    val paper: Int = 0xFFFFFF,
    val textDarken: Int = 0,
    val contrast: Int = 0,
    val levels: Int = 0,
    val dither: Dither = Dither.ORDERED,
    val ditherX: Int = 0,
    val ditherY: Int = 0,
    val nightImages: NightImages = NightImages.AUTO,
    val scanBold: Int = 50,
    val display: DisplayProfile? = null,
    val overprint: Overprint = Overprint.AUTO,
    val glyphs: Glyphs = Glyphs.EXACT,
) {
    internal fun lookValues() = intArrayOf(
        looks.fold(0) { bits, l -> bits or l.bit }, paper, textDarken, contrast, levels, dither.code, ditherX, ditherY,
        nightImages.code, scanBold, overprint.code, glyphs.code,
    )
}

/** How lines thinner than a pixel are drawn ([RenderOptions.thinLines]). */
enum class ThinLines(internal val code: Int) {
    /** 1 pixel wide and opaque, as mainstream viewers draw them. */
    OPAQUE(0),

    /** 1 pixel wide with an opacity in proportion to their width: their own ink. */
    COVERAGE(1),

    /**
     * 1 pixel wide and opaque, but where many of them pack a region (hatching drawn line by line) they fade towards
     * their own ink instead of merging into a solid area.
     */
    BALANCED(2),
}

/** Precision or speed in drawing text ([RenderOptions.glyphs]). */
enum class Glyphs(internal val code: Int) {
    /** Every glyph drawn at its exact position. */
    EXACT(0),

    /**
     * Glyph positions rounded to a quarter pixel (up to 1/8 px off), so that a glyph drawn once is reused wherever
     * it appears again, by this and later renders of the context: faster on text-heavy pages.
     */
    FAST(1),
}

/** When overprint is simulated ([RenderOptions.overprint]); pages that set no overprint look the same either way. */
enum class Overprint(internal val code: Int) {
    /** In PDF/X documents. */
    AUTO(0),

    /** In every document. */
    ON(1),

    /** Never. */
    OFF(2),
}

/** Which images night mode and the paper tint act on ([RenderOptions.nightImages]). */
enum class NightImages(internal val code: Int) {
    /** Scanned pages inverted whole, other images kept. */
    AUTO(0),

    /** Every image inverted with the page. */
    INVERT(1),

    /** No image inverted, scanned pages included. */
    KEEP(2),
}

/** How a page looks ([RenderOptions.looks]). */
enum class Look(internal val bit: Int) {
    /** Lightness inverted, hue kept: dark page, light text. */
    NIGHT(1),

    /** A colour e-paper panel: stronger colours, colour at half resolution, [RenderOptions.levels] per channel. */
    COLOR_PANEL(2),

    /**
     * Scanned pages as clean black and white: paper evened out, text lines drawn level (the page turned by up to
     * 8 degrees about its centre: [Page.scanSkew]), specks removed; other pages unchanged.
     */
    CLEAN_SCAN(4),
}

/** How colours between [RenderOptions.levels] are drawn. */
enum class Dither(internal val code: Int) {
    /** A fixed pattern: the same pixels in every tile. */
    ORDERED(0),

    /** Error diffusion: smoother, for whole pages. */
    DIFFUSION(1),
}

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

    /** The page's viewports: regions with their own measurement (a scale, or a map's coordinates). */
    fun viewports(): List<PageViewport> = withHandle { h ->
        (0 until Native.pageViewportCount(h)).map { i ->
            val b = DoubleArray(4)
            val str = arrayOfNulls<String>(6)
            val k = Native.pageViewportGet(h, i, b, str)
            PageViewport(i, str[0] ?: "", MeasureKind.of(k), PageRect(b[0], b[1], b[2], b[3]), str[1] ?: "", str[2] ?: "",
                str[3] ?: "", str[4] ?: "", str[5] ?: "")
        }
    }

    /** The index of the viewport measuring [x], [y] (page units); where viewports overlap, the last one. */
    fun viewportAt(x: Double, y: Double): Int? = withHandle { Native.pageViewportAt(it, x, y) }.takeIf { it >= 0 }

    /** What [x], [y] (page units) is in its viewport's measurement: scaled coordinates, or latitude and longitude. */
    fun measurePoint(x: Double, y: Double): MeasurePoint {
        val d = DoubleArray(5)
        val k = withHandle { Native.pageMeasurePoint(it, x, y, d) }
        return MeasurePoint(d[4].toInt().takeIf { it >= 0 }, MeasureKind.of(k), d[0], d[1], d[2], d[3])
    }

    /** The page point (x, y) at a latitude and longitude, in the map viewport [viewport]. */
    fun pointAt(latitude: Double, longitude: Double, viewport: Int): Pair<Double, Double> {
        val d = DoubleArray(2)
        withHandle { Native.pageGeoToPoint(it, viewport, latitude, longitude, d) }
        return d[0] to d[1]
    }

    /** The length of the polyline through [xy] (x0, y0, x1, y1, …; page units), in the first point's viewport. */
    fun measureLength(xy: DoubleArray): Measurement = measure(xy, false)

    /** The area of the polygon [xy] (at least 3 points). */
    fun measureArea(xy: DoubleArray): Measurement = measure(xy, true)

    private fun measure(xy: DoubleArray, area: Boolean): Measurement {
        val d = DoubleArray(3)
        val units = withHandle { Native.pageMeasure(it, xy, area, d) }
        return Measurement(d[1].toInt().takeIf { it >= 0 }, MeasureKind.of(d[2].toInt()), d[0], units)
    }

    /**
     * The point of the page's vector paths to snap [x], [y] (page units) to, within [radius] page units: the
     * nearest endpoint or intersection; when there is none, the nearest midpoint; then the nearest point on a
     * path. Only visible geometry counts; [kinds] limits the kinds allowed. Null when nothing is within the radius.
     */
    fun snap(x: Double, y: Double, radius: Double, kinds: Set<SnapPoint.Kind> = SnapPoint.Kind.entries.toSet()): SnapPoint? {
        val d = DoubleArray(3)
        val mask = kinds.fold(0) { m, k -> m or k.code }
        if (mask == 0) return null
        val k = withHandle { Native.pageSnap(it, x, y, radius, mask, d) }
        val kind = SnapPoint.Kind.entries.firstOrNull { it.code == k } ?: return null
        return SnapPoint(kind, d[0], d[1], d[2])
    }

    /**
     * This page compared with [other] (which may come from another document, such as a revision) as drawn: both
     * rendered at the same scale without their rotation, crop boxes aligned at the top left.
     */
    fun diff(other: Page, options: DiffOptions = DiffOptions()): PageDiff = withHandle { a ->
        other.withHandle { b ->
            val h = withCancel(options.cancel) { c ->
                Native.pageDiff(
                    a, b, doubleArrayOf(options.resolution, options.merge, options.maxShift),
                    intArrayOf(options.threshold, if (options.antialias) 1 else 0, options.minPixels), c,
                )
            }
            try {
                val d = Native.diffData(h)
                val w = d[0].toInt()
                val ht = d[1].toInt()
                val mask = ByteArray(w * ht)
                Native.diffMask(h, mask)
                val regions = (0 until (d.size - 8) / 6).map { i ->
                    val o = 8 + 6 * i
                    DiffRegion(d[o], d[o + 1], d[o + 2], d[o + 3], DiffKind.of(d[o + 4].toInt()), d[o + 5].toInt())
                }
                PageDiff(w, ht, d[2], d[3], d[4], d[5], d[6], d[7].toLong(), regions, mask)
            } finally {
                Native.diffClose(h)
            }
        }
    }

    /**
     * What the page shows on top at [x], [y] (page units), within [tolerance] page units: the last object drawn
     * there, through forms, inside its clips; hidden layers are left out. Null when there is nothing.
     */
    fun objectAt(x: Double, y: Double, tolerance: Double = 0.0): PageObject? {
        val i = IntArray(6)
        val d = DoubleArray(5)
        val str = arrayOfNulls<String>(2)
        withHandle { Native.pageObjectAt(it, x, y, tolerance, i, d, str) }
        val kind = PageObject.Kind.entries.firstOrNull { it.code == i[0] } ?: return null
        return PageObject(kind, i[1] != 0, i[2] != 0, i[3], i[4], d[0], PageRect(d[1], d[2], d[3], d[4]), str[0], str[1],
            if (i[5] >= 0) i[5] else null)
    }

    /**
     * The smallest rectangle (page units, like [box]) holding what the page draws apart from its background,
     * the colour most common along the page's edge: white margins, white fills and a scan's paper are left out.
     * Null when the page shows nothing else. [resolution] is in pixels per page unit (1 = 72 dpi); [threshold]
     * (1-255) is how far from the background a colour must be to count; rows and columns with less content
     * than [minSize] page units count as margin (specks on scans).
     */
    fun contentBox(
        resolution: Double = 1.0,
        threshold: Int = 24,
        minSize: Double = 2.0,
        cancel: CancelToken? = null,
    ): PageRect? {
        val v = DoubleArray(4)
        withHandle { h -> withCancel(cancel) { c -> Native.pageContentBox(h, resolution, threshold, minSize, c, v) } }
        return if (v[0] == v[2] || v[1] == v[3]) null else PageRect(v[0], v[1], v[2], v[3])
    }

    /**
     * The page fitted to its content, for a view to show as a crop ([View.setCrops]): on a scanned page, the box of
     * what is printed or written on it, leaving out the scanner's borders and whatever else touches the page's
     * edge, punch holes and the shadow of the spine; other pages as [contentBox] finds them. Page units; the whole
     * crop box when the page shows nothing. [resolution] is in pixels per page unit, at most 4096 pixels a side;
     * rows and columns with less ink than [minSize] page units count as margin; [margin] page units are added
     * around the content, within the crop box.
     */
    fun scanCrop(
        resolution: Double = 1.5,
        minSize: Double = 2.0,
        margin: Double = 12.0,
        cancel: CancelToken? = null,
    ): PageRect {
        val v = DoubleArray(4)
        withHandle { h -> withCancel(cancel) { c -> Native.pageScanCrop(h, resolution, minSize, margin, c, v) } }
        return PageRect(v[0], v[1], v[2], v[3])
    }

    /**
     * The lines and words of text the page shows as it is drawn, found from its shapes without recognising them:
     * for scanned pages and other images of text. Dark text on a light ground; lines running across the page as
     * drawn (with its rotation), slanted by at most about 14 degrees. Page units. [region] is the part of the page
     * looked at (null: the whole crop box); [resolution] is in pixels per page unit (2 = 144 dpi), at most 4096
     * pixels a side.
     */
    fun imageTextLines(region: PageRect? = null, resolution: Double = 2.0, cancel: CancelToken? = null): ImageTextLines {
        val r = region?.let { doubleArrayOf(it.x0, it.y0, it.x1, it.y1) } ?: DoubleArray(4)
        val h = withHandle { p -> withCancel(cancel) { c -> Native.pageLines(p, r, resolution, c) } }
        return ImageTextLines.read(h)
    }

    /**
     * The regions of ink on the page told apart as handwritten or printed, top to bottom: for example the margin
     * notes and signatures on a scan. Drawn without annotations unless the page was loaded with them. [resolution]
     * is in pixels per page unit (2 = 144 dpi), at most 4096 pixels a side; when [allPages] is false only scanned
     * pages are looked at (others have none).
     */
    fun handwriting(resolution: Double = 2.0, allPages: Boolean = false, cancel: CancelToken? = null): List<WritingRegion> {
        val v = withHandle { p -> withCancel(cancel) { c -> Native.pageHandwriting(p, resolution, allPages, c) } }
        return List(v.size / 6) {
            val d = 6 * it
            WritingRegion(PageRect(v[d], v[d + 1], v[d + 2], v[d + 3]), v[d + 4] != 0.0, v[d + 5].toFloat())
        }
    }

    /**
     * [Text.snapInk] against the lines of text the page shows as drawn ([imageTextLines]): for scans without a text
     * layer. [InkSnap.first] and [InkSnap.count] are word indices of [imageTextLines] at [resolution]; the quads run
     * from the lowest descender to the tallest letter of the words covered.
     */
    fun snapInkToImageText(
        points: FloatArray, options: InkSnapOptions = InkSnapOptions(), resolution: Double = 2.0,
        cancel: CancelToken? = null,
    ): InkSnap? {
        val v = withHandle { p -> withCancel(cancel) { c -> Native.pageSnapInkLines(p, points, options.values(), resolution, c) } }
        return InkSnap.read(v)
    }

    /**
     * The turn [Look.CLEAN_SCAN] gives the page about its crop box's centre, in radians, anticlockwise in page
     * units: 0 for pages that are not scans or whose lines already run level.
     */
    val scanSkew: Double
        get() = withHandle { Native.pageScanSkew(it) }

    /** The page's edit generation when it was loaded (see [Document.pageGeneration]). */
    val generation: Long
        get() = withHandle { Native.pageGeneration(it) }

    /** Content that limits left out while loading or rendering so far: DROP_* bits; 0 when none. */
    val dropped: Int
        get() = withHandle { Native.pageDropped(it) }

    /**
     * Content that damage in the file kept from being read completely, from loading and from every render so far
     * (images are decoded when drawn): PROBLEM_* bits; 0 for a page read without errors. See also
     * [Document.repairs].
     */
    val problems: Int
        get() = withHandle { Native.pageProblems(it) }

    /** The link annotations, in drawing order. See [hit] for the link at a point. */
    fun links(): List<Link> = withHandle { Native.pageLinks(it) }.list {
        Link(double(), double(), double(), double(), quads(), action())
    }

    /**
     * The indices in [annotations] of those inside [polygon] (x, y pairs in page units, closed): with at least
     * [fraction] of their points inside (an ink's stroke points, a line's ends, a polygon's vertices, otherwise its
     * rectangle's corners, edge middles and centre). Popups are left out.
     */
    fun lassoAnnotations(polygon: DoubleArray, fraction: Double = 0.5): List<Int> {
        require(polygon.size % 2 == 0) { "polygon needs x, y pairs" }
        return withHandle { Native.pageAnnotsLasso(it, polygon, fraction) }.toList()
    }

    /**
     * The matches of [query] in the handwritten notes of the page ([Annotation.inkWords]), in annotation and word
     * order, matched as text search matches.
     */
    fun findInInk(query: String, options: SearchOptions = SearchOptions()): List<InkMatch> {
        val q = query.cString()
        val v = withHandle { Native.pageAnnotsFind(it, q, options.matchCase, options.matchDiacritics, options.wholeWord) }
        return List(v.size / 11) {
            val d = 11 * it
            InkMatch(v[d].toInt(), v[d + 1].toInt(), v[d + 2].toInt(),
                Quad(v[d + 3], v[d + 4], v[d + 5], v[d + 6], v[d + 7], v[d + 8], v[d + 9], v[d + 10]))
        }
    }

    /** Every annotation as data, in drawing order, whatever the page was loaded to draw. */
    fun annotations(): List<Annotation> = withHandle { Native.pageAnnots(it) }.list { annotation() }

    /**
     * The contents of the file attached to annotation [index] of [annotations]; null when it has none or it cannot
     * be read.
     */
    fun annotationFile(index: Int): ByteArray? = withHandle { Native.pageAnnotFile(it, index) }

    /** The images the page draws, in drawing order. Hidden layers are left out. */
    fun images(): List<PageImage> = withHandle { Native.pageImages(it) }.list {
        PageImage(double(), double(), double(), double(), DoubleArray(6) { double() }, int(), int(), bool(), int())
    }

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
        if (r.height <= 0) throw LeyendaException(Status.ARGUMENT, "empty region")
        return render(r.matrix, width, r.height, options)
    }

    /** Renders with [matrix] (page units to pixels) into a new [width] x [height] bitmap. */
    fun render(matrix: DoubleArray, width: Int, height: Int, options: RenderOptions = RenderOptions()): Bitmap {
        require(matrix.size == 6) { "matrix needs 6 values" }
        require(width > 0 && height > 0 && width.toLong() * height * 4 <= Int.MAX_VALUE) { "bad bitmap size" }
        val pixels = ByteArray(width * height * 4)
        withHandle { h ->
            withCancel(options.cancel) { c ->
                withLayers(options.layers) { l ->
                    withDisplay(options.display) { d ->
                        Native.pageRender(
                            h, pixels, width, height, width * 4, options.format.code, matrix, options.background,
                            options.threads, options.thinLines.code, options.lookValues(), c, l, d,
                        )
                    }
                }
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
                withLayers(options.layers) { l ->
                    withDisplay(options.display) { d ->
                        Native.pageRenderBuffer(
                            h, buffer, width, height, stride, options.format.code, matrix, options.background,
                            options.threads, options.thinLines.code, options.lookValues(), c, l, d,
                        )
                    }
                }
            }
        }
    }

    /**
     * The page's text in reading order. It lives on after the page is closed. Throws [LeyendaException] with
     * [Status.UNSUPPORTED] when the page was loaded without text.
     */
    fun text(): Text = withHandle { Text(Native.pageText(it)) }

    companion object {
        // [dropped] bits: content a limit left out.
        const val DROP_MESH_SIZE = 1
        const val DROP_SHADING_COUNT = 2
        const val DROP_DASH_COUNT = 4
        const val DROP_FORM_DEPTH = 8
        const val DROP_MASK_DEPTH = 16
        const val DROP_PATTERN_DEPTH = 32
        const val DROP_GROUP_DEPTH = 64
        const val DROP_CONTENT_SIZE = 128

        /** [problems]: unknown operators or malformed tokens in the page's content. */
        const val PROBLEM_CONTENT_SYNTAX = 1

        /**
         * [problems]: a font, image, form, graphics state, colour space, pattern or shading the content names is
         * missing.
         */
        const val PROBLEM_MISSING_RESOURCE = 2

        /** [problems]: content stream data damaged or cut short. */
        const val PROBLEM_STREAM_DATA = 4

        /** [problems]: a content stream of the page is missing. */
        const val PROBLEM_MISSING_CONTENT = 8

        /** [problems]: an image that cannot be decoded. */
        const val PROBLEM_IMAGE = 16

        /** [problems]: an embedded font that cannot be read: a substitute font is used. */
        const val PROBLEM_FONT = 32
    }
}
