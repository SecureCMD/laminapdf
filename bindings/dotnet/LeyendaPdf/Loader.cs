// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT

using System;
using System.Collections.Generic;

namespace LeyendaPdf;

/// <summary>Bytes <see cref="Offset"/> to <see cref="Offset"/> + <see cref="Length"/> of a file.</summary>
public readonly record struct ByteRange(long Offset, long Length);

/// <summary>
/// A document whose bytes arrive in pieces, in any order: a remote file read with range requests. The app fetches the
/// ranges in <see cref="Needed"/> and hands them to <see cref="Add"/>; the document opens (<see cref="Open"/>), and each
/// page can be loaded (<see cref="PdfDocument.IsPageReady"/>), as soon as its own bytes are in. Linearized files open
/// with their first page in one request. Until the whole file is in, document functions that read beyond one page
/// (search, outline, forms, signatures, saving…) throw <see cref="LeyendaException"/> with <see cref="Status.Pending"/>
/// and ask for the whole file, and loading a page that is not ready throws it too. Thread-safe.
/// </summary>
public sealed class Loader : IDisposable
{
    internal readonly LoaderHandle Handle;

    /// <summary>A loader for a file of <paramref name="length"/> bytes.</summary>
    public Loader(LeyendaContext context, long length)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentOutOfRangeException.ThrowIfNegative(length);
        LeyendaException.Check(Native.lp_loader_create(context.Handle, (ulong)length, out LoaderHandle h));
        Handle = h;
        Length = length;
    }

    /// <summary>The size of the file in bytes.</summary>
    public long Length { get; }

    /// <summary>Bytes of the file at <paramref name="offset"/>; any already received are ignored.</summary>
    public unsafe void Add(long offset, ReadOnlySpan<byte> data)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(offset);
        fixed (byte* p = data) LeyendaException.Check(Native.lp_loader_add(Handle, (ulong)offset, p, (nuint)data.Length));
    }

    /// <summary>The ranges asked for and not received yet, in file order.</summary>
    public unsafe IReadOnlyList<ByteRange> Needed
    {
        get
        {
            for (;;)
            {
                int n = (int)Native.lp_loader_needed(Handle, null, 0);
                var buf = new ByteRangeNative[Math.Max(n, 1)];
                int again;
                fixed (ByteRangeNative* p = buf) again = (int)Native.lp_loader_needed(Handle, p, (nuint)buf.Length);
                if (again > buf.Length) continue;  // asked for more meanwhile
                var list = new List<ByteRange>(again);
                for (int i = 0; i < again; ++i) list.Add(new ByteRange((long)buf[i].offset, (long)buf[i].length));
                return list;
            }
        }
    }

    /// <summary>Bytes received so far.</summary>
    public long Received => (long)Native.lp_loader_received(Handle);

    /// <summary>The whole file is in.</summary>
    public bool IsComplete => Received == Length;

    /// <summary>Opens the document from the bytes received; null while more are needed (<see cref="Needed"/>).
    /// Documents keep the bytes after the loader is disposed.</summary>
    /// <exception cref="LeyendaException">As <see cref="PdfDocument.Open(LeyendaContext, string, string?, CancelToken?, ProgressHandler?, StrictSpec, CompatSpec)"/>.</exception>
    public PdfDocument? Open(string? password = null)
    {
        Status s = Native.lp_loader_open(Handle, password, out DocumentHandle h);
        if (s == Status.Pending)
        {
            h.Dispose();
            return null;
        }
        LeyendaException.Check(s);
        return new PdfDocument(h);
    }

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}
