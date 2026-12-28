// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The signature report.
import CLeyendaPDF
import Foundation

extension Document {
    /// The document's digital signatures and their checks (see `SignatureReport`).
    public func signatures() throws -> SignatureReport {
        var s: OpaquePointer?
        try check(lp_document_signatures(try handle.get(), &s))
        defer { lp_signatures_close(s) }
        let n = lp_signatures_count(s)
        var out: [Signature] = []
        out.reserveCapacity(Int(max(n, 0)))
        for i in 0..<max(n, 0) {
            var x = lp_signature()
            lp_signature_init(&x)
            try check(lp_signatures_get(s, i, &x))
            var widgets: [SignatureWidget] = []
            for k in 0..<max(x.widget_count, 0) {
                var w = lp_signature_widget()
                lp_signature_widget_init(&w)
                try check(lp_signatures_widget(s, i, k, &w))
                widgets.append(SignatureWidget(page: optionalIndex(w.page),
                                               rect: PageRect(x0: w.x0, y0: w.y0, x1: w.x1, y1: w.y1),
                                               visible: flag(w.visible)))
            }
            out.append(Signature(
                kind: SignatureKind(rawValue: Int(x.kind.rawValue)) ?? .approval,
                source: SignatureSource(rawValue: Int(x.source.rawValue)) ?? .field,
                fieldName: string(x.field_name), isSigned: flag(x.is_signed), signer: string(x.signer),
                time: string(x.time), reason: string(x.reason), location: string(x.location),
                contact: string(x.contact), filter: string(x.filter), subFilter: string(x.sub_filter),
                mdpLevel: Int(x.mdp_level), revision: optionalIndex(x.revision), byteRangeOk: flag(x.byte_range_ok),
                coversRevision: flag(x.covers_revision), changes: SignatureChanges(rawValue: x.changes),
                verdict: SignatureVerdict(rawValue: Int(x.verdict.rawValue)) ?? .unchanged, widgets: widgets,
                certificates: certificates(s, i), timestamped: flag(x.timestamped),
                digest: CheckResult(rawValue: Int(x.digest.rawValue)) ?? .notDone,
                value: CheckResult(rawValue: Int(x.value.rawValue)) ?? .notDone,
                signingCertificate: CheckResult(rawValue: Int(x.signing_certificate.rawValue)) ?? .notDone))
        }
        return SignatureReport(revisionCount: Int(lp_signatures_revision_count(s)), signatures: out)
    }

    private func certificates(_ s: OpaquePointer?, _ i: Int32) -> [Data] {
        var out: [Data] = []
        var k: Int32 = 0
        while true {
            let n = lp_signatures_certificate(s, i, k, nil, 0)
            if n < 0 { break }
            var d = Data(count: Int(n))
            d.withUnsafeMutableBytes { _ = lp_signatures_certificate(s, i, k, $0.baseAddress, Int(n)) }
            out.append(d)
            k += 1
        }
        return out
    }
}
