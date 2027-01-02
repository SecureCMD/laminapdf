// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Values returned by documents, pages and text.
import CLeyendaPDF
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

/// Whether the file a document was opened from changed since it was opened (`Document.fileState()`).
public enum FileState: Int, Sendable {
    case unchanged = 0
    /// Its size or modification time differs, or another file now has its path.
    case changed = 1
    /// Nothing has its path any more.
    case missing = 2
    /// Opened from memory or a read function, or the file cannot be examined.
    case unknown = 3
}

/// How the file asks its pages to be laid out at first.
public enum PageLayout: Int, Sendable {
    /// One page at a time.
    case singlePage = 1
    /// Pages in one continuous column.
    case oneColumn = 2
    /// Continuous, two pages side by side, odd pages on the left.
    case twoColumnLeft = 3
    /// Continuous, two pages side by side, odd pages on the right.
    case twoColumnRight = 4
    /// Two pages at a time, odd pages on the left.
    case twoPageLeft = 5
    /// Two pages at a time, odd pages on the right.
    case twoPageRight = 6
}

/// Which panel the file asks to be open at first.
public enum PageMode: Int, Sendable {
    /// No panel open.
    case none = 1
    /// The outline (bookmarks) panel.
    case outlines = 2
    /// The page thumbnails.
    case thumbnails = 3
    /// Full screen.
    case fullScreen = 4
    /// The layers panel.
    case layers = 5
    /// The attachments panel.
    case attachments = 6
}

/// How the file asks to be shown at first (`Document.viewerPreferences()`). Everything is nil or false when
/// the file says nothing.
public struct ViewerPreferences: Sendable, Equatable {
    /// Pages are read right to left: spreads and page order.
    public var rightToLeft: Bool
    /// nil when the file does not say.
    public var pageLayout: PageLayout?
    /// nil when the file does not say.
    public var pageMode: PageMode?
    /// Show the document's title rather than the file name.
    public var displayTitle: Bool
    /// Size the window to the first page.
    public var fitWindow: Bool
    public var hideToolbar: Bool
    public var hideMenubar: Bool
    public var hideWindowUI: Bool

    public init(rightToLeft: Bool = false, pageLayout: PageLayout? = nil, pageMode: PageMode? = nil,
                displayTitle: Bool = false, fitWindow: Bool = false, hideToolbar: Bool = false,
                hideMenubar: Bool = false, hideWindowUI: Bool = false) {
        self.rightToLeft = rightToLeft
        self.pageLayout = pageLayout
        self.pageMode = pageMode
        self.displayTitle = displayTitle
        self.fitWindow = fitWindow
        self.hideToolbar = hideToolbar
        self.hideMenubar = hideMenubar
        self.hideWindowUI = hideWindowUI
    }

    init(_ p: lp_viewer_prefs) {
        self.init(rightToLeft: flag(p.right_to_left), pageLayout: PageLayout(rawValue: Int(p.page_layout)),
                  pageMode: PageMode(rawValue: Int(p.page_mode)), displayTitle: flag(p.display_title),
                  fitWindow: flag(p.fit_window), hideToolbar: flag(p.hide_toolbar), hideMenubar: flag(p.hide_menubar),
                  hideWindowUI: flag(p.hide_window_ui))
    }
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
    /// What the item does; nil when it has no action.
    public var action: Action?
    /// Its children, which follow it directly.
    public var childCount: Int
    /// Shown expanded by default.
    public var open: Bool
    public var bold: Bool
    public var italic: Bool
    public var color: RGBColor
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

/// Looks for `RenderLook.look`.
public struct Look: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Lightness inverted, hue kept: dark page, light text.
    public static let night = Look(rawValue: UInt32(LP_LOOK_NIGHT))
    /// A colour e-paper panel: stronger colours, colour at half resolution, levels per channel.
    public static let colorPanel = Look(rawValue: UInt32(LP_LOOK_COLOR_PANEL))
    /// Scanned pages as clean black and white: paper evened out, text lines drawn level (the page turned by up to
    /// 8 degrees about its centre: `Page.scanSkew`), specks removed; other pages unchanged.
    public static let cleanScan = Look(rawValue: UInt32(LP_LOOK_CLEAN_SCAN))
}

/// How colours between levels of `RenderLook.levels` are drawn.
public enum Dither: Int, Sendable {
    /// A fixed pattern: the same pixels in every tile.
    case ordered = 0
    /// Error diffusion: smoother, for whole pages.
    case diffusion = 1
}

/// Which images night mode and the paper tint act on.
public enum NightImages: Int, Sendable {
    /// Scanned pages inverted whole, other images kept.
    case auto = 0
    /// Every image inverted with the page.
    case invert = 1
    /// No image inverted, scanned pages included.
    case keep = 2
}

/// How lines thinner than a pixel are drawn.
public enum ThinLineMode: Int, Sendable {
    /// 1 pixel wide and opaque, as mainstream viewers draw them.
    case opaque = 0
    /// 1 pixel wide with an opacity in proportion to their width: their own ink.
    case coverage = 1
    /// 1 pixel wide and opaque, but where many of them pack a region (hatching drawn line by line) they fade
    /// towards their own ink instead of merging into a solid area.
    case balanced = 2
}

/// Precision or speed in drawing text.
public enum Glyphs: Int, Sendable {
    /// Every glyph drawn at its exact position.
    case exact = 0
    /// Glyph positions rounded to a quarter pixel (up to 1/8 px off), so that a glyph drawn once is reused
    /// wherever it appears again, by this and later renders of the context: faster on text-heavy pages.
    case fast = 1
}

/// When overprint is simulated: inks set to overprint mixed with those below them, as on press. Pages that set
/// no overprint look the same either way.
public enum Overprint: Int, Sendable {
    /// In PDF/X documents.
    case auto = 0
    /// In every document.
    case on = 1
    /// Never.
    case off = 2
}

/// How a page looks when rendered. Images keep their colours under `look` and `paper`, except on a page mostly
/// covered by images (a scan) or as `nightImages` says; `contrast` and `levels` act on the finished pixels, images included. Invalid values
/// make rendering throw `.argument`.
public struct RenderLook: Sendable, Equatable {
    public var look: Look
    /// 0xRRGGBB the page's white becomes, every other colour scaled with it; also applied to the background.
    /// 0xFFFFFF: none.
    public var paper: UInt32
    /// 0-100: text drawn darker (0: as the file says).
    public var textDarken: Int
    /// 0-100: contrast raised.
    public var contrast: Int
    /// 0: full colour; 2-256: levels of grey (with `.colorPanel`: per channel, 0 meaning 16).
    public var levels: Int
    public var dither: Dither
    /// Where the bitmap's top-left pixel lies in the whole page image at this scale, so that ordered dither
    /// and the colour panel's layer line up across tiles.
    public var ditherX: Int
    public var ditherY: Int
    public var nightImages: NightImages
    /// 0-100: on a scanned page shown inverted, dark strokes widened by up to one pixel first, so that light text
    /// on the dark page keeps its weight.
    public var scanBold: Int
    public var overprint: Overprint
    public var glyphs: Glyphs

    public init(look: Look = [], paper: UInt32 = 0xFF_FFFF, textDarken: Int = 0, contrast: Int = 0, levels: Int = 0,
                dither: Dither = .ordered, ditherX: Int = 0, ditherY: Int = 0, nightImages: NightImages = .auto,
                scanBold: Int = 50, overprint: Overprint = .auto, glyphs: Glyphs = .exact) {
        self.look = look
        self.paper = paper
        self.textDarken = textDarken
        self.contrast = contrast
        self.levels = levels
        self.dither = dither
        self.ditherX = ditherX
        self.ditherY = ditherY
        self.nightImages = nightImages
        self.scanBold = scanBold
        self.overprint = overprint
        self.glyphs = glyphs
    }

    func apply(to p: inout lp_render_params) throws {
        p.look = look.rawValue
        p.paper = paper
        p.text_darken = try cInt(textDarken, "textDarken")
        p.contrast = try cInt(contrast, "contrast")
        p.levels = try cInt(levels, "levels")
        p.dither = Int32(dither.rawValue)
        p.dither_x = try cInt(ditherX, "ditherX")
        p.dither_y = try cInt(ditherY, "ditherY")
        p.night_images = Int32(nightImages.rawValue)
        p.scan_bold = try cInt(scanBold, "scanBold")
        p.overprint = Int32(overprint.rawValue)
        p.glyphs = Int32(glyphs.rawValue)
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

// MARK: - Geometry

/// A rectangle in page units of 1/72 inch.
public struct PageRect: Sendable, Equatable {
    public var x0: Double, y0: Double, x1: Double, y1: Double

    public init(x0: Double, y0: Double, x1: Double, y1: Double) {
        self.x0 = x0; self.y0 = y0; self.x1 = x1; self.y1 = y1
    }

    public var width: Double { abs(x1 - x0) }
    public var height: Double { abs(y1 - y0) }

    /// The point lies inside the rectangle or on its edge.
    public func contains(x: Double, y: Double) -> Bool {
        x >= min(x0, x1) && x <= max(x0, x1) && y >= min(y0, y1) && y <= max(y0, y1)
    }
}

/// A quadrilateral in page units: the bottom-left, bottom-right, top-right and top-left corners of text or of
/// a marked area, turned with the text.
public struct Quad: Sendable, Equatable {
    public var x0: Double, y0: Double, x1: Double, y1: Double, x2: Double, y2: Double, x3: Double, y3: Double

    public init(x0: Double, y0: Double, x1: Double, y1: Double, x2: Double, y2: Double, x3: Double, y3: Double) {
        self.x0 = x0; self.y0 = y0; self.x1 = x1; self.y1 = y1
        self.x2 = x2; self.y2 = y2; self.x3 = x3; self.y3 = y3
    }

    init(_ q: lp_quad) {
        self.init(x0: q.x0, y0: q.y0, x1: q.x1, y1: q.y1, x2: q.x2, y2: q.y2, x3: q.x3, y3: q.y3)
    }

    /// The smallest rectangle that contains the four corners.
    public var bounds: PageRect {
        PageRect(x0: min(x0, x1, x2, x3), y0: min(y0, y1, y2, y3), x1: max(x0, x1, x2, x3), y1: max(y0, y1, y2, y3))
    }
}

/// An affine transformation: x' = a x + c y + e, y' = b x + d y + f.
public struct Matrix: Sendable, Equatable {
    public var a: Double, b: Double, c: Double, d: Double, e: Double, f: Double

    public init(a: Double, b: Double, c: Double, d: Double, e: Double, f: Double) {
        self.a = a; self.b = b; self.c = c; self.d = d; self.e = e; self.f = f
    }

    init(_ m: (Double, Double, Double, Double, Double, Double)) {
        self.init(a: m.0, b: m.1, c: m.2, d: m.3, e: m.4, f: m.5)
    }
}

/// An RGB colour with components from 0 to 1.
public struct RGBColor: Sendable, Equatable {
    public var red: Float, green: Float, blue: Float

    public init(red: Float, green: Float, blue: Float) {
        self.red = red; self.green = green; self.blue = blue
    }

    init(_ c: (Float, Float, Float)) {
        self.init(red: c.0, green: c.1, blue: c.2)
    }
}

// MARK: - Loading and rendering

/// What a page is loaded for. The intent selects the annotations drawn by their flags and the initial
/// visibility of layers: the default configuration with its automatic states for the intent's event.
public enum Intent: Int, Sendable {
    /// Annotations without the Hidden and NoView flags; automatic states for the View event.
    case view = 0
    /// Annotations with the Print flag and without Hidden; automatic states for the Print event.
    case print = 1
    /// Annotations as for `.print`; automatic states for the Export event.
    case export = 2
}

/// Which annotations a page draws. Popups are never drawn.
public enum AnnotationFilter: Int, Sendable {
    case none = 0
    /// Every annotation the intent selects.
    case all = 1
    /// Only form fields (widget annotations) the intent selects.
    case forms = 2
}

/// Content a limit left out while loading or rendering a page: the page is still drawn without it.
public struct DroppedContent: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let meshSize = DroppedContent(rawValue: UInt32(LP_DROP_MESH_SIZE))
    public static let shadingCount = DroppedContent(rawValue: UInt32(LP_DROP_SHADING_COUNT))
    public static let dashCount = DroppedContent(rawValue: UInt32(LP_DROP_DASH_COUNT))
    public static let formDepth = DroppedContent(rawValue: UInt32(LP_DROP_FORM_DEPTH))
    public static let maskDepth = DroppedContent(rawValue: UInt32(LP_DROP_MASK_DEPTH))
    public static let patternDepth = DroppedContent(rawValue: UInt32(LP_DROP_PATTERN_DEPTH))
    public static let groupDepth = DroppedContent(rawValue: UInt32(LP_DROP_GROUP_DEPTH))
    public static let contentSize = DroppedContent(rawValue: UInt32(LP_DROP_CONTENT_SIZE))
}

/// Content of a page that damage in the file kept from being read completely: the page is drawn without it.
public struct PageProblems: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Unknown operators or malformed tokens in the page's content.
    public static let contentSyntax = PageProblems(rawValue: UInt32(LP_PROBLEM_CONTENT_SYNTAX))
    /// A font, image, form, graphics state, colour space, pattern or shading the content names is missing.
    public static let missingResource = PageProblems(rawValue: UInt32(LP_PROBLEM_MISSING_RESOURCE))
    /// Content stream data damaged or cut short.
    public static let streamData = PageProblems(rawValue: UInt32(LP_PROBLEM_STREAM_DATA))
    /// A content stream of the page is missing.
    public static let missingContent = PageProblems(rawValue: UInt32(LP_PROBLEM_MISSING_CONTENT))
    /// An image that cannot be decoded.
    public static let image = PageProblems(rawValue: UInt32(LP_PROBLEM_IMAGE))
    /// An embedded font that cannot be read: a substitute font is used.
    public static let font = PageProblems(rawValue: UInt32(LP_PROBLEM_FONT))
}

/// An image a page draws.
public struct PageImage: Sendable, Equatable {
    /// The bounding box on the page.
    public var rect: PageRect
    /// The image's unit square to page units.
    public var matrix: Matrix
    /// Samples across and down.
    public var width: Int
    public var height: Int
    /// A mask painted with a colour.
    public var stencil: Bool
    /// The marked-content id in the page's content (see `StructItem.content`); nil when none.
    public var mcid: Int?
}

// MARK: - Repair report

/// Damage found in a file and worked around.
public enum RepairCode: Int, Sendable {
    /// The cross-reference was rebuilt by scanning the file.
    case xrefRebuilt = 1
    /// A cross-reference section, or the startxref pointer to it, is unreadable.
    case xrefDamaged = 2
    /// A cross-reference entry does not point to its object.
    case xrefOffset = 3
    /// The end of the file is missing (no startxref or %%EOF).
    case truncated = 4
    /// No trailer: the document catalog was found by scanning.
    case trailerMissing = 5
    /// A reference to an object the file does not contain.
    case objectMissing = 6
    /// An object whose syntax is broken.
    case objectDamaged = 7
    /// A stream's /Length is wrong or missing: its end was found by scanning.
    case streamLength = 8
    /// An object stream that is unreadable or lacks objects it should hold.
    case objectStream = 9
    /// Page tree nodes unreadable or repeated, or a page count that is wrong.
    case pageTree = 10
    /// Compressed stream data damaged or cut short: decoded up to the damage.
    case streamData = 11
    /// An unusable encryption dictionary, ignored.
    case encryption = 12
    /// An object found more than once while scanning: the last one is used.
    case duplicateObject = 13
    /// A page box ignored (not four numbers with an area), or a crop box outside the media box.
    case pageBox = 14
    /// A code this version of the bindings does not know.
    case unknown = -1
}

/// A kind of damage and the number of places where it was found.
public struct Repair: Sendable, Equatable {
    public var code: RepairCode
    public var count: Int
}

// MARK: - Navigation

/// What an action does.
public enum ActionKind: Int, Sendable {
    case none = 0
    /// Go to a page of this document.
    case goTo
    /// Open `uri`.
    case uri
    /// Go to a page (`page`, or the named destination `name`) of another document, `file`.
    case remote
    /// Open `file`.
    case launch
    /// `name`: NextPage, PrevPage, FirstPage, LastPage, …
    case named
    /// A script; not run by the engine.
    case javaScript
    /// `name` is the action type.
    case other
}

/// How a destination shows its page.
public enum Fit: Int, Sendable {
    /// No view given: show the page.
    case none = 0
    /// `left`, `top`, `zoom`.
    case xyz
    /// The whole page.
    case fit
    /// The page width, top at `top`.
    case fitH
    /// The page height, left at `left`.
    case fitV
    /// The rectangle `left`, `bottom`, `right`, `top`.
    case fitR
    /// The bounding box of the page content.
    case fitB
    case fitBH
    case fitBV
}

/// An action of a link, outline item or named destination.
public struct Action: Sendable, Equatable {
    public var kind: ActionKind
    /// The 0-based page; nil when unknown.
    public var page: Int?
    public var fit: Fit
    /// The view in page units; nil where the view leaves it unchanged.
    public var left: Double?
    public var top: Double?
    public var right: Double?
    public var bottom: Double?
    public var zoom: Double?
    public var uri: String?
    public var file: String?
    public var name: String?
    public var newWindow: Bool

    init(_ a: lp_action) {
        kind = ActionKind(rawValue: Int(a.kind.rawValue)) ?? .other
        page = a.page >= 0 ? Int(a.page) : nil
        fit = Fit(rawValue: Int(a.fit.rawValue)) ?? .none
        func v(_ d: Double) -> Double? { d.isNaN ? nil : d }
        left = v(a.left); top = v(a.top); right = v(a.right); bottom = v(a.bottom); zoom = v(a.zoom)
        uri = optionalString(a.uri)
        file = optionalString(a.file)
        name = optionalString(a.name)
        newWindow = flag(a.new_window)
    }
}

/// A link annotation of a page.
public struct Link: Sendable, Equatable {
    /// The active rectangle.
    public var rect: PageRect
    /// Quadrilaterals that refine the active area; empty when the whole rectangle is active.
    public var quads: [Quad]
    /// What the link does; nil when it has no action.
    public var action: Action?
}

// MARK: - Layers

/// A layer (optional content group) in the state of a `Layers` object.
public struct Layer: Sendable, Equatable {
    public var name: String
    public var visible: Bool
    /// The document asks viewers not to let the user change it.
    public var locked: Bool
}

/// A row of the layer panel as the document presents it.
public struct LayerRow: Sendable, Equatable {
    /// The layer index in `Layers`; nil for a label.
    public var layer: Int?
    /// The text of a label; nil for a layer.
    public var label: String?
    public var depth: Int
}

// MARK: - Annotations and attachments

/// Annotation flags of interest to a reader.
public struct AnnotationFlags: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let hidden = AnnotationFlags(rawValue: UInt32(LP_ANNOT_HIDDEN))
    public static let print = AnnotationFlags(rawValue: UInt32(LP_ANNOT_PRINT))
    public static let noView = AnnotationFlags(rawValue: UInt32(LP_ANNOT_NO_VIEW))
    public static let readOnly = AnnotationFlags(rawValue: UInt32(LP_ANNOT_READ_ONLY))
    public static let locked = AnnotationFlags(rawValue: UInt32(LP_ANNOT_LOCKED))
}

/// An annotation of a page. Indices refer to the page's annotation list.
public struct Annotation: Sendable, Equatable {
    /// "Text", "Highlight", "Underline", "StrikeOut", "FreeText", "Ink", "Popup", "FileAttachment", "Link",
    /// "Widget", …
    public var type: String
    public var rect: PageRect
    /// The comment text.
    public var contents: String
    public var author: String
    public var subject: String
    /// Unique name within the page.
    public var name: String
    /// Dates as written: "D:20240131120000+01'00'".
    public var modified: String
    public var created: String
    /// A review state set by a reply: "Accepted", "Rejected", "Completed", …
    public var state: String
    /// "Review" or "Marked".
    public var stateModel: String
    /// The annotation this one replies to.
    public var inReplyTo: Int?
    /// Grouped with `inReplyTo` rather than replying to it.
    public var replyIsGroup: Bool
    /// Its popup annotation.
    public var popup: Int?
    /// For a popup: the annotation it shows.
    public var parent: Int?
    public var flags: AnnotationFlags
    public var color: RGBColor?
    public var opacity: Float
    /// Text markup quadrilaterals.
    public var quads: [Quad]
    /// A file attachment: see `fileName`, `fileSize` and `Annotations.fileContents(at:)`.
    public var hasFile: Bool
    public var fileName: String
    /// As declared; nil when not given.
    public var fileSize: Int?
    /// The layer (optional content) it is in; "" when none.
    public var layer: String = ""
    /// The kind `Document.setMarkup` takes for it (`.tape` for tape, `.replace` for a caret with struck-out text
    /// grouped with it); nil when it is not markup of those kinds.
    public var markupKind: MarkupKind? = nil
    /// The words read in an ink annotation (`Document.setInkText`).
    public var inkWords: [InkWord] = []
    /// A markup made from ink by `Document.snapInk` (`Document.unsnapInk` turns it back).
    public var snapped: Bool = false
}

/// A word read in handwriting, and where it lies.
public struct InkWord: Sendable, Equatable {
    public var text: String
    /// Page units, as `Text` gives quads.
    public var quad: Quad

    public init(text: String, quad: Quad) {
        self.text = text
        self.quad = quad
    }
}

/// A match found by `Annotations.find` in the handwritten notes of a page.
public struct InkMatch: Sendable, Equatable {
    /// The annotation's index in the list.
    public var annotation: Int
    /// The words it covers, as indices of the annotation's `inkWords`.
    public var firstWord: Int
    public var wordCount: Int
    /// Covering those words.
    public var quad: Quad
}

/// A file attached to the document.
public struct Attachment: Sendable, Equatable {
    public var name: String
    public var description: String
    /// For example "application/pdf"; "" when not given.
    public var mime: String
    public var created: String
    public var modified: String
    /// As declared; nil when not given.
    public var fileSize: Int?
}

// MARK: - Fonts

/// The type of a font.
public enum FontType: Int, Sendable {
    /// No subtype, or one not listed here.
    case unknown = 0
    /// Type 1, compact (CFF) Type 1 included.
    case type1
    /// Multiple master.
    case mmType1
    case trueType
    /// Glyphs drawn by content streams.
    case type3
    /// Composite, with a missing or unknown descendant font.
    case type0
    /// Composite, CFF-based.
    case cidType0
    /// Composite, TrueType-based.
    case cidType2
    /// Embedded as an OpenType program, simple or composite.
    case openType
}

/// A font the document refers to.
public struct DocumentFont: Sendable, Equatable {
    /// The base font name without the subset prefix; "" when the font names none.
    public var name: String
    /// The name has a subset prefix: only the glyphs used are embedded.
    public var subset: Bool
    public var type: FontType
    /// A Type0 font.
    public var composite: Bool
    /// The font program is in the file; always for Type3 fonts.
    public var embedded: Bool
    /// Not embedded: the font the engine draws it with, e.g. "texgyreheros-bold", or an installed font's
    /// PostScript name; "" when embedded.
    public var substitute: String
    /// The substitute was found in the context's font directory; when not, the font's text is not drawn.
    public var substituteAvailable: Bool
    /// "WinAnsiEncoding", "Identity-H", the name of an embedded CMap, …; "custom" for an encoding with
    /// differences or an unnamed CMap; "" for the font's own.
    public var encoding: String
    /// The first page that refers to it; nil when only the form's default resources do.
    public var page: Int?
    /// The substitute is a font installed on the device (`Context(systemFonts:)`).
    public var substituteInstalled: Bool = false
}

// MARK: - Forms

/// The kind of XFA form a document has.
public enum XFAKind: Int, Sendable {
    /// No XFA form.
    case none = 0
    /// XFA together with AcroForm fields and pages that show them: the document is shown and filled through
    /// its AcroForm fields.
    case hybrid = 1
    /// Dynamic XFA or XFA without AcroForm fields: the pages hold only what a reader without XFA shows.
    case only = 2
}

/// What a document's form and scripts need that the engine does not do. The engine does not run JavaScript:
/// with `hasCalculations`, computed values in the file may be stale; with `hasScripts`, formatting and checks
/// of values are not applied; with `hasDocumentScripts`, what those scripts do (on opening, on clicks) does
/// not happen.
public struct FormInfo: Sendable, Equatable {
    public var xfa: XFAKind
    /// The document asks to be drawn from its XFA form.
    public var needsRendering: Bool
    /// Fields whose values a script computes.
    public var hasCalculations: Bool
    /// Fields with keystroke, format or validate JavaScript.
    public var hasScripts: Bool
    /// AcroForm fields that hold a value (not their parents).
    public var fieldCount: Int
    /// Other JavaScript: document-level scripts, the open action, document and page actions, annotation and
    /// button actions, bookmarks; with or without a form.
    public var hasDocumentScripts: Bool
}

/// The type of a form field.
public enum FieldType: Int, Sendable {
    case unknown = 0
    case text
    case checkbox
    case radio
    /// A push button.
    case button
    case combo
    case list
    case signature
}

/// Some of the field flags.
public struct FieldFlags: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let readOnly = FieldFlags(rawValue: UInt32(LP_FIELD_READ_ONLY))
    public static let required = FieldFlags(rawValue: UInt32(LP_FIELD_REQUIRED))
    public static let noExport = FieldFlags(rawValue: UInt32(LP_FIELD_NO_EXPORT))
    public static let multiline = FieldFlags(rawValue: UInt32(LP_FIELD_MULTILINE))
    public static let password = FieldFlags(rawValue: UInt32(LP_FIELD_PASSWORD))
    public static let multiSelect = FieldFlags(rawValue: UInt32(LP_FIELD_MULTISELECT))
}

/// A choice of a combo box or list.
public struct FieldOption: Sendable, Equatable {
    public var exportValue: String
    public var display: String
}

/// A place where a form field appears.
public struct FieldWidget: Sendable, Equatable {
    /// The 0-based page; nil when not found.
    public var page: Int?
    public var rect: PageRect
    /// A check box or radio button: its state name when on.
    public var onState: String
    /// It is on.
    public var on: Bool
}

/// An interactive form field.
public struct FormField: Sendable, Equatable {
    /// Fully qualified, e.g. "applicant.address.city".
    public var name: String
    /// The name shown to users; "" when not given.
    public var label: String
    public var type: FieldType
    public var flags: FieldFlags
    /// The first value; "" when none. A check box or radio group: the state name of the button that is on
    /// ("Off" when none).
    public var value: String
    /// Every value: several for a list with more than one selection.
    public var values: [String]
    public var defaultValue: String
    public var options: [FieldOption]
    public var widgets: [FieldWidget]
    /// Text fields; nil when not limited.
    public var maxLength: Int?
    /// A signature field with a signature.
    public var isSigned: Bool
    /// A script computes its value; not run by the engine.
    public var hasCalculation: Bool
    /// Keystroke, format or validate JavaScript; not run by the engine.
    public var hasScripts: Bool
}

// MARK: - Signatures

/// The kind of a digital signature.
public enum SignatureKind: Int, Sendable {
    case approval = 0
    /// Certification (DocMDP): limits what later revisions may change.
    case certification
    /// Usage rights (/Perms /UR3): enables features in some viewers.
    case usageRights
    /// A document time stamp.
    case timestamp
}

/// Where a signature was found.
public enum SignatureSource: Int, Sendable {
    /// A signature field of the form.
    case field = 0
    /// A signature widget on a page that the form does not list.
    case page
    /// Only in the catalog's /Perms.
    case perms
}

/// What revisions after the signed one changed.
public struct SignatureChanges: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Field values, fields added or removed.
    public static let form = SignatureChanges(rawValue: UInt32(LP_SIGNATURE_CHANGED_FORM))
    /// Annotations other than form widgets.
    public static let annotations = SignatureChanges(rawValue: UInt32(LP_SIGNATURE_CHANGED_ANNOTATIONS))
    /// Signature fields, their values and appearances.
    public static let signatures = SignatureChanges(rawValue: UInt32(LP_SIGNATURE_CHANGED_SIGNATURES))
    /// Validation data (document security store).
    public static let dss = SignatureChanges(rawValue: UInt32(LP_SIGNATURE_CHANGED_DSS))
    /// Page contents, resources, sizes or the page tree.
    public static let content = SignatureChanges(rawValue: UInt32(LP_SIGNATURE_CHANGED_CONTENT))
    public static let other = SignatureChanges(rawValue: UInt32(LP_SIGNATURE_CHANGED_OTHER))
}

/// Whether the changes after a signature are permitted.
public enum SignatureVerdict: Int, Sendable {
    /// Nothing changed after it, or it signs no revision.
    case unchanged = 0
    /// Only what its kind, or the document's certification, permits.
    case changedAllowed
    case changedNotAllowed
}

/// A place where a signature field appears.
public struct SignatureWidget: Sendable, Equatable {
    /// The 0-based page; nil when not found.
    public var page: Int?
    public var rect: PageRect
    /// A non-empty rectangle, not hidden.
    public var visible: Bool
}

/// A digital signature or an unsigned signature field.
public struct Signature: Sendable, Equatable {
    public var kind: SignatureKind
    public var source: SignatureSource
    /// Fully qualified; "" for /Perms.
    public var fieldName: String
    /// The field has a signature value.
    public var isSigned: Bool
    /// /Name, else the common name of the signing certificate.
    public var signer: String
    /// /M as written, else the CMS signing time as "D:YYYYMMDDHHmmSSZ".
    public var time: String
    public var reason: String
    public var location: String
    public var contact: String
    /// E.g. "Adobe.PPKLite".
    public var filter: String
    /// E.g. "adbe.pkcs7.detached", "ETSI.CAdES.detached".
    public var subFilter: String
    /// Certification: 1 no changes, 2 form filling and signing, 3 also annotations; 0 otherwise.
    public var mdpLevel: Int
    /// The 0-based revision the byte range ends with; nil when none.
    public var revision: Int?
    /// Two byte ranges from the file start around the /Contents string.
    public var byteRangeOk: Bool
    /// `byteRangeOk`, and the byte range ends where a revision ends.
    public var coversRevision: Bool
    public var changes: SignatureChanges
    public var verdict: SignatureVerdict
    public var widgets: [SignatureWidget]
    /// The certificates the signature embeds, DER, the signer's first (see `CertificateInfo`).
    public var certificates: [Data] = []
    /// Its CMS holds a signature time-stamp (PAdES B-T).
    public var timestamped: Bool = false
    /// The bytes its byte range covers still have the digest it signed.
    public var digest: CheckResult = .notDone
    /// Its value verifies with the public key of the signer's certificate (RSA PKCS#1 v1.5, RSA-PSS, ECDSA
    /// P-256/P-384/P-521). Whether that certificate is trusted is not checked.
    public var value: CheckResult = .notDone
    /// The signing-certificate attribute names that certificate; `.notDone` when the signature has none.
    public var signingCertificate: CheckResult = .notDone
}

/// The outcome of a check of a signature.
public enum CheckResult: Int, Sendable {
    /// What the check needs is missing, or uses an algorithm not handled.
    case notDone = 0
    case passed
    case failed
}

/// The document's digital signatures: their data, and whether each one's digest and value still hold (not
/// whether its certificate is trusted, in force or revoked). Signatures come from the form's signature fields, from signature widgets on pages that the form does not
/// list, and from the catalog's /Perms. They are ordered by the revision they sign; unsigned fields come last.
public struct SignatureReport: Sendable, Equatable {
    /// Revisions of the document: 1 plus the incremental updates; 0 when they could not be read.
    public var revisionCount: Int
    public var signatures: [Signature]
}

// MARK: - Logical structure

/// A child of a structure element.
public enum StructItem: Sendable, Equatable {
    /// A child element, by index in `Structure.elements`.
    case element(Int)
    /// Marked content: the characters (`TextChar.mcid`) and images (`PageImage.mcid`) of a page. Content
    /// inside a form XObject (`inForm`) is not matched by page text.
    case content(page: Int?, mcid: Int, inForm: Bool)
    /// An object, such as an annotation, by object number.
    case object(page: Int?, objectNumber: UInt32)
}

/// An element of the structure tree.
public struct StructElement: Sendable, Equatable {
    /// As in the file ("H1", "P", "Figure", or a custom type).
    public var type: String
    /// The standard type it maps to; "" when none.
    public var role: String
    public var title: String
    /// Alternate description (figures, formulas).
    public var alt: String
    /// Replacement text.
    public var actualText: String
    /// Of an abbreviation.
    public var expansion: String
    public var id: String
    /// Own or inherited.
    public var lang: String
    /// Index of the parent element; nil at the top.
    public var parent: Int?
    public var depth: Int
    /// The 0-based page; nil when not known.
    public var page: Int?
    /// The layout bounding box, when given.
    public var bbox: PageRect?
    /// Its children in order.
    public var items: [StructItem]
}

/// The logical structure of a tagged document. Elements come in depth-first order.
public struct Structure: Sendable, Equatable {
    /// The document says it is tagged.
    public var marked: Bool
    /// Empty when the document is not tagged.
    public var elements: [StructElement]
}

// MARK: - Text details

/// Flags of a character of page text.
public struct CharFlags: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Not painted (render mode 3, an OCR layer for example).
    public static let invisible = CharFlags(rawValue: UInt32(LP_CHAR_INVISIBLE))
    /// A space or line break between words, lines and blocks that the page lacks.
    public static let synthetic = CharFlags(rawValue: UInt32(LP_CHAR_SYNTHETIC))
}

/// A character of page text.
public struct TextChar: Sendable, Equatable {
    public var codePoint: UInt32
    /// Where it is on the page; a point for line breaks.
    public var quad: Quad
    /// In page units.
    public var fontSize: Double
    public var line: Int
    /// The block it belongs to; nil for a break between blocks.
    public var block: Int?
    public var flags: CharFlags
    /// The index for `Text.font(_:)`; 0 when unknown.
    public var font: Int
    /// The marked-content id in the page's content (see `StructItem.content`); nil when none.
    public var mcid: Int?

    /// The character as a Unicode scalar; nil for a value that is not one.
    public var scalar: Unicode.Scalar? { Unicode.Scalar(codePoint) }
}

/// Style of a font of page text.
public struct FontStyle: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    public static let bold = FontStyle(rawValue: UInt32(LP_FONT_BOLD))
    public static let italic = FontStyle(rawValue: UInt32(LP_FONT_ITALIC))
    public static let monospaced = FontStyle(rawValue: UInt32(LP_FONT_MONO))
    public static let serif = FontStyle(rawValue: UInt32(LP_FONT_SERIF))
}

/// A font of page text.
public struct TextFont: Sendable, Equatable {
    /// "" when unknown.
    public var name: String
    public var style: FontStyle
}

/// A block of page text: a typed unit in reading order. In tagged documents its kind comes from the
/// structure tree. For the same file and library version, (page, characters) names the same text, to cite or
/// highlight it.
public struct TextBlock: Sendable, Equatable {
    public var kind: BlockKind
    /// Headings: 1 (largest) to 6.
    public var level: Int
    /// Its characters, as indices of the text.
    public var characters: Range<Int>
    public var rect: PageRect
    /// The most common in the block.
    public var fontSize: Double
    /// Most of its characters.
    public var bold: Bool
    public var italic: Bool
    /// Table cells: the page's table, row and column from 0; nil otherwise.
    public var table: Int?
    public var row: Int?
    public var column: Int?
    /// Tagged documents: the structure element (index in `Structure.elements`); nil when none.
    public var element: Int?
    /// Most of its lines run right to left.
    public var rightToLeft: Bool
}

/// A match found by `Document.searchMatches`.
public struct SearchMatch: Sendable, Equatable {
    /// 0-based page.
    public var page: Int
    /// The matched characters, as indices of `Page.text()` for that page.
    public var characters: Range<Int>
}

// MARK: - Revisions

/// A revision of the document: the file from its start up to the end of the original or of an update.
public struct Revision: Sendable, Equatable {
    /// Bytes of the file up to the end of the revision.
    public var length: UInt64
    /// Objects the revision writes.
    public var objects: Int
    /// Objects the revision marks free.
    public var freed: Int
}

/// What a page shows at a point (`Page.object(atX:y:tolerance:)`).
public struct PageObject: Sendable, Equatable {
    public enum Kind: Int, Sendable {
        case path = 1, text = 2, image = 3, shading = 4
    }
    public var kind: Kind
    /// Paths and text: painted with the fill colour, with the stroke colour.
    public var filled: Bool, stroked: Bool
    /// 0xAARRGGBB as drawn (A: opacity).
    public var fillColor: UInt32, strokeColor: UInt32
    /// Stroked paths: page units; 0 is the thinnest line the device can draw.
    public var lineWidth: Double
    public var bounds: PageRect
    /// The innermost layer (optional content) the object is in.
    public var layer: String?
    /// Text: the font's name.
    public var font: String?
    /// The marked-content id in the page's content.
    public var mcid: Int?
}

/// A point to snap to (`Page.snap(x:y:radius:kinds:)`), in page units.
public struct SnapPoint: Sendable, Equatable {
    public enum Kind: Int, Sendable {
        case endpoint = 1, intersection = 2, midpoint = 4, onPath = 8
    }
    /// The kinds of point allowed.
    public struct Kinds: OptionSet, Sendable {
        public let rawValue: UInt32
        public init(rawValue: UInt32) { self.rawValue = rawValue }
        public static let endpoint = Kinds(rawValue: 1)
        public static let intersection = Kinds(rawValue: 2)
        public static let midpoint = Kinds(rawValue: 4)
        public static let onPath = Kinds(rawValue: 8)
        public static let all: Kinds = [.endpoint, .intersection, .midpoint, .onPath]
    }
    public var kind: Kind
    public var x: Double, y: Double
    /// From the point asked about.
    public var distance: Double
}

/// How a viewport measures.
public enum MeasureKind: Int, Sendable {
    /// No measurement: page units.
    case none = 0
    /// A scale (drawings, plans).
    case scale = 1
    /// Geographic coordinates (maps); lengths and areas on the Earth's ellipsoid.
    case geo = 2
}

/// A region of a page with its own measurement (`Page.viewports()`).
public struct PageViewport: Sendable, Equatable {
    public var index: Int
    public var name: String
    public var kind: MeasureKind
    public var bounds: PageRect
    /// Scale: as the file writes it, e.g. "1 in = 10 ft".
    public var ratio: String
    /// Scale: the units of coordinates.
    public var units: String
    public var lengthUnits: String, areaUnits: String
    /// Maps: the coordinate system, as WKT or EPSG:n.
    public var crs: String
}

/// A page point in its viewport's measurement (`Page.measurePoint(x:y:)`).
public struct MeasurePoint: Sendable, Equatable {
    public var viewport: Int?
    /// `.none` also outside the area a map is valid in.
    public var kind: MeasureKind
    /// Scale: coordinates in the viewport's units, from its origin.
    public var x: Double, y: Double
    /// Maps: degrees, north and east positive.
    public var latitude: Double, longitude: Double
}

/// A length or an area (`Page.measureLength(_:)`, `Page.measureArea(_:)`).
public struct Measurement: Sendable, Equatable {
    /// The viewport whose measurement is used (the first point's); nil: page units.
    public var viewport: Int?
    public var kind: MeasureKind
    public var value: Double
    public var units: String
}

/// How `Page.diff(with:options:)` compares.
public struct DiffOptions: Sendable, Equatable {
    /// Pixels per page unit compared.
    public var resolution: Double
    /// 1-255: a pixel differs when a channel differs by more.
    public var threshold: Int
    /// Edges moved by less than a pixel and smoothing are not differences.
    public var antialias: Bool
    /// Page units: differences about this close form one region.
    public var merge: Double
    /// Regions with fewer differing pixels are left out.
    public var minPixels: Int
    /// Page units the second page may be moved by, as a whole, to line it up with the first.
    public var maxShift: Double

    public init(resolution: Double = 2, threshold: Int = 32, antialias: Bool = true, merge: Double = 6,
                minPixels: Int = 3, maxShift: Double = 0) {
        self.resolution = resolution
        self.threshold = threshold
        self.antialias = antialias
        self.merge = merge
        self.minPixels = minPixels
        self.maxShift = maxShift
    }
}

/// Two pages compared as drawn (`Page.diff(with:options:)`).
public struct PageDiff: Sendable, Equatable {
    /// What changed; also the values of `mask`.
    public enum Kind: UInt8, Sendable {
        case same = 0
        /// Darker in the first page: drawn there, gone from the second.
        case removed = 1
        /// Darker in the second page.
        case added = 2
        /// A colour changed, or a region with both.
        case changed = 3
    }

    /// A region that differs, in the first page's units.
    public struct Region: Sendable, Equatable {
        public let x0, y0, x1, y1: Double
        public let kind: Kind
        /// Pixels that differ in it.
        public let pixels: Int
    }

    /// The mask's size: both pages' extent, rows top to bottom.
    public let width, height: Int
    /// Pixels per page unit.
    public let resolution: Double
    /// The first page's crop box corner (left, top) the mask starts at, page units.
    public let x0, y1: Double
    /// Page units the second page was moved by to line it up.
    public let dx, dy: Double
    /// Pixels that differ.
    public let pixels: Int
    /// Largest first.
    public let regions: [Region]
    /// width x height `Kind` raw values.
    public let mask: Data
}

/// A region of ink on a page, handwritten or printed (`Page.handwriting(resolution:allPages:cancel:)`).
public struct WritingRegion: Sendable, Equatable {
    /// Page units.
    public var rect: PageRect
    public var handwritten: Bool
    /// 0.5 to 1.
    public var confidence: Float
}

/// The lines and words of text a page or an image shows, found from their shapes without recognising them
/// (`Page.imageTextLines(region:resolution:cancel:)`, `init(grey:width:height:stride:)`): for scanned pages and
/// other images of text. Lines top to bottom, then left to right; words line by line, left to right.
public struct ImageTextLines: Sendable, Equatable {
    /// A line of text.
    public struct Line: Sendable, Equatable {
        /// Its ink, the bottom along the lowest descender, turned with the line.
        public let quad: Quad
        /// The box of its ink.
        public let box: PageRect
        /// The baseline, from where the line starts (bx0, by0) to where it ends (bx1, by1).
        public let bx0, by0, bx1, by1: Double
        /// Above the baseline.
        public let xHeight: Double
        /// Its words: `words[firstWord ..< firstWord + wordCount]`.
        public let firstWord, wordCount: Int
    }

    /// A word of a line.
    public struct Word: Sendable, Equatable {
        public let quad: Quad
        public let box: PageRect
        /// The index of its line in `lines`.
        public let line: Int
    }

    public let lines: [Line]
    public let words: [Word]
}

