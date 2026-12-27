// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/** The kind of XFA form of a document. */
enum class Xfa {
    /** No XFA form. */
    NONE,

    /**
     * XFA together with AcroForm fields and pages that show them: the document is shown and filled through its
     * AcroForm fields.
     */
    HYBRID,

    /**
     * Dynamic XFA, or XFA without AcroForm fields: the pages hold only what a reader without XFA shows, often a
     * "please wait" message.
     */
    ONLY,
}

/**
 * What the document's form needs that the engine does not do. The engine does not run JavaScript: with
 * [hasCalculations], computed values in the file may be stale; with [hasScripts], formatting and checks of values
 * are not applied; with [hasDocumentScripts], what those scripts do (on opening, on clicks) does not happen.
 *
 * @property needsRendering the document asks to be drawn from its XFA form
 * @property hasCalculations fields whose values a script computes
 * @property hasScripts fields with keystroke, format or validate JavaScript
 * @property fieldCount AcroForm fields that hold a value (not their parents)
 * @property hasDocumentScripts other JavaScript: document-level scripts, the open action, document and page
 *   actions, annotation and button actions, bookmarks; with or without a form
 */
data class FormInfo(
    val xfa: Xfa,
    val needsRendering: Boolean,
    val hasCalculations: Boolean,
    val hasScripts: Boolean,
    val fieldCount: Int,
    val hasDocumentScripts: Boolean,
)

enum class FieldType { UNKNOWN, TEXT, CHECKBOX, RADIO, BUTTON, COMBO, LIST, SIGNATURE }

/** A choice of a combo box or list: the value it stores and the text it shows. */
data class FieldOption(val exportValue: String, val display: String)

/**
 * A place where a field appears.
 *
 * @property page from 0; null when not found
 * @property onState a check box or radio button: its state name when on
 * @property on it is on
 */
data class FieldWidget(
    val page: Int?,
    val x0: Double,
    val y0: Double,
    val x1: Double,
    val y1: Double,
    val onState: String,
    val on: Boolean,
)

/**
 * An interactive form field, as data. Absent strings are "".
 *
 * @property name fully qualified, e.g. "applicant.address.city"
 * @property label the name shown to users (/TU)
 * @property flags some of the field flags: [READ_ONLY], [REQUIRED], [NO_EXPORT], [MULTILINE], [PASSWORD],
 *   [MULTISELECT]
 * @property value the first value. A check box or radio group: the state name of the button that is on ("Off"
 *   when none)
 * @property values all values; several for a list with more than one selection
 * @property maxLength text fields; null when not limited
 * @property isSigned a signature field with a signature
 * @property hasCalculation a script computes its value; not run by the engine
 * @property hasScripts keystroke, format or validate JavaScript; not run by the engine
 */
data class FormField(
    val name: String,
    val label: String,
    val type: FieldType,
    val flags: Int,
    val value: String,
    val values: List<String>,
    val defaultValue: String,
    val options: List<FieldOption>,
    val widgets: List<FieldWidget>,
    val maxLength: Int?,
    val isSigned: Boolean,
    val hasCalculation: Boolean,
    val hasScripts: Boolean,
) {
    companion object {
        const val READ_ONLY = 1
        const val REQUIRED = 2
        const val NO_EXPORT = 4
        const val MULTILINE = 1 shl 12
        const val PASSWORD = 1 shl 13
        const val MULTISELECT = 1 shl 21
    }
}

internal fun Packed.formField(): FormField {
    val name = string()
    val label = string()
    val type = FieldType.entries.getOrElse(int()) { FieldType.UNKNOWN }
    val flags = int()
    val value = string()
    val defaultValue = string()
    val maxLength = int().takeIf { it >= 0 }
    val isSigned = bool()
    val hasCalculation = bool()
    val hasScripts = bool()
    val values = list { string() }
    val options = list { FieldOption(string(), string()) }
    val widgets = list {
        val page = int().takeIf { it >= 0 }
        val on = bool()
        FieldWidget(page, double(), double(), double(), double(), string(), on)
    }
    return FormField(
        name, label, type, flags, value, values, defaultValue, options, widgets, maxLength, isSigned, hasCalculation,
        hasScripts,
    )
}

/** The type of a font program. */
enum class FontType {
    /** No /Subtype, or one not listed here. */
    UNKNOWN,

    /** Type 1, compact (CFF) Type 1 included. */
    TYPE1,

    /** Multiple master. */
    MMTYPE1,
    TRUETYPE,

    /** Glyphs drawn by content streams. */
    TYPE3,

    /** Composite, with a missing or unknown descendant font. */
    TYPE0,

    /** Composite, CFF-based (CIDFontType0). */
    CID_TYPE0,

    /** Composite, TrueType-based (CIDFontType2). */
    CID_TYPE2,

    /** Embedded as an OpenType program, simple or composite. */
    OPENTYPE,
}

/**
 * A font the document refers to. Absent strings are "".
 *
 * @property name /BaseFont without the subset prefix
 * @property subset the name has a subset prefix ("ABCDEF+"): only the glyphs used are embedded
 * @property composite a Type0 font
 * @property embedded the font program is in the file; always for Type3 fonts
 * @property substitute not embedded: the font the engine draws it with, e.g. "texgyreheros-bold"
 * @property substituteAvailable the substitute was found in the context's font folder; when not, the font's text
 *   is not drawn
 * @property encoding "WinAnsiEncoding", "Identity-H", the name of an embedded CMap, …; "custom" for an encoding
 *   with /Differences or an unnamed CMap; "" for the font's own
 * @property page the first page that refers to it; null when only the form's default resources do
 * @property substituteInstalled the substitute is a font installed on the device (its PostScript name)
 */
data class Font(
    val name: String,
    val subset: Boolean,
    val type: FontType,
    val composite: Boolean,
    val embedded: Boolean,
    val substitute: String,
    val substituteAvailable: Boolean,
    val encoding: String,
    val page: Int?,
    val substituteInstalled: Boolean = false,
)

internal fun Packed.font(): Font {
    val name = string()
    val substitute = string()
    val encoding = string()
    val type = FontType.entries.getOrElse(int()) { FontType.UNKNOWN }
    val subset = bool()
    val composite = bool()
    val embedded = bool()
    val available = bool()
    val page = int().takeIf { it >= 0 }
    val installed = bool()
    return Font(name, subset, type, composite, embedded, substitute, available, encoding, page, installed)
}
