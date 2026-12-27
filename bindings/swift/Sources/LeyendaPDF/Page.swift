// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// A loaded page: geometry, rendering and text.
import CLeyendaPDF
import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

/// A loaded (interpreted) page, from `Document.page(_:)`. A page is immutable: any number of threads may
/// render it at the same time. It keeps its document alive until it is closed by `close()` or when it is
/// deinitialised; `close()` must not run while another thread is using the page.
public final class Page: @unchecked Sendable {
    let handle: Handle
    /// The crop box (or media box) and rotation.
    public let box: PageBox
    private let cBox: lp_page_box

    init(_ pointer: OpaquePointer) throws {
        handle = Handle(pointer, kind: "page") { lp_page_close($0) }
        var b = lp_page_box()
        lp_page_box_init(&b)
        try check(lp_page_get_box(pointer, &b))
        cBox = b
        box = PageBox(b)
    }

    /// Releases the page now rather than when it is deinitialised. Further calls on it throw.
    public func close() { handle.close() }

    /// The page's edit generation when it was loaded. When `Document.pageGeneration` is higher, the page
    /// was edited since: load it again to see the edits.
    public var generation: UInt64 { (try? lp_page_generation(handle.get())) ?? 0 }

    /// Renders the whole page, rotated, `width` pixels wide; the height follows from the page's proportions.
    /// - Parameters:
    ///   - zoom: magnification around the centre (values up to 1 show the whole page).
    ///   - background: 0xAARRGGBB painted first, opaque (alpha 0xFF); white by default.
    ///   - threads: 0 for the context's default; 1 for the calling thread only.
    ///   - layers: which layers are shown; nil for the visibility of the intent the page was loaded for.
    ///   - thinLinesByCoverage: draw lines thinner than a pixel by their coverage instead of 1 pixel opaque.
    ///   - look: night mode, paper tint, darker text, contrast and levels of grey; the file's look by default.
    ///   - display: the colours converted for this display; nil for sRGB.
    public func render(width: Int, zoom: Double = 1, background: UInt32 = 0xFFFF_FFFF, threads: Int = 0,
                       layers: Layers? = nil, thinLinesByCoverage: Bool = false, look: RenderLook = RenderLook(),
                       display: DisplayProfile? = nil, cancel: CancelToken? = nil) throws -> Bitmap {
        let w = try cInt(width, "width")
        guard w > 0 else { throw argumentError("width must be positive") }
        var b = cBox
        var params = try renderParams(background: background, threads: try cInt(threads, "threads"),
                                      thinLinesByCoverage: thinLinesByCoverage, look: look)
        withUnsafeMutableBytes(of: &params.matrix) { m in
            lp_fit_matrix(&b, w, zoom, m.baseAddress!.assumingMemoryBound(to: Double.self))
        }
        let h = lp_fit_height(&b, w)
        return try draw(params: &params, width: Int(w), height: Int(h), layers: layers, display: display, cancel: cancel)
    }

    /// Renders the region x0, y0 – x1, y1 (page units) of the page, with the page's rotation, scaled to
    /// `width` pixels wide; the height follows from the region's proportions. Throws for an empty region.
    /// `layers`, `thinLinesByCoverage`, `look` and `display` are as for `render(width:)`.
    public func renderRegion(x0: Double, y0: Double, x1: Double, y1: Double, width: Int, background: UInt32 = 0xFFFF_FFFF,
                             threads: Int = 0, layers: Layers? = nil, thinLinesByCoverage: Bool = false,
                             look: RenderLook = RenderLook(), display: DisplayProfile? = nil,
                             cancel: CancelToken? = nil) throws -> Bitmap {
        let w = try cInt(width, "width")
        guard w > 0 else { throw argumentError("width must be positive") }
        var b = cBox
        var params = try renderParams(background: background, threads: try cInt(threads, "threads"),
                                      thinLinesByCoverage: thinLinesByCoverage, look: look)
        let h = withUnsafeMutableBytes(of: &params.matrix) { m in
            lp_region_matrix(&b, x0, y0, x1, y1, w, m.baseAddress!.assumingMemoryBound(to: Double.self))
        }
        guard h > 0 else { throw argumentError("empty region") }
        return try draw(params: &params, width: Int(w), height: Int(h), layers: layers, display: display, cancel: cancel)
    }

    /// The page's text in reading order. Throws `.unsupported` when the page was loaded with `text: false`.
    public func text() throws -> Text {
        var out: OpaquePointer?
        try check(lp_page_text(try handle.get(), &out))
        return Text(out!)
    }

    /// Content a limit left out so far, from loading and from every render.
    public var dropped: DroppedContent {
        get throws { DroppedContent(rawValue: lp_page_dropped(try handle.get())) }
    }

    /// Content that damage in the file kept from being read completely so far, from loading and from every
    /// render (images are decoded when drawn). Empty for a page read without errors. See also
    /// `Document.repairs()`.
    public var problems: PageProblems {
        get throws { PageProblems(rawValue: lp_page_problems(try handle.get())) }
    }

    /// The turn `Look.cleanScan` gives the page about its crop box's centre, in radians, anticlockwise in page
    /// units: 0 for pages that are not scans or whose lines already run level.
    public var scanSkew: Double {
        get throws {
            var r = 0.0
            try check(lp_page_scan_skew(try handle.get(), &r))
            return r
        }
    }

    /// The images the page draws, in drawing order, each time it draws one. Hidden layers are left out.
    public func images() throws -> [PageImage] {
        let p = try handle.get()
        let n = lp_page_image_count(p)
        var out: [PageImage] = []
        out.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var im = lp_page_image()
            lp_page_image_init(&im)
            try check(lp_page_get_image(p, i, &im))
            out.append(PageImage(rect: PageRect(x0: im.x0, y0: im.y0, x1: im.x1, y1: im.y1), matrix: Matrix(im.matrix),
                                 width: Int(im.width), height: Int(im.height), stencil: flag(im.stencil),
                                 mcid: optionalIndex(im.mcid)))
        }
        return out
    }

    /// The link annotations of the page, in drawing order. The list stays valid after the page is closed.
    public func links() throws -> Links {
        var out: OpaquePointer?
        try check(lp_page_links(try handle.get(), &out))
        let list = Handle(out!, kind: "links") { lp_links_close($0) }
        let n = lp_links_count(out)
        var items: [Link] = []
        items.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var k = lp_link()
            lp_link_init(&k)
            try check(lp_links_get(out, i, &k))
            var a = lp_action()
            lp_action_init(&a)
            try check(lp_links_action(out, i, &a))
            let quads = k.quad_count > 0 ? readQuads { lp_links_quads(out, i, $0, $1) } : []
            items.append(Link(rect: PageRect(x0: k.x0, y0: k.y0, x1: k.x1, y1: k.y1), quads: quads,
                              action: a.kind == LP_ACTION_NONE ? nil : Action(a)))
        }
        return Links(handle: list, items: items)
    }

    /// Every annotation of the page as data, in drawing order, whatever the annotations the page draws. The
    /// list stays valid after the page is closed.
    public func annotations() throws -> Annotations {
        var out: OpaquePointer?
        try check(lp_page_annots(try handle.get(), &out))
        let list = Handle(out!, kind: "annotations") { lp_annots_close($0) }
        let n = lp_annots_count(out)
        var items: [Annotation] = []
        items.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var a = lp_annot()
            lp_annot_init(&a)
            try check(lp_annots_get(out, i, &a))
            items.append(Annotation(
                type: string(a.type), rect: PageRect(x0: a.x0, y0: a.y0, x1: a.x1, y1: a.y1),
                contents: string(a.contents), author: string(a.author), subject: string(a.subject),
                name: string(a.name), modified: string(a.modified), created: string(a.created),
                state: string(a.state), stateModel: string(a.state_model),
                inReplyTo: optionalIndex(a.in_reply_to), replyIsGroup: flag(a.reply_is_group),
                popup: optionalIndex(a.popup), parent: optionalIndex(a.parent),
                flags: AnnotationFlags(rawValue: a.flags), color: flag(a.has_color) ? RGBColor(a.color) : nil,
                opacity: a.opacity,
                quads: a.quad_count > 0 ? readQuads { lp_annots_quads(out, i, $0, $1) } : [],
                hasFile: flag(a.has_file), fileName: string(a.file_name),
                fileSize: a.file_size >= 0 ? Int(exactly: a.file_size) : nil,
                layer: string(lp_annots_layer(out, i)),
                markupKind: MarkupKind(rawValue: lp_annots_markup_kind(out, i)),
                inkWords: inkWords(out, i), snapped: lp_annots_snapped(out, i) != 0))
        }
        return Annotations(handle: list, items: items)
    }

    // MARK: - Private

    private func inkWords(_ list: OpaquePointer?, _ index: Int32) -> [InkWord] {
        var n = lp_annots_ink_words(list, index, nil, 0)
        while n > 0 {
            var init0 = lp_ink_word()
            lp_ink_word_init(&init0)
            var buf = [lp_ink_word](repeating: init0, count: Int(n))
            let got = lp_annots_ink_words(list, index, &buf, n)
            if got <= n {
                return buf.prefix(Int(max(got, 0))).map { InkWord(text: string($0.text), quad: Quad($0.quad)) }
            }
            n = got
        }
        return []
    }

    private func renderParams(background: UInt32, threads: Int32, thinLinesByCoverage: Bool,
                              look: RenderLook) throws -> lp_render_params {
        var p = lp_render_params()
        lp_render_params_init(&p)
        p.background = background
        p.threads = threads
        p.thin_lines = thinLinesByCoverage ? 1 : 0
        try look.apply(to: &p)
        return p
    }

    /// The page's viewports: regions with their own measurement (a scale, or a map's coordinates).
    public func viewports() throws -> [PageViewport] {
        let h = try handle.get()
        let n = lp_page_viewport_count(h)
        return try (0..<n).map { i in
            var v = lp_page_viewport()
            lp_page_viewport_init(&v)
            try check(lp_page_viewport_get(h, i, &v))
            return PageViewport(index: Int(i), name: String(cString: v.name),
                                kind: MeasureKind(rawValue: Int(v.kind)) ?? .none,
                                bounds: PageRect(x0: v.x0, y0: v.y0, x1: v.x1, y1: v.y1), ratio: String(cString: v.ratio),
                                units: String(cString: v.units), lengthUnits: String(cString: v.length_units),
                                areaUnits: String(cString: v.area_units), crs: String(cString: v.crs))
        }
    }

    /// The index of the viewport measuring x, y (page units); where viewports overlap, the last one.
    public func viewport(atX x: Double, y: Double) throws -> Int? {
        let i = lp_page_viewport_at(try handle.get(), x, y)
        return i >= 0 ? Int(i) : nil
    }

    /// What x, y (page units) is in its viewport's measurement: scaled coordinates, or latitude and longitude.
    public func measurePoint(x: Double, y: Double) throws -> MeasurePoint {
        var p = lp_measure_point()
        lp_measure_point_init(&p)
        try check(lp_page_measure_point(try handle.get(), x, y, &p))
        return MeasurePoint(viewport: p.viewport >= 0 ? Int(p.viewport) : nil, kind: MeasureKind(rawValue: Int(p.kind)) ?? .none,
                            x: p.x, y: p.y, latitude: p.lat, longitude: p.lon)
    }

    /// The page point at a latitude and longitude, in a map viewport.
    public func point(latitude: Double, longitude: Double, viewport: Int) throws -> (x: Double, y: Double) {
        var x = 0.0, y = 0.0
        try check(lp_page_geo_to_point(try handle.get(), Int32(viewport), latitude, longitude, &x, &y))
        return (x, y)
    }

    /// The length of the polyline through `points` (page units), in the measurement of the first point's viewport.
    public func measureLength(_ points: [(x: Double, y: Double)]) throws -> Measurement {
        try measure(points, area: false)
    }

    /// The area of the polygon of `points` (page units; at least 3).
    public func measureArea(_ points: [(x: Double, y: Double)]) throws -> Measurement {
        try measure(points, area: true)
    }

    private func measure(_ points: [(x: Double, y: Double)], area: Bool) throws -> Measurement {
        let xy = points.flatMap { [$0.x, $0.y] }
        var m = lp_measure()
        lp_measure_init(&m)
        let h = try handle.get()
        try xy.withUnsafeBufferPointer { b in
            try check(area ? lp_page_measure_area(h, b.baseAddress, Int32(points.count), &m)
                           : lp_page_measure_length(h, b.baseAddress, Int32(points.count), &m))
        }
        return Measurement(viewport: m.viewport >= 0 ? Int(m.viewport) : nil, kind: MeasureKind(rawValue: Int(m.kind)) ?? .none,
                           value: m.value, units: String(cString: m.units))
    }

    /// The point of the page's vector paths to snap x, y (page units) to, within `radius` page units: the
    /// nearest endpoint or intersection; when there is none, the nearest midpoint; then the nearest point on a
    /// path. Only visible geometry counts. Nil when nothing is within the radius.
    public func snap(x: Double, y: Double, radius: Double, kinds: SnapPoint.Kinds = .all) throws -> SnapPoint? {
        var s = lp_snap()
        lp_snap_init(&s)
        try check(lp_page_snap(try handle.get(), x, y, radius, kinds.rawValue, &s))
        guard let kind = SnapPoint.Kind(rawValue: Int(s.kind)) else { return nil }
        return SnapPoint(kind: kind, x: s.x, y: s.y, distance: s.distance)
    }

    /// This page compared with `other` (which may come from another document, such as a revision) as drawn: both
    /// rendered at the same scale without their rotation, crop boxes aligned at the top left.
    public func diff(with other: Page, options: DiffOptions = DiffOptions(), cancel: CancelToken? = nil) throws -> PageDiff {
        var o = lp_diff_options()
        lp_diff_options_init(&o)
        o.resolution = options.resolution
        o.threshold = try cInt(options.threshold, "threshold")
        o.antialias = options.antialias ? 1 : 0
        o.merge = options.merge
        o.min_pixels = try cInt(options.minPixels, "minPixels")
        o.max_shift = options.maxShift
        let a = try handle.get(), b = try other.handle.get()
        var out: OpaquePointer?
        try withExtendedLifetime(other) {
            try withCancel(cancel) { c in
                o.cancel = c
                try check(lp_page_diff(a, b, &o, &out))
            }
        }
        guard let d = out else { throw argumentError("no diff") }
        defer { lp_diff_close(d) }
        var info = lp_diff_info()
        lp_diff_info_init(&info)
        try check(lp_diff_get_info(d, &info))
        let regions = try (0..<lp_diff_count(d)).map { i -> PageDiff.Region in
            var r = lp_diff_region()
            lp_diff_region_init(&r)
            try check(lp_diff_get(d, i, &r))
            return PageDiff.Region(x0: r.x0, y0: r.y0, x1: r.x1, y1: r.y1,
                                   kind: PageDiff.Kind(rawValue: UInt8(r.kind)) ?? .changed, pixels: Int(r.pixels))
        }
        var mask = Data(count: Int(info.width) * Int(info.height))
        if !mask.isEmpty {
            try mask.withUnsafeMutableBytes { m in
                try check(lp_diff_mask(d, m.baseAddress!.assumingMemoryBound(to: UInt8.self), Int(info.width)))
            }
        }
        return PageDiff(width: Int(info.width), height: Int(info.height), resolution: info.resolution, x0: info.x0,
                        y1: info.y1, dx: info.dx, dy: info.dy, pixels: Int(info.pixels), regions: regions, mask: mask)
    }

    /// What the page shows on top at x, y (page units), within `tolerance` page units: the last object drawn
    /// there, through forms, inside its clips; hidden layers are left out. Nil when there is nothing.
    public func object(atX x: Double, y: Double, tolerance: Double = 0) throws -> PageObject? {
        var o = lp_object_info()
        lp_object_info_init(&o)
        try check(lp_page_object_at(try handle.get(), x, y, tolerance, &o))
        guard let kind = PageObject.Kind(rawValue: Int(o.kind)) else { return nil }
        return PageObject(kind: kind, filled: o.filled != 0, stroked: o.stroked != 0, fillColor: o.fill_color,
                          strokeColor: o.stroke_color, lineWidth: o.line_width,
                          bounds: PageRect(x0: o.x0, y0: o.y0, x1: o.x1, y1: o.y1),
                          layer: o.layer.map { String(cString: $0) }, font: o.font.map { String(cString: $0) },
                          mcid: o.mcid >= 0 ? Int(o.mcid) : nil)
    }

    /// The smallest rectangle (page units, like `box`) holding what the page draws apart from its background,
    /// the colour most common along the page's edge: white margins, white fills and a scan's paper are left out.
    /// Nil when the page shows nothing else.
    /// - Parameters:
    ///   - resolution: pixels per page unit looked at (1 = 72 dpi).
    ///   - threshold: 1-255, how far from the background a colour must be to count.
    ///   - minSize: page units: rows and columns with less content count as margin (specks on scans).
    public func contentBox(resolution: Double = 1, threshold: Int = 24, minSize: Double = 2,
                           cancel: CancelToken? = nil) throws -> PageRect? {
        var o = lp_content_box_options()
        lp_content_box_options_init(&o)
        o.resolution = resolution
        o.threshold = try cInt(threshold, "threshold")
        o.min_size = minSize
        let page = try handle.get()
        var r = [Double](repeating: 0, count: 4)
        try withCancel(cancel) { c in
            o.cancel = c
            let status = r.withUnsafeMutableBufferPointer { lp_page_content_box(page, &o, $0.baseAddress!) }
            o.cancel = nil
            try check(status)
        }
        if r[0] == r[2] || r[1] == r[3] { return nil }
        return PageRect(x0: r[0], y0: r[1], x1: r[2], y1: r[3])
    }

    /// The page fitted to its content, for a view to show as a crop (`View.setCrops`): on a scanned page, the box
    /// of what is printed or written on it, leaving out the scanner's borders and whatever else touches the page's
    /// edge, punch holes and the shadow of the spine; other pages as `contentBox` finds them. Page units; the whole
    /// crop box when the page shows nothing.
    /// - Parameters:
    ///   - resolution: pixels per page unit looked at; at most 4096 pixels a side.
    ///   - minSize: page units: rows and columns with less ink count as margin.
    ///   - margin: page units added around the content, within the crop box.
    public func scanCrop(resolution: Double = 1.5, minSize: Double = 2, margin: Double = 12,
                         cancel: CancelToken? = nil) throws -> PageRect {
        var o = scanCropOptions(resolution: resolution, minSize: minSize, margin: margin)
        let page = try handle.get()
        var r = [Double](repeating: 0, count: 4)
        try withCancel(cancel) { c in
            o.cancel = c
            let status = r.withUnsafeMutableBufferPointer { lp_page_scan_crop(page, &o, $0.baseAddress!) }
            o.cancel = nil
            try check(status)
        }
        return PageRect(x0: r[0], y0: r[1], x1: r[2], y1: r[3])
    }

    /// The lines and words of text the page shows as it is drawn, found from its shapes without recognising them:
    /// for scanned pages and other images of text. Dark text on a light ground; lines running across the page as
    /// drawn (with its rotation), slanted by at most about 14 degrees. Page units.
    /// - Parameters:
    ///   - region: the part of the page looked at; nil for the whole crop box.
    ///   - resolution: pixels per page unit looked at (2 = 144 dpi); at most 4096 pixels a side.
    public func imageTextLines(region: PageRect? = nil, resolution: Double = 2,
                               cancel: CancelToken? = nil) throws -> ImageTextLines {
        var o = lp_lines_options()
        lp_lines_options_init(&o)
        if let region { o.x0 = region.x0; o.y0 = region.y0; o.x1 = region.x1; o.y1 = region.y1 }
        o.resolution = resolution
        let page = try handle.get()
        var out: OpaquePointer?
        try withCancel(cancel) { c in
            o.cancel = c
            let status = lp_page_lines(page, &o, &out)
            o.cancel = nil
            try check(status)
        }
        guard let l = out else { throw argumentError("no lines") }
        defer { lp_lines_close(l) }
        return try ImageTextLines(l)
    }

    /// The regions of ink on the page told apart as handwritten or printed, top to bottom: for example the margin
    /// notes and signatures on a scan. Drawn without annotations unless the page was loaded with them.
    /// - Parameters:
    ///   - resolution: pixels per page unit looked at (2 = 144 dpi); at most 4096 pixels a side.
    ///   - allPages: look at every page; when false only scanned pages are looked at (others have none).
    public func handwriting(resolution: Double = 2, allPages: Bool = false,
                            cancel: CancelToken? = nil) throws -> [WritingRegion] {
        var o = lp_handwriting_options()
        lp_handwriting_options_init(&o)
        o.resolution = resolution
        o.all_pages = allPages ? 1 : 0
        let page = try handle.get()
        var out: OpaquePointer?
        try withCancel(cancel) { c in
            o.cancel = c
            let status = lp_page_handwriting(page, &o, &out)
            o.cancel = nil
            try check(status)
        }
        guard let h = out else { throw argumentError("no regions") }
        defer { lp_handwriting_close(h) }
        return try (0..<max(0, lp_handwriting_count(h))).map { i in
            var r = lp_writing_region()
            lp_writing_region_init(&r)
            try check(lp_handwriting_get(h, i, &r))
            return WritingRegion(rect: PageRect(x0: r.x0, y0: r.y0, x1: r.x1, y1: r.y1), handwritten: r.handwritten != 0,
                                 confidence: r.confidence)
        }
    }

    /// `Text.snapInk` against the lines of text the page shows as drawn (`imageTextLines`): for scans without a text
    /// layer. `InkSnap.first` and `count` are word indices of `imageTextLines(resolution:)`; the quads run from the
    /// lowest descender to the tallest letter of the words covered.
    public func snapInkToImageText(_ points: [Float], options: InkSnapOptions = InkSnapOptions(), resolution: Double = 2,
                                   cancel: CancelToken? = nil) throws -> InkSnap? {
        var o = lp_lines_options()
        lp_lines_options_init(&o)
        o.resolution = resolution
        let page = try handle.get()
        var out: OpaquePointer?
        try withCancel(cancel) { c in
            o.cancel = c
            let status = lp_page_lines(page, &o, &out)
            o.cancel = nil
            try check(status)
        }
        guard let l = out else { throw argumentError("no lines") }
        defer { lp_lines_close(l) }
        return try snapStroke(points, options) { lp_snap_ink_lines(l, $0, $1, $2, $3) }
    }

    private func draw(params: inout lp_render_params, width: Int, height: Int, layers: Layers?,
                      display: DisplayProfile? = nil, cancel: CancelToken?) throws -> Bitmap {
        guard height > 0 else { throw argumentError("empty page") }
        let (bytes, overflow) = width.multipliedReportingOverflow(by: height)
        guard !overflow, bytes <= Int.max / 4, let cw = Int32(exactly: width), let ch = Int32(exactly: height) else {
            throw argumentError("bitmap too large")
        }
        let page = try handle.get()
        let layerState = try layers?.handle.get()
        let displayState = try display?.handle.get()
        var pixels = Data(count: bytes * 4)
        try withCancel(cancel) { c in
            params.cancel = c
            params.layers = layerState
            params.display = displayState
            let status = withExtendedLifetime((layers, display)) {
                pixels.withUnsafeMutableBytes { px -> lp_status in
                    var bm = lp_bitmap(pixels: px.baseAddress, width: cw, height: ch, stride: width * 4,
                                       format: LP_RGBA8_PREMULTIPLIED)
                    return lp_page_render(page, &params, &bm)
                }
            }
            params.cancel = nil
            params.layers = nil
            params.display = nil
            try check(status)
        }
        return Bitmap(width: width, height: height, pixels: pixels)
    }
}

#if canImport(CoreGraphics)
extension Bitmap {
    /// The bitmap as a CGImage in the sRGB colour space.
    public var cgImage: CGImage? {
        guard let provider = CGDataProvider(data: pixels as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: bytesPerRow,
                       space: space,
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }
}
#endif

extension ImageTextLines {
    /// The lines and words of text in grey pixels (0 black, 255 white), `width` x `height`, rows `stride` bytes
    /// apart, top to bottom. Coordinates in pixels from the top left, y down; the quads' bottom edge has the
    /// larger y.
    public init(grey: Data, width: Int, height: Int, stride: Int) throws {
        let w = try cInt(width, "width"), h = try cInt(height, "height")
        guard width > 0, height > 0, stride >= width else { throw argumentError("bad image size") }
        let (rows, o1) = stride.multipliedReportingOverflow(by: height - 1)
        let (need, o2) = rows.addingReportingOverflow(width)
        guard !o1, !o2, grey.count >= need else { throw argumentError("grey data too short") }
        var out: OpaquePointer?
        try grey.withUnsafeBytes { b in
            try check(lp_grey_lines(b.baseAddress!.assumingMemoryBound(to: UInt8.self), w, h, stride, &out))
        }
        guard let l = out else { throw argumentError("no lines") }
        defer { lp_lines_close(l) }
        try self.init(l)
    }

    init(_ l: OpaquePointer) throws {
        let lines = try (0..<lp_lines_count(l)).map { i -> Line in
            var r = lp_line()
            lp_line_init(&r)
            try check(lp_lines_get(l, i, &r))
            return Line(quad: Quad(r.quad), box: PageRect(x0: r.x0, y0: r.y0, x1: r.x1, y1: r.y1),
                        bx0: r.bx0, by0: r.by0, bx1: r.bx1, by1: r.by1, xHeight: r.x_height,
                        firstWord: Int(r.first_word), wordCount: Int(r.words))
        }
        let words = try (0..<lp_lines_word_count(l)).map { i -> Word in
            var r = lp_line_word()
            lp_line_word_init(&r)
            try check(lp_lines_get_word(l, i, &r))
            return Word(quad: Quad(r.quad), box: PageRect(x0: r.x0, y0: r.y0, x1: r.x1, y1: r.y1), line: Int(r.line))
        }
        self.init(lines: lines, words: words)
    }
}

func scanCropOptions(resolution: Double, minSize: Double, margin: Double) -> lp_scan_crop_options {
    var o = lp_scan_crop_options()
    lp_scan_crop_options_init(&o)
    o.resolution = resolution
    o.min_size = minSize
    o.margin = margin
    return o
}
