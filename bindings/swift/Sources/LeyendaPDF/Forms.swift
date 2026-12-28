// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Form fields, the form report and the document's fonts.
import CLeyendaPDF
import Foundation

extension Document {
    /// What the document's form and scripts need that the engine does not do (see `FormInfo`).
    public func formInfo() throws -> FormInfo {
        var i = lp_form_info()
        lp_form_info_init(&i)
        try check(lp_document_form_info(try handle.get(), &i))
        return FormInfo(xfa: XFAKind(rawValue: Int(i.xfa)) ?? .none, needsRendering: flag(i.needs_rendering),
                        hasCalculations: flag(i.has_calculations), hasScripts: flag(i.has_scripts),
                        fieldCount: Int(i.field_count), hasDocumentScripts: flag(i.has_document_scripts))
    }

    /// The document's interactive form fields, in tree order; empty when it has no form.
    public func formFields() throws -> [FormField] {
        var f: OpaquePointer?
        try check(lp_document_form(try handle.get(), &f))
        defer { lp_form_close(f) }
        let n = lp_form_count(f)
        var out: [FormField] = []
        out.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var x = lp_field()
            lp_field_init(&x)
            try check(lp_form_get(f, i, &x))
            let values = (0..<max(x.value_count, 0)).compactMap { optionalString(lp_form_value(f, i, $0)) }
            var options: [FieldOption] = []
            for k in 0..<max(x.option_count, 0) {
                var ev: UnsafePointer<CChar>?, display: UnsafePointer<CChar>?
                try check(lp_form_option(f, i, k, &ev, &display))
                options.append(FieldOption(exportValue: string(ev), display: string(display)))
            }
            var widgets: [FieldWidget] = []
            for k in 0..<max(x.widget_count, 0) {
                var w = lp_field_widget()
                lp_field_widget_init(&w)
                try check(lp_form_widget(f, i, k, &w))
                widgets.append(FieldWidget(page: optionalIndex(w.page), rect: PageRect(x0: w.x0, y0: w.y0, x1: w.x1, y1: w.y1),
                                           onState: string(w.on_state), on: flag(w.on)))
            }
            out.append(FormField(
                name: string(x.name), label: string(x.label), type: FieldType(rawValue: Int(x.type.rawValue)) ?? .unknown,
                flags: FieldFlags(rawValue: x.flags), value: string(x.value), values: values,
                defaultValue: string(x.default_value), options: options, widgets: widgets,
                maxLength: optionalIndex(x.max_length), isSigned: flag(x.is_signed),
                hasCalculation: flag(x.has_calculation), hasScripts: flag(x.has_scripts)))
        }
        return out
    }

    /// The fonts the document refers to, each font object once, in the order first found: those named in the
    /// resources of its pages, of the forms, patterns, soft masks and Type3 fonts these reach, of its
    /// annotations' appearances, and of the form's default resources. A font named there but never drawn is
    /// listed too. Reads the resources of every page without loading the pages: run it on a worker.
    public func fonts(cancel: CancelToken? = nil) throws -> [DocumentFont] {
        let d = try handle.get()
        var list: OpaquePointer?
        try withCancel(cancel) { c in try check(lp_document_fonts(d, c, &list)) }
        defer { lp_fonts_close(list) }
        let n = lp_fonts_count(list)
        var out: [DocumentFont] = []
        out.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var x = lp_font()
            lp_font_init(&x)
            try check(lp_fonts_get(list, i, &x))
            out.append(DocumentFont(
                name: string(x.name), subset: flag(x.subset), type: FontType(rawValue: Int(x.type.rawValue)) ?? .unknown,
                composite: flag(x.composite), embedded: flag(x.embedded), substitute: string(x.substitute),
                substituteAvailable: flag(x.substitute_available), encoding: string(x.encoding),
                page: optionalIndex(x.page), substituteInstalled: flag(x.substitute_installed)))
        }
        return out
    }
}
