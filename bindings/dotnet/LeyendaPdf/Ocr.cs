// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.ExceptionServices;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.Marshalling;

namespace LeyendaPdf;

/// <summary>A word a <see cref="TextRecognizer"/> found in an image.</summary>
/// <param name="Text">The word.</param>
/// <param name="Quad">Where it lies, in image pixels from the top left, y down, corners along the text's direction:
/// (X0, Y0) top left, (X1, Y1) top right, (X2, Y2) bottom right, (X3, Y3) bottom left.</param>
/// <param name="Confidence">0-1; null when the recogniser does not say.</param>
public readonly record struct OcrWord(string Text, Quad Quad, float? Confidence = null);

/// <summary>
/// Finds the words in an image of a page, for <see cref="PdfDocument.Ocr"/>: <paramref name="image"/> RGBA, opaque;
/// <paramref name="languages"/> and <paramref name="cancel"/> as <see cref="PdfDocument.Ocr"/> was given them. Called on
/// the thread that called <see cref="PdfDocument.Ocr"/>, one page after another; what it throws,
/// <see cref="PdfDocument.Ocr"/> throws.
/// </summary>
public delegate IReadOnlyList<OcrWord> TextRecognizer(RenderedImage image, string? languages, CancelToken? cancel);

/// <summary>Which pages <see cref="PdfDocument.Ocr"/> recognises.</summary>
public enum OcrPages
{
    /// <summary>Scanned pages without text of their own, and pages recognised before.</summary>
    Scans = 0,
    /// <summary>Any page without text of its own.</summary>
    NoText = 1,
    /// <summary>Every page.</summary>
    All = 2,
}

/// <summary>The provenance of a page's text layer from <see cref="PdfDocument.Ocr"/>.</summary>
/// <param name="Provider">The recogniser's name.</param>
/// <param name="Version">The recogniser's version.</param>
/// <param name="Languages">As given to the recogniser.</param>
/// <param name="Date">When the page was recognised, a PDF date.</param>
/// <param name="Deterministic">The same image always gives the same words.</param>
/// <param name="Words">Words in the layer.</param>
public sealed record OcrInfo(string Provider, string Version, string Languages, string Date, bool Deterministic, int Words);

// A recogniser behind the native callback. What it throws is kept and rethrown when the call returns.
internal sealed unsafe class OcrRef : IDisposable
{
    private readonly TextRecognizer recognizer;
    private readonly string? languages;
    private readonly CancelToken? cancel;
    private GCHandle gc;
    private ExceptionDispatchInfo? error;

    public OcrRef(TextRecognizer recognizer, string? languages, CancelToken? cancel)
    {
        this.recognizer = recognizer;
        this.languages = languages;
        this.cancel = cancel;
        gc = GCHandle.Alloc(this);
    }

    public delegate* unmanaged[Cdecl]<void*, BitmapNative*, byte*, IntPtr, IntPtr, Status> Function => &Recognise;

    public void* User => (void*)GCHandle.ToIntPtr(gc);

    public void Rethrow() => error?.Throw();

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static Status Recognise(void* user, BitmapNative* image, byte* languages, IntPtr sink, IntPtr cancel)
    {
        var o = (OcrRef)GCHandle.FromIntPtr((IntPtr)user).Target!;
        try
        {
            int w = image->width, h = image->height;
            var rgba = new byte[checked(w * h * 4)];
            for (int y = 0; y < h; ++y)
                new ReadOnlySpan<byte>((byte*)image->pixels + (nint)y * (nint)image->stride, w * 4)
                    .CopyTo(rgba.AsSpan(y * w * 4, w * 4));
            foreach (OcrWord word in o.recognizer(new RenderedImage(w, h, rgba), o.languages, o.cancel))
            {
                ArgumentNullException.ThrowIfNull(word.Text);
                OcrWordNative c = default;
                Native.lp_ocr_word_init(ref c);
                Quad q = word.Quad;
                c.quad[0] = q.X0; c.quad[1] = q.Y0; c.quad[2] = q.X1; c.quad[3] = q.Y1;
                c.quad[4] = q.X2; c.quad[5] = q.Y2; c.quad[6] = q.X3; c.quad[7] = q.Y3;
                c.confidence = word.Confidence ?? -1;
                byte* text = Utf8StringMarshaller.ConvertToUnmanaged(word.Text);
                try
                {
                    c.text = text;
                    LeyendaException.Check(Native.lp_ocr_sink_add_word(sink, ref c));
                }
                finally
                {
                    Utf8StringMarshaller.Free(text);
                }
            }
            return Status.Ok;
        }
        catch (Exception e)
        {
            o.error = ExceptionDispatchInfo.Capture(e);
            return e is OperationCanceledLeyendaException ? Status.Cancelled : Status.IO;
        }
    }

    public void Dispose()
    {
        if (gc.IsAllocated) gc.Free();
    }
}
