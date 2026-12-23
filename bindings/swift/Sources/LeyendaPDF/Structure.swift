// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The logical structure of tagged documents.
import CLeyendaPDF
import Foundation

extension Document {
    /// The structure tree; no elements when the document is not tagged.
    public func structure() throws -> Structure {
        var s: OpaquePointer?
        try check(lp_document_structure(try handle.get(), &s))
        defer { lp_structure_close(s) }
        let n = lp_structure_count(s)
        var elements: [StructElement] = []
        elements.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var e = lp_struct_element()
            lp_struct_element_init(&e)
            try check(lp_structure_get(s, i, &e))
            var items: [StructItem] = []
            items.reserveCapacity(Int(max(e.item_count, 0)))
            for k in 0..<max(e.item_count, 0) {
                var it = lp_struct_item()
                lp_struct_item_init(&it)
                try check(lp_structure_get_item(s, i, k, &it))
                switch it.kind {
                case LP_STRUCT_ELEMENT:
                    items.append(.element(Int(it.element)))
                case LP_STRUCT_CONTENT:
                    items.append(.content(page: optionalIndex(it.page), mcid: Int(it.mcid), inForm: flag(it.in_form)))
                default:
                    items.append(.object(page: optionalIndex(it.page), objectNumber: it.object))
                }
            }
            elements.append(StructElement(
                type: string(e.type), role: string(e.role), title: string(e.title), alt: string(e.alt),
                actualText: string(e.actual_text), expansion: string(e.expansion), id: string(e.id),
                lang: string(e.lang), parent: optionalIndex(e.parent), depth: Int(e.depth),
                page: optionalIndex(e.page),
                bbox: flag(e.has_bbox) ? PageRect(x0: e.x0, y0: e.y0, x1: e.x1, y1: e.y1) : nil,
                items: items))
        }
        return Structure(marked: flag(lp_structure_marked(s)), elements: elements)
    }
}
