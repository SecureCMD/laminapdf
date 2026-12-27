// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Links, annotations and attachments: lists that keep their C list for hit testing and file contents.
import CLeyendaPDF
import Foundation

/// The link annotations of a page, in drawing order, from `Page.links()`. The list stays valid after the page
/// and its document are closed, and may be used from any number of threads at once.
public struct Links: RandomAccessCollection, Sendable {
    let handle: Handle
    let items: [Link]

    public var startIndex: Int { 0 }
    public var endIndex: Int { items.count }
    public subscript(position: Int) -> Link { items[position] }

    /// The index of the topmost link that contains the point (page units); nil when none does.
    public func hit(x: Double, y: Double) -> Int? {
        guard let p = try? handle.get() else { return nil }
        return optionalIndex(lp_links_hit(p, x, y))
    }
}

/// The annotations of a page, in drawing order, from `Page.annotations()`. The list stays valid after the
/// page and its document are closed, and may be used from any number of threads at once.
public struct Annotations: RandomAccessCollection, Sendable {
    let handle: Handle
    let items: [Annotation]

    public var startIndex: Int { 0 }
    public var endIndex: Int { items.count }
    public subscript(position: Int) -> Annotation { items[position] }

    /// The indices of the annotations inside `polygon` (x, y pairs in page units, closed): those with at least
    /// `fraction` of their points inside (an ink's stroke points, a line's ends, a polygon's vertices, otherwise
    /// its rectangle's corners, edge middles and centre). Popups are left out.
    public func lasso(_ polygon: [Double], fraction: Double = 0.5) throws -> [Int] {
        let p = try handle.get()
        guard polygon.count % 2 == 0 else { throw argumentError("polygon needs x, y pairs") }
        let points = try cInt(polygon.count / 2, "points")
        var out = [Int32](repeating: 0, count: 16)
        while true {
            let n = lp_annots_lasso(p, polygon, points, fraction, &out, Int32(out.count))
            if n <= out.count { return out.prefix(Int(Swift.max(n, 0))).map(Int.init) }
            out = [Int32](repeating: 0, count: Int(n))
        }
    }

    /// The matches of `query` in the handwritten notes of the page (`Annotation.inkWords`), in annotation and word
    /// order. Matched as `Text.find` matches.
    public func find(_ query: String, options: SearchOptions = SearchOptions()) throws -> [InkMatch] {
        let p = try handle.get()
        var o = options.c
        var n = lp_annots_find(p, query, &o, nil, 0)
        while n > 0 {
            var m0 = lp_ink_match()
            lp_ink_match_init(&m0)
            var buf = [lp_ink_match](repeating: m0, count: Int(n))
            let got = lp_annots_find(p, query, &o, &buf, n)
            if got <= n {
                return buf.prefix(Int(Swift.max(got, 0))).map {
                    InkMatch(annotation: Int($0.annot), firstWord: Int($0.first_word), wordCount: Int($0.word_count),
                             quad: Quad($0.quad))
                }
            }
            n = got
        }
        return []
    }

    /// The contents of the file attached to annotation `index`; nil when it has no file or the file cannot be
    /// read.
    public func fileContents(at index: Int) throws -> Data? {
        let p = try handle.get()
        let i = try cInt(index, "index")
        return readData { lp_annots_file(p, i, $0, $1) }
    }
}

/// The files attached to a document, from `Document.attachments()`. The list stays valid after the document
/// is closed, and may be used from any number of threads at once.
public struct Attachments: RandomAccessCollection, Sendable {
    let handle: Handle
    let items: [Attachment]

    public var startIndex: Int { 0 }
    public var endIndex: Int { items.count }
    public subscript(position: Int) -> Attachment { items[position] }

    /// The contents of attachment `index`; nil when it cannot be read.
    public func contents(at index: Int) throws -> Data? {
        let p = try handle.get()
        let i = try cInt(index, "index")
        return readData { lp_attachments_data(p, i, $0, $1) }
    }
}

extension Document {
    /// The files attached to the document itself.
    public func attachments() throws -> Attachments {
        var out: OpaquePointer?
        try check(lp_document_attachments(try handle.get(), &out))
        let list = Handle(out!, kind: "attachments") { lp_attachments_close($0) }
        let n = lp_attachments_count(out)
        var items: [Attachment] = []
        items.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var a = lp_attachment()
            lp_attachment_init(&a)
            try check(lp_attachments_get(out, i, &a))
            items.append(Attachment(name: string(a.name), description: string(a.description), mime: string(a.mime),
                                    created: string(a.created), modified: string(a.modified),
                                    fileSize: a.file_size >= 0 ? Int(exactly: a.file_size) : nil))
        }
        return Attachments(handle: list, items: items)
    }
}
