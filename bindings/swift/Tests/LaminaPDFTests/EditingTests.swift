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
}
