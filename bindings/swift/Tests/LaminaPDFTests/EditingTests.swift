// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import XCTest
@testable import LaminaPDF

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

    func testInkAddedSavedRestyledAndRemoved() throws {
        let context = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("lamina-edit-\(UUID().uuidString).pdf")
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
        func status(_ body: () throws -> Void) -> LaminaError.Status? {
            do { try body() } catch let e as LaminaError { return e.status } catch { return nil }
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
        let encrypted = try Document(context: context, data: TestPDF.encrypted, password: "user")
        XCTAssertEqual(status { try encrypted.addInk(page: 0, strokes: [InkStroke(points: [1, 2])], style: InkStyle()) },
                       .readOnly)
    }

    func testMarkupAddedReadAndChanged() throws {
        let context = try Context()
        let doc = try Document(context: context, data: Self.blank)
        func status(_ body: () throws -> Void) -> LaminaError.Status? {
            do { try body() } catch let e as LaminaError { return e.status } catch { return nil }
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
}
