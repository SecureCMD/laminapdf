// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Values returned by documents, pages and text.
import CLaminaPDF
import Foundation

/// Facts about an open document.
public struct DocumentInfo: Sendable, Equatable {
    /// As the file declares it until `pagesComplete`; then the pages actually found.
    public var pageCount: Int
    /// The whole page tree has been read (see `Document.completePages()`).
    public var pagesComplete: Bool
    public var encrypted: Bool
    /// The cross-reference was rebuilt from a damaged file.
    public var repaired: Bool
    /// The /P permission bits of an encrypted file; -1 (all) when not encrypted.
    public var permissions: Int32
    /// For example 1.7 or 2.0; nil when the file does not say.
    public var pdfVersion: Double?
}

/// The geometry of a page: its crop box (or media box) in page units of 1/72 inch, and its rotation.
public struct PageBox: Sendable, Equatable {
    public var x0: Double, y0: Double, x1: Double, y1: Double
    /// 0, 90, 180 or 270, clockwise.
    public var rotate: Int

    public var width: Double { abs(x1 - x0) }
    public var height: Double { abs(y1 - y0) }

    public init(x0: Double, y0: Double, x1: Double, y1: Double, rotate: Int = 0) {
        self.x0 = x0; self.y0 = y0; self.x1 = x1; self.y1 = y1
        self.rotate = rotate
    }

    init(_ b: lp_page_box) {
        x0 = b.x0; y0 = b.y0; x1 = b.x1; y1 = b.y1
        rotate = Int(b.rotate)
    }

    var c: lp_page_box {
        var b = lp_page_box()
        lp_page_box_init(&b)
        b.x0 = x0; b.y0 = y0; b.x1 = x1; b.y1 = y1
        b.rotate = Int32(rotate)
        return b
    }
}

/// An entry of the document outline (bookmarks). Items come in pre-order.
public struct OutlineItem: Sendable, Equatable {
    public var title: String
    /// 0 at the top level.
    public var depth: Int
    /// Index of the parent item in the outline array; nil at the top level.
    public var parent: Int?
    /// The 0-based page it goes to; nil when it does not go to a page of this document.
    public var page: Int?
    /// The URI it opens; nil when it is not a link to a URI.
    public var uri: String?
}

/// How text is matched by search and find.
public struct SearchOptions: Sendable, Equatable {
    public var matchCase: Bool
    /// When false, "e" also finds "é".
    public var matchDiacritics: Bool
    public var wholeWord: Bool

    public init(matchCase: Bool = false, matchDiacritics: Bool = false, wholeWord: Bool = false) {
        self.matchCase = matchCase
        self.matchDiacritics = matchDiacritics
        self.wholeWord = wholeWord
    }

    var c: lp_search_options {
        var o = lp_search_options()
        lp_search_options_init(&o)
        o.match_case = matchCase ? 1 : 0
        o.match_diacritics = matchDiacritics ? 1 : 0
        o.whole_word = wholeWord ? 1 : 0
        return o
    }
}

/// A match found by `Document.search`.
public struct SearchHit: Sendable, Equatable {
    /// 0-based page.
    public var page: Int
    /// The matched characters, as indices of `Page.text()` for that page.
    public var matchIndex: Int
    public var matchCount: Int
    /// The text around the match on its line, marked "…" where cut.
    public var snippet: String
    /// The match within `snippet`, in UTF-8 bytes.
    public var matchOffset: Int
    public var matchLength: Int

    /// The match within `snippet`; nil if the byte range does not fall on character boundaries.
    public var snippetMatch: Range<String.Index>? {
        let u = snippet.utf8
        guard matchOffset >= 0, matchLength >= 0, matchOffset + matchLength <= u.count,
              let lo = u.index(u.startIndex, offsetBy: matchOffset).samePosition(in: snippet),
              let hi = u.index(u.startIndex, offsetBy: matchOffset + matchLength).samePosition(in: snippet)
        else { return nil }
        return lo..<hi
    }
}

/// The kind of a block of page text.
public enum BlockKind: Int, Sendable {
    case paragraph = 0
    case heading
    case listItem
    /// "Figure 3 …", "Table 2 …".
    case caption
    /// A running header at the top of the page.
    case header
    /// A running footer or page number.
    case footer
    /// A cell's text; a cell may have several blocks.
    case tableCell
}

/// How `Document.chunks` cuts the text.
public enum ChunkMode: Int, Sendable {
    /// One chunk per block; a table is one.
    case blocks = 0
    /// One chunk per section: from a heading to the next, across pages.
    case sections = 1
}

public struct ChunkOptions: Sendable, Equatable {
    public var mode: ChunkMode
    /// 0: no limit. Sections are cut between blocks, longer blocks between words.
    public var maxChars: Int
    /// The text as Markdown.
    public var markdown: Bool
    /// Include running headers and footers.
    public var headersFooters: Bool

    public init(mode: ChunkMode = .blocks, maxChars: Int = 0, markdown: Bool = false, headersFooters: Bool = false) {
        self.mode = mode
        self.maxChars = maxChars
        self.markdown = markdown
        self.headersFooters = headersFooters
    }
}

/// A piece of document text for indexing.
public struct Chunk: Sendable, Equatable {
    public var text: String
    /// The headings it is under, outermost first, joined with " > ".
    public var headings: String
    /// The block kind in `.blocks` mode; nil for sections.
    public var kind: BlockKind?
    /// The heading level of a heading block or of the section's heading; 0 for none.
    public var level: Int
    /// Where it starts: 0-based page and character index of `Page.text()`.
    public var firstPage: Int
    public var firstChar: Int
    /// Where it ends: one past its last character on `lastPage`.
    public var lastPage: Int
    public var endChar: Int
    /// A later piece of a section or block cut at `maxChars`.
    public var continued: Bool
}

/// The result of a tool call for an AI agent.
public struct ToolResult: Sendable, Equatable {
    /// The text for the model: JSON, Markdown or a message.
    public var text: String
    /// The text tells the model what was wrong with its call (page out of range, missing argument, …).
    public var isError: Bool
    /// An image that goes with the text, or nil.
    public var image: Data?
    /// The image's type, e.g. "image/png"; nil without an image.
    public var mime: String?
}

/// A rendered image: `height` rows of `width` pixels, 4 bytes per pixel in the order R, G, B, A, with
/// premultiplied alpha. Rows are `bytesPerRow` bytes apart.
public struct Bitmap: Sendable, Equatable {
    public var width: Int
    public var height: Int
    public var bytesPerRow: Int { width * 4 }
    public var pixels: Data

    /// The pixel at (x, y) from the top left, as (r, g, b, a).
    public func pixel(x: Int, y: Int) -> (r: UInt8, g: UInt8, b: UInt8, a: UInt8) {
        precondition(x >= 0 && x < width && y >= 0 && y < height, "pixel out of range")
        let i = pixels.startIndex + y * bytesPerRow + x * 4
        return (pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3])
    }
}

/// Options for `Text.markdown`.
public struct MarkdownOptions: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Include running headers and footers.
    public static let headersFooters = MarkdownOptions(rawValue: UInt32(LP_MARKDOWN_HEADERS_FOOTERS))
}

/// Text around a range of characters, from `Text.snippet`.
public struct Snippet: Sendable, Equatable {
    public var text: String
    /// The range within `text`, in UTF-8 bytes.
    public var matchOffset: Int
    public var matchLength: Int
}
