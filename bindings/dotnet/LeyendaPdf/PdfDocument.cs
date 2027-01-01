// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Buffers;
using System.Collections.Generic;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.Marshalling;
using Microsoft.Win32.SafeHandles;

namespace LeyendaPdf;

/// <summary>Reads bytes of a document: fills <paramref name="destination"/> from <paramref name="offset"/> on and returns
/// how many bytes it read; fewer only at the end of the data, 0 on an error.</summary>
public delegate int ReadAt(long offset, Span<byte> destination);

/// <summary>
/// An open PDF document. Thread-safe: pages can be loaded, drawn and read from several threads at once.
/// Pages are numbered from 0. Loaded pages keep the document's data alive until they are disposed.
/// </summary>
public sealed class PdfDocument : IDisposable
{
    internal readonly DocumentHandle Handle;

    internal PdfDocument(DocumentHandle handle) => Handle = handle;

    /// <summary>Opens a file. <paramref name="progress"/> hears of <see cref="Stage.Repair"/> while a damaged file is
    /// rebuilt.</summary>
    /// <exception cref="LeyendaException">The file cannot be read, is not a PDF, needs a password (<see cref="Status.Password"/>),
    /// or <paramref name="cancel"/> fired.</exception>
    public static PdfDocument Open(LeyendaContext context, string path, string? password = null, CancelToken? cancel = null, ProgressHandler? progress = null,
                                   StrictSpec strict = StrictSpec.None, CompatSpec compat = CompatSpec.None)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentNullException.ThrowIfNull(path);
        using var scope = new OpenScope(password, cancel, progress, strict, compat);
        OpenOptions o = scope.Options;
        return scope.Finish(Native.lp_document_open_file(context.Handle, path, ref o, out DocumentHandle h), h);
    }

    /// <summary>Opens a document held in memory; the bytes are copied. <paramref name="cancel"/> and
    /// <paramref name="progress"/> as for a file.</summary>
    /// <exception cref="LeyendaException">Not a PDF, or it needs a password (<see cref="Status.Password"/>).</exception>
    public static unsafe PdfDocument Open(LeyendaContext context, ReadOnlySpan<byte> data, string? password = null, CancelToken? cancel = null, ProgressHandler? progress = null,
                                          StrictSpec strict = StrictSpec.None, CompatSpec compat = CompatSpec.None)
    {
        ArgumentNullException.ThrowIfNull(context);
        using var scope = new OpenScope(password, cancel, progress, strict, compat);
        OpenOptions o = scope.Options;
        ObjectDisposedException.ThrowIf(context.Handle.IsClosed, context);
        void* copy = NativeMemory.Alloc((nuint)Math.Max(1, data.Length));
        data.CopyTo(new Span<byte>(copy, data.Length));
        // the library frees the copy when the document is gone, or at once when opening fails
        Status s = Native.lp_document_open_memory(context.Handle, copy, (nuint)data.Length, ref o, &Native.FreeMemory, copy,
                                                  out DocumentHandle h);
        return scope.Finish(s, h);
    }

    /// <summary>
    /// Opens a document read from a seekable stream. The whole document is read when it is opened; the stream is disposed
    /// when the document is gone, unless <paramref name="leaveOpen"/>. <paramref name="progress"/> hears of
    /// <see cref="Stage.Read"/> as the stream is read, then as for a file.
    /// </summary>
    /// <exception cref="ArgumentException">The stream cannot be read or cannot seek.</exception>
    /// <exception cref="LeyendaException">The stream cannot be read, is not a PDF, or needs a password (<see cref="Status.Password"/>).</exception>
    public static PdfDocument Open(LeyendaContext context, Stream stream, string? password = null, bool leaveOpen = false, CancelToken? cancel = null, ProgressHandler? progress = null,
                                   StrictSpec strict = StrictSpec.None, CompatSpec compat = CompatSpec.None)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentNullException.ThrowIfNull(stream);
        if (!stream.CanRead || !stream.CanSeek) throw new ArgumentException("The stream must be readable and seekable.", nameof(stream));
        long length = stream.Length;
        int ReadStream(long offset, Span<byte> dst)
        {
            lock (stream)
            {
                stream.Position = offset;
                int total = 0;
                while (total < dst.Length)
                {
                    int n = stream.Read(dst[total..]);
                    if (n <= 0) break;
                    total += n;
                }
                return total;
            }
        }
        return Open(context, new ReaderSource(ReadStream, leaveOpen ? null : stream), length, password, cancel, progress, strict, compat);
    }

    /// <summary>Opens a document of <paramref name="length"/> bytes read through <paramref name="read"/>, which is called
    /// while the document is opened, when it is read whole. <paramref name="progress"/> as for a stream.</summary>
    /// <exception cref="LeyendaException">The data cannot be read, is not a PDF, or needs a password (<see cref="Status.Password"/>).</exception>
    public static PdfDocument Open(LeyendaContext context, long length, ReadAt read, string? password = null, CancelToken? cancel = null, ProgressHandler? progress = null,
                                   StrictSpec strict = StrictSpec.None, CompatSpec compat = CompatSpec.None)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentNullException.ThrowIfNull(read);
        ArgumentOutOfRangeException.ThrowIfNegative(length);
        return Open(context, new ReaderSource(read, null), length, password, cancel, progress, strict, compat);
    }

    /// <summary>Opens an open file. The handle stays the caller's and may be closed after the call.</summary>
    /// <exception cref="LeyendaException">The file cannot be read, is not a PDF, or needs a password (<see cref="Status.Password"/>).</exception>
    public static PdfDocument Open(LeyendaContext context, SafeFileHandle file, string? password = null, CancelToken? cancel = null, ProgressHandler? progress = null,
                                   StrictSpec strict = StrictSpec.None, CompatSpec compat = CompatSpec.None)
    {
        ArgumentNullException.ThrowIfNull(context);
        ArgumentNullException.ThrowIfNull(file);
        ObjectDisposedException.ThrowIf(file.IsClosed, file);
        if (OperatingSystem.IsWindows())
        {
            // Windows handles are not descriptors: the file is read through the handle instead.
            long length = RandomAccess.GetLength(file);
            return Open(context, new ReaderSource((offset, dst) =>
            {
                int total = 0;
                while (total < dst.Length)
                {
                    int n = RandomAccess.Read(file, dst[total..], offset + total);
                    if (n <= 0) break;
                    total += n;
                }
                return total;
            }, null), length, password, cancel, progress, strict, compat);
        }
        bool added = false;
        file.DangerousAddRef(ref added);
        try
        {
            return OpenFileDescriptor(context, checked((int)file.DangerousGetHandle()), password, cancel, progress, strict, compat);
        }
        finally
        {
            if (added) file.DangerousRelease();
        }
    }

    /// <summary>Opens a file by its POSIX descriptor, which stays the caller's and may be closed after the call.</summary>
    /// <exception cref="LeyendaException">The file cannot be read, is not a PDF, needs a password (<see cref="Status.Password"/>),
    /// or the platform has no descriptors (<see cref="Status.Unsupported"/>, Windows).</exception>
    public static PdfDocument OpenFileDescriptor(LeyendaContext context, int fd, string? password = null, CancelToken? cancel = null, ProgressHandler? progress = null,
                                                 StrictSpec strict = StrictSpec.None, CompatSpec compat = CompatSpec.None)
    {
        ArgumentNullException.ThrowIfNull(context);
        using var scope = new OpenScope(password, cancel, progress, strict, compat);
        OpenOptions o = scope.Options;
        return scope.Finish(Native.lp_document_open_fd(context.Handle, fd, ref o, out DocumentHandle h), h);
    }

    private sealed class ReaderSource(ReadAt read, IDisposable? owned)
    {
        public readonly ReadAt Read = read;
        public readonly IDisposable? Owned = owned;
    }

    private static unsafe PdfDocument Open(LeyendaContext context, ReaderSource source, long length, string? password,
                                           CancelToken? cancel, ProgressHandler? progress, StrictSpec strict, CompatSpec compat)
    {
        ObjectDisposedException.ThrowIf(context.Handle.IsClosed, context);
        using var scope = new OpenScope(password, cancel, progress, strict, compat);
        OpenOptions o = scope.Options;
        ReaderNative r = default;
        Native.lp_reader_init(ref r);
        r.length = (ulong)length;
        r.read = &ReaderRead;
        r.close = &ReaderClose;
        r.user = (void*)GCHandle.ToIntPtr(GCHandle.Alloc(source));
        // the library calls close exactly once, also when opening fails: it frees the handle
        return scope.Finish(Native.lp_document_open_reader(context.Handle, ref r, ref o, out DocumentHandle h), h);
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe nuint ReaderRead(void* user, ulong offset, void* dst, nuint count)
    {
        try
        {
            var source = (ReaderSource)GCHandle.FromIntPtr((IntPtr)user).Target!;
            nuint done = 0;
            while (done < count)
            {
                int n = (int)Math.Min(count - done, (nuint)(1 << 30));
                int got = source.Read(checked((long)(offset + done)), new Span<byte>((byte*)dst + done, n));
                if (got < 0 || got > n) return 0;
                done += (nuint)got;
                if (got < n) break;
            }
            return done;
        }
        catch
        {
            return 0;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void ReaderClose(void* user)
    {
        try
        {
            GCHandle gc = GCHandle.FromIntPtr((IntPtr)user);
            var source = (ReaderSource)gc.Target!;
            gc.Free();
            source.Owned?.Dispose();
        }
        catch
        {
            // nothing may cross into native code
        }
    }

    /// <summary>Facts about the document.</summary>
    public DocumentInfo Info
    {
        get
        {
            DocumentInfoNative i = default;
            Native.lp_document_info_init(ref i);
            LeyendaException.Check(Native.lp_document_get_info(Handle, ref i));
            return new DocumentInfo(i.page_count, i.pages_complete != 0, i.encrypted != 0, i.repaired != 0, i.permissions,
                                    i.pdf_version);
        }
    }

    /// <summary>The number of pages (see <see cref="CompletePages"/>).</summary>
    public int PageCount => Info.PageCount;

    /// <summary>Reads the rest of the page tree, so that <see cref="PageCount"/> is final.</summary>
    public void CompletePages() => LeyendaException.Check(Native.lp_document_complete_pages(Handle));

    /// <summary>Whether the file the document was opened from (by path or file handle) changed since it was opened. Dispose
    /// the document and open the file again to see the new version.</summary>
    public FileState FileState => (FileState)Native.lp_document_file_state(Handle);

    /// <summary>The document's edit generation: it changes with every edit and save. Readable from any thread without
    /// waiting for the document.</summary>
    public ulong Generation => Native.lp_document_generation(Handle);

    /// <summary>A page's edit generation: it changes with every edit of the page. A page loaded before an edit keeps
    /// showing what it showed: load it again when its <see cref="PdfPage.Generation"/> differs. Pages beyond the page
    /// count known when the document was opened keep generation 0 and cannot be edited.</summary>
    public ulong PageGeneration(int index) => Native.lp_document_page_generation(Handle, index);

    /// <summary>The document has edits not saved yet.</summary>
    public bool IsDirty => Native.lp_document_is_dirty(Handle) != 0;

    /// <summary>The behaviours of the strict specification profile pages are loaded with (the value given on open). Pages
    /// loaded after it is set use the new value; pages already loaded keep theirs.</summary>
    /// <exception cref="LeyendaException">A value outside <see cref="StrictSpec.All"/> (<see cref="Status.Argument"/>).</exception>
    public StrictSpec Strict
    {
        get => (StrictSpec)Native.lp_document_strict(Handle);
        set => LeyendaException.Check(Native.lp_document_set_strict(Handle, (uint)value));
    }

    /// <summary>The compatibility switches pages are loaded with (the value given on open). Pages loaded after it is set use
    /// the new value; pages already loaded keep theirs.</summary>
    /// <exception cref="LeyendaException">A value outside <see cref="CompatSpec.All"/> (<see cref="Status.Argument"/>).</exception>
    public CompatSpec Compat
    {
        get => (CompatSpec)Native.lp_document_compat(Handle);
        set => LeyendaException.Check(Native.lp_document_set_compat(Handle, (uint)value));
    }

    /// <summary>Limits the groups blended point by point, for the renders that start after the call: the memory their
    /// textures may take, in bytes, and their work, in points evaluated (0: the default of each, 512 MB and 4e11). A page
    /// that would need more draws them with fewer points or coarser textures.</summary>
    /// <exception cref="LeyendaException">A negative or non-finite work (<see cref="Status.Argument"/>).</exception>
    public void SetPointLimits(ulong textureBytes, double work = 0) =>
        LeyendaException.Check(Native.lp_document_set_point_limits(Handle, checked((nuint)textureBytes), work));

    /// <summary>Takes back the newest edit (annotations, form field values, pages) and returns the page it changed, or null
    /// when it changed none.</summary>
    /// <exception cref="LeyendaException">There is nothing to take back (<see cref="Status.Argument"/>).</exception>
    public int? Undo()
    {
        LeyendaException.Check(Native.lp_document_undo(Handle, out int page));
        return page >= 0 ? page : null;
    }

    /// <summary>Makes again the edit <see cref="Undo"/> last took back and returns the page it changed, or null when it
    /// changed none. A new edit drops the edits that could be made again.</summary>
    /// <exception cref="LeyendaException">There is nothing to make again (<see cref="Status.Argument"/>).</exception>
    public int? Redo()
    {
        LeyendaException.Check(Native.lp_document_redo(Handle, out int page));
        return page >= 0 ? page : null;
    }

    /// <summary>The edits <see cref="Undo"/> can take back.</summary>
    public int UndoCount => Native.lp_document_undo_count(Handle);

    /// <summary>The edits <see cref="Redo"/> can make again.</summary>
    public int RedoCount => Native.lp_document_redo_count(Handle);

    /// <summary>How the file asks to be shown at first; all defaults when it says nothing. An app may use these as the
    /// document's defaults; the reader's own choice wins.</summary>
    public ViewerPreferences ViewerPreferences
    {
        get
        {
            ViewerPrefsNative p = default;
            Native.lp_viewer_prefs_init(ref p);
            LeyendaException.Check(Native.lp_document_viewer_prefs(Handle, ref p));
            return new ViewerPreferences(p.right_to_left != 0, (PageLayout)p.page_layout, (PageMode)p.page_mode,
                                         p.display_title != 0, p.fit_window != 0, p.hide_toolbar != 0, p.hide_menubar != 0,
                                         p.hide_window_ui != 0);
        }
    }

    /// <summary>
    /// An identity of the file as 64 hexadecimal digits, for caches and remembered view state: the same for the same
    /// bytes wherever the file is; an incremental save changes it. Not a checksum of the whole file.
    /// </summary>
    public unsafe string Fingerprint
    {
        get
        {
            byte* buf = stackalloc byte[65];
            LeyendaException.Check(Native.lp_document_fingerprint(Handle, buf));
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

    /// <summary>The first page whose label is <paramref name="label"/>; null when none.</summary>
    public int? PageFromLabel(string label)
    {
        ArgumentNullException.ThrowIfNull(label);
        int i = Native.lp_document_page_from_label(Handle, label);
        return i < 0 ? null : i;
    }

    /// <summary>A named destination: an action that goes to its page and view; null when the document has none of that name.</summary>
    public PdfAction? FindDestination(string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        ActionNative a = default;
        Native.lp_action_init(ref a);
        Status s = Native.lp_document_find_dest(Handle, name, ref a);
        if (s == Status.Argument) return null;
        LeyendaException.Check(s);
        return PdfAction.From(a);
    }

    /// <summary>
    /// The kinds of damage found in the file so far and worked around, with their counts, in code order. Parts of the file
    /// are read as they are needed, so the report grows as pages are loaded. Empty for a file without damage.
    /// </summary>
    public unsafe IReadOnlyList<Repair> Repairs()
    {
        while (true)
        {
            int n = Native.lp_document_repairs(Handle, null, 0);
            if (n <= 0) return [];
            var buf = new RepairNative[n];
            int again;
            fixed (RepairNative* p = buf) again = Native.lp_document_repairs(Handle, p, n);
            if (again > n) continue;  // more found meanwhile
            var list = new List<Repair>(again);
            for (int i = 0; i < again; ++i) list.Add(new Repair((RepairCode)buf[i].code, (int)Math.Min(buf[i].count, int.MaxValue)));
            return list;
        }
    }

    /// <summary>Whether page <paramref name="index"/> and all it draws with have arrived (always, for a document not
    /// opened from a <see cref="Loader"/>); when not, the missing ranges are added to <see cref="Loader.Needed"/>.</summary>
    public bool IsPageReady(int index)
    {
        Status s = Native.lp_document_page_ready(Handle, index);
        if (s == Status.Pending) return false;
        LeyendaException.Check(s);
        return true;
    }

    /// <summary>A page's visible area and rotation, without loading the page.</summary>
    public PageBox PageBox(int index)
    {
        PageBoxNative b = default;
        Native.lp_page_box_init(ref b);
        LeyendaException.Check(Native.lp_document_page_box(Handle, index, ref b));
        return new PageBox(b.x0, b.y0, b.x1, b.y1, b.rotate);
    }

    /// <summary>
    /// Crops of the same size for <paramref name="count"/> pages from <paramref name="first"/>, as
    /// <see cref="PdfPage.ScanCrop"/> finds them, for the pages of a book: the largest content plus the margins, each
    /// placed around its page's content with the tops lined up, and kept within its crop box. Pages that show nothing
    /// get their whole crop box.
    /// </summary>
    /// <exception cref="LeyendaException">An empty or out-of-range page range, or options out of range
    /// (<see cref="Status.Argument"/>).</exception>
    public unsafe PageRect[] ScanCrops(int first, int count, double resolution = 1.5, double minSize = 2, double margin = 12,
                                       CancelToken? cancel = null)
    {
        if (count <= 0 || count > int.MaxValue / 4)
            throw new LeyendaException(Status.Argument, "count out of range");
        ScanCropOptionsNative o = PdfPage.ScanCropOptions(resolution, minSize, margin);
        var r = new double[count * 4];
        using (var c = new CancelRef(cancel))
        {
            o.cancel = c.Pointer;
            fixed (double* p = r) LeyendaException.Check(Native.lp_document_scan_crops(Handle, first, count, ref o, p));
        }
        GC.KeepAlive(this);
        var crops = new PageRect[count];
        for (int i = 0; i < count; ++i) crops[i] = new PageRect(r[4 * i], r[4 * i + 1], r[4 * i + 2], r[4 * i + 3]);
        return crops;
    }

    /// <summary>The size in pixels of the thumbnail image the file stores for a page, without loading the page;
    /// null when the page stores none.</summary>
    public (int Width, int Height)? ThumbnailSize(int index)
    {
        LeyendaException.Check(Native.lp_document_thumbnail_size(Handle, index, out int w, out int h));
        return w > 0 && h > 0 ? (w, h) : null;
    }

    /// <summary>
    /// Draws the thumbnail image the file stores for a page, scaled to <paramref name="width"/> x
    /// <paramref name="height"/> pixels, opaque on white, without loading the page. Without a height the thumbnail's
    /// aspect ratio is kept. Returns null when the page stores no thumbnail.
    /// </summary>
    /// <exception cref="LeyendaException">The thumbnail cannot be read (<see cref="Status.Format"/>), or the index is out
    /// of range (<see cref="Status.Argument"/>).</exception>
    public unsafe RenderedImage? Thumbnail(int index, int width, int? height = null)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(width, 1);
        if (height is { } given) ArgumentOutOfRangeException.ThrowIfLessThan(given, 1, nameof(height));
        if (ThumbnailSize(index) is not { } size) return null;
        int h = height ?? checked((int)Math.Max(1, Math.Round((double)width * size.Height / size.Width, MidpointRounding.AwayFromZero)));
        byte[] px = new byte[checked(width * h * 4)];
        fixed (byte* p = px)
        {
            var bm = new BitmapNative { pixels = (IntPtr)p, width = width, height = h, stride = (nuint)width * 4, format = (int)PixelFormat.Rgba8 };
            LeyendaException.Check(Native.lp_document_thumbnail(Handle, index, ref bm));
        }
        return new RenderedImage(width, h, px);
    }

    /// <summary>The outline (bookmarks) in order; a child follows its parent.</summary>
    public IReadOnlyList<OutlineItem> Outline()
    {
        LeyendaException.Check(Native.lp_document_outline(Handle, out IntPtr toc));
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
                                          a.kind == (int)ActionKind.Uri ? Native.Utf8(a.uri) : null)
                {
                    Next = it.next,
                    ChildCount = it.child_count,
                    Open = it.open != 0,
                    Bold = it.bold != 0,
                    Italic = it.italic != 0,
                    Color = new RgbColor(it.r, it.g, it.b),
                    Action = PdfAction.From(a),
                });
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
    /// <param name="annotations">The annotations whose appearances are drawn.</param>
    /// <param name="text">Collect the page's text, for <see cref="PdfPage.Text"/>.</param>
    /// <param name="cancel">Stops the loading.</param>
    /// <param name="intent">What the page is loaded for: it selects the annotations drawn and the visibility of layers in
    /// renders without <see cref="RenderOptions.Layers"/>, in the page's text and in its images.</param>
    /// <param name="progress">Hears of <see cref="Stage.Contents"/> as the page's contents are interpreted.</param>
    public unsafe PdfPage LoadPage(int index, AnnotationFilter annotations = AnnotationFilter.All, bool text = true,
                                   CancelToken? cancel = null, RenderIntent intent = RenderIntent.View,
                                   ProgressHandler? progress = null)
    {
        LoadOptions o = default;
        Native.lp_load_options_init(ref o);
        o.annotations = (int)annotations;
        o.text = text ? 1 : 0;
        o.intent = (int)intent;
        using var c = new CancelRef(cancel);
        o.cancel = c.Pointer;
        using var p = new ProgressRef(progress);
        o.progress = p.Function;
        o.progress_user = p.User;
        Status s = Native.lp_page_load(Handle, index, ref o, out PageHandle h);
        if (p.Failed)
        {
            h.Dispose();
            p.Rethrow();
        }
        LeyendaException.Check(s);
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
            LeyendaException.Check(s);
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
            LeyendaException.Check(s);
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

    /// <summary>Finds text on pages <paramref name="first"/> to <paramref name="last"/> (-1: the last page), without
    /// snippets; indices are those of each page's <see cref="PdfText"/>.</summary>
    public unsafe IReadOnlyList<TextMatch> FindAll(string query, SearchOptions? options = null, int first = 0, int last = -1,
                                                   int maxResults = int.MaxValue, CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(query);
        SearchOptionsNative o = (options ?? new SearchOptions()).ToNative();
        var sink = new MatchSink { Max = maxResults };
        GCHandle gc = GCHandle.Alloc(sink);
        try
        {
            using var c = new CancelRef(cancel);
            Status s = Native.lp_document_search(Handle, query, ref o, first, last, &OnMatch, (void*)GCHandle.ToIntPtr(gc),
                                                 c.Pointer);
            if (sink.Error is not null) throw sink.Error;
            LeyendaException.Check(s);
            return sink.Matches;
        }
        finally
        {
            gc.Free();
        }
    }

    private sealed class MatchSink
    {
        public readonly List<TextMatch> Matches = [];
        public int Max;
        public Exception? Error;
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe int OnMatch(void* user, int page, int index, int count)
    {
        var sink = (MatchSink)GCHandle.FromIntPtr((IntPtr)user).Target!;
        try
        {
            if (sink.Matches.Count >= sink.Max) return 1;
            sink.Matches.Add(new TextMatch(page, index, count));
            return 0;
        }
        catch (Exception e)
        {
            sink.Error = e;
            return 1;
        }
    }

    /// <summary>
    /// The fonts the document refers to, each once, in the order first found: those named in the resources of its pages,
    /// of what these reach, of its annotations' appearances and of the form. Reads every page's resources without loading
    /// the pages: run it on a worker.
    /// </summary>
    public IReadOnlyList<DocumentFont> Fonts(CancelToken? cancel = null)
    {
        IntPtr list;
        using (var c = new CancelRef(cancel))
            LeyendaException.Check(Native.lp_document_fonts(Handle, c.Pointer, out list));
        try
        {
            int n = Native.lp_fonts_count(list);
            var fonts = new List<DocumentFont>(n);
            for (int i = 0; i < n; ++i)
            {
                FontNative f = default;
                Native.lp_font_init(ref f);
                LeyendaException.Check(Native.lp_fonts_get(list, i, ref f));
                fonts.Add(new DocumentFont(Native.Utf8(f.name) ?? "", f.subset != 0, (FontType)f.type, f.composite != 0,
                                           f.embedded != 0, Native.Utf8(f.substitute) ?? "", f.substitute_available != 0,
                                           Native.Utf8(f.encoding) ?? "", f.page, f.substitute_installed != 0));
            }
            return fonts;
        }
        finally
        {
            Native.lp_fonts_close(list);
        }
    }

    /// <summary>A report on the document's form (XFA) and scripts, which are not run.</summary>
    public FormInfo FormInfo
    {
        get
        {
            FormInfoNative i = default;
            Native.lp_form_info_init(ref i);
            LeyendaException.Check(Native.lp_document_form_info(Handle, ref i));
            return new FormInfo((XfaForm)i.xfa, i.needs_rendering != 0, i.has_calculations != 0, i.has_scripts != 0,
                                i.field_count, i.has_document_scripts != 0);
        }
    }

    /// <summary>The interactive form fields, in tree order; empty when the document has no form.</summary>
    public IReadOnlyList<FormField> FormFields()
    {
        LeyendaException.Check(Native.lp_document_form(Handle, out IntPtr form));
        try
        {
            int n = Native.lp_form_count(form);
            var fields = new List<FormField>(n);
            for (int i = 0; i < n; ++i)
            {
                FieldNative f = default;
                Native.lp_field_init(ref f);
                LeyendaException.Check(Native.lp_form_get(form, i, ref f));
                var values = new List<string>(Math.Max(0, f.value_count));
                for (int k = 0; k < f.value_count; ++k) values.Add(Native.Utf8(Native.lp_form_value(form, i, k)) ?? "");
                var options = new List<FieldOption>(Math.Max(0, f.option_count));
                for (int k = 0; k < f.option_count; ++k)
                {
                    LeyendaException.Check(Native.lp_form_option(form, i, k, out IntPtr ev, out IntPtr disp));
                    options.Add(new FieldOption(Native.Utf8(ev) ?? "", Native.Utf8(disp) ?? ""));
                }
                var widgets = new List<FieldWidget>(Math.Max(0, f.widget_count));
                for (int k = 0; k < f.widget_count; ++k)
                {
                    FieldWidgetNative w = default;
                    Native.lp_field_widget_init(ref w);
                    LeyendaException.Check(Native.lp_form_widget(form, i, k, ref w));
                    widgets.Add(new FieldWidget(w.page, w.x0, w.y0, w.x1, w.y1, Native.Utf8(w.on_state) ?? "", w.on != 0));
                }
                fields.Add(new FormField(Native.Utf8(f.name) ?? "", Native.Utf8(f.label) ?? "", (FieldType)f.type,
                                         (FieldFlags)f.flags, Native.Utf8(f.value) ?? "", values,
                                         Native.Utf8(f.default_value) ?? "", options, widgets, f.max_length,
                                         f.is_signed != 0, f.has_calculation != 0, f.has_scripts != 0));
            }
            return fields;
        }
        finally
        {
            Native.lp_form_close(form);
        }
    }

    /// <summary>Sets a form field's value by its fully qualified name and draws its widgets again; scripts are not run.</summary>
    /// <param name="name">The field's fully qualified name (<see cref="FormField.Name"/>).</param>
    /// <param name="value">The text; a check box or radio button's state name or "Off"; a combo box or list's option
    /// export value or display text. Null or "" clears it.</param>
    /// <exception cref="LeyendaException">No such field or a value it does not take (<see cref="Status.Argument"/>), a
    /// push button or signature (<see cref="Status.Unsupported"/>), or no edits (<see cref="Status.ReadOnly"/>).</exception>
    public void SetField(string name, string? value)
    {
        ArgumentNullException.ThrowIfNull(name);
        LeyendaException.Check(Native.lp_document_set_field(Handle, name, value));
    }

    /// <summary>Sets the selections of a list that allows several, by its fully qualified name; scripts are not run.</summary>
    /// <param name="name">The field's fully qualified name (<see cref="FormField.Name"/>).</param>
    /// <param name="values">The options' export values or display texts; empty clears the field.</param>
    /// <exception cref="LeyendaException">No such field or a value it does not take (<see cref="Status.Argument"/>), or
    /// no edits (<see cref="Status.ReadOnly"/>).</exception>
    public unsafe void SetFieldValues(string name, IReadOnlyList<string> values)
    {
        ArgumentNullException.ThrowIfNull(name);
        ArgumentNullException.ThrowIfNull(values);
        var ptrs = new IntPtr[values.Count];
        try
        {
            for (int i = 0; i < ptrs.Length; ++i)
            {
                string v = values[i] ?? throw new ArgumentException("Values must not be null.", nameof(values));
                ptrs[i] = Marshal.StringToCoTaskMemUTF8(v);
            }
            fixed (IntPtr* p = ptrs)
                LeyendaException.Check(Native.lp_document_set_field_values(Handle, name, ptrs.Length > 0 ? (byte**)p : null,
                                                                          ptrs.Length));
        }
        finally
        {
            foreach (IntPtr q in ptrs) Marshal.FreeCoTaskMem(q);
        }
    }

    /// <summary>The document's digital signatures: their data, and whether each one's digest and value still hold (not
    /// whether its certificate is trusted, in force or revoked).</summary>
    public SignatureReport Signatures()
    {
        LeyendaException.Check(Native.lp_document_signatures(Handle, out IntPtr sigs));
        try
        {
            int n = Native.lp_signatures_count(sigs);
            var signatures = new List<Signature>(n);
            for (int i = 0; i < n; ++i)
            {
                SignatureNative s = default;
                Native.lp_signature_init(ref s);
                LeyendaException.Check(Native.lp_signatures_get(sigs, i, ref s));
                var widgets = new List<SignatureWidget>(Math.Max(0, s.widget_count));
                for (int k = 0; k < s.widget_count; ++k)
                {
                    SignatureWidgetNative w = default;
                    Native.lp_signature_widget_init(ref w);
                    LeyendaException.Check(Native.lp_signatures_widget(sigs, i, k, ref w));
                    widgets.Add(new SignatureWidget(w.page < 0 ? null : w.page, w.x0, w.y0, w.x1, w.y1, w.visible != 0));
                }
                signatures.Add(new Signature((SignatureKind)s.kind, (SignatureSource)s.source, Native.Utf8(s.field_name) ?? "",
                                             s.is_signed != 0, Native.Utf8(s.signer) ?? "", Native.Utf8(s.time) ?? "",
                                             Native.Utf8(s.reason) ?? "", Native.Utf8(s.location) ?? "",
                                             Native.Utf8(s.contact) ?? "", Native.Utf8(s.filter) ?? "",
                                             Native.Utf8(s.sub_filter) ?? "", s.mdp_level,
                                             s.revision < 0 ? null : s.revision, s.byte_range_ok != 0,
                                             s.covers_revision != 0, (SignatureChanges)s.changes,
                                             (SignatureVerdict)s.verdict, widgets)
                {
                    Certificates = CertificatesOf(sigs, i),
                    Timestamped = s.timestamped != 0,
                    Digest = (CheckResult)s.digest,
                    Value = (CheckResult)s.value,
                    SigningCertificate = (CheckResult)s.signing_certificate,
                });
            }
            return new SignatureReport(Native.lp_signatures_revision_count(sigs), signatures);
        }
        finally
        {
            Native.lp_signatures_close(sigs);
        }
    }

    private static unsafe List<byte[]> CertificatesOf(IntPtr sigs, int i)
    {
        var list = new List<byte[]>();
        for (int k = 0; ; ++k)
        {
            long n = Native.lp_signatures_certificate(sigs, i, k, null, 0);
            if (n < 0) break;
            var b = new byte[n];
            fixed (byte* p = b) Native.lp_signatures_certificate(sigs, i, k, p, (nuint)b.Length);
            list.Add(b);
        }
        return list;
    }

    /// <summary>The document's revisions, oldest first: the original and one per incremental update. Empty when the
    /// cross-reference was rebuilt or the chain of updates cannot be followed.</summary>
    public IReadOnlyList<Revision> Revisions()
    {
        LeyendaException.Check(Native.lp_document_revisions(Handle, out IntPtr revs));
        try
        {
            int n = Native.lp_revisions_count(revs);
            var revisions = new List<Revision>(n);
            for (int i = 0; i < n; ++i)
            {
                RevisionNative r = default;
                Native.lp_revision_init(ref r);
                LeyendaException.Check(Native.lp_revisions_get(revs, i, ref r));
                revisions.Add(new Revision(r.length, r.objects, r.freed));
            }
            return revisions;
        }
        finally
        {
            Native.lp_revisions_close(revs);
        }
    }

    /// <summary>Opens the document as it was at a revision of <see cref="Revisions"/>. The result is a document of its
    /// own: this one may be disposed first.</summary>
    /// <param name="index">The revision, from 0.</param>
    /// <param name="password">As for <see cref="Open(LeyendaContext, string, string?, CancelToken?, ProgressHandler?, StrictSpec, CompatSpec)"/>.</param>
    /// <exception cref="LeyendaException">An index out of range (<see cref="Status.Argument"/>), a wrong password.</exception>
    public PdfDocument OpenRevision(int index, string? password = null)
    {
        LeyendaException.Check(Native.lp_document_open_revision(Handle, index, password, out DocumentHandle h));
        return new PdfDocument(h);
    }

    /// <summary>The document's layers, with a visibility state of their own, initially that of
    /// <see cref="RenderIntent.View"/>. Pass them in <see cref="RenderOptions.Layers"/>.</summary>
    public PdfLayers Layers()
    {
        LeyendaException.Check(Native.lp_document_layers(Handle, out LayersHandle h));
        return new PdfLayers(h);
    }

    /// <summary>The files attached to the document. They outlive the document.</summary>
    public PdfAttachments Attachments()
    {
        LeyendaException.Check(Native.lp_document_attachments(Handle, out AttachmentsHandle h));
        return new PdfAttachments(h);
    }

    /// <summary>The logical structure (tagged PDF); no elements when the document is not tagged.</summary>
    public DocumentStructure Structure()
    {
        LeyendaException.Check(Native.lp_document_structure(Handle, out IntPtr st));
        try
        {
            int n = Native.lp_structure_count(st);
            var elements = new List<StructElement>(n);
            for (int i = 0; i < n; ++i)
            {
                StructElementNative e = default;
                Native.lp_struct_element_init(ref e);
                LeyendaException.Check(Native.lp_structure_get(st, i, ref e));
                var items = new List<StructItem>(Math.Max(0, e.item_count));
                for (int k = 0; k < e.item_count; ++k)
                {
                    StructItemNative it = default;
                    Native.lp_struct_item_init(ref it);
                    LeyendaException.Check(Native.lp_structure_get_item(st, i, k, ref it));
                    items.Add(new StructItem((StructItemKind)it.kind, it.element, it.page, it.mcid, it.in_form != 0, it.@object));
                }
                elements.Add(new StructElement(Native.Utf8(e.type) ?? "", Native.Utf8(e.role) ?? "", Native.Utf8(e.title) ?? "",
                                               Native.Utf8(e.alt) ?? "", Native.Utf8(e.actual_text) ?? "",
                                               Native.Utf8(e.expansion) ?? "", Native.Utf8(e.id) ?? "", Native.Utf8(e.lang) ?? "",
                                               e.parent, e.depth, e.page, e.has_bbox != 0, e.x0, e.y0, e.x1, e.y1, items));
            }
            return new DocumentStructure(Native.lp_structure_marked(st) != 0, elements);
        }
        finally
        {
            Native.lp_structure_close(st);
        }
    }

    /// <summary>
    /// Adds an ink annotation to a page and returns its id (its /NM, <see cref="Annotation.Name"/>). Edits are kept in
    /// memory until <see cref="Save(string)"/>; pages show them once loaded again.
    /// </summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="strokes">Its lines; at least one.</param>
    /// <param name="style">Its look; null for the defaults of <see cref="InkStyle"/>.</param>
    /// <exception cref="ArgumentException">No strokes, a stroke without points, an odd number of coordinates, or
    /// widths whose count is not the stroke's point count.</exception>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), a page out of
    /// range, a point that is not finite or a bad style (<see cref="Status.Argument"/>).</exception>
    public unsafe string AddInk(int page, IReadOnlyList<InkStroke> strokes, InkStyle? style = null)
    {
        CheckStrokes(strokes);
        InkStyleNative st = (style ?? new InkStyle()).ToNative();
        byte[] id = new byte[Native.AnnotIdMax];
        WithStrokes(strokes, (p, n) =>
        {
            fixed (byte* q = id) return Native.lp_document_add_ink(Handle, page, p, n, ref st, q, Native.AnnotIdMax);
        });
        fixed (byte* q = id) return Native.Utf8(q);
    }

    internal unsafe delegate Status StrokesCall(InkStrokeNative* strokes, int count);

    // The strokes as native structs, their arrays pinned for the duration of the call.
    internal static unsafe void WithStrokes(IReadOnlyList<InkStroke> strokes, StrokesCall call)
    {
        var natives = new InkStrokeNative[strokes.Count];
        var pins = new MemoryHandle[strokes.Count * 2];
        try
        {
            for (int i = 0; i < strokes.Count; ++i)
            {
                InkStroke k = strokes[i];
                pins[2 * i] = k.Points.Pin();
                natives[i].points = (float*)pins[2 * i].Pointer;
                if (k.Widths is { } w)
                {
                    pins[2 * i + 1] = w.Pin();
                    natives[i].widths = (float*)pins[2 * i + 1].Pointer;
                }
                natives[i].count = k.Count;
            }
            fixed (InkStrokeNative* p = natives) LeyendaException.Check(call(p, natives.Length));
        }
        finally
        {
            foreach (MemoryHandle h in pins) h.Dispose();
        }
    }

    // Checks strokes for AddInk and InkShape.Fit.
    internal static void CheckStrokes(IReadOnlyList<InkStroke> strokes)
    {
        ArgumentNullException.ThrowIfNull(strokes);
        if (strokes.Count == 0) throw new ArgumentException("At least one stroke is needed.", nameof(strokes));
        for (int i = 0; i < strokes.Count; ++i)
        {
            InkStroke k = strokes[i] ?? throw new ArgumentNullException(nameof(strokes), "A stroke is null.");
            if (k.Points.Length < 2 || k.Points.Length % 2 != 0)
                throw new ArgumentException($"Stroke {i}: points must be x, y pairs, at least one.", nameof(strokes));
            if (k.Widths is { } w && w.Length != k.Count)
                throw new ArgumentException($"Stroke {i}: {w.Length} widths for {k.Count} points.", nameof(strokes));
        }
    }

    /// <summary>Draws an ink annotation again with another style; pen pressure is kept, relative to the new width.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="style">The new look.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no ink annotation
    /// with that id on the page or a bad style (<see cref="Status.Argument"/>).</exception>
    public void SetInkStyle(int page, string id, InkStyle style)
    {
        ArgumentNullException.ThrowIfNull(id);
        ArgumentNullException.ThrowIfNull(style);
        InkStyleNative st = style.ToNative();
        LeyendaException.Check(Native.lp_document_set_ink_style(Handle, page, id, ref st));
    }

    /// <summary>
    /// Moves, resizes or turns annotations of a page by <paramref name="matrix"/> (page units to page units, as a, b, c,
    /// d, e, f), one undo step for all of them. Ink is drawn again from its moved points, its width scaled with the
    /// area; other kinds keep their appearance, carried along, and their geometry is moved with it.
    /// </summary>
    /// <param name="page">The annotations' page, from 0.</param>
    /// <param name="ids">Their ids (<see cref="Annotation.Name"/>).</param>
    /// <param name="matrix">Six values.</param>
    public unsafe void TransformAnnotations(int page, IReadOnlyList<string> ids, ReadOnlySpan<double> matrix)
    {
        if (matrix.Length != 6) throw new ArgumentException("The matrix needs 6 values.", nameof(matrix));
        using var list = new Utf8List(ids);
        fixed (double* m = matrix)
            LeyendaException.Check(Native.lp_document_transform_annots(Handle, page, list.Pointer, list.Count, m));
    }

    /// <summary>
    /// Recolours, changes the width (page units) or the opacity (0-1) of ink annotations of a page, one undo step for
    /// all of them; what is null stays as it is.
    /// </summary>
    /// <param name="page">The annotations' page, from 0.</param>
    /// <param name="ids">Their ids (<see cref="Annotation.Name"/>).</param>
    /// <param name="color">The new colour.</param>
    /// <param name="width">The new width.</param>
    /// <param name="opacity">The new opacity.</param>
    /// <exception cref="LeyendaException">Nothing given (<see cref="Status.Argument"/>); one is not ink, and nothing
    /// changes (<see cref="Status.Unsupported"/>).</exception>
    public unsafe void RestyleAnnotations(int page, IReadOnlyList<string> ids, RgbColor? color = null, float? width = null,
                                          float? opacity = null)
    {
        RestyleNative r = default;
        Native.lp_restyle_init(ref r);
        if (color is { } c)
        {
            r.what |= 1;
            r.color[0] = c.R; r.color[1] = c.G; r.color[2] = c.B;
        }
        if (width is { } w)
        {
            r.what |= 2;
            r.width = w;
        }
        if (opacity is { } o)
        {
            r.what |= 4;
            r.opacity = o;
        }
        if (r.what == 0) throw new LeyendaException(Status.Argument, "nothing to restyle");
        using var list = new Utf8List(ids);
        LeyendaException.Check(Native.lp_document_restyle_annots(Handle, page, list.Pointer, list.Count, ref r));
    }

    /// <summary>
    /// Erases ink on a page along <paramref name="path"/> (x, y pairs in page units; one point for a tap) as
    /// <paramref name="mode"/> says, within <paramref name="radius"/> page units; an ink annotation left without strokes
    /// is removed. One undo step for the whole track.
    /// </summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="path">The eraser's track.</param>
    /// <param name="mode">By stroke or by area.</param>
    /// <param name="radius">Page units; greater than 0.</param>
    /// <param name="highlightersOnly">Only highlighter ink.</param>
    /// <param name="annotations">By stroke: also other annotations the track crosses (not form fields or links).</param>
    /// <returns>How many annotations changed or went; 0 makes no undo step.</returns>
    public unsafe int Erase(int page, ReadOnlySpan<float> path, EraseMode mode = EraseMode.Stroke, double radius = 4,
                            bool highlightersOnly = false, bool annotations = false)
    {
        if (path.Length % 2 != 0) throw new ArgumentException("The path needs x, y pairs.", nameof(path));
        EraserNative e = default;
        Native.lp_eraser_init(ref e);
        e.mode = (int)mode;
        e.radius = radius;
        e.flags = (highlightersOnly ? 1u : 0) | (annotations ? 2u : 0);
        int changed;
        fixed (float* p = path) LeyendaException.Check(Native.lp_document_erase(Handle, page, p, path.Length / 2, ref e, out changed));
        return changed;
    }

    /// <summary>Removes an annotation, with its popup, from a page.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no annotation with
    /// that id on the page (<see cref="Status.Argument"/>).</exception>
    public void DeleteAnnotation(int page, string id)
    {
        ArgumentNullException.ThrowIfNull(id);
        LeyendaException.Check(Native.lp_document_delete_annot(Handle, page, id));
    }

    /// <summary>
    /// Adds a markup annotation other than ink to a page, with its appearance, and returns its id (its /NM,
    /// <see cref="Annotation.Name"/>). Edits are kept in memory until <see cref="Save(string)"/>.
    /// </summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="markup">The annotation.</param>
    /// <exception cref="ArgumentException">An odd number of point coordinates.</exception>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), a page out of
    /// range, an unknown kind, or a shape the kind does not take, such as text markup without quads
    /// (<see cref="Status.Argument"/>).</exception>
    public unsafe string AddMarkup(int page, Markup markup)
    {
        ArgumentNullException.ThrowIfNull(markup);
        byte[] id = new byte[Native.AnnotIdMax];
        WithMarkup(markup, m =>
        {
            fixed (byte* p = id) return Native.lp_document_add_markup(Handle, page, ref *m, p, Native.AnnotIdMax);
        });
        fixed (byte* p = id) return Native.Utf8(p);
    }

    /// <summary>Replaces an ink annotation with the markup of a snap (the ink's colour and opacity), in its place among
    /// the page's annotations; the ink is kept inside it for <see cref="UnsnapInk"/>. One undo step. Returns the markup's
    /// id.</summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="inkId">The ink annotation's id (<see cref="Annotation.Name"/>).</param>
    /// <param name="snap">The snap (<see cref="PdfText.SnapInk"/>).</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no ink annotation
    /// with that id on the page or a bad snap (<see cref="Status.Argument"/>).</exception>
    public unsafe string SnapInk(int page, string inkId, InkSnap snap)
    {
        ArgumentNullException.ThrowIfNull(inkId);
        ArgumentNullException.ThrowIfNull(snap);
        InkSnapNative s = snap.ToNative();
        byte* id = stackalloc byte[Native.AnnotIdMax];
        id[0] = 0;
        LeyendaException.Check(Native.lp_document_snap_ink(Handle, page, inkId, ref s, id, Native.AnnotIdMax));
        return Native.Utf8(id) ?? "";
    }

    /// <summary>Turns a markup made by <see cref="SnapInk"/> back into the ink it came from; returns the ink's id. One undo
    /// step.</summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="id">The markup's id.</param>
    /// <exception cref="LeyendaException">The markup did not come from ink (<see cref="Status.Argument"/>).</exception>
    public unsafe string UnsnapInk(int page, string id)
    {
        ArgumentNullException.ThrowIfNull(id);
        byte* ink = stackalloc byte[Native.AnnotIdMax];
        ink[0] = 0;
        LeyendaException.Check(Native.lp_document_unsnap_ink(Handle, page, id, ink, Native.AnnotIdMax));
        return Native.Utf8(ink) ?? "";
    }

    /// <summary>Stores the words a recogniser read in an ink annotation, replacing earlier ones, as its comment and
    /// searchable words (<see cref="PdfAnnotations.Find"/>); an empty list takes them away. A comment that did not come
    /// from here is kept. One undo step.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="words">The words, in reading order.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no ink annotation
    /// with that id on the page or a corner that is not finite (<see cref="Status.Argument"/>).</exception>
    public unsafe void SetInkText(int page, string id, IReadOnlyList<InkWord> words)
    {
        ArgumentNullException.ThrowIfNull(id);
        ArgumentNullException.ThrowIfNull(words);
        var texts = new string[words.Count];
        for (int i = 0; i < texts.Length; ++i)
            texts[i] = (words[i] ?? throw new ArgumentNullException(nameof(words), "A word is null.")).Text;
        using var list = new Utf8List(texts);
        var natives = new InkWordNative[words.Count];
        for (int i = 0; i < natives.Length; ++i)
        {
            Native.lp_ink_word_init(ref natives[i]);
            natives[i].text = list.Pointer[i];
            Quad q = words[i].Quad;
            natives[i].quad = new QuadNative { x0 = q.X0, y0 = q.Y0, x1 = q.X1, y1 = q.Y1, x2 = q.X2, y2 = q.Y2, x3 = q.X3, y3 = q.Y3 };
        }
        fixed (InkWordNative* p = natives)
            LeyendaException.Check(Native.lp_document_set_ink_text(Handle, page, id, p, natives.Length));
    }

    /// <summary>Adds a fitted shape to a page as the markup that stores it: a line with its arrow heads, a square or
    /// circle when level, otherwise a polygon or polyline; returns its id.</summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="shape">The shape (<see cref="InkShape.Fit"/>).</param>
    /// <param name="color">Its colour; null for the line markup's default.</param>
    /// <param name="width">Its line width, page units; null for the default.</param>
    /// <param name="opacity">0..1; null for opaque.</param>
    /// <exception cref="ArgumentException">More than 32 points or an odd number of coordinates.</exception>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), a page out of
    /// range or a shape the kind does not take (<see cref="Status.Argument"/>).</exception>
    public unsafe string AddShape(int page, InkShape shape, RgbColor? color = null, float? width = null, float? opacity = null)
    {
        ArgumentNullException.ThrowIfNull(shape);
        ReadOnlySpan<float> pts = shape.Points.Span;
        if (pts.Length % 2 != 0 || pts.Length > 64)
            throw new ArgumentException("Points must be x, y pairs, at most 32.", nameof(shape));
        ShapeNative s = default;
        Native.lp_shape_init(ref s);
        s.kind = (int)shape.Kind;
        for (int i = 0; i < pts.Length; ++i) s.points[i] = pts[i];
        s.point_count = pts.Length / 2;
        s.x0 = shape.Box.X0;
        s.y0 = shape.Box.Y0;
        s.x1 = shape.Box.X1;
        s.y1 = shape.Box.Y1;
        s.level = shape.Level ? 1 : 0;
        s.arrow_start = shape.ArrowStart ? 1 : 0;
        s.arrow_end = shape.ArrowEnd ? 1 : 0;
        s.error = shape.Error;
        MarkupNative m = default;
        Native.lp_markup_init(ref m, (int)MarkupKind.Line);
        if (color is { } c)
        {
            m.r = c.R;
            m.g = c.G;
            m.b = c.B;
        }
        if (width is { } w) m.width = w;
        if (opacity is { } o) m.opacity = o;
        byte* id = stackalloc byte[Native.AnnotIdMax];
        id[0] = 0;
        LeyendaException.Check(Native.lp_shape_markup(&s, ref m));
        LeyendaException.Check(Native.lp_document_add_markup(Handle, page, ref m, id, Native.AnnotIdMax));
        return Native.Utf8(id);
    }

    /// <summary>Adds a stamp showing an image stretched over a rectangle of a page and returns its id.</summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="x0">The rectangle, page units.</param>
    /// <param name="y0">The rectangle, page units.</param>
    /// <param name="x1">The rectangle, page units.</param>
    /// <param name="y1">The rectangle, page units.</param>
    /// <param name="image">The picture.</param>
    /// <param name="opacity">From 0 to 1.</param>
    /// <param name="name">Its /Name, letters and digits; null for "Image".</param>
    /// <param name="contents">The comment, or null.</param>
    /// <param name="author">Or null.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), an empty
    /// rectangle, too few pixels or not a JPEG (<see cref="Status.Argument"/>).</exception>
    public unsafe string AddImageStamp(int page, double x0, double y0, double x1, double y1, StampImage image,
        float opacity = 1, string? name = null, string? contents = null, string? author = null)
    {
        ArgumentNullException.ThrowIfNull(image);
        static byte[]? Z(string? s) => s is null ? null : System.Text.Encoding.UTF8.GetBytes(s + "\0");
        byte[]? n = Z(name), c = Z(contents), a = Z(author);
        ImageStampNative st = default;
        Native.lp_image_stamp_init(ref st);
        st.x0 = x0;
        st.y0 = y0;
        st.x1 = x1;
        st.y1 = y1;
        st.opacity = opacity;
        ReadOnlyMemory<byte> data;
        if (image is StampImage.Rgba rgba)
        {
            if (rgba.Width < 1 || rgba.Height < 1 || rgba.Stride < 0 ||
                (long)rgba.Stride * (rgba.Height - 1) + (long)rgba.Width * 4 > rgba.Pixels.Length)
                throw new LeyendaException(Status.Argument, "the pixels are fewer than width, height and stride say");
            data = rgba.Pixels;
            st.width = rgba.Width;
            st.height = rgba.Height;
            st.stride = (nuint)rgba.Stride;
        }
        else
        {
            data = ((StampImage.Jpeg)image).Bytes;
            st.jpeg_size = (nuint)data.Length;
        }
        byte[] id = new byte[Native.AnnotIdMax];
        using MemoryHandle pin = data.Pin();
        fixed (byte* pn = n, pc = c, pa = a, pid = id)
        {
            if (image is StampImage.Rgba) st.rgba = (byte*)pin.Pointer;
            else st.jpeg = pin.Pointer;
            st.name = pn;
            st.contents = pc;
            st.author = pa;
            LeyendaException.Check(Native.lp_document_add_image_stamp(Handle, page, ref st, pid, Native.AnnotIdMax));
            return Native.Utf8(pid);
        }
    }

    /// <summary>Moves and resizes a stamp (text or image): its appearance is stretched to the new rectangle.</summary>
    /// <param name="page">The stamp's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="x0">The rectangle, page units.</param>
    /// <param name="y0">The rectangle, page units.</param>
    /// <param name="x1">The rectangle, page units.</param>
    /// <param name="y1">The rectangle, page units.</param>
    /// <exception cref="LeyendaException">No annotation with that id, an empty rectangle (<see cref="Status.Argument"/>);
    /// not a stamp (<see cref="Status.Unsupported"/>; use <see cref="SetMarkup"/>).</exception>
    public void SetAnnotationRect(int page, string id, double x0, double y0, double x1, double y1)
    {
        ArgumentNullException.ThrowIfNull(id);
        LeyendaException.Check(Native.lp_document_set_annot_rect(Handle, page, id, x0, y0, x1, y1));
    }

    /// <summary>Replaces a markup annotation's shape, style and texts; its kind, id, replies, popup and creation date
    /// stay.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="markup">Its new shape, style and texts, of the annotation's kind.</param>
    /// <exception cref="ArgumentException">An odd number of point coordinates.</exception>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no markup
    /// annotation of that kind with that id on the page, or a bad shape (<see cref="Status.Argument"/>).</exception>
    public unsafe void SetMarkup(int page, string id, Markup markup)
    {
        ArgumentNullException.ThrowIfNull(id);
        ArgumentNullException.ThrowIfNull(markup);
        WithMarkup(markup, m => Native.lp_document_set_markup(Handle, page, id, ref *m));
    }

    /// <summary>Sets the comment of any annotation of a page.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="contents">The comment; null or "" removes it.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no annotation with
    /// that id on the page (<see cref="Status.Argument"/>).</exception>
    public void SetAnnotationContents(int page, string id, string? contents)
    {
        ArgumentNullException.ThrowIfNull(id);
        LeyendaException.Check(Native.lp_document_set_annot_contents(Handle, page, id, contents));
    }

    /// <summary>Hides or shows any annotation of a page: tape is lifted and laid again this way. A hidden annotation is
    /// not drawn but is still listed. One undo step.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="hidden">Hidden, or shown.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no annotation with
    /// that id on the page (<see cref="Status.Argument"/>).</exception>
    public void SetAnnotationHidden(int page, string id, bool hidden)
    {
        ArgumentNullException.ThrowIfNull(id);
        LeyendaException.Check(Native.lp_document_set_annot_hidden(Handle, page, id, hidden ? 1 : 0));
    }

    static uint XfdfWhat(bool annotations, bool fields) => (annotations ? 1u : 0u) | (fields ? 2u : 0u);

    /// <summary>The document's comments and markup and, with <paramref name="fields"/>, its form values, as XFDF
    /// (UTF-8). Appearances are not written: an image stamp comes back as a stamp of its name.</summary>
    /// <param name="annotations">Comments and markup.</param>
    /// <param name="fields">Form values.</param>
    /// <param name="fileName">Written as the PDF the data belongs to; may be null.</param>
    public unsafe byte[] ExportXfdf(bool annotations = true, bool fields = true, string? fileName = null)
    {
        LeyendaException.Check(Native.lp_document_export_xfdf(Handle, XfdfWhat(annotations, fields), fileName, out IntPtr x));
        try
        {
            byte* p = Native.lp_xfdf_data(x, out nuint n);
            return new ReadOnlySpan<byte>(p, checked((int)n)).ToArray();
        }
        finally
        {
            Native.lp_xfdf_close(x);
        }
    }

    /// <summary>Reads XFDF: its annotations are added to their pages (replacing those of the same name on the page) and
    /// drawn, and the form fields it names are set. One undo step. What cannot be imported is counted in the report.</summary>
    /// <exception cref="LeyendaException">Not well-formed XFDF (<see cref="Status.Format"/>), a document whose permissions
    /// allow neither (<see cref="Status.ReadOnly"/>).</exception>
    public unsafe XfdfImportReport ImportXfdf(ReadOnlySpan<byte> data, bool annotations = true, bool fields = true)
    {
        XfdfReportNative r = default;
        Native.lp_xfdf_report_init(ref r);
        fixed (byte* p = data)
            LeyendaException.Check(Native.lp_document_import_xfdf(Handle, p, (nuint)data.Length, XfdfWhat(annotations, fields),
                ref r));
        return new XfdfImportReport(r.annots_added, r.annots_replaced, r.annots_skipped, r.fields_set, r.fields_skipped,
            r.same_document < 0 ? null : r.same_document == 1);
    }

    unsafe Status OutlineEdit(OutlineItemEdit item, OutlineEditFn call)
    {
        byte[]? t = item.Title is null ? null : System.Text.Encoding.UTF8.GetBytes(item.Title + "\0");
        OutlineEditNative e = default;
        Native.lp_outline_edit_init(ref e);
        e.page = item.Page ?? -1;
        if (item.Top is double top)
        {
            e.top = top;
            e.has_top = 1;
        }
        e.open = item.Open ? 1 : 0;
        e.bold = item.Bold ? 1 : 0;
        e.italic = item.Italic ? 1 : 0;
        if (item.Color is RgbColor rgb)
        {
            e.r = rgb.R;
            e.g = rgb.G;
            e.b = rgb.B;
        }
        fixed (byte* pt = t)
        {
            e.title = pt;
            return call(ref e);
        }
    }

    delegate Status OutlineEditFn(ref OutlineEditNative edit);

    /// <summary>Adds an outline item under the item <paramref name="parent"/> (-1: the top level) before its child
    /// <paramref name="before"/> (-1: last). Items are addressed by their index in <see cref="Outline"/> as it is before
    /// each edit. One undo step.</summary>
    /// <returns>The new item's index in <see cref="Outline"/>.</returns>
    /// <exception cref="LeyendaException">No title or an index out of range (<see cref="Status.Argument"/>), the document
    /// takes no edits (<see cref="Status.ReadOnly"/>).</exception>
    public int AddOutlineItem(OutlineItemEdit item, int parent = -1, int before = -1)
    {
        ArgumentNullException.ThrowIfNull(item);
        int index = -1;
        LeyendaException.Check(OutlineEdit(item,
            (ref OutlineEditNative e) => Native.lp_document_add_outline_item(Handle, parent, before, ref e, out index)));
        return index;
    }

    /// <summary>Sets the title (when not null), style, open state and, when <see cref="OutlineItemEdit.Page"/> is set,
    /// where the item goes. One undo step.</summary>
    public void SetOutlineItem(int index, OutlineItemEdit item)
    {
        ArgumentNullException.ThrowIfNull(item);
        LeyendaException.Check(OutlineEdit(item,
            (ref OutlineEditNative e) => Native.lp_document_set_outline_item(Handle, index, ref e)));
    }

    /// <summary>Moves an outline item, with its children, under <paramref name="parent"/> (-1: the top level) before its
    /// child <paramref name="before"/> (-1: last). One undo step.</summary>
    /// <exception cref="LeyendaException"><paramref name="parent"/> is the item or one of its descendants
    /// (<see cref="Status.Argument"/>).</exception>
    public void MoveOutlineItem(int index, int parent = -1, int before = -1) =>
        LeyendaException.Check(Native.lp_document_move_outline_item(Handle, index, parent, before));

    /// <summary>Deletes an outline item with its children. One undo step.</summary>
    public void DeleteOutlineItem(int index) =>
        LeyendaException.Check(Native.lp_document_delete_outline_item(Handle, index));

    /// <summary>Puts any annotation of a page in a layer by name, made when the document has none of that name (visible,
    /// listed with <see cref="Layers"/>). Hiding the layer hides every annotation in it. One undo step.</summary>
    /// <param name="page">The annotation's page, from 0.</param>
    /// <param name="id">Its id (<see cref="Annotation.Name"/>).</param>
    /// <param name="layer">The layer's name; null or "" takes it out of its layer.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), no annotation with
    /// that id on the page (<see cref="Status.Argument"/>).</exception>
    public void SetAnnotationLayer(int page, string id, string? layer)
    {
        ArgumentNullException.ThrowIfNull(id);
        LeyendaException.Check(Native.lp_document_set_annot_layer(Handle, page, id, layer));
    }

    /// <summary>Attaches a file in an annotation of a page, shown as an icon 20 x 20 page units; returns its id.
    /// <see cref="PdfAnnotations.FileData"/> reads the file back.</summary>
    /// <param name="page">The page, from 0.</param>
    /// <param name="x">The icon's top-left corner, page units.</param>
    /// <param name="y">The icon's top-left corner, page units.</param>
    /// <param name="data">The file's bytes, at most 1 GiB.</param>
    /// <param name="fileName">Its name.</param>
    /// <param name="mimeType">For example "application/pdf", or null.</param>
    /// <param name="description">Or null.</param>
    /// <param name="icon">The icon shown.</param>
    /// <param name="color">The icon's colour; null for blue.</param>
    /// <param name="contents">The comment, or null.</param>
    /// <param name="author">Or null.</param>
    /// <exception cref="LeyendaException">The document takes no edits (<see cref="Status.ReadOnly"/>), an empty file name
    /// or more than 1 GiB (<see cref="Status.Argument"/>).</exception>
    public unsafe string AddFileAttachment(int page, double x, double y, ReadOnlyMemory<byte> data, string fileName,
        string? mimeType = null, string? description = null, FileAttachmentIcon icon = FileAttachmentIcon.PushPin,
        RgbColor? color = null, string? contents = null, string? author = null)
    {
        ArgumentNullException.ThrowIfNull(fileName);
        static byte[]? Z(string? s) => s is null ? null : System.Text.Encoding.UTF8.GetBytes(s + "\0");
        byte[]? fn = Z(fileName), mt = Z(mimeType), de = Z(description), c = Z(contents), a = Z(author);
        FileAnnotNative f = default;
        Native.lp_file_annot_init(ref f);
        f.x = x;
        f.y = y;
        f.icon = (int)icon;
        if (color is RgbColor rgb)
        {
            f.r = rgb.R;
            f.g = rgb.G;
            f.b = rgb.B;
        }
        f.data_size = (nuint)data.Length;
        byte[] id = new byte[Native.AnnotIdMax];
        using MemoryHandle pin = data.Pin();
        fixed (byte* pfn = fn, pmt = mt, pde = de, pc = c, pa = a, pid = id)
        {
            f.data = pin.Pointer;
            f.file_name = pfn;
            f.mime_type = pmt;
            f.description = pde;
            f.contents = pc;
            f.author = pa;
            LeyendaException.Check(Native.lp_document_add_file_annot(Handle, page, ref f, pid, Native.AnnotIdMax));
            return Native.Utf8(pid);
        }
    }

    private unsafe delegate Status MarkupCall(MarkupNative* markup);

    // The markup as the native struct, its arrays and strings pinned for the duration of the call.
    private static unsafe void WithMarkup(Markup markup, MarkupCall call)
    {
        if (markup.Points.Length % 2 != 0)
            throw new ArgumentException("Points must be x, y pairs.", nameof(markup));
        var quads = new QuadNative[markup.Quads?.Count ?? 0];
        for (int i = 0; i < quads.Length; ++i)
        {
            Quad q = markup.Quads![i];
            quads[i] = new QuadNative { x0 = q.X0, y0 = q.Y0, x1 = q.X1, y1 = q.Y1, x2 = q.X2, y2 = q.Y2, x3 = q.X3, y3 = q.Y3 };
        }
        static byte[]? Z(string? s) => s is null ? null : System.Text.Encoding.UTF8.GetBytes(s + "\0");
        byte[]? text = Z(markup.Text), contents = Z(markup.Contents), author = Z(markup.Author);
        MarkupNative m = default;
        Native.lp_markup_init(ref m, (int)markup.Kind);
        m.quad_count = quads.Length;
        m.point_count = markup.Points.Length / 2;
        m.x0 = markup.X0;
        m.y0 = markup.Y0;
        m.x1 = markup.X1;
        m.y1 = markup.Y1;
        m.r = markup.Color.R;
        m.g = markup.Color.G;
        m.b = markup.Color.B;
        m.opacity = markup.Opacity;
        m.width = markup.Width;
        m.has_fill = markup.Fill is null ? 0 : 1;
        if (markup.Fill is { } f)
        {
            m.fill_r = f.R;
            m.fill_g = f.G;
            m.fill_b = f.B;
        }
        m.line_start = (int)markup.LineStart;
        m.line_end = (int)markup.LineEnd;
        m.font_size = markup.FontSize;
        m.intent = (int)markup.Intent;
        m.align = (int)markup.Alignment;
        using MemoryHandle points = markup.Points.Pin();
        fixed (QuadNative* q = quads)
        fixed (byte* t = text, c = contents, a = author)
        {
            m.quads = quads.Length > 0 ? q : null;
            m.points = m.point_count > 0 ? (float*)points.Pointer : null;
            m.text = t;
            m.contents = c;
            m.author = a;
            LeyendaException.Check(call(&m));
        }
    }

    /// <summary>
    /// Saves the edits as an incremental update: every byte of the file stays as it was and the edits are appended, so
    /// signatures stay valid. The file the document was opened from is appended to in place; any other path gets the
    /// whole file. The document then stands for the file written.
    /// </summary>
    /// <exception cref="LeyendaException">The file the document was opened from changed on disk, or cannot be written
    /// (<see cref="Status.IO"/>); the document takes no saves, as when repaired on open: see <see cref="SaveCopy"/>
    /// (<see cref="Status.ReadOnly"/>).</exception>
    public void Save(string path)
    {
        ArgumentNullException.ThrowIfNull(path);
        LeyendaException.Check(Native.lp_document_save(Handle, path));
    }

    /// <summary>
    /// Prepares a signature (PAdES baseline B-B) in two steps, the key staying wherever it is: the session gives the
    /// bytes to be signed, takes the signature value and writes the signed file. The document must have no unsaved
    /// edits, and stays as it is until the session writes.
    /// </summary>
    /// <exception cref="LeyendaException">Unsaved edits, a signed field or a bad option (<see cref="Status.Argument"/>);
    /// a certificate that cannot be read (<see cref="Status.Format"/>); an encrypted document
    /// (<see cref="Status.Unsupported"/>).</exception>
    public SigningSession PrepareSignature(SigningOptions options) => SigningSession.Prepare(Handle, options);

    /// <summary>
    /// Prepares a document time-stamp (PAdES B-LTA) in an invisible field: send <see cref="SigningSession.TimestampRequest"/>,
    /// give the reply to <see cref="SigningSession.SetTimestamp"/>, then <see cref="SigningSession.Write"/>. Same conditions
    /// as <see cref="PrepareSignature"/>.
    /// </summary>
    public unsafe SigningSession PrepareTimestamp(string? field = null, SignatureDigest digest = SignatureDigest.Sha256,
                                                  long reserve = 0, string? policy = null)
    {
        static byte[]? Z(string? s) => s is null ? null : System.Text.Encoding.UTF8.GetBytes(s + "\0");
        byte[]? f = Z(field), p = Z(policy);
        TimestampOptionsNative o = default;
        Native.lp_timestamp_options_init(ref o);
        o.digest = (int)digest;
        o.reserve = (nuint)Math.Max(reserve, 0);
        fixed (byte* pf = f, pp = p)
        {
            o.field = pf;
            o.policy = pp;
            LeyendaException.Check(Native.lp_document_timestamp_prepare(Handle, ref o, out SignSessionHandle h));
            return new SigningSession(h);
        }
    }

    /// <summary>What the signatures need for a validation without the network (PAdES B-LT); see
    /// <see cref="LeyendaPdf.ValidationData"/>.</summary>
    public ValidationData GetValidationData()
    {
        LeyendaException.Check(Native.lp_document_validation_begin(Handle, out ValidationHandle h));
        return new ValidationData(h);
    }

    /// <summary>What to know before signing (see <see cref="SigningCheck"/>).</summary>
    public LeyendaPdf.SigningCheck SigningCheck()
    {
        SignCheckNative c = default;
        Native.lp_sign_check_init(ref c);
        LeyendaException.Check(Native.lp_document_sign_check(Handle, ref c));
        static int? Index(int i) => i < 0 ? null : i;
        return new LeyendaPdf.SigningCheck(c.certified == 0 ? null : (Certification)c.certified, c.may_sign != 0, c.may_certify != 0,
                                c.signed_count, c.digest_mismatches, Index(c.first_digest_mismatch), c.@unchecked,
                                c.not_allowed, Index(c.first_not_allowed), c.content_changed, Index(c.first_content_changed),
                                c.uncovered, Index(c.first_uncovered))
        {
            ValueFailures = c.value_failures,
            FirstValueFailure = Index(c.first_value_failure),
            ValuesUnchecked = c.values_unchecked,
        };
    }

    /// <summary>
    /// Writes the document with its edits as a new file, encrypted as it is unless <paramref name="decrypt"/>; earlier
    /// revisions are not kept. The document still stands for its own file, with the edits unsaved there.
    /// </summary>
    /// <exception cref="LeyendaException">The file cannot be written (<see cref="Status.IO"/>).</exception>
    public void SaveCopy(string path, bool decrypt = false)
    {
        ArgumentNullException.ThrowIfNull(path);
        LeyendaException.Check(Native.lp_document_save_copy(Handle, path, decrypt ? Native.SaveDecrypt : 0));
    }

    /// <summary>
    /// Writes a new file where scanned pages (those <see cref="Look.CleanScan"/> changes) become one 1-bit image each,
    /// drawn as that look draws them; other pages are copied. The outline, form fields, logical structure and the
    /// scanned pages' text layers are left out. <paramref name="resolution"/> is in pixels per page unit (300 dpi by
    /// default, at most 600 dpi). Needs the document's permission to copy its content.
    /// </summary>
    /// <exception cref="LeyendaException">Resolution out of range (<see cref="Status.Argument"/>); the file cannot be
    /// written (<see cref="Status.IO"/>).</exception>
    public void SaveCleanScans(string path, double resolution = 300.0 / 72, CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(path);
        CleanScanOptionsNative o = default;
        Native.lp_clean_scan_options_init(ref o);
        o.resolution = resolution;
        using var c = new CancelRef(cancel);
        o.cancel = c.Pointer;
        LeyendaException.Check(Native.lp_document_save_clean_scans(Handle, path, ref o));
    }

    /// <summary>
    /// Recognises <paramref name="count"/> pages from <paramref name="first"/> with <paramref name="recognizer"/> and
    /// writes the words it finds as invisible text over each page: search, selection, copy and text extraction then work
    /// as on any page. The layer carries its provenance (<see cref="OcrInfo"/>): <paramref name="name"/> (not empty),
    /// <paramref name="version"/> and whether the recogniser is <paramref name="deterministic"/>; it is replaced when the
    /// page is recognised again. Each page is one undo step; <see cref="Save"/> writes the layers as an incremental
    /// update. <paramref name="resolution"/> is in pixels per page unit of the images (72 to 600 dpi);
    /// <paramref name="languages"/> are passed to the recogniser, for example "es,en"; <paramref name="clean"/>: the
    /// images in the clean scan look, black and white and level; words below <paramref name="minConfidence"/> are left
    /// out; pages done before <paramref name="cancel"/> fires stay done. Returns the pages that got a layer.
    /// </summary>
    /// <exception cref="LeyendaException">No name, a bad page range or options out of range
    /// (<see cref="Status.Argument"/>); what the recogniser throws is thrown.</exception>
    public unsafe int Ocr(int first, int count, TextRecognizer recognizer, string name, string? version = null,
                          bool deterministic = false, double resolution = 300.0 / 72, string? languages = null,
                          OcrPages pages = OcrPages.Scans, bool clean = true, float minConfidence = 0,
                          CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(recognizer);
        ArgumentNullException.ThrowIfNull(name);
        using var r = new OcrRef(recognizer, languages, cancel);
        using var c = new CancelRef(cancel);
        byte* n = Utf8StringMarshaller.ConvertToUnmanaged(name);
        byte* v = Utf8StringMarshaller.ConvertToUnmanaged(version);
        byte* l = Utf8StringMarshaller.ConvertToUnmanaged(languages);
        try
        {
            OcrProviderNative p = default;
            Native.lp_ocr_provider_init(ref p);
            p.name = n;
            p.version = v;
            p.deterministic = deterministic ? 1 : 0;
            p.recognise = r.Function;
            p.user = r.User;
            OcrOptionsNative o = default;
            Native.lp_ocr_options_init(ref o);
            o.resolution = resolution;
            o.languages = l;
            o.pages = (int)pages;
            o.clean = clean ? 1 : 0;
            o.min_confidence = minConfidence;
            o.cancel = c.Pointer;
            Status s = Native.lp_document_ocr(Handle, first, count, ref p, ref o, out int done);
            r.Rethrow();
            LeyendaException.Check(s);
            return done;
        }
        finally
        {
            Utf8StringMarshaller.Free(n);
            Utf8StringMarshaller.Free(v);
            Utf8StringMarshaller.Free(l);
        }
    }

    /// <summary>The provenance of a page's text layer from <see cref="Ocr"/>; null when it has none.</summary>
    public unsafe OcrInfo? OcrInfo(int page)
    {
        OcrInfoNative i = default;
        Native.lp_ocr_info_init(ref i);
        LeyendaException.Check(Native.lp_document_ocr_info(Handle, page, ref i));
        if (i.present == 0) return null;
        return new LeyendaPdf.OcrInfo(Native.Utf8(i.provider), Native.Utf8(i.version), Native.Utf8(i.languages),
                                      Native.Utf8(i.date), i.deterministic != 0, i.words);
    }

    /// <summary>Removes a page's text layer from <see cref="Ocr"/>, one undo step; nothing when it has none.</summary>
    public void RemoveOcr(int page) => LeyendaException.Check(Native.lp_document_remove_ocr(Handle, page));

    /// <summary>
    /// The pages become <paramref name="order"/>: indices of the current pages in their new order. A page not listed
    /// is deleted, a page listed elsewhere moves, and a page listed again is copied there with its annotations (not
    /// form fields' widgets). Links, outline items and the open action that lead to a deleted page lose that target;
    /// page labels follow their pages. One undo step; load again the pages whose generation changed.
    /// </summary>
    /// <exception cref="LeyendaException">An index out of range (<see cref="Status.Argument"/>), or a page tree that
    /// cannot be edited (<see cref="Status.Unsupported"/>: save a copy and open it).</exception>
    public unsafe void ArrangePages(ReadOnlySpan<int> order)
    {
        fixed (int* o = order) LeyendaException.Check(Native.lp_document_arrange_pages(Handle, o, order.Length));
    }

    /// <summary>Deletes <paramref name="pages"/>; at least one page must stay.</summary>
    public void DeletePages(IEnumerable<int> pages)
    {
        var gone = new HashSet<int>(pages);
        var order = new List<int>();
        for (int i = 0, n = PageCountNow(); i < n; ++i)
            if (!gone.Contains(i)) order.Add(i);
        ArrangePages(CollectionsMarshal.AsSpan(order));
    }

    /// <summary>Moves <paramref name="pages"/>, in the order given, to stand before page <paramref name="index"/> (the
    /// page count: to the end).</summary>
    public void MovePages(IReadOnlyList<int> pages, int index)
    {
        var moved = new HashSet<int>(pages);
        var rest = new List<int>();
        for (int i = 0, n = PageCountNow(); i < n; ++i)
            if (!moved.Contains(i)) rest.Add(i);
        int at = rest.FindAll(i => i < index).Count;
        var order = new List<int>(rest.GetRange(0, at));
        order.AddRange(pages);
        order.AddRange(rest.GetRange(at, rest.Count - at));
        ArrangePages(CollectionsMarshal.AsSpan(order));
    }

    /// <summary>Copies each of <paramref name="pages"/> to stand right after it.</summary>
    public void DuplicatePages(IEnumerable<int> pages)
    {
        var copied = new HashSet<int>(pages);
        var order = new List<int>();
        for (int i = 0, n = PageCountNow(); i < n; ++i)
        {
            order.Add(i);
            if (copied.Contains(i)) order.Add(i);
        }
        ArrangePages(CollectionsMarshal.AsSpan(order));
    }

    /// <summary>Turns <paramref name="pages"/> by <paramref name="degrees"/>, a multiple of 90, clockwise as the page is
    /// shown. One undo step.</summary>
    public unsafe void RotatePages(ReadOnlySpan<int> pages, int degrees)
    {
        fixed (int* p = pages) LeyendaException.Check(Native.lp_document_rotate_pages(Handle, p, pages.Length, degrees));
    }

    /// <summary>Writes a new file of the pages listed in <paramref name="order"/> (as for <see cref="ArrangePages"/>), with
    /// the document's edits and without its logical structure; <paramref name="decrypt"/> as for <see cref="SaveCopy"/>.
    /// The document itself does not change.</summary>
    public unsafe void ExtractPages(ReadOnlySpan<int> order, string path, bool decrypt = false)
    {
        ArgumentNullException.ThrowIfNull(path);
        fixed (int* o = order)
            LeyendaException.Check(Native.lp_document_extract_pages(Handle, o, order.Length, path, decrypt ? Native.SaveDecrypt : 0));
    }

    /// <summary>Inserts <paramref name="count"/> new pages before page <paramref name="index"/> (the page count: after the
    /// last), <paramref name="width"/> x <paramref name="height"/> points (A4 by default), blank or ruled;
    /// <paramref name="spacing"/> between rules, grid lines or dots in points (0: 24 for rules, 5 mm otherwise). Page
    /// labels continue the numbering of the page before them. One undo step.</summary>
    public void InsertBlankPages(int index, int count = 1, double width = 595.2756, double height = 841.8898,
                                 PageTemplate template = PageTemplate.Blank, double spacing = 0)
    {
        var p = new NewPage();
        Native.lp_new_page_init(ref p);
        p.width = width;
        p.height = height;
        p.template_kind = (int)template;
        p.spacing = spacing;
        LeyendaException.Check(Native.lp_document_insert_blank_pages(Handle, index, count, ref p));
    }

    /// <summary>Inserts copies of pages of <paramref name="other"/> (indices in that order; null: all of them) before page
    /// <paramref name="index"/> (the page count: to merge the documents). The copies take what they use, their
    /// annotations other than form fields' widgets and their layers; links lead to the copies of the pages they led to,
    /// and are left out when that page is not copied. <paramref name="other"/> is only read and may be disposed of
    /// after. One undo step.</summary>
    /// <exception cref="LeyendaException">The other document's permissions do not allow copying its content
    /// (<see cref="Status.ReadOnly"/>).</exception>
    public unsafe void InsertPages(PdfDocument other, int index, int[]? pages = null)
    {
        ArgumentNullException.ThrowIfNull(other);
        if (pages is null)
        {
            LeyendaException.Check(Native.lp_document_insert_pages(Handle, index, other.Handle, null, 0));
            return;
        }
        fixed (int* p = pages)
            LeyendaException.Check(Native.lp_document_insert_pages(Handle, index, other.Handle, p, pages.Length));
    }

    /// <summary>Every page of <paramref name="other"/> copied after the last page, as <see cref="InsertPages"/>.</summary>
    public void Append(PdfDocument other) => InsertPages(other, PageCountNow());

    /// <summary>Margins beyond page <paramref name="index"/>, to write beside it, in points as the page is shown (after its
    /// rotation), measured from its original size. The page grows; its content stays; the trim box stays the original
    /// page. <see cref="PageMargins.Zero"/> gives the page its original size back. One undo step; lay the pages out
    /// again.</summary>
    /// <exception cref="LeyendaException">A signed document (<see cref="Status.ReadOnly"/>): save a copy and open it.</exception>
    public unsafe void SetPageMargins(int index, PageMargins margins)
    {
        double* m = stackalloc double[4] { margins.Left, margins.Top, margins.Right, margins.Bottom };
        LeyendaException.Check(Native.lp_document_set_page_margins(Handle, index, m));
    }

    /// <summary>The margins set on page <paramref name="index"/>; <see cref="PageMargins.Zero"/> when none.</summary>
    public unsafe PageMargins GetPageMargins(int index)
    {
        double* m = stackalloc double[4];
        LeyendaException.Check(Native.lp_document_page_margins(Handle, index, m));
        return new PageMargins(m[0], m[1], m[2], m[3]);
    }

    private int PageCountNow()
    {
        CompletePages();
        return PageCount;
    }

    /// <summary>
    /// Saves the edits as <see cref="Save(string)"/> does, to a POSIX descriptor open for writing, which stays the
    /// caller's. With <paramref name="append"/>, the descriptor is of the file the document was opened from, whose size
    /// must be the document's, and the update is appended; otherwise the whole file is written from offset 0.
    /// </summary>
    /// <exception cref="LeyendaException">The file cannot be written (<see cref="Status.IO"/>), the document takes no
    /// saves (<see cref="Status.ReadOnly"/>), or the platform has no descriptors (<see cref="Status.Unsupported"/>,
    /// Windows).</exception>
    public void SaveFileDescriptor(int fd, bool append = false) =>
        LeyendaException.Check(Native.lp_document_save_fd(Handle, fd, append ? Native.SaveAppend : 0));

    /// <summary>
    /// Runs a tool of <see cref="Leyenda.ToolsJson"/> for an AI agent. Problems with the call that the model can correct
    /// (page out of range, missing argument) come back as a result with <see cref="ToolResult.IsError"/>.
    /// </summary>
    /// <param name="name">The tool's name.</param>
    /// <param name="argumentsJson">A JSON object; null or "" for none. Unknown members are ignored.</param>
    /// <param name="cancel">Stops the call.</param>
    /// <exception cref="LeyendaException">An unknown tool or arguments that are not a JSON object (<see cref="Status.Argument"/>), cancellation.</exception>
    public unsafe ToolResult CallTool(string name, string? argumentsJson = null, CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(name);
        IntPtr r;
        using (var c = new CancelRef(cancel))
            LeyendaException.Check(Native.lp_tool_call(Handle, name, argumentsJson, c.Pointer, out r));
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

// UTF-8 copies of strings in native memory, for a const char* const* argument.
internal sealed unsafe class Utf8List : IDisposable
{
    public byte** Pointer { get; private set; }
    public int Count { get; }

    public Utf8List(IReadOnlyList<string> strings)
    {
        ArgumentNullException.ThrowIfNull(strings);
        Count = strings.Count;
        Pointer = (byte**)NativeMemory.AllocZeroed((nuint)Math.Max(Count, 1), (nuint)sizeof(byte*));
        try
        {
            for (int i = 0; i < Count; ++i)
                Pointer[i] = Utf8StringMarshaller.ConvertToUnmanaged(
                    strings[i] ?? throw new ArgumentException("Strings must not be null.", nameof(strings)));
        }
        catch
        {
            Dispose();
            throw;
        }
    }

    public void Dispose()
    {
        if (Pointer == null) return;
        for (int i = 0; i < Count; ++i) Utf8StringMarshaller.Free(Pointer[i]);
        NativeMemory.Free(Pointer);
        Pointer = null;
    }
}
