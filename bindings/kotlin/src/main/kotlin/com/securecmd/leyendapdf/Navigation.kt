// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** A quadrilateral in page units: bottom-left, bottom-right, top-right, top-left (rotated with the text). */
data class Quad(
    val x0: Double, val y0: Double,
    val x1: Double, val y1: Double,
    val x2: Double, val y2: Double,
    val x3: Double, val y3: Double,
)

/** An RGB colour, components from 0 to 1. */
data class Rgb(val r: Float, val g: Float, val b: Float)

/** What an action does. */
enum class ActionKind {
    NONE,

    /** A page of this document. */
    GOTO,

    /** Open [Action.uri]. */
    URI,

    /** A page ([Action.page], or the named destination [Action.name]) of another document, [Action.file]. */
    REMOTE,

    /** Open [Action.file]. */
    LAUNCH,

    /** [Action.name]: NextPage, PrevPage, FirstPage, LastPage, … */
    NAMED,

    /** A script; not run by the engine. */
    JAVASCRIPT,

    /** [Action.name] is the action type. */
    OTHER,
}

/** How a destination shows its page. */
enum class Fit {
    /** No view given: show the page. */
    NONE,

    /** left, top, zoom */
    XYZ,

    /** The whole page. */
    PAGE,

    /** The page width, top at top. */
    H,

    /** The page height, left at left. */
    V,

    /** The rectangle left, bottom, right, top. */
    RECT,

    /** The bounding box of the page content. */
    BOX,
    BOX_H,
    BOX_V,
}

/**
 * An action of an outline item, a link or a named destination.
 *
 * @property page the target page (from 0); null when unknown
 * @property left the view in page units; NaN when the view leaves it unchanged (also [top], [right],
 *   [bottom] and [zoom])
 * @property uri the target of [ActionKind.URI]; null when absent
 * @property file the document of [ActionKind.REMOTE] and [ActionKind.LAUNCH]; null when absent
 * @property name see [ActionKind]; null when absent
 */
data class Action(
    val kind: ActionKind,
    val page: Int?,
    val fit: Fit,
    val left: Double,
    val top: Double,
    val right: Double,
    val bottom: Double,
    val zoom: Double,
    val uri: String?,
    val file: String?,
    val name: String?,
    val newWindow: Boolean,
)

/**
 * A link annotation of a page.
 *
 * @property quads quadrilaterals that refine the active area; empty when the rectangle is the area
 */
data class Link(
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val quads: List<Quad>,
    val action: Action,
)

/** The topmost of these links (the last in drawing order) containing the point x, y (page units), or null. */
fun List<Link>.hit(x: Double, y: Double): Link? = if (!x.isFinite() || !y.isFinite()) null else lastOrNull { link ->
    if (link.quads.isEmpty()) {
        x >= minOf(link.x0, link.x1) && x <= maxOf(link.x0, link.x1) &&
            y >= minOf(link.y0, link.y1) && y <= maxOf(link.y0, link.y1)
    } else {
        link.quads.any { it.contains(x, y) }
    }
}

// Whether the convex quadrilateral contains the point, whichever its orientation.
private fun Quad.contains(x: Double, y: Double): Boolean {
    val xs = doubleArrayOf(x0, x1, x2, x3)
    val ys = doubleArrayOf(y0, y1, y2, y3)
    var positive = false
    var negative = false
    // The corners in order around the quadrilateral: bottom-left, bottom-right, top-right, top-left.
    for (i in 0 until 4) {
        val j = (i + 1) % 4
        val cross = (xs[j] - xs[i]) * (y - ys[i]) - (ys[j] - ys[i]) * (x - xs[i])
        if (cross > 0) positive = true
        if (cross < 0) negative = true
    }
    return !(positive && negative)
}

/** A layer (optional content group). */
data class Layer(
    val name: String,
    /** In the [Layers] object's current state. */
    val visible: Boolean,
    /** The document asks viewers not to let the user change it. */
    val locked: Boolean,
)

/** A row of the layer panel as the document presents it: a layer ([layer] is its index) or a [label]. */
data class LayerRow(val layer: Int?, val label: String?, val depth: Int)

/**
 * The document's layers with a visibility state of their own, initially that of [RenderIntent.VIEW]. Pass it in
 * [RenderOptions.layers] to render with that state; pages need not be loaded again. It may be changed while
 * pages render with it: each render uses the state it finds when it starts. Thread-safe.
 */
class Layers internal constructor(handle: Long) : NativeObject(handle, "Layers") {
    override fun destroy(handle: Long) = Native.layersClose(handle)

    private class State(val layers: List<Layer>, val rows: List<LayerRow>, val configs: List<String>)

    private fun state(): State {
        val p = withHandle { Native.layersState(it) }
        val layers = p.list { Layer(string(), bool(), bool()) }
        val rows = p.list {
            val layer = int()
            val depth = int()
            LayerRow(layer.takeIf { it >= 0 }, stringOrNull(), depth)
        }
        val configs = p.list { string() }
        return State(layers, rows, configs)
    }

    /** The layers with their current visibility. */
    val layers: List<Layer>
        get() = state().layers

    /** The layer panel: layers and labels, nested. */
    val rows: List<LayerRow>
        get() = state().rows

    /** The names of the alternate configurations the document defines (e.g. "Print", "Night"). */
    val configs: List<String>
        get() = state().configs

    /** Shows or hides layer [index]. Turning a layer on turns off the others of its radio-button groups. */
    fun setVisible(index: Int, visible: Boolean) = withHandle { Native.layersSetVisible(it, index, visible) }

    /**
     * Sets the state to configuration [config] (an index into [configs]) with its automatic states for the
     * object's intent; null: the default configuration.
     */
    fun applyConfig(config: Int?) = withHandle { Native.layersApplyConfig(it, config ?: -1) }

    /**
     * Sets the object's intent (initially [RenderIntent.VIEW]) and the state to the default configuration with
     * the automatic states for the intent's event.
     */
    fun applyIntent(intent: RenderIntent) = withHandle { Native.layersApplyIntent(it, intent.ordinal) }
}

// The handle of optional layers, 0 for none, held for the duration of block.
internal inline fun <R> withLayers(layers: Layers?, block: (Long) -> R): R =
    if (layers == null) block(0L) else layers.withHandle(block)
