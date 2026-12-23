// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

enum class StructItemKind {
    /** A child element: [StructItem.element]. */
    ELEMENT,

    /** Marked content: the characters ([TextChar.mcid]) and images ([PageImage.mcid]) of a page. */
    CONTENT,

    /** An object, such as an annotation: [StructItem.objectNumber]. */
    OBJECT,
}

/**
 * A child of a structure element.
 *
 * @property element the index of the child element ([StructItemKind.ELEMENT])
 * @property page [StructItemKind.CONTENT] and [StructItemKind.OBJECT]; null when not known
 * @property mcid the marked-content id ([StructItemKind.CONTENT])
 * @property inForm marked content inside a form XObject: not matched by page text
 * @property objectNumber the object's number ([StructItemKind.OBJECT])
 */
data class StructItem(
    val kind: StructItemKind,
    val element: Int,
    val page: Int?,
    val mcid: Int,
    val inForm: Boolean,
    val objectNumber: Long,
)

/**
 * An element of the structure tree. Absent strings are "".
 *
 * @property type as in the file ("H1", "P", "Figure", or a custom type)
 * @property role the standard type it maps to
 * @property alt alternate description (figures, formulas)
 * @property actualText replacement text
 * @property expansion of an abbreviation
 * @property lang own or inherited
 * @property parent the index of the parent element; null at the top
 * @property page null when not known
 * @property hasBbox the layout bounding box x0, y0, x1, y1 is given
 * @property items the children in order
 */
data class StructElement(
    val type: String,
    val role: String,
    val title: String,
    val alt: String,
    val actualText: String,
    val expansion: String,
    val id: String,
    val lang: String,
    val parent: Int?,
    val depth: Int,
    val page: Int?,
    val hasBbox: Boolean,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val items: List<StructItem>,
)

/**
 * The logical structure of a tagged document: its elements in depth-first order. Empty when the document is not
 * tagged.
 *
 * @property marked the document says it is tagged (/MarkInfo /Marked)
 */
data class Structure(val marked: Boolean, val elements: List<StructElement>)

internal fun Packed.structure(): Structure {
    val marked = bool()
    val elements = list {
        val type = string()
        val role = string()
        val title = string()
        val alt = string()
        val actualText = string()
        val expansion = string()
        val id = string()
        val lang = string()
        val parent = int().takeIf { it >= 0 }
        val depth = int()
        val page = int().takeIf { it >= 0 }
        val hasBbox = bool()
        val x0 = double()
        val y0 = double()
        val x1 = double()
        val y1 = double()
        val items = list {
            val kind = StructItemKind.entries.getOrElse(int()) { StructItemKind.OBJECT }
            val element = int()
            val page = int().takeIf { it >= 0 }
            StructItem(kind, element, page, int(), bool(), long())
        }
        StructElement(
            type, role, title, alt, actualText, expansion, id, lang, parent, depth, page, hasBbox, x0, y0, x1, y1,
            items,
        )
    }
    return Structure(marked, elements)
}
