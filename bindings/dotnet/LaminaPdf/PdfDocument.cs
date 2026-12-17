// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace LaminaPdf;

/// <summary>
/// An open PDF document. Thread-safe: pages can be loaded, drawn and read from several threads at once.
/// Pages are numbered from 0. Loaded pages keep the document's data alive until they are disposed.
/// </summary>
public sealed class PdfDocument : IDisposable
{
    internal readonly DocumentHandle Handle;

    private PdfDocument(DocumentHandle handle) => Handle = handle;

    /// <summary>Opens a file.</summary>
    /// <exception cref="LaminaException">The file cannot be read, is not a PDF, or needs a password (<see cref="Status.Password"/>).</exception>
    public static PdfDocument Open(LaminaContext context, string path, string? password = null)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentNullException.ThrowIfNull(path);
        LaminaException.Check(Native.lp_document_open_file(context.Handle, path, password, out DocumentHandle h));
        return new PdfDocument(h);
    }

    /// <summary>Opens a document held in memory; the bytes are copied.</summary>
    /// <exception cref="LaminaException">Not a PDF, or it needs a password (<see cref="Status.Password"/>).</exception>
    public static unsafe PdfDocument Open(LaminaContext context, ReadOnlySpan<byte> data, string? password = null)
    {
        ArgumentNullException.ThrowIfNull(context);
        ObjectDisposedException.ThrowIf(context.Handle.IsClosed, context);
        void* copy = NativeMemory.Alloc((nuint)Math.Max(1, data.Length));
        data.CopyTo(new Span<byte>(copy, data.Length));
        // the library frees the copy when the document is gone, or at once when opening fails
        Status s = Native.lp_document_open_memory(context.Handle, copy, (nuint)data.Length, password, &Native.FreeMemory, copy,
                                                  out DocumentHandle h);
        LaminaException.Check(s);
        return new PdfDocument(h);
    }

    /// <summary>Facts about the document.</summary>
    public DocumentInfo Info
    {
        get
        {
            DocumentInfoNative i = default;
            Native.lp_document_info_init(ref i);
            LaminaException.Check(Native.lp_document_get_info(Handle, ref i));
            return new DocumentInfo(i.page_count, i.pages_complete != 0, i.encrypted != 0, i.repaired != 0, i.permissions,
                                    i.pdf_version);
        }
    }

    /// <summary>The number of pages (see <see cref="CompletePages"/>).</summary>
    public int PageCount => Info.PageCount;

    /// <summary>Reads the rest of the page tree, so that <see cref="PageCount"/> is final.</summary>
    public void CompletePages() => LaminaException.Check(Native.lp_document_complete_pages(Handle));

    /// <summary>
    /// An identity of the file as 64 hexadecimal digits, for caches and remembered view state: the same for the same
    /// bytes wherever the file is; an incremental save changes it. Not a checksum of the whole file.
    /// </summary>
    public unsafe string Fingerprint
    {
        get
        {
            byte* buf = stackalloc byte[65];
            LaminaException.Check(Native.lp_document_fingerprint(Handle, buf));
            return Native.Utf8(buf);
        }
    }

    /// <summary>A document information entry ("Title", "Author", "Subject", "Keywords", "Creator", "Producer",
    /// "CreationDate", "ModDate" or another key); null when absent.</summary>
    public unsafe string? Metadata(string key)
    {
        ArgumentNullException.ThrowIfNull(key);
        string v = Native.ReadString((b, n) => Native.lp_document_metadata(Handle, key, b, n));
        return v.Length == 0 ? null : v;
    }

    /// <summary>The XMP metadata packet; null when there is none.</summary>
    public unsafe string? Xmp
    {
        get
        {
            string v = Native.ReadString((b, n) => Native.lp_document_xmp(Handle, b, n));
            return v.Length == 0 ? null : v;
        }
    }

    /// <summary>The label of a page as the document numbers it ("iii", "A-2", "7").</summary>
    public unsafe string PageLabel(int index) => Native.ReadString((b, n) => Native.lp_document_page_label(Handle, index, b, n));

    /// <summary>A page's visible area and rotation, without loading the page.</summary>
    public PageBox PageBox(int index)
    {
        PageBoxNative b = default;
        b.size = (uint)Unsafe.SizeOf<PageBoxNative>();
        LaminaException.Check(Native.lp_document_page_box(Handle, index, ref b));
        return new PageBox(b.x0, b.y0, b.x1, b.y1, b.rotate);
    }

    /// <summary>The outline (bookmarks) in order; a child follows its parent.</summary>
    public IReadOnlyList<OutlineItem> Outline()
    {
        LaminaException.Check(Native.lp_document_outline(Handle, out IntPtr toc));
        try
        {
            int n = Native.lp_outline_count(toc);
            var items = new List<OutlineItem>(n);
            for (int i = 0; i < n; ++i)
            {
                OutlineItemNative it = default;
                ActionNative a = default;
                Native.lp_outline_item_init(ref it);
                Native.lp_action_init(ref a);
                Native.lp_outline_get(toc, i, ref it);
                Native.lp_outline_action(toc, i, ref a);
                items.Add(new OutlineItem(Native.Utf8(it.title) ?? "", it.depth, it.parent, a.page,
                                          a.kind == 2 ? Native.Utf8(a.uri) : null));
            }
            return items;
        }
        finally
        {
            Native.lp_outline_close(toc);
        }
    }

    /// <summary>Loads a page.</summary>
    /// <param name="index">From 0.</param>
    /// <param name="annotations">Draw the annotations' appearances.</param>
    /// <param name="text">Collect the page's text, for <see cref="PdfPage.Text"/>.</param>
    /// <param name="cancel">Stops the loading.</param>
    public PdfPage LoadPage(int index, bool annotations = true, bool text = true, CancelToken? cancel = null)
    {
        LoadOptions o = default;
        Native.lp_load_options_init(ref o);
        o.annotations = annotations ? 1 : 0;
        o.text = text ? 1 : 0;
        using var c = new CancelRef(cancel);
        o.cancel = c.Pointer;
        LaminaException.Check(Native.lp_page_load(Handle, index, ref o, out PageHandle h));
        return new PdfPage(h, index);
    }

    private sealed class HitSink
    {
        public readonly List<SearchHit> Hits = [];
        public int Max;
        public Exception? Error;
    }

    /// <summary>Finds text on pages <paramref name="first"/> to <paramref name="last"/> (-1: the last page), with a
    /// snippet of about <paramref name="context"/> characters on each side of each match.</summary>
    public unsafe IReadOnlyList<SearchHit> Search(string query, SearchOptions? options = null, int first = 0, int last = -1,
                                                  int context = 60, int maxResults = int.MaxValue, CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(query);
        SearchOptionsNative o = (options ?? new SearchOptions()).ToNative();
        var sink = new HitSink { Max = maxResults };
        GCHandle gc = GCHandle.Alloc(sink);
        try
        {
            using var c = new CancelRef(cancel);
            Status s = Native.lp_document_search_snippets(Handle, query, ref o, first, last, context, &OnHit,
                                                          (void*)GCHandle.ToIntPtr(gc), c.Pointer);
            if (sink.Error is not null) throw sink.Error;
            LaminaException.Check(s);
            return sink.Hits;
        }
        finally
        {
            gc.Free();
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe int OnHit(void* user, int page, int index, int count, byte* snippet, int offset, int length)
    {
        var sink = (HitSink)GCHandle.FromIntPtr((IntPtr)user).Target!;
        try
        {
            if (sink.Hits.Count >= sink.Max) return 1;
            int n = 0;
            while (snippet[n] != 0) ++n;
            var bytes = new ReadOnlySpan<byte>(snippet, n);
            offset = Math.Clamp(offset, 0, n);
            length = Math.Clamp(length, 0, n - offset);
            var utf8 = System.Text.Encoding.UTF8;
            string text = utf8.GetString(bytes);
            int off16 = utf8.GetCharCount(bytes[..offset]);
            int len16 = utf8.GetCharCount(bytes.Slice(offset, length));
            sink.Hits.Add(new SearchHit(page, index, count, text, off16, len16));
            return 0;
        }
        catch (Exception e)
        {
            sink.Error = e;
            return 1;
        }
    }

    private sealed class ChunkSink
    {
        public readonly List<Chunk> Chunks = [];
        public ChunkMode Mode;
        public int Max;
        public Exception? Error;
    }

    /// <summary>The document's text in pieces, for reading it in parts or indexing it.</summary>
    /// <param name="mode">By block or by section.</param>
    /// <param name="maxChars">Longest piece; 0 for no limit. Sections are cut between blocks, longer blocks between words.</param>
    /// <param name="markdown">The text as Markdown.</param>
    /// <param name="headersFooters">Include running headers and footers.</param>
    /// <param name="first">First page.</param>
    /// <param name="last">Last page; -1 for the last page of the document.</param>
    /// <param name="maxChunks">Stop after this many.</param>
    /// <param name="cancel">Stops the call.</param>
    public unsafe IReadOnlyList<Chunk> Chunks(ChunkMode mode = ChunkMode.Sections, int maxChars = 0, bool markdown = true,
                                              bool headersFooters = false, int first = 0, int last = -1,
                                              int maxChunks = int.MaxValue, CancelToken? cancel = null)
    {
        ChunkOptionsNative o = default;
        Native.lp_chunk_options_init(ref o);
        o.mode = (int)mode;
        o.max_chars = maxChars;
        o.markdown = markdown ? 1 : 0;
        o.headers_footers = headersFooters ? 1 : 0;
        var sink = new ChunkSink { Mode = mode, Max = maxChunks };
        GCHandle gc = GCHandle.Alloc(sink);
        try
        {
            using var c = new CancelRef(cancel);
            Status s = Native.lp_document_chunks(Handle, ref o, first, last, &OnChunk, (void*)GCHandle.ToIntPtr(gc), c.Pointer);
            if (sink.Error is not null) throw sink.Error;
            LaminaException.Check(s);
            return sink.Chunks;
        }
        finally
        {
            gc.Free();
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe int OnChunk(void* user, ChunkNative* ch)
    {
        var sink = (ChunkSink)GCHandle.FromIntPtr((IntPtr)user).Target!;
        try
        {
            if (sink.Chunks.Count >= sink.Max) return 1;
            BlockKind? kind = sink.Mode == ChunkMode.Blocks && ch->kind >= 0 ? (BlockKind)ch->kind : null;
            sink.Chunks.Add(new Chunk(Native.Utf8(ch->text) ?? "", Native.Utf8(ch->headings) ?? "", kind, ch->level,
                                      ch->first_page, ch->first_char, ch->last_page, ch->end_char, ch->continued != 0));
            return 0;
        }
        catch (Exception e)
        {
            sink.Error = e;
            return 1;
        }
    }

    /// <summary>
    /// Runs a tool of <see cref="Lamina.ToolsJson"/> for an AI agent. Problems with the call that the model can correct
    /// (page out of range, missing argument) come back as a result with <see cref="ToolResult.IsError"/>.
    /// </summary>
    /// <param name="name">The tool's name.</param>
    /// <param name="argumentsJson">A JSON object; null or "" for none. Unknown members are ignored.</param>
    /// <param name="cancel">Stops the call.</param>
    /// <exception cref="LaminaException">An unknown tool or arguments that are not a JSON object (<see cref="Status.Argument"/>), cancellation.</exception>
    public unsafe ToolResult CallTool(string name, string? argumentsJson = null, CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(name);
        IntPtr r;
        using (var c = new CancelRef(cancel))
            LaminaException.Check(Native.lp_tool_call(Handle, name, argumentsJson, c.Pointer, out r));
        try
        {
            string text = Native.Utf8(Native.lp_tool_result_text(r)) ?? "";
            void* img = Native.lp_tool_result_image(r, out nuint size, out IntPtr mime);
            byte[]? image = img == null ? null : new ReadOnlySpan<byte>(img, checked((int)size)).ToArray();
            return new ToolResult(text, Native.lp_tool_result_is_error(r) != 0, image, Native.Utf8(mime));
        }
        finally
        {
            Native.lp_tool_result_close(r);
        }
    }

    /// <inheritdoc/>
    public void Dispose() => Handle.Dispose();
}
