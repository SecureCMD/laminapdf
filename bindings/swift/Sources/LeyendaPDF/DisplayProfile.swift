// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// A display's colour profile.

import CLeyendaPDF
import Foundation

/// A display's colour profile (`Page.render(width:…display:)`, `View.setRender(…display:)`): pages are drawn in sRGB
/// and, with a profile, converted to the display's colours in one step. Created from the ICC profile the system
/// gives for the screen (on Apple platforms, the screen's `NSColorSpace`/`CGColorSpace` ICC data); the app keeps
/// showing the result as plain (SDR) content.
public final class DisplayProfile: @unchecked Sendable {
    let handle: Handle

    /// Throws `.argument` when `icc` is not an RGB ICC profile.
    public init(icc: Data) throws {
        var out: OpaquePointer?
        try icc.withUnsafeBytes { b in try check(lp_display_profile_create(b.baseAddress, b.count, &out)) }
        guard let p = out else { throw argumentError("no profile") }
        handle = Handle(p, kind: "display profile") { lp_display_profile_destroy($0) }
    }

    /// The profile's description, as it names itself.
    public var name: String {
        get throws { String(cString: lp_display_profile_name(try handle.get())) }
    }

    /// The display is sRGB: nothing changes.
    public var isSRGB: Bool {
        get throws { lp_display_profile_is_srgb(try handle.get()) != 0 }
    }

    /// One colour, 0xRRGGBB, as the display needs it: for what the app draws around pages.
    public func color(_ rgb: UInt32) throws -> UInt32 {
        lp_display_color(try handle.get(), rgb)
    }
}
