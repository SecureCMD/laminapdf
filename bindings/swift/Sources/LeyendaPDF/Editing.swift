// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Editing: ink and markup annotations, form field values, undo and redo, edit generations, incremental saves and copies.
import CLeyendaPDF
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

    /// Whether a stroke (x, y pairs) looks like a scribble, drawn back and forth over something, so that the app
    /// can erase what it covers (`Document.erase` by stroke along it, with `annotations`) instead of adding it.
    public static func isScribble(_ points: [Float]) -> Bool {
        lp_stroke_is_scribble(points, Int32(clamping: points.count / 2)) != 0
    }
}

/// A shape fitted to hand-drawn ink (`InkShape.fit`), to be stored as a markup annotation
/// (`Document.addShape`).
public struct InkShape: Sendable, Equatable {
    public enum Kind: Int32, Sendable {
        case line = 1
        /// A line with a head drawn at one end (or both).
        case arrow = 2
        /// `points`: its 4 corners.
        case rectangle = 3
        /// `points`: 32 around it.
        case ellipse = 4
        /// Closed, 3 to 8 corners.
        case polygon = 5
        /// Open, 3 to 8 vertices.
        case polyline = 6
    }

    public var kind: Kind
    /// x, y pairs in page units: line ends (tail first), corners or vertices; at most 32 points.
    public var points: [Float]
    /// A level rectangle or ellipse: its box; otherwise the points' box.
    public var box: PageRect
    /// A rectangle or ellipse with its sides along the page's axes (within 10 degrees).
    public var level: Bool
    public var arrowStart: Bool
    public var arrowEnd: Bool
    /// The mean distance of the ink from the shape, as a fraction of its size.
    public var error: Double

    public init(kind: Kind, points: [Float], box: PageRect, level: Bool = false, arrowStart: Bool = false,
                arrowEnd: Bool = false, error: Double = 0) {
        self.kind = kind
        self.points = points
        self.box = box
        self.level = level
        self.arrowStart = arrowStart
        self.arrowEnd = arrowEnd
        self.error = error
    }

    /// The line, arrow, rectangle, ellipse, polygon or polyline `strokes` draw, by geometric fitting (for
    /// example when the pen is held still at the end of a stroke); nil when nothing fits (keep the ink).
    /// `tolerance`: how far the ink may stray, as a fraction of the shape's size; 0 for the default.
    public static func fit(_ strokes: [InkStroke], tolerance: Double = 0) throws -> InkShape? {
        guard !strokes.isEmpty else { throw argumentError("no strokes") }
        for s in strokes where s.points.count < 2 || s.points.count % 2 != 0 {
            throw argumentError("a stroke needs x, y pairs")
        }
        var out = lp_shape()
        lp_shape_init(&out)
        try withStrokes(strokes.map(\.points), strokes.map(\.widths)) { cs in
            try check(lp_fit_shape(cs.baseAddress, Int32(cs.count), tolerance, &out))
        }
        guard let kind = Kind(rawValue: out.kind) else { return nil }
        let n = Int(max(0, min(out.point_count, 32)))
        let points = withUnsafeBytes(of: out.points) { Array($0.bindMemory(to: Float.self).prefix(2 * n)) }
        return InkShape(kind: kind, points: points, box: PageRect(x0: out.x0, y0: out.y0, x1: out.x1, y1: out.y1),
                        level: out.level != 0, arrowStart: out.arrow_start != 0, arrowEnd: out.arrow_end != 0,
                        error: out.error)
    }

    var c: lp_shape {
        get throws {
            guard points.count % 2 == 0, points.count <= 64 else { throw argumentError("at most 32 x, y pairs") }
            var s = lp_shape()
            lp_shape_init(&s)
            s.kind = kind.rawValue
            withUnsafeMutableBytes(of: &s.points) { raw in
                let f = raw.bindMemory(to: Float.self)
                for (i, v) in points.enumerated() { f[i] = v }
            }
            s.point_count = Int32(points.count / 2)
            s.x0 = box.x0; s.y0 = box.y0; s.x1 = box.x1; s.y1 = box.y1
            s.level = level ? 1 : 0
            s.arrow_start = arrowStart ? 1 : 0
            s.arrow_end = arrowEnd ? 1 : 0
            s.error = error
            return s
        }
    }
}

/// How a stroke is matched to text (`Text.snapInk`, `Page.snapInkToImageText`).
public struct InkSnapOptions: Sendable, Equatable {
    public enum Tool: Int32, Sendable {
        /// Underlines and strike-throughs.
        case pen = 0
        /// Covers: highlights.
        case highlighter = 1
    }

    public var tool: Tool
    /// The pen's width, page units; a pen as wide as half the letters highlights.
    public var width: Double
    /// Degrees between the stroke and the line.
    public var maxAngle: Double
    /// Clip to characters rather than whole words (text only).
    public var byChar: Bool

    public init(tool: Tool = .pen, width: Double = 1, maxAngle: Double = 10, byChar: Bool = false) {
        self.tool = tool
        self.width = width
        self.maxAngle = maxAngle
        self.byChar = byChar
    }

    var c: lp_ink_snap_options {
        var o = lp_ink_snap_options()
        lp_ink_snap_options_init(&o)
        o.tool = tool.rawValue
        o.width = width
        o.max_angle = maxAngle
        o.by_char = byChar ? 1 : 0
        return o
    }
}

/// A hand-drawn stroke matched to the line of text it targets, as a text markup (`Document.snapInk`).
public struct InkSnap: Sendable, Equatable {
    /// `.underline`, `.strikeOut`, `.squiggly` or `.highlight`.
    public var kind: MarkupKind
    /// The characters covered (`Text.snapInk`: text indices) or the words (`Page.snapInkToImageText`).
    public var first: Int
    public var count: Int
    /// One per line, or per piece of a line mixing directions; at most 16.
    public var quads: [Quad]
    /// How clearly the line won over the next reading, 0 to 1.
    public var margin: Double

    public init(kind: MarkupKind, first: Int, count: Int, quads: [Quad], margin: Double = 1) {
        self.kind = kind
        self.first = first
        self.count = count
        self.quads = quads
        self.margin = margin
    }

    /// nil for kind 0 (keep the ink).
    init?(_ s: lp_ink_snap) {
        guard s.kind != 0, let kind = MarkupKind(rawValue: s.kind) else { return nil }
        let n = Int(max(0, min(s.quad_count, 16)))
        let quads = withUnsafeBytes(of: s.quads) { Array($0.bindMemory(to: lp_quad.self).prefix(n)).map(Quad.init) }
        self.init(kind: kind, first: Int(s.first), count: Int(s.count), quads: quads, margin: s.margin)
    }

    var c: lp_ink_snap {
        get throws {
            guard quads.count <= 16 else { throw argumentError("at most 16 quads") }
            var s = lp_ink_snap()
            lp_ink_snap_init(&s)
            s.kind = kind.rawValue
            s.first = try cInt(first, "first")
            s.count = try cInt(count, "count")
            withUnsafeMutableBytes(of: &s.quads) { raw in
                let q = raw.bindMemory(to: lp_quad.self)
                for (i, v) in quads.enumerated() { q[i] = v.c }
            }
            s.quad_count = Int32(quads.count)
            s.margin = margin
            return s
        }
    }
}

/// Runs a snap call on a stroke and its options.
func snapStroke(_ points: [Float], _ options: InkSnapOptions,
                _ call: (UnsafePointer<Float>?, Int32, UnsafePointer<lp_ink_snap_options>, UnsafeMutablePointer<lp_ink_snap>) -> lp_status)
    throws -> InkSnap? {
    guard points.count >= 2, points.count % 2 == 0 else { throw argumentError("a stroke needs x, y pairs") }
    let n = try cInt(points.count / 2, "points")
    var o = options.c
    var out = lp_ink_snap()
    lp_ink_snap_init(&out)
    try check(points.withUnsafeBufferPointer { call($0.baseAddress, n, &o, &out) })
    return InkSnap(out)
}

/// How `Document.erase` erases.
public enum EraseMode: Int32, Sendable {
    /// The ink strokes the track touches go, whole.
    case stroke = 0
    /// The parts of strokes within the radius of the track go, splitting strokes.
    case area = 1
}

/// The kind of a markup annotation, and which of `Markup`'s fields it uses.
public enum MarkupKind: Int32, Sendable {
    /// Text markup: `quads`.
    case highlight = 1
    /// Text markup: `quads`.
    case underline = 2
    /// Text markup: `quads`.
    case strikeOut = 3
    /// Text markup: `quads`.
    case squiggly = 4
    /// A sticky note: `points` holds its icon's top-left corner.
    case note = 5
    /// Text shown on the page: `rect`, `text`, `fontSize`, `intent` and `alignment`; a callout's line: `points`
    /// (its tip, then optionally a knee) and `lineStart`.
    case freeText = 6
    /// `points`: its two ends.
    case line = 7
    /// `rect`.
    case square = 8
    /// `rect`: the ellipse inscribed in it.
    case circle = 9
    /// `points`: the vertices (3 or more).
    case polygon = 10
    /// `points`: the vertices (2 or more).
    case polyline = 11
    /// `rect` and `text`.
    case stamp = 12
    /// Text inserted: a caret after the last of `quads`; `text` is what to insert.
    case caret = 13
    /// Text replaced: `quads` struck out and a caret after them, one annotation; `text` is the replacement.
    case replace = 14
    /// Tape: an opaque strip of `color` over `rect`; `Document.setAnnotationHidden` lifts and lays it again.
    case tape = 15
}

/// What a free text annotation is: a text box, typewriter text, or a callout (a box with a line to a point).
public enum FreeTextIntent: Int32, Sendable {
    case box = 0
    case typewriter = 1
    case callout = 2
}

/// How free text lines up in its box.
public enum FreeTextAlignment: Int32, Sendable {
    case left = 0
    case center = 1
    case right = 2
}

/// How a line or polyline ends.
public enum LineEnding: Int32, Sendable {
    case none = 0
    case openArrow = 1
    case closedArrow = 2
    case circle = 3
    case square = 4
}

/// A markup annotation other than ink: what it marks, how it looks and its texts. Each kind uses some of
/// the fields (see `MarkupKind`); the others are ignored.
public struct Markup: Sendable, Equatable {
    public var kind: MarkupKind
    /// Text markup: the text's quads, as the text API gives them.
    public var quads: [Quad]
    /// x, y pairs in page units.
    public var points: [Float]
    /// Page units.
    public var rect: PageRect
    /// The mark, the line or border, the text.
    public var color: RGBColor
    /// 0...1.
    public var opacity: Float
    /// Lines and borders, page units (0: no border on free text and stamps).
    public var width: Float
    /// Shapes, closed line endings and free text are filled with it; nil for none.
    public var fill: RGBColor?
    /// Lines and polylines.
    public var lineStart: LineEnding
    public var lineEnd: LineEnding
    /// Free text.
    public var fontSize: Float
    /// Free text and stamps: the text shown (drawn in Helvetica, characters outside Windows-1252 as "?"); carets
    /// and replaced text: the text to put in.
    public var text: String?
    /// The comment.
    public var contents: String?
    public var author: String?
    /// Free text.
    public var intent: FreeTextIntent
    /// Free text.
    public var alignment: FreeTextAlignment

    /// A markup of `kind` with its defaults: its usual colour (yellow highlights and notes, red lines and
    /// shapes, black free text), opacity 1, width 1, no fill, no line endings, font size 12 and stamp text
    /// "Approved".
    public init(kind: MarkupKind) {
        var m = lp_markup()
        lp_markup_init(&m, kind.rawValue)
        self.kind = kind
        quads = []
        points = []
        rect = PageRect(x0: m.x0, y0: m.y0, x1: m.x1, y1: m.y1)
        color = RGBColor(m.color)
        opacity = m.opacity
        width = m.width
        fill = m.has_fill != 0 ? RGBColor(m.fill) : nil
        lineStart = LineEnding(rawValue: m.line_start) ?? .none
        lineEnd = LineEnding(rawValue: m.line_end) ?? .none
        fontSize = m.font_size
        text = m.text.map { String(cString: $0) }
        contents = m.contents.map { String(cString: $0) }
        author = m.author.map { String(cString: $0) }
        intent = FreeTextIntent(rawValue: m.intent) ?? .box
        alignment = FreeTextAlignment(rawValue: m.align) ?? .left
    }

    /// Calls `body` with the C markup, its arrays and strings kept alive for the call.
    func withC<R>(_ body: (UnsafePointer<lp_markup>) throws -> R) throws -> R {
        guard points.count % 2 == 0 else { throw argumentError("points need x, y pairs") }
        var m = lp_markup()
        lp_markup_init(&m, kind.rawValue)
        m.quad_count = try cInt(quads.count, "quads")
        m.point_count = try cInt(points.count / 2, "points")
        m.x0 = rect.x0
        m.y0 = rect.y0
        m.x1 = rect.x1
        m.y1 = rect.y1
        m.color = (color.red, color.green, color.blue)
        m.opacity = opacity
        m.width = width
        m.has_fill = fill == nil ? 0 : 1
        if let fill { m.fill = (fill.red, fill.green, fill.blue) }
        m.line_start = lineStart.rawValue
        m.line_end = lineEnd.rawValue
        m.font_size = fontSize
        m.intent = intent.rawValue
        m.align = alignment.rawValue
        let cq = quads.map(\.c)
        return try cq.withUnsafeBufferPointer { q in
            try points.withUnsafeBufferPointer { p in
                try withOptionalCString(text) { t in
                    try withOptionalCString(contents) { c in
                        try withOptionalCString(author) { a in
                            m.quads = q.baseAddress
                            m.points = p.baseAddress
                            m.text = t
                            m.contents = c
                            m.author = a
                            return try body(&m)
                        }
                    }
                }
            }
        }
    }
}

extension Markup {
    /// The standard stamp names (ISO 32000-2), "Approved" first.
    public static var standardStamps: [String] {
        var out: [String] = []
        var i: Int32 = 0
        while let n = lp_standard_stamp(i) {
            out.append(String(cString: n))
            i += 1
        }
        return out
    }

    /// A stamp for a standard name (or its label, "Not Approved"), with its label and usual colour; for any
    /// other name a stamp showing that text. A second line of `text` (who, when) shows smaller under the first.
    public static func stamp(_ name: String) -> Markup {
        var m = Markup(kind: .stamp)
        var c = lp_markup()
        name.withCString { n in
            _ = lp_markup_init_stamp(&c, n)
            m.text = c.text.map { String(cString: $0) }
        }
        m.color = RGBColor(c.color)
        return m
    }
}

/// The picture of an image stamp.
public enum StampImage: Sendable {
    /// R G B A bytes (straight alpha), rows `stride` bytes apart; transparent pixels show the page (stickers).
    case rgba(Data, width: Int, height: Int, stride: Int)
    /// A JPEG file, kept as it is.
    case jpeg(Data)
}

extension Document {
    /// Adds a stamp showing `image` stretched over `rect` on page `page`; returns its id.
    @discardableResult
    public func addImageStamp(page: Int, rect: PageRect, image: StampImage, opacity: Float = 1, name: String? = nil,
                              contents: String? = nil, author: String? = nil) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        var st = lp_image_stamp()
        lp_image_stamp_init(&st)
        st.x0 = rect.x0
        st.y0 = rect.y0
        st.x1 = rect.x1
        st.y1 = rect.y1
        st.opacity = opacity
        var id = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        let bytes: Data
        switch image {
        case let .rgba(data, width, height, stride):
            bytes = data
            st.width = try cInt(width, "width")
            st.height = try cInt(height, "height")
            st.stride = stride
            guard stride >= 0, data.count >= stride * max(height - 1, 0) + width * 4 else {
                throw argumentError("the pixels are fewer than width, height and stride say")
            }
        case let .jpeg(data):
            bytes = data
            st.jpeg_size = data.count
        }
        try bytes.withUnsafeBytes { raw in
            if case .jpeg = image { st.jpeg = raw.baseAddress } else { st.rgba = raw.bindMemory(to: UInt8.self).baseAddress }
            try withOptionalCString(name) { n in
                try withOptionalCString(contents) { c in
                    try withOptionalCString(author) { a in
                        st.name = n
                        st.contents = c
                        st.author = a
                        try check(lp_document_add_image_stamp(d, p, &st, &id, id.count))
                    }
                }
            }
        }
        return id.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Moves and resizes the stamp `id` (text or image) of page `page`: its appearance is stretched to `rect`.
    /// Throws `.unsupported` for other kinds (use `setMarkup`).
    public func setAnnotationRect(page: Int, id: String, _ rect: PageRect) throws {
        try check(lp_document_set_annot_rect(try handle.get(), try cInt(page, "page"), id, rect.x0, rect.y0, rect.x1,
                                             rect.y1))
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

    /// Limits the groups blended point by point, for the renders that start after the call: the memory their textures
    /// may take, in bytes, and their work, in points evaluated (0: the default of each, 512 MB and 4e11). A page that
    /// would need more draws them with fewer points or coarser textures. Throws `.argument` for a negative or
    /// non-finite work.
    public func setPointLimits(textureBytes: Int, work: Double = 0) throws {
        guard textureBytes >= 0 else { throw LeyendaError(status: .argument, message: "negative texture size") }
        try check(lp_document_set_point_limits(try handle.get(), textureBytes, work))
    }

    /// Takes back the newest edit (annotations, form field values, pages); returns the page it changed, or nil
    /// when it changed none. Throws `.argument` when there is nothing to take back.
    @discardableResult
    public func undo() throws -> Int? {
        var page: Int32 = -1
        try check(lp_document_undo(try handle.get(), &page))
        return page >= 0 ? Int(page) : nil
    }

    /// Makes again the newest edit taken back; returns the page it changed, or nil when it changed none.
    /// Throws `.argument` when there is nothing to make again. A new edit drops the steps to make again.
    @discardableResult
    public func redo() throws -> Int? {
        var page: Int32 = -1
        try check(lp_document_redo(try handle.get(), &page))
        return page >= 0 ? Int(page) : nil
    }

    /// The edits `undo` can take back.
    public var undoCount: Int { Int((try? lp_document_undo_count(handle.get())) ?? 0) }

    /// The edits `redo` can make again.
    public var redoCount: Int { Int((try? lp_document_redo_count(handle.get())) ?? 0) }

    /// There is an edit to take back.
    public var canUndo: Bool { undoCount > 0 }

    /// There is an edit to make again.
    public var canRedo: Bool { redoCount > 0 }

    /// Adds an ink annotation to page `page`; returns its id (`Annotation.name`).
    @discardableResult
    public func addInk(page: Int, strokes: [InkStroke], style: InkStyle) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        guard !strokes.isEmpty else { throw LeyendaError(status: .argument, message: "no strokes") }
        var xy: [[Float]] = []
        for s in strokes {
            guard s.points.count >= 2, s.points.count % 2 == 0 else {
                throw LeyendaError(status: .argument, message: "a stroke needs x, y pairs")
            }
            if let w = s.widths, w.count != s.points.count / 2 {
                throw LeyendaError(status: .argument, message: "one width per point")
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

    /// Adds a markup annotation to page `page`; returns its id (`Annotation.name`).
    @discardableResult
    public func addMarkup(page: Int, _ markup: Markup) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        var id = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        try markup.withC { m in try check(lp_document_add_markup(d, p, m, &id, id.count)) }
        return id.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Stores the words a recogniser read in the ink annotation `id` of page `page`, replacing earlier ones, as its
    /// comment and searchable words (`Annotations.find`); an empty list takes them away. A comment that did not
    /// come from here is kept. One undo step. Throws `.argument` when the annotation is not ink.
    public func setInkText(page: Int, id: String, words: [InkWord]) throws {
        let d = try handle.get()
        let p = try cInt(page, "page")
        let n = try cInt(words.count, "words")
        try withCStrings(words.map(\.text)) { texts in
            var w0 = lp_ink_word()
            lp_ink_word_init(&w0)
            var cw = [lp_ink_word](repeating: w0, count: words.count)
            for i in words.indices {
                cw[i].text = texts[i]
                cw[i].quad = words[i].quad.c
            }
            try check(lp_document_set_ink_text(d, p, id, cw, n))
        }
    }

    /// Replaces the ink annotation `inkID` of page `page` with the markup of `snap` (the ink's colour and opacity),
    /// in its place among the page's annotations; the ink is kept inside it for `unsnapInk`. One undo step. Returns
    /// the markup's id (`Annotation.name`).
    @discardableResult
    public func snapInk(page: Int, inkID: String, snap: InkSnap) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        var s = try snap.c
        var id = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        try check(lp_document_snap_ink(d, p, inkID, &s, &id, id.count))
        return id.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Turns the markup `id` of page `page` made by `snapInk` back into the ink it came from; returns the ink's id.
    /// Throws `.argument` when the markup did not come from ink. One undo step.
    @discardableResult
    public func unsnapInk(page: Int, id: String) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        var ink = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        try check(lp_document_unsnap_ink(d, p, id, &ink, ink.count))
        return ink.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Adds `shape` to page `page` as the markup that stores it: a line with its arrow heads, a square or circle when
    /// level, otherwise a polygon or polyline; nil `color`, `width` and `opacity` take the line markup's defaults.
    /// Returns its id (`Annotation.name`).
    @discardableResult
    public func addShape(page: Int, _ shape: InkShape, color: RGBColor? = nil, width: Float? = nil,
                         opacity: Float? = nil) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        var s = try shape.c
        var m = lp_markup()
        lp_markup_init(&m, MarkupKind.line.rawValue)
        if let color { m.color = (color.red, color.green, color.blue) }
        if let width { m.width = width }
        if let opacity { m.opacity = opacity }
        var id = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        try withUnsafePointer(to: &s) { sp in
            try check(lp_shape_markup(sp, &m))
            try check(lp_document_add_markup(d, p, &m, &id, id.count))
        }
        return id.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }

    /// Replaces the shape, style and texts of the markup annotation `id` of page `page`. Its kind stays the
    /// same; its id, replies, popup and creation date are kept.
    public func setMarkup(page: Int, id: String, _ markup: Markup) throws {
        let d = try handle.get()
        let p = try cInt(page, "page")
        try markup.withC { m in try check(lp_document_set_markup(d, p, id, m)) }
    }

    /// Sets the comment of the annotation `id` of page `page`, of any type; nil or "" removes it.
    public func setAnnotationContents(page: Int, id: String, _ contents: String?) throws {
        let d = try handle.get()
        let p = try cInt(page, "page")
        try withOptionalCString(contents) { c in try check(lp_document_set_annot_contents(d, p, id, c)) }
    }

    /// Hides or shows the annotation `id` of page `page`, of any type: tape is lifted and laid again this way. A
    /// hidden annotation is not drawn but is still listed. One undo step.
    public func setAnnotationHidden(page: Int, id: String, _ hidden: Bool) throws {
        try check(lp_document_set_annot_hidden(try handle.get(), try cInt(page, "page"), id, hidden ? 1 : 0))
    }

    /// Puts the annotation `id` of page `page` in the layer named `layer`, made when the document has none of
    /// that name (visible, listed with the document's layers); nil or "" takes it out of its layer. Hiding the
    /// layer hides every annotation in it. One undo step.
    public func setAnnotationLayer(page: Int, id: String, _ layer: String?) throws {
        let d = try handle.get()
        let p = try cInt(page, "page")
        try withOptionalCString(layer) { l in try check(lp_document_set_annot_layer(d, p, id, l)) }
    }

    /// Moves, resizes or turns the annotations `ids` of page `page` by `matrix` (page units to page units), one undo
    /// step for all of them. Ink is drawn again from its moved points, its width scaled with the area; other kinds
    /// keep their appearance, carried along, and their geometry is moved with it.
    public func transformAnnotations(page: Int, ids: [String], matrix: Matrix) throws {
        let d = try handle.get()
        let p = try cInt(page, "page")
        let m = [matrix.a, matrix.b, matrix.c, matrix.d, matrix.e, matrix.f]
        try withCStrings(ids) { list in
            try check(lp_document_transform_annots(d, p, list.baseAddress, Int32(list.count), m))
        }
    }

    /// Recolours, changes the width (page units) or the opacity (0...1) of the ink annotations `ids` of page `page`,
    /// one undo step for all of them; what is nil stays as it is. Throws `.unsupported`, changing nothing, when one
    /// is not ink.
    public func restyleAnnotations(page: Int, ids: [String], color: RGBColor? = nil, width: Float? = nil,
                                   opacity: Float? = nil) throws {
        var r = lp_restyle()
        lp_restyle_init(&r)
        if let color {
            r.what |= UInt32(LP_RESTYLE_COLOR)
            r.color = (color.red, color.green, color.blue)
        }
        if let width {
            r.what |= UInt32(LP_RESTYLE_WIDTH)
            r.width = width
        }
        if let opacity {
            r.what |= UInt32(LP_RESTYLE_OPACITY)
            r.opacity = opacity
        }
        guard r.what != 0 else { throw argumentError("nothing to restyle") }
        let d = try handle.get()
        let p = try cInt(page, "page")
        try withCStrings(ids) { list in
            try check(lp_document_restyle_annots(d, p, list.baseAddress, Int32(list.count), &r))
        }
    }

    /// Erases ink on page `page` along `path` (x, y pairs in page units; one point for a tap) as `mode` says, within
    /// `radius` page units; an ink annotation left without strokes is removed. `highlightersOnly`: only highlighter
    /// ink; `annotations`: by stroke, also other annotations the track crosses (not form fields or links). One undo
    /// step for the whole track. Returns how many annotations changed or went (0: no step).
    @discardableResult
    public func erase(page: Int, path: [Float], mode: EraseMode = .stroke, radius: Double = 4,
                      highlightersOnly: Bool = false, annotations: Bool = false) throws -> Int {
        guard path.count % 2 == 0 else { throw argumentError("path needs x, y pairs") }
        var e = lp_eraser()
        lp_eraser_init(&e)
        e.mode = mode.rawValue
        e.radius = radius
        e.flags = (highlightersOnly ? UInt32(LP_ERASE_HIGHLIGHTERS) : 0) | (annotations ? UInt32(LP_ERASE_ANNOTS) : 0)
        var changed: Int32 = 0
        try check(lp_document_erase(try handle.get(), try cInt(page, "page"), path, try cInt(path.count / 2, "points"),
                                    &e, &changed))
        return Int(changed)
    }

    /// Removes the annotation `id` of page `page`, with its popup.
    public func deleteAnnotation(page: Int, id: String) throws {
        try check(lp_document_delete_annot(try handle.get(), try cInt(page, "page"), id))
    }

    /// Sets the value of the form field with fully qualified name `name` and draws its widgets again. A text
    /// field takes the text; a check box or radio group the state to turn on, or "Off"; a combo box or list an
    /// option's export value or display text. nil or "" clears it. Scripts are not run.
    public func setField(_ name: String, to value: String?) throws {
        let d = try handle.get()
        try withOptionalCString(value) { v in try check(lp_document_set_field(d, name, v)) }
    }

    /// Sets the selected values of a list that allows several selections; an empty array clears it.
    /// Scripts are not run.
    public func setField(_ name: String, values: [String]) throws {
        let d = try handle.get()
        let count = try cInt(values.count, "values")
        let copies = values.map { UnsafePointer(strdup($0)) }
        defer { copies.forEach { free(UnsafeMutablePointer(mutating: $0)) } }
        try copies.withUnsafeBufferPointer { p in
            try check(lp_document_set_field_values(d, name, p.baseAddress, count))
        }
    }

    /// Saves the edits as an incremental update: the file's bytes stay as they were and the edits are
    /// appended, so signatures stay valid. The file the document was opened from is appended to in place;
    /// any other path gets the whole file. The document then stands for the file written. A damaged
    /// document throws `.readOnly`: save a copy instead.
    public func save(to url: URL) throws {
        try check(lp_document_save(try handle.get(), url.path))
    }

    /// The same to a descriptor open for writing: with `append`, the file the document was opened from;
    /// otherwise the whole file is written from offset 0. The descriptor stays the caller's.
    public func save(fileDescriptor fd: Int32, append: Bool) throws {
        try check(lp_document_save_fd(try handle.get(), fd, append ? UInt32(LP_SAVE_APPEND) : 0))
    }

    /// Writes the document with its edits as a new file, without earlier revisions; for damaged files and clean
    /// copies. An encrypted document stays encrypted unless `decrypt`. The document's own edits stay unsaved.
    public func saveCopy(to url: URL, decrypt: Bool = false) throws {
        try check(lp_document_save_copy(try handle.get(), url.path, decrypt ? UInt32(LP_SAVE_DECRYPT) : 0))
    }

    /// Writes a new file where scanned pages (those `Look.cleanScan` changes) become one 1-bit image each, drawn as
    /// that look draws them; other pages are copied. The outline, form fields, logical structure and the scanned
    /// pages' text layers are left out. `resolution` is in pixels per page unit (300 dpi by default, at most
    /// 600 dpi). Needs the document's permission to copy its content.
    public func saveCleanScans(to url: URL, resolution: Double = 300.0 / 72, cancel: CancelToken? = nil) throws {
        var o = lp_clean_scan_options()
        lp_clean_scan_options_init(&o)
        o.resolution = resolution
        let d = try handle.get()
        try withCancel(cancel) { c in
            o.cancel = c
            let status = lp_document_save_clean_scans(d, url.path, &o)
            o.cancel = nil
            try check(status)
        }
    }

    // MARK: - Organising pages

    /// The pages become `order`: indices of the current pages in their new order. A page not listed is deleted,
    /// a page listed elsewhere moves, and a page listed again is copied there with its annotations (not form
    /// fields' widgets). Links, outline items and the open action that lead to a deleted page lose that target;
    /// page labels follow their pages. One undo step; load again the pages whose generation changed. Throws
    /// `.unsupported` when the page tree cannot be edited (save a copy and open it).
    public func arrangePages(_ order: [Int]) throws {
        let h = try handle.get()
        let o = try order.map { try cInt($0, "page") }
        try check(o.withUnsafeBufferPointer { lp_document_arrange_pages(h, $0.baseAddress, Int32($0.count)) })
    }

    /// Deletes `pages`; at least one page must stay.
    public func deletePages(_ pages: [Int]) throws {
        let gone = Set(pages)
        try arrangePages((0..<pageCountNow()).filter { !gone.contains($0) })
    }

    /// Moves `pages`, in the order given, to stand before page `index` (the page count: to the end).
    public func movePages(_ pages: [Int], to index: Int) throws {
        let moved = Set(pages)
        let rest = try (0..<pageCountNow()).filter { !moved.contains($0) }
        let at = rest.filter { $0 < index }.count
        try arrangePages(Array(rest[..<at]) + pages + Array(rest[at...]))
    }

    /// Copies each of `pages` to stand right after it.
    public func duplicatePages(_ pages: [Int]) throws {
        let copied = Set(pages)
        try arrangePages((0..<pageCountNow()).flatMap { copied.contains($0) ? [$0, $0] : [$0] })
    }

    /// Turns `pages` by `degrees`, a multiple of 90, clockwise as the page is shown. One undo step.
    public func rotatePages(_ pages: [Int], by degrees: Int) throws {
        let h = try handle.get()
        let p = try pages.map { try cInt($0, "page") }
        let d = try cInt(degrees, "degrees")
        try check(p.withUnsafeBufferPointer { lp_document_rotate_pages(h, $0.baseAddress, Int32($0.count), d) })
    }

    /// Writes a new file of the pages listed in `order` (as for `arrangePages`), with the document's edits and
    /// without its logical structure; `decrypt` as for `saveCopy`. The document itself does not change.
    public func extractPages(_ order: [Int], to url: URL, decrypt: Bool = false) throws {
        let h = try handle.get()
        let o = try order.map { try cInt($0, "page") }
        let flags = decrypt ? UInt32(LP_SAVE_DECRYPT) : 0
        try check(o.withUnsafeBufferPointer {
            lp_document_extract_pages(h, $0.baseAddress, Int32($0.count), url.path, flags)
        })
    }

    /// Inserts `count` new pages before page `index` (the page count: after the last), `width` x `height`
    /// points (A4 by default), blank or ruled; `spacing` between rules, grid lines or dots in points (nil: 24 for
    /// rules, 5 mm otherwise). Page labels continue the numbering of the page before them. One undo step.
    public func insertBlankPages(at index: Int, count: Int = 1, width: Double = 595.2756, height: Double = 841.8898,
                                 template: PageTemplate = .blank, spacing: Double? = nil) throws {
        let h = try handle.get()
        var p = lp_new_page()
        lp_new_page_init(&p)
        p.width = width
        p.height = height
        p.template_kind = template.rawValue
        p.spacing = spacing ?? 0
        try check(lp_document_insert_blank_pages(h, try cInt(index, "page"), try cInt(count, "count"), &p))
    }

    /// Inserts copies of pages of `other` (indices in that order; nil: all of them) before page `index` (the page
    /// count: to merge the documents). The copies take what they use, their annotations other than form fields'
    /// widgets and their layers; links lead to the copies of the pages they led to, and are left out when that
    /// page is not copied. `other` is only read and may be closed after. One undo step. Throws `.readOnly` when
    /// the other document's permissions do not allow copying its content.
    public func insertPages(from other: Document, pages: [Int]? = nil, at index: Int) throws {
        let h = try handle.get()
        let src = try other.handle.get()
        let at = try cInt(index, "page")
        try withExtendedLifetime(other) {
            if let pages {
                let p = try pages.map { try cInt($0, "page") }
                try check(p.withUnsafeBufferPointer {
                    lp_document_insert_pages(h, at, src, $0.baseAddress, Int32($0.count))
                })
            } else {
                try check(lp_document_insert_pages(h, at, src, nil, 0))
            }
        }
    }

    /// Every page of `other` copied after the last page, as `insertPages(from:at:)`.
    public func append(_ other: Document) throws {
        try insertPages(from: other, at: pageCountNow())
    }

    /// Margins beyond page `index`, to write beside it, in points as the page is shown (after its rotation),
    /// measured from its original size. The page grows; its content stays; the trim box stays the original page.
    /// `.zero` gives the page its original size back. Throws `.readOnly` on a signed document: save a copy and
    /// open it. One undo step; lay the pages out again.
    public func setPageMargins(_ index: Int, _ margins: PageMargins) throws {
        let h = try handle.get()
        let m = [margins.left, margins.top, margins.right, margins.bottom]
        let page = try cInt(index, "page")
        try check(m.withUnsafeBufferPointer { lp_document_set_page_margins(h, page, $0.baseAddress) })
    }

    /// The margins set on page `index`; `.zero` when none.
    public func pageMargins(_ index: Int) throws -> PageMargins {
        let h = try handle.get()
        var m = [0.0, 0.0, 0.0, 0.0]
        let page = try cInt(index, "page")
        try check(m.withUnsafeMutableBufferPointer { lp_document_page_margins(h, page, $0.baseAddress) })
        return PageMargins(left: m[0], top: m[1], right: m[2], bottom: m[3])
    }

    private func pageCountNow() throws -> Int {
        try completePages()
        return try info().pageCount
    }
}

/// What a new page shows.
public enum PageTemplate: Int32, Sendable {
    case blank = 0
    /// Lines across, from two rules below the top.
    case lined = 1
    /// A square grid, centred.
    case grid = 2
    /// Dots on a square grid, centred.
    case dotted = 3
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

extension Quad {
    var c: lp_quad { lp_quad(x0: x0, y0: y0, x1: x1, y1: y1, x2: x2, y2: y2, x3: x3, y3: y3) }
}

/// Margins beyond a page, in points, as the page is shown.
public struct PageMargins: Sendable, Equatable {
    public var left, top, right, bottom: Double
    public static let zero = PageMargins(left: 0, top: 0, right: 0, bottom: 0)
    public init(left: Double = 0, top: Double = 0, right: Double = 0, bottom: Double = 0) {
        self.left = left; self.top = top; self.right = right; self.bottom = bottom
    }
}

/// The icon of a file attachment annotation.
public enum FileAttachmentIcon: Int32, Sendable {
    case pushPin = 0
    case paperclip = 1
    case graph = 2
    case tag = 3
}

extension Document {
    /// Attaches `data` as the file `fileName` in an annotation of page `page`, shown as `icon` (20 x 20 page units)
    /// with its top-left corner at (`x`, `y`); returns its id. `Annotations.fileContents(at:)` reads the file back.
    @discardableResult
    public func addFileAttachment(page: Int, x: Double, y: Double, data: Data, fileName: String, mimeType: String? = nil,
                                  description: String? = nil, icon: FileAttachmentIcon = .pushPin,
                                  color: RGBColor? = nil, contents: String? = nil,
                                  author: String? = nil) throws -> String {
        let d = try handle.get()
        let p = try cInt(page, "page")
        var f = lp_file_annot()
        lp_file_annot_init(&f)
        f.x = x
        f.y = y
        f.icon = icon.rawValue
        if let color { f.color = (color.red, color.green, color.blue) }
        f.data_size = data.count
        var id = [CChar](repeating: 0, count: Int(LP_ANNOT_ID_MAX))
        try data.withUnsafeBytes { raw in
            f.data = raw.baseAddress
            try fileName.withCString { n in
                try withOptionalCString(mimeType) { mt in
                    try withOptionalCString(description) { de in
                        try withOptionalCString(contents) { c in
                            try withOptionalCString(author) { a in
                                f.file_name = n
                                f.mime_type = mt
                                f.description = de
                                f.contents = c
                                f.author = a
                                try check(lp_document_add_file_annot(d, p, &f, &id, id.count))
                            }
                        }
                    }
                }
            }
        }
        return id.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
    }
}

/// What an outline item shows and where it goes, for `Document.addOutlineItem` and `setOutlineItem`.
public struct OutlineItemEdit: Sendable, Equatable {
    /// Required when adding; nil leaves it unchanged when setting.
    public var title: String?
    /// The 0-based page it goes to; nil: none when adding, unchanged when setting.
    public var page: Int?
    /// The page height shown at the top of the window, page units; nil: the whole page fits.
    public var top: Double?
    /// Its children shown by default.
    public var open: Bool
    public var bold: Bool
    public var italic: Bool
    /// nil: black.
    public var color: RGBColor?

    public init(title: String? = nil, page: Int? = nil, top: Double? = nil, open: Bool = false, bold: Bool = false,
                italic: Bool = false, color: RGBColor? = nil) {
        self.title = title; self.page = page; self.top = top; self.open = open
        self.bold = bold; self.italic = italic; self.color = color
    }

    func withC<R>(_ body: (UnsafePointer<lp_outline_edit>) throws -> R) throws -> R {
        var e = lp_outline_edit()
        lp_outline_edit_init(&e)
        e.page = try page.map { try cInt($0, "page") } ?? -1
        if let top { e.top = top; e.has_top = 1 }
        e.open = open ? 1 : 0
        e.bold = bold ? 1 : 0
        e.italic = italic ? 1 : 0
        if let color { e.color = (color.red, color.green, color.blue) }
        return try withOptionalCString(title) { t in
            e.title = t
            return try body(&e)
        }
    }
}

extension Document {
    /// Adds an outline item under the item `parent` (nil: the top level) before its child `before` (nil: last);
    /// returns its index in `outline()`. Items are addressed by their index in `outline()` as it is before each
    /// edit. One undo step.
    @discardableResult
    public func addOutlineItem(parent: Int? = nil, before: Int? = nil, _ item: OutlineItemEdit) throws -> Int {
        let d = try handle.get()
        let p = try cInt(parent ?? -1, "parent"), b = try cInt(before ?? -1, "before")
        var index: Int32 = -1
        try item.withC { e in try check(lp_document_add_outline_item(d, p, b, e, &index)) }
        return Int(index)
    }

    /// Sets the title (when not nil), style, open state and, when `page` is not nil, where the item `index` goes.
    public func setOutlineItem(_ index: Int, _ item: OutlineItemEdit) throws {
        let d = try handle.get()
        let i = try cInt(index, "index")
        try item.withC { e in try check(lp_document_set_outline_item(d, i, e)) }
    }

    /// Moves the outline item `index`, with its children, under `parent` (nil: the top level) before its child
    /// `before` (nil: last). Throws `.argument` when `parent` is the item or one of its descendants.
    public func moveOutlineItem(_ index: Int, parent: Int? = nil, before: Int? = nil) throws {
        try check(lp_document_move_outline_item(try handle.get(), try cInt(index, "index"),
                                                try cInt(parent ?? -1, "parent"), try cInt(before ?? -1, "before")))
    }

    /// Deletes the outline item `index` with its children.
    public func deleteOutlineItem(_ index: Int) throws {
        try check(lp_document_delete_outline_item(try handle.get(), try cInt(index, "index")))
    }
}

/// What `Document.importXFDF` did.
public struct XFDFImportReport: Sendable, Equatable {
    public var annotationsAdded: Int
    /// Annotations of the same name on the same page, replaced.
    public var annotationsReplaced: Int
    /// Of a kind not imported, on a page the document does not have, or not drawable.
    public var annotationsSkipped: Int
    public var fieldsSet: Int
    /// Not in the form, or a value the field does not take.
    public var fieldsSkipped: Int
    /// Whether the XFDF names this document (by its file identifier); nil when unknown.
    public var sameDocument: Bool?
}

extension Document {
    /// The document's comments and markup and, with `fields`, its form values, as XFDF (UTF-8). Appearances are not
    /// written: an image stamp comes back as a stamp of its name. `fileName` is written as the PDF the data belongs to.
    public func exportXFDF(annotations: Bool = true, fields: Bool = true, fileName: String? = nil) throws -> Data {
        let what = (annotations ? UInt32(LP_XFDF_ANNOTS) : 0) | (fields ? UInt32(LP_XFDF_FIELDS) : 0)
        let d = try handle.get()
        var x: OpaquePointer?
        try withOptionalCString(fileName) { f in try check(lp_document_export_xfdf(d, what, f, &x)) }
        defer { lp_xfdf_close(x) }
        var n = 0
        guard let p = lp_xfdf_data(x, &n) else { return Data() }
        return Data(bytes: p, count: n)
    }

    /// Reads XFDF: its annotations are added to their pages (replacing those of the same name on the page) and drawn,
    /// and the form fields it names are set. One undo step. What cannot be imported is counted in the report.
    /// Throws `.format` when the data is not well-formed XFDF.
    @discardableResult
    public func importXFDF(_ data: Data, annotations: Bool = true, fields: Bool = true) throws -> XFDFImportReport {
        let what = (annotations ? UInt32(LP_XFDF_ANNOTS) : 0) | (fields ? UInt32(LP_XFDF_FIELDS) : 0)
        let d = try handle.get()
        var r = lp_xfdf_report()
        lp_xfdf_report_init(&r)
        try data.withUnsafeBytes { b in try check(lp_document_import_xfdf(d, b.baseAddress, b.count, what, &r)) }
        return XFDFImportReport(annotationsAdded: Int(r.annots_added), annotationsReplaced: Int(r.annots_replaced),
                                annotationsSkipped: Int(r.annots_skipped), fieldsSet: Int(r.fields_set),
                                fieldsSkipped: Int(r.fields_skipped),
                                sameDocument: r.same_document < 0 ? nil : r.same_document == 1)
    }
}

/// Runs `body` with C copies of `strings`, valid during the call.
func withCStrings<R>(_ strings: [String], _ body: (UnsafeBufferPointer<UnsafePointer<CChar>?>) throws -> R) throws -> R {
    let copies = strings.map { strdup($0) }
    defer { copies.forEach { free($0) } }
    guard !copies.contains(where: { $0 == nil }) else { throw LeyendaError(status: .memory, message: "out of memory") }
    let list = copies.map { UnsafePointer($0) }
    return try list.withUnsafeBufferPointer { try body($0) }
}
