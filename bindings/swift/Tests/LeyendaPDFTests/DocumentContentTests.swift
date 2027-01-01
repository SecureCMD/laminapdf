// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import CoreGraphics
import XCTest
@testable import LeyendaPDF

/// Navigation, annotations, attachments, layers, forms, fonts, structure, images, repairs and text details.
final class DocumentContentTests: XCTestCase {
    var context: Context!

    override func setUpWithError() throws {
        context = try Context()
    }

    override func tearDown() {
        context = nil
    }

    func open(_ data: Data) throws -> Document {
        try Document(context: context, data: data)
    }

    /// The colour of the bitmap pixel at page point (x, y) of a page drawn at one pixel per unit, as "r", "g",
    /// "b", "k" (dark) or "w" (white).
    func colour(_ bm: Bitmap, _ x: Int, _ y: Int) -> Character {
        let p = bm.pixel(x: x, y: bm.height - y)
        if p.r > 200 && p.g > 200 && p.b > 200 { return "w" }
        if p.r > 200 { return "r" }
        if p.g > 200 { return "g" }
        if p.b > 200 { return "b" }
        return "k"
    }

    /// "k" or "w" for each 10 x 10 slot of a row across a page `slots * 10` wide and 10 high.
    func slotRow(_ page: Page, slots: Int, layers: Layers? = nil) throws -> String {
        let bm = try page.render(width: slots * 10, layers: layers)
        return String((0..<slots).map { colour(bm, $0 * 10 + 5, 5) == "w" ? "w" : "k" })
    }

    // MARK: - Opening

    func testOpenFileDescriptor() throws {
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-swift-\(UUID().uuidString).pdf")
        try TestPDF.twoPages().write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }
        let fd = Darwin.open(url.path, O_RDONLY)
        XCTAssertGreaterThanOrEqual(fd, 0)
        let doc = try Document(context: context, fileDescriptor: fd)
        // The descriptor stays the caller's and may be closed at once.
        XCTAssertEqual(Darwin.close(fd), 0)
        XCTAssertEqual(try doc.info().pageCount, 2)
        XCTAssertEqual(try doc.fingerprint(), try open(TestPDF.twoPages()).fingerprint())
        XCTAssertTrue(try doc.page(1).text().string().contains("Gears"))
        XCTAssertThrowsError(try Document(context: context, fileDescriptor: -1))
    }

    func testOpenReader() throws {
        final class Source {
            let data: Data
            var reads = 0
            init(_ data: Data) { self.data = data }
        }
        let bytes = TestPDF.twoPages()
        var source: Source? = Source(bytes)
        weak var released = source
        var doc: Document? = try Document(context: context, length: UInt64(bytes.count)) { [source] offset, buffer in
            guard let source, offset < UInt64(source.data.count) else { return 0 }
            source.reads += 1
            let start = Int(offset)
            let n = min(buffer.count, source.data.count - start)
            source.data.copyBytes(to: buffer.bindMemory(to: UInt8.self), from: start..<start + n)
            return n
        }
        XCTAssertGreaterThan(source!.reads, 0)
        source = nil
        XCTAssertEqual(try doc!.info().pageCount, 2)
        XCTAssertEqual(try doc!.metadata("Title"), "Test manual")
        XCTAssertEqual(try doc!.fingerprint(), try open(bytes).fingerprint())
        doc!.close()
        doc = nil
        XCTAssertNil(released)  // the read function is released by the time the document is gone

        struct ReadError: Error {}
        assertLeyendaError { try Document(context: context, length: 1000) { _, _ in throw ReadError() } }
        assertLeyendaError { try Document(context: context, length: UInt64(bytes.count)) { _, _ in 0 } }
        let encrypted = TestPDF.encrypted
        let read: (UInt64, UnsafeMutableRawBufferPointer) throws -> Int = { offset, buffer in
            let start = Int(offset)
            let n = min(buffer.count, encrypted.count - start)
            encrypted.copyBytes(to: buffer.bindMemory(to: UInt8.self), from: start..<start + n)
            return n
        }
        XCTAssertThrowsError(try Document(context: context, length: UInt64(encrypted.count), read: read)) { error in
            XCTAssertEqual((error as? LeyendaError)?.status, .password)
        }
        let unlocked = try Document(context: context, length: UInt64(encrypted.count), password: "user", read: read)
        XCTAssertTrue(try unlocked.info().encrypted)
    }

    func assertLeyendaError<T>(file: StaticString = #filePath, line: UInt = #line, _ body: () throws -> T) {
        XCTAssertThrowsError(try body(), file: file, line: line) { error in
            XCTAssertTrue(error is LeyendaError, "\(error)", file: file, line: line)
        }
    }

    // MARK: - Navigation

    /// Three pages with an outline, named destinations, page labels and links on the first page.
    static func navPDF() -> Data {
        TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /Dests 14 0 R /Names << /Dests 15 0 R >> "
                + "/PageLabels 18 0 R >>",
            "<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R "
                + "/Annots [20 0 R 21 0 R 22 0 R 23 0 R 24 0 R] >>",
            TestPDF.stream("", ""),
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 6 0 R >>",
            TestPDF.stream("", ""),
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 8 0 R >>",
            TestPDF.stream("", ""),
            "<< /Type /Outlines /First 10 0 R /Last 12 0 R /Count 3 >>",  // 9
            "<< /Title (Chapter 1) /Parent 9 0 R /Dest [5 0 R /XYZ 10 700 0] /Next 12 0 R "  // 10
                + "/First 11 0 R /Last 11 0 R /Count 1 /F 2 /C [1 0 0] >>",
            "<< /Title (Section) /Parent 10 0 R /A << /S /GoTo /D (sec2) >> >>",  // 11
            "<< /Title (Appendix) /Parent 9 0 R /A << /S /URI /URI (https://example.com/a) >> "  // 12
                + "/Next 13 0 R >>",
            "<< /Title (Named) /Parent 9 0 R /A << /S /Named /N /NextPage >> >>",  // 13
            "<< /intro [7 0 R /Fit] >>",  // 14
            "<< /Kids [16 0 R 17 0 R] >>",  // 15
            "<< /Limits [(a) (m)] /Names [(alpha) [3 0 R /FitH 500] (beta) [5 0 R /FitR 1 2 3 4]] >>",  // 16
            "<< /Limits [(n) (z)] /Names [(sec2) << /D [5 0 R /XYZ null 400 2] >>] >>",  // 17
            "<< /Nums [0 << /S /r >> 2 << /S /D /P (A-) /St 3 >>] >>",  // 18
            "null",  // 19
            "<< /Type /Annot /Subtype /Link /Rect [100 100 50 50] /Dest /intro >>",  // 20
            "<< /Type /Annot /Subtype /Link /Rect [0 0 10 10] "  // 21
                + "/A << /S /GoToR /F (other.pdf) /D [4 /Fit] /NewWindow true >> >>",
            "<< /Type /Annot /Subtype /Link /Rect [200 200 300 220] "  // 22
                + "/QuadPoints [200 220 300 220 200 200 300 200] /A << /S /URI /URI (http://x.y) >> >>",
            "<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] /Dest (beta) >>",  // 23
            "<< /Type /Annot /Subtype /Text /Rect [0 0 5 5] >>",  // 24
        ])
    }

    func testPageFromLabel() throws {
        let doc = try open(Self.navPDF())
        XCTAssertEqual(try doc.pageLabel(2), "A-3")
        XCTAssertEqual(try doc.page(label: "i"), 0)
        XCTAssertEqual(try doc.page(label: "ii"), 1)
        XCTAssertEqual(try doc.page(label: "A-3"), 2)
        XCTAssertNil(try doc.page(label: "A-4"))
        let plain = try open(TestPDF.pages([""]))
        XCTAssertNil(try plain.page(label: "1"))
    }

    func testNamedDestinations() throws {
        let doc = try open(Self.navPDF())
        let alpha = try XCTUnwrap(try doc.destination(named: "alpha"))
        XCTAssertEqual(alpha.kind, .goTo)
        XCTAssertEqual(alpha.page, 0)
        XCTAssertEqual(alpha.fit, .fitH)
        XCTAssertEqual(alpha.top, 500)
        let intro = try XCTUnwrap(try doc.destination(named: "intro"))
        XCTAssertEqual(intro.page, 2)
        XCTAssertEqual(intro.fit, .fit)
        let sec2 = try XCTUnwrap(try doc.destination(named: "sec2"))
        XCTAssertEqual(sec2.page, 1)
        XCTAssertEqual(sec2.fit, .xyz)
        XCTAssertNil(sec2.left)  // null: unchanged
        XCTAssertEqual(sec2.top, 400)
        XCTAssertEqual(sec2.zoom, 2)
        XCTAssertNil(try doc.destination(named: "nope"))
        doc.close()
        XCTAssertThrowsError(try doc.destination(named: "alpha"))
    }

    func testOutlineDetails() throws {
        let items = try open(Self.navPDF()).outline()
        XCTAssertEqual(items.map(\.title), ["Chapter 1", "Section", "Appendix", "Named"])
        XCTAssertEqual(items.map(\.depth), [0, 1, 0, 0])
        XCTAssertEqual(items.map(\.parent), [nil, 0, nil, nil])
        XCTAssertEqual(items.map(\.childCount), [1, 0, 0, 0])
        XCTAssertTrue(items[0].open)
        XCTAssertTrue(items[0].bold)
        XCTAssertFalse(items[0].italic)
        XCTAssertEqual(items[0].color, RGBColor(red: 1, green: 0, blue: 0))
        XCTAssertEqual(items[0].page, 1)
        XCTAssertEqual(items[0].action?.fit, .xyz)
        XCTAssertEqual(items[0].action?.left, 10)
        XCTAssertEqual(items[0].action?.top, 700)
        XCTAssertEqual(items[1].page, 1)  // through the named destination
        XCTAssertEqual(items[2].action?.kind, .uri)
        XCTAssertEqual(items[3].action?.kind, .named)
        XCTAssertEqual(items[3].action?.name, "NextPage")
        XCTAssertNil(items[3].page)
    }

    func testLinks() throws {
        let doc = try open(Self.navPDF())
        var page: Page? = try doc.page(0)
        let links = try page!.links()
        page = nil  // the links outlive the page and the document
        doc.close()
        XCTAssertEqual(links.count, 4)

        XCTAssertEqual(links[0].rect, PageRect(x0: 50, y0: 50, x1: 100, y1: 100))
        XCTAssertEqual(links[0].quads, [])
        XCTAssertEqual(links[0].action?.kind, .goTo)
        XCTAssertEqual(links[0].action?.page, 2)
        XCTAssertEqual(links[0].action?.fit, .fit)

        let remote = try XCTUnwrap(links[1].action)
        XCTAssertEqual(remote.kind, .remote)
        XCTAssertEqual(remote.file, "other.pdf")
        XCTAssertEqual(remote.page, 4)
        XCTAssertTrue(remote.newWindow)

        XCTAssertEqual(links[2].quads, [Quad(x0: 200, y0: 200, x1: 300, y1: 200, x2: 300, y2: 220, x3: 200, y3: 220)])
        XCTAssertEqual(links[2].quads[0].bounds, PageRect(x0: 200, y0: 200, x1: 300, y1: 220))
        XCTAssertEqual(links[2].action?.kind, .uri)
        XCTAssertEqual(links[2].action?.uri, "http://x.y")
        XCTAssertNil(links[2].action?.file)

        let rect = try XCTUnwrap(links[3].action)
        XCTAssertEqual(rect.page, 1)
        XCTAssertEqual(rect.fit, .fitR)
        XCTAssertEqual([rect.left, rect.bottom, rect.right, rect.top], [1, 2, 3, 4])

        XCTAssertEqual(links.hit(x: 250, y: 210), 2)
        XCTAssertEqual(links.hit(x: 75, y: 75), 0)
        XCTAssertEqual(links.hit(x: 0.5, y: 0.5), 3)  // the topmost of two
        XCTAssertNil(links.hit(x: 500, y: 500))

        let none = try open(TestPDF.pages([""])).page(0).links()
        XCTAssertTrue(none.isEmpty)
        XCTAssertNil(none.hit(x: 1, y: 1))
    }

    func testSearchMatches() throws {
        let doc = try open(TestPDF.twoPages())
        let matches = try doc.searchMatches("widget")
        XCTAssertEqual(matches.map(\.page), [0, 0, 1])
        XCTAssertEqual(matches.map(\.page), try doc.search("widget").map(\.page))
        for m in matches {
            XCTAssertEqual(try doc.page(m.page).text().string(m.characters), "widget")
        }
        XCTAssertEqual(try doc.searchMatches("widget", firstPage: 1).count, 1)
        XCTAssertEqual(try doc.searchMatches("WIDGET", options: SearchOptions(matchCase: true)).count, 0)
        let cancel = try CancelToken()
        cancel.fire()
        XCTAssertThrowsError(try doc.searchMatches("widget", cancel: cancel)) { error in
            XCTAssertEqual((error as? LeyendaError)?.status, .cancelled)
        }
    }

    // MARK: - Annotations and attachments

    func testAnnotationsAndAttachments() throws {
        let doc = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names [(a.txt) 13 0 R] >> >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] "
                + "/Annots [4 0 R 5 0 R 6 0 R 7 0 R 8 0 R 9 0 R 10 0 R 11 0 R] >>",
            "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Please fix) /T (Ann) /NM (c1) "
                + "/M (D:20240131120000Z) /Popup 7 0 R /C [1 0 0] >>",  // 4: 0
            "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Done) /T (Bob) /IRT 4 0 R >>",  // 5: 1
            "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /T (Bob) /IRT 4 0 R /State (Accepted) "
                + "/StateModel (Review) /F 32 >>",  // 6: 2
            "<< /Type /Annot /Subtype /Popup /Rect [40 40 200 120] /Parent 4 0 R >>",  // 7: 3
            "<< /Type /Annot /Subtype /Highlight /Rect [100 100 50 90] /QuadPoints [50 100 100 100 50 90 100 90] "
                + "/C [1 1 0] /CA 0.5 /Contents (key) >>",  // 8: 4
            "<< /Type /Annot /Subtype /FileAttachment /Rect [0 0 10 10] /FS << /Type /Filespec /F (notes.txt) "
                + "/EF << /F 12 0 R >> >> >>",  // 9: 5
            "<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 11 0 R >>",  // 10: 6
            "<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 10 0 R >>",  // 11: 7
            TestPDF.stream("/Type /EmbeddedFile /Subtype /text#2Fplain /Params << /Size 5 >>", "hello"),  // 12
            "<< /Type /Filespec /F (a.txt) /UF <FEFF0061002E007400780074> /Desc (An attachment) "
                + "/EF << /F 14 0 R >> >>",  // 13
            TestPDF.stream("/Type /EmbeddedFile /Subtype /text#2Fplain /Params << /CreationDate (D:20240101) >>",
                           "abc"),  // 14
        ]))
        let annots = try doc.page(0).annotations()
        XCTAssertEqual(annots.count, 8)
        let a = annots[0]
        XCTAssertEqual(a.type, "Text")
        XCTAssertEqual(a.contents, "Please fix")
        XCTAssertEqual(a.author, "Ann")
        XCTAssertEqual(a.name, "c1")
        XCTAssertEqual(a.modified, "D:20240131120000Z")
        XCTAssertEqual(a.state, "")
        XCTAssertNil(a.inReplyTo)
        XCTAssertEqual(a.popup, 3)
        XCTAssertEqual(a.color, RGBColor(red: 1, green: 0, blue: 0))
        XCTAssertFalse(a.hasFile)
        XCTAssertEqual(a.rect, PageRect(x0: 10, y0: 10, x1: 30, y1: 30))
        XCTAssertEqual(annots[1].inReplyTo, 0)
        XCTAssertEqual(annots[1].contents, "Done")
        XCTAssertFalse(annots[1].replyIsGroup)
        XCTAssertEqual(annots[2].state, "Accepted")
        XCTAssertEqual(annots[2].stateModel, "Review")
        XCTAssertEqual(annots[2].flags, .noView)
        XCTAssertEqual(annots[3].type, "Popup")
        XCTAssertEqual(annots[3].parent, 0)
        XCTAssertEqual(annots[3].rect.x1, 200)
        let h = annots[4]
        XCTAssertEqual(h.type, "Highlight")
        XCTAssertEqual(h.opacity, 0.5)
        XCTAssertEqual(h.rect, PageRect(x0: 50, y0: 90, x1: 100, y1: 100))
        XCTAssertEqual(h.quads.count, 1)
        XCTAssertEqual(h.quads[0].x0, 50); XCTAssertEqual(h.quads[0].y0, 90)
        XCTAssertEqual(h.quads[0].x2, 100); XCTAssertEqual(h.quads[0].y2, 100)
        XCTAssertNil(annots[0].fileSize)
        let f = annots[5]
        XCTAssertTrue(f.hasFile)
        XCTAssertEqual(f.fileName, "notes.txt")
        XCTAssertEqual(f.fileSize, 5)
        XCTAssertEqual(try annots.fileContents(at: 5), Data("hello".utf8))
        XCTAssertNil(try annots.fileContents(at: 0))
        XCTAssertEqual(annots[6...7].filter { $0.inReplyTo == nil }.count, 1)  // a reply cycle is cut

        let attachments = try doc.attachments()
        XCTAssertEqual(attachments.count, 1)
        XCTAssertEqual(attachments[0].name, "a.txt")
        XCTAssertEqual(attachments[0].description, "An attachment")
        XCTAssertEqual(attachments[0].mime, "text/plain")
        XCTAssertNil(attachments[0].fileSize)
        doc.close()  // the lists keep what they need
        XCTAssertEqual(try attachments.contents(at: 0), Data("abc".utf8))
        XCTAssertEqual(try annots.fileContents(at: 5), Data("hello".utf8))
        XCTAssertTrue(try open(TestPDF.pages([""])).attachments().isEmpty)
    }

    /// One annotation per 10 x 10 slot, each drawing a black square through its appearance.
    static let annotCases: [(subtype: String, flags: Int)] = [
        ("Square", 0), ("Square", 2), ("Square", 4), ("Square", 6), ("Square", 32), ("Square", 34),
        ("Square", 36), ("Square", 38), ("Widget", 0), ("Widget", 4), ("Widget", 36), ("Widget", 6),
        ("Popup", 4), ("Popup", 0),
    ]

    func testAnnotationsByIntentAndFilter() throws {
        let cases = Self.annotCases
        var objects = [
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 \(cases.count * 10) 10] /Annots ["
                + (0..<cases.count).map { "\(5 + $0) 0 R" }.joined(separator: " ") + "] >>",
            TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 g 0 0 10 10 re f"),
        ]
        for (i, c) in cases.enumerated() {
            objects.append("<< /Type /Annot /Subtype /\(c.subtype) /Rect [\(i * 10) 0 \(i * 10 + 10) 10] "
                + "/F \(c.flags) /AP << /N 4 0 R >> >>")
        }
        let doc = try open(TestPDF.build(objects))
        func expected(_ intent: Intent, _ filter: AnnotationFilter) -> String {
            String(cases.map { c -> Character in
                var drawn = intent == .view ? (c.flags & (2 | 32)) == 0 : (c.flags & (2 | 4)) == 4
                if c.subtype == "Popup" || filter == .none { drawn = false }
                if filter == .forms && c.subtype != "Widget" { drawn = false }
                return drawn ? "k" : "w"
            })
        }
        XCTAssertEqual(try slotRow(doc.page(0), slots: cases.count), "kwkwwwwwkkwwww")
        XCTAssertEqual(expected(.print, .all), "wwkwwwkwwkkwww")
        for intent in [Intent.view, .print, .export] {
            for filter in [AnnotationFilter.none, .all, .forms] {
                let page = try doc.page(0, annotations: filter, intent: intent)
                XCTAssertEqual(try slotRow(page, slots: cases.count), expected(intent, filter), "\(intent) \(filter)")
            }
        }
        // The annotation list is not filtered.
        let list = try doc.page(0, annotations: .none, intent: .print).annotations()
        XCTAssertEqual(list.count, cases.count)
        XCTAssertEqual(list[2].flags, .print)
        XCTAssertEqual(list[3].flags, [.hidden, .print])
    }

    // MARK: - Layers

    /// Four squares: red in layer A, blue in layer B, green in A nested in B, black when both are off. B
    /// starts off and is locked; A and B form a radio-button group; configuration "None" turns everything off.
    static func layersPDF() -> Data {
        TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R] /D << /OFF [6 0 R] "
                + "/Order [[(Group) 5 0 R] 6 0 R] /RBGroups [[5 0 R 6 0 R]] /Locked [6 0 R] >> "
                + "/Configs [<< /Name (None) /BaseState /OFF >>] >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 80] /Contents 4 0 R /Resources << "
                + "/Properties << /a 5 0 R /b 6 0 R /m 7 0 R >> /Font << \(TestPDF.helvetica) >> >> >>",
            TestPDF.stream("", "/OC /a BDC 1 0 0 rg 0 60 20 20 re f BT /F1 4 Tf 2 2 Td (Shown) Tj ET EMC "
                + "/OC /b BDC 0 0 1 rg 30 60 20 20 re f BT /F1 4 Tf 30 2 Td (Hidden) Tj ET "
                + "/OC /a BDC 0 1 0 rg 0 20 20 20 re f EMC EMC "
                + "/OC /m BDC 0 g 30 20 20 20 re f EMC"),
            "<< /Type /OCG /Name (Layer A) >>",
            "<< /Type /OCG /Name (Layer B) >>",
            "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOff >>",
        ])
    }

    func testLayers() throws {
        let doc = try open(Self.layersPDF())
        let layers = try doc.layers()
        XCTAssertEqual(try layers.count, 2)
        XCTAssertEqual(try layers.layers(), [Layer(name: "Layer A", visible: true, locked: false),
                                             Layer(name: "Layer B", visible: false, locked: true)])
        XCTAssertEqual(try layers.rows(), [LayerRow(layer: nil, label: "Group", depth: 0),
                                           LayerRow(layer: 0, label: nil, depth: 1),
                                           LayerRow(layer: 1, label: nil, depth: 0)])
        XCTAssertEqual(try layers.configurations(), ["None"])

        let page = try doc.page(0)
        func squares(_ l: Layers?) throws -> String {
            let bm = try page.render(width: 60, layers: l)
            return String([colour(bm, 10, 70), colour(bm, 40, 70), colour(bm, 10, 30), colour(bm, 40, 30)])
        }
        XCTAssertEqual(try squares(nil), "rwww")
        XCTAssertEqual(try squares(layers), "rwww")
        try layers.setVisible(1, true)  // B on turns A off
        XCTAssertEqual(try squares(layers), "wbww")
        XCTAssertEqual(try squares(nil), "rwww")  // renders without layers keep the document's state
        try layers.setVisible(0, true)  // A on turns B off
        XCTAssertFalse(try layers.layer(1).visible)
        try layers.applyConfiguration(0)
        XCTAssertEqual(try squares(layers), "wwwk")
        try layers.applyConfiguration(nil)
        XCTAssertEqual(try squares(layers), "rwww")
        XCTAssertThrowsError(try layers.applyConfiguration(1))
        XCTAssertThrowsError(try layers.setVisible(2, true))
        XCTAssertThrowsError(try layers.layer(-1))

        // Text in hidden content is not extracted.
        XCTAssertEqual(try page.text().string(), "Shown")

        layers.close()
        XCTAssertThrowsError(try page.render(width: 60, layers: layers))
        XCTAssertEqual(try doc.page(0).render(width: 60).width, 60)
        XCTAssertEqual(try open(TestPDF.pages([""])).layers().count, 0)
    }

    /// Five layers, one black square each: A (View OFF, Print ON), B (Print OFF), C (off by default, Export ON),
    /// D (no usage), L (locked, Print OFF), with automatic states for each event.
    static func usagePDF() -> Data {
        let all = "[5 0 R 6 0 R 7 0 R 8 0 R 9 0 R]"
        let auto = "/AS [<< /Event /View /OCGs \(all) /Category [/View] >> << /Event /Print /OCGs \(all) "
            + "/Category [/Print] >> << /Event /Export /OCGs \(all) /Category [/Export] >>]"
        let content = ["A", "B", "C", "D", "L"].enumerated().map { i, n in
            "/OC /\(n) BDC 0 g \(i * 10) 0 10 10 re f EMC"
        }.joined(separator: "\n")
        return TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs \(all) /D << /OFF [7 0 R] /Locked [9 0 R] "
                + auto + " >> /Configs [<< /Name (Alt) /BaseState /ON "
                + "/AS [<< /Event /Print /OCGs [6 0 R] /Category [/Print] >>] >>] >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 10] /Contents 4 0 R /Resources << "
                + "/Properties << /A 5 0 R /B 6 0 R /C 7 0 R /D 8 0 R /L 9 0 R >> >> >>",
            TestPDF.stream("", content),
            "<< /Type /OCG /Name (A) /Usage << /View << /ViewState /OFF >> /Print << /PrintState /ON >> >> >>",
            "<< /Type /OCG /Name (B) /Usage << /Print << /PrintState /OFF >> >> >>",
            "<< /Type /OCG /Name (C) /Usage << /Export << /ExportState /ON >> >> >>",
            "<< /Type /OCG /Name (D) >>",
            "<< /Type /OCG /Name (L) /Usage << /Print << /PrintState /OFF >> >> >>",
        ])
    }

    func testLayersByIntent() throws {
        let doc = try open(Self.usagePDF())
        // Renders without layers follow the page's intent.
        XCTAssertEqual(try slotRow(doc.page(0), slots: 5), "wkwkk")
        XCTAssertEqual(try slotRow(doc.page(0, intent: .print), slots: 5), "kwwkw")
        XCTAssertEqual(try slotRow(doc.page(0, intent: .export), slots: 5), "kkkkk")

        let layers = try doc.layers()
        XCTAssertEqual(try layers.layers().map(\.visible), [false, true, false, true, true])
        let page = try doc.page(0)
        try layers.apply(intent: .print)
        XCTAssertEqual(try layers.layers().map(\.visible), [true, false, false, true, false])
        XCTAssertEqual(try slotRow(page, slots: 5, layers: layers), "kwwkw")
        try layers.apply(intent: .export)
        XCTAssertEqual(try slotRow(page, slots: 5, layers: layers), "kkkkk")
        try layers.apply(intent: .print)
        try layers.setVisible(1, true)
        try layers.setVisible(3, false)
        XCTAssertEqual(try slotRow(page, slots: 5, layers: layers), "kkwww")
        try layers.applyConfiguration(nil)
        XCTAssertEqual(try slotRow(page, slots: 5, layers: layers), "kwwkw")
        try layers.applyConfiguration(0)
        XCTAssertEqual(try slotRow(page, slots: 5, layers: layers), "kwkkk")
        try layers.apply(intent: .view)
        XCTAssertEqual(try slotRow(page, slots: 5, layers: layers), "wkwkk")
    }

    // MARK: - Forms

    func testFormFields() throws {
        let ap = "/AP << /N << /Yes 20 0 R /Off 20 0 R >> >>"
        var objects = [
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 8 0 R 9 0 R 12 0 R 13 0 R] >> >>",
            "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [5 0 R 7 0 R] >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [8 0 R 10 0 R 11 0 R 12 0 R 13 0 R] >>",
            "<< /FT /Tx /T (name) /TU (Your name) /V (Ann) /MaxLen 20 /Subtype /Widget /Rect [10 10 110 30] "
                + "/P 3 0 R /Ff 2 >>",  // 5
            "<< /FT /Tx /T (addr) /Kids [7 0 R] >>",  // 6
            "<< /T (city) /V <FEFF004D0061006400720069006400F1> /Parent 6 0 R /Subtype /Widget "
                + "/Rect [10 40 110 60] >>",  // 7
            "<< /FT /Btn /T (agree) /V /Yes /AS /Yes /Subtype /Widget /Rect [0 0 10 10] \(ap) >>",  // 8
            "<< /FT /Btn /T (color) /Ff 49152 /V /blue /Kids [10 0 R 11 0 R] >>",  // 9
            "<< /Parent 9 0 R /Subtype /Widget /Rect [0 20 10 30] /AS /Off "
                + "/AP << /N << /red 20 0 R /Off 20 0 R >> >> >>",  // 10
            "<< /Parent 9 0 R /Subtype /Widget /Rect [20 20 30 30] /AS /blue "
                + "/AP << /N << /Off 20 0 R /blue 20 0 R >> >> >>",  // 11
            "<< /FT /Ch /T (list) /Ff 2097152 /Opt [[(r) (Red)] (Green)] /V [(r) (Green)] /DV (r) "
                + "/Subtype /Widget /Rect [0 40 50 80] >>",  // 12
            "<< /FT /Sig /T (sig) /Subtype /Widget /Rect [0 0 0 0] >>",  // 13
        ]
        objects += Array(repeating: "null", count: 6)
        objects.append(TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", ""))  // 20
        let doc = try open(TestPDF.build(objects))
        let fields = try doc.formFields()
        XCTAssertEqual(fields.count, 6)

        let name = fields[0]
        XCTAssertEqual(name.name, "name")
        XCTAssertEqual(name.label, "Your name")
        XCTAssertEqual(name.type, .text)
        XCTAssertEqual(name.value, "Ann")
        XCTAssertEqual(name.values, ["Ann"])
        XCTAssertEqual(name.maxLength, 20)
        XCTAssertTrue(name.flags.contains(.required))
        XCTAssertEqual(name.widgets, [FieldWidget(page: 0, rect: PageRect(x0: 10, y0: 10, x1: 110, y1: 30),
                                                  onState: "", on: false)])

        XCTAssertEqual(fields[1].name, "addr.city")
        XCTAssertEqual(fields[1].value, "Madrid\u{F1}")
        XCTAssertNil(fields[1].maxLength)
        XCTAssertEqual(fields[1].widgets.first?.page, 0)

        XCTAssertEqual(fields[2].type, .checkbox)
        XCTAssertEqual(fields[2].value, "Yes")
        XCTAssertEqual(fields[2].widgets.first?.page, 1)
        XCTAssertEqual(fields[2].widgets.first?.onState, "Yes")
        XCTAssertEqual(fields[2].widgets.first?.on, true)

        let radio = fields[3]
        XCTAssertEqual(radio.type, .radio)
        XCTAssertEqual(radio.value, "blue")
        XCTAssertEqual(radio.widgets.map(\.onState), ["red", "blue"])
        XCTAssertEqual(radio.widgets.map(\.on), [false, true])

        let list = fields[4]
        XCTAssertEqual(list.type, .list)
        XCTAssertTrue(list.flags.contains(.multiSelect))
        XCTAssertEqual(list.values, ["r", "Green"])
        XCTAssertEqual(list.defaultValue, "r")
        XCTAssertEqual(list.options, [FieldOption(exportValue: "r", display: "Red"),
                                      FieldOption(exportValue: "Green", display: "Green")])

        XCTAssertEqual(fields[5].type, .signature)
        XCTAssertFalse(fields[5].isSigned)
        XCTAssertEqual(fields[5].value, "")

        XCTAssertEqual(try open(TestPDF.pages([""])).formFields(), [])
    }

    func testFormInfo() throws {
        let none = try open(TestPDF.pages([""])).formInfo()
        XCTAssertEqual(none, FormInfo(xfa: .none, needsRendering: false, hasCalculations: false, hasScripts: false,
                                      fieldCount: 0, hasDocumentScripts: false))

        // XFA only, with a field.
        let xfa = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /NeedsRendering true /AcroForm << /Fields [5 0 R] /XFA 4 0 R >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [5 0 R] >>",
            TestPDF.stream("", "<xdp:xdp/>"),
            "<< /FT /Tx /T (a) /Subtype /Widget /Rect [0 0 10 10] /P 3 0 R >>",
        ])).formInfo()
        XCTAssertEqual(xfa.xfa, .only)
        XCTAssertTrue(xfa.needsRendering)
        XCTAssertEqual(xfa.fieldCount, 1)

        // Calculation and format scripts on fields, and a script in the open action.
        let js = "<< /S /JavaScript /JS (AFSimple_Calculate\\(\"SUM\", [\"a\"]\\);) >>"
        let scripted = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R 5 0 R] >> /OpenAction 6 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R 5 0 R] >>",
            "<< /FT /Tx /T (total) /Subtype /Widget /Rect [0 0 10 10] /AA << /C \(js) >> >>",
            "<< /FT /Tx /T (date) /Subtype /Widget /Rect [0 20 10 30] "
                + "/AA << /F << /S /JavaScript /JS (AFDate_FormatEx\\(\"dd/mm/yyyy\"\\);) >> >> >>",
            "<< /S /JavaScript /JS (app.alert\\(1\\);) >>",
        ]))
        let info = try scripted.formInfo()
        XCTAssertEqual(info.xfa, .none)
        XCTAssertTrue(info.hasCalculations)
        XCTAssertTrue(info.hasScripts)
        XCTAssertTrue(info.hasDocumentScripts)
        XCTAssertEqual(info.fieldCount, 2)
        let fields = try scripted.formFields()
        XCTAssertEqual(fields.map(\.hasCalculation), [true, false])
        XCTAssertEqual(fields.map(\.hasScripts), [false, true])

        // Field value scripts alone are not document scripts.
        let fieldsOnly = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
            "<< /FT /Tx /T (total) /Subtype /Widget /Rect [0 0 10 10] /AA << /C \(js) >> >>",
        ])).formInfo()
        XCTAssertTrue(fieldsOnly.hasCalculations)
        XCTAssertFalse(fieldsOnly.hasDocumentScripts)
    }

    func testSignatures() throws {
        // An unsigned signature field and usage rights with a damaged byte range; neither signs a revision.
        let doc = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> /Perms << /UR3 5 0 R >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
            "<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R >>",
            "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /Name (Rights) "
                + "/ByteRange [0 1 2 3] /Contents <00> >>",
        ]))
        let report = try doc.signatures()
        XCTAssertEqual(report.revisionCount, 1)
        XCTAssertEqual(report.signatures.count, 2)
        guard report.signatures.count == 2 else { return }

        let field = report.signatures[0]
        XCTAssertEqual(field.kind, .approval)
        XCTAssertEqual(field.source, .field)
        XCTAssertEqual(field.fieldName, "Author")
        XCTAssertFalse(field.isSigned)
        XCTAssertEqual(field.signer, "")
        XCTAssertEqual(field.mdpLevel, 0)
        XCTAssertNil(field.revision)
        XCTAssertEqual(field.changes, [])
        XCTAssertEqual(field.verdict, .unchanged)
        XCTAssertEqual(field.widgets, [SignatureWidget(page: 0, rect: PageRect(x0: 0, y0: 0, x1: 0, y1: 0),
                                                       visible: false)])

        let rights = report.signatures[1]
        XCTAssertEqual(rights.kind, .usageRights)
        XCTAssertEqual(rights.source, .perms)
        XCTAssertEqual(rights.fieldName, "")
        XCTAssertEqual(rights.signer, "Rights")
        XCTAssertEqual(rights.filter, "Adobe.PPKLite")
        XCTAssertEqual(rights.subFilter, "adbe.pkcs7.detached")
        XCTAssertFalse(rights.byteRangeOk)
        XCTAssertFalse(rights.coversRevision)
        XCTAssertNil(rights.revision)
        XCTAssertEqual(rights.verdict, .unchanged)
        XCTAssertEqual(rights.widgets, [])

        let none = try open(TestPDF.pages([""])).signatures()
        XCTAssertEqual(none, SignatureReport(revisionCount: 1, signatures: []))
    }

    func testRevisions() throws {
        // A form with an empty field "Name", then an incremental update that fills it in.
        let base = TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
            "<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R >>",
        ])
        var pdf = String(decoding: base, as: UTF8.self)
        let prev = pdf[pdf.range(of: "startxref\n", options: .backwards)!.upperBound...]
            .prefix { $0.isNumber }
        let object = pdf.utf8.count
        pdf += "4 0 obj\n<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R /V (Ana) >>\nendobj\n"
        let xref = pdf.utf8.count
        pdf += "xref\n4 1\n" + String(format: "%010d 00000 n \n", object)
        pdf += "trailer\n<< /Size 5 /Root 1 0 R /Prev \(prev) >>\nstartxref\n\(xref)\n%%EOF\n"
        let data = Data(pdf.utf8)

        func name(_ doc: Document) throws -> String? {
            try doc.formFields().first { $0.name == "Name" }?.value
        }
        func notARevision(_ doc: Document, _ index: Int, line: UInt = #line) {
            XCTAssertThrowsError(try doc.revision(at: index), line: line) {
                XCTAssertEqual(($0 as? LeyendaError)?.status, .argument, line: line)
            }
        }

        var doc: Document? = try open(data)
        let revisions = try doc!.revisions()
        XCTAssertEqual(revisions, [Revision(length: UInt64(base.count), objects: 4, freed: 0),
                                   Revision(length: UInt64(data.count), objects: 1, freed: 0)])
        XCTAssertEqual(try name(doc!), "Ana")
        notARevision(doc!, 2)
        notARevision(doc!, -1)

        // The revision keeps the bytes alive after the document is gone.
        let first = try doc!.revision(at: 0)
        doc!.close()
        doc = nil
        XCTAssertEqual(try first.revisions().count, 1)
        XCTAssertEqual(try name(first), "")
        notARevision(first, 1)
    }

    // MARK: - Fonts

    func testFonts() throws {
        let doc = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [] /DR << /Font << /ZaDb 12 0 R >> >> >> >>",
            "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                + "/Resources << /Font << /F1 5 0 R /F2 6 0 R >> >> >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                + "/Resources << /Font << /F1 5 0 R /C 9 0 R >> >> >>",
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",  // 5
            "<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Arial-BoldMT /FontDescriptor 7 0 R "  // 6
                + "/Encoding << /BaseEncoding /WinAnsiEncoding /Differences [32 /space] >> >>",
            "<< /Type /FontDescriptor /FontName /ABCDEF+Arial-BoldMT /Flags 32 /FontFile2 8 0 R >>",  // 7
            TestPDF.stream("", "not a font program"),  // 8
            "<< /Type /Font /Subtype /Type0 /BaseFont /GHIJKL+MSGothic /Encoding /Identity-H "  // 9
                + "/DescendantFonts [10 0 R] >>",
            "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /GHIJKL+MSGothic /FontDescriptor 11 0 R >>",  // 10
            "<< /Type /FontDescriptor /FontName /GHIJKL+MSGothic /Flags 4 /FontFile2 8 0 R >>",  // 11
            "<< /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >>",  // 12
        ]))
        let fonts = try doc.fonts()
        XCTAssertEqual(fonts.map(\.name), ["Helvetica", "Arial-BoldMT", "MSGothic", "ZapfDingbats"])
        let helv = fonts[0]
        XCTAssertEqual(helv.type, .type1)
        XCTAssertFalse(helv.embedded)
        XCTAssertFalse(helv.subset)
        XCTAssertFalse(helv.substitute.isEmpty)
        XCTAssertEqual(helv.encoding, "WinAnsiEncoding")
        XCTAssertEqual(helv.page, 0)
        let arial = fonts[1]
        XCTAssertEqual(arial.type, .trueType)
        XCTAssertTrue(arial.embedded)
        XCTAssertTrue(arial.subset)
        XCTAssertEqual(arial.substitute, "")
        XCTAssertEqual(arial.encoding, "custom")
        let gothic = fonts[2]
        XCTAssertEqual(gothic.type, .cidType2)
        XCTAssertTrue(gothic.composite)
        XCTAssertEqual(gothic.encoding, "Identity-H")
        XCTAssertEqual(gothic.page, 1)
        XCTAssertNil(fonts[3].page)  // only in the form's default resources

        let cancel = try CancelToken()
        cancel.fire()
        XCTAssertThrowsError(try doc.fonts(cancel: cancel)) { error in
            XCTAssertEqual((error as? LeyendaError)?.status, .cancelled)
        }
    }

    // MARK: - Structure

    func testStructure() throws {
        let doc = try open(TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Marked true >> /StructTreeRoot 5 0 R /Lang (en-US) >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /StructParents 0 /Resources << "
                + "/Font << \(TestPDF.helvetica) >> /XObject << /Im0 10 0 R >> /Properties << /fig << /MCID 2 >> >> >> >>",
            TestPDF.stream("", "/H1 << /MCID 0 >> BDC BT /F1 20 Tf 40 700 Td (Title) Tj ET EMC "
                + "/P << /MCID 1 >> BDC BT /F1 10 Tf 40 680 Td (Body text) Tj ET EMC "
                + "/Figure /fig BDC q 100 0 0 50 40 500 cm /Im0 Do Q EMC "
                + "/Artifact BMC BT /F1 8 Tf 40 20 Td (Footer) Tj ET EMC"),
            "<< /Type /StructTreeRoot /K 6 0 R /RoleMap << /Heading1 /H1 /MyPara /Para /Para /P >> >>",
            "<< /Type /StructElem /S /Document /P 5 0 R /K [7 0 R 8 0 R 9 0 R] >>",
            "<< /Type /StructElem /S /Heading1 /P 6 0 R /Pg 3 0 R /K 0 /T (Intro) >>",
            "<< /Type /StructElem /S /MyPara /P 6 0 R /Pg 3 0 R /K [1 << /Type /OBJR /Obj 11 0 R >>] /Lang (es-ES) "
                + "/ActualText (Body text!) >>",
            "<< /Type /StructElem /S /Figure /P 6 0 R /Pg 3 0 R /K [<< /Type /MCR /MCID 2 >> 6 0 R] /Alt (A chart) "
                + "/A << /O /Layout /BBox [140 550 40 500] >> >>",
            TestPDF.stream("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray "
                + "/BitsPerComponent 8 /Filter /ASCIIHexDecode", "80808080>"),
            "<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] >>",
        ]))
        let s = try doc.structure()
        XCTAssertTrue(s.marked)
        XCTAssertEqual(s.elements.count, 4)
        let root = s.elements[0]
        XCTAssertEqual(root.type, "Document")
        XCTAssertEqual(root.role, "Document")
        XCTAssertNil(root.parent)
        XCTAssertEqual(root.lang, "en-US")
        XCTAssertEqual(root.items, [.element(1), .element(2), .element(3)])
        let h = s.elements[1]
        XCTAssertEqual(h.type, "Heading1")
        XCTAssertEqual(h.role, "H1")
        XCTAssertEqual(h.title, "Intro")
        XCTAssertEqual(h.parent, 0)
        XCTAssertEqual(h.depth, 1)
        XCTAssertEqual(h.page, 0)
        let p = s.elements[2]
        XCTAssertEqual(p.role, "P")
        XCTAssertEqual(p.lang, "es-ES")
        XCTAssertEqual(p.actualText, "Body text!")
        XCTAssertEqual(p.items, [.content(page: 0, mcid: 1, inForm: false), .object(page: 0, objectNumber: 11)])
        let fig = s.elements[3]
        XCTAssertEqual(fig.alt, "A chart")
        XCTAssertEqual(fig.bbox, PageRect(x0: 40, y0: 500, x1: 140, y1: 550))
        XCTAssertEqual(fig.items, [.content(page: 0, mcid: 2, inForm: false)])  // the cycle is cut
        XCTAssertNil(h.bbox)

        // Marked content in the page text and images.
        let page = try doc.page(0)
        let text = try page.text()
        let body = try XCTUnwrap(try text.markedContent(1))
        XCTAssertEqual(try text.string(body), "Body text")
        XCTAssertEqual(try text.string(XCTUnwrap(try text.markedContent(0))), "Title")
        XCTAssertNil(try text.markedContent(2))
        XCTAssertNil(try text.markedContent(1, from: body.upperBound))
        let footer = try XCTUnwrap(try text.find("Footer"))
        XCTAssertNil(try text.character(footer.lowerBound).mcid)
        XCTAssertEqual(try text.character(body.lowerBound).mcid, 1)
        XCTAssertEqual(try page.images().first?.mcid, 2)

        let untagged = try open(TestPDF.pages(["BT /F1 10 Tf 40 700 Td (Plain) Tj ET"],
                                              resources: "/Font << \(TestPDF.helvetica) >>")).structure()
        XCTAssertFalse(untagged.marked)
        XCTAssertEqual(untagged.elements, [])
    }

    // MARK: - Images

    func testImages() throws {
        let hex = (0..<16).map { String(format: "%02x", $0 * 16) }.joined() + ">"
        let doc = try open(TestPDF.pages(
            ["q 200 0 0 200 100 150 cm /Im0 Do Q q 1 0 0 1 400 600 cm /Fm0 Do Q 0 0 1 1 re W n q 10 0 0 10 0 0 cm /Im0 Do Q"],
            resources: "/XObject << /Im0 5 0 R /Fm0 6 0 R >>",
            extra: [
                TestPDF.stream("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceGray "
                    + "/BitsPerComponent 8 /Filter /ASCIIHexDecode", hex),
                TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 1 1] /Matrix [50 0 0 25 0 0] "
                    + "/Resources << /XObject << /Im0 5 0 R >> >>", "/Im0 Do"),
            ]))
        let images = try doc.page(0).images()
        XCTAssertEqual(images.count, 3)
        XCTAssertEqual(images[0].rect, PageRect(x0: 100, y0: 150, x1: 300, y1: 350))
        XCTAssertEqual(images[0].width, 4)
        XCTAssertEqual(images[0].height, 4)
        XCTAssertFalse(images[0].stencil)
        XCTAssertNil(images[0].mcid)
        XCTAssertEqual(images[1].rect, PageRect(x0: 400, y0: 600, x1: 450, y1: 625))
        XCTAssertEqual(images[1].matrix, Matrix(a: 50, b: 0, c: 0, d: 25, e: 400, f: 600))
        XCTAssertEqual(try open(TestPDF.pages([""])).page(0).images(), [])
    }

    // MARK: - Repairs, problems and dropped content

    static let repairContent = "BT /F1 12 Tf 10 10 Td (Hi) Tj ET q 20 0 0 20 50 50 cm /Im1 Do Q /X1 Do 0 0 m 10 10 l S\n"

    static func repairPDF(_ content: String = repairContent) -> Data {
        TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Resources << /Font << /F1 5 0 R >> "
                + "/XObject << /X1 6 0 R /Im1 7 0 R >> >> /Contents 4 0 R >>",
            TestPDF.stream("", content),
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
            TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 0 5 5 re f"),
            TestPDF.stream("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray "
                + "/BitsPerComponent 8 /Filter /ASCIIHexDecode", "00ffff00>"),
        ])
    }

    /// Opens the file, loads and renders every page, and returns the repairs and the problems of all pages.
    func inspect(_ data: Data) throws -> (repairs: [Repair], problems: PageProblems, repaired: Bool) {
        let doc = try open(data)
        try doc.completePages()
        var problems: PageProblems = []
        for i in 0..<(try doc.pageCount) {
            let page = try doc.page(i)
            _ = try page.render(width: 64)
            problems.formUnion(try page.problems)
            XCTAssertEqual(try page.dropped, [])
        }
        return (try doc.repairs(), problems, try doc.info().repaired)
    }

    func testRepairsAndProblems() throws {
        let healthy = try inspect(Self.repairPDF())
        XCTAssertEqual(healthy.repairs, [])
        XCTAssertEqual(healthy.problems, [])
        XCTAssertFalse(healthy.repaired)

        // Cut before startxref: the cross-reference is rebuilt.
        let bytes = Self.repairPDF()
        let cut = bytes.prefix(upTo: try XCTUnwrap(bytes.range(of: Data("startxref".utf8))).lowerBound)
        let truncated = try inspect(Data(cut))
        XCTAssertTrue(truncated.repaired)
        XCTAssertEqual(truncated.repairs, [Repair(code: .xrefRebuilt, count: 1), Repair(code: .truncated, count: 1)])
        XCTAssertEqual(truncated.problems, [])

        XCTAssertEqual(try inspect(Self.repairPDF(Self.repairContent + "0 0 m 10 10 lx S\n")).problems, .contentSyntax)
        XCTAssertEqual(try inspect(Self.repairPDF(Self.repairContent + "/X9 Do\n")).problems, .missingResource)
    }

    func testDroppedContent() throws {
        // A form that draws itself 30 levels deep through distinct objects passes the form depth limit.
        let forms = (0..<30).map { k in
            TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F \(6 + k) 0 R >> >>",
                           k == 29 ? "0 0 1 1 re f" : "/F Do")
        }
        let doc = try open(TestPDF.pages(["/F Do"], resources: "/XObject << /F 5 0 R >>",
                                         extra: forms))
        let page = try doc.page(0)
        _ = try page.render(width: 60)
        XCTAssertTrue(try page.dropped.contains(.formDepth))
        XCTAssertEqual(try page.problems, [])
    }

    // MARK: - Text details

    func testCharactersHitWordAndSelection() throws {
        let doc = try open(TestPDF.pages(
            ["BT /F1 20 Tf 72 700 Td [(Hello) -400 (World)] TJ ( again) Tj 0 -24 Td (second line) Tj "
                + "0 -200 Td (Far \\351t\\351) Tj ET"],
            resources: "/Font << \(TestPDF.helvetica) >>"))
        let text = try doc.page(0).text()
        XCTAssertEqual(try text.string(), "Hello World again\nsecond line\n\nFar \u{E9}t\u{E9}")
        let h = try text.character(0)
        XCTAssertEqual(h.codePoint, UInt32(("H" as Unicode.Scalar).value))
        XCTAssertEqual(h.scalar, "H")
        XCTAssertEqual(h.quad.x0, 72, accuracy: 0.01)
        XCTAssertEqual(h.quad.y0, 700 - 0.2 * 20, accuracy: 1.5)
        XCTAssertGreaterThan(h.quad.y3, 710)
        XCTAssertEqual(h.fontSize, 20, accuracy: 0.01)
        XCTAssertEqual(h.line, 0)
        XCTAssertEqual(h.block, 0)
        XCTAssertEqual(h.flags, [])
        let space = try text.character(5)  // the space TJ made
        XCTAssertEqual(space.scalar, " ")
        XCTAssertTrue(space.flags.contains(.synthetic))
        let second = try XCTUnwrap(try text.find("second"))
        XCTAssertEqual(try text.character(second.lowerBound).line, 1)
        let far = try XCTUnwrap(try text.find("Far"))
        XCTAssertEqual(try text.character(far.lowerBound).line, 2)
        XCTAssertEqual(try text.character(far.lowerBound).block, 1)
        XCTAssertThrowsError(try text.character(try text.count))
        let all = try text.characters()
        XCTAssertEqual(all.count, try text.count)
        XCTAssertEqual(String(String.UnicodeScalarView(all.compactMap(\.scalar))), try text.string())
        XCTAssertEqual(try text.characters(0..<5).compactMap(\.scalar).map(String.init).joined(), "Hello")

        let font = try XCTUnwrap(try text.font(h.font))
        XCTAssertEqual(font.name, "Helvetica")
        XCTAssertEqual(font.style, [])
        XCTAssertNil(try text.font(99))

        // Hit testing: the middle of "W", and a point near but outside the text.
        let world = try XCTUnwrap(try text.find("World"))
        let w = try text.character(world.lowerBound)
        XCTAssertEqual(try text.hit(x: (w.quad.x0 + w.quad.x2) / 2, y: (w.quad.y0 + w.quad.y2) / 2), world.lowerBound)
        XCTAssertNil(try text.hit(x: 300, y: 400, tolerance: 5))
        XCTAssertEqual(try text.hit(x: 71, y: 705, tolerance: 5), 0)
        XCTAssertEqual(try text.word(at: world.lowerBound + 2), world)
        XCTAssertNil(try text.word(at: 5))

        // Selection across the line break: one quad per line.
        let again = try XCTUnwrap(try text.find("again"))
        let line = try XCTUnwrap(try text.find("line"))
        let quads = try text.selection(again.lowerBound..<line.upperBound)
        XCTAssertEqual(quads.count, 2)
        XCTAssertLessThan(quads[1].y0, quads[0].y0 - 20)
        XCTAssertEqual(try text.selection(0..<0), [])
    }

    func testBlocks() throws {
        let resources = "/Font << \(TestPDF.helvetica) "
            + "/F2 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >> >>"
        let content = "BT /F1 8 Tf 40 780 Td (Annual report) Tj ET "
            + "BT /F2 20 Tf 40 720 Td (Results) Tj ET "
            + "BT /F1 10 Tf 40 690 Td (Sales grew in every region and the infor-) Tj ET "
            + "BT /F1 10 Tf 40 678 Td (mation is final for all of them.) Tj ET "
            + "BT /F2 12 Tf 40 640 Td (Regions) Tj ET "
            + "BT /F1 10 Tf 40 620 Td (\\225 North) Tj ET "
            + "BT /F1 10 Tf 40 608 Td (\\225 South) Tj ET "
            + "BT /F1 9 Tf 40 520 Td (Figure 2. Sales by region) Tj ET "
            + "BT /F1 8 Tf 290 20 Td (12) Tj ET"
        let text = try open(TestPDF.pages([content], resources: resources)).page(0).text()
        let blocks = try text.blocks()
        XCTAssertEqual(blocks.map(\.kind), [.header, .heading, .paragraph, .heading, .listItem, .listItem, .caption,
                                            .footer])
        let heading = blocks[1]
        XCTAssertEqual(heading.level, 1)
        XCTAssertTrue(heading.bold)
        XCTAssertEqual(heading.fontSize, 20)
        XCTAssertEqual(try text.string(heading.characters), "Results")
        XCTAssertEqual(blocks[3].level, 2)
        XCTAssertFalse(blocks[2].bold)
        XCTAssertFalse(blocks[2].rightToLeft)
        XCTAssertNil(blocks[2].table)
        XCTAssertNil(blocks[2].element)
        XCTAssertEqual(try text.plain(blocks[2].characters),
                       "Sales grew in every region and the information is final for all of them.")
        XCTAssertTrue(blocks[2].rect.contains(x: 50, y: 685))
        XCTAssertEqual(try text.character(blocks[2].characters.lowerBound).block, 2)
        let bold = try XCTUnwrap(try text.font(try text.character(heading.characters.lowerBound).font))
        XCTAssertEqual(bold.name, "Helvetica-Bold")
        XCTAssertEqual(bold.style, .bold)
    }

    func testRenderOptions() throws {
        let doc = try open(TestPDF.pages(["0 g 0.05 w 10 10.5 m 500 10.5 l S"]))
        let page = try doc.page(0)
        let opaque = try page.render(width: 600)
        let coverage = try page.render(width: 600, thinLines: .coverage)
        let balanced = try page.render(width: 600, thinLines: .balanced)
        let y = 789
        XCTAssertLessThan(opaque.pixel(x: 200, y: y).r, 64)  // drawn 1 pixel opaque
        XCTAssertGreaterThan(coverage.pixel(x: 200, y: y).r, 200)  // drawn by its coverage
        XCTAssertLessThan(balanced.pixel(x: 200, y: y).r, 64)  // alone: drawn as the default
    }

    func testContentBox() throws {
        let doc = try open(TestPDF.pages(["0.93 0.88 0.72 rg 0 0 600 800 re f 0 g 100 200 50 60 re f",
                                          "0.9 g 0 0 600 800 re f"]))
        let box = try XCTUnwrap(try doc.page(0).contentBox(resolution: 4))
        XCTAssertEqual(box.x0, 100, accuracy: 0.25); XCTAssertEqual(box.y0, 200, accuracy: 0.25)
        XCTAssertEqual(box.x1, 150, accuracy: 0.25); XCTAssertEqual(box.y1, 260, accuracy: 0.25)
        XCTAssertNil(try doc.page(1).contentBox())
        XCTAssertThrowsError(try doc.page(0).contentBox(threshold: 0))
    }

    func testObjectAt() throws {
        let doc = try open(TestPDF.pages(["1 0 0 rg 100 100 50 50 re f 0 0 1 RG 3 w 0 125 m 200 125 l S"]))
        let page = try doc.page(0)
        let line = try XCTUnwrap(try page.object(atX: 120, y: 126))
        XCTAssertEqual(line.kind, .path)
        XCTAssertTrue(line.stroked); XCTAssertEqual(line.strokeColor, 0xFF00_00FF); XCTAssertEqual(line.lineWidth, 3, accuracy: 1e-9)
        let square = try XCTUnwrap(try page.object(atX: 120, y: 140))
        XCTAssertTrue(square.filled); XCTAssertEqual(square.fillColor, 0xFFFF_0000); XCTAssertNil(square.layer)
        XCTAssertNil(try page.object(atX: 300, y: 300))
        XCTAssertNotNil(try page.object(atX: 205, y: 125, tolerance: 6))
    }

    func testSnap() throws {
        let doc = try open(TestPDF.pages(["50 50 m 150 150 l S 50 150 m 150 50 l S"]))
        let page = try doc.page(0)
        let cross = try XCTUnwrap(try page.snap(x: 103, y: 98, radius: 6))
        XCTAssertEqual(cross.kind, .intersection)
        XCTAssertEqual(cross.x, 100, accuracy: 1e-9); XCTAssertEqual(cross.y, 100, accuracy: 1e-9)
        XCTAssertEqual(try page.snap(x: 53, y: 52, radius: 6)?.kind, .endpoint)
        XCTAssertNil(try page.snap(x: 103, y: 98, radius: 6, kinds: .endpoint))
        XCTAssertNil(try page.snap(x: 300, y: 300, radius: 6))
    }

    func testDiff() throws {
        let doc = try open(TestPDF.pages(["0 0 1 rg 20 20 60 40 re f", "0 0 1 rg 20 20 60 40 re f 0 g 100 100 30 30 re f"]))
        let a = try doc.page(0), b = try doc.page(1)
        XCTAssertTrue(try a.diff(with: a).regions.isEmpty)
        let d = try a.diff(with: b)
        XCTAssertEqual(d.regions.count, 1)
        XCTAssertEqual(d.regions.first?.kind, .added)
        XCTAssertEqual(d.regions.first?.pixels, 3600)
        XCTAssertEqual(d.regions.first?.x0 ?? 0, 100, accuracy: 0.75)
        XCTAssertEqual(d.mask.count, d.width * d.height)
        XCTAssertEqual(d.mask.filter { $0 == PageDiff.Kind.added.rawValue }.count, 3600)
        XCTAssertEqual(try b.diff(with: a).regions.first?.kind, .removed)
        XCTAssertThrowsError(try a.diff(with: b, options: DiffOptions(threshold: 0)))
    }

    func testImageTextLines() throws {
        let doc = try open(TestPDF.pages(["1 0 0 rg 0 0 300 400 re f"]))
        XCTAssertTrue(try doc.page(0).imageTextLines().lines.isEmpty)
        XCTAssertThrowsError(try doc.page(0).imageTextLines(resolution: 0))
        var grey = Data(repeating: 230, count: 400 * 120)
        for r in 0..<3 {  // baselines at rows 30, 65, 100; a space every sixth mark
            var x = 10
            for k in 0..<24 {
                let h = k % 5 == 1 ? 18 : 12, wd = 2 + k % 3
                for y in (30 + 35 * r - h)..<(30 + 35 * r) {
                    grey.replaceSubrange(y * 400 + x ..< y * 400 + x + wd, with: repeatElement(20, count: wd))
                }
                x += wd + (k % 6 == 5 ? 12 : 3)
            }
        }
        let t = try ImageTextLines(grey: grey, width: 400, height: 120, stride: 400)
        XCTAssertEqual(t.lines.count, 3)
        XCTAssertEqual(t.words.count, 12)
        let line = t.lines[1]
        XCTAssertEqual(line.firstWord, 4); XCTAssertEqual(line.wordCount, 4)
        XCTAssertEqual(line.by0, 65, accuracy: 1); XCTAssertEqual(line.xHeight, 12, accuracy: 1)
        XCTAssertEqual(t.words[4].line, 1)
        XCTAssertThrowsError(try ImageTextLines(grey: grey, width: 400, height: 120, stride: 100))
        XCTAssertThrowsError(try ImageTextLines(grey: grey.prefix(1000), width: 400, height: 120, stride: 400))
    }

    func testHandwriting() throws {
        // joined-up writing: words of loops (a prolate cycloid) whose heights and baseline wander
        var seed: UInt32 = 7, x = 40.0
        func rnd() -> Double { seed = seed &* 1_103_515_245 &+ 12345; return Double((seed >> 16) & 0x7fff) / 32767 }
        var cursive = "0.1 0.2 0.7 RG 1 w 1 J 1 j "
        for w in 0..<5 {
            let loops = 3 + Int(rnd() * 4), drift = (rnd() - 0.5) * 3
            for i in 0...(loops * 16) {
                let t = Double(i) * 2 * Double.pi / 16, h = 5 + 3 * sin(t * 0.37 + Double(w)) + 2 * rnd()
                cursive += String(format: i == 0 ? "%.2f %.2f m " : "%.2f %.2f l ", x + 1.1 * t - 2.2 * sin(t),
                                  150 + drift * t / (Double(loops) * 6.28) + h * 0.5 * (1 - cos(t)))
            }
            cursive += "S "
            x += 1.1 * Double(loops) * 6.28 + 9
        }
        // print in a Type 3 font of stroked letter shapes (drawn without substitute fonts)
        let lower = "abcdefghijklmnopqrstuvwxyz".map { "bdfhklt".contains($0) ? "/t" : "/x" }.joined(separator: " ")
        let font = "/F1 << /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
            + "/CharProcs << /x 5 0 R /t 6 0 R /sp 7 0 R >> /Encoding << /Type /Encoding /Differences [32 /sp 65 "
            + Array(repeating: "/t", count: 26).joined(separator: " ") + " 97 \(lower)] >> /FirstChar 32 /LastChar 122 "
            + "/Widths [\((32...122).map { $0 == 32 ? "280" : "560" }.joined(separator: " "))] >>"
        let glyphs = [TestPDF.stream("", "560 0 0 0 480 520 d1 60 0 70 520 re f 350 0 70 520 re f 60 450 360 70 re f"),
                      TestPDF.stream("", "560 0 0 0 480 720 d1 60 0 70 720 re f 350 0 70 520 re f 60 450 360 70 re f"),
                      TestPDF.stream("", "280 0 d0")]
        let text = "BT /F1 12 Tf 40 250 Td (The quick brown fox jumps) Tj 0 -20 Td (over the lazy dog again) Tj "
            + "0 -20 Td (and runs into the woods) Tj ET"
        let doc = try open(TestPDF.pages([text + " " + cursive], resources: "/Font << \(font) >>", extra: glyphs))
        let page = try doc.page(0)
        XCTAssertEqual(try page.handwriting().count, 0)
        let regions = try page.handwriting(resolution: 3, allPages: true)
        XCTAssertTrue(regions.contains { !$0.handwritten && abs(($0.rect.y0 + $0.rect.y1) / 2 - 254) < 6 }, "\(regions)")
        // the printed rows span y 208 to 262
        XCTAssertFalse(regions.contains { $0.handwritten && $0.rect.y1 > 208 && $0.rect.y0 < 262 }, "\(regions)")
        XCTAssertTrue(regions.allSatisfy {
            $0.rect.x0 <= $0.rect.x1 && $0.rect.y0 <= $0.rect.y1 && $0.confidence >= 0.5 && $0.confidence <= 1
        }, "\(regions)")
        XCTAssertThrowsError(try page.handwriting(resolution: -1)) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
    }

    func testLoader() throws {
        var big = "0 0 1 RG "
        var i = 0
        while big.utf8.count < 300_000 { big += "\(i % 600) \(i * 7 % 800) m \(i * 3 % 600) \(i * 11 % 800) l S\n"; i += 1 }
        let bytes = TestPDF.pages(["1 0 0 rg 100 100 200 200 re f", "0 1 0 rg 100 100 200 200 re f", big])
        let whole = try open(bytes)
        let loader = try Loader(context: context, length: UInt64(bytes.count))
        func serve() throws -> Bool {
            let need = try loader.needed
            for r in need { try loader.add(bytes.subdata(in: Int(r.lowerBound)..<Int(r.upperBound)), at: r.lowerBound) }
            return !need.isEmpty
        }
        var doc: Document?
        for _ in 0..<32 {
            doc = try loader.open()
            if doc != nil { break }
            if !(try serve()) { break }
        }
        let d = try XCTUnwrap(doc)
        XCTAssertThrowsError(try d.page(2)) { XCTAssertEqual(($0 as? LeyendaError)?.status, .pending) }
        for _ in 0..<32 where !(try d.isPageReady(1)) { if !(try serve()) { break } }
        XCTAssertTrue(try d.isPageReady(1))
        XCTAssertLessThan(try loader.received, UInt64(bytes.count / 2))
        XCTAssertEqual(try d.page(1).render(width: 60).pixels, try whole.page(1).render(width: 60).pixels)
        try loader.add(bytes, at: 0)
        XCTAssertTrue(try loader.isComplete)
        XCTAssertTrue(try loader.needed.isEmpty)
        XCTAssertTrue(try d.isPageReady(2))
    }

    func testDisplayProfile() throws {
        let srgb = try XCTUnwrap(CGColorSpace(name: CGColorSpace.sRGB)?.copyICCData() as Data?)
        let p3 = try XCTUnwrap(CGColorSpace(name: CGColorSpace.displayP3)?.copyICCData() as Data?)
        XCTAssertTrue(try DisplayProfile(icc: srgb).isSRGB)
        let display = try DisplayProfile(icc: p3)
        XCTAssertFalse(try display.isSRGB)
        let red = try display.color(0xFF0000)
        XCTAssertLessThan(abs(Int(red >> 16) - 0xEA), 4)
        XCTAssertEqual(try display.color(0xFFFFFF), 0xFFFFFF)
        let doc = try open(TestPDF.pages(["1 0 0 rg 0 0 600 800 re f"]))
        let bm = try doc.page(0).render(width: 10, display: display)
        XCTAssertLessThan(abs(Int(bm.pixels[0]) - Int(red >> 16)), 2)
        XCTAssertThrowsError(try DisplayProfile(icc: Data(count: 200)))
    }

    func testMeasurement() throws {
        let vp = "/VP [<< /Type /Viewport /BBox [0 0 300 300] /Name (Plan) "
            + "/Measure << /Type /Measure /Subtype /RL /R (1 in = 36 ft) /X [<< /U (ft) /C 0.5 >>] /D [<< /U (ft) /C 0.5 >>] "
            + "/A [<< /U (sq ft) /C 0.25 >>] >> >> << /Type /Viewport /BBox [300 300 600 700] /Name (Map) /Measure << "
            + "/Type /Measure /Subtype /GEO /LPTS [0 1 0 0 1 0 1 1] /GPTS [41 2 40 2 40 3 41 3] /PDU [/KM /SQKM /DEG] >> >>]"
        let doc = try open(TestPDF.build(["<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                                          "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] \(vp) >>"]))
        let page = try doc.page(0)
        let vps = try page.viewports()
        XCTAssertEqual(vps.count, 2)
        XCTAssertEqual(vps[0].kind, .scale); XCTAssertEqual(vps[0].ratio, "1 in = 36 ft"); XCTAssertEqual(vps[1].lengthUnits, "km")
        XCTAssertEqual(try page.viewport(atX: 400, y: 400), 1)
        let len = try page.measureLength([(0, 0), (30, 40)])
        XCTAssertEqual(len.kind, .scale); XCTAssertEqual(len.value, 25, accuracy: 1e-9); XCTAssertEqual(len.units, "ft")
        XCTAssertEqual(try page.measureArea([(0, 0), (30, 0), (30, 40)]).value, 150, accuracy: 1e-9)
        let p = try page.measurePoint(x: 450, y: 700)
        XCTAssertEqual(p.kind, .geo); XCTAssertEqual(p.latitude, 41, accuracy: 1e-9); XCTAssertEqual(p.longitude, 2.5, accuracy: 1e-9)
        let q = try page.point(latitude: 40.5, longitude: 2.5, viewport: 1)
        XCTAssertEqual(q.x, 450, accuracy: 1e-9); XCTAssertEqual(q.y, 500, accuracy: 1e-9)
        XCTAssertEqual(try page.measureLength([(300, 700), (300, 300)]).value, 111.0443, accuracy: 0.0005)
    }
}
