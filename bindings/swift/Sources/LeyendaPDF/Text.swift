// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The text of a page.
import CLeyendaPDF
import Foundation

/// The text of a page in reading order, from `Page.text()`: lines joined by "\n", blocks separated by an
/// empty line. Character indices run over 0 ..< `count` (code points, including synthetic spaces and line
/// breaks). The text lives on after its page is closed and keeps the document alive until it is closed by
/// `close()` or deinitialised. Use a text from one thread at a time.
public final class Text {
    let handle: Handle

    init(_ pointer: OpaquePointer) {
        handle = Handle(pointer, kind: "text") { lp_text_close($0) }
    }

    /// Releases the text now rather than when it is deinitialised. Further calls on it throw.
    public func close() { handle.close() }

    /// The number of characters.
    public var count: Int {
        get throws { Int(lp_text_count(try handle.get())) }
    }

    /// The characters in `range`, as they appear on the page. Empty for a range outside the text.
    public func string(_ range: Range<Int>) throws -> String {
        let t = try handle.get()
        let (i, n) = try bounds(range)
        return readString { lp_text_utf8(t, i, n, $0, $1) }
    }

    /// The whole text.
    public func string() throws -> String {
        let t = try handle.get()
        return readString { lp_text_utf8(t, 0, lp_text_count(t), $0, $1) }
    }

    /// The characters in `range` (nil: all) as plain text: lines joined with spaces, and words broken at a
    /// line end joined.
    public func plain(_ range: Range<Int>? = nil) throws -> String {
        let t = try handle.get()
        let (i, n) = try range.map(bounds) ?? (0, lp_text_count(t))
        return readString { lp_text_plain(t, i, n, $0, $1) }
    }

    /// The page as Markdown: headings, lists, bold and italic.
    public func markdown(_ options: MarkdownOptions = []) throws -> String {
        let t = try handle.get()
        return readString { lp_text_markdown(t, options.rawValue, $0, $1) }
    }

    /// The page as JSON: `{"page", "width", "height", "rotate", "body_font_size", "blocks": [{"kind",
    /// "level", "first", "count", "bbox", "font_size", "bold", "italic", "rtl", "text"}]}`.
    public func json() throws -> String {
        let t = try handle.get()
        return readString { lp_text_json(t, $0, $1) }
    }

    /// The text around the characters in `range` on one line: about `context` characters on each side, cut
    /// at words and marked "…" where cut.
    public func snippet(_ range: Range<Int>, context: Int = 30) throws -> Snippet {
        let t = try handle.get()
        let (i, n) = try bounds(range)
        let c = try cInt(context, "context")
        var offset: Int32 = 0, length: Int32 = 0
        let s = readString { lp_text_snippet(t, i, n, c, $0, $1, &offset, &length) }
        return Snippet(text: s, matchOffset: Int(offset), matchLength: Int(length))
    }

    /// The first match of `query` at or after character `start`, as a range of character indices; nil when
    /// there is none. Spaces match any run of white space, and a hyphen that breaks a word across lines is
    /// skipped.
    public func find(_ query: String, options: SearchOptions = SearchOptions(), from start: Int = 0) throws -> Range<Int>? {
        let t = try handle.get()
        let s = try cInt(start, "start")
        var o = options.c
        var index: Int32 = 0, count: Int32 = 0
        guard lp_text_find(t, query, &o, s, &index, &count) != 0 else { return nil }
        return Int(index)..<Int(index + count)
    }

    /// Every match of `query`, in order.
    public func findAll(_ query: String, options: SearchOptions = SearchOptions()) throws -> [Range<Int>] {
        var out: [Range<Int>] = []
        var start = 0
        while let r = try find(query, options: options, from: start) {
            out.append(r)
            start = max(r.upperBound, r.lowerBound + 1)
        }
        return out
    }

    // MARK: - Characters, blocks and fonts

    /// Character `index`.
    public func character(_ index: Int) throws -> TextChar {
        let t = try handle.get()
        var c = lp_text_char()
        lp_text_char_init(&c)
        try check(lp_text_get_char(t, try cInt(index, "index"), &c))
        return TextChar(c)
    }

    /// The characters in `range` (nil: all).
    public func characters(_ range: Range<Int>? = nil) throws -> [TextChar] {
        let t = try handle.get()
        let r = range ?? 0..<Int(lp_text_count(t))
        _ = try bounds(r)
        var out: [TextChar] = []
        out.reserveCapacity(r.count)
        var c = lp_text_char()
        for i in r {
            lp_text_char_init(&c)
            try check(lp_text_get_char(t, Int32(i), &c))
            out.append(TextChar(c))
        }
        return out
    }

    /// The blocks of the page text in reading order.
    public func blocks() throws -> [TextBlock] {
        let t = try handle.get()
        let n = lp_text_block_count(t)
        var out: [TextBlock] = []
        out.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var b = lp_text_block()
            lp_text_block_init(&b)
            try check(lp_text_get_block(t, i, &b))
            out.append(TextBlock(
                kind: BlockKind(rawValue: Int(b.kind.rawValue)) ?? .paragraph, level: Int(b.level),
                characters: Int(b.first)..<Int(b.first + b.count),
                rect: PageRect(x0: b.x0, y0: b.y0, x1: b.x1, y1: b.y1), fontSize: b.font_size,
                bold: flag(b.bold), italic: flag(b.italic), table: optionalIndex(b.table), row: optionalIndex(b.row),
                column: optionalIndex(b.col), element: optionalIndex(b.element), rightToLeft: flag(b.rtl)))
        }
        return out
    }

    /// Font `index` of `TextChar.font`; nil when out of range.
    public func font(_ index: Int) throws -> TextFont? {
        let t = try handle.get()
        guard let i = Int32(exactly: index) else { return nil }
        var style: UInt32 = 0
        guard let name = lp_text_font(t, i, &style) else { return nil }
        return TextFont(name: String(cString: name), style: FontStyle(rawValue: style))
    }

    // MARK: - Hit testing and selection

    /// The character at the page point (x, y), else the nearest within `tolerance` page units; nil when none.
    public func hit(x: Double, y: Double, tolerance: Double = 0) throws -> Int? {
        optionalIndex(lp_text_hit(try handle.get(), x, y, tolerance))
    }

    /// The word around character `index`; nil when the character is not in a word.
    public func word(at index: Int) throws -> Range<Int>? {
        let t = try handle.get()
        var first: Int32 = 0
        let n = lp_text_word(t, try cInt(index, "index"), &first)
        guard n > 0 else { return nil }
        return Int(first)..<Int(first + n)
    }

    /// A hand-drawn underline, strike-through or highlight stroke (`points`: x, y pairs in page units), shaky or
    /// crooked, matched to the line of text it targets and clipped to whole words (or characters); nil when it is not
    /// drawn along one line, or two lines could claim it about equally (keep the ink).
    public func snapInk(_ points: [Float], options: InkSnapOptions = InkSnapOptions()) throws -> InkSnap? {
        let t = try handle.get()
        return try snapStroke(points, options) { lp_snap_ink_text(t, $0, $1, $2, $3) }
    }

    /// The characters whose centres lie inside `polygon` (x, y pairs in page units, closed), as runs.
    public func lasso(_ polygon: [Double]) throws -> [Range<Int>] {
        let t = try handle.get()
        guard polygon.count % 2 == 0 else { throw argumentError("polygon needs x, y pairs") }
        let points = try cInt(polygon.count / 2, "points")
        var runs = [Int32](repeating: 0, count: 32)
        while true {
            let n = lp_text_lasso(t, polygon, points, &runs, Int32(runs.count / 2))
            if 2 * Int(n) <= runs.count {
                return (0..<Int(max(n, 0))).map { Int(runs[2 * $0])..<Int(runs[2 * $0] + runs[2 * $0 + 1]) }
            }
            runs = [Int32](repeating: 0, count: 2 * Int(n))
        }
    }

    /// Quadrilaterals covering the characters in `range`: one per line, or one per piece of a line where
    /// right-to-left and left-to-right text mix.
    public func selection(_ range: Range<Int>) throws -> [Quad] {
        let t = try handle.get()
        let (i, n) = try bounds(range)
        return readQuads { lp_text_selection(t, i, n, $0, $1) }
    }

    /// The next run of characters with marked-content id `mcid` at or after character `start`; nil when
    /// there is none. See `StructItem.content`.
    public func markedContent(_ mcid: Int, from start: Int = 0) throws -> Range<Int>? {
        let t = try handle.get()
        var first: Int32 = 0, count: Int32 = 0
        guard lp_text_find_mcid(t, try cInt(mcid, "mcid"), try cInt(start, "start"), &first, &count) != 0 else {
            return nil
        }
        return Int(first)..<Int(first + count)
    }

    private func bounds(_ range: Range<Int>) throws -> (Int32, Int32) {
        (try cInt(range.lowerBound, "range"), try cInt(range.count, "range"))
    }
}

extension TextChar {
    init(_ c: lp_text_char) {
        self.init(codePoint: c.code_point, quad: Quad(c.quad), fontSize: c.font_size, line: Int(c.line),
                  block: optionalIndex(c.block), flags: CharFlags(rawValue: c.flags), font: Int(c.font),
                  mcid: optionalIndex(c.mcid))
    }
}
