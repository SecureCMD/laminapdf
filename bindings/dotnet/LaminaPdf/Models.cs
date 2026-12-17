// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;

namespace LaminaPdf;

/// <summary>Facts about a document.</summary>
/// <param name="PageCount">Pages; as the file declares it until <paramref name="PagesComplete"/>.</param>
/// <param name="PagesComplete">The whole page tree has been read (see <see cref="PdfDocument.CompletePages"/>).</param>
/// <param name="Encrypted">The file is encrypted.</param>
/// <param name="Repaired">The cross-reference was rebuilt from a damaged file.</param>
/// <param name="Permissions">The permission bits of an encrypted file; -1 (all) when not encrypted.</param>
/// <param name="PdfVersion">For example 1.7 or 2.0; 0 when the file does not say.</param>
public readonly record struct DocumentInfo(int PageCount, bool PagesComplete, bool Encrypted, bool Repaired, int Permissions,
                                           double PdfVersion);

/// <summary>A page's visible area in page units (1/72 inch, origin at the bottom left) and its rotation.</summary>
public readonly record struct PageBox(double X0, double Y0, double X1, double Y1, int Rotate)
{
    /// <summary>Width before rotation.</summary>
    public double Width => X1 - X0;
    /// <summary>Height before rotation.</summary>
    public double Height => Y1 - Y0;

    internal PageBoxNative ToNative() => new() { size = (uint)System.Runtime.CompilerServices.Unsafe.SizeOf<PageBoxNative>(), x0 = X0, y0 = Y0, x1 = X1, y1 = Y1, rotate = Rotate };
}

/// <summary>An entry of the document's outline (bookmarks).</summary>
/// <param name="Title">Its title.</param>
/// <param name="Depth">0 at the top level.</param>
/// <param name="Parent">Index of the parent entry; -1 at the top level.</param>
/// <param name="Page">The page it goes to, from 0; -1 when it goes elsewhere or nowhere.</param>
/// <param name="Uri">The address it opens, when it is a link to the web.</param>
public sealed record OutlineItem(string Title, int Depth, int Parent, int Page, string? Uri);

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
                                        double Y1, double FontSize, bool Bold, bool Italic, int Table, int Row, int Column);

/// <summary>A character of a page's text.</summary>
/// <param name="CodePoint">The Unicode code point.</param>
/// <param name="Quad">Its corners in page units: (x0, y0) … (x3, y3).</param>
/// <param name="FontSize">In page units.</param>
/// <param name="Line">Its line.</param>
/// <param name="Block">Its block; -1 for a break between blocks.</param>
/// <param name="Synthetic">A space or line break the page lacks.</param>
/// <param name="Invisible">Not painted (an OCR layer, for example).</param>
public readonly record struct TextChar(int CodePoint, double[] Quad, double FontSize, int Line, int Block, bool Synthetic,
                                       bool Invisible);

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
