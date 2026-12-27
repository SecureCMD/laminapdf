// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import XCTest
@testable import LeyendaPDF

final class ViewTests: XCTestCase {
    /// Three pages of 600 x 800 filled with red, green and blue.
    static let colours: [(r: UInt8, g: UInt8, b: UInt8)] = [(255, 0, 0), (0, 255, 0), (0, 0, 255)]
    static let pdf = TestPDF.pages(["1 0 0 rg 0 0 600 800 re f", "0 1 0 rg 0 0 600 800 re f", "0 0 1 rg 0 0 600 800 re f"])

    /// The pages at half size in one column, 20 layout units apart.
    static let layout = (0..<3).map { LayoutRect(x: 0, y: Double($0) * 420, width: 300, height: 400) }

    /// Tiles the test holds, as an app would.
    final class Screen {
        var tiles: [UInt64: ReadyTile] = [:]
        var evicted: Set<UInt64> = []
        var list = ViewDrawList(items: [], state: [])
    }

    /// Updates the view with `viewport` and takes tiles until the draw list is complete and the view idle.
    @discardableResult
    func settle(_ view: View, _ viewport: Viewport, screen: Screen = Screen(), timeout: TimeInterval = 20,
                file: StaticString = #filePath, line: UInt = #line) throws -> Screen {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            try view.update(viewport)
            for t in try view.takeReady() {
                XCTAssertNil(screen.tiles[t.tile.id], "a tile was handed out twice", file: file, line: line)
                screen.tiles[t.tile.id] = t
            }
            for id in try view.takeEvicted() {
                screen.tiles[id] = nil
                screen.evicted.insert(id)
            }
            screen.list = try view.drawList()
            if screen.list.isComplete && !screen.list.isBusy { return screen }
            Thread.sleep(forTimeInterval: 0.005)
        }
        XCTFail("the view did not settle: \(try view.stats())", file: file, line: line)
        return screen
    }

    func makeView(_ document: Document, options: ViewOptions = ViewOptions(tileSize: 128, previewSize: 64,
                                                                          pixelFormat: .rgba8Premultiplied),
                  wake: (@Sendable () -> Void)? = nil) throws -> View {
        let view = try View(document: document, options: options, wake: wake)
        try view.setLayout(Self.layout)
        return view
    }

    func testViewCrops() throws {
        let context = try Context()
        let document = try Document(context: context, data: Self.pdf)
        let view = try makeView(document)
        try view.setCrops([])
        try view.setCrops([PageRect(x0: 100, y0: 100, x1: 500, y1: 700), nil])
        try settle(view, Viewport(x: 0, y: 0, width: 300, height: 820, scale: 1))
    }

    func testViewSettles() throws {
        let context = try Context()
        let document = try Document(context: context, data: Self.pdf)
        let wakes = Counter()
        let view = try makeView(document) { wakes.increment() }
        // The first two pages are visible.
        let viewport = Viewport(x: 0, y: 0, width: 300, height: 820, scale: 1)
        let screen = try settle(view, viewport)
        XCTAssertGreaterThan(wakes.value, 0)

        let stats = try view.stats()
        var sharp: [Int: Double] = [:]  // page: area of its sharp tiles in the draw list
        for item in screen.list.items {
            let tile = try XCTUnwrap(screen.tiles[item.id], "the draw list names a tile that was not taken")
            XCTAssertFalse(screen.evicted.contains(item.id))
            XCTAssertEqual(item.rect, tile.tile.rect)
            let page = Self.layout[tile.tile.page]
            // Each tile lies within its page.
            XCTAssertGreaterThanOrEqual(item.rect.x, page.x - 1e-6)
            XCTAssertGreaterThanOrEqual(item.rect.y, page.y - 1e-6)
            XCTAssertLessThanOrEqual(item.rect.x + item.rect.width, page.x + page.width + 1e-6)
            XCTAssertLessThanOrEqual(item.rect.y + item.rect.height, page.y + page.height + 1e-6)
            if tile.tile.level == stats.level {
                sharp[tile.tile.page, default: 0] += item.rect.width * item.rect.height
            }
        }
        // The sharp level covers both visible pages, and nothing of the third.
        XCTAssertEqual(Set(sharp.keys), [0, 1])
        for (_, area) in sharp { XCTAssertEqual(area, 300 * 400, accuracy: 1e-3) }

        // Tiles carry their page's colour, in the requested format.
        for t in screen.tiles.values {
            let tile = t.tile
            XCTAssertNotEqual(tile.id, 0)
            XCTAssertEqual(tile.format, .rgba8Premultiplied)
            XCTAssertGreaterThan(tile.pixelWidth, 0)
            XCTAssertGreaterThan(tile.pixelHeight, 0)
            XCTAssertGreaterThanOrEqual(tile.bytesPerRow, tile.pixelWidth * 4)
            XCTAssertEqual(t.pixels.count, tile.bytesPerRow * tile.pixelHeight)
            if tile.isPreview {
                XCTAssertLessThanOrEqual(max(tile.pixelWidth, tile.pixelHeight), 64)
            } else {
                XCTAssertLessThanOrEqual(max(tile.pixelWidth, tile.pixelHeight), 128)
            }
            let i = (tile.pixelHeight / 2) * tile.bytesPerRow + (tile.pixelWidth / 2) * 4
            let c = Self.colours[tile.page]
            XCTAssertEqual([t.pixels[i], t.pixels[i + 1], t.pixels[i + 2], t.pixels[i + 3]], [c.r, c.g, c.b, 255],
                           "page \(tile.page) level \(tile.level)")
            #if canImport(CoreGraphics)
            XCTAssertNotNil(t.cgImage)
            #endif
        }

        // Every page has a preview, the third one included.
        XCTAssertEqual(Set(screen.tiles.values.filter { $0.tile.isPreview }.map { $0.tile.page }), [0, 1, 2])
    }

    func testTileInfosAndStats() throws {
        let context = try Context()
        let document = try Document(context: context, data: Self.pdf)
        let options = ViewOptions(threads: 2, tileSize: 128, memoryBudget: 64 << 20, previewSize: 64)
        let view = try makeView(document, options: options)
        let viewport = Viewport(x: 0, y: 0, width: 300, height: 400, scale: 2)
        var updates: Int64 = 0
        let screen = Screen()
        let deadline = Date().addingTimeInterval(20)
        repeat {
            try settle(view, viewport, screen: screen)
            updates = try view.stats().updates
        } while try view.tileInfos().contains(where: { $0.state != .drawable }) && Date() < deadline

        let stats = try view.stats()
        XCTAssertEqual(stats.updates, updates)
        XCTAssertEqual(stats.queued, 0)
        XCTAssertEqual(stats.rendering, 0)
        XCTAssertEqual(stats.queuedByPriority, [0, 0, 0, 0])
        XCTAssertEqual(stats.heldBack, 0)
        XCTAssertEqual(stats.previews, 3)
        XCTAssertEqual(stats.tiles + stats.previews, screen.tiles.count)
        XCTAssertGreaterThanOrEqual(stats.rendered, Int64(screen.tiles.count))
        XCTAssertGreaterThan(stats.bytes, 0)
        XCTAssertLessThanOrEqual(stats.bytes, stats.budget)
        XCTAssertEqual(stats.budget, 64 << 20)
        XCTAssertEqual(stats.pixelBytes, 0, "the pixels of taken tiles are freed")
        XCTAssertGreaterThan(stats.renderMs, 0)
        XCTAssertGreaterThanOrEqual(stats.renderMsMax, stats.renderMsP95)
        XCTAssertGreaterThan(stats.pageLoads, 0)
        XCTAssertGreaterThan(stats.screenWanted, 0)
        XCTAssertLessThanOrEqual(stats.screenPresent, stats.screenWanted)
        XCTAssertEqual(stats.fromDisk, 0)
        XCTAssertEqual(stats.diskUsage, 0)
        XCTAssertEqual(stats.diskPending, 0)

        // Every tile the view knows of is drawable, matches a tile taken and lies where that tile goes.
        let infos = try view.tileInfos()
        XCTAssertEqual(infos.count, screen.tiles.count)
        let byKey = Dictionary(uniqueKeysWithValues: screen.tiles.values.map {
            ("\($0.tile.page)/\($0.tile.level)/\($0.tile.tx)/\($0.tile.ty)", $0.tile)
        })
        for info in infos {
            XCTAssertEqual(info.state, .drawable)
            XCTAssertNil(info.priority)
            XCTAssertFalse(info.fromDisk)
            XCTAssertGreaterThanOrEqual(info.milliseconds, 0)
            let tile = try XCTUnwrap(byKey["\(info.page)/\(info.level)/\(info.tx)/\(info.ty)"])
            XCTAssertEqual(info.rect, tile.rect)
        }
        // On screen, the sharp level at scale 2 has tiles of the first page only.
        let sharp = infos.filter {
            $0.level == stats.level && $0.rect.intersects(LayoutRect(x: 0, y: 0, width: 300, height: 400))
        }
        XCTAssertFalse(sharp.isEmpty)
        XCTAssertTrue(sharp.allSatisfy { $0.page == 0 })
        XCTAssertEqual(sharp.reduce(0) { $0 + $1.rect.width * $1.rect.height }, 300 * 400, accuracy: 1e-3)
        // 2^(level/2) device pixels per layout unit: about the viewport's scale.
        let tile = try XCTUnwrap(byKey.values.first { $0.level == stats.level })
        let pixelsPerUnit = Double(tile.pixelWidth) / tile.rect.width
        XCTAssertEqual(pixelsPerUnit, pow(2, Double(stats.level) / 2), accuracy: 0.05)
    }

    func testEviction() throws {
        let context = try Context()
        let document = try Document(context: context, data: Self.pdf)
        let view = try makeView(document)
        let viewport = Viewport(x: 0, y: 0, width: 300, height: 820, scale: 1)
        let screen = try settle(view, viewport)
        let page0 = Set(screen.tiles.values.filter { $0.tile.page == 0 }.map { $0.tile.id })
        XCTAssertFalse(page0.isEmpty)

        // A page whose size changes loses its tiles; a page that moves keeps them.
        var layout = Self.layout
        layout[0].width = 280
        layout[1].x = 10
        try view.setLayout(layout)
        let evicted = Set(try view.takeEvicted())
        XCTAssertEqual(evicted, page0)
        for id in evicted { screen.tiles[id] = nil }
        try settle(view, viewport, screen: screen)
        // The draw list gives the tiles' new places.
        let moved = screen.list.items.filter { screen.tiles[$0.id]?.tile.page == 1 }
        XCTAssertFalse(moved.isEmpty)
        XCTAssertTrue(moved.allSatisfy { $0.rect.x >= 10 })
        XCTAssertTrue(screen.tiles.values.contains { $0.tile.page == 1 && $0.tile.rect.x < 10 },
                      "tiles of the moved page were kept")

        // A change of how pages are drawn evicts every tile.
        let held = Set(screen.tiles.keys)
        try view.setRender(background: 0xFF00_0000, look: RenderLook(look: .night))
        XCTAssertEqual(Set(try view.takeEvicted()), held)
        XCTAssertTrue(try view.drawList().items.isEmpty)
    }

    func testTakeReadyWithBuffer() throws {
        let context = try Context()
        let document = try Document(context: context, data: Self.pdf)
        let view = try View(document: document, options: ViewOptions(tileSize: 64, previewSize: 0))
        try view.setLayout(Self.layout)
        try view.update(Viewport(x: 0, y: 0, width: 300, height: 400))
        var tiles: [ViewTile] = []
        let deadline = Date().addingTimeInterval(20)
        var list = try view.drawList()
        while !(list.isComplete && !list.isBusy) && Date() < deadline {
            try view.takeReady(max: 1) { tile, pixels in
                XCTAssertEqual(tile.format, .bgra8Premultiplied)  // the native format
                XCTAssertEqual(pixels.count, tile.bytesPerRow * tile.pixelHeight)
                let i = (tile.pixelHeight / 2) * tile.bytesPerRow + (tile.pixelWidth / 2) * 4
                let c = Self.colours[tile.page]
                XCTAssertEqual([pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3]], [c.b, c.g, c.r, 255])
                tiles.append(tile)
            }
            Thread.sleep(forTimeInterval: 0.005)
            list = try view.drawList()
        }
        XCTAssertTrue(list.isComplete)
        XCTAssertFalse(tiles.isEmpty)
        XCTAssertFalse(tiles.contains { $0.isPreview })
        XCTAssertEqual(try view.stats().pixelBytes, 0)

        // An error thrown by the body ends the call; the tile it was given stays taken.
        struct Stop: Error {}
        try view.setLayout([LayoutRect(x: 0, y: 0, width: 200, height: 300)])
        try view.update(Viewport(x: 0, y: 0, width: 200, height: 300))
        var calls = 0
        while calls == 0 && Date() < deadline {
            do {
                try view.takeReady { _, _ in
                    calls += 1
                    throw Stop()
                }
            } catch is Stop {}
            Thread.sleep(forTimeInterval: 0.005)
        }
        XCTAssertEqual(calls, 1)
    }

    func testViewLifetime() throws {
        var context: Context? = try Context()
        var document: Document? = try Document(context: context!, data: Self.pdf)
        let view = try makeView(document!)
        // The view keeps the document (and its context) alive.
        document?.close()
        document = nil
        context?.close()
        context = nil
        try settle(view, Viewport(x: 0, y: 0, width: 300, height: 400))
        XCTAssertGreaterThan(try view.stats().tiles, 0)

        view.close()
        XCTAssertThrowsError(try view.update(Viewport(x: 0, y: 0, width: 1, height: 1)))
        XCTAssertThrowsError(try view.drawList())
        view.close()

        // Invalid options and arguments.
        let doc = try Document(context: try Context(), data: Self.pdf)
        for options in [ViewOptions(tileSize: 8), ViewOptions(previewSize: -1), ViewOptions(memoryBudget: -1)] {
            XCTAssertThrowsError(try View(document: doc, options: options)) {
                XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
            }
        }
        let v = try View(document: doc)
        XCTAssertThrowsError(try v.update(Viewport(x: 0, y: 0, width: 10, height: 10, scale: 0)))
        // No viewport yet: nothing to draw.
        XCTAssertEqual(try v.drawList().items, [])
        doc.close()
        XCTAssertThrowsError(try View(document: doc))
    }

    func testViewRendersWithLayers() throws {
        let context = try Context()
        let document = try Document(context: context, data: Self.pdf)
        let layers = try document.layers()
        let view = try makeView(document)
        try view.setRender(layers: layers)
        let screen = try settle(view, Viewport(x: 0, y: 0, width: 300, height: 400))
        XCTAssertFalse(screen.list.items.isEmpty)
        try view.setRender()
        layers.close()
        try settle(view, Viewport(x: 0, y: 0, width: 300, height: 400))
    }

    // MARK: - Disk cache

    func testDiskCache() throws {
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-swift-cache-\(UUID().uuidString)")
        defer { try? FileManager.default.removeItem(at: dir) }
        let context = try Context(diskCacheDirectory: dir.path, diskCacheLimit: 64 << 20)
        XCTAssertEqual(try context.diskCacheUsage, 0)
        let viewport = Viewport(x: 0, y: 0, width: 300, height: 820)

        let document = try Document(context: context, data: Self.pdf)
        let first = try makeView(document)
        try settle(first, viewport)
        XCTAssertEqual(try first.stats().fromDisk, 0)
        first.close()
        XCTAssertGreaterThan(try context.diskCacheUsage, 0)
        var isDirectory: ObjCBool = false
        XCTAssertTrue(FileManager.default.fileExists(atPath: dir.path, isDirectory: &isDirectory))
        XCTAssertTrue(isDirectory.boolValue)

        // A second view of the same file reads from the cache.
        let again = try Document(context: context, data: Self.pdf)
        let second = try makeView(again)
        try settle(second, viewport)
        let stats = try second.stats()
        XCTAssertGreaterThan(stats.fromDisk, 0)
        XCTAssertGreaterThan(stats.diskUsage, 0)
        XCTAssertTrue(try second.tileInfos().contains { $0.fromDisk })
        second.close()

        try context.clearDiskCache()
        XCTAssertEqual(try context.diskCacheUsage, 0)

        // A view that keeps nothing on disk.
        let third = try makeView(again, options: ViewOptions(tileSize: 128, previewSize: 64, diskCache: []))
        try settle(third, viewport)
        XCTAssertEqual(try third.stats().fromDisk, 0)
        third.close()
        XCTAssertEqual(try context.diskCacheUsage, 0)
    }

    func testNoDiskCache() throws {
        let context = try Context()
        XCTAssertEqual(try context.diskCacheUsage, 0)
        XCTAssertThrowsError(try context.clearDiskCache()) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .unsupported)
        }
        context.close()
        XCTAssertThrowsError(try context.diskCacheUsage)
    }

    // MARK: - Document

    func testViewerPreferences() throws {
        let context = try Context()
        let plain = try Document(context: context, data: Self.pdf)
        XCTAssertEqual(try plain.viewerPreferences(), ViewerPreferences())

        let pdf = TestPDF.pages(["0 0 1 rg 0 0 600 800 re f"], catalog:
            "/PageLayout /TwoColumnRight /PageMode /UseOutlines /ViewerPreferences << /Direction /R2L "
            + "/DisplayDocTitle true /FitWindow true /HideToolbar true /HideMenubar false /HideWindowUI true >>")
        let prefs = try Document(context: context, data: pdf).viewerPreferences()
        XCTAssertEqual(prefs, ViewerPreferences(rightToLeft: true, pageLayout: .twoColumnRight, pageMode: .outlines,
                                                displayTitle: true, fitWindow: true, hideToolbar: true,
                                                hideMenubar: false, hideWindowUI: true))

        let other = TestPDF.pages(["0 0 1 rg 0 0 600 800 re f"], catalog: "/PageLayout /SinglePage /PageMode /FullScreen")
        let p2 = try Document(context: context, data: other).viewerPreferences()
        XCTAssertEqual(p2.pageLayout, .singlePage)
        XCTAssertEqual(p2.pageMode, .fullScreen)
        XCTAssertFalse(p2.rightToLeft)
    }

    func testFileState() throws {
        let context = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-swift-\(UUID().uuidString).pdf")
        try Self.pdf.write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }

        let document = try Document(context: context, url: url)
        XCTAssertEqual(try document.fileState(), .unchanged)
        let handle = try FileHandle(forWritingTo: url)
        try handle.seekToEnd()
        try handle.write(contentsOf: Data("% appended\n".utf8))
        try handle.close()
        XCTAssertEqual(try document.fileState(), .changed)
        try FileManager.default.removeItem(at: url)
        XCTAssertEqual(try document.fileState(), .missing)

        XCTAssertEqual(try Document(context: context, data: Self.pdf).fileState(), .unknown)
        document.close()
        XCTAssertThrowsError(try document.fileState())
    }
}

/// A counter incremented from any thread.
final class Counter: @unchecked Sendable {
    private let lock = NSLock()
    private var count = 0

    func increment() {
        lock.lock()
        count += 1
        lock.unlock()
    }

    var value: Int {
        lock.lock()
        defer { lock.unlock() }
        return count
    }
}
