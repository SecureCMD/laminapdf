// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import XCTest
@testable import LeyendaPDF
#if canImport(ImageIO)
import ImageIO
#endif
#if canImport(Vision)
import CoreGraphics
import CoreText
#endif

final class LeyendaPDFTests: XCTestCase {
    var context: Context!
    var document: Document!

    override func setUpWithError() throws {
        context = try Context()
        document = try Document(context: context, data: TestPDF.twoPages())
    }

    override func tearDown() {
        document = nil
        context = nil
    }

    /// Asserts that body throws a LeyendaError with the given status and a message.
    func assertThrows<T>(_ status: LeyendaError.Status, file: StaticString = #filePath, line: UInt = #line,
                         _ body: () throws -> T) {
        XCTAssertThrowsError(try body(), file: file, line: line) { error in
            guard let e = error as? LeyendaError else {
                return XCTFail("not a LeyendaError: \(error)", file: file, line: line)
            }
            XCTAssertEqual(e.status, status, "\(e)", file: file, line: line)
            XCTAssertFalse(e.message.isEmpty, file: file, line: line)
        }
    }

    // MARK: - Library and context

    func testVersion() {
        XCTAssertEqual(Leyenda.versionNumber, Leyenda.headerVersionNumber)
        let n = Leyenda.versionNumber
        XCTAssertEqual(Leyenda.version, "\(n >> 16).\((n >> 8) & 0xff).\(n & 0xff)")
    }

    func testContextOptions() throws {
        let ctx = try Context(threads: 2, fontDirectory: nil, cacheBudget: 1 << 20)
        let doc = try Document(context: ctx, data: TestPDF.twoPages())
        _ = try doc.page(0).render(width: 100)
        try ctx.trim(to: 0)
        ctx.close()
        // The document keeps the context alive.
        XCTAssertEqual(try doc.info().pageCount, 2)
        assertThrows(.argument) { try Document(context: ctx, data: TestPDF.twoPages()) }
        assertThrows(.argument) { try Context(cacheBudget: -1) }
    }

    // MARK: - Opening

    func testOpenFromPathAndURL() throws {
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-swift-\(UUID().uuidString).pdf")
        try TestPDF.twoPages().write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }
        let byURL = try Document(context: context, url: url)
        let byPath = try Document(context: context, path: url.path)
        XCTAssertEqual(try byURL.info().pageCount, 2)
        XCTAssertEqual(try byURL.fingerprint(), try byPath.fingerprint())
        XCTAssertEqual(try byURL.fingerprint(), try document.fingerprint())
        assertThrows(.argument) { try Document(context: context, url: URL(string: "https://example.com/a.pdf")!) }
    }

    func testOpenErrors() {
        assertThrows(.io) { try Document(context: context, path: "/nonexistent/leyenda/missing.pdf") }
        assertThrows(.format) { try Document(context: context, data: Data("not a PDF at all".utf8)) }
        assertThrows(.format) { try Document(context: context, data: Data()) }
    }

    func testPasswords() throws {
        assertThrows(.password) { try Document(context: context, data: TestPDF.encrypted) }
        assertThrows(.password) { try Document(context: context, data: TestPDF.encrypted, password: "wrong") }
        for password in ["user", "owner"] {
            let doc = try Document(context: context, data: TestPDF.encrypted, password: password)
            let info = try doc.info()
            XCTAssertTrue(info.encrypted)
            XCTAssertNotEqual(info.permissions, -1)
            XCTAssertEqual(info.pageCount, 1)
        }
    }

    // MARK: - Document

    func testInfo() throws {
        try document.completePages()
        let info = try document.info()
        XCTAssertEqual(info.pageCount, 2)
        XCTAssertTrue(info.pagesComplete)
        XCTAssertFalse(info.encrypted)
        XCTAssertFalse(info.repaired)
        XCTAssertEqual(info.permissions, -1)
        XCTAssertEqual(info.pdfVersion, 1.7)
        XCTAssertEqual(try document.pageCount, 2)
    }

    func testMetadata() throws {
        XCTAssertEqual(try document.metadata("Title"), "Test manual")
        XCTAssertEqual(try document.metadata("Author"), "Leyenda")
        XCTAssertNil(try document.metadata("Keywords"))
        XCTAssertEqual(try document.xmp(), "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">leyenda</x:xmpmeta>")
        let other = try Document(context: context, data: TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
        ]))
        XCTAssertNil(try other.xmp())
        XCTAssertNil(try other.pageLabel(0))
        XCTAssertNotEqual(try other.fingerprint(), try document.fingerprint())
    }

    func testFingerprint() throws {
        let f = try document.fingerprint()
        XCTAssertEqual(f.count, 64)
        XCTAssertTrue(f.allSatisfy { $0.isHexDigit })
        XCTAssertEqual(f, try Document(context: context, data: TestPDF.twoPages()).fingerprint())
    }

    func testPageLabels() throws {
        XCTAssertEqual(try document.pageLabel(0), "i")
        XCTAssertEqual(try document.pageLabel(1), "A-3")
    }

    func testPageBox() throws {
        let b0 = try document.pageBox(0)
        XCTAssertEqual(b0, PageBox(x0: 0, y0: 0, x1: 300, y1: 200, rotate: 0))
        XCTAssertEqual(b0.width, 300)
        XCTAssertEqual(b0.height, 200)
        XCTAssertEqual(try document.pageBox(1).rotate, 90)
        assertThrows(.argument) { try document.pageBox(2) }
        assertThrows(.argument) { try document.pageBox(-1) }
    }

    func testThumbnails() throws {
        // Page 0 stores a 2 x 1 thumbnail (red, blue), page 1 none, page 2 a thumbnail without data.
        let pdf = TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 3 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 6 0 R >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 7 0 R >>",
            TestPDF.stream("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /ASCIIHexDecode",
                           "FF00000000FF>"),
            TestPDF.stream("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8", ""),
        ])
        let doc = try Document(context: context, data: pdf)
        let size = try XCTUnwrap(try doc.thumbnailSize(0))
        XCTAssertEqual(size.width, 2)
        XCTAssertEqual(size.height, 1)
        XCTAssertNil(try doc.thumbnailSize(1))
        assertThrows(.argument) { try doc.thumbnailSize(3) }

        let bm = try XCTUnwrap(try doc.thumbnail(0, width: 2, height: 1))
        XCTAssertEqual(bm.width, 2)
        XCTAssertEqual(bm.height, 1)
        XCTAssertEqual(bm.pixels, Data([255, 0, 0, 255, 0, 0, 255, 255]))
        XCTAssertEqual(try doc.thumbnail(0, width: 1)?.pixels, Data([128, 0, 128, 255]))  // reduced: the average

        // The height keeps the stored proportions by default.
        XCTAssertEqual(try doc.thumbnail(0, width: 2)?.height, 1)
        XCTAssertEqual(try doc.thumbnail(0, width: 40)?.height, 20)
        XCTAssertEqual(try doc.thumbnail(0, width: 3)?.height, 2)
        XCTAssertEqual(try doc.thumbnail(0, width: 40, height: 7)?.height, 7)

        XCTAssertNil(try doc.thumbnail(1, width: 10))
        assertThrows(.format) { try doc.thumbnail(2, width: 10) }
        assertThrows(.argument) { try doc.thumbnail(0, width: 0) }
        assertThrows(.argument) { try doc.thumbnail(0, width: 2, height: 0) }
        assertThrows(.argument) { try doc.thumbnail(3, width: 2) }
    }

    func testOutline() throws {
        let items = try document.outline()
        XCTAssertEqual(items.count, 2)
        XCTAssertEqual(items.map(\.title), ["Gears", "Website"])
        XCTAssertEqual(items.map(\.depth), [0, 0])
        XCTAssertEqual(items.map(\.parent), [nil, nil])
        XCTAssertEqual(items.map(\.page), [1, nil])
        XCTAssertEqual(items.map(\.uri), [nil, "https://example.com/"])
        XCTAssertEqual(items[0].action?.kind, .goTo)
        XCTAssertEqual(items[0].action?.fit, .fit)
        XCTAssertEqual(items[1].action?.kind, .uri)
        XCTAssertEqual(items[1].action?.uri, "https://example.com/")
    }

    func testSearch() throws {
        let hits = try document.search("widget")
        XCTAssertEqual(hits.map(\.page), [0, 0, 1])
        for h in hits {
            XCTAssertEqual(h.matchCount, 6)
            let r = try XCTUnwrap(h.snippetMatch)
            XCTAssertEqual(h.snippet[r], "widget")
            let text = try document.page(h.page).text()
            XCTAssertEqual(try text.string(h.matchIndex..<h.matchIndex + h.matchCount), "widget")
        }
        XCTAssertEqual(try document.search("widget", firstPage: 1).map(\.page), [1])
        XCTAssertEqual(try document.search("widget", firstPage: 0, lastPage: 0).count, 2)
        XCTAssertEqual(try document.search("WIDGET", options: SearchOptions(matchCase: true)).count, 0)
        XCTAssertEqual(try document.search("WIDGET").count, 3)
        XCTAssertEqual(try document.search("absent").count, 0)
        XCTAssertEqual(try document.search("widget", firstPage: 5).count, 0)
    }

    func testChunks() throws {
        let blocks = try document.chunks()
        XCTAssertFalse(blocks.isEmpty)
        XCTAssertTrue(blocks.contains { $0.text.contains("turns the crank") && $0.firstPage == 0 })
        XCTAssertTrue(blocks.allSatisfy { $0.kind != nil })
        let sections = try document.chunks(options: ChunkOptions(mode: .sections, markdown: true))
        XCTAssertFalse(sections.isEmpty)
        XCTAssertTrue(sections.allSatisfy { $0.kind == nil })
        XCTAssertTrue(sections.contains { $0.text.contains("Gears mesh") && $0.lastPage == 1 })
        let page2 = try document.chunks(firstPage: 1, lastPage: 1)
        XCTAssertTrue(page2.allSatisfy { $0.firstPage == 1 })
        XCTAssertTrue(try document.chunks(options: ChunkOptions(maxChars: 10)).contains { $0.continued })
    }

    func testClose() throws {
        let page = try document.page(0)
        document.close()
        document.close()  // a second close does nothing
        assertThrows(.argument) { try document.info() }
        assertThrows(.argument) { try document.page(0) }
        // The page keeps the document alive, and the text keeps it alive after the page is closed.
        let text = try page.text()
        XCTAssertEqual(try page.render(width: 30).height, 20)
        page.close()
        assertThrows(.argument) { try page.render(width: 30) }
        XCTAssertTrue(try text.string().contains("crank"))
        text.close()
        assertThrows(.argument) { try text.count }
    }

    // MARK: - Pages

    func testPageLoadErrors() throws {
        assertThrows(.argument) { try document.page(2) }
        assertThrows(.argument) { try document.page(-1) }
        assertThrows(.argument) { try document.page(Int(Int32.max) + 1) }
        let noText = try document.page(0, text: false)
        assertThrows(.unsupported) { try noText.text() }
        _ = try document.page(0, annotations: .none).render(width: 10)
    }

    func testRender() throws {
        let page = try document.page(0)
        XCTAssertEqual(page.box, try document.pageBox(0))
        let bm = try page.render(width: 300)
        XCTAssertEqual(bm.width, 300)
        XCTAssertEqual(bm.height, 200)
        XCTAssertEqual(bm.pixels.count, 300 * 200 * 4)
        // The red square at x 250..290, y 20..60 in page units; y grows downward in the bitmap.
        let red = bm.pixel(x: 270, y: 160)
        XCTAssertEqual(red.r, 255); XCTAssertEqual(red.g, 0); XCTAssertEqual(red.b, 0); XCTAssertEqual(red.a, 255)
        let white = bm.pixel(x: 200, y: 10)
        XCTAssertEqual(white.r, 255); XCTAssertEqual(white.g, 255); XCTAssertEqual(white.b, 255)
        let small = try page.render(width: 150, threads: 1)
        XCTAssertEqual(small.height, 100)
        let blue = try page.render(width: 30, background: 0xFF00_00FF).pixel(x: 1, y: 1)
        XCTAssertEqual(blue.r, 0); XCTAssertEqual(blue.b, 255)
        // The second page is rotated by 90 degrees.
        let rotated = try document.page(1).render(width: 200)
        XCTAssertEqual(rotated.height, 300)
        assertThrows(.argument) { try page.render(width: 0) }
    }

    func testRenderRegion() throws {
        let page = try document.page(0)
        let bm = try page.renderRegion(x0: 250, y0: 20, x1: 290, y1: 60, width: 80)
        XCTAssertEqual(bm.width, 80)
        XCTAssertEqual(bm.height, 80)
        let p = bm.pixel(x: 40, y: 40)
        XCTAssertEqual(p.r, 255); XCTAssertEqual(p.g, 0); XCTAssertEqual(p.b, 0)
        let wide = try page.renderRegion(x0: 0, y0: 0, x1: 300, y1: 100, width: 300)
        XCTAssertEqual(wide.height, 100)
        assertThrows(.argument) { try page.renderRegion(x0: 10, y0: 10, x1: 10, y1: 50, width: 80) }
    }

    func testScanCrop() throws {
        let page = try document.page(0)
        let b = page.box
        let crop = try page.scanCrop()
        XCTAssertTrue(crop.x1 > crop.x0 && crop.y1 > crop.y0)
        XCTAssertTrue(crop.x0 >= b.x0 && crop.y0 >= b.y0 && crop.x1 <= b.x1 && crop.y1 <= b.y1, "\(crop)")
        assertThrows(.argument) { try page.scanCrop(margin: -1) }
        let crops = try document.scanCrops(first: 0, count: 1)
        XCTAssertEqual(crops.count, 1)
        XCTAssertTrue(crops[0].width > 0 && crops[0].height > 0)
        assertThrows(.argument) { try document.scanCrops(first: 0, count: 0) }
        assertThrows(.argument) { try document.scanCrops(first: 1, count: 5) }
    }

    struct FakeRecognizer: TextRecognizer {
        var name = "Fake"
        var version: String? = "1.0"
        var failure: Error?
        func recognize(_ image: Bitmap, languages: String?, cancel: CancelToken?) throws -> [OCRWord] {
            if let failure { throw failure }
            XCTAssertEqual(image.width, 300); XCTAssertEqual(image.height, 200); XCTAssertEqual(languages, "en")
            func word(_ text: String, _ x0: Double, _ x1: Double) -> OCRWord {
                OCRWord(text: text, quad: Quad(x0: x0, y0: 170, x1: x1, y1: 170, x2: x1, y2: 185, x3: x0, y3: 185),
                        confidence: 0.9)
            }
            return [word("Zebra", 10, 60), word("Quokka", 70, 130)]
        }
    }

    func testOCR() throws {
        let fake = FakeRecognizer()
        XCTAssertNil(try document.ocrInfo(0))
        let done = try document.ocr(first: 0, count: 1, recognizer: fake, resolution: 1, languages: "en", pages: .all)
        XCTAssertEqual(done, 1)
        let text = try document.page(0).text().string()
        XCTAssertTrue(text.contains("Zebra") && text.contains("Quokka"), text)
        let info = try XCTUnwrap(try document.ocrInfo(0))
        XCTAssertEqual(info.provider, "Fake"); XCTAssertEqual(info.version, "1.0"); XCTAssertEqual(info.words, 2)
        XCTAssertEqual(info.languages, "en"); XCTAssertFalse(info.deterministic)
        try document.removeOCR(0)
        XCTAssertNil(try document.ocrInfo(0))

        struct Failure: Error {}
        XCTAssertThrowsError(try document.ocr(first: 0, count: 1, recognizer: FakeRecognizer(failure: Failure()),
                                              resolution: 1, languages: "en", pages: .all)) { XCTAssertTrue($0 is Failure) }
        assertThrows(.unsupported) {
            try document.ocr(first: 0, count: 1,
                             recognizer: FakeRecognizer(failure: LeyendaError(status: .unsupported, message: "no")),
                             resolution: 1, pages: .all)
        }
        XCTAssertNil(try document.ocrInfo(0))
        assertThrows(.argument) { try document.ocr(first: 0, count: 1, recognizer: FakeRecognizer(name: ""), pages: .all) }
    }

#if canImport(Vision)
    func testVisionRecognizer() throws {
        // A scanned page: an image of 1200 x 400 grey pixels over 300 x 100 points.
        let w = 1200, h = 400
        let ctx = try XCTUnwrap(CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: w,
                                          space: CGColorSpaceCreateDeviceGray(),
                                          bitmapInfo: CGImageAlphaInfo.none.rawValue))
        ctx.setFillColor(gray: 1, alpha: 1)
        ctx.fill(CGRect(x: 0, y: 0, width: w, height: h))
        ctx.setFillColor(gray: 0, alpha: 1)
        let font = CTFontCreateWithName("Helvetica" as CFString, 80, nil)
        let line = CTLineCreateWithAttributedString(NSAttributedString(string: "Introduction to widgets", attributes: [
            NSAttributedString.Key(kCTFontAttributeName as String): font,
            NSAttributedString.Key(kCTForegroundColorFromContextAttributeName as String): true,
        ]))
        ctx.textPosition = CGPoint(x: 40, y: 160)
        CTLineDraw(line, ctx)
        let pixels = UnsafeBufferPointer(start: ctx.data!.assumingMemoryBound(to: UInt8.self), count: w * h)
        let hex = pixels.map { String(format: "%02x", $0) }.joined() + ">"
        let doc = try Document(context: context, data: TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 100] /Contents 4 0 R "
                + "/Resources << /XObject << /Im0 5 0 R >> >> >>",
            TestPDF.stream("", "q 300 0 0 100 0 0 cm /Im0 Do Q"),
            TestPDF.stream("/Type /XObject /Subtype /Image /Width \(w) /Height \(h) /ColorSpace /DeviceGray "
                + "/BitsPerComponent 8 /Filter /ASCIIHexDecode", hex),
        ]))

        final class Recording: TextRecognizer {
            let inner = VisionRecognizer()
            var words: [OCRWord] = []
            var scale = 0.0
            var name: String { inner.name }
            var version: String? { inner.version }
            func recognize(_ image: Bitmap, languages: String?, cancel: CancelToken?) throws -> [OCRWord] {
                scale = Double(image.width) / 300
                words = try inner.recognize(image, languages: languages, cancel: cancel)
                return words
            }
        }
        let recording = Recording()
        XCTAssertEqual(try doc.ocr(first: 0, count: 1, recognizer: recording, languages: "en-US"), 1)
        if recording.words.isEmpty { throw XCTSkip("Vision found no words") }
        let info = try XCTUnwrap(try doc.ocrInfo(0))
        XCTAssertEqual(info.provider, "Apple Vision"); XCTAssertEqual(info.words, recording.words.count)
        XCTAssertTrue(try doc.page(0).text().string().lowercased().contains("introduction"))
        // "Introduction" lies where the image shows it: image pixels (y down) back to page units.
        let word = try XCTUnwrap(recording.words.first { $0.text.lowercased().hasPrefix("introduction") },
                                 "\(recording.words.map(\.text))")
        let q = word.quad, s = recording.scale
        let cx = (q.x0 + q.x1 + q.x2 + q.x3) / 4 / s, cy = 100 - (q.y0 + q.y1 + q.y2 + q.y3) / 4 / s
        let bounds = CTLineGetBoundsWithOptions(line, [])
        let end = Double(CTLineGetOffsetForStringIndex(line, 12, nil))
        let x0 = 40 / 4.0, x1 = (40 + end) / 4, y0 = (160 + Double(bounds.minY)) / 4, y1 = (160 + Double(bounds.maxY)) / 4
        XCTAssertTrue(cx > x0 && cx < x1 && cy > y0 && cy < y1, "\(word) at \(cx), \(cy) not in \(x0) \(y0) \(x1) \(y1)")
        XCTAssertLessThan(q.y0, q.y3)  // top above bottom in the image
    }
#endif

    func testCleanScan() throws {
        let page = try document.page(0)
        XCTAssertEqual(try page.scanSkew, 0)
        XCTAssertEqual(try page.render(width: 300, look: RenderLook(look: .cleanScan)), try page.render(width: 300))
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-clean-\(UUID().uuidString).pdf")
        defer { try? FileManager.default.removeItem(at: url) }
        try document.saveCleanScans(to: url)
        XCTAssertEqual(try Document(context: context, url: url).info().pageCount, try document.info().pageCount)
        assertThrows(.argument) { try document.saveCleanScans(to: url, resolution: 100) }
    }

    func testRenderLook() throws {
        let page = try document.page(0)
        XCTAssertEqual(try page.render(width: 300, look: RenderLook()), try page.render(width: 300))
        // Night: the white page turns black, the full red square stays red.
        let night = try page.render(width: 300, look: RenderLook(look: .night))
        let dark = night.pixel(x: 200, y: 10)
        XCTAssertEqual(dark.r, 0); XCTAssertEqual(dark.g, 0); XCTAssertEqual(dark.b, 0); XCTAssertEqual(dark.a, 255)
        let red = night.pixel(x: 270, y: 160)
        XCTAssertEqual(red.r, 255); XCTAssertEqual(red.g, 0); XCTAssertEqual(red.b, 0)
        // Paper: the page's white becomes the paper colour.
        let paper = try page.render(width: 300, look: RenderLook(paper: 0xFFF0D0)).pixel(x: 200, y: 10)
        XCTAssertEqual(paper.r, 0xFF); XCTAssertEqual(paper.g, 0xF0); XCTAssertEqual(paper.b, 0xD0)
        // Two levels: only black and white, for both kinds of dither.
        for dither in [Dither.ordered, .diffusion] {
            let bw = try page.render(width: 300, look: RenderLook(levels: 2, dither: dither))
            for y in 0..<bw.height {
                for x in 0..<bw.width {
                    let p = bw.pixel(x: x, y: y)
                    XCTAssertTrue((p.r == 0 || p.r == 255) && p.g == p.r && p.b == p.r, "\(dither) (\(x), \(y)): \(p)")
                }
            }
        }
        assertThrows(.argument) { try page.render(width: 30, look: RenderLook(textDarken: 101)) }
        assertThrows(.argument) { try page.render(width: 30, look: RenderLook(contrast: -1)) }
        assertThrows(.argument) { try page.render(width: 30, look: RenderLook(levels: 1)) }
        assertThrows(.argument) {
            try page.renderRegion(x0: 0, y0: 0, x1: 50, y1: 50, width: 50, look: RenderLook(levels: 257))
        }
    }

    #if canImport(CoreGraphics)
    func testCGImage() throws {
        let bm = try document.page(0).render(width: 120)
        let image = try XCTUnwrap(bm.cgImage)
        XCTAssertEqual(image.width, 120)
        XCTAssertEqual(image.height, 80)
        XCTAssertEqual(image.bitsPerPixel, 32)
    }
    #endif

    // MARK: - Text

    func testText() throws {
        let text = try document.page(0).text()
        let count = try text.count
        XCTAssertGreaterThan(count, 40)
        let all = try text.string()
        XCTAssertTrue(all.hasPrefix("Introduction"))
        XCTAssertTrue(all.contains("The widget turns the crank."))
        XCTAssertEqual(try text.string(0..<5), "Intro")
        XCTAssertEqual(try text.string(count + 10..<count + 20), "")
        XCTAssertTrue(try text.plain().contains("The widget turns the crank. A widget is a small part."))
        XCTAssertEqual(try text.plain(0..<12), "Introduction")
        let md = try text.markdown()
        XCTAssertTrue(md.contains("Introduction"))
        XCTAssertTrue(md.contains("# "))
        XCTAssertTrue(try text.markdown(.headersFooters).contains("crank"))
        let json = try text.json()
        let object = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(json.utf8)) as? [String: Any])
        XCTAssertNotNil(object["blocks"] as? [Any])

        let crank = try XCTUnwrap(try text.find("crank"))
        XCTAssertEqual(try text.string(crank), "crank")
        XCTAssertNil(try text.find("crank", from: crank.upperBound))
        XCTAssertNil(try text.find("CRANK", options: SearchOptions(matchCase: true)))
        XCTAssertNil(try text.find("absent"))
        XCTAssertEqual(try text.findAll("widget").count, 2)
        XCTAssertEqual(try text.findAll("wid", options: SearchOptions(wholeWord: true)).count, 0)

        let snippet = try text.snippet(crank, context: 8)
        XCTAssertTrue(snippet.text.contains("crank"))
        let bytes = Array(snippet.text.utf8)
        XCTAssertEqual(String(decoding: bytes[snippet.matchOffset..<snippet.matchOffset + snippet.matchLength],
                              as: UTF8.self), "crank")
    }

    // MARK: - Tools for AI agents

    func testToolsJSON() throws {
        let json = Leyenda.toolsJSON()
        let tools = try XCTUnwrap(JSONSerialization.jsonObject(with: Data(json.utf8)) as? [[String: Any]])
        let names = Set(tools.compactMap { $0["name"] as? String })
        for name in ["document_info", "outline", "page_text", "search", "page_layout", "region_image",
                     "annotations", "chunks"] {
            XCTAssertTrue(names.contains(name), name)
        }
    }

    func testToolCall() throws {
        let info = try document.callTool("document_info")
        XCTAssertFalse(info.isError)
        XCTAssertTrue(info.text.contains("Test manual"))
        XCTAssertNil(info.image)
        XCTAssertNil(info.mime)

        let search = try document.callTool("search", arguments: #"{"query":"widget"}"#)
        XCTAssertFalse(search.isError)
        XCTAssertTrue(search.text.contains("widget"))

        let bad = try document.callTool("page_text", arguments: #"{"page":99}"#)
        XCTAssertTrue(bad.isError)
        XCTAssertFalse(bad.text.isEmpty)

        assertThrows(.argument) { try document.callTool("no_such_tool") }
        assertThrows(.argument) { try document.callTool("page_text", arguments: "[1, 2]") }
    }

    func testToolCallImage() throws {
        let result = try document.callTool("region_image", arguments: #"{"page":1,"width":64}"#)
        XCTAssertFalse(result.isError, result.text)
        XCTAssertEqual(result.mime, "image/png")
        let png = try XCTUnwrap(result.image)
        XCTAssertEqual(Array(png.prefix(8)), [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A])
        #if canImport(ImageIO)
        let source = try XCTUnwrap(CGImageSourceCreateWithData(png as CFData, nil))
        let image = try XCTUnwrap(CGImageSourceCreateImageAtIndex(source, 0, nil))
        XCTAssertEqual(image.width, 64)
        XCTAssertGreaterThan(image.height, 0)
        #endif
    }

    // MARK: - Cancellation

    func testCancellation() throws {
        let cancel = try CancelToken()
        cancel.fire()
        assertThrows(.cancelled) { try document.search("widget", cancel: cancel) }
        assertThrows(.cancelled) { try document.chunks(cancel: cancel) }
        assertThrows(.cancelled) { try document.page(0, cancel: cancel) }
        assertThrows(.cancelled) { try document.callTool("page_text", arguments: #"{"page":1}"#, cancel: cancel) }
        let page = try document.page(0)
        assertThrows(.cancelled) { try page.render(width: 100, cancel: cancel) }
        assertThrows(.cancelled) { try page.renderRegion(x0: 0, y0: 0, x1: 50, y1: 50, width: 50, cancel: cancel) }

        cancel.reset()
        XCTAssertEqual(try document.search("widget", cancel: cancel).count, 3)
        XCTAssertFalse(try document.chunks(cancel: cancel).isEmpty)
        XCTAssertEqual(try page.render(width: 100, cancel: cancel).width, 100)
        XCTAssertFalse(try document.callTool("page_text", arguments: #"{"page":1}"#, cancel: cancel).isError)
        _ = try document.page(1, cancel: cancel)

        cancel.close()
        assertThrows(.argument) { try document.search("widget", cancel: cancel) }
    }

    // MARK: - Progress

    func testProgress() throws {
        typealias Event = (stage: Stage, done: UInt64, total: UInt64)
        func ends(_ events: [Event], _ stage: Stage, _ total: Int) -> Bool {
            !events.isEmpty && events.allSatisfy { $0.stage == stage && $0.total == UInt64(total) }
                && zip(events, events.dropFirst()).allSatisfy { $0.done <= $1.done } && events.last!.done == UInt64(total)
        }
        let content = String(repeating: "0 0 1 1 re f\n", count: 20000)
        let bytes = TestPDF.pages([content])
        var opening: [Event] = []
        let doc = try Document(context: context, data: bytes) { opening.append(($0, $1, $2)) }
        XCTAssertTrue(opening.isEmpty, "an intact file from memory: nothing to report")
        var loading: [Event] = []
        _ = try doc.page(0) { loading.append(($0, $1, $2)) }
        XCTAssertTrue(ends(loading, .contents, content.utf8.count), "\(loading)")

        var reading: [Event] = []
        _ = try Document(context: context, length: UInt64(bytes.count), progress: { reading.append(($0, $1, $2)) }) {
            offset, buffer in
            let start = Int(offset)
            let n = min(buffer.count, bytes.count - start)
            bytes.copyBytes(to: buffer.bindMemory(to: UInt8.self), from: start..<start + n)
            return n
        }
        XCTAssertTrue(ends(reading, .read, bytes.count), "\(reading)")

        // A file whose cross-reference cannot be found: rebuilt.
        var text = String(decoding: bytes, as: UTF8.self)
        let at = try XCTUnwrap(text.range(of: "startxref\n"))
        text.replaceSubrange(at.upperBound..<text.endIndex, with: "999999\n%%EOF\n")
        let damaged = Data(text.utf8)
        var repairing: [Event] = []
        _ = try Document(context: context, data: damaged) { repairing.append(($0, $1, $2)) }
        XCTAssertTrue(ends(repairing, .repair, damaged.count), "\(repairing)")

        let cancel = try CancelToken()
        cancel.fire()
        assertThrows(.cancelled) { try Document(context: context, data: damaged, cancel: cancel) }
    }

    // MARK: - Threads

    func testConcurrentCallsOnOneDocument() throws {
        let doc: Document = document
        let reference = try doc.page(0).render(width: 120)
        let failures = Locked<[String]>([])
        DispatchQueue.concurrentPerform(iterations: 32) { i in
            do {
                let page = try doc.page(i % 2)
                let bm = try page.render(width: 120)
                if i % 2 == 0 && bm != reference { throw LeyendaError(status: .unknown, message: "render \(i) differs") }
                let text = try page.text()
                if try text.find(i % 2 == 0 ? "crank" : "Gears mesh") == nil {
                    throw LeyendaError(status: .unknown, message: "text \(i)")
                }
                if try doc.search("widget").count != 3 { throw LeyendaError(status: .unknown, message: "search \(i)") }
                if try doc.callTool("document_info").isError { throw LeyendaError(status: .unknown, message: "tool \(i)") }
                _ = try doc.chunks()
                _ = try doc.outline()
                _ = try doc.info()
            } catch {
                failures.update { $0.append("\(error)") }
            }
        }
        XCTAssertEqual(failures.value, [])
    }

    func testOnePageRenderedFromManyThreads() throws {
        let page = try document.page(0)
        let reference = try page.render(width: 200)
        let same = Locked(0)
        DispatchQueue.concurrentPerform(iterations: 16) { _ in
            if let bm = try? page.render(width: 200), bm == reference {
                same.update { $0 += 1 }
            }
        }
        XCTAssertEqual(same.value, 16)
    }
}

/// A value shared by threads, behind a lock.
final class Locked<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var stored: T

    init(_ value: T) { stored = value }

    var value: T {
        lock.lock()
        defer { lock.unlock() }
        return stored
    }

    func update(_ body: (inout T) -> Void) {
        lock.lock()
        defer { lock.unlock() }
        body(&stored)
    }
}
