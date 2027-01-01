// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

import java.nio.ByteBuffer
import kotlin.concurrent.thread

/** Told by a [View] that something is ready to take. */
fun interface WakeListener {
    /**
     * Called from one of the view's render threads. It should only ask the drawing thread for a new frame and
     * return. Exceptions are ignored.
     */
    fun wake()
}

/** What a view keeps in the context's disk cache, if it has one ([Context] diskCacheDir), and reads back. */
enum class ViewDiskCache(internal val bit: Int) {
    /** Every page's preview. */
    PREVIEWS(1),

    /** The sharp tiles of the screen, so that a document opens again where it was left. */
    SCREEN(2),
}

/**
 * @property threads render threads; 0 = one less than the cores (at least 1)
 * @property tileSize tile side in pixels, 16-4096
 * @property memoryBudget bytes of tile pixels the view and the app hold together; 0 = 256 MB
 * @property previewSize long side of each page's preview in pixels, 0-4096; 0 = no previews
 * @property format byte order of the tiles' pixels
 * @property annotations which annotations are drawn, among those the intent selects
 * @property intent what the pages are shown for
 * @property diskCache what is kept in the context's disk cache
 * @property exactScale at rest, the sharp tiles are drawn at the viewport's own scale (levels from
 *   [View.EXACT_LEVEL] on), for screens that must get them pixel for pixel
 */
data class ViewOptions(
    val threads: Int = 0,
    val tileSize: Int = 256,
    val memoryBudget: Long = 256L shl 20,
    val previewSize: Int = 256,
    val format: PixelFormat = PixelFormat.RGBA_PREMULTIPLIED,
    val annotations: AnnotationFilter = AnnotationFilter.ALL,
    val intent: RenderIntent = RenderIntent.VIEW,
    val diskCache: Set<ViewDiskCache> = setOf(ViewDiskCache.PREVIEWS, ViewDiskCache.SCREEN),
    val exactScale: Boolean = false,
)

/**
 * The visible area of a view, in layout units (the app's own space, see [View.setLayout]).
 *
 * @property scale device pixels per layout unit
 * @property vx motion in layout units per second (also [vy])
 * @property targetX centre where the motion will stop, for a fling or a page turn (also [targetY])
 * @property targetScale scale the motion will stop at; 0 = no target
 * @property moving a finger is down or the camera animates: sharp tiles wait for the target
 */
data class Viewport(
    val x: Double,
    val y: Double,
    val width: Double,
    val height: Double,
    val scale: Double = 1.0,
    val vx: Double = 0.0,
    val vy: Double = 0.0,
    val targetX: Double = 0.0,
    val targetY: Double = 0.0,
    val targetScale: Double = 0.0,
    val moving: Boolean = false,
)

/**
 * A finished tile, taken with [View.takeReady]. It is the app's to draw until the view evicts it
 * ([View.takeEvicted]). Its pixels are copied with [View.copyPixels] or [View.pixels].
 *
 * @property id names the tile until it is evicted; never 0
 * @property level level n draws 2^(n/2) device pixels per layout unit; [View.PREVIEW_LEVEL] for a page's preview
 * @property tx column of the tile in its level (also [ty], the row)
 * @property x where the tile goes, in layout units (also [y], [width], [height])
 * @property pixelWidth size of the pixels (also [pixelHeight])
 * @property stride bytes per row of the view's own copy of the pixels
 */
class ViewTile internal constructor(
    val id: Long,
    val page: Int,
    val level: Int,
    val tx: Int,
    val ty: Int,
    val x: Double,
    val y: Double,
    val width: Double,
    val height: Double,
    val pixelWidth: Int,
    val pixelHeight: Int,
    val stride: Int,
    val format: PixelFormat,
) {
    /** The tile is a page's preview. */
    val isPreview: Boolean
        get() = level == View.PREVIEW_LEVEL

    override fun toString() = "ViewTile(id=$id, page=$page, level=$level, tx=$tx, ty=$ty, $x, $y, $width x $height, " +
        "$pixelWidth x $pixelHeight px)"
}

/** An entry of [ViewDrawList]: tile [id] drawn at its own rectangle, in layout units. */
data class ViewDraw(val id: Long, val x: Double, val y: Double, val width: Double, val height: Double)

/**
 * What to draw for the last viewport, bottom to top: previews, a coarser complete level, then the sharp level once
 * every visible tile of it has been taken (all at once, never a mix). Only taken tiles are listed.
 *
 * @property complete every visible page shows sharp tiles at the viewport's scale (also when no page is visible)
 * @property busy tiles are being rendered or are queued
 */
data class ViewDrawList(val items: List<ViewDraw>, val complete: Boolean, val busy: Boolean)

/**
 * Counters of a view. Counts are since the view was created; times are in milliseconds.
 *
 * @property queued tile jobs waiting (also [rendering]: running)
 * @property tiles tiles the view or the app holds (also [previews])
 * @property bytes their pixels, as counted against the budget
 * @property rendered tiles and previews rendered
 * @property cancelled renders stopped because they were no longer wanted
 * @property renderMs average render time of a tile
 * @property level the sharp level for the last viewport
 * @property fromDisk tiles and previews read from the disk cache
 * @property queuedByPriority waiting jobs: 0 screen, 1 zoom target, 2 ahead of the motion, 3 background previews
 * @property heldBack waiting jobs the memory budget holds back
 * @property budget the memory budget
 * @property pixelBytes tile pixels the view itself still holds (not yet freed by the app)
 * @property renderMsP95 over the last 256 renders (also [renderMsMax])
 * @property previewMs average render time of a preview
 * @property pageLoads pages loaded to render tiles (also [pageLoadMs]: their average time)
 * @property screenWanted screen tiles wanted at each update, and how many were already there ([screenPresent])
 * @property diskMisses disk cache lookups that found nothing usable
 * @property diskReadMs average time of a disk cache hit
 * @property diskUsage bytes the context's disk cache uses (0 without one)
 * @property diskPending pixel bytes waiting to be written to it
 * @property updates [View.update] calls
 */
data class ViewStats(
    val queued: Int,
    val rendering: Int,
    val tiles: Int,
    val previews: Int,
    val bytes: Long,
    val rendered: Long,
    val cancelled: Long,
    val renderMs: Double,
    val level: Int,
    val fromDisk: Long,
    val queuedByPriority: List<Int>,
    val heldBack: Int,
    val budget: Long,
    val pixelBytes: Long,
    val renderMsP95: Double,
    val renderMsMax: Double,
    val previewMs: Double,
    val pageLoads: Long,
    val pageLoadMs: Double,
    val screenWanted: Long,
    val screenPresent: Long,
    val diskMisses: Long,
    val diskReadMs: Double,
    val diskUsage: Long,
    val diskPending: Long,
    val updates: Long,
)

/** The state of a tile in [ViewTileInfo]. */
enum class TileState {
    /** The app has taken it. */
    DRAWABLE,

    /** Finished, not taken yet. */
    READY,
    RENDERING,
    QUEUED,

    /** Queued, but the memory budget holds it back. */
    HELD_BACK,
}

/**
 * A tile or preview the view knows of, for a developer overlay.
 *
 * @property x where it goes, in layout units (also [y], [width], [height])
 * @property priority 0-3 as in [ViewStats.queuedByPriority] for queued tiles; else -1
 * @property fromDisk drawable or ready: read from the disk cache
 * @property ms drawable or ready: time it took to render or read
 */
data class ViewTileInfo(
    val page: Int,
    val level: Int,
    val tx: Int,
    val ty: Int,
    val x: Double,
    val y: Double,
    val width: Double,
    val height: Double,
    val state: TileState,
    val priority: Int,
    val fromDisk: Boolean,
    val ms: Float,
)

/**
 * Tiles for a scrolling, zooming viewer, created with [Document.createView]. The app lays the pages out and moves
 * the camera; each frame it tells the view what is visible ([update]), takes the tiles that are ready
 * ([takeReady]) and copies their pixels (for example into a texture), drops the ones the view evicts
 * ([takeEvicted]) and draws the list the view gives ([drawList]). The view renders on its own threads, keeps a
 * preview of every page, predicts from the motion, cancels work no longer wanted and keeps memory within the
 * budget.
 *
 * Thread-safe: calls are serialized. The view keeps its document open until it is closed; closing it stops the
 * render threads and frees the pixels it still holds.
 */
class View private constructor(handle: Long) : NativeObject(handle, "View") {
    private val calls = Any()

    // Addresses of the pixels of taken tiles that the view still holds, by tile id.
    private val pixels = HashMap<Long, Long>()

    // Layers given to setRender, kept open until the view is closed.
    private val layersUsed = ArrayList<Layers>()

    private var drawIds = LongArray(64)
    private var drawRects = DoubleArray(256)
    private val drawState = IntArray(1)

    override fun destroy(handle: Long) {
        val layers = synchronized(calls) {
            pixels.clear()
            layersUsed.toList().also { layersUsed.clear() }
        }
        val stop = {
            Native.viewDestroy(handle)
            layers.forEach { it.release() }
        }
        // Closed from the listener: destroyed on another thread.
        if (Wake.inCallback.get() == true) thread(isDaemon = true, name = "LeyendaPDF view close") { stop() } else stop()
    }

    private inline fun <R> call(block: (Long) -> R): R = withHandle { h -> synchronized(calls) { block(h) } }

    /**
     * Where each page lies: 4 values (x, y, width, height) per page in layout units, the app's own space (for
     * example points at zoom 1, y down). Page i fills its rectangle with its own rotation; pages from
     * rects.size / 4 on are not shown. Tiles of pages whose rectangle changed size are evicted.
     */
    fun setLayout(rects: DoubleArray) {
        require(rects.size % 4 == 0) { "rects needs 4 values per page" }
        call { Native.viewSetLayout(it, rects) }
    }

    /**
     * Pages shown cropped: page i shows the region [boxes] holds for it (page units, for example from
     * [Document.scanCrops]) stretched to its layout rectangle, which should have the region's proportions; null,
     * and pages from boxes.size on, show their whole crop box. Tiles of pages whose region changed are evicted.
     */
    fun setCrops(boxes: List<PageRect?>) {
        val flat = DoubleArray(boxes.size * 4)
        boxes.forEachIndexed { i, b ->
            if (b != null) {
                flat[4 * i] = b.x0
                flat[4 * i + 1] = b.y0
                flat[4 * i + 2] = b.x1
                flat[4 * i + 3] = b.y1
            }
        }
        call { Native.viewSetCrops(it, flat) }
    }

    /**
     * How pages are drawn: [RenderOptions.background], thinLines, layers, looks, paper, textDarken, contrast,
     * levels and dither; the other options are the view's. A change evicts every tile. [RenderOptions.layers] are
     * kept open until the view is closed; after changing their state, call setRender again.
     */
    fun setRender(options: RenderOptions) {
        val layers = options.layers
        val l = layers?.acquire() ?: 0L
        var kept = false
        try {
            call { h ->
                withDisplay(options.display) { d ->  // the view keeps its own reference
                    Native.viewSetRender(h, options.background, options.thinLines.code, options.lookValues(), l, d)
                }
                if (layers != null && layersUsed.none { it === layers }) {
                    layersUsed += layers
                    kept = true
                }
            }
        } finally {
            if (!kept) layers?.release()
        }
    }

    /** The visible area changed (or every frame: an unchanged viewport costs little). Reschedules the work. */
    fun update(viewport: Viewport) {
        val v = viewport
        val area = doubleArrayOf(
            v.x, v.y, v.width, v.height, v.scale, v.vx, v.vy, v.targetX, v.targetY, v.targetScale,
        )
        call { Native.viewUpdate(it, area, if (v.moving) VIEWPORT_MOVING else 0) }
    }

    /**
     * Takes up to [max] newly finished tiles. Each is the app's to draw until the view evicts it, and counts against
     * the memory budget until then. Copy the pixels with [copyPixels] or [pixels], which free the view's copy, or
     * free them with [freePixels].
     */
    fun takeReady(max: Int = 64): List<ViewTile> = call { h ->
        Native.viewTakeReady(h, max.coerceAtLeast(1)).list {
            val id = long()
            val page = int()
            val level = int()
            val tx = int()
            val ty = int()
            val pixelWidth = int()
            val pixelHeight = int()
            val stride = long().toInt()
            val code = int()
            val format = PixelFormat.entries.firstOrNull { it.code == code } ?: PixelFormat.NATIVE
            pixels[id] = long()
            ViewTile(
                id, page, level, tx, ty, double(), double(), double(), double(), pixelWidth, pixelHeight, stride,
                format,
            )
        }
    }

    /**
     * Copies the pixels of [tile] into [buffer], a direct ByteBuffer of tile.pixelHeight rows of [stride] bytes from
     * its start (its position is ignored), for example for a texture upload. With [free], the view's copy is freed
     * afterwards. Returns false when the pixels are gone: freed, or the tile was evicted and returned by
     * [takeEvicted].
     */
    fun copyPixels(
        tile: ViewTile,
        buffer: ByteBuffer,
        stride: Int = tile.pixelWidth * 4,
        free: Boolean = true,
    ): Boolean {
        require(buffer.isDirect) { "the buffer must be direct" }
        return call { h ->
            val address = pixels[tile.id] ?: return@call false
            Native.viewCopyPixels(address, tile.stride.toLong(), tile.pixelWidth, tile.pixelHeight, buffer, stride)
            if (free) {
                pixels.remove(tile.id)
                Native.viewFreePixels(h, tile.id)
            }
            true
        }
    }

    /**
     * The pixels of [tile] in a new direct ByteBuffer, rows of tile.pixelWidth * 4 bytes; null when they are gone
     * (see [copyPixels]). With [free], the view's copy is freed afterwards.
     */
    fun pixels(tile: ViewTile, free: Boolean = true): ByteBuffer? {
        val buffer = ByteBuffer.allocateDirect(tile.pixelWidth * tile.pixelHeight * 4)
        return if (copyPixels(tile, buffer, tile.pixelWidth * 4, free)) buffer else null
    }

    /** The app has its own copy of the pixels of [tile]: the view frees them. The tile stays listed for drawing. */
    fun freePixels(tile: ViewTile) = call { h ->
        if (pixels.remove(tile.id) != null) Native.viewFreePixels(h, tile.id)
    }

    /** Takes up to [max] ids of tiles the app must drop and never draw again. */
    fun takeEvicted(max: Int = 256): LongArray = call { h ->
        Native.viewTakeEvicted(h, max.coerceAtLeast(1)).also { ids -> ids.forEach { pixels.remove(it) } }
    }

    /** What to draw for the last viewport, bottom to top. */
    fun drawList(): ViewDrawList = call { h ->
        var n = Native.viewDrawList(h, drawIds, drawRects, drawState)
        while (n > drawIds.size) {
            drawIds = LongArray(n + 64)
            drawRects = DoubleArray(drawIds.size * 4)
            n = Native.viewDrawList(h, drawIds, drawRects, drawState)
        }
        val items = List(n) { i ->
            ViewDraw(drawIds[i], drawRects[4 * i], drawRects[4 * i + 1], drawRects[4 * i + 2], drawRects[4 * i + 3])
        }
        ViewDrawList(items, drawState[0] and COMPLETE != 0, drawState[0] and BUSY != 0)
    }

    /** The view's counters. */
    val stats: ViewStats
        get() {
            val c = LongArray(23)
            val t = DoubleArray(6)
            call { Native.viewStats(it, c, t) }
            return ViewStats(
                queued = c[0].toInt(), rendering = c[1].toInt(), tiles = c[2].toInt(), previews = c[3].toInt(),
                bytes = c[4], rendered = c[5], cancelled = c[6], renderMs = t[0], level = c[7].toInt(),
                fromDisk = c[8], queuedByPriority = List(4) { c[9 + it].toInt() }, heldBack = c[13].toInt(),
                budget = c[14], pixelBytes = c[15], renderMsP95 = t[1], renderMsMax = t[2], previewMs = t[3],
                pageLoads = c[16], pageLoadMs = t[4], screenWanted = c[17], screenPresent = c[18], diskMisses = c[19],
                diskReadMs = t[5], diskUsage = c[20], diskPending = c[21], updates = c[22],
            )
        }

    /**
     * Every tile and preview the view knows of, for a developer overlay: drawable and ready first, then rendering,
     * then queued in priority order.
     */
    fun tileInfos(): List<ViewTileInfo> = call { h ->
        Native.viewTileInfos(h).list {
            val page = int()
            val level = int()
            val tx = int()
            val ty = int()
            val state = TileState.entries.getOrElse(int()) { TileState.QUEUED }
            val priority = int()
            val fromDisk = bool()
            ViewTileInfo(
                page, level, tx, ty, double(), double(), double(), double(), state, priority, fromDisk, float(),
            )
        }
    }

    // Calls the app's listener, marking the render thread for destroy().
    private class Wake(private val listener: WakeListener) : WakeListener {
        override fun wake() {
            inCallback.set(true)
            try {
                listener.wake()
            } finally {
                inCallback.set(false)
            }
        }

        companion object {
            val inCallback = ThreadLocal<Boolean>()
        }
    }

    companion object {
        /** [ViewTile.level] of a page's preview. */
        const val PREVIEW_LEVEL = -100

        /** Levels from this one on draw (level - EXACT_LEVEL) / 65536 device pixels per layout unit ([ViewOptions.exactScale]). */
        const val EXACT_LEVEL = 1 shl 28

        private const val VIEWPORT_MOVING = 1
        private const val COMPLETE = 1
        private const val BUSY = 2

        internal fun create(document: Long, options: ViewOptions, wake: WakeListener?): View {
            val settings = intArrayOf(
                options.threads, options.tileSize, options.previewSize, options.format.code,
                options.annotations.ordinal, options.intent.ordinal,
                options.diskCache.fold(0) { bits, d -> bits or d.bit },
                if (options.exactScale) 1 else 0,
            )
            return View(Native.viewCreate(document, settings, options.memoryBudget, wake?.let { Wake(it) }))
        }
    }
}
