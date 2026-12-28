// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Tiles for a scrolling, zooming viewer.
import CLeyendaPDF
import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

/// Tiles for a scrolling, zooming viewer. The app lays the pages out (`setLayout`) and moves the camera; each
/// frame it tells the view what is visible (`update`), takes the tiles that are ready (`takeReady`), drops the
/// ones the view evicts (`takeEvicted`) and draws the list the view gives (`drawList`). The view renders on
/// its own threads, keeps a preview of every page, predicts from the motion, cancels work no longer wanted and
/// keeps memory within the budget.
///
/// Calls on a view are serialised, so it may be used from any thread; it is meant to be driven from the app's
/// drawing thread. The view keeps its document alive. It is released by `close()` or when it is
/// deinitialised; its render threads stop then.
public final class View: @unchecked Sendable {
    /// `ViewTile.level` of a page's preview.
    public static let previewLevel = Int(LP_VIEW_PREVIEW)
    /// Levels from this one on draw (level - exactLevel) / 65536 device pixels per layout unit (`ViewOptions.exactScale`).
    public static let exactLevel = Int(LP_VIEW_EXACT)

    /// The document the view shows.
    public let document: Document
    let handle: Handle
    private let lock = NSRecursiveLock()
    /// The layers of the last `setRender`, kept alive while the view renders with them.
    private var renderLayers: Layers?

    /// Creates a view of `document` with its render threads.
    /// - Parameter wake: called from a render thread when something is ready to take, for example to request
    ///   a frame. It must return quickly and must not call the view. The view keeps it until the view is
    ///   released, so it should not hold the view strongly.
    public init(document: Document, options: ViewOptions = ViewOptions(),
                wake: (@Sendable () -> Void)? = nil) throws {
        let doc = try document.handle.get()
        var o = lp_view_options()
        lp_view_options_init(&o)
        o.threads = try cInt(options.threads, "threads")
        o.tile_size = try cInt(options.tileSize, "tileSize")
        guard options.memoryBudget >= 0 else { throw argumentError("memoryBudget must not be negative") }
        o.memory_budget = options.memoryBudget
        o.preview_size = try cInt(options.previewSize, "previewSize")
        o.format = lp_pixel_format(rawValue: UInt32(options.pixelFormat.rawValue))
        o.annotations = Int32(options.annotations.rawValue)
        o.intent = Int32(options.intent.rawValue)
        o.disk_cache = Int32(options.diskCache.rawValue)
        o.exact_scale = options.exactScale ? 1 : 0
        let box = wake.map { Unmanaged.passRetained(WakeCallback($0)) }
        if let box {
            o.user = box.toOpaque()
            o.wake = { user in
                guard let user else { return }
                Unmanaged<WakeCallback>.fromOpaque(user).takeUnretainedValue().call()
            }
        }
        var out: OpaquePointer?
        let status = withExtendedLifetime(document) { lp_view_create(doc, &o, &out) }
        guard status == LP_OK, let view = out else {
            box?.release()
            try check(status)
            throw argumentError("the view was not created")
        }
        self.document = document
        // Destroys the view, then releases the wake callback.
        handle = Handle(view, kind: "view") { v in
            lp_view_destroy(v)
            box?.release()
        }
    }

    /// Stops the render threads and releases the view now rather than when it is deinitialised. Pixels handed
    /// out are freed. Further calls on it throw.
    public func close() {
        lock.lock()
        defer { lock.unlock() }
        handle.close()
        renderLayers = nil
    }

    /// Where each page lies, in layout units: the app's own space (for example points at zoom 1, y down).
    /// Page i fills `rects[i]` with its own rotation; pages from `rects.count` on are not shown. Tiles of pages
    /// whose rectangle changed size are evicted.
    public func setLayout(_ rects: [LayoutRect]) throws {
        let count = try cInt(rects.count, "rects.count")
        var flat: [Double] = []
        flat.reserveCapacity(rects.count * 4)
        for r in rects { flat += [r.x, r.y, r.width, r.height] }
        try locked { v in try check(lp_view_set_layout(v, flat, count)) }
    }

    /// Pages shown cropped: page i shows the region `boxes[i]` (page units, for example from
    /// `Document.scanCrops`) stretched to its layout rectangle, which should have the region's proportions; nil,
    /// and pages from `boxes.count` on, show their whole crop box. Tiles of pages whose region changed are
    /// evicted.
    public func setCrops(_ boxes: [PageRect?]) throws {
        let count = try cInt(boxes.count, "boxes.count")
        var flat: [Double] = []
        flat.reserveCapacity(boxes.count * 4)
        for b in boxes { flat += b.map { [$0.x0, $0.y0, $0.x1, $0.y1] } ?? [0, 0, 0, 0] }
        try locked { v in try check(lp_view_set_crops(v, flat, count)) }
    }

    /// How pages are drawn. A change evicts every tile.
    /// - Parameters:
    ///   - background: 0xAARRGGBB painted first; opaque white by default.
    ///   - thinLinesByCoverage: draw lines thinner than a pixel by their coverage instead of 1 pixel opaque.
    ///   - layers: which layers are shown; nil for the visibility of the view's intent. The view keeps the
    ///     layers alive and reads their state as it renders; they must not be closed while it uses them.
    ///   - look: night mode, paper tint, darker text, contrast and levels of grey. `ditherX` and `ditherY` are
    ///     set by the view for each tile.
    ///   - display: the colours converted for this display; nil for sRGB. The view keeps its own reference.
    public func setRender(background: UInt32 = 0xFFFF_FFFF, thinLinesByCoverage: Bool = false, layers: Layers? = nil,
                          look: RenderLook = RenderLook(), display: DisplayProfile? = nil) throws {
        var p = lp_render_params()
        lp_render_params_init(&p)
        p.background = background
        p.thin_lines = thinLinesByCoverage ? 1 : 0
        try look.apply(to: &p)
        let layerState = try layers?.handle.get()
        let displayState = try display?.handle.get()
        try locked { v in
            p.layers = layerState
            p.display = displayState
            try withExtendedLifetime(display) { try check(lp_view_set_render(v, &p)) }
            renderLayers = layers
        }
    }

    /// The visible area changed. It may be called every frame: an unchanged viewport costs little.
    public func update(_ viewport: Viewport) throws {
        var p = lp_viewport()
        lp_viewport_init(&p)
        p.x = viewport.x
        p.y = viewport.y
        p.width = viewport.width
        p.height = viewport.height
        p.scale = viewport.scale
        p.vx = viewport.velocityX
        p.vy = viewport.velocityY
        p.target_x = viewport.targetX
        p.target_y = viewport.targetY
        p.target_scale = viewport.targetScale
        p.flags = viewport.moving ? UInt32(LP_VIEWPORT_MOVING) : 0
        try locked { v in try check(lp_view_update(v, &p)) }
    }

    /// Takes up to `max` newly finished tiles with a copy of their pixels. Each tile is the app's to draw until
    /// `takeEvicted` returns its id, and counts against the memory budget until then; the view's own copy of
    /// the pixels is freed.
    public func takeReady(max: Int = .max) throws -> [ReadyTile] {
        var tiles: [ReadyTile] = []
        try takeReady(max: max) { tile, pixels in tiles.append(ReadyTile(tile: tile, pixels: Data(pixels))) }
        return tiles
    }

    /// Takes up to `max` newly finished tiles and passes each to `body` with its pixels: `pixelHeight` rows
    /// `bytesPerRow` bytes apart, in the tile's `format`. The pixels are valid only during `body` (to upload
    /// them to a texture, for example) and are freed after it returns or throws. Each tile is the app's to draw
    /// until `takeEvicted` returns its id, and counts against the memory budget until then.
    public func takeReady(max: Int = .max, _ body: (ViewTile, UnsafeRawBufferPointer) throws -> Void) throws {
        lock.lock()
        defer { lock.unlock() }
        _ = try handle.get()
        var taken = 0
        var t = lp_view_tile()
        // A body that closes the view ends the loop.
        while taken < max, let v = try? handle.get(), lp_view_take_ready(v, &t, 1) == 1 {
            taken += 1
            defer { if let v = try? handle.get() { lp_view_free_pixels(v, t.id) } }
            let size = t.pixels == nil ? 0 : t.stride * Int(t.pixel_height)
            try body(ViewTile(t), UnsafeRawBufferPointer(start: t.pixels, count: size))
        }
    }

    /// The ids of tiles the app must drop and never draw again.
    public func takeEvicted() throws -> [UInt64] {
        try locked { v in
            var ids: [UInt64] = []
            var buf = [UInt64](repeating: 0, count: 256)
            while true {
                let n = Int(lp_view_take_evicted(v, &buf, Int32(buf.count)))
                ids += buf.prefix(n)
                if n < buf.count { return ids }
            }
        }
    }

    /// What to draw for the last viewport, bottom to top: previews, a coarser complete level, then the sharp
    /// level once every visible tile of it has been taken (all at once, never a mix). Only taken tiles are
    /// listed.
    public func drawList() throws -> ViewDrawList {
        try locked { v in
            var state: UInt32 = 0
            var buf: [lp_view_draw] = []
            var n = Int(lp_view_draw_list(v, nil, 0, &state))
            while n > 0 {
                buf = [lp_view_draw](repeating: lp_view_draw(), count: n)
                let got = Int(lp_view_draw_list(v, &buf, Int32(n), &state))
                if got <= n {
                    buf.removeLast(n - got)
                    break
                }
                n = got
            }
            return ViewDrawList(
                items: buf.map { ViewDrawItem(id: $0.id, rect: LayoutRect(x: $0.x, y: $0.y, width: $0.width,
                                                                          height: $0.height)) },
                state: ViewState(rawValue: state))
        }
    }

    /// Counters of the view's work and memory.
    public func stats() throws -> ViewStats {
        try locked { v in
            var s = lp_view_stats()
            lp_view_stats_init(&s)
            lp_view_get_stats(v, &s)
            return ViewStats(s)
        }
    }

    /// Every tile and preview the view knows of, for a developer overlay that colours them by state: drawable
    /// and ready first, then rendering, then queued in priority order.
    public func tileInfos() throws -> [ViewTileInfo] {
        try locked { v in
            var n = Int(lp_view_tile_infos(v, nil, 0))
            while n > 0 {
                var buf = [lp_view_tile_info](repeating: lp_view_tile_info(), count: n)
                let got = Int(lp_view_tile_infos(v, &buf, Int32(n)))
                if got <= n { return buf.prefix(got).map(ViewTileInfo.init) }
                n = got
            }
            return []
        }
    }

    // MARK: - Private

    /// Runs body with the view's pointer, one call at a time.
    private func locked<R>(_ body: (OpaquePointer) throws -> R) throws -> R {
        lock.lock()
        defer { lock.unlock() }
        return try body(try handle.get())
    }
}

/// The wake callback of a view, passed to the C library as its user pointer.
final class WakeCallback {
    let call: @Sendable () -> Void

    init(_ call: @escaping @Sendable () -> Void) {
        self.call = call
    }
}

// MARK: - Values

/// The layout of tile pixels.
public enum PixelFormat: Int, Sendable {
    /// `.bgra8Premultiplied` on Apple platforms.
    case native = 0
    case rgba8Premultiplied = 1
    case bgra8Premultiplied = 2
    /// Straight alpha.
    case rgba8 = 3
    /// Straight alpha.
    case bgra8 = 4

    /// The format with `.native` replaced by the layout it stands for.
    public var resolved: PixelFormat {
        guard self == .native else { return self }
        #if canImport(Darwin)
        return .bgra8Premultiplied
        #else
        return .rgba8Premultiplied
        #endif
    }
}

/// What a view keeps in its context's disk cache (see `Context(diskCacheDirectory:)`), and reads back from it.
public struct ViewDiskCache: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Every page's preview.
    public static let previews = ViewDiskCache(rawValue: UInt32(LP_VIEW_DISK_PREVIEWS))
    /// The sharp tiles of the screen, so that a document opens again where it was left.
    public static let screen = ViewDiskCache(rawValue: UInt32(LP_VIEW_DISK_SCREEN))
}

/// Options for `View`.
public struct ViewOptions: Sendable, Equatable {
    /// Render threads; 0 for one less than the cores (at least 1).
    public var threads: Int
    /// Tile side in pixels, 16-4096.
    public var tileSize: Int
    /// Bytes of tile pixels the view and the app hold together; 0 for the default, 256 MB.
    public var memoryBudget: Int
    /// Long side of each page's preview in pixels, 0-4096; 0 for no previews.
    public var previewSize: Int
    public var pixelFormat: PixelFormat
    public var annotations: AnnotationFilter
    public var intent: Intent
    public var diskCache: ViewDiskCache
    /// At rest, the sharp tiles are drawn at the viewport's own scale (a level from `View.exactLevel` on), for
    /// screens that must get them pixel for pixel.
    public var exactScale: Bool

    public init(threads: Int = 0, tileSize: Int = 256, memoryBudget: Int = 256 << 20, previewSize: Int = 256,
                pixelFormat: PixelFormat = .native, annotations: AnnotationFilter = .all, intent: Intent = .view,
                diskCache: ViewDiskCache = [.previews, .screen], exactScale: Bool = false) {
        self.threads = threads
        self.tileSize = tileSize
        self.memoryBudget = memoryBudget
        self.previewSize = previewSize
        self.pixelFormat = pixelFormat
        self.annotations = annotations
        self.intent = intent
        self.diskCache = diskCache
        self.exactScale = exactScale
    }
}

/// A rectangle in a view's layout units: the top-left corner and the size.
public struct LayoutRect: Sendable, Equatable {
    public var x: Double, y: Double, width: Double, height: Double

    public init(x: Double, y: Double, width: Double, height: Double) {
        self.x = x
        self.y = y
        self.width = width
        self.height = height
    }

    public func intersects(_ other: LayoutRect) -> Bool {
        x < other.x + other.width && other.x < x + width && y < other.y + other.height && other.y < y + height
    }
}

/// The visible area of a view and its motion.
public struct Viewport: Sendable, Equatable {
    /// The visible area in layout units.
    public var x: Double, y: Double, width: Double, height: Double
    /// Device pixels per layout unit; positive.
    public var scale: Double
    /// Motion in layout units per second.
    public var velocityX: Double, velocityY: Double
    /// The centre where the motion will stop (the end of a fling, a page turn).
    public var targetX: Double, targetY: Double
    /// The scale the motion will stop at; 0 for no target.
    public var targetScale: Double
    /// A finger is down or the camera animates: sharp tiles wait for the target.
    public var moving: Bool

    public init(x: Double, y: Double, width: Double, height: Double, scale: Double = 1, velocityX: Double = 0,
                velocityY: Double = 0, targetX: Double = 0, targetY: Double = 0, targetScale: Double = 0,
                moving: Bool = false) {
        self.x = x
        self.y = y
        self.width = width
        self.height = height
        self.scale = scale
        self.velocityX = velocityX
        self.velocityY = velocityY
        self.targetX = targetX
        self.targetY = targetY
        self.targetScale = targetScale
        self.moving = moving
    }
}

/// A tile or preview handed out by `View.takeReady`.
public struct ViewTile: Sendable, Equatable {
    /// Names the tile until it is evicted; never 0.
    public var id: UInt64
    public var page: Int
    /// Level n draws 2^(n/2) device pixels per layout unit; `View.previewLevel` for a page's preview.
    public var level: Int
    /// The tile's column and row in its level.
    public var tx: Int, ty: Int
    /// Where the tile goes, in layout units, when it is taken. A page moved by `View.setLayout` keeps its
    /// tiles; `View.drawList()` gives their new places.
    public var rect: LayoutRect
    public var pixelWidth: Int
    public var pixelHeight: Int
    public var bytesPerRow: Int
    /// The layout of the pixels; never `.native`.
    public var format: PixelFormat

    /// The tile is a page's preview.
    public var isPreview: Bool { level == View.previewLevel }

    init(_ t: lp_view_tile) {
        id = t.id
        page = Int(t.page)
        level = Int(t.level)
        tx = Int(t.tx)
        ty = Int(t.ty)
        rect = LayoutRect(x: t.x, y: t.y, width: t.width, height: t.height)
        pixelWidth = Int(t.pixel_width)
        pixelHeight = Int(t.pixel_height)
        bytesPerRow = t.stride
        format = (PixelFormat(rawValue: Int(t.format.rawValue)) ?? .native).resolved
    }
}

/// A tile with a copy of its pixels: `pixelHeight` rows `bytesPerRow` bytes apart, in the tile's `format`.
public struct ReadyTile: Sendable, Equatable {
    public var tile: ViewTile
    public var pixels: Data

    public init(tile: ViewTile, pixels: Data) {
        self.tile = tile
        self.pixels = pixels
    }
}

#if canImport(CoreGraphics)
extension ReadyTile {
    /// The tile's pixels as a CGImage in the sRGB colour space.
    public var cgImage: CGImage? {
        let info: CGBitmapInfo
        switch tile.format {
        case .rgba8Premultiplied: info = CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue)
        case .rgba8: info = CGBitmapInfo(rawValue: CGImageAlphaInfo.last.rawValue)
        case .bgra8Premultiplied, .native:
            info = CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue).union(.byteOrder32Little)
        case .bgra8: info = CGBitmapInfo(rawValue: CGImageAlphaInfo.first.rawValue).union(.byteOrder32Little)
        }
        guard tile.pixelWidth > 0, tile.pixelHeight > 0, let provider = CGDataProvider(data: pixels as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
        return CGImage(width: tile.pixelWidth, height: tile.pixelHeight, bitsPerComponent: 8, bitsPerPixel: 32,
                       bytesPerRow: tile.bytesPerRow, space: space, bitmapInfo: info, provider: provider, decode: nil,
                       shouldInterpolate: true, intent: .defaultIntent)
    }
}

extension LayoutRect {
    public init(_ rect: CGRect) {
        self.init(x: Double(rect.minX), y: Double(rect.minY), width: Double(rect.width), height: Double(rect.height))
    }

    public var cgRect: CGRect { CGRect(x: x, y: y, width: width, height: height) }
}
#endif

/// The state of a view's draw list.
public struct ViewState: OptionSet, Sendable {
    public let rawValue: UInt32
    public init(rawValue: UInt32) { self.rawValue = rawValue }

    /// Every visible page shows sharp tiles at the viewport's scale (also when no page is visible).
    public static let complete = ViewState(rawValue: UInt32(LP_VIEW_COMPLETE))
    /// Tiles are being rendered or are queued.
    public static let busy = ViewState(rawValue: UInt32(LP_VIEW_BUSY))
}

/// An entry of a view's draw list: a taken tile and where it goes, in layout units.
public struct ViewDrawItem: Sendable, Equatable {
    public var id: UInt64
    public var rect: LayoutRect
}

/// What to draw for the last viewport, bottom to top (`View.drawList()`).
public struct ViewDrawList: Sendable, Equatable {
    public var items: [ViewDrawItem]
    public var state: ViewState

    public var isComplete: Bool { state.contains(.complete) }
    public var isBusy: Bool { state.contains(.busy) }
}

/// Counters of a view (`View.stats()`). Counts are since the view was created; times are in milliseconds.
public struct ViewStats: Sendable, Equatable {
    /// Tile jobs waiting and running.
    public var queued: Int, rendering: Int
    /// Tiles and previews the view or the app holds.
    public var tiles: Int, previews: Int
    /// Their pixels, as counted against the budget.
    public var bytes: Int
    /// Tiles and previews rendered.
    public var rendered: Int64
    /// Renders stopped because they were no longer wanted.
    public var cancelled: Int64
    /// Average render time of a tile.
    public var renderMs: Double
    /// The sharp level for the last viewport.
    public var level: Int
    /// Tiles and previews read from the disk cache.
    public var fromDisk: Int64
    /// Waiting jobs by priority: 0 screen, 1 zoom target, 2 ahead of the motion, 3 background previews.
    public var queuedByPriority: [Int]
    /// Waiting jobs the memory budget holds back.
    public var heldBack: Int
    /// The memory budget.
    public var budget: Int
    /// Tile pixels the view itself still holds (not yet freed for the app).
    public var pixelBytes: Int
    /// Render times over the last 256 renders.
    public var renderMsP95: Double, renderMsMax: Double
    /// Average render time of a preview.
    public var previewMs: Double
    /// Pages loaded to render tiles, and their average time.
    public var pageLoads: Int64
    public var pageLoadMs: Double
    /// Screen tiles wanted at each update, and how many were already there: the in-memory hit rate.
    public var screenWanted: Int64, screenPresent: Int64
    /// Disk cache lookups that found nothing usable.
    public var diskMisses: Int64
    /// Average time of a disk cache hit.
    public var diskReadMs: Double
    /// Bytes the context's disk cache uses (0 without one).
    public var diskUsage: UInt64
    /// Pixel bytes waiting to be written to the disk cache.
    public var diskPending: Int
    /// `View.update` calls.
    public var updates: Int64

    init(_ s: lp_view_stats) {
        queued = Int(s.queued)
        rendering = Int(s.rendering)
        tiles = Int(s.tiles)
        previews = Int(s.previews)
        bytes = s.bytes
        rendered = s.rendered
        cancelled = s.cancelled
        renderMs = s.render_ms
        level = Int(s.level)
        fromDisk = s.from_disk
        let q = s.queued_by_priority
        queuedByPriority = [Int(q.0), Int(q.1), Int(q.2), Int(q.3)]
        heldBack = Int(s.held_back)
        budget = s.budget
        pixelBytes = s.pixel_bytes
        renderMsP95 = s.render_ms_p95
        renderMsMax = s.render_ms_max
        previewMs = s.preview_ms
        pageLoads = s.page_loads
        pageLoadMs = s.page_load_ms
        screenWanted = s.screen_wanted
        screenPresent = s.screen_present
        diskMisses = s.disk_misses
        diskReadMs = s.disk_read_ms
        diskUsage = s.disk_usage
        diskPending = s.disk_pending
        updates = s.updates
    }
}

/// The state of a tile in `View.tileInfos()`.
public enum TileState: Int, Sendable {
    /// The app has taken it.
    case drawable = 0
    /// Finished, not taken yet.
    case ready = 1
    case rendering = 2
    case queued = 3
    /// Queued, but the memory budget holds it back.
    case heldBack = 4
}

/// A tile or preview the view knows of (`View.tileInfos()`).
public struct ViewTileInfo: Sendable, Equatable {
    public var page: Int
    /// As `ViewTile.level`.
    public var level: Int
    public var tx: Int, ty: Int
    /// Where it goes, in layout units.
    public var rect: LayoutRect
    /// nil for a state this version of the bindings does not know.
    public var state: TileState?
    /// 0-3 as in `ViewStats.queuedByPriority` for queued tiles; nil otherwise.
    public var priority: Int?
    /// Drawable or ready: read from the disk cache.
    public var fromDisk: Bool
    /// Drawable or ready: the time it took to render or read, in milliseconds.
    public var milliseconds: Double

    init(_ t: lp_view_tile_info) {
        page = Int(t.page)
        level = Int(t.level)
        tx = Int(t.tx)
        ty = Int(t.ty)
        rect = LayoutRect(x: t.x, y: t.y, width: t.width, height: t.height)
        state = TileState(rawValue: Int(t.state))
        priority = optionalIndex(t.priority)
        fromDisk = flag(t.from_disk)
        milliseconds = Double(t.ms)
    }
}
