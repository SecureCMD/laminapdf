// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
package com.securecmd.leyendapdf

/**
 * A display's colour profile ([RenderOptions.display]): pages are drawn in sRGB and, with a profile, converted to
 * the display's colours in one step. Created from the ICC profile the system gives for the screen (RGB); the app
 * keeps showing the result as plain (SDR) content.
 */
class DisplayProfile internal constructor(handle: Long) : NativeObject(handle, "DisplayProfile") {
    override fun destroy(handle: Long) = Native.displayProfileDestroy(handle)

    /** The profile's description, as it names itself. */
    val name: String
        get() = withHandle { Native.displayProfileName(it) }

    /** The display is sRGB: nothing changes. */
    val isSrgb: Boolean
        get() = withHandle { Native.displayProfileIsSrgb(it) }

    /** One colour, 0xRRGGBB, as the display needs it: for what the app draws around pages. */
    fun color(rgb: Int): Int = withHandle { Native.displayColor(it, rgb) }

    companion object {
        /** Throws [LeyendaException] with [Status.ARGUMENT] when [icc] is not an RGB ICC profile. */
        @JvmStatic
        fun create(icc: ByteArray): DisplayProfile = DisplayProfile(Native.displayProfileCreate(icc))
    }
}

// The handle of an optional display profile, 0 for none, held for the duration of block.
internal inline fun <R> withDisplay(display: DisplayProfile?, block: (Long) -> R): R =
    if (display == null) block(0L) else display.withHandle(block)
