// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
//
// A loaded page: geometry, rendering and text.
import CLaminaPDF
import Foundation
#if canImport(CoreGraphics)
import CoreGraphics
#endif

/// A loaded (interpreted) page, from `Document.page(_:)`. A page is immutable: any number of threads may
/// render it at the same time. It keeps its document alive until it is closed by `close()` or when it is
/// deinitialised; `close()` must not run while another thread is using the page.
public final class Page: @unchecked Sendable {
    let handle: Handle
    /// The crop box (or media box) and rotation.
    public let box: PageBox
    private let cBox: lp_page_box

    init(_ pointer: OpaquePointer) throws {
        handle = Handle(pointer, kind: "page") { lp_page_close($0) }
        var b = lp_page_box()
        lp_page_box_init(&b)
        try check(lp_page_get_box(pointer, &b))
        cBox = b
        box = PageBox(b)
    }

    /// Releases the page now rather than when it is deinitialised. Further calls on it throw.
    public func close() { handle.close() }

    /// Renders the whole page, rotated, `width` pixels wide; the height follows from the page's proportions.
    /// - Parameters:
    ///   - zoom: magnification around the centre (values up to 1 show the whole page).
    ///   - background: 0xAARRGGBB painted first, opaque (alpha 0xFF); white by default.
    ///   - threads: 0 for the context's default; 1 for the calling thread only.
    public func render(width: Int, zoom: Double = 1, background: UInt32 = 0xFFFF_FFFF, threads: Int = 0,
                       cancel: CancelToken? = nil) throws -> Bitmap {
        let w = try cInt(width, "width")
        guard w > 0 else { throw argumentError("width must be positive") }
        var b = cBox
        var params = renderParams(background: background, threads: try cInt(threads, "threads"))
        withUnsafeMutableBytes(of: &params.matrix) { m in
            lp_fit_matrix(&b, w, zoom, m.baseAddress!.assumingMemoryBound(to: Double.self))
        }
        let h = lp_fit_height(&b, w)
        return try draw(params: &params, width: Int(w), height: Int(h), cancel: cancel)
    }

    /// Renders the region x0, y0 – x1, y1 (page units) of the page, with the page's rotation, scaled to
    /// `width` pixels wide; the height follows from the region's proportions. Throws for an empty region.
    public func renderRegion(x0: Double, y0: Double, x1: Double, y1: Double, width: Int, background: UInt32 = 0xFFFF_FFFF,
                             threads: Int = 0, cancel: CancelToken? = nil) throws -> Bitmap {
        let w = try cInt(width, "width")
        guard w > 0 else { throw argumentError("width must be positive") }
        var b = cBox
        var params = renderParams(background: background, threads: try cInt(threads, "threads"))
        let h = withUnsafeMutableBytes(of: &params.matrix) { m in
            lp_region_matrix(&b, x0, y0, x1, y1, w, m.baseAddress!.assumingMemoryBound(to: Double.self))
        }
        guard h > 0 else { throw argumentError("empty region") }
        return try draw(params: &params, width: Int(w), height: Int(h), cancel: cancel)
    }

    /// The page's text in reading order. Throws `.unsupported` when the page was loaded with `text: false`.
    public func text() throws -> Text {
        var out: OpaquePointer?
        try check(lp_page_text(try handle.get(), &out))
        return Text(out!)
    }

    // MARK: - Private

    private func renderParams(background: UInt32, threads: Int32) -> lp_render_params {
        var p = lp_render_params()
        lp_render_params_init(&p)
        p.background = background
        p.threads = threads
        return p
    }

    private func draw(params: inout lp_render_params, width: Int, height: Int, cancel: CancelToken?) throws -> Bitmap {
        guard height > 0 else { throw argumentError("empty page") }
        let (bytes, overflow) = width.multipliedReportingOverflow(by: height)
        guard !overflow, bytes <= Int.max / 4, let cw = Int32(exactly: width), let ch = Int32(exactly: height) else {
            throw argumentError("bitmap too large")
        }
        let page = try handle.get()
        var pixels = Data(count: bytes * 4)
        try withCancel(cancel) { c in
            params.cancel = c
            let status = pixels.withUnsafeMutableBytes { px -> lp_status in
                var bm = lp_bitmap(pixels: px.baseAddress, width: cw, height: ch, stride: width * 4,
                                   format: LP_RGBA8_PREMULTIPLIED)
                return lp_page_render(page, &params, &bm)
            }
            params.cancel = nil
            try check(status)
        }
        return Bitmap(width: width, height: height, pixels: pixels)
    }
}

#if canImport(CoreGraphics)
extension Bitmap {
    /// The bitmap as a CGImage in the sRGB colour space.
    public var cgImage: CGImage? {
        guard let provider = CGDataProvider(data: pixels as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB) else { return nil }
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: bytesPerRow,
                       space: space,
                       bitmapInfo: CGBitmapInfo(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue),
                       provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent)
    }
}
#endif
