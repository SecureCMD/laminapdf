// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import XCTest
@testable import LeyendaPDF

final class EditingTests: XCTestCase {
    /// One blank 100 x 100 page.
    static let blank = TestPDF.build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
    ])

    /// The pixel at page point (x, y) of page 0, rendered 100 pixels wide.
    func pixel(_ doc: Document, _ x: Int, _ y: Int) throws -> (r: UInt8, g: UInt8, b: UInt8, a: UInt8) {
        try doc.page(0).render(width: 100).pixel(x: x, y: 99 - y)
    }

    func testErasers() throws {
        let doc = try Document(context: try Context(), data: Self.blank)
        let id = try doc.addInk(page: 0, strokes: [InkStroke(points: [20, 50, 80, 50])],
                                style: InkStyle(red: 1, width: 2))
        let r0 = try XCTUnwrap(try doc.page(0).annotations().first?.rect)
        XCTAssertEqual(try doc.erase(page: 0, path: [50, 30, 50, 70], mode: .area), 1)
        let cut = try doc.page(0).annotations()
        XCTAssertEqual(cut.count, 1); XCTAssertEqual(cut.first?.name, id)
        XCTAssertEqual(cut.first?.rect.x0 ?? 0, r0.x0, accuracy: 0.5)
        XCTAssertEqual(cut.first?.rect.x1 ?? 0, r0.x1, accuracy: 0.5)
        XCTAssertEqual(try doc.erase(page: 0, path: [10, 50, 90, 50]), 1)
        XCTAssertEqual(try doc.page(0).annotations().count, 0)
        _ = try doc.undo()
        XCTAssertEqual(try doc.page(0).annotations().count, 1)
        XCTAssertEqual(try doc.erase(page: 0, path: [5, 95]), 0)
        XCTAssertEqual(try doc.erase(page: 0, path: [10, 50, 90, 50], highlightersOnly: true), 0)
        XCTAssertThrowsError(try doc.erase(page: 0, path: [50, 50], radius: 0)) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
        XCTAssertTrue(InkStroke.isScribble((0..<10).flatMap { [Float($0 % 2 * 40), Float($0)] }))
        XCTAssertFalse(InkStroke.isScribble([0, 0, 40, 0]))
    }

    func testInkTextStoredAndFound() throws {
        let doc = try Document(context: try Context(), data: Self.blank)
        let id = try doc.addInk(page: 0, strokes: [InkStroke(points: [10, 50, 90, 50])], style: InkStyle(width: 2))
        func quad(_ x: Double) -> Quad { Quad(x0: x, y0: 55, x1: x + 20, y1: 55, x2: x, y2: 45, x3: x + 20, y3: 45) }
        try doc.setInkText(page: 0, id: id, words: [InkWord(text: "Café", quad: quad(10)),
                                                    InkWord(text: "con", quad: quad(35)),
                                                    InkWord(text: "leche", quad: quad(60))])
        let list = try doc.page(0).annotations()
        XCTAssertEqual(list.first?.contents, "Café con leche")
        XCTAssertEqual(list.first?.inkWords.count, 3)
        XCTAssertEqual(list.first?.inkWords.last, InkWord(text: "leche", quad: quad(60)))
        let found = try list.find("cafe con")
        XCTAssertEqual(found.count, 1)
        XCTAssertEqual(found.first?.annotation, 0)
        XCTAssertEqual(found.first?.firstWord, 0)
        XCTAssertEqual(found.first?.wordCount, 2)
        XCTAssertEqual(try list.find("cafe", options: SearchOptions(matchDiacritics: true)), [])

        try doc.setInkText(page: 0, id: id, words: [])
        XCTAssertEqual(try doc.page(0).annotations().find("cafe con"), [])

        var square = Markup(kind: .square)
        square.rect = PageRect(x0: 10, y0: 10, x1: 40, y1: 40)
        let sq = try doc.addMarkup(page: 0, square)
        XCTAssertThrowsError(try doc.setInkText(page: 0, id: sq, words: [InkWord(text: "x", quad: quad(10))])) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
    }

    func testInkSnappedToText() throws {
        // every character 10 units wide: "brave" spans x 70 to 120
        let font = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths ["
            + Array(repeating: "500", count: 95).joined(separator: " ") + "] >>"
        let doc = try Document(context: try Context(), data: TestPDF.pages(["BT /F1 20 Tf 10 80 Td (Hello brave world) Tj ET"],
                                                                         resources: "/Font << \(font) >>"))
        let stroke: [Float] = (0...23).flatMap { i -> [Float] in [72 + Float(i) * 2, 78 + (i % 2 == 0 ? 0.4 : -0.4)] }
        let text = try doc.page(0).text()
        let snap = try XCTUnwrap(try text.snapInk(stroke))
        XCTAssertEqual(snap.kind, .underline)
        XCTAssertEqual(try text.string(snap.first..<snap.first + snap.count), "brave")
        XCTAssertEqual(snap.quads.count, 1)
        XCTAssertNil(try text.snapInk([200, 400, 260, 400]))

        let ink = try doc.addInk(page: 0, strokes: [InkStroke(points: stroke)], style: InkStyle(red: 1, width: 1))
        let id = try doc.snapInk(page: 0, inkID: ink, snap: snap)
        var list = try doc.page(0).annotations()
        XCTAssertEqual(list.count, 1)
        XCTAssertEqual(list.first?.type, "Underline")
        XCTAssertEqual(list.first?.name, id)
        XCTAssertEqual(list.first?.snapped, true)
        XCTAssertEqual(try doc.unsnapInk(page: 0, id: id), ink)
        list = try doc.page(0).annotations()
        XCTAssertEqual(list.first?.type, "Ink")
        XCTAssertEqual(list.first?.snapped, false)
        XCTAssertThrowsError(try doc.unsnapInk(page: 0, id: ink)) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
        XCTAssertNil(try doc.page(0).snapInkToImageText([200, 400, 260, 400]))
    }

    func testInkShapes() throws {
        let line = try XCTUnwrap(try InkShape.fit([InkStroke(points: [10, 10, 50, 30, 90, 50])]))
        XCTAssertEqual(line.kind, .line)
        XCTAssertEqual(line.points.count, 4)

        var xy: [Float] = []
        let corners: [(Float, Float)] = [(20, 20), (80, 20), (80, 60), (20, 60), (20, 20)]
        for c in 0..<4 {
            for i in 0..<20 {
                let t = Float(i) / 20, w: Float = i % 2 == 0 ? 0.75 : -0.75
                let (ax, ay) = corners[c], (bx, by) = corners[c + 1]
                xy += [ax + (bx - ax) * t + (ay == by ? 0 : w), ay + (by - ay) * t + (ay == by ? w : 0)]
            }
        }
        xy += [20, 20]
        let rect = try XCTUnwrap(try InkShape.fit([InkStroke(points: xy)]))
        XCTAssertEqual(rect.kind, .rectangle)
        XCTAssertTrue(rect.level)
        XCTAssertEqual(rect.box.x0, 20, accuracy: 3); XCTAssertEqual(rect.box.y0, 20, accuracy: 3)
        XCTAssertEqual(rect.box.x1, 80, accuracy: 3); XCTAssertEqual(rect.box.y1, 60, accuracy: 3)

        let doc = try Document(context: try Context(), data: Self.blank)
        let id = try doc.addShape(page: 0, rect, color: RGBColor(red: 0, green: 0, blue: 1), width: 2)
        let list = try doc.page(0).annotations()
        XCTAssertEqual(list.count, 1)
        XCTAssertEqual(list.first?.name, id)
        XCTAssertEqual(list.first?.type, "Square")

        var seed: UInt32 = 12345
        let scrawl: [Float] = (0..<80).map { _ in
            seed = seed &* 1_103_515_245 &+ 12345
            return Float((seed >> 16) % 100)
        }
        XCTAssertNil(try InkShape.fit([InkStroke(points: scrawl)]))
        XCTAssertThrowsError(try InkShape.fit([])) { XCTAssertEqual(($0 as? LeyendaError)?.status, .argument) }
    }

    func testAnnotationsLassoedMovedAndRestyled() throws {
        let doc = try Document(context: try Context(), data: Self.blank)
        let id = try doc.addInk(page: 0, strokes: [InkStroke(points: [20, 50, 50, 50, 80, 50])],
                                style: InkStyle(red: 1, width: 4))
        let list = try doc.page(0).annotations()
        XCTAssertEqual(try list.lasso([10, 40, 90, 40, 90, 60, 10, 60]), [0])
        XCTAssertEqual(try list.lasso([0, 0, 5, 0, 5, 5]), [])
        let r0 = try XCTUnwrap(list.first?.rect)

        try doc.transformAnnotations(page: 0, ids: [id], matrix: Matrix(a: 1, b: 0, c: 0, d: 1, e: 5, f: -10))
        let r1 = try XCTUnwrap(try doc.page(0).annotations().first?.rect)
        XCTAssertEqual(r1.x0, r0.x0 + 5, accuracy: 0.01); XCTAssertEqual(r1.y0, r0.y0 - 10, accuracy: 0.01)
        XCTAssertEqual(r1.x1, r0.x1 + 5, accuracy: 0.01); XCTAssertEqual(r1.y1, r0.y1 - 10, accuracy: 0.01)
        _ = try doc.undo()
        XCTAssertEqual(try doc.page(0).annotations().first?.rect, r0)

        try doc.restyleAnnotations(page: 0, ids: [id], color: RGBColor(red: 0, green: 0, blue: 1), width: 8)
        let restyled = try XCTUnwrap(try doc.page(0).annotations().first)
        XCTAssertEqual(restyled.color, RGBColor(red: 0, green: 0, blue: 1))
        XCTAssertGreaterThan(restyled.rect.height, r0.height)
        XCTAssertThrowsError(try doc.restyleAnnotations(page: 0, ids: [id])) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
        var line = Markup(kind: .line)
        line.points = [10, 10, 90, 90]
        let lid = try doc.addMarkup(page: 0, line)
        XCTAssertThrowsError(try doc.restyleAnnotations(page: 0, ids: [id, lid], opacity: 0.5)) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .unsupported)
        }

        let text = try Document(context: try Context(), data: TestPDF.twoPages()).page(0).text()
        XCTAssertGreaterThanOrEqual(try text.lasso([0, 0, 300, 0, 300, 200, 0, 200]).count, 1)
    }

    func testInkAddedSavedRestyledAndRemoved() throws {
        let context = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-edit-\(UUID().uuidString).pdf")
        try Self.blank.write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try Document(context: context, url: url)
        XCTAssertFalse(doc.isDirty)
        let g0 = doc.generation
        let before = try doc.page(0)

        let red = InkStyle(red: 1, width: 6)
        let id = try doc.addInk(page: 0, strokes: [InkStroke(points: [20, 50, 50, 50, 80, 50])], style: red)
        XCTAssertTrue(id.hasPrefix("lp-"))
        XCTAssertTrue(doc.isDirty)
        XCTAssertGreaterThan(doc.generation, g0)
        XCTAssertGreaterThan(doc.pageGeneration(0), before.generation)
        XCTAssertEqual(try pixel(doc, 50, 50).r, 255)
        XCTAssertEqual(try pixel(doc, 50, 50).g, 0)
        let list = try doc.page(0).annotations()
        XCTAssertEqual(list.count, 1)
        XCTAssertEqual(list.first?.type, "Ink")
        XCTAssertEqual(list.first?.name, id)

        try doc.save(to: url)
        XCTAssertFalse(doc.isDirty)
        XCTAssertEqual(try doc.fileState(), .unchanged)
        let saved = try Data(contentsOf: url)
        XCTAssertEqual(saved.prefix(Self.blank.count), Self.blank)
        let reopened = try Document(context: context, data: saved)
        XCTAssertEqual(try reopened.page(0).annotations().first?.name, id)
        XCTAssertEqual(try pixel(reopened, 50, 50).r, 255)

        try doc.setInkStyle(page: 0, id: id, style: InkStyle(blue: 1, width: 6))
        XCTAssertEqual(try pixel(doc, 50, 50).b, 255)
        XCTAssertEqual(try pixel(doc, 50, 50).r, 0)
        try doc.deleteAnnotation(page: 0, id: id)
        XCTAssertEqual(try doc.page(0).annotations().count, 0)
        XCTAssertEqual(try pixel(doc, 50, 50).g, 255)
        try doc.save(to: url)
        XCTAssertEqual(try Data(contentsOf: url).prefix(saved.count), saved)
        XCTAssertEqual(try Document(context: context, url: url).page(0).annotations().count, 0)
    }

    func testPressureAndBadInput() throws {
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        _ = try doc.addInk(page: 0, strokes: [InkStroke(points: [10, 30, 90, 30], widths: [2, 16])],
                           style: InkStyle(width: 8))
        XCTAssertEqual(try pixel(doc, 85, 35).r, 0)  // the thick end
        XCTAssertEqual(try pixel(doc, 15, 35).r, 255)  // the thin end
        func status(_ body: () throws -> Void) -> LeyendaError.Status? {
            do { try body() } catch let e as LeyendaError { return e.status } catch { return nil }
            return nil
        }
        XCTAssertEqual(status { try doc.addInk(page: 0, strokes: [], style: InkStyle()) }, .argument)
        XCTAssertEqual(status { try doc.addInk(page: 0, strokes: [InkStroke(points: [1, 2, 3])], style: InkStyle()) },
                       .argument)
        XCTAssertEqual(status {
            try doc.addInk(page: 0, strokes: [InkStroke(points: [1, 2, 3, 4], widths: [1])], style: InkStyle())
        }, .argument)
        XCTAssertEqual(status { try doc.addInk(page: 3, strokes: [InkStroke(points: [1, 2])], style: InkStyle()) },
                       .argument)
        XCTAssertEqual(status { try doc.deleteAnnotation(page: 0, id: "lp-none") }, .argument)
    }

    func testCopySavedAnew() throws {
        let context = try Context()
        let dir = FileManager.default.temporaryDirectory
        let url = dir.appendingPathComponent("leyenda-copy-src-\(UUID().uuidString).pdf")
        let copy = dir.appendingPathComponent("leyenda-copy-\(UUID().uuidString).pdf")
        defer {
            try? FileManager.default.removeItem(at: url)
            try? FileManager.default.removeItem(at: copy)
        }
        try Self.blank.write(to: url)
        let doc = try Document(context: context, url: url)
        let id = try doc.addInk(page: 0, strokes: [InkStroke(points: [20, 50, 80, 50])], style: InkStyle(red: 1, width: 6))
        try doc.saveCopy(to: copy)
        XCTAssertTrue(doc.isDirty)
        XCTAssertEqual(try Data(contentsOf: url), Self.blank)
        let reopened = try Document(context: context, url: copy)
        XCTAssertEqual(try reopened.page(0).annotations().first?.name, id)
        XCTAssertEqual(try pixel(reopened, 50, 50).r, 255)

        let encrypted = try Document(context: context, data: TestPDF.encrypted, password: "user")
        let note = try encrypted.addInk(page: 0, strokes: [InkStroke(points: [10, 10, 40, 10])], style: InkStyle())
        try encrypted.saveCopy(to: copy)
        XCTAssertThrowsError(try Document(context: context, url: copy)) { error in
            XCTAssertEqual((error as? LeyendaError)?.status, .password)
        }
        let locked = try Document(context: context, url: copy, password: "owner")
        XCTAssertTrue(try locked.info().encrypted)
        XCTAssertEqual(try locked.page(0).annotations().first?.name, note)
        try encrypted.saveCopy(to: copy, decrypt: true)
        let plain = try Document(context: context, url: copy)
        XCTAssertFalse(try plain.info().encrypted)
        XCTAssertEqual(try plain.page(0).annotations().first?.name, note)
    }

    func testMarkupAddedReadAndChanged() throws {
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        func status(_ body: () throws -> Void) -> LeyendaError.Status? {
            do { try body() } catch let e as LeyendaError { return e.status } catch { return nil }
            return nil
        }

        let defaults = Markup(kind: .stamp)
        XCTAssertEqual(defaults.text, "Approved")
        XCTAssertEqual(defaults.opacity, 1)
        XCTAssertNil(defaults.fill)

        let quad = Quad(x0: 10, y0: 40, x1: 90, y1: 40, x2: 90, y2: 52, x3: 10, y3: 52)
        var highlight = Markup(kind: .highlight)
        highlight.quads = [quad]
        highlight.contents = "Nota: ñandú ✓"
        highlight.author = "Ana"
        let hid = try doc.addMarkup(page: 0, highlight)
        XCTAssertTrue(hid.hasPrefix("lp-"))
        XCTAssertTrue(doc.isDirty)
        XCTAssertLessThan(try pixel(doc, 50, 46).b, 128)  // yellow
        var list = try doc.page(0).annotations()
        XCTAssertEqual(list.count, 1)
        XCTAssertEqual(list.first?.type, "Highlight")
        XCTAssertEqual(list.first?.name, hid)
        XCTAssertEqual(list.first?.contents, "Nota: ñandú ✓")
        XCTAssertEqual(list.first?.author, "Ana")
        XCTAssertEqual(list.first?.quads, [quad])

        var note = Markup(kind: .note)
        note.points = [10, 90]
        note.contents = "Revisar"
        let nid = try doc.addMarkup(page: 0, note)
        var freeText = Markup(kind: .freeText)
        freeText.rect = PageRect(x0: 10, y0: 60, x1: 90, y1: 80)
        freeText.text = "Hola"
        freeText.fill = RGBColor(red: 0.85, green: 0.9, blue: 1)
        let fid = try doc.addMarkup(page: 0, freeText)
        list = try doc.page(0).annotations()
        XCTAssertEqual(list.first { $0.name == nid }?.type, "Text")
        XCTAssertEqual(list.first { $0.name == nid }?.contents, "Revisar")
        XCTAssertEqual(list.first { $0.name == fid }?.type, "FreeText")

        try doc.setAnnotationContents(page: 0, id: fid, "Adiós")
        XCTAssertEqual(try doc.page(0).annotations().first { $0.name == fid }?.contents, "Adiós")
        freeText.text = "Hola de nuevo"
        try doc.setMarkup(page: 0, id: fid, freeText)
        XCTAssertEqual(try doc.page(0).annotations().first { $0.name == fid }?.type, "FreeText")
        try doc.setAnnotationContents(page: 0, id: hid, nil)
        XCTAssertEqual(try doc.page(0).annotations().first { $0.name == hid }?.contents, "")

        var square = Markup(kind: .square)
        square.rect = PageRect(x0: 10, y0: 60, x1: 90, y1: 80)
        XCTAssertEqual(status { try doc.setMarkup(page: 0, id: fid, square) }, .argument)
        XCTAssertEqual(status { try doc.addMarkup(page: 0, Markup(kind: .highlight)) }, .argument)
        var odd = Markup(kind: .line)
        odd.points = [1, 2, 3]
        XCTAssertEqual(status { try doc.addMarkup(page: 0, odd) }, .argument)
        XCTAssertEqual(status { try doc.setAnnotationContents(page: 0, id: "lp-none", "x") }, .argument)
        XCTAssertEqual(try doc.page(0).annotations().count, 3)
    }

    /// A page with a text field, a check box, a combo box and a list that allows several selections.
    static let form = TestPDF.build([
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R 8 0 R] "
            + "/DR << /Font << /Helv 4 0 R >> >> /DA (/Helv 0 Tf 0 g) >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 200 200] >>",
        "<< /Type /Page /Parent 2 0 R /Annots [5 0 R 6 0 R 7 0 R 8 0 R] >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        "<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /Rect [10 160 190 190] /P 3 0 R >>",
        "<< /Type /Annot /Subtype /Widget /FT /Btn /T (agree) /Rect [10 120 30 140] /AS /Off "
            + "/AP << /N << /Yes 9 0 R /Off 10 0 R >> >> >>",
        "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 131072 /T (size) "
            + "/Opt [[(s) (Small)] [(m) (Medium)] [(l) (Large)]] /Rect [10 80 100 100] >>",
        "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 2097152 /T (tags) /Opt [(a) (b) (c)] "
            + "/Rect [110 40 190 100] /DA (/Helv 12 Tf 0 g) >>",
        TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", "0 1 0 rg 0 0 20 20 re f"),
        TestPDF.stream("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", ""),
    ])

    func testFormFieldsSetAndSaved() throws {
        let context = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-form-\(UUID().uuidString).pdf")
        try Self.form.write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try Document(context: context, url: url)
        func values(_ d: Document, _ name: String) throws -> [String]? {
            try d.formFields().first { $0.name == name }?.values
        }
        func status(_ body: () throws -> Void) -> LeyendaError.Status? {
            do { try body() } catch let e as LeyendaError { return e.status } catch { return nil }
            return nil
        }

        try doc.setField("name", to: "Hola Ñu (1)")
        XCTAssertTrue(doc.isDirty)
        XCTAssertEqual(try values(doc, "name"), ["Hola Ñu (1)"])
        try doc.setField("agree", to: "Yes")
        XCTAssertEqual(try values(doc, "agree"), ["Yes"])
        XCTAssertEqual(try doc.formFields().first { $0.name == "agree" }?.widgets.first?.on, true)
        try doc.setField("size", to: "Medium")
        XCTAssertEqual(try values(doc, "size"), ["m"])
        try doc.setField("tags", values: ["a", "c"])
        XCTAssertEqual(try values(doc, "tags"), ["a", "c"])

        XCTAssertEqual(status { try doc.setField("missing", to: "x") }, .argument)
        XCTAssertEqual(status { try doc.setField("missing", values: ["a"]) }, .argument)
        XCTAssertEqual(status { try doc.setField("size", to: "Huge") }, .argument)
        XCTAssertEqual(status { try doc.setField("agree", to: "Maybe") }, .argument)
        XCTAssertEqual(try values(doc, "size"), ["m"])

        try doc.save(to: url)
        XCTAssertFalse(doc.isDirty)
        let reopened = try Document(context: context, url: url)
        XCTAssertEqual(try values(reopened, "name"), ["Hola Ñu (1)"])
        XCTAssertEqual(try values(reopened, "agree"), ["Yes"])
        XCTAssertEqual(try values(reopened, "size"), ["m"])
        XCTAssertEqual(try values(reopened, "tags"), ["a", "c"])

        try reopened.setField("name", to: nil)
        XCTAssertEqual(try values(reopened, "name"), [])
        try reopened.setField("tags", values: [])
        XCTAssertEqual(try values(reopened, "tags"), [])
    }

    func testPagesArrangedRotatedAndExtracted() throws {
        let context = try Context()
        // Pages told apart by width: 100, 110, 120, 130; labelled 1 to 4.
        let pdf = TestPDF.build([
            "<< /Type /Catalog /Pages 2 0 R /PageLabels << /Nums [0 << /S /D >>] >> >>",
            "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 110 100] >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 120 100] >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 130 100] >>",
        ])
        let doc = try Document(context: context, data: pdf)
        func widths(_ d: Document) throws -> [Int] { try (0..<d.pageCount).map { Int(try d.pageBox($0).width) } }
        func labels(_ d: Document) throws -> [String] { try (0..<d.pageCount).map { try d.pageLabel($0) ?? "" } }

        try doc.movePages([3], to: 1)
        XCTAssertEqual(try widths(doc), [100, 130, 110, 120])
        XCTAssertEqual(try labels(doc), ["1", "4", "2", "3"])
        try doc.deletePages([0, 2])
        XCTAssertEqual(try widths(doc), [130, 120])
        try doc.duplicatePages([1])
        XCTAssertEqual(try widths(doc), [130, 120, 120])
        try doc.rotatePages([0], by: 270)
        XCTAssertEqual(try doc.pageBox(0).rotate, 270)
        XCTAssertEqual(doc.undoCount, 4)
        XCTAssertEqual(try doc.undo(), 0)
        XCTAssertEqual(try doc.pageBox(0).rotate, 0)
        XCTAssertThrowsError(try doc.rotatePages([0], by: 45))
        XCTAssertThrowsError(try doc.deletePages([0, 1, 2]))
        XCTAssertThrowsError(try doc.arrangePages([9]))

        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-extract-\(UUID().uuidString).pdf")
        defer { try? FileManager.default.removeItem(at: url) }
        try doc.extractPages([2, 0], to: url)
        XCTAssertEqual(try widths(doc), [130, 120, 120])
        let part = try Document(context: context, url: url)
        XCTAssertEqual(try widths(part), [120, 130])
        XCTAssertEqual(try labels(part), ["3", "4"])
    }

    func testCalloutsTypewriterAndReplacedText() throws {
        let doc = try Document(context: try Context(), data: Self.blank)
        var callout = Markup(kind: .freeText)
        XCTAssertEqual(callout.intent, .box)
        XCTAssertEqual(callout.alignment, .left)
        callout.intent = .callout
        callout.rect = PageRect(x0: 50, y0: 60, x1: 95, y1: 90)
        callout.color = RGBColor(red: 1, green: 0, blue: 0)
        callout.width = 3
        callout.text = "Look"
        callout.points = [10, 10, 30, 40]
        callout.lineStart = .openArrow
        callout.alignment = .center
        try doc.addMarkup(page: 0, callout)
        XCTAssertEqual(try pixel(doc, 20, 25).r, 255)
        XCTAssertLessThan(try pixel(doc, 20, 25).g, 80)
        callout.points = []
        XCTAssertThrowsError(try doc.addMarkup(page: 0, callout))
        var replace = Markup(kind: .replace)
        replace.quads = [Quad(x0: 10, y0: 50, x1: 60, y1: 50, x2: 60, y2: 62, x3: 10, y3: 62)]
        replace.text = "new"
        let id = try doc.addMarkup(page: 0, replace)
        XCTAssertEqual(try doc.page(0).annotations().filter { $0.type == "StrikeOut" }.count, 1)
        try doc.deleteAnnotation(page: 0, id: id)
        XCTAssertEqual(try doc.page(0).annotations().filter { $0.type == "StrikeOut" }.count, 0)
        XCTAssertEqual(doc.undoCount, 3)
    }

    func testTapeFileAttachmentsAndNoteLayers() throws {
        let doc = try Document(context: try Context(), data: Self.blank)
        var tape = Markup(kind: .tape)
        tape.rect = PageRect(x0: 10, y0: 10, x1: 60, y1: 30)
        tape.color = RGBColor(red: 0, green: 0, blue: 1)
        let tid = try doc.addMarkup(page: 0, tape)
        XCTAssertEqual(try pixel(doc, 20, 20).b, 255)
        try doc.setAnnotationHidden(page: 0, id: tid, true)
        XCTAssertEqual(try pixel(doc, 20, 20).r, 255)
        var list = try doc.page(0).annotations()
        XCTAssertEqual(list[0].markupKind, .tape)
        XCTAssertTrue(list[0].flags.contains(.hidden))
        try doc.setAnnotationHidden(page: 0, id: tid, false)
        let fid = try doc.addFileAttachment(page: 0, x: 70, y: 95, data: Data("abc".utf8), fileName: "a.txt",
                                            mimeType: "text/plain", icon: .paperclip)
        try doc.setAnnotationLayer(page: 0, id: tid, "Notes")
        XCTAssertEqual(try doc.layers().layers().map(\.name), ["Notes"])
        list = try doc.page(0).annotations()
        XCTAssertEqual(list[0].layer, "Notes")
        let f = try XCTUnwrap(list.firstIndex { $0.name == fid })
        XCTAssertEqual(list[f].type, "FileAttachment")
        XCTAssertEqual(list[f].fileName, "a.txt")
        XCTAssertEqual(try list.fileContents(at: f), Data("abc".utf8))
        XCTAssertNil(list[f].markupKind)
        try doc.setAnnotationLayer(page: 0, id: tid, nil)
        XCTAssertEqual(try doc.page(0).annotations()[0].layer, "")
        XCTAssertThrowsError(try doc.setAnnotationHidden(page: 0, id: "lp-none", true))
    }

    func testXFDF() throws {
        let a = try Document(context: try Context(), data: Self.blank)
        var m = Markup(kind: .square)
        m.rect = PageRect(x0: 10, y0: 10, x1: 40, y1: 40)
        m.contents = "boxed"
        try a.addMarkup(page: 0, m)
        let xfdf = try a.exportXFDF(fileName: "a.pdf")
        XCTAssertTrue(String(decoding: xfdf, as: UTF8.self).contains("<contents>boxed</contents>"))
        let b = try Document(context: try Context(), data: Self.blank)
        let r = try b.importXFDF(xfdf)
        XCTAssertEqual(r.annotationsAdded, 1)
        XCTAssertNil(r.sameDocument)
        XCTAssertEqual(try b.importXFDF(xfdf).annotationsReplaced, 1)
        XCTAssertThrowsError(try b.importXFDF(Data("<!DOCTYPE x><xfdf/>".utf8)))
    }

    func testOutlineEditing() throws {
        let doc = try Document(context: try Context(), data: Self.blank)
        XCTAssertEqual(try doc.addOutlineItem(OutlineItemEdit(title: "One", page: 0, top: 50)), 0)
        XCTAssertEqual(try doc.addOutlineItem(OutlineItemEdit(title: "Two")), 1)
        XCTAssertEqual(try doc.addOutlineItem(parent: 0, OutlineItemEdit(title: "Inner")), 1)
        try doc.setOutlineItem(0, OutlineItemEdit(title: "First", open: true, bold: true))
        try doc.moveOutlineItem(2, before: 0)
        var titles = try doc.outline().map(\.title)
        XCTAssertEqual(titles, ["Two", "First", "Inner"])
        XCTAssertEqual(try doc.outline()[1].page, 0)
        XCTAssertThrowsError(try doc.moveOutlineItem(1, parent: 2))
        try doc.deleteOutlineItem(1)
        titles = try doc.outline().map(\.title)
        XCTAssertEqual(titles, ["Two"])
    }

    func testStampsImagesAndStickers() throws {
        XCTAssertEqual(Markup.standardStamps.count, 14)
        XCTAssertEqual(Markup.standardStamps.first, "Approved")
        var stamp = Markup.stamp("NotApproved")
        XCTAssertEqual(stamp.text, "Not Approved")
        XCTAssertGreaterThan(stamp.color.red, 0.5)
        XCTAssertEqual(Markup.stamp("Revisado").text, "Revisado")
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        stamp.rect = PageRect(x0: 5, y0: 30, x1: 95, y1: 70)
        stamp.text = "Not Approved\nJ. Doe"
        let sid = try doc.addMarkup(page: 0, stamp)
        try doc.setAnnotationRect(page: 0, id: sid, PageRect(x0: 0, y0: 0, x1: 50, y1: 20))
        // A sticker: opaque red on the left half, transparent on the right.
        var px = Data(count: 4 * 4 * 4)
        for y in 0..<4 { for x in 0..<2 { px[(y * 4 + x) * 4] = 255; px[(y * 4 + x) * 4 + 3] = 255 } }
        let kid = try doc.addImageStamp(page: 0, rect: PageRect(x0: 0, y0: 50, x1: 100, y1: 100),
                                        image: .rgba(px, width: 4, height: 4, stride: 16), contents: "Sticker")
        let bmp = try doc.page(0).render(width: 100)
        XCTAssertEqual(bmp.pixel(x: 25, y: 25).r, 255)
        XCTAssertEqual(bmp.pixel(x: 25, y: 25).g, 0)
        XCTAssertEqual(bmp.pixel(x: 75, y: 25).g, 255)
        XCTAssertNotEqual(kid, sid)
        XCTAssertThrowsError(try doc.addImageStamp(page: 0, rect: PageRect(x0: 0, y0: 0, x1: 1, y1: 1),
                                                   image: .jpeg(Data([0xFF, 0xD8, 0, 0]))))
        XCTAssertThrowsError(try doc.addImageStamp(page: 0, rect: PageRect(x0: 0, y0: 0, x1: 1, y1: 1),
                                                   image: .rgba(px, width: 4, height: 5, stride: 16)))
        XCTAssertEqual(doc.undoCount, 3)
    }

    func testMarginsBeyondThePage() throws {
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        XCTAssertEqual(try doc.pageMargins(0), .zero)
        try doc.setPageMargins(0, PageMargins(right: 50))
        XCTAssertEqual(try doc.pageBox(0).width, 150)
        XCTAssertEqual(try doc.pageMargins(0), PageMargins(right: 50))
        XCTAssertThrowsError(try doc.setPageMargins(0, PageMargins(left: -1)))
        XCTAssertThrowsError(try doc.setPageMargins(3, .zero))
        try doc.setPageMargins(0, .zero)
        XCTAssertEqual(try doc.pageBox(0).width, 100)
        XCTAssertEqual(doc.undoCount, 2)
    }

    func testPagesInsertedAndDocumentsMerged() throws {
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        func widths(_ d: Document) throws -> [Int] { try (0..<d.pageCount).map { Int(try d.pageBox($0).width) } }
        try doc.insertBlankPages(at: 0, count: 2, width: 200, height: 300, template: .grid, spacing: 10)
        try doc.insertBlankPages(at: 3)
        XCTAssertEqual(try widths(doc), [200, 200, 100, 595])
        let grid = try doc.page(0).render(width: 100)  // half scale: the grid line at y = 150 on row 74 or 75
        XCTAssertTrue([74, 75].contains { grid.pixel(x: 23, y: $0).g < 255 })
        XCTAssertEqual(grid.pixel(x: 23, y: 72).g, 255)
        var other: Document? = try Document(context: context, data: Self.blank)
        try doc.insertPages(from: other!, pages: [0, 0], at: 1)
        try doc.append(other!)
        other = nil
        XCTAssertEqual(try widths(doc), [200, 100, 100, 200, 100, 595, 100])
        XCTAssertEqual(doc.undoCount, 4)
        XCTAssertThrowsError(try doc.insertBlankPages(at: 99))
        XCTAssertThrowsError(try doc.insertBlankPages(at: 0, width: 1))
        XCTAssertThrowsError(try doc.insertPages(from: doc, at: 0))
        _ = try doc.undo()
        XCTAssertEqual(try widths(doc), [200, 100, 100, 200, 100, 595])
    }

    func testUndoAndRedoOfInk() throws {
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        func status(_ body: () throws -> Void) -> LeyendaError.Status? {
            do { try body() } catch let e as LeyendaError { return e.status } catch { return nil }
            return nil
        }
        XCTAssertFalse(doc.canUndo)
        XCTAssertFalse(doc.canRedo)
        XCTAssertEqual(status { try doc.undo() }, .argument)
        XCTAssertEqual(status { try doc.redo() }, .argument)

        let id = try doc.addInk(page: 0, strokes: [InkStroke(points: [20, 50, 50, 50, 80, 50])],
                                style: InkStyle(red: 1, width: 6))
        XCTAssertEqual(doc.undoCount, 1)
        XCTAssertTrue(doc.canUndo)
        XCTAssertEqual(try doc.undo(), 0)
        XCTAssertEqual(try doc.page(0).annotations().count, 0)
        XCTAssertEqual(try pixel(doc, 50, 50).g, 255)
        XCTAssertFalse(doc.isDirty)
        XCTAssertEqual(doc.undoCount, 0)
        XCTAssertEqual(doc.redoCount, 1)

        XCTAssertEqual(try doc.redo(), 0)
        XCTAssertEqual(try doc.page(0).annotations().first?.name, id)
        XCTAssertEqual(try pixel(doc, 50, 50).r, 255)
        XCTAssertTrue(doc.isDirty)
        XCTAssertEqual(doc.redoCount, 0)
        XCTAssertEqual(status { try doc.redo() }, .argument)
    }

    func testUndoOfFormValueBeforeAndAfterSaving() throws {
        let context = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-undo-\(UUID().uuidString).pdf")
        try Self.form.write(to: url)
        defer { try? FileManager.default.removeItem(at: url) }
        let doc = try Document(context: context, url: url)
        func values(_ d: Document, _ name: String) throws -> [String]? {
            try d.formFields().first { $0.name == name }?.values
        }

        try doc.setField("name", to: "Hola")
        XCTAssertEqual(try values(doc, "name"), ["Hola"])
        XCTAssertEqual(try doc.undo(), 0)
        XCTAssertEqual(try values(doc, "name"), [])
        XCTAssertFalse(doc.isDirty)

        try doc.redo()
        XCTAssertEqual(try values(doc, "name"), ["Hola"])
        try doc.save(to: url)
        XCTAssertFalse(doc.isDirty)
        XCTAssertEqual(doc.undoCount, 1)
        try doc.undo()
        XCTAssertEqual(try values(doc, "name"), [])
        XCTAssertTrue(doc.isDirty)
        try doc.save(to: url)
        XCTAssertEqual(try values(Document(context: context, url: url), "name"), [])
    }
}
