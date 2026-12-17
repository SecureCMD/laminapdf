// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The text of a page.
import CLaminaPDF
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
    /// "level", "first", "count", "bbox", "font_size", "bold", "italic", "text"}]}`.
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

    private func bounds(_ range: Range<Int>) throws -> (Int32, Int32) {
        (try cInt(range.lowerBound, "range"), try cInt(range.count, "range"))
    }
}
