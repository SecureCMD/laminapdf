// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import XCTest
@testable import LeyendaPDF

final class SigningTests: XCTestCase {
    /// A test signer (ECDSA P-256) and its root, whose keys are not in this repository.
    static let leaf = Data(base64Encoded: "MIIESTCCAzGgAwIBAgIJAKGyw9Tl9gcYMA0GCSqGSIb3DQEBCwUAMEAxCzAJBgNVBAYTAkVTMRUwEwYDVQQKDAxMZXllbmRhIFRlc3QxGjAYBgNVBAMMEUxleWVuZGEgVGVzdCBSb290MB4XDTI2MTIyODAwNTMyNFoXDTI5MDkyMzAwNTMyNFowdzELMAkGA1UEBhMCRVMxGDAWBgNVBAUTD0lEQ0VTLTEyMzQ1Njc4WjEMMAoGA1UEKgwDQW5hMRcwFQYDVQQEDA5HYXJjw61hIFDDqXJlejEnMCUGA1UEAwweR2FyY8OtYSBQw6lyZXogQW5hIC0gMTIzNDU2NzhaMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAETwcWcr2YDiKlBjJTjpHXTHQxi9Fh5b4ygWE+pqFKV9FHMKkjsCYCIjOpk1pbXavxKKOf55pXz1wK9DIi8aW6mqOCAdgwggHUMAkGA1UdEwQCMAAwDgYDVR0PAQH/BAQDAgbAMBMGA1UdJQQMMAoGCCsGAQUFBwMEMB0GA1UdDgQWBBRJkG/q19zzOxHRezHBP2UIubsITjAfBgNVHSMEGDAWgBQQfGlpyM89mgozn8A7g7Z/3v0q9zBwBgNVHREEaTBngRBhbmFAZXhhbXBsZS50ZXN0ggxleGFtcGxlLnRlc3SkKzApMRIwEAYDVQQFEwkxMjM0NTY3OFoxEzARBgNVBAMMCkFuYSBHYXJjaWGgGAYJKwYBBAGsZgEEoAsMCTEyMzQ1Njc4WjBhBggrBgEFBQcBAQRVMFMwJAYIKwYBBQUHMAGGGGh0dHA6Ly9vY3NwLmV4YW1wbGUudGVzdDArBggrBgEFBQcwAoYfaHR0cDovL2NhLmV4YW1wbGUudGVzdC9yb290LmNydDAxBgNVHR8EKjAoMCagJKAihiBodHRwOi8vY3JsLmV4YW1wbGUudGVzdC9yb290LmNybDAhBgNVHSAEGjAYMAkGBwQAi+xAAQIwCwYJKwYBBAGGjR8BMDcGCCsGAQUFBwEDBCswKTAIBgYEAI5GAQEwCAYGBACORgEEMBMGBgQAjkYBBjAJBgcEAI5GAQYBMA0GCSqGSIb3DQEBCwUAA4IBAQAMCK+ExNuqoui8BQrLSr3DdYWaiU0DSgg1Q+HoV7E41G1dR578ekeHzzcaEqUjM1cfxfZN4Ir4b5o+Ulkz4V/DNBd+W9MmfcD8miKBM4BDnyUR/eif+WDiwEuJ6W9BZiReKWJAPPZpEd/6gHoSOgv4gB73wi/WVtHflRZDXIa22QCUhRvdN0lzxli+PuDgd78marT8gsNohxdnvEkB+dm9xISs/pwj2FRTWTbhfjxuM17H+J7VmIqQXA7HEWolyAY4ESsRI+Jy3bH4mh04IGidf3P208MF/6QPp14I4a3zSUpsjm3I/5pEfgyHLH1kFk/15aRyF/zGP2JGzYKEf+BH")!
    static let root = Data(base64Encoded: "MIIDQDCCAiigAwIBAgIBATANBgkqhkiG9w0BAQsFADBAMQswCQYDVQQGEwJFUzEVMBMGA1UECgwMTGV5ZW5kYSBUZXN0MRowGAYDVQQDDBFMZXllbmRhIFRlc3QgUm9vdDAeFw0yNjEyMjgwMDUzMDVaFw0zNjEyMjUwMDUzMDVaMEAxCzAJBgNVBAYTAkVTMRUwEwYDVQQKDAxMZXllbmRhIFRlc3QxGjAYBgNVBAMMEUxleWVuZGEgVGVzdCBSb290MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuTKOULBMAynw69CexqnLAW3pL/VMDViT3Zx0RlwvnAvK4+lVE1Ameo4u5Z0nWytnC+EHH66sI0hiKW3qI39Ym5tBG33GrLGNU/UspjW4Otl+hDe7h9IpV+NMTFA+WNk/PiEVqVyTNKtOdc41v4Qi2Ffu6XAG82Ra95B3sMxiU2kdZPHM3j+92Pw+pyXlcDmUsNbbA8g4omjLM8fvRJh02B8usuPEhaKWd1cPDqlHM8lKGr0f2kpOVVfmIMW9bclLEtBM/bUV+/OKURvLQzcaMgU0K+axN1rVT3GXBMnrYGTJKfJ4IZaXA88rS89WQlWXTeppuOnpCkexekbN9de/mwIDAQABo0UwQzASBgNVHRMBAf8ECDAGAQH/AgEBMA4GA1UdDwEB/wQEAwIBBjAdBgNVHQ4EFgQUEHxpacjPPZoKM5/AO4O2f979KvcwDQYJKoZIhvcNAQELBQADggEBALLGqmXse38CtIC0XzY52BDjJqD8ng6KgDPednMyTKwpkffHaUW6C0/i8l9z0L0zclEyG5gEZExfbDzDjCaCMO37ugJ+50GOnZQhSCxruMRu/S2XZ6Yg9V3gXDtCdbRabTnqsz6KKyaediuuzEddK/KhPx9WFJ7kh1QVLmqS1UtWXCjOhdMJpa2l8JosgTS9NykpygcccYwqYTWPOCuagtuw+FzyrJyyy3p5rFiCkDWONiexidxURxqp6FXYesWhqQ7pE5fwQQuHskddmyMIyfVAV3U68pTgFV6Y7/nEmTovQkrpxUDI+g7dKFyNFNlygWkl+y7ZWrtKBzzt/dl+Xa4=")!

    func testPreparedStoredResumedAndWritten() throws {
        let ctx = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-sign-\(UUID().uuidString).pdf")
        defer { try? FileManager.default.removeItem(at: url) }
        try EditingTests.blank.write(to: url)
        let doc = try Document(context: ctx, path: url.path)
        var o = SigningOptions(certificate: Self.leaf, keyType: .ecdsa, chain: [Self.root])
        o.rect = PageRect(x0: 10, y0: 10, x1: 90, y1: 40)
        o.reason = "Aprobado"
        o.time = Date(timeIntervalSince1970: 1798761600)
        o.policy = .age1_9
        let session = try doc.prepareSignature(o)
        XCTAssertEqual(session.signedAttributes.first, 0x31)
        XCTAssertEqual(session.digest.count, 32)
        XCTAssertNil(session.digestInfo)
        XCTAssertNil(session.signature)
        let resumed = try SigningSession(stored: session.stored)
        XCTAssertEqual(resumed.signedAttributes, session.signedAttributes)
        XCTAssertThrowsError(try resumed.setSignature(Data(count: 63), rawECDSA: true)) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
        try resumed.setSignature(Data(repeating: 0x21, count: 64), rawECDSA: true)
        XCTAssertNotNil(resumed.signature)
        try resumed.write(document: doc, to: url)
        let report = try Document(context: ctx, path: url.path).signatures()
        XCTAssertEqual(report.signatures.count, 1)
        XCTAssertEqual(report.signatures.first?.fieldName, "Signature1")
        XCTAssertEqual(report.signatures.first?.subFilter, "ETSI.CAdES.detached")
        XCTAssertEqual(report.signatures.first?.reason, "")  // left out with a policy
        XCTAssertEqual(report.signatures.first?.time, "D:20270101000000Z")
        XCTAssertTrue(report.signatures.first?.coversRevision ?? false)
        XCTAssertEqual(report.signatures.first?.certificates, [Self.leaf, Self.root])
        let check = try doc.signingCheck()
        XCTAssertEqual(check.signedCount, 1)
        XCTAssertNil(check.certified)
        XCTAssertTrue(check.maySign)
        XCTAssertFalse(check.mayCertify)
        XCTAssertEqual(check.digestMismatchCount, 0)
        XCTAssertNil(check.firstNotAllowed)
        // the bytes hold; the value given is not a signature of them
        XCTAssertEqual(report.signatures.first?.digest, .passed)
        XCTAssertEqual(report.signatures.first?.value, .failed)
        XCTAssertEqual(report.signatures.first?.signingCertificate, .passed)
        XCTAssertEqual(check.valueFailureCount, 1)
        XCTAssertEqual(check.firstValueFailure, 0)
        XCTAssertEqual(check.valuesUncheckedCount, 0)
        let info = try CertificateInfo(certificate: Self.leaf)
        XCTAssertEqual(info.taxId, "12345678Z")
        XCTAssertEqual(info.givenName, "Ana")
        XCTAssertEqual(info.surnames, "García Pérez")
        XCTAssertEqual(info.issuerCommonName, "Leyenda Test Root")
        XCTAssertEqual(info.keyType, .ecdsa)
        XCTAssertEqual(info.keyBits, 256)
        XCTAssertEqual(info.keyUsage, [.digitalSignature, .nonRepudiation])
        XCTAssertTrue(info.qualified && info.qscd && info.qualifiedTypes == .eSign)
        XCTAssertTrue(try CertificateInfo(certificate: Self.root).isCA)
        XCTAssertThrowsError(try CertificateInfo(certificate: Data([0x30, 0x00])))
        XCTAssertThrowsError(try doc.prepareSignature(SigningOptions(certificate: Data([1, 2]), keyType: .rsa))) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .format)
        }
        // long-term: what the signature needs, a time-stamp request, a document time-stamp session
        let validation = try doc.validationData()
        XCTAssertEqual(validation.certificates.count, 2)
        XCTAssertEqual(validation.needs.map(\.kind), [.revocation])
        XCTAssertEqual(validation.needs.first?.ocspURL, "http://ocsp.example.test")
        XCTAssertNil(validation.needs.first?.issuerURL)
        XCTAssertEqual(validation.request(for: 0)?.first, 0x30)
        XCTAssertNil(validation.request(for: 5))
        XCTAssertThrowsError(try validation.add(Data([1, 2]))) { XCTAssertEqual(($0 as? LeyendaError)?.status, .format) }
        try validation.apply(to: doc)  // the certificates, until the status is fetched
        XCTAssertThrowsError(try validation.apply(to: doc)) { XCTAssertEqual(($0 as? LeyendaError)?.status, .argument) }
        try doc.save(to: url)
        let stamp = try doc.prepareTimestamp(field: "Archive", policy: "1.3.6.1.4.1.99999.2.1")
        XCTAssertEqual(stamp.timestampRequest?.first, 0x30)
        XCTAssertTrue(stamp.digest.isEmpty)
        XCTAssertThrowsError(try stamp.setTimestamp(Data([1]))) { XCTAssertEqual(($0 as? LeyendaError)?.status, .format) }
        XCTAssertFalse(report.signatures.first?.timestamped ?? true)
    }

    func testVisibleOnEveryPageAndANewPage() throws {
        let ctx = try Context()
        let url = FileManager.default.temporaryDirectory.appendingPathComponent("leyenda-sign-\(UUID().uuidString).pdf")
        defer { try? FileManager.default.removeItem(at: url) }
        try EditingTests.blank.write(to: url)
        let doc = try Document(context: ctx, path: url.path)
        var o = SigningOptions(certificate: Self.leaf, keyType: .ecdsa, chain: [Self.root])
        o.rect = PageRect(x0: 10, y0: 10, x1: 90, y1: 40)
        o.appearance = SignatureAppearance(text: "$$SUBJECTCN$$ $$SIGNDATE=dd/MM/yyyy$$",
                                           image: .rgba(Data([255, 0, 0, 255]), width: 1, height: 1, stride: 4),
                                           rotation: 90, timeZone: TimeZone(secondsFromGMT: 3600)!, maskTaxIds: true)
        o.pages = .all
        func sign() throws {
            let session = try doc.prepareSignature(o)
            try session.setSignature(Data(repeating: 0x21, count: 64), rawECDSA: true)
            try session.write(document: doc, to: url)
        }
        try sign()
        var report = try doc.signatures()
        XCTAssertEqual(report.signatures.first?.widgets.count, try doc.pageCount)
        o.pages = .newPage
        o.appearance.rotation = 45
        XCTAssertThrowsError(try sign()) { XCTAssertEqual(($0 as? LeyendaError)?.status, .argument) }
        o.appearance.rotation = 0
        let before = try doc.pageCount
        try sign()
        XCTAssertEqual(try doc.pageCount, before + 1)
        report = try doc.signatures()
        XCTAssertEqual(report.signatures.last?.widgets.first?.page, before)
        let file = try Data(contentsOf: url)
        XCTAssertNotNil(file.range(of: Data("/Im".utf8)))
        XCTAssertNil(file.range(of: Data("12345678Z) Tj".utf8)))
    }
}
