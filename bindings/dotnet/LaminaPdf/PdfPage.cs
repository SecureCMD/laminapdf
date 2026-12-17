// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;

namespace LaminaPdf;

/// <summary>A loaded page. It can be drawn from several threads at once.</summary>
public sealed class PdfPage : IDisposable
{
    internal readonly PageHandle Handle;

    internal PdfPage(PageHandle handle, int index)
    {
        Handle = handle;
        Index = index;
    }

    /// <summary>The page's index in the document, from 0.</summary>
    public int Index { get; }

    /// <summary>The page's visible area and rotation.</summary>
    public PageBox Box
    {
        get
        {
            PageBoxNative b = default;
            b.size = (uint)Unsafe.SizeOf<PageBoxNative>();
            LaminaException.Check(Native.lp_page_get_box(Handle, ref b));
            return new PageBox(b.x0, b.y0, b.x1, b.y1, b.rotate);
        }
    }

    /// <summary>Draws the whole page, rotated as it should be shown, <paramref name="width"/> pixels wide.</summary>
    public unsafe RenderedImage Render(int width, uint background = 0xFFFFFFFF, CancelToken? cancel = null)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(width, 1);
        PageBoxNative box = Box.ToNative();
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        Native.lp_fit_matrix(ref box, width, 0, p.matrix);
        int height = Native.lp_fit_height(ref box, width);
        return Draw(ref p, width, height, background, cancel);
    }

    /// <summary>Draws the region <paramref name="x0"/>, <paramref name="y0"/> – <paramref name="x1"/>,
    /// <paramref name="y1"/> of the page (page units), <paramref name="width"/> pixels wide.</summary>
    public unsafe RenderedImage RenderRegion(double x0, double y0, double x1, double y1, int width, uint background = 0xFFFFFFFF,
                                             CancelToken? cancel = null)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(width, 1);
        PageBoxNative box = Box.ToNative();
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        int height = Native.lp_region_matrix(ref box, x0, y0, x1, y1, width, p.matrix);
        if (height <= 0) throw new ArgumentException("The region is empty.");
        return Draw(ref p, width, height, background, cancel);
    }

    private unsafe RenderedImage Draw(ref RenderParams p, int width, int height, uint background, CancelToken? cancel)
    {
        byte[] px = new byte[checked(width * height * 4)];
        Render(px, width, height, width * 4, ref p, background, cancel);
        return new RenderedImage(width, height, px);
    }

    /// <summary>
    /// Draws the page into caller memory: <paramref name="rgba"/> holds <paramref name="height"/> rows of
    /// <paramref name="stride"/> bytes, 4 per pixel (RGBA, straight alpha). <paramref name="matrix"/> maps page units
    /// to pixels: x' = a x + c y + e, y' = b x + d y + f, given as { a, b, c, d, e, f }.
    /// </summary>
    public unsafe void Render(Span<byte> rgba, int width, int height, int stride, ReadOnlySpan<double> matrix,
                              uint background = 0xFFFFFFFF, CancelToken? cancel = null)
    {
        if (matrix.Length != 6) throw new ArgumentException("The matrix has six numbers.", nameof(matrix));
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        for (int i = 0; i < 6; ++i) p.matrix[i] = matrix[i];
        Render(rgba, width, height, stride, ref p, background, cancel);
    }

    private unsafe void Render(Span<byte> rgba, int width, int height, int stride, ref RenderParams p, uint background,
                               CancelToken? cancel)
    {
        if (width < 1 || height < 1 || stride < width * 4 || (long)stride * (height - 1) + width * 4 > rgba.Length)
            throw new ArgumentException("The buffer is too small for the bitmap.");
        p.background = background;
        fixed (byte* px = rgba)
        {
            var bm = new BitmapNative { pixels = (IntPtr)px, width = width, height = height, stride = (nuint)stride, format = 3 };
            using var c = new CancelRef(cancel);
            p.cancel = c.Pointer;
            LaminaException.Check(Native.lp_page_render(Handle, ref p, ref bm));
        }
    }

    /// <summary>The page's text. It outlives the page.</summary>
    /// <exception cref="LaminaException">The page was loaded without text (<see cref="Status.Unsupported"/>).</exception>
    public PdfText Text()
    {
        LaminaException.Check(Native.lp_page_text(Handle, out TextHandle t));
        return new PdfText(t);
    }

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>
/// A page's text in reading order, with its characters, blocks and exports. Characters are indexed from 0;
/// ranges (index, count) are the same ones search results and chunks refer to.
/// </summary>
public sealed class PdfText : IDisposable
{
    internal readonly TextHandle Handle;

    internal PdfText(TextHandle handle) => Handle = handle;

    /// <summary>Characters, including the spaces and line breaks the layout adds.</summary>
    public int Count => Native.lp_text_count(Handle);

    /// <summary>All the text: lines joined by "\n", blocks separated by an empty line.</summary>
    public override string ToString() => Range(0, Count);

    /// <summary>The characters [index, index + count) as they are.</summary>
    public unsafe string Range(int index, int count) => Native.ReadString((b, n) => Native.lp_text_utf8(Handle, index, count, b, n));

    /// <summary>The characters [index, index + count) as running text: lines joined with spaces, hyphenated words joined.</summary>
    public unsafe string Plain(int index, int count) => Native.ReadString((b, n) => Native.lp_text_plain(Handle, index, count, b, n));

    /// <summary>The page as Markdown: headings, lists, emphasis and tables.</summary>
    /// <param name="headersFooters">Include running headers and footers.</param>
    public unsafe string Markdown(bool headersFooters = false) =>
        Native.ReadString((b, n) => Native.lp_text_markdown(Handle, headersFooters ? 1u : 0u, b, n));

    /// <summary>The page's blocks as JSON: kinds, boxes, character ranges, font sizes and text.</summary>
    public unsafe string Json() => Native.ReadString((b, n) => Native.lp_text_json(Handle, b, n));

    /// <summary>A character.</summary>
    public TextChar Char(int index)
    {
        TextCharNative c = default;
        Native.lp_text_char_init(ref c);
        LaminaException.Check(Native.lp_text_get_char(Handle, index, ref c));
        QuadNative q = c.quad;
        return new TextChar((int)c.code_point, [q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3], c.font_size, c.line, c.block,
                            (c.flags & 2) != 0, (c.flags & 1) != 0);
    }

    /// <summary>The blocks in reading order.</summary>
    public IReadOnlyList<TextBlock> Blocks()
    {
        int n = Native.lp_text_block_count(Handle);
        var list = new List<TextBlock>(n);
        for (int i = 0; i < n; ++i)
        {
            TextBlockNative b = default;
            Native.lp_text_block_init(ref b);
            LaminaException.Check(Native.lp_text_get_block(Handle, i, ref b));
            list.Add(new TextBlock((BlockKind)b.kind, b.level, b.first, b.count, b.x0, b.y0, b.x1, b.y1, b.font_size,
                                   b.bold != 0, b.italic != 0, b.table, b.row, b.col));
        }
        return list;
    }

    /// <summary>The first match of <paramref name="query"/> at or after character <paramref name="start"/>; null when none.</summary>
    public (int Index, int Count)? Find(string query, SearchOptions? options = null, int start = 0)
    {
        ArgumentNullException.ThrowIfNull(query);
        SearchOptionsNative o = (options ?? new SearchOptions()).ToNative();
        return Native.lp_text_find(Handle, query, ref o, start, out int index, out int count) != 0 ? (index, count) : null;
    }

    /// <summary>The text around [index, index + count) on its line, about <paramref name="context"/> characters on each
    /// side, and where the range is in it (UTF-16 code units).</summary>
    public unsafe (string Snippet, int Offset, int Length) Snippet(int index, int count, int context = 60)
    {
        int off = 0, len = 0;
        nuint n = Native.lp_text_snippet(Handle, index, count, context, null, 0, out _, out _);
        byte[] buf = new byte[(int)n + 1];
        fixed (byte* p = buf) Native.lp_text_snippet(Handle, index, count, context, p, n + 1, out off, out len);
        var utf8 = System.Text.Encoding.UTF8;
        var bytes = new ReadOnlySpan<byte>(buf, 0, (int)n);
        off = Math.Clamp(off, 0, (int)n);
        len = Math.Clamp(len, 0, (int)n - off);
        return (utf8.GetString(bytes), utf8.GetCharCount(bytes[..off]), utf8.GetCharCount(bytes.Slice(off, len)));
    }

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}
