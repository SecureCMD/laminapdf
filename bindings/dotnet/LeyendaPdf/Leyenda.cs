// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Runtime.CompilerServices;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.Marshalling;

namespace LeyendaPdf;

/// <summary>The result of a native call.</summary>
public enum Status
{
    /// <summary>Success.</summary>
    Ok = 0,
    /// <summary>A null or closed handle, an index out of range, or an invalid argument.</summary>
    Argument = 1,
    /// <summary>The file cannot be opened or read.</summary>
    IO = 2,
    /// <summary>Not a PDF, or damaged beyond repair.</summary>
    Format = 3,
    /// <summary>Encrypted: the password is missing or wrong.</summary>
    Password = 4,
    /// <summary>A feature this build or platform does not provide.</summary>
    Unsupported = 5,
    /// <summary>Out of memory.</summary>
    Memory = 6,
    /// <summary>The call's <see cref="CancelToken"/> was fired.</summary>
    Cancelled = 7,
    /// <summary>The document takes no such edit or save: its permissions do not allow it, or it was repaired when opened.</summary>
    ReadOnly = 8,
    /// <summary>Bytes of a document opened from a <see cref="Loader"/> have not arrived yet.</summary>
    Pending = 9,
}

/// <summary>A failed call into the library.</summary>
public class LeyendaException : Exception
{
    /// <summary>Creates the exception.</summary>
    public LeyendaException(Status status, string message) : base(message) => Status = status;

    /// <summary>What failed.</summary>
    public Status Status { get; }

    internal static void Check(Status s)
    {
        if (s != Status.Ok) throw Create(s);
    }

    internal static LeyendaException Create(Status s)
    {
        string message = Native.Utf8(Native.lp_error_message()) ?? s.ToString();
        return s switch
        {
            Status.Cancelled => new OperationCanceledLeyendaException(message),
            _ => new LeyendaException(s, message),
        };
    }
}

/// <summary>A call stopped by its <see cref="CancelToken"/>.</summary>
public sealed class OperationCanceledLeyendaException(string message) : LeyendaException(Status.Cancelled, message);

/// <summary>Library-wide information and the tools for AI agents.</summary>
public static class Leyenda
{
    /// <summary>The version of the native library: (major &lt;&lt; 16) | (minor &lt;&lt; 8) | patch.</summary>
    public static uint Version => Native.lp_version();

    /// <summary>The version of the native library, e.g. "0.4.0".</summary>
    public static string VersionString => Native.Utf8(Native.lp_version_string()) ?? "";

    /// <summary>
    /// The catalogue of read-only tools over a document for an AI agent, as a JSON array of
    /// {"name", "description", "inputSchema", "annotations"}. Run a call with <see cref="PdfDocument.CallTool"/>.
    /// </summary>
    public static unsafe string ToolsJson => Native.ReadString((b, n) => Native.lp_tools_json(b, n));
}

/// <summary>
/// Shared settings and caches for documents. Thread-safe. Dispose it after the documents opened with it.
/// </summary>
public sealed class LeyendaContext : IDisposable
{
    internal readonly ContextHandle Handle;

    /// <summary>Creates a context.</summary>
    /// <param name="threads">Default threads per call; 0 for the number of cores.</param>
    /// <param name="fontDirectory">A folder of fonts used for fonts the documents do not embed; null for none.</param>
    /// <param name="cacheBudget">Bytes of decoded images kept per document; 0 keeps them until trimmed.</param>
    /// <param name="diskCacheDirectory">A folder where views (<see cref="PdfView"/>) keep page images between runs, created
    /// if missing; null for none. Best in a folder the system may clear and does not back up.</param>
    /// <param name="diskCacheLimit">Bytes the disk cache may use; 0 for 1 GB. The least recently used images go first.</param>
    /// <param name="systemFonts">Draw a font that is not embedded with the same font installed on the device when there
    /// is one, before the substitutes; off, the output is the same on every device.</param>
    public LeyendaContext(int threads = 0, string? fontDirectory = null, long cacheBudget = 0, string? diskCacheDirectory = null,
                         long diskCacheLimit = 0, bool systemFonts = false)
    {
        ContextOptions o = default;
        Native.lp_context_options_init(ref o);
        o.threads = threads;
        o.system_fonts = systemFonts ? 1 : 0;
        o.cache_budget = (nuint)Math.Max(0, cacheBudget);
        o.disk_cache_limit = (ulong)Math.Max(0, diskCacheLimit);
        IntPtr dir = fontDirectory is null ? IntPtr.Zero : Marshal.StringToCoTaskMemUTF8(fontDirectory);
        IntPtr disk = diskCacheDirectory is null ? IntPtr.Zero : Marshal.StringToCoTaskMemUTF8(diskCacheDirectory);
        try
        {
            o.font_dir = dir;
            o.disk_cache_dir = disk;
            LeyendaException.Check(Native.lp_context_create(ref o, out Handle));
        }
        finally
        {
            Marshal.FreeCoTaskMem(dir);
            Marshal.FreeCoTaskMem(disk);
        }
    }

    /// <summary>Releases cached decoded images until at most <paramref name="targetBytes"/> remain.</summary>
    public void Trim(long targetBytes = 0) => Native.lp_context_trim(Handle, (nuint)Math.Max(0, targetBytes));

    /// <summary>Empties the disk cache, after the writes in progress.</summary>
    /// <exception cref="LeyendaException">The context has no disk cache (<see cref="Status.Unsupported"/>).</exception>
    public void ClearDiskCache() => LeyendaException.Check(Native.lp_context_clear_disk_cache(Handle));

    /// <summary>Bytes the disk cache uses, after the writes in progress; 0 without a disk cache.</summary>
    public long DiskCacheUsage => (long)Math.Min(Native.lp_context_disk_cache_usage(Handle), long.MaxValue);

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>
/// Stops calls that are given it: they throw <see cref="OperationCanceledLeyendaException"/> as soon as they
/// notice. Fire it from any thread.
/// </summary>
public sealed class CancelToken : IDisposable
{
    internal readonly CancelHandle Handle;

    /// <summary>Creates a token that has not been fired.</summary>
    public CancelToken() => LeyendaException.Check(Native.lp_cancel_create(out Handle));

    /// <summary>Stops the calls using the token.</summary>
    public void Fire() => Native.lp_cancel_fire(Handle);

    /// <summary>Makes the token usable again.</summary>
    public void Reset() => Native.lp_cancel_reset(Handle);

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>What long work is doing, for a <see cref="ProgressHandler"/>.</summary>
public enum Stage
{
    /// <summary>The document's bytes read from a stream or a <see cref="ReadAt"/>: bytes.</summary>
    Read = 1,
    /// <summary>A damaged document rebuilt from its objects: bytes of the file.</summary>
    Repair = 2,
    /// <summary>A page's contents interpreted: stored (compressed) bytes of its content streams.</summary>
    Contents = 3,
}

/// <summary>
/// Progress of an open or a page load: <paramref name="done"/> out of <paramref name="total"/> in the stage's units.
/// Called on the calling thread, at most about every 30 ms while a stage goes on, and once with done equal to total
/// when it ends. It should return quickly and not use the document or page being opened or loaded. What it throws is
/// thrown by the call when the work is over; to stop the work, fire a <see cref="CancelToken"/>.
/// </summary>
public delegate void ProgressHandler(Stage stage, ulong done, ulong total);

// A progress handler behind a native callback. After it throws it is not called again; Rethrow throws that.
internal sealed unsafe class ProgressRef : IDisposable
{
    private readonly ProgressHandler? handler;
    private GCHandle gc;
    private ExceptionDispatchInfo? error;

    public ProgressRef(ProgressHandler? handler)
    {
        this.handler = handler;
        if (handler is not null) gc = GCHandle.Alloc(this);
    }

    public delegate* unmanaged[Cdecl]<void*, int, ulong, ulong, void> Function =>
        handler is null ? null : &OnProgress;

    public void* User => handler is null ? null : (void*)GCHandle.ToIntPtr(gc);

    public bool Failed => error is not null;

    public void Rethrow() => error?.Throw();

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnProgress(void* user, int stage, ulong done, ulong total)
    {
        var p = (ProgressRef)GCHandle.FromIntPtr((IntPtr)user).Target!;
        if (p.error is not null) return;
        try
        {
            p.handler!((Stage)stage, done, total);
        }
        catch (Exception e)
        {
            p.error = ExceptionDispatchInfo.Capture(e);
        }
    }

    public void Dispose()
    {
        if (gc.IsAllocated) gc.Free();
    }
}

// Open options for one native call: the password in UTF-8, the cancel token kept alive, the progress handler.
internal unsafe ref struct OpenScope
{
    private CancelRef cancel;
    private readonly ProgressRef progress;
    private byte* password;
    public OpenOptions Options;

    public OpenScope(string? password, CancelToken? cancel, ProgressHandler? progress, StrictSpec strict = StrictSpec.None,
                     CompatSpec compat = CompatSpec.None)
    {
        this.cancel = new CancelRef(cancel);
        this.progress = new ProgressRef(progress);
        this.password = Utf8StringMarshaller.ConvertToUnmanaged(password);
        Options = default;
        Native.lp_open_options_init(ref Options);
        Options.password = this.password;
        Options.cancel = this.cancel.Pointer;
        Options.progress = this.progress.Function;
        Options.progress_user = this.progress.User;
        Options.strict = (uint)strict;
        Options.compat = (uint)compat;
    }

    // The opened document, or what the progress handler threw, or the status as an exception.
    public PdfDocument Finish(Status s, DocumentHandle h)
    {
        if (progress.Failed)
        {
            h.Dispose();
            progress.Rethrow();
        }
        LeyendaException.Check(s);
        return new PdfDocument(h);
    }

    public void Dispose()
    {
        Utf8StringMarshaller.Free(password);
        password = null;
        progress.Dispose();
        cancel.Dispose();
    }
}

// Keeps an optional token alive during a native call and gives its pointer.
internal readonly ref struct CancelRef
{
    private readonly CancelHandle? handle;
    public readonly IntPtr Pointer;

    public CancelRef(CancelToken? token)
    {
        handle = token?.Handle;
        Pointer = IntPtr.Zero;
        if (handle is null) return;
        bool added = false;
        handle.DangerousAddRef(ref added);
        Pointer = handle.DangerousGetHandle();
    }

    public void Dispose()
    {
        handle?.DangerousRelease();
    }
}
