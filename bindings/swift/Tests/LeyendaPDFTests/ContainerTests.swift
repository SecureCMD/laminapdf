// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
import Foundation
import XCTest
@testable import LeyendaPDF

final class ContainerTests: XCTestCase {
    /// An ASiC-S container: a text file and a detached CAdES signature over it by the test signer of
    /// `SigningTests`.
    static let asics = Data(base64Encoded: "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")!

    func testSimpleContainer() throws {
        let ctx = try Context()
        let c = try SignatureContainer(context: ctx, data: Self.asics, nameHint: "content.asics")
        XCTAssertEqual(c.kind, .simple)
        XCTAssertEqual(c.mimeType, "application/vnd.etsi.asic-s+zip")
        XCTAssertEqual(c.problems, "")
        XCTAssertEqual(c.mainObject, 0)
        XCTAssertEqual(c.objects.count, 1)
        XCTAssertEqual(c.objects.first?.name, "content.txt")
        XCTAssertEqual(c.objects.first?.mimeType, "text/plain")
        XCTAssertEqual(c.objects.first?.data, Data("LeyendaPDF signed content\n".utf8))
        XCTAssertEqual(c.objects.first?.signatureCount, 1)
        XCTAssertTrue(c.manifests.isEmpty)
        let s = try XCTUnwrap(c.signatures.first)
        XCTAssertEqual(c.signatures.count, 1)
        XCTAssertEqual(s.name, "META-INF/signature.p7s")
        XCTAssertEqual(s.format, .cades)
        XCTAssertNil(s.manifest)
        XCTAssertNil(s.counterSignatureOf)
        XCTAssertEqual(s.covers, [0])
        XCTAssertEqual(s.certificates.first, SigningTests.leaf)
        XCTAssertEqual(s.digestAlgorithm, "SHA-256")
        XCTAssertEqual(s.level, .baselineB)
        XCTAssertNil(s.timestampTime)
        XCTAssertEqual(s.digest, .passed)
        XCTAssertEqual(s.value, .passed)
        XCTAssertEqual(s.signingCertificate, .passed)
        XCTAssertEqual(s.references, .notDone)
        XCTAssertEqual(s.problems, "")
        XCTAssertFalse(s.signer.isEmpty)
        XCTAssertThrowsError(try SignatureContainer(context: ctx, data: Data("PK".utf8))) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .format)
        }
    }

    func testSigningContainers() throws {
        let ctx = try Context()
        let pdf = Data("%PDF-1.7\n".utf8)
        let files: [(name: String, data: Data)] = [("document.pdf", pdf), ("notes/read me.txt", Data("n".utf8))]
        let created = try SignatureContainer.create(context: ctx, kind: .extended, files: files,
                                                    date: Date(timeIntervalSince1970: 1_798_761_600))
        XCTAssertEqual(created.kind, .extended)
        XCTAssertEqual(created.objects.map { $0.name }, ["document.pdf", "notes/read me.txt"])
        XCTAssertTrue(created.signatures.isEmpty)
        XCTAssertThrowsError(try SignatureContainer.create(context: ctx, kind: .simple,
                                                           files: [("a.txt", pdf), ("b.txt", pdf)])) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
        var options = ContainerSigningOptions(certificate: SigningTests.leaf, keyType: .ecdsa,
                                              chain: [SigningTests.root], commitment: .proofOfApproval,
                                              country: "ES", locality: "Sevilla")
        options.time = Date(timeIntervalSince1970: 1_798_765_200)
        let session = try created.prepareSignature(context: ctx, options)
        XCTAssertEqual(session.digest?.count, 32)
        XCTAssertNil(session.digestInfo)
        XCTAssertNil(session.signature)
        XCTAssertNil(session.timestampRequest)
        let manifest = String(decoding: try XCTUnwrap(session.manifest), as: UTF8.self)
        XCTAssertTrue(manifest.contains("URI=\"notes/read%20me.txt\""))
        let resumed = try ContainerSigningSession(stored: session.stored)
        XCTAssertEqual(resumed.signedAttributes, session.signedAttributes)
        try resumed.setSignature(Data(repeating: 0x42, count: 64), rawECDSA: true)
        XCTAssertNotNil(resumed.timestampRequest)
        XCTAssertThrowsError(try resumed.setTimestamp(Data("x".utf8)))
        let signed = try resumed.write(container: created, context: ctx)
        XCTAssertEqual(signed.signatures.count, 1)
        let s = try XCTUnwrap(signed.signatures.first)
        XCTAssertEqual(s.name, "META-INF/signature001.p7s")
        XCTAssertEqual(s.digest, .passed)
        XCTAssertEqual(s.references, .passed)
        XCTAssertEqual(s.level, .baselineB)
        XCTAssertEqual(s.covers, [0, 1])
        XCTAssertEqual(signed.manifests.first?.references.first?.rootfile, true)
        XCTAssertEqual(signed.objects.map { $0.data }, created.objects.map { $0.data })
        XCTAssertThrowsError(try resumed.write(container: signed, context: ctx))  // not the container prepared

        let validation = try signed.validationData(context: ctx)
        XCTAssertEqual(validation.certificates.count, 2)
        XCTAssertFalse(validation.needs.isEmpty)
        XCTAssertThrowsError(try signed.apply(validation, signature: 0, context: ctx)) {
            XCTAssertEqual(($0 as? LeyendaError)?.status, .argument)
        }
        let archive = try signed.prepareTimestamp(context: ctx)
        XCTAssertNil(archive.signedAttributes)
        XCTAssertNotNil(archive.timestampRequest)
        XCTAssertTrue(String(decoding: try XCTUnwrap(archive.manifest), as: UTF8.self)
            .contains("META-INF/signature001.p7s"))
        XCTAssertThrowsError(try archive.write(container: signed, context: ctx))
        XCTAssertThrowsError(try created.prepareTimestamp(context: ctx))
    }
}
