// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace LeyendaPdf;

// Keeps an optional handle alive during a native call and gives its pointer.
internal readonly ref struct SafeRef
{
    private readonly SafeHandle? handle;
    public readonly IntPtr Pointer;

    public SafeRef(SafeHandle? h)
    {
        handle = h;
        Pointer = IntPtr.Zero;
        if (h is null) return;
        bool added = false;
        h.DangerousAddRef(ref added);
        Pointer = h.DangerousGetHandle();
    }

    public void Dispose()
    {
        handle?.DangerousRelease();
    }
}

internal static unsafe class Lists
{
    internal delegate int QuadsOf(QuadNative* quads, int cap);

    internal static IReadOnlyList<Quad> Quads(int count, QuadsOf f)
    {
        if (count <= 0) return [];
        var buf = new QuadNative[count];
        int n;
        fixed (QuadNative* p = buf) n = f(p, count);
        n = Math.Min(n, count);
        var list = new Quad[Math.Max(0, n)];
        for (int i = 0; i < list.Length; ++i) list[i] = Quad.From(buf[i]);
        return list;
    }

    internal delegate long SizedBytes(byte* buf, nuint cap);

    // Bytes from a function that copies them into (buf, cap) and returns their full size, or -1 when there are none.
    internal static byte[]? Bytes(SizedBytes f)
    {
        long n = f(null, 0);
        if (n < 0) return null;
        if (n > Array.MaxLength) throw new OutOfMemoryException();
        byte[] buf = new byte[n];
        if (n == 0) return buf;
        long m;
        fixed (byte* p = buf) m = f(p, (nuint)n);
        return m < 0 ? null : m >= n ? buf : buf.AsSpan(0, (int)m).ToArray();
    }
}

/// <summary>The links of a page, in drawing order. They outlive the page. Thread-safe.</summary>
public sealed class PdfLinks : IReadOnlyList<Link>, IDisposable
{
    internal readonly LinksHandle Handle;
    private readonly Link[] items;

    internal unsafe PdfLinks(LinksHandle handle)
    {
        Handle = handle;
        int n = Native.lp_links_count(handle);
        items = new Link[Math.Max(0, n)];
        for (int i = 0; i < items.Length; ++i)
        {
            LinkNative k = default;
            ActionNative a = default;
            Native.lp_link_init(ref k);
            Native.lp_action_init(ref a);
            LeyendaException.Check(Native.lp_links_get(handle, i, ref k));
            LeyendaException.Check(Native.lp_links_action(handle, i, ref a));
            int index = i;
            IReadOnlyList<Quad> quads = Lists.Quads(k.quad_count, (q, cap) => Native.lp_links_quads(handle, index, q, cap));
            items[i] = new Link(k.x0, k.y0, k.x1, k.y1, quads, PdfAction.From(a));
        }
    }

    /// <summary>The topmost link containing the point (page units); null when none.</summary>
    public int? Hit(double x, double y)
    {
        int i = Native.lp_links_hit(Handle, x, y);
        return i < 0 ? null : i;
    }

    /// <inheritdoc/>
    public Link this[int index] => (uint)index < (uint)items.Length ? items[index] : throw new ArgumentOutOfRangeException(nameof(index));
    /// <inheritdoc/>
    public int Count => items.Length;
    /// <inheritdoc/>
    public IEnumerator<Link> GetEnumerator() => ((IEnumerable<Link>)items).GetEnumerator();
    IEnumerator IEnumerable.GetEnumerator() => items.GetEnumerator();

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>The annotations of a page, in drawing order, as data. They outlive the page and the document. Thread-safe.</summary>
public sealed class PdfAnnotations : IReadOnlyList<Annotation>, IDisposable
{
    internal readonly AnnotsHandle Handle;
    private readonly Annotation[] items;

    internal unsafe PdfAnnotations(AnnotsHandle handle)
    {
        Handle = handle;
        int n = Native.lp_annots_count(handle);
        items = new Annotation[Math.Max(0, n)];
        for (int i = 0; i < items.Length; ++i)
        {
            AnnotNative a = default;
            Native.lp_annot_init(ref a);
            LeyendaException.Check(Native.lp_annots_get(handle, i, ref a));
            int index = i;
            IReadOnlyList<Quad> quads = Lists.Quads(a.quad_count, (q, cap) => Native.lp_annots_quads(handle, index, q, cap));
            items[i] = new Annotation(Native.Utf8(a.type) ?? "", a.x0, a.y0, a.x1, a.y1, Native.Utf8(a.contents) ?? "",
                                      Native.Utf8(a.author) ?? "", Native.Utf8(a.subject) ?? "", Native.Utf8(a.name) ?? "",
                                      Native.Utf8(a.modified) ?? "", Native.Utf8(a.created) ?? "", Native.Utf8(a.state) ?? "",
                                      Native.Utf8(a.state_model) ?? "", a.in_reply_to, a.reply_is_group != 0, a.popup,
                                      a.parent, (AnnotationFlags)a.flags, a.has_color != 0 ? new RgbColor(a.r, a.g, a.b) : null,
                                      a.opacity, quads, a.has_file != 0, Native.Utf8(a.file_name) ?? "", a.file_size)
            {
                Layer = Native.Utf8(Native.lp_annots_layer(handle, i)) ?? "",
                MarkupKind = Native.lp_annots_markup_kind(handle, i) is int k and > 0 ? (MarkupKind)k : null,
                InkWords = InkWords(handle, i),
                Snapped = Native.lp_annots_snapped(handle, i) != 0,
            };
        }
    }

    /// <summary>The indices of the annotations inside <paramref name="polygon"/> (x, y pairs in page units, closed): those
    /// with at least <paramref name="fraction"/> of their points inside (an ink's stroke points, a line's ends, a
    /// polygon's vertices, otherwise its rectangle's corners, edge middles and centre). Popups are left out.</summary>
    public unsafe IReadOnlyList<int> Lasso(ReadOnlySpan<double> polygon, double fraction = 0.5)
    {
        if (polygon.Length % 2 != 0) throw new ArgumentException("The polygon needs x, y pairs.", nameof(polygon));
        fixed (double* p = polygon)
        {
            int n = Native.lp_annots_lasso(Handle, p, polygon.Length / 2, fraction, null, 0);
            while (true)
            {
                if (n <= 0) return [];
                var buf = new int[n];
                int again;
                fixed (int* o = buf) again = Native.lp_annots_lasso(Handle, p, polygon.Length / 2, fraction, o, n);
                if (again <= n) return again == n ? buf : buf[..Math.Max(again, 0)];
                n = again;
            }
        }
    }

    private static unsafe IReadOnlyList<InkWord> InkWords(AnnotsHandle handle, int index)
    {
        int n = Native.lp_annots_ink_words(handle, index, null, 0);
        while (n > 0)
        {
            var buf = new InkWordNative[n];
            for (int k = 0; k < n; ++k) Native.lp_ink_word_init(ref buf[k]);
            int got;
            fixed (InkWordNative* p = buf) got = Native.lp_annots_ink_words(handle, index, p, n);
            if (got <= n)
            {
                var words = new InkWord[Math.Max(got, 0)];
                for (int k = 0; k < words.Length; ++k) words[k] = new InkWord(Native.Utf8(buf[k].text) ?? "", Quad.From(buf[k].quad));
                return words;
            }
            n = got;
        }
        return [];
    }

    /// <summary>The matches of a query in the handwritten notes of the page (<see cref="Annotation.InkWords"/>), in
    /// annotation and word order, matched as <see cref="PdfText"/> search matches.</summary>
    /// <param name="query">What to find.</param>
    /// <param name="options">How to match; null for the defaults.</param>
    public unsafe IReadOnlyList<InkMatch> Find(string query, SearchOptions? options = null)
    {
        ArgumentNullException.ThrowIfNull(query);
        SearchOptionsNative o = (options ?? new SearchOptions()).ToNative();
        int n = Native.lp_annots_find(Handle, query, ref o, null, 0);
        while (n > 0)
        {
            var buf = new InkMatchNative[n];
            for (int k = 0; k < n; ++k) Native.lp_ink_match_init(ref buf[k]);
            int got;
            fixed (InkMatchNative* p = buf) got = Native.lp_annots_find(Handle, query, ref o, p, n);
            if (got <= n)
            {
                var list = new InkMatch[Math.Max(got, 0)];
                for (int k = 0; k < list.Length; ++k)
                    list[k] = new InkMatch(buf[k].annot, buf[k].first_word, buf[k].word_count, Quad.From(buf[k].quad));
                return list;
            }
            n = got;
        }
        return [];
    }

    /// <summary>The contents of the file an annotation attaches; null when it has none or it cannot be read.</summary>
    public unsafe byte[]? FileData(int index) => Lists.Bytes((b, n) => Native.lp_annots_file(Handle, index, b, n));

    /// <inheritdoc/>
    public Annotation this[int index] => (uint)index < (uint)items.Length ? items[index] : throw new ArgumentOutOfRangeException(nameof(index));
    /// <inheritdoc/>
    public int Count => items.Length;
    /// <inheritdoc/>
    public IEnumerator<Annotation> GetEnumerator() => ((IEnumerable<Annotation>)items).GetEnumerator();
    IEnumerator IEnumerable.GetEnumerator() => items.GetEnumerator();

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>The files attached to a document. They outlive the document. Thread-safe.</summary>
public sealed class PdfAttachments : IReadOnlyList<Attachment>, IDisposable
{
    internal readonly AttachmentsHandle Handle;
    private readonly Attachment[] items;

    internal PdfAttachments(AttachmentsHandle handle)
    {
        Handle = handle;
        int n = Native.lp_attachments_count(handle);
        items = new Attachment[Math.Max(0, n)];
        for (int i = 0; i < items.Length; ++i)
        {
            AttachmentNative a = default;
            Native.lp_attachment_init(ref a);
            LeyendaException.Check(Native.lp_attachments_get(handle, i, ref a));
            items[i] = new Attachment(Native.Utf8(a.name) ?? "", Native.Utf8(a.description) ?? "", Native.Utf8(a.mime) ?? "",
                                      Native.Utf8(a.created) ?? "", Native.Utf8(a.modified) ?? "", a.file_size,
                                      a.locked != 0);
        }
    }

    /// <summary>The contents of an attached file; null when it cannot be read.</summary>
    public unsafe byte[]? Data(int index) => Lists.Bytes((b, n) => Native.lp_attachments_data(Handle, index, b, n));

    /// <inheritdoc/>
    public Attachment this[int index] => (uint)index < (uint)items.Length ? items[index] : throw new ArgumentOutOfRangeException(nameof(index));
    /// <inheritdoc/>
    public int Count => items.Length;
    /// <inheritdoc/>
    public IEnumerator<Attachment> GetEnumerator() => ((IEnumerable<Attachment>)items).GetEnumerator();
    IEnumerator IEnumerable.GetEnumerator() => items.GetEnumerator();

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}

/// <summary>
/// The layers of a document with a visibility state of their own. Pass them in <see cref="RenderOptions.Layers"/> to draw
/// pages with that state; the pages need not be loaded again. The state may be changed while pages render with it: each
/// render uses the state it finds when it starts. Reading the list gives the current state.
/// </summary>
public sealed class PdfLayers : IReadOnlyList<Layer>, IDisposable
{
    internal readonly LayersHandle Handle;

    internal PdfLayers(LayersHandle handle) => Handle = handle;

    /// <inheritdoc/>
    public int Count => Native.lp_layers_count(Handle);

    /// <summary>A layer in the current state.</summary>
    public Layer this[int index]
    {
        get
        {
            LayerNative l = default;
            Native.lp_layer_init(ref l);
            Status s = Native.lp_layers_get(Handle, index, ref l);
            if (s == Status.Argument) throw new ArgumentOutOfRangeException(nameof(index));
            LeyendaException.Check(s);
            return new Layer(Native.Utf8(l.name) ?? "", l.visible != 0, l.locked != 0);
        }
    }

    /// <summary>Shows or hides a layer. Showing one hides the others of its radio-button groups.</summary>
    public void SetVisible(int index, bool visible) =>
        LeyendaException.Check(Native.lp_layers_set_visible(Handle, index, visible ? 1 : 0));

    /// <summary>The layer panel as the document presents it: layers and labels, nested.</summary>
    public IReadOnlyList<LayerRow> Rows()
    {
        int n = Native.lp_layers_row_count(Handle);
        var rows = new List<LayerRow>(Math.Max(0, n));
        for (int i = 0; i < n; ++i)
        {
            LayerRowNative r = default;
            Native.lp_layer_row_init(ref r);
            LeyendaException.Check(Native.lp_layers_get_row(Handle, i, ref r));
            rows.Add(new LayerRow(r.layer, Native.Utf8(r.label), r.depth));
        }
        return rows;
    }

    /// <summary>The names of the alternate configurations the document defines (e.g. "Print", "Night").</summary>
    public IReadOnlyList<string> Configurations()
    {
        int n = Native.lp_layers_config_count(Handle);
        var names = new List<string>(Math.Max(0, n));
        for (int i = 0; i < n; ++i) names.Add(Native.Utf8(Native.lp_layers_config_name(Handle, i)) ?? "");
        return names;
    }

    /// <summary>Sets the state to a configuration of <see cref="Configurations"/>, with its automatic states for the
    /// intent of <see cref="ApplyIntent"/>; -1 for the default configuration.</summary>
    public void ApplyConfiguration(int configuration = -1) =>
        LeyendaException.Check(Native.lp_layers_apply_config(Handle, configuration));

    /// <summary>Sets the intent (initially <see cref="RenderIntent.View"/>) and the state to the default configuration with
    /// the automatic states for that intent. Layers may be changed afterwards.</summary>
    public void ApplyIntent(RenderIntent intent) => LeyendaException.Check(Native.lp_layers_apply_intent(Handle, (int)intent));

    /// <inheritdoc/>
    public IEnumerator<Layer> GetEnumerator()
    {
        int n = Count;
        for (int i = 0; i < n; ++i) yield return this[i];
    }

    IEnumerator IEnumerable.GetEnumerator() => GetEnumerator();

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}
