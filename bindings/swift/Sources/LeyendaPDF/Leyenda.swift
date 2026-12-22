// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// Library version, errors and the catalogue of tools for AI agents.
import CLeyendaPDF
import Foundation

/// Library-wide information.
public enum Leyenda {
    /// The version of the library linked at run time, e.g. "0.3.0".
    public static var version: String { String(cString: lp_version_string()) }

    /// The run-time version as `(major << 16) | (minor << 8) | patch`.
    public static var versionNumber: UInt32 { lp_version() }

    /// The version of the C header the bindings were compiled against, in the same form as `versionNumber`.
    public static var headerVersionNumber: UInt32 {
        UInt32(LEYENDAPDF_VERSION_MAJOR) << 16 | UInt32(LEYENDAPDF_VERSION_MINOR) << 8 | UInt32(LEYENDAPDF_VERSION_PATCH)
    }

    /// The catalogue of read-only tools for an AI agent (see `Document.callTool`): a JSON array of
    /// `{"name", "description", "inputSchema", "annotations"}`, the shape of a Model Context Protocol tool.
    /// Pages are numbered from 1 in tool arguments and results.
    public static func toolsJSON() -> String {
        readString { lp_tools_json($0, $1) }
    }
}

/// A failed call: the status of the C API and the description of the failure.
public struct LeyendaError: Error, Sendable, CustomStringConvertible {
    public enum Status: Int, Sendable {
        /// Null handle, index out of range, or another invalid argument.
        case argument = 1
        /// The file cannot be opened or read.
        case io = 2
        /// Not a PDF, or damaged beyond repair.
        case format = 3
        /// Encrypted: the password is missing or wrong.
        case password = 4
        /// A feature this build or platform does not provide.
        case unsupported = 5
        case memory = 6
        /// The call's cancel token was fired.
        case cancelled = 7
        /// The edit is not permitted by the encrypted document, or the damaged document takes no incremental save.
        case readOnly = 8
        /// Bytes of a document opened from a `Loader` have not arrived yet.
        case pending = 9
        /// A status this version of the bindings does not know.
        case unknown = -1
    }

    public let status: Status
    public let message: String

    public init(status: Status, message: String) {
        self.status = status
        self.message = message
    }

    public var description: String { "LeyendaError.\(status): \(message)" }
}

// MARK: - Internal helpers

/// Throws a LeyendaError with the calling thread's last error message unless `status` is LP_OK.
@inline(__always)
func check(_ status: lp_status) throws {
    if status != LP_OK {
        throw LeyendaError(status: LeyendaError.Status(rawValue: Int(status.rawValue)) ?? .unknown,
                          message: lastErrorMessage())
    }
}

func lastErrorMessage() -> String {
    guard let m = lp_error_message() else { return "" }
    return String(cString: m)
}

func argumentError(_ message: String) -> LeyendaError {
    LeyendaError(status: .argument, message: message)
}

/// An Int as a C int, or an argument error when it does not fit.
func cInt(_ value: Int, _ name: String) throws -> Int32 {
    guard let v = Int32(exactly: value) else { throw argumentError("\(name) out of range: \(value)") }
    return v
}

/// A string from a C function that fills a buffer like lp_text_utf8: called with (buffer, capacity), it
/// returns the bytes the whole string needs without the terminating zero.
func readString(_ fill: (UnsafeMutablePointer<CChar>?, Int) -> Int) -> String {
    var need = fill(nil, 0)
    while true {
        if need == 0 { return "" }
        var buf = [UInt8](repeating: 0, count: need + 1)
        let n = buf.withUnsafeMutableBufferPointer { p in
            p.baseAddress!.withMemoryRebound(to: CChar.self, capacity: p.count) { fill($0, p.count) }
        }
        if n <= need { return String(decoding: buf[0..<n], as: UTF8.self) }
        need = n  // the content grew between the two calls
    }
}

/// Like readString, nil when the function reports 0 bytes ("none").
func readOptionalString(_ fill: (UnsafeMutablePointer<CChar>?, Int) -> Int) -> String? {
    let s = readString(fill)
    return s.isEmpty ? nil : s
}

/// A C int flag as a Bool.
@inline(__always)
func flag(_ v: Int32) -> Bool { v != 0 }

/// An owned C handle, released once by `close()` or when the owner is deinitialised.
final class Handle: @unchecked Sendable {
    private var pointer: OpaquePointer?
    private let lock = NSLock()
    private let release: (OpaquePointer) -> Void
    private let kind: String

    init(_ pointer: OpaquePointer, kind: String, release: @escaping (OpaquePointer) -> Void) {
        self.pointer = pointer
        self.kind = kind
        self.release = release
    }

    deinit { close() }

    /// The pointer, or an argument error once closed.
    func get() throws -> OpaquePointer {
        lock.lock()
        defer { lock.unlock() }
        guard let p = pointer else { throw argumentError("the \(kind) is closed") }
        return p
    }

    var isClosed: Bool {
        lock.lock()
        defer { lock.unlock() }
        return pointer == nil
    }

    func close() {
        lock.lock()
        let p = pointer
        pointer = nil
        lock.unlock()
        if let p { release(p) }
    }
}

/// A C string as a String; "" for NULL.
func string(_ p: UnsafePointer<CChar>?) -> String {
    p.map { String(cString: $0) } ?? ""
}

/// A C string as a String; nil for NULL.
func optionalString(_ p: UnsafePointer<CChar>?) -> String? {
    p.map { String(cString: $0) }
}

/// A non-negative C int as an Int; nil for a negative one ("none").
@inline(__always)
func optionalIndex(_ v: Int32) -> Int? { v >= 0 ? Int(v) : nil }

/// Quadrilaterals from a C function that copies up to cap of them and returns how many there are.
func readQuads(_ fill: (UnsafeMutablePointer<lp_quad>?, Int32) -> Int32) -> [Quad] {
    var n = fill(nil, 0)
    while n > 0 {
        var buf = [lp_quad](repeating: lp_quad(), count: Int(n))
        let got = fill(&buf, n)
        if got <= n { return buf.prefix(Int(max(got, 0))).map(Quad.init) }
        n = got
    }
    return []
}

/// Bytes from a C function like lp_annots_file: called with (buffer, capacity), it copies up to capacity
/// bytes and returns the full size, or -1 when there is nothing to read.
func readData(_ fill: (UnsafeMutableRawPointer?, Int) -> Int64) -> Data? {
    var need = fill(nil, 0)
    while need >= 0 {
        guard let size = Int(exactly: need) else { return nil }
        if size == 0 { return Data() }
        var data = Data(count: size)
        let got = data.withUnsafeMutableBytes { fill($0.baseAddress, $0.count) }
        if got < 0 { return nil }
        if got <= need { return data.prefix(Int(got)) }
        need = got
    }
    return nil
}
