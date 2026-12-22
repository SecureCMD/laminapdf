// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Small PDF files written by the tests.
import Foundation

enum TestPDF {
    /// A two-page document: a title and author, an outline (a page destination and a URI), page labels
    /// ("i", then "A-3"), an XMP packet, a heading and text on each page, and a filled red square on page 1.
    static func twoPages() -> Data {
        let page1 = """
        BT /F1 24 Tf 20 160 Td (Introduction) Tj ET
        BT /F1 12 Tf 20 130 Td (The widget turns the crank.) Tj 0 -20 Td (A widget is a small part.) Tj ET
        1 0 0 rg 250 20 40 40 re f
        """
        let page2 = """
        BT /F1 24 Tf 20 160 Td (Gears) Tj ET
        BT /F1 12 Tf 20 130 Td (Gears mesh with the widget.) Tj ET
        """
        let xmp = "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\">leyenda</x:xmpmeta>"
        return build([
            "<< /Type /Catalog /Pages 2 0 R /Outlines 8 0 R /Metadata 11 0 R "
                + "/PageLabels << /Nums [0 << /S /r >> 1 << /S /D /P (A-) /St 3 >>] >> >>",
            "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources << /Font << /F1 7 0 R >> >> >>",
            stream("", page1),
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Rotate 90 /Contents 6 0 R "
                + "/Resources << /Font << /F1 7 0 R >> >> >>",
            stream("", page2),
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
            "<< /Type /Outlines /First 9 0 R /Last 10 0 R /Count 2 >>",
            "<< /Title (Gears) /Parent 8 0 R /Next 10 0 R /Dest [5 0 R /Fit] >>",
            "<< /Title (Website) /Parent 8 0 R /Prev 9 0 R /A << /S /URI /URI (https://example.com/) >> >>",
            stream("/Type /Metadata /Subtype /XML", xmp),
            "<< /Title (Test manual) /Author (Leyenda) >>",
        ], trailer: "/Info 12 0 R")
    }

    /// A one-page document encrypted with AES-256; user password "user", owner password "owner".
    static let encrypted = Data(base64Encoded:
        "JVBERi0xLjcKJb/3ov4KMSAwIG9iago8PCAvRXh0ZW5zaW9ucyA8PCAvQURCRSA8PCAvQmFzZVZlcnNpb24gLzEuNyAvRXh0ZW5z" +
        "aW9uTGV2ZWwgOCA+PiA+PiAvUGFnZXMgMyAwIFIgL1R5cGUgL0NhdGFsb2cgPj4KZW5kb2JqCjIgMCBvYmoKPDwgL1RpdGxlIDw5" +
        "MDRjNjYwMDk3OGNiZGY3ZjMxMzcxZmQ2ZjE1ZDlhYmQ0MWNmM2Y5ZTcyMDg2MTZjY2I0OTQyNTI4YmE0YjFlPiA+PgplbmRvYmoK" +
        "MyAwIG9iago8PCAvQ291bnQgMSAvS2lkcyBbIDQgMCBSIF0gL1R5cGUgL1BhZ2VzID4+CmVuZG9iago0IDAgb2JqCjw8IC9Db250" +
        "ZW50cyA1IDAgUiAvTWVkaWFCb3ggWyAwIDAgMjAwIDEwMCBdIC9QYXJlbnQgMyAwIFIgL1R5cGUgL1BhZ2UgPj4KZW5kb2JqCjUg" +
        "MCBvYmoKPDwgL0xlbmd0aCA2NCAvRmlsdGVyIC9GbGF0ZURlY29kZSA+PgpzdHJlYW0K8yVrrBITkJRr9uFh87PV2fAS13Fq7HFL" +
        "gtZzkHyZ9EXqNXqkp7EigAR4ufUFWcNGh80lG1awzJx2991geRY+CGVuZHN0cmVhbQplbmRvYmoKNiAwIG9iago8PCAvQ0YgPDwg" +
        "L1N0ZENGIDw8IC9BdXRoRXZlbnQgL0RvY09wZW4gL0NGTSAvQUVTVjMgL0xlbmd0aCAzMiA+PiA+PiAvRmlsdGVyIC9TdGFuZGFy" +
        "ZCAvTGVuZ3RoIDI1NiAvTyA8MWEyYzAyZDZhZDMyYjIwYzBlNTZkM2I1ZTY2YmIxNTBiOGU4ZTMxOTY4OWUyMDIyYjA1NjMwZTI3" +
        "NWJhMDcxZmY4MzNhODMzMTVjZDZiMzkyZGMzMmUxYmM4NjgyN2QxPiAvT0UgPDgyNjc3ODNhN2VkNWZlYjBjOWVmYmZkMzA2NmVj" +
        "MmQxYmNmOTI5ZGIzZTQ3NWE4OTE0MjY2NmYxMjBiZjI1MmU+IC9QIC00IC9QZXJtcyA8NzgzMzkyZmYyNDUwNWNlMmU3MjdiNTcy" +
        "YmM5Y2E0ZjM+IC9SIDYgL1N0bUYgL1N0ZENGIC9TdHJGIC9TdGRDRiAvVSA8OTkwYmRhYmMwNzM4M2MwNzdkOWVkZGQyM2IxMThi" +
        "MDY1NTZlYTU3ZmRjMDg5M2ZjZTkwODczZjYwNjZiODdhMTNkY2JmNjcyNDViOWUyODljMmE4MTg2MzQ1NTk5YWQzPiAvVUUgPDE5" +
        "ZDY4OTAyYjE4ZWY2MDk4NTljYWNkZWRkOWQ5MDVlOGY4YTgzZWJlMDhjMzk1ODY3NzQyYjQ4ZTM3NTI2OGQ+IC9WIDUgPj4KZW5k" +
        "b2JqCnhyZWYKMCA3CjAwMDAwMDAwMDAgNjU1MzUgZiAKMDAwMDAwMDAxNSAwMDAwMCBuIAowMDAwMDAwMTMwIDAwMDAwIG4gCjAw" +
        "MDAwMDAyMjUgMDAwMDAgbiAKMDAwMDAwMDI4NCAwMDAwMCBuIAowMDAwMDAwMzczIDAwMDAwIG4gCjAwMDAwMDA1MDcgMDAwMDAg" +
        "biAKdHJhaWxlciA8PCAvSW5mbyAyIDAgUiAvUm9vdCAxIDAgUiAvU2l6ZSA3IC9JRCBbPDMxNDE1OTI2NTM1ODk3OTMyMzg0NjI2" +
        "NDMzODMyNzk1PjwzMTQxNTkyNjUzNTg5NzkzMjM4NDYyNjQzMzgzMjc5NT5dIC9FbmNyeXB0IDYgMCBSID4+CnN0YXJ0eHJlZgox" +
        "MDU0CiUlRU9GCg=="
    )!

    /// The standard Helvetica font as resource /F1.
    static let helvetica = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>"

    /// Pages of 600 x 800 with the given contents and resources; `extra` objects are numbered after the
    /// pages' content streams (from 3 + 2 * contents.count).
    static func pages(_ contents: [String], resources: String = "", catalog: String = "", extra: [String] = [],
                      trailer: String = "") -> Data {
        let n = contents.count
        var objects = ["<< /Type /Catalog /Pages 2 0 R \(catalog) >>",
                       "<< /Type /Pages /Kids [\((0..<n).map { "\(3 + 2 * $0) 0 R" }.joined(separator: " "))] /Count \(n) >>"]
        for (i, c) in contents.enumerated() {
            objects.append("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents \(4 + 2 * i) 0 R "
                + "/Resources << \(resources) >> >>")
            objects.append(stream("", c))
        }
        return build(objects + extra, trailer: trailer)
    }

    static func stream(_ dict: String, _ data: String) -> String {
        "<< \(dict) /Length \(data.utf8.count) >>\nstream\n\(data)\nendstream"
    }

    /// Objects numbered from 1, with a classic cross-reference table.
    static func build(_ objects: [String], trailer: String = "") -> Data {
        var out = "%PDF-1.7\n"
        var offsets: [Int] = []
        for (i, body) in objects.enumerated() {
            offsets.append(out.utf8.count)
            out += "\(i + 1) 0 obj\n\(body)\nendobj\n"
        }
        let xref = out.utf8.count
        out += "xref\n0 \(objects.count + 1)\n0000000000 65535 f \n"
        for o in offsets { out += String(format: "%010d 00000 n \n", o) }
        out += "trailer\n<< /Size \(objects.count + 1) /Root 1 0 R \(trailer) >>\nstartxref\n\(xref)\n%%EOF\n"
        return Data(out.utf8)
    }
}
