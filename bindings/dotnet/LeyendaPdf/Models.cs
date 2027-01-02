// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;

namespace LeyendaPdf;

/// <summary>Facts about a document.</summary>
/// <param name="PageCount">Pages; as the file declares it until <paramref name="PagesComplete"/>.</param>
/// <param name="PagesComplete">The whole page tree has been read (see <see cref="PdfDocument.CompletePages"/>).</param>
/// <param name="Encrypted">The file is encrypted.</param>
/// <param name="Repaired">The cross-reference was rebuilt from a damaged file.</param>
/// <param name="Permissions">The permission bits of an encrypted file; -1 (all) when not encrypted.</param>
/// <param name="PdfVersion">For example 1.7 or 2.0; 0 when the file does not say.</param>
public readonly record struct DocumentInfo(int PageCount, bool PagesComplete, bool Encrypted, bool Repaired, int Permissions,
                                           double PdfVersion);

/// <summary>A rectangle in page units (1/72 inch, origin at the bottom left).</summary>
public readonly record struct PageRect(double X0, double Y0, double X1, double Y1)
{
    /// <summary>Width in page units.</summary>
    public double Width => X1 - X0;
    /// <summary>Height in page units.</summary>
    public double Height => Y1 - Y0;
}

/// <summary>Margins beyond a page, in points, as the page is shown (<see cref="PdfDocument.SetPageMargins"/>).</summary>
/// <param name="Left">Left margin.</param>
/// <param name="Top">Top margin.</param>
/// <param name="Right">Right margin.</param>
/// <param name="Bottom">Bottom margin.</param>
public readonly record struct PageMargins(double Left = 0, double Top = 0, double Right = 0, double Bottom = 0)
{
    /// <summary>No margins: the page as it was.</summary>
    public static PageMargins Zero => default;
}

/// <summary>What a new page shows (<see cref="PdfDocument.InsertBlankPages"/>).</summary>
public enum PageTemplate
{
    /// <summary>Nothing.</summary>
    Blank = 0,
    /// <summary>Lines across, from two rules below the top.</summary>
    Lined = 1,
    /// <summary>A square grid, centred.</summary>
    Grid = 2,
    /// <summary>Dots on a square grid, centred.</summary>
    Dotted = 3,
}

/// <summary>How a viewport measures.</summary>
public enum MeasureKind
{
    /// <summary>No measurement: page units.</summary>
    None = 0,
    /// <summary>A scale (drawings, plans).</summary>
    Scale = 1,
    /// <summary>Geographic coordinates (maps); lengths and areas on the Earth's ellipsoid.</summary>
    Geo = 2,
}

/// <summary>
/// A region of a page with its own measurement (<see cref="PdfPage.Viewports"/>). <see cref="Ratio"/>: a scale as the
/// file writes it; <see cref="Units"/>: a scale's coordinate units; <see cref="Crs"/>: a map's coordinate system (WKT
/// or EPSG:n).
/// </summary>
public sealed record PageViewport(int Index, string Name, MeasureKind Kind, PageRect Bounds, string Ratio, string Units,
                                  string LengthUnits, string AreaUnits, string Crs);

/// <summary>
/// A page point in its viewport's measurement (<see cref="PdfPage.MeasurePoint"/>): <see cref="X"/>, <see cref="Y"/>
/// for a scale; <see cref="Latitude"/>, <see cref="Longitude"/> in degrees for a map. <see cref="Viewport"/> -1: none.
/// </summary>
public readonly record struct MeasurePoint(int Viewport, MeasureKind Kind, double X, double Y, double Latitude, double Longitude);

/// <summary>A length or an area (<see cref="PdfPage.MeasureLength"/>, <see cref="PdfPage.MeasureArea"/>); <see cref="Viewport"/> -1: page units.</summary>
public readonly record struct Measurement(int Viewport, MeasureKind Kind, double Value, string Units);

/// <summary>The kinds of point <see cref="PdfPage.Snap"/> finds; flags, to choose the kinds allowed.</summary>
[Flags]
public enum SnapKinds : uint
{
    /// <summary>Nothing.</summary>
    None = 0,
    /// <summary>Where a segment or curve of a path starts or ends.</summary>
    Endpoint = 1,
    /// <summary>Where two paths, or a path and itself, cross or touch.</summary>
    Intersection = 2,
    /// <summary>The middle of a straight segment or of a curve.</summary>
    Midpoint = 4,
    /// <summary>The nearest point on a path.</summary>
    OnPath = 8,
    /// <summary>Every kind.</summary>
    All = 15,
}

/// <summary>A point to snap to (<see cref="PdfPage.Snap"/>), in page units; <see cref="Distance"/> from the point asked about.</summary>
public readonly record struct SnapPoint(SnapKinds Kind, double X, double Y, double Distance);

/// <summary>How <see cref="PdfPage.Diff"/> compares.</summary>
public sealed record DiffOptions
{
    /// <summary>Pixels per page unit compared.</summary>
    public double Resolution { get; init; } = 2;
    /// <summary>1-255: a pixel differs when a channel differs by more.</summary>
    public int Threshold { get; init; } = 32;
    /// <summary>Edges moved by less than a pixel and smoothing are not differences.</summary>
    public bool Antialias { get; init; } = true;
    /// <summary>Page units: differences about this close form one region.</summary>
    public double Merge { get; init; } = 6;
    /// <summary>Regions with fewer differing pixels are left out.</summary>
    public int MinPixels { get; init; } = 3;
    /// <summary>Page units the second page may be moved by, as a whole, to line it up with the first.</summary>
    public double MaxShift { get; init; }
}

/// <summary>What changed in a region; also the values of <see cref="PageDiff.Mask"/>.</summary>
public enum DiffKind
{
    /// <summary>No difference.</summary>
    Same = 0,
    /// <summary>Darker in the first page: drawn there, gone from the second.</summary>
    Removed = 1,
    /// <summary>Darker in the second page.</summary>
    Added = 2,
    /// <summary>A colour changed, or a region with both.</summary>
    Changed = 3,
}

/// <summary>A region that differs, in the first page's units, with the pixels that differ in it.</summary>
public readonly record struct DiffRegion(double X0, double Y0, double X1, double Y1, DiffKind Kind, int Pixels);

/// <summary>Two pages compared as drawn (<see cref="PdfPage.Diff"/>). <see cref="Mask"/> holds
/// <see cref="Width"/> x <see cref="Height"/> <see cref="DiffKind"/> values, rows top to bottom, starting at the first
/// page's crop box corner <see cref="X0"/>, <see cref="Y1"/> (left, top); the second page was moved by
/// <see cref="Dx"/>, <see cref="Dy"/> page units; <see cref="Regions"/> largest first.</summary>
public sealed record PageDiff(int Width, int Height, double Resolution, double X0, double Y1, double Dx, double Dy,
                              long Pixels, IReadOnlyList<DiffRegion> Regions, byte[] Mask);

/// <summary>A region of ink on a page (<see cref="PdfPage.Handwriting"/>).</summary>
/// <param name="Rect">Page units.</param>
/// <param name="Handwritten">Handwritten; false: printed.</param>
/// <param name="Confidence">0.5 to 1.</param>
public readonly record struct WritingRegion(PageRect Rect, bool Handwritten, float Confidence);

/// <summary>A line of text found in an image (<see cref="ImageTextLines"/>).</summary>
/// <param name="Quad">Its ink, the bottom along the lowest descender, turned with the line.</param>
/// <param name="Box">The box of its ink.</param>
/// <param name="Bx0">The baseline's start (<paramref name="Bx0"/>, <paramref name="By0"/>), where the line starts.</param>
/// <param name="By0">The baseline's start.</param>
/// <param name="Bx1">The baseline's end (<paramref name="Bx1"/>, <paramref name="By1"/>), where the line ends.</param>
/// <param name="By1">The baseline's end.</param>
/// <param name="XHeight">Above the baseline.</param>
/// <param name="FirstWord">Its first word in <see cref="ImageTextLines.Words"/>.</param>
/// <param name="WordCount">Its words.</param>
public readonly record struct ImageTextLine(Quad Quad, PageRect Box, double Bx0, double By0, double Bx1, double By1,
                                            double XHeight, int FirstWord, int WordCount);

/// <summary>A word of a line found in an image, with the index of its <paramref name="Line"/> in
/// <see cref="ImageTextLines.Lines"/>.</summary>
public readonly record struct ImageTextWord(Quad Quad, PageRect Box, int Line);

/// <summary>The lines and words of text a page or an image shows, found from their shapes without recognising them
/// (<see cref="PdfPage.ImageTextLines"/>, <see cref="FromGrey"/>): for scanned pages and other images of text.
/// <see cref="Lines"/> top to bottom, then left to right; <see cref="Words"/> line by line, left to right.</summary>
public sealed record ImageTextLines(IReadOnlyList<ImageTextLine> Lines, IReadOnlyList<ImageTextWord> Words)
{
    /// <summary>The lines and words of text in <paramref name="grey"/> pixels (0 black, 255 white),
    /// <paramref name="width"/> x <paramref name="height"/>, rows <paramref name="stride"/> bytes apart, top to bottom.
    /// Coordinates in pixels from the top left, y down; the quads' bottom edge has the larger y.</summary>
    /// <exception cref="LeyendaException">A bad size, or fewer pixels than it needs (<see cref="Status.Argument"/>).</exception>
    public static unsafe ImageTextLines FromGrey(ReadOnlySpan<byte> grey, int width, int height, int stride)
    {
        if (width < 1 || height < 1 || stride < width || (long)stride * (height - 1) + width > grey.Length)
            throw new LeyendaException(Status.Argument, "the pixels are fewer than width, height and stride say");
        IntPtr l;
        fixed (byte* p = grey)
            LeyendaException.Check(Native.lp_grey_lines(p, width, height, (nuint)stride, out l));
        return Read(l);
    }

    /// <summary>Copies out and closes <paramref name="l"/>.</summary>
    internal static ImageTextLines Read(IntPtr l)
    {
        try
        {
            var lines = new ImageTextLine[Native.lp_lines_count(l)];
            for (int i = 0; i < lines.Length; ++i)
            {
                LineNative r = default;
                Native.lp_line_init(ref r);
                LeyendaException.Check(Native.lp_lines_get(l, i, ref r));
                lines[i] = new ImageTextLine(Quad.From(r.quad), new PageRect(r.x0, r.y0, r.x1, r.y1), r.bx0, r.by0, r.bx1,
                                             r.by1, r.x_height, r.first_word, r.words);
            }
            var words = new ImageTextWord[Native.lp_lines_word_count(l)];
            for (int i = 0; i < words.Length; ++i)
            {
                LineWordNative r = default;
                Native.lp_line_word_init(ref r);
                LeyendaException.Check(Native.lp_lines_get_word(l, i, ref r));
                words[i] = new ImageTextWord(Quad.From(r.quad), new PageRect(r.x0, r.y0, r.x1, r.y1), r.line);
            }
            return new ImageTextLines(lines, words);
        }
        finally
        {
            Native.lp_lines_close(l);
        }
    }
}

/// <summary>The kind of object <see cref="PdfPage.ObjectAt"/> finds.</summary>
public enum PageObjectKind
{
    /// <summary>A filled or stroked vector path.</summary>
    Path = 1,
    /// <summary>A run of text.</summary>
    Text = 2,
    /// <summary>An image.</summary>
    Image = 3,
    /// <summary>A smooth shading painted over an area.</summary>
    Shading = 4,
}

/// <summary>
/// What a page shows at a point (<see cref="PdfPage.ObjectAt"/>). Colours are 0xAARRGGBB as drawn (A: opacity);
/// <see cref="LineWidth"/> is in page units (0: the thinnest line the device can draw); <see cref="Layer"/> is the
/// innermost layer the object is in; <see cref="Font"/> the font of text; <see cref="Mcid"/> the marked-content id in
/// the page's content, -1 when none.
/// </summary>
public readonly record struct PageObject(PageObjectKind Kind, bool Filled, bool Stroked, uint FillColor, uint StrokeColor,
                                         double LineWidth, PageRect Bounds, string? Layer, string? Font, int Mcid);

/// <summary>A page's visible area in page units (1/72 inch, origin at the bottom left) and its rotation.</summary>
public readonly record struct PageBox(double X0, double Y0, double X1, double Y1, int Rotate)
{
    /// <summary>Width before rotation.</summary>
    public double Width => X1 - X0;
    /// <summary>Height before rotation.</summary>
    public double Height => Y1 - Y0;

    internal PageBoxNative ToNative()
    {
        PageBoxNative b = default;
        Native.lp_page_box_init(ref b);
        b.x0 = X0;
        b.y0 = Y0;
        b.x1 = X1;
        b.y1 = Y1;
        b.rotate = Rotate;
        return b;
    }

    /// <summary>The matrix { a, b, c, d, e, f } that fits the rotated page to <paramref name="width"/> pixels wide,
    /// magnified <paramref name="zoom"/> times around the centre (1 or less: no magnification). The bitmap's height is
    /// <see cref="FitHeight"/>.</summary>
    public unsafe double[] FitMatrix(int width, double zoom = 0)
    {
        PageBoxNative b = ToNative();
        double* m = stackalloc double[6];
        Native.lp_fit_matrix(ref b, width, zoom, m);
        return [m[0], m[1], m[2], m[3], m[4], m[5]];
    }

    /// <summary>The height in pixels of the rotated page drawn <paramref name="width"/> pixels wide.</summary>
    public int FitHeight(int width)
    {
        PageBoxNative b = ToNative();
        return Native.lp_fit_height(ref b, width);
    }

    /// <summary>The matrix that draws the region <paramref name="x0"/>, <paramref name="y0"/> – <paramref name="x1"/>,
    /// <paramref name="y1"/> (page units) <paramref name="width"/> pixels wide, with the page's rotation, and the bitmap
    /// height for it; null for an empty region.</summary>
    public unsafe (double[] Matrix, int Height)? RegionMatrix(double x0, double y0, double x1, double y1, int width)
    {
        PageBoxNative b = ToNative();
        double* m = stackalloc double[6];
        int h = Native.lp_region_matrix(ref b, x0, y0, x1, y1, width, m);
        return h <= 0 ? null : ([m[0], m[1], m[2], m[3], m[4], m[5]], h);
    }
}

/// <summary>An entry of the document's outline (bookmarks).</summary>
/// <param name="Title">Its title.</param>
/// <param name="Depth">0 at the top level.</param>
/// <param name="Parent">Index of the parent entry; -1 at the top level.</param>
/// <param name="Page">The page it goes to, from 0; -1 when it goes elsewhere or nowhere.</param>
/// <param name="Uri">The address it opens, when it is a link to the web.</param>
public sealed record OutlineItem(string Title, int Depth, int Parent, int Page, string? Uri)
{
    /// <summary>Index of the next sibling; -1 for the last.</summary>
    public int Next { get; init; } = -1;
    /// <summary>Its children, which follow it directly.</summary>
    public int ChildCount { get; init; }
    /// <summary>Shown expanded by default.</summary>
    public bool Open { get; init; }
    /// <summary>Shown in bold.</summary>
    public bool Bold { get; init; }
    /// <summary>Shown in italic.</summary>
    public bool Italic { get; init; }
    /// <summary>Its colour.</summary>
    public RgbColor Color { get; init; }
    /// <summary>What it does.</summary>
    public PdfAction? Action { get; init; }
}

/// <summary>A match of <see cref="PdfDocument.Search"/>.</summary>
/// <param name="Page">The page, from 0.</param>
/// <param name="Index">The first character of the match in the page's text (<see cref="PdfText"/>).</param>
/// <param name="Count">Characters in the match.</param>
/// <param name="Snippet">The text around it, cut at words.</param>
/// <param name="SnippetOffset">Where the match starts in <paramref name="Snippet"/>, in UTF-16 code units.</param>
/// <param name="SnippetLength">Its length in <paramref name="Snippet"/>, in UTF-16 code units.</param>
public sealed record SearchHit(int Page, int Index, int Count, string Snippet, int SnippetOffset, int SnippetLength);

/// <summary>How <see cref="PdfDocument.Chunks"/> cuts the text.</summary>
public enum ChunkMode
{
    /// <summary>One piece per block; a table is one.</summary>
    Blocks = 0,
    /// <summary>One piece per section: from a heading to the next, across pages.</summary>
    Sections = 1,
}

/// <summary>A piece of the document's text.</summary>
/// <param name="Text">Its text.</param>
/// <param name="Headings">The headings it is under, outermost first, joined with " &gt; ".</param>
/// <param name="Kind">In <see cref="ChunkMode.Blocks"/> mode, the block's kind; otherwise null.</param>
/// <param name="Level">The heading level of a heading block or of the section's heading; 0 for none.</param>
/// <param name="FirstPage">The page where it starts, from 0.</param>
/// <param name="FirstChar">Its first character in that page's text.</param>
/// <param name="LastPage">The page where it ends.</param>
/// <param name="EndChar">One past its last character in that page's text.</param>
/// <param name="Continued">A later piece of a section or block cut at the maximum length.</param>
public sealed record Chunk(string Text, string Headings, BlockKind? Kind, int Level, int FirstPage, int FirstChar,
                           int LastPage, int EndChar, bool Continued);

/// <summary>The kind of a block of text.</summary>
public enum BlockKind
{
    /// <summary>Running text.</summary>
    Paragraph = 0,
    /// <summary>A heading, with a level.</summary>
    Heading = 1,
    /// <summary>An item of a list.</summary>
    ListItem = 2,
    /// <summary>A caption of a figure or table.</summary>
    Caption = 3,
    /// <summary>A running header.</summary>
    Header = 4,
    /// <summary>A running footer.</summary>
    Footer = 5,
    /// <summary>A cell of a table.</summary>
    TableCell = 6,
}

/// <summary>A block of a page's text.</summary>
public readonly record struct TextBlock(BlockKind Kind, int Level, int First, int Count, double X0, double Y0, double X1,
                                        double Y1, double FontSize, bool Bold, bool Italic, int Table, int Row, int Column)
{
    /// <summary>In tagged documents, the structure element (<see cref="DocumentStructure.Elements"/>); -1 when none.</summary>
    public int Element { get; init; }
    /// <summary>Most of its lines run right to left.</summary>
    public bool RightToLeft { get; init; }
}

/// <summary>A character of a page's text.</summary>
/// <param name="CodePoint">The Unicode code point.</param>
/// <param name="Quad">Its corners in page units: (x0, y0) … (x3, y3).</param>
/// <param name="FontSize">In page units.</param>
/// <param name="Line">Its line.</param>
/// <param name="Block">Its block; -1 for a break between blocks.</param>
/// <param name="Synthetic">A space or line break the page lacks.</param>
/// <param name="Invisible">Not painted (an OCR layer, for example).</param>
public readonly record struct TextChar(int CodePoint, double[] Quad, double FontSize, int Line, int Block, bool Synthetic,
                                       bool Invisible)
{
    /// <summary>Its font, for <see cref="PdfText.Font"/>; 0 when unknown.</summary>
    public int Font { get; init; }
    /// <summary>Its marked-content id in the page's content (<see cref="StructItem"/>); -1 when none.</summary>
    public int Mcid { get; init; }
}

/// <summary>Options of text searches.</summary>
public sealed record SearchOptions
{
    /// <summary>"a" does not find "A".</summary>
    public bool MatchCase { get; init; }
    /// <summary>"e" does not find "é".</summary>
    public bool MatchDiacritics { get; init; }
    /// <summary>Only whole words.</summary>
    public bool WholeWord { get; init; }

    internal SearchOptionsNative ToNative()
    {
        SearchOptionsNative o = default;
        Native.lp_search_options_init(ref o);
        o.match_case = MatchCase ? 1 : 0;
        o.match_diacritics = MatchDiacritics ? 1 : 0;
        o.whole_word = WholeWord ? 1 : 0;
        return o;
    }
}

/// <summary>A drawn page or region: RGBA pixels, 4 bytes each, rows top to bottom, straight alpha.</summary>
public sealed record RenderedImage(int Width, int Height, byte[] Rgba);

/// <summary>The result of a tool call by an AI agent.</summary>
/// <param name="Text">For the model: JSON, Markdown or a message.</param>
/// <param name="IsError">The text tells the model what was wrong with its call.</param>
/// <param name="Image">An image that goes with the text (region_image); null when there is none.</param>
/// <param name="ImageMimeType">The image's type, "image/png"; null when there is none.</param>
public sealed record ToolResult(string Text, bool IsError, byte[]? Image, string? ImageMimeType);

/// <summary>Four corners of a piece of text or of an area, in page units: bottom-left (X0, Y0), bottom-right
/// (X1, Y1), top-right (X2, Y2), top-left (X3, Y3), rotated with the text.</summary>
public readonly record struct Quad(double X0, double Y0, double X1, double Y1, double X2, double Y2, double X3, double Y3)
{
    internal static Quad From(in QuadNative q) => new(q.x0, q.y0, q.x1, q.y1, q.x2, q.y2, q.x3, q.y3);
}

/// <summary>An RGB colour, each component from 0 to 1.</summary>
public readonly record struct RgbColor(float R, float G, float B);

/// <summary>What a page is loaded for: it selects the annotations drawn (by their flags) and the initial visibility of
/// layers.</summary>
public enum RenderIntent
{
    /// <summary>On screen: annotations without the Hidden and NoView flags.</summary>
    View = 0,
    /// <summary>Printing: annotations with the Print flag and without Hidden.</summary>
    Print = 1,
    /// <summary>Exporting: annotations as for printing; layers as the document sets them for export.</summary>
    Export = 2,
}

/// <summary>Which annotations a loaded page draws. Popups are never drawn.</summary>
public enum AnnotationFilter
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>Every annotation the intent selects.</summary>
    All = 1,
    /// <summary>Only form fields (widget annotations) the intent selects.</summary>
    Forms = 2,
}

/// <summary>The memory layout of the pixels of <see cref="PdfPage.Render(System.Span{byte}, int, int, int, System.ReadOnlySpan{double}, uint, CancelToken?, RenderOptions?, PixelFormat)"/>.</summary>
public enum PixelFormat
{
    /// <summary><see cref="Bgra8Premultiplied"/> on Apple platforms and Windows, else <see cref="Rgba8Premultiplied"/>.</summary>
    Native = 0,
    /// <summary>RGBA, premultiplied alpha.</summary>
    Rgba8Premultiplied = 1,
    /// <summary>BGRA, premultiplied alpha.</summary>
    Bgra8Premultiplied = 2,
    /// <summary>RGBA, straight alpha.</summary>
    Rgba8 = 3,
    /// <summary>BGRA, straight alpha.</summary>
    Bgra8 = 4,
}

/// <summary>Further options of a render.</summary>
public sealed record RenderOptions
{
    /// <summary>The layers shown, in their current state; null for the visibility of the page's intent.</summary>
    public PdfLayers? Layers { get; init; }
    /// <summary>Threads; 0 for the context's default, 1 for the calling thread only.</summary>
    public int Threads { get; init; }
    /// <summary>How lines thinner than a pixel are drawn.</summary>
    public ThinLines ThinLines { get; init; }
    /// <summary>How the page looks. Images keep their colours under <see cref="LeyendaPdf.Look"/> and
    /// <see cref="Paper"/>, except on a page mostly covered by images (a scan) or as <see cref="NightImages"/> says; <see cref="Contrast"/> and <see cref="Levels"/> act on the finished pixels, images
    /// included.</summary>
    public Look Look { get; init; }
    /// <summary>The colour, 0xRRGGBB, that the page's white becomes, every other colour scaled with it; also applied
    /// to the background. 0xFFFFFF for none.</summary>
    public uint Paper { get; init; } = 0xFFFFFF;
    /// <summary>Text drawn darker, 0-100; 0 for as the file says.</summary>
    public int TextDarken { get; init; }
    /// <summary>Contrast raised, 0-100.</summary>
    public int Contrast { get; init; }
    /// <summary>0 for full colour; 2-256 for levels of grey (with <see cref="LeyendaPdf.Look.ColorPanel"/>: per channel, 0
    /// meaning 16).</summary>
    public int Levels { get; init; }
    /// <summary>How colours between <see cref="Levels"/> are drawn.</summary>
    public Dither Dither { get; init; }
    /// <summary>Where the bitmap's top-left pixel lies in the whole page image at this scale: ordered dither and the
    /// colour panel's layer then line up across tiles.</summary>
    public int DitherX { get; init; }
    /// <inheritdoc cref="DitherX"/>
    public int DitherY { get; init; }
    /// <summary>Which images <see cref="LeyendaPdf.Look.Night"/> and <see cref="Paper"/> act on.</summary>
    public NightImages NightImages { get; init; }
    /// <summary>0-100: on a scanned page shown inverted, dark strokes widened by up to one pixel first, so that light
    /// text on the dark page keeps its weight.</summary>
    public int ScanBold { get; init; } = 50;
    /// <summary>The colours converted for this display; null for sRGB.</summary>
    public DisplayProfile? Display { get; init; }
    /// <summary>Whether inks set to overprint mix with those below them, as they do on press.</summary>
    public Overprint Overprint { get; init; }
    /// <summary>Precision or speed in drawing text.</summary>
    public Glyphs Glyphs { get; init; }
    /// <summary>0: no limit. A bitmap of more pixels (width x height) is refused with <see cref="Status.Memory"/>
    /// before anything is drawn: set it when bitmaps are sized from page boxes the caller does not control.</summary>
    public ulong MaxPixels { get; init; }
}

/// <summary>How lines thinner than a pixel are drawn (<see cref="RenderOptions.ThinLines"/>).</summary>
public enum ThinLines
{
    /// <summary>1 pixel wide and opaque, as mainstream viewers draw them.</summary>
    Opaque = 0,
    /// <summary>1 pixel wide with an opacity in proportion to their width: their own ink.</summary>
    Coverage = 1,
    /// <summary>1 pixel wide and opaque, but where many of them pack a region (hatching drawn line by line) they fade
    /// towards their own ink instead of merging into a solid area.</summary>
    Balanced = 2,
}

/// <summary>Precision or speed in drawing text (<see cref="RenderOptions.Glyphs"/>).</summary>
public enum Glyphs
{
    /// <summary>Every glyph drawn at its exact position.</summary>
    Exact = 0,
    /// <summary>Glyph positions rounded to a quarter pixel (up to 1/8 px off), so that a glyph drawn once is reused
    /// wherever it appears again, by this and later renders of the context: faster on text-heavy pages.</summary>
    Fast = 1,
}

/// <summary>When overprint is simulated (<see cref="RenderOptions.Overprint"/>); pages that set no overprint look the
/// same either way.</summary>
public enum Overprint
{
    /// <summary>In PDF/X documents.</summary>
    Auto = 0,
    /// <summary>In every document.</summary>
    On = 1,
    /// <summary>Never.</summary>
    Off = 2,
}

/// <summary>Behaviours of ISO 32000 that are off by default: the strict specification profile, given when a document is
/// opened or set with <see cref="PdfDocument.Strict"/>.</summary>
[Flags]
public enum StrictSpec : uint
{
    /// <summary>None (default).</summary>
    None = 0,
    /// <summary>No effect: text knockout is always followed, so glyphs of one text object painted with transparency do not add up where they overlap.</summary>
    TextKnockout = 1,
    /// <summary>DefaultGray, DefaultRGB and DefaultCMYK in the resources replace the device colour spaces they name, even
    /// with <see cref="CompatSpec.IgnoreDefaultColorSpaces"/> (they do by default).</summary>
    DefaultColorSpaces = 2,
    /// <summary>No effect: Type 3 glyphs are always painted in every text rendering mode but the invisible mode 3, the only one that applies to them.</summary>
    Type3RenderModes = 4,
    /// <summary>Every page is read on a thread with a large stack, rather than only those whose forms, Type 3 glyphs or soft
    /// masks nest past 64 levels.</summary>
    DeepNesting = 8,
    /// <summary>Groups with a nonlinear blend mode over detail finer than a pixel are blended point by point rather
    /// than from each pixel's mean colour: closer to the infinitely fine result, slower. Now the default: the bit applies
    /// it even under <see cref="CompatSpec.PointBlendMean"/>.</summary>
    PointBlend = 16,
    /// <summary>All of them.</summary>
    All = 31,
}

/// <summary>Switches that follow other readers where they part from ISO 32000, given when a document is opened or set
/// with <see cref="PdfDocument.Compat"/>.</summary>
[Flags]
public enum CompatSpec : uint
{
    /// <summary>None (default).</summary>
    None = 0,
    /// <summary>DefaultGray, DefaultRGB and DefaultCMYK are ignored and the device colour spaces used as they are, unless
    /// <see cref="StrictSpec.DefaultColorSpaces"/> is set.</summary>
    IgnoreDefaultColorSpaces = 1,
    /// <summary>Groups with a blend mode that is not linear are blended from each pixel's mean colour rather than point by
    /// point, faster, unless <see cref="StrictSpec.PointBlend"/> is set.</summary>
    PointBlendMean = 2,
    /// <summary>All of them.</summary>
    All = 3,
}

/// <summary>Changes to how a page looks (<see cref="RenderOptions.Look"/>).</summary>
[Flags]
public enum Look
{
    /// <summary>As the file says.</summary>
    None = 0,
    /// <summary>Lightness inverted, hue kept: a dark page with light text.</summary>
    Night = 1,
    /// <summary>A colour e-paper panel: stronger colours, colour at half resolution, levels per channel.</summary>
    ColorPanel = 2,
    /// <summary>Scanned pages as clean black and white: paper evened out, text lines drawn level (the page turned by
    /// up to 8 degrees about its centre: <see cref="PdfPage.ScanSkew"/>), specks removed; other pages unchanged.</summary>
    CleanScan = 4,
}

/// <summary>Which images night mode and the paper tint act on (<see cref="RenderOptions.NightImages"/>).</summary>
public enum NightImages
{
    /// <summary>Scanned pages inverted whole, other images kept.</summary>
    Auto = 0,
    /// <summary>Every image inverted with the page.</summary>
    Invert = 1,
    /// <summary>No image inverted, scanned pages included.</summary>
    Keep = 2,
}

/// <summary>How colours between levels are drawn (<see cref="RenderOptions.Dither"/>).</summary>
public enum Dither
{
    /// <summary>A fixed pattern: the same pixels in every tile.</summary>
    Ordered = 0,
    /// <summary>Error diffusion: smoother, for whole pages.</summary>
    Diffusion = 1,
}

/// <summary>Damage found in a file and worked around (<see cref="PdfDocument.Repairs"/>).</summary>
public enum RepairCode
{
    /// <summary>The cross-reference was rebuilt by scanning the file.</summary>
    XrefRebuilt = 1,
    /// <summary>A cross-reference section, or the pointer to it, is unreadable.</summary>
    XrefDamaged = 2,
    /// <summary>A cross-reference entry does not point to its object.</summary>
    XrefOffset = 3,
    /// <summary>The end of the file is missing.</summary>
    Truncated = 4,
    /// <summary>No trailer: the document catalog was found by scanning.</summary>
    TrailerMissing = 5,
    /// <summary>A reference to an object the file does not contain.</summary>
    ObjectMissing = 6,
    /// <summary>An object whose syntax is broken.</summary>
    ObjectDamaged = 7,
    /// <summary>A stream's length is wrong or missing.</summary>
    StreamLength = 8,
    /// <summary>An object stream that is unreadable or lacks objects it should hold.</summary>
    ObjectStream = 9,
    /// <summary>Page tree nodes unreadable or repeated, or a wrong page count.</summary>
    PageTree = 10,
    /// <summary>Compressed stream data damaged or cut short: decoded up to the damage.</summary>
    StreamData = 11,
    /// <summary>An unusable encryption dictionary, ignored.</summary>
    Encryption = 12,
    /// <summary>An object found more than once while scanning: the last one is used.</summary>
    DuplicateObject = 13,
    /// <summary>A page box ignored (not four numbers with an area), or a crop box outside the media box.</summary>
    PageBox = 14,
}

/// <summary>A kind of damage and the number of places it was found.</summary>
public readonly record struct Repair(RepairCode Code, int Count);

/// <summary>Content of a page that damage in the file kept from being read completely.</summary>
[Flags]
public enum PageProblems
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>Unknown operators or malformed tokens in the page's content.</summary>
    ContentSyntax = 1,
    /// <summary>A font, image, form, graphics state, colour space, pattern or shading the content names is missing.</summary>
    MissingResource = 2,
    /// <summary>Content stream data damaged or cut short.</summary>
    StreamData = 4,
    /// <summary>A content stream of the page is missing.</summary>
    MissingContent = 8,
    /// <summary>An image that cannot be decoded.</summary>
    Image = 16,
    /// <summary>An embedded font that cannot be read: a substitute is used.</summary>
    Font = 32,
}

/// <summary>Content of a page that a limit left out while loading or rendering.</summary>
[Flags]
public enum DroppedContent
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>A mesh too large.</summary>
    MeshSize = 1,
    /// <summary>Too many shadings.</summary>
    ShadingCount = 2,
    /// <summary>A dash pattern too long.</summary>
    DashCount = 4,
    /// <summary>Forms nested too deep.</summary>
    FormDepth = 8,
    /// <summary>Soft masks nested too deep.</summary>
    MaskDepth = 16,
    /// <summary>Patterns nested too deep.</summary>
    PatternDepth = 32,
    /// <summary>Transparency groups nested too deep.</summary>
    GroupDepth = 64,
    /// <summary>Page contents larger than the engine reads for one page: the rest of them.</summary>
    ContentSize = 128,
}

/// <summary>An image a page draws.</summary>
/// <param name="X0">Bounding box in page units.</param>
/// <param name="Y0">Bounding box in page units.</param>
/// <param name="X1">Bounding box in page units.</param>
/// <param name="Y1">Bounding box in page units.</param>
/// <param name="Matrix">The image's unit square to page units: { a, b, c, d, e, f }.</param>
/// <param name="Width">Samples across.</param>
/// <param name="Height">Samples down.</param>
/// <param name="Stencil">A mask painted with a colour.</param>
/// <param name="Mcid">Its marked-content id in the page's content (<see cref="StructItem"/>); -1 when none.</param>
public sealed record PageImage(double X0, double Y0, double X1, double Y1, double[] Matrix, int Width, int Height, bool Stencil,
                               int Mcid);

/// <summary>How a destination shows its page.</summary>
public enum FitKind
{
    /// <summary>No view given: show the page.</summary>
    None = 0,
    /// <summary>Left, top and zoom.</summary>
    Xyz,
    /// <summary>The whole page.</summary>
    Page,
    /// <summary>The page width, top at <see cref="PdfAction.Top"/>.</summary>
    Horizontal,
    /// <summary>The page height, left at <see cref="PdfAction.Left"/>.</summary>
    Vertical,
    /// <summary>The rectangle left, bottom, right, top.</summary>
    Rectangle,
    /// <summary>The bounding box of the page content.</summary>
    Box,
    /// <summary>The width of the bounding box of the page content.</summary>
    BoxHorizontal,
    /// <summary>The height of the bounding box of the page content.</summary>
    BoxVertical,
}

/// <summary>What an action does.</summary>
public enum ActionKind
{
    /// <summary>Nothing.</summary>
    None = 0,
    /// <summary>Goes to a page of this document.</summary>
    GoTo,
    /// <summary>Opens <see cref="PdfAction.Uri"/>.</summary>
    Uri,
    /// <summary>Goes to a page (or the named destination <see cref="PdfAction.Name"/>) of the document <see cref="PdfAction.File"/>.</summary>
    Remote,
    /// <summary>Opens <see cref="PdfAction.File"/>.</summary>
    Launch,
    /// <summary>A named action (<see cref="PdfAction.Name"/>): NextPage, PrevPage, FirstPage, LastPage, …</summary>
    Named,
    /// <summary>A script; not run.</summary>
    JavaScript,
    /// <summary>Another action; <see cref="PdfAction.Name"/> is its type.</summary>
    Other,
}

/// <summary>An action of a link or outline entry, or a destination.</summary>
/// <param name="Kind">What it does.</param>
/// <param name="Page">The page, from 0; -1 when unknown.</param>
/// <param name="Fit">How the page is shown.</param>
/// <param name="Left">Page units; NaN when the view leaves it unchanged.</param>
/// <param name="Top">Page units; NaN when the view leaves it unchanged.</param>
/// <param name="Right">Page units; NaN when the view leaves it unchanged.</param>
/// <param name="Bottom">Page units; NaN when the view leaves it unchanged.</param>
/// <param name="Zoom">NaN when the view leaves it unchanged.</param>
/// <param name="Uri">The address it opens.</param>
/// <param name="File">The file it opens or goes to.</param>
/// <param name="Name">A named destination, named action or action type.</param>
/// <param name="NewWindow">Opens a new window.</param>
public sealed record PdfAction(ActionKind Kind, int Page, FitKind Fit, double Left, double Top, double Right, double Bottom,
                               double Zoom, string? Uri, string? File, string? Name, bool NewWindow)
{
    internal static PdfAction From(in ActionNative a) =>
        new((ActionKind)a.kind, a.page, (FitKind)a.fit, a.left, a.top, a.right, a.bottom, a.zoom, Native.Utf8(a.uri),
            Native.Utf8(a.file), Native.Utf8(a.name), a.new_window != 0);
}

/// <summary>A link annotation of a page.</summary>
/// <param name="X0">Active rectangle in page units.</param>
/// <param name="Y0">Active rectangle in page units.</param>
/// <param name="X1">Active rectangle in page units.</param>
/// <param name="Y1">Active rectangle in page units.</param>
/// <param name="Quads">Quadrilaterals that refine the area; empty when none.</param>
/// <param name="Action">What it does.</param>
public sealed record Link(double X0, double Y0, double X1, double Y1, IReadOnlyList<Quad> Quads, PdfAction Action);

/// <summary>Annotation flags of interest to a reader.</summary>
[Flags]
public enum AnnotationFlags
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>Not shown or printed.</summary>
    Hidden = 2,
    /// <summary>Printed.</summary>
    Print = 4,
    /// <summary>Not shown on screen.</summary>
    NoView = 32,
    /// <summary>Not to be changed by the user.</summary>
    ReadOnly = 64,
    /// <summary>Not to be moved or deleted.</summary>
    Locked = 128,
}

/// <summary>An annotation of a page. Empty strings are "".</summary>
/// <param name="Type">"Text", "Highlight", "Underline", "StrikeOut", "FreeText", "Ink", "Popup", "FileAttachment", "Link", "Widget", …</param>
/// <param name="X0">Rectangle in page units.</param>
/// <param name="Y0">Rectangle in page units.</param>
/// <param name="X1">Rectangle in page units.</param>
/// <param name="Y1">Rectangle in page units.</param>
/// <param name="Contents">The comment text.</param>
/// <param name="Author">Its author.</param>
/// <param name="Subject">Its subject.</param>
/// <param name="Name">Its unique name within the page.</param>
/// <param name="Modified">Date as written: "D:20240131120000+01'00'".</param>
/// <param name="Created">Date as written.</param>
/// <param name="State">A review state set by a reply: "Accepted", "Rejected", "Completed", …</param>
/// <param name="StateModel">"Review" or "Marked".</param>
/// <param name="InReplyTo">Index of the annotation this one replies to; -1 when none.</param>
/// <param name="ReplyIsGroup">Grouped with <paramref name="InReplyTo"/> rather than replying to it.</param>
/// <param name="Popup">Index of its popup annotation; -1 when none.</param>
/// <param name="Parent">For a popup, index of the annotation it shows; -1 otherwise.</param>
/// <param name="Flags">Its flags.</param>
/// <param name="Color">Its colour; null when it has none.</param>
/// <param name="Opacity">From 0 to 1.</param>
/// <param name="Quads">Text markup quadrilaterals.</param>
/// <param name="HasFile">A file attachment: <paramref name="FileName"/>, <paramref name="FileSize"/> and <see cref="PdfAnnotations.FileData"/>.</param>
/// <param name="FileName">The attached file's name.</param>
/// <param name="FileSize">As declared; -1 when not given.</param>
public sealed record Annotation(string Type, double X0, double Y0, double X1, double Y1, string Contents, string Author,
                                string Subject, string Name, string Modified, string Created, string State,
                                string StateModel, int InReplyTo, bool ReplyIsGroup, int Popup, int Parent,
                                AnnotationFlags Flags, RgbColor? Color, float Opacity, IReadOnlyList<Quad> Quads,
                                bool HasFile, string FileName, long FileSize)
{
    /// <summary>The layer (optional content) it is in; "" when none.</summary>
    public string Layer { get; init; } = "";
    /// <summary>The kind <see cref="PdfDocument.SetMarkup"/> takes for it (<see cref="LeyendaPdf.MarkupKind.Tape"/> for
    /// tape, <see cref="LeyendaPdf.MarkupKind.Replace"/> for a caret with struck-out text grouped with it); null for
    /// other annotations.</summary>
    public MarkupKind? MarkupKind { get; init; }
    /// <summary>The words read in an ink annotation (<see cref="PdfDocument.SetInkText"/>).</summary>
    public IReadOnlyList<InkWord> InkWords { get; init; } = [];
    /// <summary>A markup made from ink by <see cref="PdfDocument.SnapInk"/> (<see cref="PdfDocument.UnsnapInk"/> turns it
    /// back).</summary>
    public bool Snapped { get; init; }
}

/// <summary>The tool a stroke was drawn with (<see cref="InkSnapOptions.Tool"/>).</summary>
public enum InkSnapTool
{
    /// <summary>Underlines and strike-throughs.</summary>
    Pen = 0,
    /// <summary>Covers: highlights.</summary>
    Highlighter = 1,
}

/// <summary>How a stroke is matched to text (<see cref="PdfText.SnapInk"/>, <see cref="PdfPage.SnapInkToImageText"/>).</summary>
public sealed record InkSnapOptions
{
    /// <summary>The tool.</summary>
    public InkSnapTool Tool { get; init; }
    /// <summary>The pen's width, page units; a pen as wide as half the letters highlights.</summary>
    public double Width { get; init; } = 1;
    /// <summary>Degrees between the stroke and the line.</summary>
    public double MaxAngle { get; init; } = 10;
    /// <summary>Clip to characters rather than whole words (text only).</summary>
    public bool ByChar { get; init; }

    internal InkSnapOptionsNative ToNative()
    {
        InkSnapOptionsNative o = default;
        Native.lp_ink_snap_options_init(ref o);
        o.tool = (int)Tool;
        o.width = Width;
        o.max_angle = MaxAngle;
        o.by_char = ByChar ? 1 : 0;
        return o;
    }
}

/// <summary>A hand-drawn stroke matched to the line of text it targets, as a text markup
/// (<see cref="PdfDocument.SnapInk"/>).</summary>
/// <param name="Kind"><see cref="MarkupKind.Underline"/>, <see cref="MarkupKind.StrikeOut"/>,
/// <see cref="MarkupKind.Squiggly"/> or <see cref="MarkupKind.Highlight"/>.</param>
/// <param name="First">The first character covered (<see cref="PdfText.SnapInk"/>: a text index) or word
/// (<see cref="PdfPage.SnapInkToImageText"/>).</param>
/// <param name="Count">The characters or words covered.</param>
/// <param name="Quads">One per line, or per piece of a line mixing directions; at most 16.</param>
/// <param name="Margin">How clearly the line won over the next reading, 0 to 1.</param>
public sealed record InkSnap(MarkupKind Kind, int First, int Count, IReadOnlyList<Quad> Quads, double Margin = 1)
{
    internal unsafe delegate Status SnapCall(float* points, int count, ref InkSnapOptionsNative options, ref InkSnapNative snap);

    // Runs a snap call on a stroke; null for kind 0 (keep the ink).
    internal static unsafe InkSnap? Run(ReadOnlySpan<float> points, InkSnapOptions? options, SnapCall call)
    {
        if (points.Length < 2 || points.Length % 2 != 0)
            throw new ArgumentException("A stroke needs x, y pairs.", nameof(points));
        InkSnapOptionsNative o = (options ?? new InkSnapOptions()).ToNative();
        InkSnapNative s = default;
        Native.lp_ink_snap_init(ref s);
        fixed (float* p = points) LeyendaException.Check(call(p, points.Length / 2, ref o, ref s));
        if (s.kind == 0) return null;
        var quads = new Quad[Math.Clamp(s.quad_count, 0, 16)];
        for (int i = 0; i < quads.Length; ++i)
        {
            double* q = s.quads + 8 * i;
            quads[i] = new Quad(q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
        }
        return new InkSnap((MarkupKind)s.kind, s.first, s.count, quads, s.margin);
    }

    internal unsafe InkSnapNative ToNative()
    {
        if (Quads.Count > 16) throw new ArgumentException("At most 16 quads.", nameof(Quads));
        InkSnapNative s = default;
        Native.lp_ink_snap_init(ref s);
        s.kind = (int)Kind;
        s.first = First;
        s.count = Count;
        for (int i = 0; i < Quads.Count; ++i)
        {
            Quad q = Quads[i];
            double* d = s.quads + 8 * i;
            (d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]) = (q.X0, q.Y0, q.X1, q.Y1, q.X2, q.Y2, q.X3, q.Y3);
        }
        s.quad_count = Quads.Count;
        s.margin = Margin;
        return s;
    }
}

/// <summary>A word read in handwriting, and where it lies.</summary>
/// <param name="Text">The word.</param>
/// <param name="Quad">Where it lies, page units, as <see cref="PdfText"/> gives quads.</param>
public sealed record InkWord(string Text, Quad Quad);

/// <summary>A match found by <see cref="PdfAnnotations.Find"/> in the handwritten notes of a page.</summary>
/// <param name="Annotation">The annotation's index in the list.</param>
/// <param name="FirstWord">The first word it covers, an index of the annotation's <see cref="Annotation.InkWords"/>.</param>
/// <param name="WordCount">The words it covers.</param>
/// <param name="Quad">Covering those words.</param>
public readonly record struct InkMatch(int Annotation, int FirstWord, int WordCount, Quad Quad);

/// <summary>A file attached to the document.</summary>
/// <param name="Name">Its file name.</param>
/// <param name="Description">Its description.</param>
/// <param name="MimeType">For example "application/pdf"; "" when not given.</param>
/// <param name="Created">Date as written.</param>
/// <param name="Modified">Date as written.</param>
/// <param name="FileSize">As declared; -1 when not given.</param>
/// <param name="Locked">The file is encrypted and its password has not been given yet.</param>
public sealed record Attachment(string Name, string Description, string MimeType, string Created, string Modified, long FileSize,
                                bool Locked = false);

/// <summary>A layer (optional content group).</summary>
/// <param name="Name">Its name.</param>
/// <param name="Visible">Shown in the current state of the <see cref="PdfLayers"/>.</param>
/// <param name="Locked">The document asks viewers not to let the user change it.</param>
public readonly record struct Layer(string Name, bool Visible, bool Locked);

/// <summary>A row of the layer panel as the document presents it.</summary>
/// <param name="Layer">The layer's index; -1 for a label.</param>
/// <param name="Label">For a label, its text; null for a layer.</param>
/// <param name="Depth">Nesting, 0 at the top.</param>
public readonly record struct LayerRow(int Layer, string? Label, int Depth);

/// <summary>The kind of a font.</summary>
public enum FontType
{
    /// <summary>Not given, or not one listed here.</summary>
    Unknown = 0,
    /// <summary>Type 1, compact (CFF) Type 1 included.</summary>
    Type1,
    /// <summary>Multiple master Type 1.</summary>
    MMType1,
    /// <summary>TrueType.</summary>
    TrueType,
    /// <summary>Glyphs drawn by content streams.</summary>
    Type3,
    /// <summary>Composite, with a missing or unknown descendant font.</summary>
    Type0,
    /// <summary>Composite, CFF-based.</summary>
    CidType0,
    /// <summary>Composite, TrueType-based.</summary>
    CidType2,
    /// <summary>Embedded as an OpenType program.</summary>
    OpenType,
}

/// <summary>A font the document refers to. Empty strings are "".</summary>
/// <param name="Name">Its name without the subset prefix.</param>
/// <param name="Subset">Only the glyphs used are embedded.</param>
/// <param name="Type">Its kind.</param>
/// <param name="Composite">A Type0 font.</param>
/// <param name="Embedded">The font program is in the file.</param>
/// <param name="Substitute">When not embedded, the font it is drawn with; "" when embedded.</param>
/// <param name="SubstituteAvailable">The substitute was found in the context's font folder; when not, the font's text is not drawn.</param>
/// <param name="Encoding">"WinAnsiEncoding", "Identity-H", a CMap name, …; "custom" for one with differences; "" for the font's own.</param>
/// <param name="Page">The first page that refers to it; -1 when only the form's default resources do.</param>
/// <param name="SubstituteInstalled">The substitute is a font installed on the device (its PostScript name).</param>
public sealed record DocumentFont(string Name, bool Subset, FontType Type, bool Composite, bool Embedded, string Substitute,
                                  bool SubstituteAvailable, string Encoding, int Page, bool SubstituteInstalled = false);

/// <summary>The XFA form of a document.</summary>
public enum XfaForm
{
    /// <summary>No XFA form.</summary>
    None = 0,
    /// <summary>XFA together with AcroForm fields: the document is shown and filled through its AcroForm fields.</summary>
    Hybrid = 1,
    /// <summary>Dynamic XFA or XFA without AcroForm fields: the pages hold only what a reader without XFA shows.</summary>
    Only = 2,
}

/// <summary>A report on the document's form and scripts. Scripts are not run: with <paramref name="HasCalculations"/>
/// computed values may be stale, with <paramref name="HasScripts"/> formatting and checks are not applied, with
/// <paramref name="HasDocumentScripts"/> what those scripts do does not happen.</summary>
/// <param name="Xfa">The XFA form.</param>
/// <param name="NeedsRendering">The document asks to be drawn from its XFA form.</param>
/// <param name="HasCalculations">Fields whose values a script computes.</param>
/// <param name="HasScripts">Fields with keystroke, format or validate scripts.</param>
/// <param name="FieldCount">Fields that hold a value.</param>
/// <param name="HasDocumentScripts">Other scripts: document-level, the open action, page, annotation and bookmark actions.</param>
public readonly record struct FormInfo(XfaForm Xfa, bool NeedsRendering, bool HasCalculations, bool HasScripts, int FieldCount,
                                       bool HasDocumentScripts);

/// <summary>The type of a form field.</summary>
public enum FieldType
{
    /// <summary>Unknown.</summary>
    Unknown = 0,
    /// <summary>Text.</summary>
    Text,
    /// <summary>Check box.</summary>
    CheckBox,
    /// <summary>Radio button group.</summary>
    Radio,
    /// <summary>Push button.</summary>
    Button,
    /// <summary>Combo box.</summary>
    Combo,
    /// <summary>List box.</summary>
    List,
    /// <summary>Signature.</summary>
    Signature,
}

/// <summary>Some of the flags of a form field. Other bits may be set.</summary>
[Flags]
public enum FieldFlags
{
    /// <summary>None.</summary>
    None = 0,
    /// <summary>Read only.</summary>
    ReadOnly = 1,
    /// <summary>Required.</summary>
    Required = 2,
    /// <summary>Not exported.</summary>
    NoExport = 4,
    /// <summary>Text on several lines.</summary>
    Multiline = 1 << 12,
    /// <summary>A password.</summary>
    Password = 1 << 13,
    /// <summary>Several choices may be selected.</summary>
    MultiSelect = 1 << 21,
}

/// <summary>A choice of a combo box or list.</summary>
/// <param name="ExportValue">Its value.</param>
/// <param name="Display">The text shown.</param>
public readonly record struct FieldOption(string ExportValue, string Display);

/// <summary>A place where a form field appears.</summary>
/// <param name="Page">The page, from 0; -1 when not found.</param>
/// <param name="X0">Rectangle in page units.</param>
/// <param name="Y0">Rectangle in page units.</param>
/// <param name="X1">Rectangle in page units.</param>
/// <param name="Y1">Rectangle in page units.</param>
/// <param name="OnState">For a check box or radio button, its state name when on.</param>
/// <param name="On">It is on.</param>
public readonly record struct FieldWidget(int Page, double X0, double Y0, double X1, double Y1, string OnState, bool On);

/// <summary>A form field. Empty strings are "".</summary>
/// <param name="Name">Fully qualified, e.g. "applicant.address.city".</param>
/// <param name="Label">The name shown to users.</param>
/// <param name="Type">Its type.</param>
/// <param name="Flags">Its flags.</param>
/// <param name="Value">The first value; for a check box or radio group, the state name of the button that is on ("Off" when none).</param>
/// <param name="Values">All its values (several for a list with more than one selection).</param>
/// <param name="DefaultValue">Its default value.</param>
/// <param name="Options">The choices of a combo box or list.</param>
/// <param name="Widgets">The places it appears.</param>
/// <param name="MaxLength">For text, the longest value; -1 when not limited.</param>
/// <param name="IsSigned">A signature field with a signature.</param>
/// <param name="HasCalculation">A script computes its value; not run.</param>
/// <param name="HasScripts">Keystroke, format or validate scripts; not run.</param>
public sealed record FormField(string Name, string Label, FieldType Type, FieldFlags Flags, string Value,
                               IReadOnlyList<string> Values, string DefaultValue, IReadOnlyList<FieldOption> Options,
                               IReadOnlyList<FieldWidget> Widgets, int MaxLength, bool IsSigned, bool HasCalculation,
                               bool HasScripts);

/// <summary>The kind of a digital signature.</summary>
public enum SignatureKind
{
    /// <summary>An approval signature.</summary>
    Approval = 0,
    /// <summary>A certification signature (DocMDP), which limits what later revisions may change.</summary>
    Certification,
    /// <summary>A usage rights signature (/Perms /UR3), which enables features in some viewers.</summary>
    UsageRights,
    /// <summary>A document time stamp.</summary>
    Timestamp,
}

/// <summary>Where a digital signature was found.</summary>
public enum SignatureSource
{
    /// <summary>A signature field of the form.</summary>
    Field = 0,
    /// <summary>A signature widget on a page that the form does not list.</summary>
    Page,
    /// <summary>Only the catalog's /Perms.</summary>
    Perms,
}

/// <summary>What the revisions after a signed one changed.</summary>
[Flags]
public enum SignatureChanges
{
    /// <summary>Nothing.</summary>
    None = 0,
    /// <summary>Field values, fields added or removed.</summary>
    Form = 1,
    /// <summary>Annotations other than form widgets.</summary>
    Annotations = 2,
    /// <summary>Signature fields, their values and appearances.</summary>
    Signatures = 4,
    /// <summary>Validation data (document security store).</summary>
    Dss = 8,
    /// <summary>Page contents, resources, sizes or the page tree.</summary>
    Content = 16,
    /// <summary>Other changes.</summary>
    Other = 32,
}

/// <summary>Whether the changes after a signature are permitted.</summary>
public enum SignatureVerdict
{
    /// <summary>Nothing changed after it, or it signs no revision.</summary>
    Unchanged = 0,
    /// <summary>Only what its kind, or the document's certification, permits.</summary>
    ChangedAllowed,
    /// <summary>Changes that are not permitted.</summary>
    ChangedNotAllowed,
}

/// <summary>A place where a signature appears.</summary>
/// <param name="Page">The page, from 0; null when not found.</param>
/// <param name="X0">Rectangle in page units.</param>
/// <param name="Y0">Rectangle in page units.</param>
/// <param name="X1">Rectangle in page units.</param>
/// <param name="Y1">Rectangle in page units.</param>
/// <param name="Visible">A non-empty rectangle that is not hidden.</param>
public readonly record struct SignatureWidget(int? Page, double X0, double Y0, double X1, double Y1, bool Visible);

/// <summary>A digital signature, not verified. Empty strings are "".</summary>
/// <param name="Kind">Its kind.</param>
/// <param name="Source">Where it was found.</param>
/// <param name="FieldName">The field's fully qualified name; "" for /Perms.</param>
/// <param name="IsSigned">The field has a signature value.</param>
/// <param name="Signer">/Name, else the common name of the signing certificate.</param>
/// <param name="Time">/M as written, else the CMS signing time as "D:YYYYMMDDHHmmSSZ".</param>
/// <param name="Reason">The reason for signing.</param>
/// <param name="Location">Where it was signed.</param>
/// <param name="Contact">Contact information of the signer.</param>
/// <param name="Filter">The signature handler, e.g. "Adobe.PPKLite".</param>
/// <param name="SubFilter">The signature format, e.g. "adbe.pkcs7.detached" or "ETSI.CAdES.detached".</param>
/// <param name="MdpLevel">For a certification, 1 no changes, 2 form filling and signing, 3 also annotations; 0 otherwise.</param>
/// <param name="Revision">The revision, from 0, that its byte range ends with; null when none.</param>
/// <param name="ByteRangeOk">Two ranges from the start of the file around the /Contents string.</param>
/// <param name="CoversRevision"><paramref name="ByteRangeOk"/> and it ends where a revision ends.</param>
/// <param name="Changes">What later revisions changed.</param>
/// <param name="Verdict">Whether those changes are permitted.</param>
/// <param name="Widgets">The places it appears.</param>
public sealed record Signature(SignatureKind Kind, SignatureSource Source, string FieldName, bool IsSigned, string Signer,
                               string Time, string Reason, string Location, string Contact, string Filter, string SubFilter,
                               int MdpLevel, int? Revision, bool ByteRangeOk, bool CoversRevision, SignatureChanges Changes,
                               SignatureVerdict Verdict, IReadOnlyList<SignatureWidget> Widgets)
{
    /// <summary>The certificates the signature embeds, DER, the signer's first (see <see cref="CertificateInfo"/>).</summary>
    public IReadOnlyList<byte[]> Certificates { get; init; } = [];
    /// <summary>Its CMS holds a signature time-stamp (PAdES B-T).</summary>
    public bool Timestamped { get; init; }
    /// <summary>The bytes its byte range covers still have the digest it signed.</summary>
    public CheckResult Digest { get; init; }
    /// <summary>Its value verifies with the public key of the signer's certificate (RSA PKCS#1 v1.5, RSA-PSS, ECDSA
    /// P-256/P-384/P-521). Whether that certificate is trusted is not checked.</summary>
    public CheckResult Value { get; init; }
    /// <summary>The signing-certificate attribute names that certificate; <see cref="CheckResult.NotDone"/> when the
    /// signature has none.</summary>
    public CheckResult SigningCertificate { get; init; }
}

/// <summary>The outcome of a check of a signature.</summary>
public enum CheckResult
{
    /// <summary>What the check needs is missing, or uses an algorithm not handled.</summary>
    NotDone = 0,
    /// <summary>Passed.</summary>
    Passed = 1,
    /// <summary>Failed.</summary>
    Failed = 2,
}

/// <summary>The digital signatures of a document.</summary>
/// <param name="RevisionCount">Revisions of the document: 1 plus the incremental updates; 0 when they could not be read.</param>
/// <param name="Signatures">Ordered by the revision they sign; unsigned fields come last.</param>
public sealed record SignatureReport(int RevisionCount, IReadOnlyList<Signature> Signatures);

/// <summary>A revision of a document: the file from its start up to the end of the original or of an incremental update.</summary>
/// <param name="Length">Bytes of the file up to the end of the revision.</param>
/// <param name="Objects">Objects the revision writes.</param>
/// <param name="Freed">Objects the revision marks free.</param>
public readonly record struct Revision(ulong Length, int Objects, int Freed);

/// <summary>The kind of a child of a structure element.</summary>
public enum StructItemKind
{
    /// <summary>A child element.</summary>
    Element = 0,
    /// <summary>Marked content: the characters (<see cref="TextChar.Mcid"/>) and images of a page.</summary>
    Content,
    /// <summary>An object, such as an annotation.</summary>
    Object,
}

/// <summary>A child of a structure element.</summary>
/// <param name="Kind">What it is.</param>
/// <param name="Element">For <see cref="StructItemKind.Element"/>, the element's index.</param>
/// <param name="Page">For content and objects, the page; -1 when not known.</param>
/// <param name="Mcid">For content, its marked-content id.</param>
/// <param name="InForm">Content inside a form XObject: not matched by the page's text.</param>
/// <param name="ObjectNumber">For an object, its object number.</param>
public readonly record struct StructItem(StructItemKind Kind, int Element, int Page, int Mcid, bool InForm, uint ObjectNumber);

/// <summary>An element of the logical structure. Strings are "" when absent.</summary>
/// <param name="Type">As in the file ("H1", "P", "Figure" or a custom type).</param>
/// <param name="Role">The standard type it maps to; "" when none.</param>
/// <param name="Title">Its title.</param>
/// <param name="Alt">Alternate description.</param>
/// <param name="ActualText">Replacement text.</param>
/// <param name="Expansion">Of an abbreviation.</param>
/// <param name="Id">Its id.</param>
/// <param name="Lang">Its language, own or inherited.</param>
/// <param name="Parent">Index of the parent element; -1 at the top.</param>
/// <param name="Depth">0 at the top.</param>
/// <param name="Page">-1 when not known.</param>
/// <param name="HasBBox">It has a layout bounding box.</param>
/// <param name="X0">Bounding box in page units.</param>
/// <param name="Y0">Bounding box in page units.</param>
/// <param name="X1">Bounding box in page units.</param>
/// <param name="Y1">Bounding box in page units.</param>
/// <param name="Items">Its children in order.</param>
public sealed record StructElement(string Type, string Role, string Title, string Alt, string ActualText, string Expansion,
                                   string Id, string Lang, int Parent, int Depth, int Page, bool HasBBox, double X0,
                                   double Y0, double X1, double Y1, IReadOnlyList<StructItem> Items);

/// <summary>The logical structure of a tagged document.</summary>
/// <param name="Marked">The document says it is tagged.</param>
/// <param name="Elements">The elements in depth-first order; empty when the document is not tagged.</param>
public sealed record DocumentStructure(bool Marked, IReadOnlyList<StructElement> Elements);

/// <summary>The style of a font of a page's text.</summary>
[Flags]
public enum FontStyle
{
    /// <summary>Regular.</summary>
    None = 0,
    /// <summary>Bold.</summary>
    Bold = 1,
    /// <summary>Italic.</summary>
    Italic = 2,
    /// <summary>Fixed pitch.</summary>
    Monospace = 4,
    /// <summary>Serif.</summary>
    Serif = 8,
}

/// <summary>A font of a page's text (<see cref="TextChar.Font"/>).</summary>
/// <param name="Name">Its name; "" when unknown.</param>
/// <param name="Style">Its style.</param>
public readonly record struct TextFont(string Name, FontStyle Style);

/// <summary>A match of <see cref="PdfDocument.FindAll"/>.</summary>
/// <param name="Page">The page, from 0.</param>
/// <param name="Index">The first character of the match in the page's text.</param>
/// <param name="Count">Characters in the match.</param>
public readonly record struct TextMatch(int Page, int Index, int Count);

/// <summary>Whether a document's file changed since it was opened (<see cref="PdfDocument.FileState"/>).</summary>
public enum FileState
{
    /// <summary>As it was when opened.</summary>
    Unchanged = 0,
    /// <summary>Its size or modification time differs, or another file now has its path.</summary>
    Changed = 1,
    /// <summary>Nothing has its path any more.</summary>
    Missing = 2,
    /// <summary>Opened from memory, a stream or a read callback, or the file cannot be examined.</summary>
    Unknown = 3,
}

/// <summary>How the file asks its pages to be laid out (<see cref="ViewerPreferences.PageLayout"/>).</summary>
public enum PageLayout
{
    /// <summary>The file does not say.</summary>
    Unset = 0,
    /// <summary>One page at a time.</summary>
    SinglePage = 1,
    /// <summary>Pages in one continuous column.</summary>
    OneColumn = 2,
    /// <summary>Continuous, two pages side by side, odd pages on the left.</summary>
    TwoColumnLeft = 3,
    /// <summary>Continuous, two pages side by side, odd pages on the right.</summary>
    TwoColumnRight = 4,
    /// <summary>Two pages at a time, odd pages on the left.</summary>
    TwoPageLeft = 5,
    /// <summary>Two pages at a time, odd pages on the right.</summary>
    TwoPageRight = 6,
}

/// <summary>What the file asks to be shown with its pages (<see cref="ViewerPreferences.PageMode"/>).</summary>
public enum PageMode
{
    /// <summary>The file does not say.</summary>
    Unset = 0,
    /// <summary>No panel open.</summary>
    None = 1,
    /// <summary>The outline (bookmarks) panel open.</summary>
    Outlines = 2,
    /// <summary>The page thumbnails open.</summary>
    Thumbnails = 3,
    /// <summary>Full screen.</summary>
    FullScreen = 4,
    /// <summary>The layers panel open.</summary>
    Layers = 5,
    /// <summary>The attachments panel open.</summary>
    Attachments = 6,
}

/// <summary>How a file asks to be shown at first (<see cref="PdfDocument.ViewerPreferences"/>).</summary>
/// <param name="RightToLeft">Pages are read right to left: spreads and page order.</param>
/// <param name="PageLayout">How pages are laid out.</param>
/// <param name="PageMode">The panel shown with the pages.</param>
/// <param name="DisplayTitle">Show the document's title rather than the file name.</param>
/// <param name="FitWindow">Size the window to the first page.</param>
/// <param name="HideToolbar">Hide the toolbar.</param>
/// <param name="HideMenubar">Hide the menu bar.</param>
/// <param name="HideWindowUI">Hide the window's controls.</param>
public readonly record struct ViewerPreferences(bool RightToLeft, PageLayout PageLayout, PageMode PageMode, bool DisplayTitle,
                                                bool FitWindow, bool HideToolbar, bool HideMenubar, bool HideWindowUI);

/// <summary>How ink is laid over the page (<see cref="InkStyle.Blend"/>).</summary>
public enum InkBlend
{
    /// <summary>Painted over the page, like a pen.</summary>
    Normal = 0,
    /// <summary>Multiplied with the page, like a highlighter: text under it stays readable.</summary>
    Multiply = 1,
}

/// <summary>The look of an ink annotation (<see cref="PdfDocument.AddInk"/>). The defaults draw black, 2 units wide,
/// opaque.</summary>
public sealed record InkStyle
{
    /// <summary>Its colour.</summary>
    public RgbColor Color { get; init; } = new(0, 0, 0);
    /// <summary>Line width in page units; greater than 0.</summary>
    public float Width { get; init; } = 2;
    /// <summary>From 0 to 1.</summary>
    public float Opacity { get; init; } = 1;
    /// <summary>How it is laid over the page.</summary>
    public InkBlend Blend { get; init; } = InkBlend.Normal;

    internal InkStyleNative ToNative()
    {
        InkStyleNative s = default;
        Native.lp_ink_style_init(ref s);
        s.r = Color.R;
        s.g = Color.G;
        s.b = Color.B;
        s.width = Width;
        s.opacity = Opacity;
        s.blend = (int)Blend;
        return s;
    }
}

/// <summary>A line of an ink annotation.</summary>
/// <param name="Points">x, y pairs in page units (the space of <see cref="Annotation"/>'s rectangle); at least one pair.</param>
/// <param name="Widths">One width per point (pen pressure); null for the style's width.</param>
public sealed record InkStroke(ReadOnlyMemory<float> Points, ReadOnlyMemory<float>? Widths = null)
{
    /// <summary>The number of points.</summary>
    public int Count => Points.Length / 2;

    /// <summary>Whether a stroke (x, y pairs) looks like a scribble, drawn back and forth over something, so that the
    /// app can erase what it covers (<see cref="PdfDocument.Erase"/> by stroke along it, with annotations) instead of
    /// adding it.</summary>
    public static unsafe bool IsScribble(ReadOnlySpan<float> points)
    {
        fixed (float* p = points) return Native.lp_stroke_is_scribble(p, points.Length / 2) != 0;
    }
}

/// <summary>How <see cref="PdfDocument.Erase"/> erases.</summary>
public enum EraseMode
{
    /// <summary>The ink strokes the track touches go, whole.</summary>
    Stroke = 0,
    /// <summary>The parts of strokes within the radius of the track go, splitting strokes.</summary>
    Area = 1,
}

/// <summary>What an <see cref="InkShape"/> is.</summary>
public enum InkShapeKind
{
    /// <summary>A line: its two ends, tail first.</summary>
    Line = 1,
    /// <summary>A line with a head drawn at one end (or both).</summary>
    Arrow = 2,
    /// <summary>A rectangle: its 4 corners.</summary>
    Rectangle = 3,
    /// <summary>An ellipse: 32 points around it.</summary>
    Ellipse = 4,
    /// <summary>A closed shape, 3 to 8 corners.</summary>
    Polygon = 5,
    /// <summary>An open shape, 3 to 8 vertices.</summary>
    PolyLine = 6,
}

/// <summary>A shape fitted to hand-drawn ink (<see cref="Fit"/>), to be stored as a markup annotation
/// (<see cref="PdfDocument.AddShape"/>).</summary>
/// <param name="Kind">What it is.</param>
/// <param name="Points">x, y pairs in page units: line ends (tail first), corners or vertices; at most 32 points.</param>
/// <param name="Box">A level rectangle or ellipse: its box; otherwise the points' box.</param>
/// <param name="Level">A rectangle or ellipse with its sides along the page's axes (within 10 degrees).</param>
/// <param name="ArrowStart">A head at the line's start.</param>
/// <param name="ArrowEnd">A head at the line's end.</param>
/// <param name="Error">The mean distance of the ink from the shape, as a fraction of its size.</param>
public sealed record InkShape(InkShapeKind Kind, ReadOnlyMemory<float> Points, PageRect Box, bool Level = false,
                              bool ArrowStart = false, bool ArrowEnd = false, double Error = 0)
{
    /// <summary>The line, arrow, rectangle, ellipse, polygon or polyline strokes draw, by geometric fitting (for
    /// example when the pen is held still at the end of a stroke); null when nothing fits (keep the ink).</summary>
    /// <param name="strokes">The ink.</param>
    /// <param name="tolerance">How far the ink may stray, as a fraction of the shape's size; 0 for the default.</param>
    /// <exception cref="ArgumentException">No strokes, a stroke without points, an odd number of coordinates, or
    /// widths whose count is not the stroke's point count.</exception>
    /// <exception cref="LeyendaException">A point that is not finite or a bad tolerance (<see cref="Status.Argument"/>).</exception>
    public static unsafe InkShape? Fit(IReadOnlyList<InkStroke> strokes, double tolerance = 0)
    {
        PdfDocument.CheckStrokes(strokes);
        ShapeNative s = default;
        Native.lp_shape_init(ref s);
        ShapeNative* sp = &s;
        PdfDocument.WithStrokes(strokes, (p, n) => Native.lp_fit_shape(p, n, tolerance, ref *sp));
        if (s.kind < (int)InkShapeKind.Line || s.kind > (int)InkShapeKind.PolyLine) return null;
        var points = new float[2 * Math.Clamp(s.point_count, 0, 32)];
        for (int i = 0; i < points.Length; ++i) points[i] = s.points[i];
        return new InkShape((InkShapeKind)s.kind, points, new PageRect(s.x0, s.y0, s.x1, s.y1), s.level != 0,
                            s.arrow_start != 0, s.arrow_end != 0, s.error);
    }
}

/// <summary>The kind of a markup annotation (<see cref="Markup"/>).</summary>
public enum MarkupKind
{
    /// <summary>Highlighted text: <see cref="Markup.Quads"/>.</summary>
    Highlight = 1,
    /// <summary>Underlined text: <see cref="Markup.Quads"/>.</summary>
    Underline = 2,
    /// <summary>Struck-out text: <see cref="Markup.Quads"/>.</summary>
    StrikeOut = 3,
    /// <summary>Text underlined with a wavy line: <see cref="Markup.Quads"/>.</summary>
    Squiggly = 4,
    /// <summary>A sticky note: <see cref="Markup.Points"/> holds its icon's top-left corner.</summary>
    Note = 5,
    /// <summary>Text shown on the page: <see cref="Markup.X0"/>…<see cref="Markup.Y1"/>, <see cref="Markup.Text"/>,
    /// <see cref="Markup.FontSize"/>, <see cref="Markup.Intent"/>, <see cref="Markup.Alignment"/>; a callout's line:
    /// <see cref="Markup.Points"/> (its tip, then optionally a knee) and <see cref="Markup.LineStart"/>.</summary>
    FreeText = 6,
    /// <summary>A line: <see cref="Markup.Points"/> holds its two ends.</summary>
    Line = 7,
    /// <summary>A rectangle: <see cref="Markup.X0"/>…<see cref="Markup.Y1"/>.</summary>
    Square = 8,
    /// <summary>The ellipse inscribed in <see cref="Markup.X0"/>…<see cref="Markup.Y1"/>.</summary>
    Circle = 9,
    /// <summary>A closed shape: <see cref="Markup.Points"/> holds its vertices, 3 or more.</summary>
    Polygon = 10,
    /// <summary>An open shape: <see cref="Markup.Points"/> holds its vertices, 2 or more.</summary>
    PolyLine = 11,
    /// <summary>A stamp: <see cref="Markup.X0"/>…<see cref="Markup.Y1"/> and <see cref="Markup.Text"/>.</summary>
    Stamp = 12,
    /// <summary>Text inserted: a caret after the last of <see cref="Markup.Quads"/>; <see cref="Markup.Text"/> is what to
    /// insert.</summary>
    Caret = 13,
    /// <summary>Text replaced: <see cref="Markup.Quads"/> struck out and a caret after them, one annotation for
    /// <see cref="PdfDocument.DeleteAnnotation"/>; <see cref="Markup.Text"/> is the replacement.</summary>
    Replace = 14,
    /// <summary>Tape: an opaque strip of <see cref="Markup.Color"/> over the rectangle;
    /// <see cref="PdfDocument.SetAnnotationHidden"/> lifts it and lays it again.</summary>
    Tape = 15,
}

/// <summary>The icon of a file attachment annotation (<see cref="PdfDocument.AddFileAttachment"/>).</summary>
public enum FileAttachmentIcon
{
    /// <summary>A push pin.</summary>
    PushPin = 0,
    /// <summary>A paperclip.</summary>
    Paperclip = 1,
    /// <summary>A graph.</summary>
    Graph = 2,
    /// <summary>A tag.</summary>
    Tag = 3,
}

/// <summary>What a free text annotation is (<see cref="Markup.Intent"/>).</summary>
public enum FreeTextIntent
{
    /// <summary>A text box.</summary>
    Box = 0,
    /// <summary>Typewriter text.</summary>
    Typewriter = 1,
    /// <summary>A box with a line to a point.</summary>
    Callout = 2,
}

/// <summary>How free text lines up in its box (<see cref="Markup.Alignment"/>).</summary>
public enum FreeTextAlignment
{
    /// <summary>Left.</summary>
    Left = 0,
    /// <summary>Centred.</summary>
    Center = 1,
    /// <summary>Right.</summary>
    Right = 2,
}

/// <summary>How a line or polyline ends (<see cref="Markup.LineStart"/>, <see cref="Markup.LineEnd"/>).</summary>
public enum LineEnding
{
    /// <summary>Plain.</summary>
    None = 0,
    /// <summary>An open arrowhead.</summary>
    OpenArrow = 1,
    /// <summary>A closed arrowhead.</summary>
    ClosedArrow = 2,
    /// <summary>A circle.</summary>
    Circle = 3,
    /// <summary>A square.</summary>
    Square = 4,
}

/// <summary>A markup annotation other than ink, to add or change (<see cref="PdfDocument.AddMarkup"/>,
/// <see cref="PdfDocument.SetMarkup"/>). A new one has the defaults of its kind: its usual colour (yellow highlights and
/// notes, red lines and shapes, black free text), opacity 1, width 1, no fill, no line endings, font size 12, stamp text
/// "Approved".</summary>
public sealed record Markup
{
    /// <summary>A markup annotation of a kind, with that kind's defaults.</summary>
    /// <param name="kind">Its kind.</param>
    public unsafe Markup(MarkupKind kind)
    {
        MarkupNative m = default;
        Native.lp_markup_init(ref m, (int)kind);
        Kind = kind;
        Color = new RgbColor(m.r, m.g, m.b);
        Opacity = m.opacity;
        Width = m.width;
        Fill = m.has_fill != 0 ? new RgbColor(m.fill_r, m.fill_g, m.fill_b) : null;
        LineStart = (LineEnding)m.line_start;
        LineEnd = (LineEnding)m.line_end;
        FontSize = m.font_size;
        Text = m.text == null ? null : Native.Utf8(m.text);
        Intent = (FreeTextIntent)m.intent;
        Alignment = (FreeTextAlignment)m.align;
    }

    /// <summary>The standard stamp names (ISO 32000-2), "Approved" first.</summary>
    public static unsafe IReadOnlyList<string> StandardStamps
    {
        get
        {
            var names = new List<string>();
            for (byte* n; (n = Native.lp_standard_stamp(names.Count)) != null;) names.Add(Native.Utf8(n));
            return names;
        }
    }

    /// <summary>A stamp for a standard name (or its label, "Not Approved"), with its label and usual colour; for any
    /// other name a stamp showing that text. A second line of <see cref="Text"/> (who, when) shows smaller under the
    /// first.</summary>
    /// <param name="name">A standard name or label, or the text to show.</param>
    public static unsafe Markup Stamp(string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        byte[] z = System.Text.Encoding.UTF8.GetBytes(name + "\0");
        MarkupNative m = default;
        fixed (byte* p = z)
        {
            Native.lp_markup_init_stamp(ref m, p);
            return new Markup(MarkupKind.Stamp) { Text = Native.Utf8(m.text), Color = new RgbColor(m.r, m.g, m.b) };
        }
    }

    /// <summary>Its kind.</summary>
    public MarkupKind Kind { get; }
    /// <summary>Text markup: the text's quads, as <see cref="PdfText.Selection"/> gives them.</summary>
    public IReadOnlyList<Quad> Quads { get; init; } = [];
    /// <summary>x, y pairs in page units: a note's corner, a line's ends, a polygon's or polyline's vertices.</summary>
    public ReadOnlyMemory<float> Points { get; init; }
    /// <summary>Rectangle in page units: free text, squares, circles, stamps.</summary>
    public double X0 { get; init; }
    /// <summary>Rectangle in page units.</summary>
    public double Y0 { get; init; }
    /// <summary>Rectangle in page units.</summary>
    public double X1 { get; init; }
    /// <summary>Rectangle in page units.</summary>
    public double Y1 { get; init; }
    /// <summary>The colour of the mark, the line or border, or the text.</summary>
    public RgbColor Color { get; init; }
    /// <summary>From 0 to 1.</summary>
    public float Opacity { get; init; }
    /// <summary>Width of lines and borders in page units; 0 for no border on free text and stamps.</summary>
    public float Width { get; init; }
    /// <summary>The fill of shapes, closed line endings and free text; null for none.</summary>
    public RgbColor? Fill { get; init; }
    /// <summary>How a line or polyline starts.</summary>
    public LineEnding LineStart { get; init; }
    /// <summary>How a line or polyline ends.</summary>
    public LineEnding LineEnd { get; init; }
    /// <summary>Free text: the font size in page units.</summary>
    public float FontSize { get; init; }
    /// <summary>Free text and stamps: the text shown (drawn in Helvetica; characters outside Windows-1252 as '?');
    /// carets and replaced text: the text to put in.</summary>
    public string? Text { get; init; }
    /// <summary>Free text: a box, typewriter text or a callout.</summary>
    public FreeTextIntent Intent { get; init; }
    /// <summary>Free text: how its lines line up.</summary>
    public FreeTextAlignment Alignment { get; init; }
    /// <summary>The comment; null for none.</summary>
    public string? Contents { get; init; }
    /// <summary>Its author; null for none.</summary>
    public string? Author { get; init; }
}

/// <summary>The picture of an image stamp (<see cref="PdfDocument.AddImageStamp"/>).</summary>
public abstract record StampImage
{
    private StampImage() { }

    /// <summary>R G B A bytes (straight alpha); transparent pixels show the page (stickers).</summary>
    /// <param name="Pixels">The pixels, rows <paramref name="Stride"/> bytes apart.</param>
    /// <param name="Width">Pixels across, 1 to 16384.</param>
    /// <param name="Height">Pixels down, 1 to 16384.</param>
    /// <param name="Stride">Bytes from one row to the next, 4 × <paramref name="Width"/> or more.</param>
    public sealed record Rgba(ReadOnlyMemory<byte> Pixels, int Width, int Height, int Stride) : StampImage;

    /// <summary>A JPEG file (grey, RGB or CMYK), kept as it is.</summary>
    /// <param name="Bytes">The file.</param>
    public sealed record Jpeg(ReadOnlyMemory<byte> Bytes) : StampImage;
}

/// <summary>What an outline item shows and where it goes, for <see cref="PdfDocument.AddOutlineItem"/> and
/// <see cref="PdfDocument.SetOutlineItem"/>.</summary>
/// <param name="Title">Required when adding; null leaves it unchanged when setting.</param>
/// <param name="Page">The page it goes to, from 0; null: none when adding, unchanged when setting.</param>
/// <param name="Top">The page height shown at the top of the window, page units; null: the whole page fits.</param>
/// <param name="Open">Its children shown by default.</param>
/// <param name="Bold">Bold title.</param>
/// <param name="Italic">Italic title.</param>
/// <param name="Color">Null: black.</param>
public sealed record OutlineItemEdit(string? Title = null, int? Page = null, double? Top = null, bool Open = false,
    bool Bold = false, bool Italic = false, RgbColor? Color = null);

/// <summary>What <see cref="PdfDocument.ImportXfdf"/> did.</summary>
/// <param name="AnnotationsAdded">New annotations.</param>
/// <param name="AnnotationsReplaced">Annotations of the same name on the same page, replaced.</param>
/// <param name="AnnotationsSkipped">Of a kind not imported, on a page the document does not have, or not drawable.</param>
/// <param name="FieldsSet">Fields set.</param>
/// <param name="FieldsSkipped">Not in the form, or a value the field does not take.</param>
/// <param name="SameDocument">Whether the XFDF names this document (by its file identifier); null when unknown.</param>
public sealed record XfdfImportReport(int AnnotationsAdded, int AnnotationsReplaced, int AnnotationsSkipped, int FieldsSet,
    int FieldsSkipped, bool? SameDocument);
