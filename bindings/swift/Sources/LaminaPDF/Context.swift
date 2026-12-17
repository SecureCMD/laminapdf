// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The library context and cancel tokens.
import CLaminaPDF
import Foundation

/// Shared state for the documents opened in it: worker threads, substitute fonts and the image cache.
/// A context may be used from any number of threads at once. Documents opened in it keep it alive until
/// they are closed, so closing the context early is allowed.
public final class Context: @unchecked Sendable {
    let handle: Handle

    /// - Parameters:
    ///   - threads: default threads per call; 0 is the number of cores.
    ///   - fontDirectory: a directory of substitutes for fonts that are not embedded; nil for none.
    ///   - cacheBudget: bytes of decoded images kept per document; 0 keeps all until trimmed.
    public init(threads: Int = 0, fontDirectory: String? = nil, cacheBudget: Int = 0) throws {
        var options = lp_context_options()
        lp_context_options_init(&options)
        options.threads = try cInt(threads, "threads")
        guard cacheBudget >= 0 else { throw argumentError("cacheBudget must not be negative") }
        options.cache_budget = cacheBudget
        var out: OpaquePointer?
        let status: lp_status = (fontDirectory ?? "").withCString { dir in
            if fontDirectory != nil { options.font_dir = dir }
            return lp_context_create(&options, &out)
        }
        try check(status)
        handle = Handle(out!, kind: "context") { lp_context_destroy($0) }
    }

    /// Frees decoded images until each open document keeps at most `bytes` (for a memory warning).
    public func trim(to bytes: Int = 0) throws {
        lp_context_trim(try handle.get(), max(0, bytes))
    }

    /// Releases the context now rather than when it is deinitialised. Further calls on it throw.
    public func close() { handle.close() }
}

/// Cancels calls that were given it, from any thread. A fired token stays fired until `reset()`.
public final class CancelToken: @unchecked Sendable {
    let handle: Handle

    public init() throws {
        var out: OpaquePointer?
        try check(lp_cancel_create(&out))
        handle = Handle(out!, kind: "cancel token") { lp_cancel_destroy($0) }
    }

    /// Calls using the token throw `LaminaError` with status `.cancelled` as soon as they notice.
    public func fire() {
        if let p = try? handle.get() { lp_cancel_fire(p) }
    }

    public func reset() {
        if let p = try? handle.get() { lp_cancel_reset(p) }
    }

    /// Releases the token now. It must not be in use by a running call.
    public func close() { handle.close() }
}

/// Runs body with the C pointer of an optional cancel token, keeping the token alive during the call.
func withCancel<R>(_ cancel: CancelToken?, _ body: (OpaquePointer?) throws -> R) throws -> R {
    guard let cancel else { return try body(nil) }
    let p = try cancel.handle.get()
    return try withExtendedLifetime(cancel) { try body(p) }
}
