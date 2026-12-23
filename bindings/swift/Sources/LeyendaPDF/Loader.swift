// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A document whose bytes arrive in pieces.

import CLeyendaPDF
import Foundation

/// A document whose bytes arrive in pieces, in any order: a remote file read with range requests. The app fetches
/// the ranges in `needed` and hands them to `add(_:at:)`; the document opens (`open(password:)`), and each page can
/// be loaded (`Document.isPageReady(_:)`), as soon as its own bytes are in. Linearized files open with their first
/// page in one request. Until the whole file is in, document functions that read beyond one page (search, outline,
/// forms, signatures, saving…) throw `LeyendaError` with status `.pending` and ask for the whole file, and loading a
/// page that is not ready throws it too. Thread-safe.
public final class Loader: @unchecked Sendable {
    let handle: Handle
    /// The size of the file in bytes.
    public let length: UInt64

    public init(context: Context, length: UInt64) throws {
        let ctx = try context.handle.get()
        var out: OpaquePointer?
        let status = lp_loader_create(ctx, length, &out)
        try withExtendedLifetime(context) { try check(status) }
        handle = Handle(out!, kind: "loader") { lp_loader_destroy($0) }
        self.length = length
    }

    /// Bytes of the file at `offset`; any already received are ignored.
    public func add(_ data: Data, at offset: UInt64) throws {
        let h = try handle.get()
        try data.withUnsafeBytes { b in try check(lp_loader_add(h, offset, b.baseAddress, b.count)) }
    }

    /// The ranges asked for and not received yet, in file order.
    public var needed: [Range<UInt64>] {
        get throws {
            let h = try handle.get()
            var r = [lp_byte_range](repeating: lp_byte_range(), count: lp_loader_needed(h, nil, 0))
            let n = lp_loader_needed(h, &r, r.count)
            return r.prefix(min(n, r.count)).map { $0.offset..<($0.offset + $0.length) }
        }
    }

    /// Bytes received so far.
    public var received: UInt64 {
        get throws { lp_loader_received(try handle.get()) }
    }

    /// The whole file is in.
    public var isComplete: Bool {
        get throws { try received == length }
    }

    /// Opens the document from the bytes received; nil while more are needed (`needed`). Throws `LeyendaError` as
    /// `Document(context:path:password:)` does. Documents keep the bytes after the loader is gone.
    public func open(password: String? = nil) throws -> Document? {
        let h = try handle.get()
        var out: OpaquePointer?
        let status = withOptionalCString(password) { pw in lp_loader_open(h, pw, &out) }
        if status == LP_ERR_PENDING { return nil }
        try check(status)
        return Document(out!)
    }
}
