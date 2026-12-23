// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The document's revisions.
import CLeyendaPDF
import Foundation

extension Document {
    /// The document's revisions: the original and one per incremental update, oldest first. Empty when the
    /// cross-reference was rebuilt or the chain of updates cannot be followed.
    public func revisions() throws -> [Revision] {
        var r: OpaquePointer?
        try check(lp_document_revisions(try handle.get(), &r))
        defer { lp_revisions_close(r) }
        let n = max(lp_revisions_count(r), 0)
        var out: [Revision] = []
        out.reserveCapacity(Int(n))
        for i in 0..<n {
            var x = lp_revision()
            lp_revision_init(&x)
            try check(lp_revisions_get(r, i, &x))
            out.append(Revision(length: x.length, objects: Int(x.objects), freed: Int(x.freed)))
        }
        return out
    }

    /// The document as it was at revision `index` (see `revisions()`), as a document of its own. It keeps
    /// this document's bytes alive, so this document may be closed first. Throws `.argument` when `index` is
    /// not a revision.
    public func revision(at index: Int, password: String? = nil) throws -> Document {
        let d = try handle.get()
        let i = try cInt(index, "index")
        var out: OpaquePointer?
        let status = withOptionalCString(password) { pw in lp_document_open_revision(d, i, pw, &out) }
        try withExtendedLifetime(self) { try check(status) }
        return Document(out!)
    }
}
