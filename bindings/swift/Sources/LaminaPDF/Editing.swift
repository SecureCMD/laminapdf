// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Editing: ink annotations, edit generations and incremental saves.
import CLaminaPDF
import Foundation

/// How an ink annotation is drawn.
public struct InkStyle: Sendable, Equatable {
    public enum Blend: Int32, Sendable {
        /// A pen.
        case normal = 0
        /// A highlighter: multiplied with what is under it.
        case multiply = 1
    }

    /// RGB, 0...1.
    public var red: Float
    public var green: Float
    public var blue: Float
    /// Line width in page units.
    public var width: Float
    /// 0...1.
    public var opacity: Float
    public var blend: Blend

    public init(red: Float = 0, green: Float = 0, blue: Float = 0, width: Float = 2, opacity: Float = 1,
                blend: Blend = .normal) {
        self.red = red
        self.green = green
        self.blue = blue
        self.width = width
        self.opacity = opacity
        self.blend = blend
    }

    var c: lp_ink_style {
        var s = lp_ink_style()
        lp_ink_style_init(&s)
        s.color = (red, green, blue)
        s.width = width
        s.opacity = opacity
        s.blend = blend.rawValue
        return s
    }
}

/// One stroke of an ink annotation: x, y pairs in page units (the space of `Annotation`'s rectangle) and,
/// for pen pressure, one width per point.
public struct InkStroke: Sendable, Equatable {
    public var points: [Float]
    public var widths: [Float]?

    public init(points: [Float], widths: [Float]? = nil) {
        self.points = points
        self.widths = widths
    }
}

extension Document {
    /// Increases with every edit and every save.
    public var generation: UInt64 { (try? lp_document_generation(handle.get())) ?? 0 }

    /// Increases with every edit of page `index`; compare with `Page.generation`.
    public func pageGeneration(_ index: Int) -> UInt64 {
        guard let d = try? handle.get(), let i = Int32(exactly: index) else { return 0 }
        return lp_document_page_generation(d, i)
    }

    /// The document has edits not saved yet.
    public var isDirty: Bool { (try? lp_document_is_dirty(handle.get())) ?? 0 != 0 }

    /// Adds an ink annotation to page `page`; returns its id (`Annotation.name`).
    @discardableResult
    public func addInk(page: Int, strokes: [InkStroke], style: InkStyle) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        guard !strokes.isEmpty else { throw LaminaError(status: .argument, message: "no strokes") }
        var xy: [[Float]] = []
        for s in strokes {
            guard s.points.count >= 2, s.points.count % 2 == 0 else {
                throw LaminaError(status: .argument, message: "a stroke needs x, y pairs")
            }
            if let w = s.widths, w.count != s.points.count / 2 {
                throw LaminaError(status: .argument, message: "one width per point")
            }
            xy.append(s.points)
        }
        var st = style.c
        var id = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        try withStrokes(xy, strokes.map(\.widths)) { cs in
            try check(lp_document_add_ink(d, p, cs.baseAddress, Int32(cs.count), &st, &id, id.count))
        }
        return id.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Draws the ink annotation `id` of page `page` again with another style. Pen pressure is kept,
    /// relative to the width.
    public func setInkStyle(page: Int, id: String, style: InkStyle) throws {
        var st = style.c
        try check(lp_document_set_ink_style(try handle.get(), try cInt(page, "page"), id, &st))
    }

    /// Removes the annotation `id` of page `page`, with its popup.
    public func deleteAnnotation(page: Int, id: String) throws {
        try check(lp_document_delete_annot(try handle.get(), try cInt(page, "page"), id))
    }

    /// Saves the edits as an incremental update: the file's bytes stay as they were and the edits are
    /// appended, so signatures stay valid. The file the document was opened from is appended to in place;
    /// any other path gets the whole file. The document then stands for the file written.
    public func save(to url: URL) throws {
        try check(lp_document_save(try handle.get(), url.path))
    }

    /// The same to a descriptor open for writing: with `append`, the file the document was opened from;
    /// otherwise the whole file is written from offset 0. The descriptor stays the caller's.
    public func save(fileDescriptor fd: Int32, append: Bool) throws {
        try check(lp_document_save_fd(try handle.get(), fd, append ? UInt32(LP_SAVE_APPEND) : 0))
    }
}

/// Calls `body` with C strokes over `xy` and `widths`, kept alive for the call.
private func withStrokes<R>(_ xy: [[Float]], _ widths: [[Float]?],
                            _ body: (UnsafeBufferPointer<lp_ink_stroke>) throws -> R) rethrows -> R {
    var cs: [lp_ink_stroke] = []
    cs.reserveCapacity(xy.count)
    func next<T>(_ i: Int, _ body: (UnsafeBufferPointer<lp_ink_stroke>) throws -> T) rethrows -> T {
        if i == xy.count { return try cs.withUnsafeBufferPointer(body) }
        return try xy[i].withUnsafeBufferPointer { p in
            try withOptionalBuffer(widths[i]) { w in
                cs.append(lp_ink_stroke(points: p.baseAddress, widths: w, count: Int32(xy[i].count / 2)))
                return try next(i + 1, body)
            }
        }
    }
    return try next(0, body)
}

private func withOptionalBuffer<R>(_ a: [Float]?, _ body: (UnsafePointer<Float>?) throws -> R) rethrows -> R {
    guard let a else { return try body(nil) }
    return try a.withUnsafeBufferPointer { try body($0.baseAddress) }
}
