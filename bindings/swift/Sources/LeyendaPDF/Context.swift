// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// The library context and cancel tokens.
import CLeyendaPDF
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
    ///   - diskCacheDirectory: a directory where views keep page images between runs, created if missing;
    ///     nil for none. Best in a directory the system may clear and does not back up, such as the caches
    ///     directory.
    ///   - diskCacheLimit: bytes the disk cache may use; 0 for 1 GB. The least recently used go first.
    ///   - systemFonts: draw a font that is not embedded with the same font installed on the device when
    ///     there is one, before the substitutes; off, the output is the same on every device.
    public init(threads: Int = 0, fontDirectory: String? = nil, cacheBudget: Int = 0,
                diskCacheDirectory: String? = nil, diskCacheLimit: UInt64 = 0, systemFonts: Bool = false) throws {
        var options = lp_context_options()
        lp_context_options_init(&options)
        options.system_fonts = systemFonts ? 1 : 0
        options.threads = try cInt(threads, "threads")
        guard cacheBudget >= 0 else { throw argumentError("cacheBudget must not be negative") }
        options.cache_budget = cacheBudget
        options.disk_cache_limit = diskCacheLimit
        var out: OpaquePointer?
        let status: lp_status = withOptionalCString(fontDirectory) { dir in
            withOptionalCString(diskCacheDirectory) { cacheDir in
                options.font_dir = dir
                options.disk_cache_dir = cacheDir
                return lp_context_create(&options, &out)
            }
        }
        try check(status)
        handle = Handle(out!, kind: "context") { lp_context_destroy($0) }
    }

    /// Frees decoded images until each open document keeps at most `bytes` (for a memory warning).
    public func trim(to bytes: Int = 0) throws {
        lp_context_trim(try handle.get(), max(0, bytes))
    }

    /// Empties the disk cache, after the writes in progress. Throws `.unsupported` when the context has no
    /// disk cache.
    public func clearDiskCache() throws {
        try check(lp_context_clear_disk_cache(try handle.get()))
    }

    /// Bytes the disk cache uses, after the writes in progress; 0 without a disk cache.
    public var diskCacheUsage: UInt64 {
        get throws { lp_context_disk_cache_usage(try handle.get()) }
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

    /// Calls using the token throw `LeyendaError` with status `.cancelled` as soon as they notice.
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

/// What long work is doing, for a `ProgressHandler`.
public enum Stage: Int32, Sendable {
    /// The document's bytes read from a reading source: bytes.
    case read = 1
    /// A damaged document rebuilt from its objects: bytes of the file.
    case repair = 2
    /// A page's contents interpreted: stored (compressed) bytes of its content streams.
    case contents = 3
}

/// Progress of an open or a page load: `done` out of `total` in the stage's units. Called on the calling
/// thread, at most about every 30 ms while a stage goes on, and once with `done == total` when it ends. It
/// should return quickly and not use the document or page being opened or loaded; to stop the work, fire a
/// `CancelToken`.
public typealias ProgressHandler = (_ stage: Stage, _ done: UInt64, _ total: UInt64) -> Void

private final class ProgressBox {
    let handler: ProgressHandler
    init(_ handler: @escaping ProgressHandler) { self.handler = handler }
}

/// Runs `body` with a C progress callback and its user pointer for `progress` (both nil without one).
func withProgress<R>(_ progress: ProgressHandler?,
                     _ body: (lp_progress?, UnsafeMutableRawPointer?) throws -> R) rethrows -> R {
    guard let progress else { return try body(nil, nil) }
    let box = ProgressBox(progress)
    return try withExtendedLifetime(box) {
        try body({ user, stage, done, total in
            guard let user, let stage = Stage(rawValue: stage) else { return }
            Unmanaged<ProgressBox>.fromOpaque(user).takeUnretainedValue().handler(stage, done, total)
        }, Unmanaged.passUnretained(box).toOpaque())
    }
}

/// Runs `body` with open options holding a password, a cancel token and a progress handler.
func withOpenOptions<R>(_ password: String?, _ cancel: CancelToken?, _ progress: ProgressHandler?,
                        _ body: (UnsafePointer<lp_open_options>) throws -> R) throws -> R {
    try withCancel(cancel) { c in
        try withOptionalCString(password) { pw in
            try withProgress(progress) { fn, user in
                var o = lp_open_options()
                lp_open_options_init(&o)
                o.password = pw
                o.cancel = c
                o.progress = fn
                o.progress_user = user
                return try body(&o)
            }
        }
    }
}
