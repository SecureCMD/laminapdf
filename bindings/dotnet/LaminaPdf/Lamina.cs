// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Runtime.InteropServices;

namespace LaminaPdf;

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
}

/// <summary>A failed call into the library.</summary>
public class LaminaException : Exception
{
    /// <summary>Creates the exception.</summary>
    public LaminaException(Status status, string message) : base(message) => Status = status;

    /// <summary>What failed.</summary>
    public Status Status { get; }

    internal static void Check(Status s)
    {
        if (s != Status.Ok) throw Create(s);
    }

    internal static LaminaException Create(Status s)
    {
        string message = Native.Utf8(Native.lp_error_message()) ?? s.ToString();
        return s switch
        {
            Status.Cancelled => new OperationCanceledLaminaException(message),
            _ => new LaminaException(s, message),
        };
    }
}

/// <summary>A call stopped by its <see cref="CancelToken"/>.</summary>
public sealed class OperationCanceledLaminaException(string message) : LaminaException(Status.Cancelled, message);

/// <summary>Library-wide information and the tools for AI agents.</summary>
public static class Lamina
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
public sealed class LaminaContext : IDisposable
{
    internal readonly ContextHandle Handle;

    /// <summary>Creates a context.</summary>
    /// <param name="threads">Default threads per call; 0 for the number of cores.</param>
    /// <param name="fontDirectory">A folder of fonts used for fonts the documents do not embed; null for none.</param>
    /// <param name="cacheBudget">Bytes of decoded images kept per document; 0 keeps them until trimmed.</param>
    public LaminaContext(int threads = 0, string? fontDirectory = null, long cacheBudget = 0)
    {
        ContextOptions o = default;
        Native.lp_context_options_init(ref o);
        o.threads = threads;
        o.cache_budget = (nuint)Math.Max(0, cacheBudget);
        IntPtr dir = fontDirectory is null ? IntPtr.Zero : Marshal.StringToCoTaskMemUTF8(fontDirectory);
        try
        {
            o.font_dir = dir;
            LaminaException.Check(Native.lp_context_create(ref o, out Handle));
        }
        finally
        {
            Marshal.FreeCoTaskMem(dir);
        }
    }

    /// <summary>Releases cached decoded images until at most <paramref name="targetBytes"/> remain.</summary>
    public void Trim(long targetBytes = 0) => Native.lp_context_trim(Handle, (nuint)Math.Max(0, targetBytes));

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>
/// Stops calls that are given it: they throw <see cref="OperationCanceledLaminaException"/> as soon as they
/// notice. Fire it from any thread.
/// </summary>
public sealed class CancelToken : IDisposable
{
    internal readonly CancelHandle Handle;

    /// <summary>Creates a token that has not been fired.</summary>
    public CancelToken() => LaminaException.Check(Native.lp_cancel_create(out Handle));

    /// <summary>Stops the calls using the token.</summary>
    public void Fire() => Native.lp_cancel_fire(Handle);

    /// <summary>Makes the token usable again.</summary>
    public void Reset() => Native.lp_cancel_reset(Handle);

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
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
