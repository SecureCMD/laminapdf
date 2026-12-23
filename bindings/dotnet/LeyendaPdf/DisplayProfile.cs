// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT

using System;

namespace LeyendaPdf;

/// <summary>
/// A display's colour profile (<see cref="RenderOptions.Display"/>): pages are drawn in sRGB and, with a profile,
/// converted to the display's colours in one step. Created from the ICC profile the system gives for the screen (RGB);
/// the app keeps showing the result as plain (SDR) content.
/// </summary>
public sealed class DisplayProfile : IDisposable
{
    internal readonly DisplayProfileHandle Handle;

    private DisplayProfile(DisplayProfileHandle handle) => Handle = handle;

    /// <summary>A profile from an ICC profile's bytes.</summary>
    /// <exception cref="LeyendaException">Not an RGB ICC profile (<see cref="Status.Argument"/>).</exception>
    public static unsafe DisplayProfile Create(ReadOnlySpan<byte> icc)
    {
        fixed (byte* p = icc)
        {
            LeyendaException.Check(Native.lp_display_profile_create(p, (nuint)icc.Length, out DisplayProfileHandle h));
            return new DisplayProfile(h);
        }
    }

    /// <summary>The profile's description, as it names itself.</summary>
    public string Name => Native.Utf8(Native.lp_display_profile_name(Handle)) ?? "";

    /// <summary>The display is sRGB: nothing changes.</summary>
    public bool IsSrgb => Native.lp_display_profile_is_srgb(Handle) != 0;

    /// <summary>One colour, 0xRRGGBB, as the display needs it: for what the app draws around pages.</summary>
    public uint Color(uint rgb) => Native.lp_display_color(Handle, rgb);

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}
