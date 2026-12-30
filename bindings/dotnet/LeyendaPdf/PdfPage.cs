// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace LeyendaPdf;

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

    /// <summary>The page's edit generation when it was loaded. When it differs from
    /// <see cref="PdfDocument.PageGeneration"/>, the page was edited since: load it again to show the edits.</summary>
    public ulong Generation => Native.lp_page_generation(Handle);

    /// <summary>The turn <see cref="Look.CleanScan"/> gives the page about its crop box's centre, in radians,
    /// anticlockwise in page units: 0 for pages that are not scans or whose lines already run level.</summary>
    public double ScanSkew
    {
        get
        {
            LeyendaException.Check(Native.lp_page_scan_skew(Handle, out double r));
            GC.KeepAlive(this);
            return r;
        }
    }

    /// <summary>The page's visible area and rotation.</summary>
    public PageBox Box
    {
        get
        {
            PageBoxNative b = default;
            Native.lp_page_box_init(ref b);
            LeyendaException.Check(Native.lp_page_get_box(Handle, ref b));
            return new PageBox(b.x0, b.y0, b.x1, b.y1, b.rotate);
        }
    }

    /// <summary>The page's viewports: regions with their own measurement (a scale, or a map's coordinates).</summary>
    public IReadOnlyList<PageViewport> Viewports()
    {
        int n = Native.lp_page_viewport_count(Handle);
        var list = new List<PageViewport>(n);
        for (int i = 0; i < n; ++i)
        {
            PageViewportNative v = default;
            Native.lp_page_viewport_init(ref v);
            LeyendaException.Check(Native.lp_page_viewport_get(Handle, i, ref v));
            list.Add(new PageViewport(i, Native.Utf8(v.name) ?? "", (MeasureKind)v.kind, new PageRect(v.x0, v.y0, v.x1, v.y1),
                                      Native.Utf8(v.ratio) ?? "", Native.Utf8(v.units) ?? "", Native.Utf8(v.length_units) ?? "",
                                      Native.Utf8(v.area_units) ?? "", Native.Utf8(v.crs) ?? ""));
        }
        GC.KeepAlive(this);
        return list;
    }

    /// <summary>The index of the viewport measuring <paramref name="x"/>, <paramref name="y"/>; where viewports overlap, the last one; -1 when none.</summary>
    public int ViewportAt(double x, double y)
    {
        int i = Native.lp_page_viewport_at(Handle, x, y);
        GC.KeepAlive(this);
        return i;
    }

    /// <summary>What <paramref name="x"/>, <paramref name="y"/> (page units) is in its viewport's measurement.</summary>
    public MeasurePoint MeasurePoint(double x, double y)
    {
        MeasurePointNative p = default;
        Native.lp_measure_point_init(ref p);
        LeyendaException.Check(Native.lp_page_measure_point(Handle, x, y, ref p));
        GC.KeepAlive(this);
        return new MeasurePoint(p.viewport, (MeasureKind)p.kind, p.x, p.y, p.lat, p.lon);
    }

    /// <summary>The page point at a latitude and longitude, in the map viewport <paramref name="viewport"/>.</summary>
    public (double X, double Y) PointAt(double latitude, double longitude, int viewport)
    {
        LeyendaException.Check(Native.lp_page_geo_to_point(Handle, viewport, latitude, longitude, out double x, out double y));
        GC.KeepAlive(this);
        return (x, y);
    }

    /// <summary>The length of the polyline through <paramref name="xy"/> (x0, y0, x1, y1, …; page units), in the first point's viewport.</summary>
    public Measurement MeasureLength(params double[] xy) => Measure(xy, false);

    /// <summary>The area of the polygon <paramref name="xy"/> (at least 3 points).</summary>
    public Measurement MeasureArea(params double[] xy) => Measure(xy, true);

    private Measurement Measure(double[] xy, bool area)
    {
        ArgumentNullException.ThrowIfNull(xy);
        MeasureNative m = default;
        Native.lp_measure_init(ref m);
        LeyendaException.Check(area ? Native.lp_page_measure_area(Handle, xy, xy.Length / 2, ref m)
                                   : Native.lp_page_measure_length(Handle, xy, xy.Length / 2, ref m));
        string units = Native.Utf8(m.units) ?? "";
        GC.KeepAlive(this);
        return new Measurement(m.viewport, (MeasureKind)m.kind, m.value, units);
    }

    /// <summary>
    /// The point of the page's vector paths to snap <paramref name="x"/>, <paramref name="y"/> (page units) to,
    /// within <paramref name="radius"/> page units: the nearest endpoint or intersection; when there is none, the
    /// nearest midpoint; then the nearest point on a path. Only visible geometry counts. Null when nothing is within
    /// the radius.
    /// </summary>
    public SnapPoint? Snap(double x, double y, double radius, SnapKinds kinds = SnapKinds.All)
    {
        if (kinds == SnapKinds.None) return null;
        SnapNative s = default;
        Native.lp_snap_init(ref s);
        LeyendaException.Check(Native.lp_page_snap(Handle, x, y, radius, (uint)kinds, ref s));
        GC.KeepAlive(this);
        return s.kind == 0 ? null : new SnapPoint((SnapKinds)s.kind, s.x, s.y, s.distance);
    }

    /// <summary>
    /// This page compared with <paramref name="other"/> (which may come from another document, such as a revision) as
    /// drawn: both rendered at the same scale without their rotation, crop boxes aligned at the top left.
    /// </summary>
    /// <exception cref="LeyendaException">Options out of range (<see cref="Status.Argument"/>).</exception>
    public unsafe PageDiff Diff(PdfPage other, DiffOptions? options = null, CancelToken? cancel = null)
    {
        ArgumentNullException.ThrowIfNull(other);
        options ??= new DiffOptions();
        DiffOptionsNative o = default;
        Native.lp_diff_options_init(ref o);
        o.resolution = options.Resolution;
        o.threshold = options.Threshold;
        o.antialias = options.Antialias ? 1 : 0;
        o.merge = options.Merge;
        o.min_pixels = options.MinPixels;
        o.max_shift = options.MaxShift;
        IntPtr d;
        using (var c = new CancelRef(cancel))
        {
            o.cancel = c.Pointer;
            LeyendaException.Check(Native.lp_page_diff(Handle, other.Handle, ref o, out d));
        }
        GC.KeepAlive(this);
        GC.KeepAlive(other);
        try
        {
            DiffInfoNative info = default;
            Native.lp_diff_info_init(ref info);
            LeyendaException.Check(Native.lp_diff_get_info(d, ref info));
            var regions = new DiffRegion[Native.lp_diff_count(d)];
            for (int i = 0; i < regions.Length; ++i)
            {
                DiffRegionNative r = default;
                Native.lp_diff_region_init(ref r);
                LeyendaException.Check(Native.lp_diff_get(d, i, ref r));
                regions[i] = new DiffRegion(r.x0, r.y0, r.x1, r.y1, (DiffKind)r.kind, r.pixels);
            }
            var mask = new byte[(long)info.width * info.height];
            fixed (byte* m = mask)
                if (mask.Length > 0) LeyendaException.Check(Native.lp_diff_mask(d, m, (nuint)info.width));
            return new PageDiff(info.width, info.height, info.resolution, info.x0, info.y1, info.dx, info.dy, info.pixels,
                                regions, mask);
        }
        finally
        {
            Native.lp_diff_close(d);
        }
    }

    /// <summary>
    /// What the page shows on top at <paramref name="x"/>, <paramref name="y"/> (page units), within
    /// <paramref name="tolerance"/> page units: the last object drawn there, through forms, inside its clips; hidden
    /// layers are left out. Null when there is nothing.
    /// </summary>
    public PageObject? ObjectAt(double x, double y, double tolerance = 0)
    {
        ObjectInfoNative o = default;
        Native.lp_object_info_init(ref o);
        LeyendaException.Check(Native.lp_page_object_at(Handle, x, y, tolerance, ref o));
        // the strings live as long as the page
        string? layer = Native.Utf8(o.layer), font = Native.Utf8(o.font);
        GC.KeepAlive(this);
        if (o.kind == 0) return null;
        return new PageObject((PageObjectKind)o.kind, o.filled != 0, o.stroked != 0, o.fill_color, o.stroke_color,
                              o.line_width, new PageRect(o.x0, o.y0, o.x1, o.y1), layer, font, o.mcid);
    }

    /// <summary>
    /// The smallest rectangle (page units, like <see cref="Box"/>) holding what the page draws apart from its background,
    /// the colour most common along the page's edge: white margins, white fills and a scan's paper are left out. Null
    /// when the page shows nothing else. <paramref name="resolution"/> is in pixels per page unit (1 = 72 dpi);
    /// <paramref name="threshold"/> (1-255) is how far from the background a colour must be to count; rows and columns
    /// with less content than <paramref name="minSize"/> page units count as margin (specks on scans).
    /// </summary>
    public unsafe PageRect? ContentBox(double resolution = 1, int threshold = 24, double minSize = 2, CancelToken? cancel = null)
    {
        ContentBoxOptionsNative o = default;
        Native.lp_content_box_options_init(ref o);
        o.resolution = resolution;
        o.threshold = threshold;
        o.min_size = minSize;
        double* r = stackalloc double[4];
        using var c = new CancelRef(cancel);
        o.cancel = c.Pointer;
        LeyendaException.Check(Native.lp_page_content_box(Handle, ref o, r));
        GC.KeepAlive(this);
        if (r[0] == r[2] || r[1] == r[3]) return null;
        return new PageRect(r[0], r[1], r[2], r[3]);
    }

    /// <summary>
    /// The page fitted to its content, for a view to show as a crop (<see cref="PdfView.SetCrops"/>): on a scanned
    /// page, the box of what is printed or written on it, leaving out the scanner's borders and whatever else touches
    /// the page's edge, punch holes and the shadow of the spine; other pages as <see cref="ContentBox"/> finds them.
    /// Page units; the whole crop box when the page shows nothing. <paramref name="resolution"/> is in pixels per page
    /// unit, at most 4096 pixels a side; rows and columns with less ink than <paramref name="minSize"/> page units
    /// count as margin; <paramref name="margin"/> page units are added around the content, within the crop box.
    /// </summary>
    /// <exception cref="LeyendaException">Options out of range (<see cref="Status.Argument"/>).</exception>
    public unsafe PageRect ScanCrop(double resolution = 1.5, double minSize = 2, double margin = 12, CancelToken? cancel = null)
    {
        ScanCropOptionsNative o = ScanCropOptions(resolution, minSize, margin);
        double* r = stackalloc double[4];
        using var c = new CancelRef(cancel);
        o.cancel = c.Pointer;
        LeyendaException.Check(Native.lp_page_scan_crop(Handle, ref o, r));
        GC.KeepAlive(this);
        return new PageRect(r[0], r[1], r[2], r[3]);
    }

    internal static ScanCropOptionsNative ScanCropOptions(double resolution, double minSize, double margin)
    {
        ScanCropOptionsNative o = default;
        Native.lp_scan_crop_options_init(ref o);
        o.resolution = resolution;
        o.min_size = minSize;
        o.margin = margin;
        return o;
    }

    /// <summary>
    /// The lines and words of text the page shows as it is drawn, found from its shapes without recognising them: for
    /// scanned pages and other images of text. Dark text on a light ground; lines running across the page as drawn
    /// (with its rotation), slanted by at most about 14 degrees. Page units. <paramref name="region"/> is the part of
    /// the page looked at (null: the whole crop box); <paramref name="resolution"/> is in pixels per page unit
    /// (2 = 144 dpi), at most 4096 pixels a side.
    /// </summary>
    /// <exception cref="LeyendaException">Options out of range (<see cref="Status.Argument"/>).</exception>
    public ImageTextLines ImageTextLines(PageRect? region = null, double resolution = 2, CancelToken? cancel = null)
    {
        LinesOptionsNative o = default;
        Native.lp_lines_options_init(ref o);
        if (region is { } r) (o.x0, o.y0, o.x1, o.y1) = (r.X0, r.Y0, r.X1, r.Y1);
        o.resolution = resolution;
        IntPtr l;
        using (var c = new CancelRef(cancel))
        {
            o.cancel = c.Pointer;
            LeyendaException.Check(Native.lp_page_lines(Handle, ref o, out l));
        }
        GC.KeepAlive(this);
        return LeyendaPdf.ImageTextLines.Read(l);
    }

    /// <summary>
    /// The regions of ink on the page told apart as handwritten or printed, top to bottom: for example the margin notes
    /// and signatures on a scan. Drawn without annotations unless the page was loaded with them.
    /// </summary>
    /// <param name="resolution">Pixels per page unit looked at (2 = 144 dpi), at most 4096 pixels a side.</param>
    /// <param name="allPages">Look at every page; false: only scanned pages are looked at (others have none).</param>
    /// <param name="cancel">Stops the work early.</param>
    /// <exception cref="LeyendaException">Options out of range (<see cref="Status.Argument"/>).</exception>
    public IReadOnlyList<WritingRegion> Handwriting(double resolution = 2, bool allPages = false, CancelToken? cancel = null)
    {
        HandwritingOptionsNative o = default;
        Native.lp_handwriting_options_init(ref o);
        o.resolution = resolution;
        o.all_pages = allPages ? 1 : 0;
        IntPtr h;
        using (var c = new CancelRef(cancel))
        {
            o.cancel = c.Pointer;
            LeyendaException.Check(Native.lp_page_handwriting(Handle, ref o, out h));
        }
        GC.KeepAlive(this);
        try
        {
            var list = new WritingRegion[Math.Max(0, Native.lp_handwriting_count(h))];
            for (int i = 0; i < list.Length; ++i)
            {
                WritingRegionNative r = default;
                Native.lp_writing_region_init(ref r);
                LeyendaException.Check(Native.lp_handwriting_get(h, i, ref r));
                list[i] = new WritingRegion(new PageRect(r.x0, r.y0, r.x1, r.y1), r.handwritten != 0, r.confidence);
            }
            return list;
        }
        finally
        {
            Native.lp_handwriting_close(h);
        }
    }

    /// <summary>
    /// <see cref="PdfText.SnapInk"/> against the lines of text the page shows as drawn (<see cref="ImageTextLines"/>): for
    /// scans without a text layer. <see cref="InkSnap.First"/> and <see cref="InkSnap.Count"/> are word indices of
    /// <see cref="ImageTextLines"/> at the same resolution; the quads run from the lowest descender to the tallest letter
    /// of the words covered.
    /// </summary>
    /// <param name="points">The stroke: x, y pairs in page units.</param>
    /// <param name="options">How to match; null for the defaults.</param>
    /// <param name="resolution">Pixels per page unit looked at (2 = 144 dpi).</param>
    /// <param name="cancel">Stops the work early.</param>
    public unsafe InkSnap? SnapInkToImageText(ReadOnlySpan<float> points, InkSnapOptions? options = null, double resolution = 2,
                                              CancelToken? cancel = null)
    {
        LinesOptionsNative o = default;
        Native.lp_lines_options_init(ref o);
        o.resolution = resolution;
        IntPtr l;
        using (var c = new CancelRef(cancel))
        {
            o.cancel = c.Pointer;
            LeyendaException.Check(Native.lp_page_lines(Handle, ref o, out l));
        }
        GC.KeepAlive(this);
        try
        {
            return InkSnap.Run(points, options, (float* p, int n, ref InkSnapOptionsNative so, ref InkSnapNative s) =>
                Native.lp_snap_ink_lines(l, p, n, ref so, ref s));
        }
        finally
        {
            Native.lp_lines_close(l);
        }
    }

    /// <summary>Content that damage in the file kept from being read completely, from loading and from every render so
    /// far: the page is drawn without it.</summary>
    public PageProblems Problems => (PageProblems)Native.lp_page_problems(Handle);

    /// <summary>Content a limit left out, from loading and from every render so far: the page is drawn without it.</summary>
    public DroppedContent Dropped => (DroppedContent)Native.lp_page_dropped(Handle);

    /// <summary>The images the page draws, in drawing order, each time it draws one. Hidden layers are left out.</summary>
    public unsafe IReadOnlyList<PageImage> Images()
    {
        int n = Native.lp_page_image_count(Handle);
        var list = new List<PageImage>(Math.Max(0, n));
        for (int i = 0; i < n; ++i)
        {
            PageImageNative im = default;
            Native.lp_page_image_init(ref im);
            LeyendaException.Check(Native.lp_page_get_image(Handle, i, ref im));
            double[] m = [im.matrix[0], im.matrix[1], im.matrix[2], im.matrix[3], im.matrix[4], im.matrix[5]];
            list.Add(new PageImage(im.x0, im.y0, im.x1, im.y1, m, im.width, im.height, im.stencil != 0, im.mcid));
        }
        return list;
    }

    /// <summary>The page's links. They outlive the page.</summary>
    public PdfLinks Links()
    {
        LeyendaException.Check(Native.lp_page_links(Handle, out LinksHandle h));
        return new PdfLinks(h);
    }

    /// <summary>The page's annotations as data, all of them whatever the page was loaded to draw. They outlive the page.</summary>
    public PdfAnnotations Annotations()
    {
        LeyendaException.Check(Native.lp_page_annots(Handle, out AnnotsHandle h));
        return new PdfAnnotations(h);
    }

    /// <summary>Draws the whole page, rotated as it should be shown, <paramref name="width"/> pixels wide.</summary>
    public unsafe RenderedImage Render(int width, uint background = 0xFFFFFFFF, CancelToken? cancel = null,
                                       RenderOptions? options = null)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(width, 1);
        PageBoxNative box = Box.ToNative();
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        Native.lp_fit_matrix(ref box, width, 0, p.matrix);
        int height = Native.lp_fit_height(ref box, width);
        return Draw(ref p, width, height, background, cancel, options);
    }

    /// <summary>Draws the region <paramref name="x0"/>, <paramref name="y0"/> – <paramref name="x1"/>,
    /// <paramref name="y1"/> of the page (page units), <paramref name="width"/> pixels wide.</summary>
    public unsafe RenderedImage RenderRegion(double x0, double y0, double x1, double y1, int width, uint background = 0xFFFFFFFF,
                                             CancelToken? cancel = null, RenderOptions? options = null)
    {
        ArgumentOutOfRangeException.ThrowIfLessThan(width, 1);
        PageBoxNative box = Box.ToNative();
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        int height = Native.lp_region_matrix(ref box, x0, y0, x1, y1, width, p.matrix);
        if (height <= 0) throw new ArgumentException("The region is empty.");
        return Draw(ref p, width, height, background, cancel, options);
    }

    private unsafe RenderedImage Draw(ref RenderParams p, int width, int height, uint background, CancelToken? cancel,
                                      RenderOptions? options)
    {
        // The limit is checked before the bitmap is allocated, as the library checks it before drawing.
        if (options is { MaxPixels: > 0 } && (ulong)width * (ulong)height > options.MaxPixels)
            throw new LeyendaException(Status.Memory, "bitmap larger than max_pixels");
        byte[] px = new byte[checked(width * height * 4)];
        Render(px, width, height, width * 4, ref p, background, cancel, options, PixelFormat.Rgba8);
        return new RenderedImage(width, height, px);
    }

    /// <summary>
    /// Draws the page into caller memory: <paramref name="rgba"/> holds <paramref name="height"/> rows of
    /// <paramref name="stride"/> bytes, 4 per pixel (by default RGBA, straight alpha; see <paramref name="format"/>).
    /// <paramref name="matrix"/> maps page units to pixels: x' = a x + c y + e, y' = b x + d y + f, given as
    /// { a, b, c, d, e, f }. With a <paramref name="background"/> of alpha 0 the buffer's pixels are the backdrop and must
    /// be opaque.
    /// </summary>
    public unsafe void Render(Span<byte> rgba, int width, int height, int stride, ReadOnlySpan<double> matrix,
                              uint background = 0xFFFFFFFF, CancelToken? cancel = null, RenderOptions? options = null,
                              PixelFormat format = PixelFormat.Rgba8)
    {
        if (matrix.Length != 6) throw new ArgumentException("The matrix has six numbers.", nameof(matrix));
        if (format < PixelFormat.Native || format > PixelFormat.Bgra8) throw new ArgumentOutOfRangeException(nameof(format));
        RenderParams p = default;
        Native.lp_render_params_init(ref p);
        for (int i = 0; i < 6; ++i) p.matrix[i] = matrix[i];
        Render(rgba, width, height, stride, ref p, background, cancel, options, format);
    }

    private unsafe void Render(Span<byte> rgba, int width, int height, int stride, ref RenderParams p, uint background,
                               CancelToken? cancel, RenderOptions? options, PixelFormat format)
    {
        if (width < 1 || height < 1 || stride < width * 4 || stride % 4 != 0 ||
            (long)stride * (height - 1) + width * 4 > rgba.Length)
            throw new ArgumentException("The buffer is too small for the bitmap.");
        p.background = background;
        if (options is not null)
        {
            p.threads = options.Threads;
            p.thin_lines = (int)options.ThinLines;
            p.look = (uint)options.Look;
            p.paper = options.Paper;
            p.text_darken = options.TextDarken;
            p.contrast = options.Contrast;
            p.levels = options.Levels;
            p.dither = (int)options.Dither;
            p.dither_x = options.DitherX;
            p.dither_y = options.DitherY;
            p.night_images = (int)options.NightImages;
            p.scan_bold = options.ScanBold;
            p.overprint = (int)options.Overprint;
            p.glyphs = (int)options.Glyphs;
            p.max_pixels = options.MaxPixels;
        }
        fixed (byte* px = rgba)
        {
            var bm = new BitmapNative { pixels = (IntPtr)px, width = width, height = height, stride = (nuint)stride, format = (int)format };
            using var c = new CancelRef(cancel);
            using var layers = new SafeRef(options?.Layers?.Handle);
            using var display = new SafeRef(options?.Display?.Handle);
            p.cancel = c.Pointer;
            p.layers = layers.Pointer;
            p.display = display.Pointer;
            LeyendaException.Check(Native.lp_page_render(Handle, ref p, ref bm));
        }
    }

    /// <summary>The page's text. It outlives the page.</summary>
    /// <exception cref="LeyendaException">The page was loaded without text (<see cref="Status.Unsupported"/>).</exception>
    public PdfText Text()
    {
        LeyendaException.Check(Native.lp_page_text(Handle, out TextHandle t));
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
        LeyendaException.Check(Native.lp_text_get_char(Handle, index, ref c));
        QuadNative q = c.quad;
        return new TextChar((int)c.code_point, [q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3], c.font_size, c.line, c.block,
                            (c.flags & 2) != 0, (c.flags & 1) != 0) { Font = c.font, Mcid = c.mcid };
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
            LeyendaException.Check(Native.lp_text_get_block(Handle, i, ref b));
            list.Add(new TextBlock((BlockKind)b.kind, b.level, b.first, b.count, b.x0, b.y0, b.x1, b.y1, b.font_size,
                                   b.bold != 0, b.italic != 0, b.table, b.row, b.col)
                     { Element = b.element, RightToLeft = b.rtl != 0 });
        }
        return list;
    }

    /// <summary>The character at page point (<paramref name="x"/>, <paramref name="y"/>), else the nearest within
    /// <paramref name="tolerance"/> page units; null when none.</summary>
    public int? Hit(double x, double y, double tolerance = 0)
    {
        int i = Native.lp_text_hit(Handle, x, y, tolerance);
        return i < 0 ? null : i;
    }

    /// <summary>The word around character <paramref name="index"/>; null when it is not in a word.</summary>
    public (int Index, int Count)? Word(int index)
    {
        int n = Native.lp_text_word(Handle, index, out int first);
        return n > 0 ? (first, n) : null;
    }

    /// <summary>A hand-drawn underline, strike-through or highlight stroke, shaky or crooked, matched to the line of text
    /// it targets and clipped to whole words (or characters); null when it is not drawn along one line, or two lines
    /// could claim it about equally (keep the ink).</summary>
    /// <param name="points">The stroke: x, y pairs in page units.</param>
    /// <param name="options">How to match; null for the defaults.</param>
    public unsafe InkSnap? SnapInk(ReadOnlySpan<float> points, InkSnapOptions? options = null) =>
        InkSnap.Run(points, options, (float* p, int n, ref InkSnapOptionsNative o, ref InkSnapNative s) =>
            Native.lp_snap_ink_text(Handle, p, n, ref o, ref s));

    /// <summary>The characters whose centres lie inside <paramref name="polygon"/> (x, y pairs in page units, closed), as
    /// runs.</summary>
    public unsafe IReadOnlyList<(int Index, int Count)> Lasso(ReadOnlySpan<double> polygon)
    {
        if (polygon.Length % 2 != 0) throw new ArgumentException("The polygon needs x, y pairs.", nameof(polygon));
        fixed (double* p = polygon)
        {
            int n = Native.lp_text_lasso(Handle, p, polygon.Length / 2, null, 0);
            while (true)
            {
                if (n <= 0) return [];
                var buf = new int[2 * n];
                int again;
                fixed (int* o = buf) again = Native.lp_text_lasso(Handle, p, polygon.Length / 2, o, n);
                if (again <= n)
                {
                    var runs = new (int, int)[Math.Max(again, 0)];
                    for (int i = 0; i < runs.Length; ++i) runs[i] = (buf[2 * i], buf[2 * i + 1]);
                    return runs;
                }
                n = again;
            }
        }
    }

    /// <summary>Quads covering the characters [index, index + count): one per line, or one per piece of a line where
    /// right-to-left and left-to-right text mix.</summary>
    public unsafe IReadOnlyList<Quad> Selection(int index, int count)
    {
        int n = Native.lp_text_selection(Handle, index, count, null, 0);
        while (true)
        {
            if (n <= 0) return [];
            var buf = new QuadNative[n];
            int again;
            fixed (QuadNative* p = buf) again = Native.lp_text_selection(Handle, index, count, p, n);
            if (again > n) { n = again; continue; }
            var list = new Quad[again];
            for (int i = 0; i < again; ++i) list[i] = Quad.From(buf[i]);
            return list;
        }
    }

    /// <summary>A font of the page's text, by <see cref="TextChar.Font"/>; null when out of range.</summary>
    public TextFont? Font(int font)
    {
        IntPtr name = Native.lp_text_font(Handle, font, out uint style);
        return name == IntPtr.Zero ? null : new TextFont(Native.Utf8(name) ?? "", (FontStyle)style);
    }

    /// <summary>The next run of characters with marked-content id <paramref name="mcid"/> (<see cref="StructItem.Mcid"/>)
    /// at or after <paramref name="start"/>; null when none.</summary>
    public (int Index, int Count)? FindMarkedContent(int mcid, int start = 0) =>
        Native.lp_text_find_mcid(Handle, mcid, start, out int first, out int count) != 0 ? (first, count) : null;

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
