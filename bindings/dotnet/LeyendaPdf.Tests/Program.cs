// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using LeyendaPdf;

int failures = 0, checks = 0;

void Check(bool ok, string what = "", [CallerLineNumber] int line = 0, [CallerArgumentExpression(nameof(ok))] string expr = "")
{
    ++checks;
    if (ok) return;
    ++failures;
    Console.Error.WriteLine($"Program.cs:{line}: failed: {expr} {what}");
}

T? Throws<T>(Action a, [CallerLineNumber] int line = 0) where T : Exception
{
    ++checks;
    try
    {
        a();
    }
    catch (T e)
    {
        return e;
    }
    catch (Exception e)
    {
        ++failures;
        Console.Error.WriteLine($"Program.cs:{line}: threw {e.GetType().Name} instead of {typeof(T).Name}: {e.Message}");
        return null;
    }
    ++failures;
    Console.Error.WriteLine($"Program.cs:{line}: did not throw {typeof(T).Name}");
    return null;
}

// Two pages of text, a highlight with a reply, an outline entry, a title and page labels.
static byte[] BuildPdf()
{
    string Stream(string data) => Strm("", data);
    return Build([
        "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /PageLabels << /Nums [0 << /S /r >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources << /Font << /F1 7 0 R >> >> /Annots [11 0 R 12 0 R] >>",
        Stream("BT /F1 20 Tf 20 160 Td (Widgets) Tj ET BT /F1 10 Tf 20 120 Td (The widget turns the crank.) Tj ET " +
               "0 0 1 rg 200 20 80 40 re f"),
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Rotate 90 /Contents 6 0 R /Resources << /Font << /F1 7 0 R >> >> >>",
        Stream("BT /F1 20 Tf 20 160 Td (Gears) Tj ET BT /F1 10 Tf 20 120 Td (Gears mesh with the widget.) Tj ET"),
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        "<< /Title (Tool test) /Author (Leyenda) >>",
        "<< /Type /Outlines /First 10 0 R /Last 10 0 R /Count 1 >>",
        "<< /Title (Gears) /Parent 9 0 R /Dest [5 0 R /Fit] >>",
        "<< /Type /Annot /Subtype /Highlight /Rect [112 115 139 132] /QuadPoints [112 132 139 132 112 115 139 115] /Contents (Check this) /T (Ana) >>",
        "<< /Type /Annot /Subtype /Text /Rect [10 10 20 20] /IRT 11 0 R /Contents (Done) /T (Ben) >>",
    ], "/Info 8 0 R");
}

byte[] pdf = BuildPdf();
string tmp = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-{Environment.ProcessId}.pdf");
File.WriteAllBytes(tmp, pdf);

// every struct passed to the library has the library's size
List<string> layouts = Native.LayoutMismatches();
Check(layouts.Count == 0, string.Join(", ", layouts));

Check(Leyenda.Version >> 16 == 0 && Leyenda.VersionString.StartsWith("0."), Leyenda.VersionString);

using var ctx = new LeyendaContext(threads: 2);
using (var fromFile = PdfDocument.Open(ctx, tmp))
using (var doc = PdfDocument.Open(ctx, pdf))
{
    // document
    DocumentInfo info = doc.Info;
    Check(info.PageCount == 2 && !info.Encrypted && !info.Repaired && info.Permissions == -1 && info.PdfVersion == 1.7, info.ToString());
    doc.CompletePages();
    Check(doc.PageCount == 2 && doc.Info.PagesComplete);
    Check(doc.Fingerprint.Length == 64 && doc.Fingerprint == fromFile.Fingerprint);
    Check(doc.Metadata("Title") == "Tool test" && doc.Metadata("Author") == "Leyenda" && doc.Metadata("Nope") is null);
    Check(doc.Xmp is null);
    Check(doc.PageLabel(0) == "i" && doc.PageLabel(1) == "ii");
    PageBox box = doc.PageBox(1);
    Check(box.Width == 300 && box.Height == 200 && box.Rotate == 90);
    Check(doc.PageBox(0).FitMatrix(300).SequenceEqual([1.0, 0, 0, -1, 0, 200]) && doc.PageBox(0).FitHeight(150) == 100);
    Check(box.FitHeight(100) == 150 && doc.PageBox(0).RegionMatrix(200, 20, 280, 60, 80) is { Height: 40 });
    Check(doc.PageBox(0).RegionMatrix(10, 10, 10, 10, 50) is null);
    Throws<LeyendaException>(() => doc.PageBox(5));
    var outline = doc.Outline();
    Check(outline.Count == 1 && outline[0] is { Title: "Gears", Depth: 0, Parent: -1, Page: 1, Uri: null, Next: -1, ChildCount: 0 });
    Check(outline[0].Action is { Kind: ActionKind.GoTo, Page: 1, Fit: FitKind.Page });
    Check(doc.PageFromLabel("ii") == 1 && doc.PageFromLabel("vii") is null);

    // the strict specification profile: none by default, given on open, set on the document
    Check(doc.Strict == StrictSpec.None);
    doc.Strict = StrictSpec.TextKnockout | StrictSpec.DeepNesting;
    Check(doc.Strict == (StrictSpec.TextKnockout | StrictSpec.DeepNesting));
    Throws<LeyendaException>(() => doc.Strict = (StrictSpec)32);
    doc.Strict = StrictSpec.PointBlend;
    Check(doc.Strict == StrictSpec.PointBlend);
    doc.Strict = StrictSpec.TextKnockout | StrictSpec.DeepNesting;
    Check(doc.Strict == (StrictSpec.TextKnockout | StrictSpec.DeepNesting));
    doc.Strict = StrictSpec.None;
    using (var strict = PdfDocument.Open(ctx, pdf, strict: StrictSpec.All))
        Check(strict.Strict == StrictSpec.All);

    // the compatibility switches: none by default, given on open, set on the document
    Check(doc.Compat == CompatSpec.None);
    doc.Compat = CompatSpec.IgnoreDefaultColorSpaces;
    Check(doc.Compat == CompatSpec.IgnoreDefaultColorSpaces);
    Throws<LeyendaException>(() => doc.Compat = (CompatSpec)2);
    Check(doc.Compat == CompatSpec.IgnoreDefaultColorSpaces);
    doc.Compat = CompatSpec.None;
    using (var compat = PdfDocument.Open(ctx, pdf, compat: CompatSpec.All))
        Check(compat.Compat == CompatSpec.All && compat.Strict == StrictSpec.None);
    Throws<LeyendaException>(() => PdfDocument.Open(ctx, pdf, compat: (CompatSpec)2).Dispose());

    // pages and rendering
    using (PdfPage page = doc.LoadPage(0))
    {
        Check(page.Index == 0 && page.Box == new PageBox(0, 0, 300, 200, 0));
        RenderedImage img = page.Render(300);
        Check(img.Width == 300 && img.Height == 200 && img.Rgba.Length == 300 * 200 * 4);
        // the blue rectangle at x 200-280, y 20-60 (page units) is at pixels x 200-280, y 140-180
        int at = (160 * 300 + 240) * 4;
        Check(img.Rgba[at] == 0 && img.Rgba[at + 1] == 0 && img.Rgba[at + 2] == 255 && img.Rgba[at + 3] == 255);
        Check(img.Rgba[0] == 255 && img.Rgba[1] == 255 && img.Rgba[2] == 255);
        RenderedImage region = page.RenderRegion(200, 20, 280, 60, 80);
        Check(region.Width == 80 && region.Height == 40 && region.Rgba.Skip(20 * 80 * 4).Take(4).SequenceEqual(new byte[] { 0, 0, 255, 255 }));
        Throws<ArgumentException>(() => page.RenderRegion(10, 10, 10, 10, 50));
        var buf = new byte[100 * 4 * 50];
        page.Render(buf, 100, 50, 400, [1, 0, 0, -1, -200, 60]);  // page x 200-300, y 10-60
        Check(buf[(25 * 100 + 40) * 4 + 2] == 255 && buf[(25 * 100 + 40) * 4] == 0);
        Throws<ArgumentException>(() => page.Render(new byte[10], 100, 50, 400, [1, 0, 0, -1, 0, 0]));
        Throws<ArgumentException>(() => page.Render(buf, 100, 50, 400, [1, 0]));
        // a bitmap of more pixels than MaxPixels is refused; at the limit it is drawn
        Check(Throws<LeyendaException>(() => page.Render(300, options: new RenderOptions { MaxPixels = 300 * 200 - 1 }))?.Status == Status.Memory);
        Check(page.Render(300, options: new RenderOptions { MaxPixels = 300 * 200 }).Width == 300);
        // into caller memory, the library itself refuses it
        Check(Throws<LeyendaException>(() => page.Render(buf, 100, 50, 400, [1, 0, 0, -1, -200, 60],
                                                         options: new RenderOptions { MaxPixels = 100 * 50 - 1 }))?.Status == Status.Memory);

        // text
        using PdfText text = page.Text();
        string all = text.ToString();
        Check(all.Contains("Widgets") && all.Contains("The widget turns the crank."), all);
        Check(text.Count == all.Length);
        Check(text.Markdown().StartsWith("# Widgets"), text.Markdown());
        Check(text.Json().Contains("\"heading\""));
        var blocks = text.Blocks();
        Check(blocks.Count == 2 && blocks[0].Kind == BlockKind.Heading && blocks[0].Level == 1 && blocks[1].Kind == BlockKind.Paragraph);
        Check(text.Range(blocks[1].First, blocks[1].Count) == "The widget turns the crank.");
        Check(text.Plain(blocks[1].First, blocks[1].Count) == "The widget turns the crank.");
        var hit = text.Find("CRANK");
        Check(hit is { Count: 5 } && text.Range(hit.Value.Index, 5) == "crank");
        Check(text.Find("CRANK", new SearchOptions { MatchCase = true }) is null);
        Check(text.Find("widget", null, hit!.Value.Index) is null);
        var (snip, off, len) = text.Snippet(hit.Value.Index, hit.Value.Count, 10);
        Check(snip.Substring(off, len) == "crank", snip);
        TextChar ch = text.Char(hit.Value.Index);
        Check(ch.CodePoint == 'c' && ch.FontSize == 10 && ch.Quad.Length == 8 && !ch.Synthetic && !ch.Invisible);
        Throws<LeyendaException>(() => text.Char(100000));
    }
    using (PdfPage bare = doc.LoadPage(1, annotations: AnnotationFilter.None, text: false))
    {
        Check(bare.Render(100).Height == 150);  // rotated 90°: 200 x 300
        Check(Throws<LeyendaException>(() => bare.Text())?.Status == Status.Unsupported);
    }
    Check(Throws<LeyendaException>(() => doc.LoadPage(2))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.LoadPage(-1))?.Status == Status.Argument);

    // search and chunks
    var hits = doc.Search("widget");
    Check(hits.Count == 3 && hits[2].Page == 1, string.Join("; ", hits));
    Check(hits.All(h => h.Snippet.Substring(h.SnippetOffset, h.SnippetLength).Equals("widget", StringComparison.OrdinalIgnoreCase)));
    Check(doc.Search("widget", new SearchOptions { WholeWord = true, MatchCase = true }).Count == 2);
    Check(doc.Search("widget", first: 1).Count == 1 && doc.Search("widget", maxResults: 1).Count == 1);
    Check(doc.Search("nothing like it").Count == 0);
    var matches = doc.FindAll("widget");
    Check(matches.Count == 3 && matches.Zip(hits).All(p => p.First == new TextMatch(p.Second.Page, p.Second.Index, p.Second.Count)));
    Check(doc.FindAll("widget", maxResults: 2).Count == 2 && doc.FindAll("widget", first: 1, last: 1).Count == 1);
    var sections = doc.Chunks();
    Check(sections.Count == 2 && sections[1].Text.StartsWith("# Gears") && sections[1].FirstPage == 1 && sections[1].Kind is null);
    var blocksChunks = doc.Chunks(ChunkMode.Blocks, markdown: false);
    Check(blocksChunks.Count == 4 && blocksChunks[0].Kind == BlockKind.Heading && blocksChunks[1].Headings == "Widgets",
          string.Join(" | ", blocksChunks));
    Check(doc.Chunks(maxChunks: 1).Count == 1);

    // tools for AI agents
    string tools = Leyenda.ToolsJson;
    Check(tools.StartsWith("[{\"name\":\"document_info\"") && tools.Contains("\"region_image\""));
    ToolResult r = doc.CallTool("document_info");
    Check(!r.IsError && r.Text.Contains("\"pages\":2") && r.Image is null && r.ImageMimeType is null);
    r = doc.CallTool("region_image", "{\"page\":1,\"width\":64}");
    Check(!r.IsError && r.ImageMimeType == "image/png" && r.Image is { Length: > 8 } && r.Image[1] == (byte)'P' && r.Image[2] == (byte)'N');
    r = doc.CallTool("annotations");
    Check(r.Text.Contains("\"author\":\"Ana\"") && r.Text.Contains("\"text\":\"crank"), r.Text);
    r = doc.CallTool("page_text", "{\"page\":9}");
    Check(r.IsError && r.Text.Contains("from 1 to 2"));
    Check(Throws<LeyendaException>(() => doc.CallTool("no_such_tool"))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.CallTool("outline", "[1]"))?.Status == Status.Argument);

    // cancellation
    using (var cancel = new CancelToken())
    {
        cancel.Fire();
        Throws<OperationCanceledLeyendaException>(() => doc.Search("widget", cancel: cancel));
        Throws<OperationCanceledLeyendaException>(() => doc.FindAll("widget", cancel: cancel));
        Throws<OperationCanceledLeyendaException>(() => doc.Fonts(cancel));
        Throws<OperationCanceledLeyendaException>(() => doc.CallTool("region_image", "{\"page\":1}", cancel));
        using (PdfPage p = doc.LoadPage(0))
            Throws<OperationCanceledLeyendaException>(() => p.Render(200, cancel: cancel));
        cancel.Reset();
        Check(doc.Search("widget", cancel: cancel).Count == 3);
    }

    // several threads on one document
    string want = doc.CallTool("page_text", "{\"page\":1,\"last_page\":2}").Text;
    int bad = 0;
    Parallel.For(0, 64, new ParallelOptions { MaxDegreeOfParallelism = 8 }, i =>
    {
        bool ok;
        if (i % 2 == 0)
        {
            ok = doc.CallTool("page_text", "{\"page\":1,\"last_page\":2}").Text == want;
        }
        else
        {
            using PdfPage p = doc.LoadPage(i % 4 == 1 ? 0 : 1);
            ok = p.Render(64).Width == 64 && p.Text().Count > 0;
        }
        if (!ok) System.Threading.Interlocked.Increment(ref bad);
    });
    Check(bad == 0);
}

// ---- other ways to open a document
using (var ms = new MemoryStream(pdf))
{
    using (var fromStream = PdfDocument.Open(ctx, ms))
        Check(fromStream.PageCount == 2 && fromStream.Fingerprint == PdfDocument.Open(ctx, pdf).Fingerprint);
    Check(!ms.CanRead);  // disposed with the document
}
using (var ms = new MemoryStream(pdf))
{
    using (var fromStream = PdfDocument.Open(ctx, ms, leaveOpen: true))
        Check(fromStream.Metadata("Title") == "Tool test");
    Check(ms.CanRead);
}
using (var bad = new MemoryStream("not a pdf"u8.ToArray()))
{
    Check(Throws<LeyendaException>(() => PdfDocument.Open(ctx, bad))?.Status == Status.Format);
    Check(!bad.CanRead);  // released when opening fails
}
Throws<ArgumentException>(() => PdfDocument.Open(ctx, new UnseekableStream(pdf)));
using (var viaDelegate = PdfDocument.Open(ctx, pdf.Length, (offset, dst) =>
       {
           int n = (int)Math.Min(dst.Length, pdf.Length - offset);
           pdf.AsSpan((int)offset, n).CopyTo(dst);
           return n;
       }))
    Check(viaDelegate.PageCount == 2);
Check(Throws<LeyendaException>(() => PdfDocument.Open(ctx, pdf.Length, (_, _) => throw new IOException("gone"))) is not null);
using (var handle = File.OpenHandle(tmp))
{
    using (var viaHandle = PdfDocument.Open(ctx, handle))
        Check(viaHandle.PageCount == 2);
    Check(!handle.IsClosed);
}
if (!OperatingSystem.IsWindows())
    Check(Throws<LeyendaException>(() => PdfDocument.OpenFileDescriptor(ctx, -1)) is not null);
else
    Check(Throws<LeyendaException>(() => PdfDocument.OpenFileDescriptor(ctx, 0))?.Status == Status.Unsupported);

// ---- links, named destinations, page labels, outline
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /Dests 14 0 R /Names << /Dests 15 0 R >> /PageLabels 18 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Annots [20 0 R 21 0 R 22 0 R 23 0 R 24 0 R] >>",
        Strm("", ""),
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 6 0 R >>",
        Strm("", ""),
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 8 0 R >>",
        Strm("", ""),
        "<< /Type /Outlines /First 10 0 R /Last 12 0 R /Count 3 >>",
        "<< /Title (Chapter 1) /Parent 9 0 R /Dest [5 0 R /XYZ 10 700 0] /Next 12 0 R /First 11 0 R /Last 11 0 R /Count 1 /F 2 /C [1 0 0] >>",
        "<< /Title <FEFF0043006100700020004100F1> /Parent 10 0 R /A << /S /GoTo /D (sec2) >> >>",
        "<< /Title (Appendix) /Parent 9 0 R /A << /S /URI /URI (https://example.com/a) >> /Next 13 0 R /Count -2 >>",
        "<< /Title (Named) /Parent 9 0 R /A << /S /Named /N /NextPage >> >>",
        "<< /intro [7 0 R /Fit] >>",
        "<< /Kids [16 0 R 17 0 R] >>",
        "<< /Limits [(a) (m)] /Names [(alpha) [3 0 R /FitH 500] (beta) [5 0 R /FitR 1 2 3 4]] >>",
        "<< /Limits [(n) (z)] /Names [(sec2) << /D [5 0 R /XYZ null 400 2] >>] >>",
        "<< /Nums [0 << /S /r >> 2 << /S /D /P (A-) /St 3 >>] >>",
        "null",
        "<< /Type /Annot /Subtype /Link /Rect [100 100 50 50] /Dest /intro >>",
        "<< /Type /Annot /Subtype /Link /Rect [0 0 10 10] /A << /S /GoToR /F (other.pdf) /D [4 /Fit] /NewWindow true >> >>",
        "<< /Type /Annot /Subtype /Link /Rect [200 200 300 220] /QuadPoints [200 220 300 220 200 200 300 200] /A << /S /URI /URI (http://x.y) >> >>",
        "<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] /Dest (beta) >>",
        "<< /Type /Annot /Subtype /Text /Rect [0 0 5 5] >>",
    ]));
    var outline = doc.Outline();
    Check(outline.Count == 4 && outline[0] is { Title: "Chapter 1", Next: 2, ChildCount: 1, Open: true, Bold: true, Italic: false });
    Check(outline[0].Color == new RgbColor(1, 0, 0) && outline[0].Action is { Kind: ActionKind.GoTo, Page: 1, Fit: FitKind.Xyz, Left: 10, Top: 700 });
    Check(double.IsNaN(outline[0].Action!.Zoom));
    Check(outline[1] is { Title: "Cap Añ", Depth: 1, Parent: 0, Page: 1 } && outline[1].Action!.Zoom == 2);
    Check(outline[2] is { Uri: "https://example.com/a", Open: false } && outline[2].Action!.Kind == ActionKind.Uri);
    Check(outline[3].Action is { Kind: ActionKind.Named, Name: "NextPage" });

    using (PdfPage page = doc.LoadPage(0))
    using (PdfLinks links = page.Links())
    {
        page.Dispose();  // the links outlive the page
        Check(links.Count == 4);
        Check(links[0] is { X0: 50, Y0: 50, X1: 100, Y1: 100 } && links[0].Quads.Count == 0);
        Check(links[0].Action is { Kind: ActionKind.GoTo, Page: 2, Fit: FitKind.Page });
        Check(links[1].Action is { Kind: ActionKind.Remote, File: "other.pdf", Page: 4, NewWindow: true });
        Check(links[2].Quads.Count == 1 && links[2].Quads[0] == new Quad(200, 200, 300, 200, 300, 220, 200, 220));
        Check(links[2].Action is { Kind: ActionKind.Uri, Uri: "http://x.y", File: null });
        Check(links[3].Action is { Kind: ActionKind.GoTo, Page: 1, Fit: FitKind.Rectangle, Left: 1, Bottom: 2, Right: 3, Top: 4 });
        Check(links.Hit(250, 210) == 2 && links.Hit(75, 75) == 0 && links.Hit(0.5, 0.5) == 3 && links.Hit(500, 500) is null);
        Check(links.Select(l => l.Action.Kind).SequenceEqual([ActionKind.GoTo, ActionKind.Remote, ActionKind.Uri, ActionKind.GoTo]));
    }
    Check(doc.FindDestination("alpha") is { Kind: ActionKind.GoTo, Page: 0, Fit: FitKind.Horizontal, Top: 500 });
    Check(doc.FindDestination("intro") is { Page: 2, Fit: FitKind.Page });
    Check(doc.FindDestination("sec2") is { Page: 1 });
    Check(doc.FindDestination("nope") is null);
    Check(doc.PageLabel(2) == "A-3" && doc.PageFromLabel("A-3") == 2 && doc.PageFromLabel("ii") == 1 && doc.PageFromLabel("x") is null);
}

// ---- annotations and attachments
{
    var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << /Names [(a.txt) 13 0 R] >> >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [4 0 R 5 0 R 6 0 R 7 0 R 8 0 R 9 0 R 10 0 R 11 0 R] >>",
        "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Please fix) /T (Ann) /NM (c1) /M (D:20240131120000Z) /Popup 7 0 R /C [1 0 0] >>",
        "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /Contents (Done) /T (Bob) /IRT 4 0 R >>",
        "<< /Type /Annot /Subtype /Text /Rect [10 10 30 30] /T (Bob) /IRT 4 0 R /State (Accepted) /StateModel (Review) /F 32 >>",
        "<< /Type /Annot /Subtype /Popup /Rect [40 40 200 120] /Parent 4 0 R >>",
        "<< /Type /Annot /Subtype /Highlight /Rect [100 100 50 90] /QuadPoints [50 100 100 100 50 90 100 90] /C [1 1 0] /CA 0.5 /Contents (key) >>",
        "<< /Type /Annot /Subtype /FileAttachment /Rect [0 0 10 10] /FS << /Type /Filespec /F (notes.txt) /EF << /F 12 0 R >> >> >>",
        "<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 11 0 R >>",
        "<< /Type /Annot /Subtype /Text /Rect [0 0 1 1] /IRT 10 0 R >>",
        Strm("/Type /EmbeddedFile /Subtype /text#2Fplain /Params << /Size 5 >>", "hello"),
        "<< /Type /Filespec /F (a.txt) /UF <FEFF0061002E007400780074> /Desc (An attachment) /EF << /F 14 0 R >> >>",
        Strm("/Type /EmbeddedFile /Subtype /application#2Fjson /Params << /CreationDate (D:20240101) >>", "abc"),
    ]));
    PdfAnnotations annots;
    using (PdfPage page = doc.LoadPage(0))
        annots = page.Annotations();
    using PdfAttachments attachments = doc.Attachments();
    doc.Dispose();  // the lists keep what they need
    using (annots)
    {
        Check(annots.Count == 8);
        Annotation a = annots[0];
        Check(a is { Type: "Text", Contents: "Please fix", Author: "Ann", Name: "c1", Modified: "D:20240131120000Z", State: "", InReplyTo: -1, Popup: 3, HasFile: false });
        Check(a.Color == new RgbColor(1, 0, 0) && a.Subject == "" && a.Flags == AnnotationFlags.None);
        Check(annots[1] is { InReplyTo: 0, Contents: "Done", ReplyIsGroup: false });
        Check(annots[2] is { InReplyTo: 0, State: "Accepted", StateModel: "Review", Flags: AnnotationFlags.NoView });
        Check(annots[3] is { Type: "Popup", Parent: 0, X1: 200 });
        Check(annots[4] is { Type: "Highlight", Opacity: 0.5f, Y0: 90, Y1: 100 } && annots[4].Quads.Count == 1);
        Check(annots[4].Quads[0] is { X0: 50, Y0: 90, X2: 100, Y2: 100 } && annots[4].Color == new RgbColor(1, 1, 0));
        Check(annots[5] is { HasFile: true, FileName: "notes.txt", FileSize: 5 });
        Check(annots.FileData(5) is { } file && Encoding.ASCII.GetString(file) == "hello");
        Check(annots.FileData(0) is null);
        Check(annots.Skip(6).Count(x => x.InReplyTo == -1) == 1);  // a reply cycle is cut
    }
    Check(attachments.Count == 1 && attachments[0] is { Name: "a.txt", Description: "An attachment", MimeType: "application/json", FileSize: -1, Locked: false });
    Check(attachments[0].Created == "D:20240101" && attachments[0].Modified == "");
    Check(attachments.Data(0) is { } data && Encoding.ASCII.GetString(data) == "abc");
    Throws<ArgumentOutOfRangeException>(() => _ = attachments[1]);
    Check(attachments.Data(1) is null);
}

// ---- annotations drawn by intent and filter
{
    (string Subtype, int Flags)[] cases =
    [
        ("Square", 0), ("Square", 2), ("Square", 4), ("Square", 6), ("Square", 32), ("Square", 34), ("Square", 36),
        ("Square", 38), ("Widget", 0), ("Widget", 4), ("Widget", 36), ("Widget", 6), ("Popup", 4), ("Popup", 0),
    ];
    var objects = new List<string>
    {
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        $"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 {cases.Length * 10} 10] /Annots [{string.Join(" ", cases.Select((_, i) => $"{5 + i} 0 R"))}] >>",
        Strm("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 g 0 0 10 10 re f"),
    };
    for (int i = 0; i < cases.Length; ++i)
        objects.Add($"<< /Type /Annot /Subtype /{cases[i].Subtype} /Rect [{i * 10} 0 {i * 10 + 10} 10] /F {cases[i].Flags} /AP << /N 4 0 R >> >>");
    using var doc = PdfDocument.Open(ctx, Build(objects));
    string Row(AnnotationFilter filter, RenderIntent intent)
    {
        using PdfPage page = doc.LoadPage(0, filter, intent: intent);
        return Slots(page, cases.Length);
    }
    Check(Row(AnnotationFilter.All, RenderIntent.View) == "kwkwwwwwkkwwww");
    Check(Row(AnnotationFilter.All, RenderIntent.Print) == "wwkwwwkwwkkwww");
    Check(Row(AnnotationFilter.All, RenderIntent.Export) == "wwkwwwkwwkkwww");
    Check(Row(AnnotationFilter.Forms, RenderIntent.View) == "wwwwwwwwkkwwww");
    Check(Row(AnnotationFilter.Forms, RenderIntent.Print) == "wwwwwwwwwkkwww");
    Check(Row(AnnotationFilter.None, RenderIntent.View) == new string('w', cases.Length));
    Check(Throws<LeyendaException>(() => doc.LoadPage(0, intent: (RenderIntent)7))?.Status == Status.Argument);
    using PdfPage p = doc.LoadPage(0, AnnotationFilter.None);
    using PdfAnnotations all = p.Annotations();  // not filtered
    Check(all.Count == cases.Length && all[2].Flags == AnnotationFlags.Print);
}

// ---- layers
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs [5 0 R 6 0 R] /D << /OFF [6 0 R] /Order [[(Group) 5 0 R] 6 0 R] /RBGroups [[5 0 R 6 0 R]] /Locked [6 0 R] >> /Configs [<< /Name (None) /BaseState /OFF >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 80] /Contents 4 0 R /Resources << /Properties << /a 5 0 R /b 6 0 R /m 7 0 R >> /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >> >> >> >>",
        Strm("", "/OC /a BDC 1 0 0 rg 0 60 20 20 re f BT /F1 4 Tf 2 2 Td (Shown) Tj ET EMC " +
                 "/OC /b BDC 0 0 1 rg 30 60 20 20 re f BT /F1 4 Tf 30 2 Td (Hidden) Tj ET " +
                 "/OC /a BDC 0 1 0 rg 0 20 20 20 re f EMC EMC /OC /m BDC 0 g 30 20 20 20 re f EMC"),
        "<< /Type /OCG /Name (Layer A) >>",
        "<< /Type /OCG /Name (Layer B) >>",
        "<< /Type /OCMD /OCGs [5 0 R 6 0 R] /P /AllOff >>",
    ]));
    using PdfLayers layers = doc.Layers();
    Check(layers.Count == 2 && layers[0] == new Layer("Layer A", true, false) && layers[1] == new Layer("Layer B", false, true));
    Check(layers.Rows().SequenceEqual([new LayerRow(-1, "Group", 0), new LayerRow(0, null, 1), new LayerRow(1, null, 0)]));
    Check(layers.Configurations().SequenceEqual(["None"]));
    using PdfPage page = doc.LoadPage(0);
    string Squares(PdfLayers? l)
    {
        var px = new byte[60 * 80 * 4];
        page.Render(px, 60, 80, 240, [1, 0, 0, -1, 0, 80], options: new RenderOptions { Layers = l, Threads = 1 });
        char At(int x, int y)
        {
            int i = ((80 - y) * 60 + x) * 4;
            byte r = px[i], g = px[i + 1], b = px[i + 2];
            return r > 200 && g > 200 && b > 200 ? 'w' : r > 200 ? 'r' : g > 200 ? 'g' : b > 200 ? 'b' : 'k';
        }
        return $"{At(10, 70)}{At(40, 70)}{At(10, 30)}{At(40, 30)}";
    }
    Check(Squares(null) == "rwww" && Squares(layers) == "rwww");
    layers.SetVisible(1, true);  // B on turns A off
    Check(Squares(layers) == "wbww" && !layers[0].Visible);
    Check(Squares(null) == "rwww");  // without layers: the page's own state
    layers.SetVisible(0, true);
    Check(!layers[1].Visible);
    layers.ApplyConfiguration(0);
    Check(Squares(layers) == "wwwk" && layers.All(l => !l.Visible));
    layers.ApplyConfiguration();
    Check(Squares(layers) == "rwww");
    Check(Throws<LeyendaException>(() => layers.ApplyConfiguration(1))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => layers.SetVisible(2, true))?.Status == Status.Argument);
    using (PdfText text = page.Text())
        Check(text.ToString() == "Shown", text.ToString());  // hidden content has no text
    RenderedImage img = page.Render(60, options: new RenderOptions { Layers = layers, ThinLines = ThinLines.Coverage });
    Check(img.Height == 80);
}
// ---- looks
{
    // a red square on the left half of a white page
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 20 10] /Contents 4 0 R >>",
        Strm("", "1 0 0 rg 0 0 10 10 re f"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    byte[] Draw(RenderOptions? o) => page.Render(20, options: o).Rgba;
    string Pixel(byte[] px, int x) => $"{px[(5 * 20 + x) * 4]:X2}{px[(5 * 20 + x) * 4 + 1]:X2}{px[(5 * 20 + x) * 4 + 2]:X2}";
    byte[] plain = Draw(new RenderOptions());
    Check(Pixel(plain, 5) == "FF0000" && Pixel(plain, 15) == "FFFFFF");
    Check(new RenderOptions() is { Look: Look.None, Paper: 0xFFFFFF, TextDarken: 0, Contrast: 0, Levels: 0, Dither: Dither.Ordered, DitherX: 0, DitherY: 0 });
    byte[] night = Draw(new RenderOptions { Look = Look.Night });
    Check(Pixel(night, 5) == "FF0000" && Pixel(night, 15) == "000000", $"{Pixel(night, 5)} {Pixel(night, 15)}");
    byte[] paper = Draw(new RenderOptions { Paper = 0xF0E0C0 });
    Check(Pixel(paper, 15) == "F0E0C0", Pixel(paper, 15));
    byte[] grey = Draw(new RenderOptions { Levels = 2, Dither = Dither.Diffusion });
    bool blackOrWhite = true;
    for (int i = 0; i < grey.Length; i += 4)
        blackOrWhite &= grey[i] == grey[i + 1] && grey[i] == grey[i + 2] && grey[i] is 0 or 255;
    Check(blackOrWhite && Pixel(grey, 15) == "FFFFFF");
    Check(Draw(new RenderOptions { TextDarken = 100, Contrast = 100, DitherX = 3, DitherY = 7, Levels = 16 }).Length == 20 * 10 * 4);
    Check(Throws<LeyendaException>(() => Draw(new RenderOptions { Levels = 1 }))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => Draw(new RenderOptions { Contrast = 101 }))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => Draw(new RenderOptions { Look = (Look)8 }))?.Status == Status.Argument);
    Check(page.ScanSkew == 0 && Draw(new RenderOptions { Look = Look.CleanScan }).SequenceEqual(plain));
    Check(Throws<LeyendaException>(() => Draw(new RenderOptions { Dither = (Dither)2 }))?.Status == Status.Argument);
}
{
    // clean scans baked into a new file
    using var doc = PdfDocument.Open(ctx, tmp);
    string path = Path.Combine(Path.GetTempPath(), $"leyenda-clean-{Guid.NewGuid():N}.pdf");
    try
    {
        doc.SaveCleanScans(path);
        using var clean = PdfDocument.Open(ctx, path);
        Check(clean.PageCount == doc.PageCount);
        Check(Throws<LeyendaException>(() => doc.SaveCleanScans(path, resolution: 100))?.Status == Status.Argument);
    }
    finally
    {
        File.Delete(path);
    }
}
{
    // overprint: cyan, then magenta overprinted in mode 1 (blue on press)
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 20 10] /Contents 4 0 R /Resources << /ExtGState << /O << /OP true /op true /OPM 1 >> >> >> >>",
        Strm("", "1 0 0 0 k 0 0 20 10 re f /O gs 0 1 0 0 k 0 0 20 10 re f"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    byte[] Draw(RenderOptions o) => page.Render(20, options: o).Rgba;
    byte[] auto = Draw(new RenderOptions()), on = Draw(new RenderOptions { Overprint = Overprint.On });
    int at = (5 * 20 + 10) * 4;
    Check(auto[at] > 200 && on[at] < 100 && on[at + 2] > 100, $"{auto[at]} {on[at]} {on[at + 2]}");
    Check(Throws<LeyendaException>(() => Draw(new RenderOptions { Overprint = (Overprint)3 }))?.Status == Status.Argument);
}
{
    // pages moved, deleted, copied, rotated and extracted; told apart by width, labelled 1 to 4
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /PageLabels << /Nums [0 << /S /D >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 110 100] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 120 100] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 130 100] >>",
    ]));
    string Widths(PdfDocument d) => string.Join(" ", Enumerable.Range(0, d.PageCount).Select(i => (int)d.PageBox(i).Width));
    string Labels(PdfDocument d) => string.Join(" ", Enumerable.Range(0, d.PageCount).Select(i => d.PageLabel(i)));
    doc.MovePages([3], 1);
    Check(Widths(doc) == "100 130 110 120", Widths(doc));
    Check(Labels(doc) == "1 4 2 3", Labels(doc));
    doc.DeletePages([0, 2]);
    Check(Widths(doc) == "130 120", Widths(doc));
    doc.DuplicatePages([1]);
    Check(Widths(doc) == "130 120 120", Widths(doc));
    doc.RotatePages([0], 270);
    Check(doc.PageBox(0).Rotate == 270);
    Check(doc.Undo() == 0 && doc.PageBox(0).Rotate == 0);
    Check(Throws<LeyendaException>(() => doc.RotatePages([0], 45))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.DeletePages([0, 1, 2]))?.Status == Status.Argument);
    string path = Path.Combine(Path.GetTempPath(), $"leyenda-extract-{Guid.NewGuid():N}.pdf");
    try
    {
        doc.ExtractPages([2, 0], path);
        Check(Widths(doc) == "130 120 120");
        using var part = PdfDocument.Open(ctx, path);
        Check(Widths(part) == "120 130", Widths(part));
        Check(Labels(part) == "3 4", Labels(part));
    }
    finally
    {
        File.Delete(path);
    }
    // inserted: blank and ruled pages, pages of another document, a merge
    doc.InsertBlankPages(0, 2, 200, 300, PageTemplate.Lined, 20);
    doc.InsertBlankPages(5);
    Check(Widths(doc) == "200 200 130 120 120 595", Widths(doc));
    using (var other = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
    ])))
    {
        doc.InsertPages(other, 1, [0, 0]);
        doc.Append(other);
    }
    Check(Widths(doc) == "200 100 100 200 130 120 120 595 100", Widths(doc));
    Check(Throws<LeyendaException>(() => doc.InsertBlankPages(99))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.InsertPages(doc, 0))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.InsertBlankPages(0, 1, 1, 1))?.Status == Status.Argument);
    doc.Undo();
    doc.Undo();
    Check(Widths(doc) == "200 200 130 120 120 595", Widths(doc));
    // margins beyond a page
    Check(doc.GetPageMargins(2) == PageMargins.Zero);
    doc.SetPageMargins(2, new PageMargins(Right: 15));
    Check(Widths(doc) == "200 200 145 120 120 595", Widths(doc));
    Check(doc.GetPageMargins(2) == new PageMargins(Right: 15));
    Check(Throws<LeyendaException>(() => doc.SetPageMargins(2, new PageMargins(Left: -1)))?.Status == Status.Argument);
    doc.SetPageMargins(2, PageMargins.Zero);
    // Callouts, typewriter text, replaced text.
    Markup callout = new Markup(MarkupKind.FreeText)
    {
        X0 = 50, Y0 = 60, X1 = 95, Y1 = 90, Text = "Look", Points = new float[] { 10, 10 },
        LineStart = LineEnding.OpenArrow, Intent = FreeTextIntent.Callout, Alignment = FreeTextAlignment.Right,
    };
    Check(new Markup(MarkupKind.FreeText).Intent == FreeTextIntent.Box);
    int steps0 = doc.UndoCount;
    doc.AddMarkup(0, callout);
    doc.AddMarkup(0, callout with { Intent = FreeTextIntent.Typewriter, Points = default });
    Check(Throws<LeyendaException>(() => doc.AddMarkup(0, callout with { Points = default }))?.Status == Status.Argument);
    string rid = doc.AddMarkup(0, new Markup(MarkupKind.Replace)
    {
        Quads = new[] { new Quad(10, 50, 60, 50, 60, 62, 10, 62) }, Text = "new",
    });
    doc.DeleteAnnotation(0, rid);
    Check(doc.UndoCount == steps0 + 4);
    // XFDF.
    byte[] xfdf = doc.ExportXfdf(fileName: "d.pdf");
    Check(System.Text.Encoding.UTF8.GetString(xfdf).StartsWith("<?xml"));
    XfdfImportReport xr = doc.ImportXfdf(xfdf, fields: false);
    Check(xr.AnnotationsAdded + xr.AnnotationsSkipped == 0 && xr.SameDocument != false);
    Check(Throws<LeyendaException>(() => doc.ImportXfdf("<!DOCTYPE x><xfdf/>"u8))?.Status == Status.Format);
    // Outline editing.
    int outline0 = doc.Outline().Count;
    int oi = doc.AddOutlineItem(new OutlineItemEdit("Added", Page: 0, Top: 40));
    doc.AddOutlineItem(new OutlineItemEdit("Inner"), parent: oi);
    doc.SetOutlineItem(oi, new OutlineItemEdit(Open: true, Bold: true));
    Check(doc.Outline()[oi].Title == "Added" && doc.Outline()[oi + 1].Title == "Inner" && doc.Outline()[oi].Page == 0);
    Check(Throws<LeyendaException>(() => doc.MoveOutlineItem(oi, oi + 1))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.AddOutlineItem(new OutlineItemEdit()))?.Status == Status.Argument);
    doc.MoveOutlineItem(oi + 1);
    doc.DeleteOutlineItem(oi);
    Check(doc.Outline().Count == outline0 + 1 && doc.Outline()[^1].Title == "Inner");
    // Tape, file attachments, notes in layers.
    string tid = doc.AddMarkup(0, new Markup(MarkupKind.Tape) { X0 = 10, Y0 = 10, X1 = 60, Y1 = 30 });
    doc.SetAnnotationHidden(0, tid, true);
    string fid = doc.AddFileAttachment(0, 70, 95, "abc"u8.ToArray(), "a.txt", mimeType: "text/plain",
                                       icon: FileAttachmentIcon.Graph);
    doc.SetAnnotationLayer(0, tid, "Notes");
    using (PdfLayers layers = doc.Layers()) Check(layers.Count == 1 && layers[0].Name == "Notes");
    using (PdfPage page = doc.LoadPage(0))
    using (PdfAnnotations list = page.Annotations())
    {
        Annotation tape = list.First(x => x.Name == tid);
        Check(tape.MarkupKind == MarkupKind.Tape && tape.Layer == "Notes" && tape.Flags.HasFlag(AnnotationFlags.Hidden));
        int fi = list.ToList().FindIndex(x => x.Name == fid);
        Check(list[fi].Type == "FileAttachment" && list[fi].FileName == "a.txt" && list[fi].MarkupKind is null);
        Check(System.Text.Encoding.UTF8.GetString(list.FileData(fi)!) == "abc");
    }
    doc.SetAnnotationLayer(0, tid, null);
    Check(Throws<LeyendaException>(() => doc.SetAnnotationHidden(0, "lp-none", true))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.AddFileAttachment(0, 1, 1, Array.Empty<byte>(), ""))?.Status == Status.Argument);
    // Stamps, images and stickers.
    Check(Markup.StandardStamps.Count == 14 && Markup.StandardStamps[0] == "Approved");
    Markup stamp = Markup.Stamp("NotApproved") with { X0 = 0, Y0 = 0, X1 = 90, Y1 = 40 };
    Check(stamp.Text == "Not Approved" && stamp.Color.R > 0.5f && stamp.Kind == MarkupKind.Stamp);
    Check(Markup.Stamp("Revisado").Text == "Revisado");
    int steps = doc.UndoCount;
    string sid = doc.AddMarkup(0, stamp with { Text = "Not Approved\nJ. Doe" });
    doc.SetAnnotationRect(0, sid, 10, 10, 60, 30);
    byte[] px = new byte[2 * 2 * 4];
    for (int i = 0; i < px.Length; i += 4) { px[i] = 255; px[i + 3] = (byte)(i < 8 ? 255 : 0); }
    string kid = doc.AddImageStamp(0, 0, 0, 20, 20, new StampImage.Rgba(px, 2, 2, 8), contents: "Sticker");
    Check(kid != sid && doc.UndoCount == steps + 3);
    Check(Throws<LeyendaException>(() => doc.AddImageStamp(0, 0, 0, 20, 20, new StampImage.Rgba(px, 2, 3, 8)))?.Status
        == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.AddImageStamp(0, 0, 0, 20, 20, new StampImage.Jpeg(new byte[] { 0xFF, 0xD8, 0, 0 })))
        ?.Status == Status.Argument);
    Check(Widths(doc) == "200 200 130 120 120 595", Widths(doc));
}
{
    // progress: page contents, a reader, a repair; what the handler throws; a cancelled open
    string content = string.Concat(Enumerable.Repeat("0 0 1 1 re f\n", 20000));
    byte[] bytes = Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R >>",
        Strm("", content),
    ]);
    bool Ends(List<(Stage Stage, ulong Done, ulong Total)> e, Stage stage, long total) =>
        e.Count > 0 && e.All(x => x.Stage == stage && x.Total == (ulong)total) &&
        e.Zip(e.Skip(1)).All(x => x.First.Done <= x.Second.Done) && e[^1].Done == (ulong)total;
    var opening = new List<(Stage, ulong, ulong)>();
    using (var doc = PdfDocument.Open(ctx, bytes, progress: (s, d, t) => opening.Add((s, d, t))))
    {
        Check(opening.Count == 0, "an intact file from memory: nothing to report");
        var loading = new List<(Stage, ulong, ulong)>();
        using (doc.LoadPage(0, progress: (s, d, t) => loading.Add((s, d, t)))) { }
        Check(Ends(loading, Stage.Contents, content.Length), $"{loading.Count}");
        Check(Throws<InvalidOperationException>(() => doc.LoadPage(0, progress: (_, _, _) => throw new InvalidOperationException()))
              is not null);
    }
    var reading = new List<(Stage, ulong, ulong)>();
    using (PdfDocument.Open(ctx, new MemoryStream(bytes), progress: (s, d, t) => reading.Add((s, d, t)))) { }
    Check(Ends(reading, Stage.Read, bytes.Length), $"{reading.Count}");
    string text = Encoding.Latin1.GetString(bytes);
    byte[] damaged = Encoding.Latin1.GetBytes(text[..(text.LastIndexOf("startxref\n", StringComparison.Ordinal) + 10)] + "999999\n%%EOF\n");
    var repairing = new List<(Stage, ulong, ulong)>();
    using (PdfDocument.Open(ctx, damaged, progress: (s, d, t) => repairing.Add((s, d, t)))) { }
    Check(Ends(repairing, Stage.Repair, damaged.Length), $"{repairing.Count}");
    Check(Throws<InvalidOperationException>(() => PdfDocument.Open(ctx, damaged, progress: (_, _, _) => throw new InvalidOperationException()))
          is not null);
    using var cancel = new CancelToken();
    cancel.Fire();
    Throws<OperationCanceledLeyendaException>(() => PdfDocument.Open(ctx, damaged, cancel: cancel));
}
{
    // A (View OFF, Print ON), B (Print OFF), C (off by default, Export ON), D, L (locked, Print OFF); automatic states
    const string all = "[5 0 R 6 0 R 7 0 R 8 0 R 9 0 R]";
    string content = string.Concat(new[] { "A", "B", "C", "D", "L" }.Select((n, i) => $"/OC /{n} BDC 0 g {i * 10} 0 10 10 re f EMC\n"));
    using var doc = PdfDocument.Open(ctx, Build([
        $"<< /Type /Catalog /Pages 2 0 R /OCProperties << /OCGs {all} /D << /OFF [7 0 R] /Locked [9 0 R] /AS [<< /Event /View /OCGs {all} /Category [/View] >> << /Event /Print /OCGs {all} /Category [/Print] >> << /Event /Export /OCGs {all} /Category [/Export] >>] >> /Configs [<< /Name (Alt) /BaseState /ON /AS [<< /Event /Print /OCGs [6 0 R] /Category [/Print] >>] >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 50 10] /Contents 4 0 R /Resources << /Properties << /A 5 0 R /B 6 0 R /C 7 0 R /D 8 0 R /L 9 0 R >> >> >>",
        Strm("", content),
        "<< /Type /OCG /Name (A) /Usage << /View << /ViewState /OFF >> /Print << /PrintState /ON >> >> >>",
        "<< /Type /OCG /Name (B) /Usage << /Print << /PrintState /OFF >> >> >>",
        "<< /Type /OCG /Name (C) /Usage << /Export << /ExportState /ON >> >> >>",
        "<< /Type /OCG /Name (D) >>",
        "<< /Type /OCG /Name (L) /Usage << /Print << /PrintState /OFF >> >> >>",
    ]));
    string Show(RenderIntent intent, PdfLayers? l = null)
    {
        using PdfPage page = doc.LoadPage(0, intent: intent);
        return Slots(page, 5, l);
    }
    Check(Show(RenderIntent.View) == "wkwkk" && Show(RenderIntent.Print) == "kwwkw" && Show(RenderIntent.Export) == "kkkkk");
    using PdfLayers layers = doc.Layers();
    string Visible() => string.Concat(layers.Select(l => l.Visible ? '1' : '0'));
    Check(Visible() == "01011");
    layers.ApplyIntent(RenderIntent.Print);
    Check(Visible() == "10010" && Show(RenderIntent.View, layers) == "kwwkw" && layers[4] is { Locked: true, Visible: false });
    layers.ApplyIntent(RenderIntent.Export);
    Check(Show(RenderIntent.View, layers) == "kkkkk");
    layers.ApplyIntent(RenderIntent.Print);
    layers.ApplyConfiguration(0);
    Check(Show(RenderIntent.View, layers) == "kwkkk");
    Check(Throws<LeyendaException>(() => layers.ApplyIntent((RenderIntent)3))?.Status == Status.Argument);
}

// ---- forms
{
    const string ap = "/AP << /N << /Yes 20 0 R /Off 20 0 R >> >>";
    var objects = new List<string>
    {
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 8 0 R 9 0 R 12 0 R 13 0 R] >> >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [5 0 R 7 0 R] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Annots [8 0 R 10 0 R 11 0 R 12 0 R 13 0 R] >>",
        "<< /FT /Tx /T (name) /TU (Your name) /V (Ann) /MaxLen 20 /Subtype /Widget /Rect [10 10 110 30] /P 3 0 R /Ff 2 >>",
        "<< /FT /Tx /T (addr) /Kids [7 0 R] >>",
        "<< /T (city) /V <FEFF004D0061006400720069006400F1> /Parent 6 0 R /Subtype /Widget /Rect [10 40 110 60] >>",
        "<< /FT /Btn /T (agree) /V /Yes /AS /Yes /Subtype /Widget /Rect [0 0 10 10] " + ap + " >>",
        "<< /FT /Btn /T (color) /Ff 49152 /V /blue /Kids [10 0 R 11 0 R] >>",
        "<< /Parent 9 0 R /Subtype /Widget /Rect [0 20 10 30] /AS /Off /AP << /N << /red 20 0 R /Off 20 0 R >> >> >>",
        "<< /Parent 9 0 R /Subtype /Widget /Rect [20 20 30 30] /AS /blue /AP << /N << /Off 20 0 R /blue 20 0 R >> >> >>",
        "<< /FT /Ch /T (list) /Ff 2097152 /Opt [[(r) (Red)] (Green)] /V [(r) (Green)] /DV (r) /Subtype /Widget /Rect [0 40 50 80] >>",
        "<< /FT /Sig /T (sig) /Subtype /Widget /Rect [0 0 0 0] >>",
    };
    while (objects.Count < 19) objects.Add("null");
    objects.Add(Strm("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", ""));
    using var doc = PdfDocument.Open(ctx, Build(objects));
    var fields = doc.FormFields();
    Check(fields.Count == 6);
    Check(fields[0] is { Name: "name", Label: "Your name", Type: FieldType.Text, Value: "Ann", MaxLength: 20 } && fields[0].Flags.HasFlag(FieldFlags.Required));
    Check(fields[0].Widgets.SequenceEqual([new FieldWidget(0, 10, 10, 110, 30, "", false)]), string.Join(",", fields[0].Widgets));
    Check(fields[1] is { Name: "addr.city", Type: FieldType.Text, Value: "Madridñ" } && fields[1].Widgets[0].Page == 0);
    Check(fields[2] is { Type: FieldType.CheckBox, Value: "Yes" } && fields[2].Widgets[0] is { Page: 1, OnState: "Yes", On: true });
    Check(fields[3] is { Type: FieldType.Radio, Value: "blue" } && fields[3].Widgets.Count == 2);
    Check(fields[3].Widgets[0] is { OnState: "red", On: false, Page: 1 } && fields[3].Widgets[1] is { OnState: "blue", On: true });
    Check(fields[4] is { Type: FieldType.List, DefaultValue: "r" } && fields[4].Flags.HasFlag(FieldFlags.MultiSelect));
    Check(fields[4].Values.SequenceEqual(["r", "Green"]) && fields[4].Options.SequenceEqual([new FieldOption("r", "Red"), new FieldOption("Green", "Green")]));
    Check(fields[5] is { Type: FieldType.Signature, IsSigned: false, Value: "" });
    Check(doc.FormInfo == new FormInfo(XfaForm.None, false, false, false, 6, false), doc.FormInfo.ToString());
}
{
    const string js = "<< /S /JavaScript /JS (AFSimple_Calculate\\(\"SUM\", [\"a\"]\\);) >>";
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R 5 0 R 6 0 R 7 0 R] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R 5 0 R 8 0 R 7 0 R] >>",
        "<< /FT /Tx /T (total) /Subtype /Widget /Rect [0 0 10 10] /AA << /C " + js + " >> >>",
        "<< /FT /Tx /T (date) /Subtype /Widget /Rect [0 20 10 30] /AA << /F << /S /JavaScript /JS (AFDate_FormatEx\\(\"dd/mm/yyyy\"\\);) >> >> >>",
        "<< /FT /Tx /T (parent) /Kids [8 0 R] >>",
        "<< /FT /Tx /T (plain) /Subtype /Widget /Rect [0 40 10 50] /AA << /K 9 /C (x) >> >>",
        "<< /Parent 6 0 R /Subtype /Widget /Rect [0 60 10 70] /AA << /V << /JS (1) >> >> >>",
    ]));
    Check(doc.FormInfo == new FormInfo(XfaForm.None, false, true, true, 4, false), doc.FormInfo.ToString());
    var fields = doc.FormFields();
    Check(fields.Select(f => (f.HasCalculation, f.HasScripts)).SequenceEqual([(true, false), (false, true), (false, true), (false, false)]));
}
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /OpenAction 4 0 R /NeedsRendering true /AcroForm << /Fields [6 0 R] /XFA 5 0 R >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>",
        "<< /S /JavaScript /JS (app.alert\\(1\\);) >>",
        Strm("", "<xdp:xdp/>"),
        "<< /FT /Tx /T (a) /Subtype /Widget /Rect [0 0 10 10] /P 3 0 R >>",
    ]));
    Check(doc.FormInfo == new FormInfo(XfaForm.Only, true, false, false, 1, true), doc.FormInfo.ToString());
}
{
    using var doc = PdfDocument.Open(ctx, BuildPdf());
    Check(doc.FormFields().Count == 0 && doc.FormInfo == new FormInfo(XfaForm.None, false, false, false, 0, false));
    Check(doc.Attachments().Count == 0 && doc.Structure() is { Marked: false, Elements.Count: 0 });
    using PdfLayers none = doc.Layers();
    Check(none.Count == 0 && none.Rows().Count == 0 && none.Configurations().Count == 0);
    Check(doc.Repairs().Count == 0);
}

// ---- signatures
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> /Perms << /UR3 5 0 R >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
        "<< /FT /Sig /T (Author) /Subtype /Widget /Rect [0 0 0 0] /P 3 0 R >>",
        "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached /Name (Rights) /ByteRange [0 1 2 3] /Contents <00> >>",
    ]));
    SignatureReport report = doc.Signatures();
    Check(report.RevisionCount == 1 && report.Signatures.Count == 2, report.ToString());
    Signature field = report.Signatures[0], rights = report.Signatures[1];
    Check(field is { Kind: SignatureKind.Approval, Source: SignatureSource.Field, FieldName: "Author", IsSigned: false,
                     Signer: "", MdpLevel: 0, Revision: null, ByteRangeOk: false, Changes: SignatureChanges.None,
                     Verdict: SignatureVerdict.Unchanged }, field.ToString());
    Check(field.Widgets.SequenceEqual([new SignatureWidget(0, 0, 0, 0, 0, false)]), string.Join(",", field.Widgets));
    Check(rights is { Kind: SignatureKind.UsageRights, Source: SignatureSource.Perms, FieldName: "", IsSigned: true,
                      Signer: "Rights", Filter: "Adobe.PPKLite", SubFilter: "adbe.pkcs7.detached", Revision: null,
                      ByteRangeOk: false, CoversRevision: false, Widgets.Count: 0 }, rights.ToString());
}
{
    using var doc = PdfDocument.Open(ctx, BuildPdf());
    Check(doc.Signatures() is { RevisionCount: 1, Signatures.Count: 0 });
}

// ---- signature containers: an ASiC-S container with a CAdES signature over its one data object
{
    byte[] asics = Convert.FromBase64String("UEsDBBQAAAAAAAAAIQCoQ1mqHwAAAB8AAAAIAAAAbWltZXR5cGVhcHBsaWNhdGlvbi92bmQuZXRzaS5hc2ljLXMremlwUEsDBBQAAAAAAAAAIQBWGjOdGgAAABoAAAALAAAAY29udGVudC50eHRMZXllbmRhUERGIHNpZ25lZCBjb250ZW50ClBLAwQUAAAACAAAACEAzlw6piQHAAD8CQAAFgAAAE1FVEEtSU5GL3NpZ25hdHVyZS5wN3O1VnlYU1cWz1uykRAIkeVDMYEIEqJwX8KusmMAUbSIIIIYgQKWzRBKwZHlyTKgUlSm0KgQRbRp0QLj9LNaKlMWQazoqBVqURCporZVHBYVxnkPREK//jedv975nXvOvef87jnnPoAzJ2hMm0K/wnFdiA6rceYwwJlDMARhuoBFY24r9INiERSGSDBrBqlx+gGAIx4Ah63VCAzBhD3QfWcAsagU4IGxAJOGhKA0HuwbjBkCHgl02OzA2MzY5Bi5YGNsmhIzBSakGmFztdWC91JSlGCxsa7EEZNInAFwkAKHcGNdKQkd3sI/4QQcstAOG6JSEBzSoxB6HRiHIMrXktL19YGI6NmTa1Xtmi4oadhuNFA37FDfEeXqCLsjrMuDwyG89VZZpbZDR5duEcexBuj8M3VCv+2ipMfCnLDDhz0X7m6va9gfPLrspMM5197sfKcLRf8ShQ4GBq53C+t1dzM31EQcsv9iXfpVh4v5Fj2hvw6n0l7EhI+XZdRf2R6cYBbz/Mpd96aeSbdTlkOpLuX1P9xBOpyPx3dJL/3mU6ns4ds2DrYWHP8kI1SPo5FJOwNMm/g/BqwLCf1Z0NaU1LnG4Frg1D8MX78o2bCwy9vJVEK1F//c4BR+K2hnBdr5ZFtMp2jkI/NPKpBu8ZruTV4hFWsfJ5wbHtaRNWSt/n709sXDMAJRoBpf4A0MCA7NeBD0BmUAGvEhL5xD6vRIHUrUAA2YkZiDGqEL9P+SkNDRvUqlI61uXrHnq5y7Uzbjv6sPhOS3sf3z2Ke7cuCzuWejHF169Aet1JNVnJJc6d0P0ySBdaID45cSfM+zgu6PRKVda5IqNkgWVqIxgVGJK1v2WeHgl9fn4eyHnqVHy839ln1wrjV5anlF3EnBaGR/xAqv9LPhSS6P/+5WIraq+lB85oosUjxyzJ2/aUHVg6KNhrY7Dt5asynC+mrBDWbt6dpnqmV59k1OItFl+qKd+2zkDh87i1X4nfqJiJG6I41dWZl1YXiZQ6nj0obinzbKTDWPQnqy2o5pOMO8imeerKJGWeRhIaNz1CM03XWkvN9wa+VvL1s/dbXzChhu8+h4xemzjti/oFeRl2D52rY3/EIAfeUvU73ZkWcAjvoTfYTN9BCTcqyx5ebQGN3k/9xLEnuilyQuwEUifQtBxvwTTIARCag8PX8fb9/g5ZhEau/g6OQcjrGBDrliw0Y8k+WYMTAkEcrmyOSK6JbTcsH6Fo0iNgtbCixnYlk8f0FAeAmWC97tBzYTudCJXK+uIkqIMS0gEB3xoqBBdCNFUyXHopYmCS49cDtQie29Lh/6VpIndzt5LCD0ugxohPVWsIVUcyh8S+QXz61rqh+qQrsjdP4tsXhee15Vg0M9RCffnM7LjIfCgDK/ZGnN0zyaWaJkUgwxDaJS6QiqVcf+ZSmPb//0YgX3+i7sn+6xjK8vMNYBPrksRAmKcv+40FNJAy6aAOLy9OXJco/Yj+RJqYmxtkriNnC2NjohBiLMAOjPcM2cY5kHuDP06ZB8kRQmyNUmNCYRIwrVvQ+hahZ7zhzIZ6OHIDQEBIMlsxhAhSbxSmWqq51dSnRaqq324UD8zgou5L+1ipbPs7FTEMVjG61QAoxMio/aAGtgpV6itigUzHooEv/QJRGYky4ClChL4groKGXvUw8IJt+R6SwK9/Mh4PQucAQluAAMGg2llK4mhsushBJ3NCPRZnYhpd8/NtPDhM34Mr/1zufHH31D1ekKaGpJL1AVr0UCGA7eA49CG5xvJkXKqiazZEXdTqYGtUJpKL9tbG1/yUSKyu29zdKBqBZ74+wtN6x2N0+qLPKkud7VltypR9Uvt91vXlM8nOL5/pKtou0eK8cSuPde5WYZuLImchePf2f3w6br9/5m5B1R+FUvpbxgYZ+Tf1p72Ldu/f0ZF612nJ3EW+KLjOO+8Yde9ja15tf954iwZ2PwZseB7JXJ0q2XJqpuVZaURXAucXdYdtCcuWKu8L6ir2FCZeYsiD+akzZ2o4X65oTeqa2MgdMv/AMSS5M63qh8stlFy3bHGAWNDp1QGE+2u29f/T2en9Mvw3B4OfEgi8jRvPZ/Hxna40j7R0CNQzsJr1n6mQim/WcAFs2tUDE97akjlYYDu7lVFLNABa8si1X+EpdT9jWfPWvTVAcwcuMHfdN6zX+9HHUOuVD8HGTOOehhiWCHViiQjTYw0gYw2c8zfgidaPpZGYZhSi5RO3MY8gB0GlXMQWD6fL01yCuhsWbP1oftsF0gE2SAdFTger5FdXDJx0/GP61cVZWZteLoYp6s7+I+rl75X/N8PKsB2AB8Tnj9uTeg83Y2EmMLlQFf2JzywMd0YA9/LNjUZxHecPyDvT+2f5ctutcpjD50cNRpMGgPLPAblO/RPCipHprc8LS5asHBictlBXJsVcXDh0VxRpa8mv8CUEsBAhQDFAAAAAAAAAAhAKhDWaofAAAAHwAAAAgAAAAAAAAAAAAAAIABAAAAAG1pbWV0eXBlUEsBAhQDFAAAAAAAAAAhAFYaM50aAAAAGgAAAAsAAAAAAAAAAAAAAIABRQAAAGNvbnRlbnQudHh0UEsBAhQDFAAAAAgAAAAhAM5cOqYkBwAA/AkAABYAAAAAAAAAAAAAAIABiAAAAE1FVEEtSU5GL3NpZ25hdHVyZS5wN3NQSwUGAAAAAAMAAwCzAAAA4AcAAAAA");
    SignatureContainer c = SignatureContainer.Open(ctx, asics, "content.asics");
    Check(c is { Kind: ContainerKind.Simple, MimeType: "application/vnd.etsi.asic-s+zip", Problems: "", MainObject: 0,
                 Objects.Count: 1, Signatures.Count: 1, Manifests.Count: 0 });
    Check(c.Objects[0] is { Name: "content.txt", MimeType: "text/plain", SignatureCount: 1 }, c.Objects[0].ToString());
    Check(c.Objects[0].Data.SequenceEqual("LeyendaPDF signed content\n"u8.ToArray()));
    ContainerSignature s = c.Signatures[0];
    Check(s is { Name: "META-INF/signature.p7s", Format: ContainerSignatureFormat.Cades, Manifest: null,
                 DigestAlgorithm: "SHA-256", Level: ContainerSignatureLevel.BaselineB, TimestampTime: null,
                 Digest: CheckResult.Passed, Value: CheckResult.Passed, SigningCertificate: CheckResult.Passed,
                 References: CheckResult.NotDone, Problems: "" }, s.ToString());
    Check(s.CounterSignatureOf is null && s.Covers.SequenceEqual([0]) && s.Certificates.Count == 2 && s.SigningTime is not null && s.Signer.Length > 0);
    Check(CertificateInfo.Read(s.Certificates[0]).TaxId == "12345678Z");
    Check(Throws<LeyendaException>(() => SignatureContainer.Open(ctx, "PK"u8))?.Status == Status.Format);
}

// ---- signing in two steps: prepared, stored, resumed and written (a test signer whose key is not here)
{
    byte[] leaf = Convert.FromBase64String("MIIESTCCAzGgAwIBAgIJAKGyw9Tl9gcYMA0GCSqGSIb3DQEBCwUAMEAxCzAJBgNVBAYTAkVTMRUwEwYDVQQKDAxMZXllbmRhIFRlc3QxGjAYBgNVBAMMEUxleWVuZGEgVGVzdCBSb290MB4XDTI2MTIyODAwNTMyNFoXDTI5MDkyMzAwNTMyNFowdzELMAkGA1UEBhMCRVMxGDAWBgNVBAUTD0lEQ0VTLTEyMzQ1Njc4WjEMMAoGA1UEKgwDQW5hMRcwFQYDVQQEDA5HYXJjw61hIFDDqXJlejEnMCUGA1UEAwweR2FyY8OtYSBQw6lyZXogQW5hIC0gMTIzNDU2NzhaMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAETwcWcr2YDiKlBjJTjpHXTHQxi9Fh5b4ygWE+pqFKV9FHMKkjsCYCIjOpk1pbXavxKKOf55pXz1wK9DIi8aW6mqOCAdgwggHUMAkGA1UdEwQCMAAwDgYDVR0PAQH/BAQDAgbAMBMGA1UdJQQMMAoGCCsGAQUFBwMEMB0GA1UdDgQWBBRJkG/q19zzOxHRezHBP2UIubsITjAfBgNVHSMEGDAWgBQQfGlpyM89mgozn8A7g7Z/3v0q9zBwBgNVHREEaTBngRBhbmFAZXhhbXBsZS50ZXN0ggxleGFtcGxlLnRlc3SkKzApMRIwEAYDVQQFEwkxMjM0NTY3OFoxEzARBgNVBAMMCkFuYSBHYXJjaWGgGAYJKwYBBAGsZgEEoAsMCTEyMzQ1Njc4WjBhBggrBgEFBQcBAQRVMFMwJAYIKwYBBQUHMAGGGGh0dHA6Ly9vY3NwLmV4YW1wbGUudGVzdDArBggrBgEFBQcwAoYfaHR0cDovL2NhLmV4YW1wbGUudGVzdC9yb290LmNydDAxBgNVHR8EKjAoMCagJKAihiBodHRwOi8vY3JsLmV4YW1wbGUudGVzdC9yb290LmNybDAhBgNVHSAEGjAYMAkGBwQAi+xAAQIwCwYJKwYBBAGGjR8BMDcGCCsGAQUFBwEDBCswKTAIBgYEAI5GAQEwCAYGBACORgEEMBMGBgQAjkYBBjAJBgcEAI5GAQYBMA0GCSqGSIb3DQEBCwUAA4IBAQAMCK+ExNuqoui8BQrLSr3DdYWaiU0DSgg1Q+HoV7E41G1dR578ekeHzzcaEqUjM1cfxfZN4Ir4b5o+Ulkz4V/DNBd+W9MmfcD8miKBM4BDnyUR/eif+WDiwEuJ6W9BZiReKWJAPPZpEd/6gHoSOgv4gB73wi/WVtHflRZDXIa22QCUhRvdN0lzxli+PuDgd78marT8gsNohxdnvEkB+dm9xISs/pwj2FRTWTbhfjxuM17H+J7VmIqQXA7HEWolyAY4ESsRI+Jy3bH4mh04IGidf3P208MF/6QPp14I4a3zSUpsjm3I/5pEfgyHLH1kFk/15aRyF/zGP2JGzYKEf+BH");
    byte[] root = Convert.FromBase64String("MIIDQDCCAiigAwIBAgIBATANBgkqhkiG9w0BAQsFADBAMQswCQYDVQQGEwJFUzEVMBMGA1UECgwMTGV5ZW5kYSBUZXN0MRowGAYDVQQDDBFMZXllbmRhIFRlc3QgUm9vdDAeFw0yNjEyMjgwMDUzMDVaFw0zNjEyMjUwMDUzMDVaMEAxCzAJBgNVBAYTAkVTMRUwEwYDVQQKDAxMZXllbmRhIFRlc3QxGjAYBgNVBAMMEUxleWVuZGEgVGVzdCBSb290MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuTKOULBMAynw69CexqnLAW3pL/VMDViT3Zx0RlwvnAvK4+lVE1Ameo4u5Z0nWytnC+EHH66sI0hiKW3qI39Ym5tBG33GrLGNU/UspjW4Otl+hDe7h9IpV+NMTFA+WNk/PiEVqVyTNKtOdc41v4Qi2Ffu6XAG82Ra95B3sMxiU2kdZPHM3j+92Pw+pyXlcDmUsNbbA8g4omjLM8fvRJh02B8usuPEhaKWd1cPDqlHM8lKGr0f2kpOVVfmIMW9bclLEtBM/bUV+/OKURvLQzcaMgU0K+axN1rVT3GXBMnrYGTJKfJ4IZaXA88rS89WQlWXTeppuOnpCkexekbN9de/mwIDAQABo0UwQzASBgNVHRMBAf8ECDAGAQH/AgEBMA4GA1UdDwEB/wQEAwIBBjAdBgNVHQ4EFgQUEHxpacjPPZoKM5/AO4O2f979KvcwDQYJKoZIhvcNAQELBQADggEBALLGqmXse38CtIC0XzY52BDjJqD8ng6KgDPednMyTKwpkffHaUW6C0/i8l9z0L0zclEyG5gEZExfbDzDjCaCMO37ugJ+50GOnZQhSCxruMRu/S2XZ6Yg9V3gXDtCdbRabTnqsz6KKyaediuuzEddK/KhPx9WFJ7kh1QVLmqS1UtWXCjOhdMJpa2l8JosgTS9NykpygcccYwqYTWPOCuagtuw+FzyrJyyy3p5rFiCkDWONiexidxURxqp6FXYesWhqQ7pE5fwQQuHskddmyMIyfVAV3U68pTgFV6Y7/nEmTovQkrpxUDI+g7dKFyNFNlygWkl+y7ZWrtKBzzt/dl+Xa4=");
    string path = Path.Combine(Path.GetTempPath(), $"leyenda-sign-{Guid.NewGuid():N}.pdf");
    // a signature container made, signed in steps and time-stamped
    {
        SignatureContainer created = SignatureContainer.Create(ctx, ContainerKind.Extended,
            [("document.pdf", "%PDF-1.7\n"u8.ToArray()), ("notes/read me.txt", "n"u8.ToArray())],
            DateTimeOffset.FromUnixTimeSeconds(1798761600));
        Check(created is { Kind: ContainerKind.Extended, Signatures.Count: 0, Objects.Count: 2 });
        Check(created.Data.Length > 0 && created.Objects[1].Name == "notes/read me.txt");
        Check(Throws<LeyendaException>(() => SignatureContainer.Create(ctx, ContainerKind.Simple,
            [("a.txt", new byte[1]), ("b.txt", new byte[1])]))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => SignatureContainer.Create(ctx, ContainerKind.Extended,
            [("META-INF/x.xml", new byte[1])]))?.Status == Status.Argument);
        var options = new ContainerSigningOptions(leaf, SignatureKeyType.Ecdsa)
        {
            Chain = [root], Time = DateTimeOffset.FromUnixTimeSeconds(1798765200),
            Commitment = CommitmentType.ProofOfApproval, Country = "ES", Locality = "Sevilla",
        };
        byte[] stored;
        using (ContainerSigningSession s = created.PrepareSignature(ctx, options))
        {
            Check(s.Digest?.Length == 32 && s.DigestInfo is null && s.Signature is null && s.SignedAttributes is not null);
            Check(Encoding.UTF8.GetString(s.Manifest!).Contains("URI=\"notes/read%20me.txt\""));
            stored = s.Stored;
        }
        SignatureContainer signed;
        using (ContainerSigningSession s = ContainerSigningSession.Load(stored))
        {
            s.SetSignature(Enumerable.Repeat((byte)0x42, 64).ToArray(), rawEcdsa: true);
            Check(s.TimestampRequest is not null && s.Signature is not null);
            Check(Throws<LeyendaException>(() => s.SetTimestamp("x"u8))?.Status == Status.Format);
            signed = s.Write(ctx, created);
        }
        Check(signed.Signatures.Count == 1 && signed.Manifests.Count == 1);
        ContainerSignature g = signed.Signatures[0];
        Check(g is { Name: "META-INF/signature001.p7s", Digest: CheckResult.Passed, References: CheckResult.Passed,
                     Level: ContainerSignatureLevel.BaselineB }, g.ToString());
        Check(g.Covers.SequenceEqual([0, 1]) && signed.Manifests[0].References[0].Rootfile);
        Check(SignatureContainer.Open(ctx, signed.Data).Signatures.Count == 1);
        using (ValidationData v = signed.GetValidationData(ctx))
        {
            Check(v.Certificates.Count == 2 && v.Needs.Count > 0);
            Check(Throws<LeyendaException>(() => signed.ApplyValidationData(ctx, v, 0))?.Status == Status.Argument);
        }
        using (ContainerSigningSession a = signed.PrepareTimestamp(ctx))
        {
            Check(a.SignedAttributes is null && a.TimestampRequest is not null);
            Check(Encoding.UTF8.GetString(a.Manifest!).Contains("META-INF/signature001.p7s"));
            Check(Throws<LeyendaException>(() => a.Write(ctx, signed))?.Status == Status.Argument);
        }
        Check(Throws<LeyendaException>(() => created.PrepareTimestamp(ctx))?.Status == Status.Argument);
    }
    File.WriteAllBytes(path, BuildPdf());
    try
    {
        using (var doc = PdfDocument.Open(ctx, path))
        {
            Check(Throws<LeyendaException>(() => doc.PrepareSignature(new SigningOptions([1, 2], SignatureKeyType.Rsa)))?.Status == Status.Format);
            byte[] stored;
            using (SigningSession s = doc.PrepareSignature(new SigningOptions(leaf, SignatureKeyType.Ecdsa)
            {
                Chain = [root], Rect = (10, 10, 90, 40), Reason = "Aprobado", Time = DateTimeOffset.FromUnixTimeSeconds(1798761600),
                Policy = SignaturePolicy.Age1_9,
            }))
            {
                Check(s.SignedAttributes is [0x31, ..] && s.Digest.Length == 32 && s.DigestInfo is null && s.Signature is null);
                stored = s.Stored;
            }
            using (SigningSession s = SigningSession.Load(stored))
            {
                Check(Throws<LeyendaException>(() => s.SetSignature(new byte[63], rawEcdsa: true))?.Status == Status.Argument);
                s.SetSignature(Enumerable.Repeat((byte)0x21, 64).ToArray(), rawEcdsa: true);
                Check(s.Signature is { Length: > 1000 });
                s.Write(doc, path);
            }
            Check(doc.Signatures().Signatures is [{ FieldName: "Signature1", SubFilter: "ETSI.CAdES.detached", Reason: "",
                                                     Time: "D:20270101000000Z", CoversRevision: true }]);
            var sigCerts = doc.Signatures().Signatures[0].Certificates;
            Check(sigCerts.Count == 2 && sigCerts[0].AsSpan().SequenceEqual(leaf) && sigCerts[1].AsSpan().SequenceEqual(root));
            var certInfo = CertificateInfo.Read(leaf);
            Check(certInfo is { TaxId: "12345678Z", GivenName: "Ana", Surnames: "García Pérez", KeyType: SignatureKeyType.Ecdsa,
                            KeyBits: 256, Qualified: true, Qscd: true, QualifiedTypes: QualifiedTypes.ESign,
                            KeyUsage: KeyUsage.DigitalSignature | KeyUsage.NonRepudiation });
            Check(CertificateInfo.Read(root).IsCa);
            Check(doc.SigningCheck() is { SignedCount: 1, Certified: null, MaySign: true, MayCertify: false, DigestMismatches: 0,
                                          FirstNotAllowed: null });
            // the bytes hold; the value given is not a signature of them
            Check(doc.Signatures().Signatures[0] is { Digest: CheckResult.Passed, Value: CheckResult.Failed,
                                                      SigningCertificate: CheckResult.Passed });
            Check(doc.SigningCheck() is { ValueFailures: 1, FirstValueFailure: 0, ValuesUnchecked: 0 });
            try { CertificateInfo.Read(new byte[] { 0x30, 0 }); Check(false); }
            catch (LeyendaException certError) { Check(certError.Status == Status.Format); }
            // visible, on a new page, with an image and the tax id masked
            int pagesBefore = doc.PageCount;
            void SignVisible(int rotation)
            {
                using SigningSession v = doc.PrepareSignature(new SigningOptions(leaf, SignatureKeyType.Ecdsa)
                {
                    Chain = [root], Rect = (10, 10, 90, 40), NewPage = true,
                    Appearance = new SignatureAppearance
                    {
                        Text = "$$SUBJECTCN$$", Rotation = rotation, MaskTaxIds = true, UtcOffset = TimeSpan.FromHours(1),
                        Image = new StampImage.Rgba(new byte[] { 255, 0, 0, 255 }, 1, 1, 4),
                    },
                });
                v.SetSignature(Enumerable.Repeat((byte)0x21, 64).ToArray(), rawEcdsa: true);
                v.Write(doc, path);
            }
            Check(Throws<LeyendaException>(() => SignVisible(45))?.Status == Status.Argument);
            SignVisible(270);
            var visible = doc.Signatures().Signatures;
            Check(doc.PageCount == pagesBefore + 1 && visible.Count == 2 && visible[1].Widgets.Count == 1 &&
                  visible[1].Widgets[0].Page == pagesBefore);
            // long-term: what the signatures need, a time-stamp request, a document time-stamp session
            using (ValidationData val = doc.GetValidationData())
            {
                Check(val.Certificates.Count == 2);
                Check(val.Needs is [{ Kind: ValidationNeedKind.Revocation, OcspUrl: "http://ocsp.example.test", IssuerUrl: null }]);
                Check(val.Request(0) is [0x30, ..] && val.Request(9) is null);
                Check(Throws<LeyendaException>(() => val.Add(new byte[] { 1, 2 }))?.Status == Status.Format);
                val.Apply(doc);
                Check(Throws<LeyendaException>(() => val.Apply(doc))?.Status == Status.Argument);
            }
            doc.Save(path);
            using (SigningSession ts = doc.PrepareTimestamp("Archive"))
            {
                Check(ts.TimestampRequest is [0x30, ..] && ts.Digest.Length == 0);
                Check(Throws<LeyendaException>(() => ts.SetTimestamp(new byte[] { 1 }))?.Status == Status.Format);
            }
            Check(doc.Signatures().Signatures.All(x => !x.Timestamped));
        }
        using var again = PdfDocument.Open(ctx, path);
        Check(again.Signatures().Signatures.Count == 2);
    }
    finally
    {
        File.Delete(path);
    }
}

// ---- logical structure, marked content and images
{
    const string helv = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /MarkInfo << /Marked true >> /StructTreeRoot 5 0 R /Lang (en-US) >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /StructParents 0 /Resources << /Font << " + helv + " >> /XObject << /Im0 10 0 R >> /Properties << /fig << /MCID 2 >> >> >> >>",
        Strm("", "/H1 << /MCID 0 >> BDC BT /F1 20 Tf 40 700 Td (Title) Tj ET EMC " +
                 "/P << /MCID 1 >> BDC BT /F1 10 Tf 40 680 Td (Body text) Tj ET EMC " +
                 "/Figure /fig BDC q 100 0 0 50 40 500 cm /Im0 Do Q EMC " +
                 "/Artifact BMC BT /F1 8 Tf 40 20 Td (Footer) Tj ET EMC"),
        "<< /Type /StructTreeRoot /K 6 0 R /RoleMap << /Heading1 /H1 /MyPara /Para /Para /P >> >>",
        "<< /Type /StructElem /S /Document /P 5 0 R /K [7 0 R 8 0 R 9 0 R] >>",
        "<< /Type /StructElem /S /Heading1 /P 6 0 R /Pg 3 0 R /K 0 /T (Intro) >>",
        "<< /Type /StructElem /S /MyPara /P 6 0 R /Pg 3 0 R /K [1 << /Type /OBJR /Obj 11 0 R >>] /Lang (es-ES) /ActualText (Body text!) >>",
        "<< /Type /StructElem /S /Figure /P 6 0 R /Pg 3 0 R /K [<< /Type /MCR /MCID 2 >> 6 0 R] /Alt (A chart) /A << /O /Layout /BBox [140 550 40 500] >> >>",
        Strm("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8", "\x80\x80\x80\x80"),
        "<< /Type /Annot /Subtype /Link /Rect [0 0 1 1] >>",
    ]));
    DocumentStructure s = doc.Structure();
    Check(s.Marked && s.Elements.Count == 4);
    var e = s.Elements;
    Check(e[0] is { Type: "Document", Role: "Document", Parent: -1, Lang: "en-US" } && e[0].Items.Count == 3);
    Check(e[1] is { Type: "Heading1", Role: "H1", Title: "Intro", Parent: 0, Depth: 1, Page: 0, Lang: "en-US", HasBBox: false });
    Check(e[2] is { Type: "MyPara", Role: "P", Lang: "es-ES", ActualText: "Body text!" } && e[2].Items.Count == 2);
    Check(e[2].Items[0] == new StructItem(StructItemKind.Content, e[2].Items[0].Element, 0, 1, false, e[2].Items[0].ObjectNumber));
    Check(e[2].Items[1] is { Kind: StructItemKind.Object, ObjectNumber: 11 });
    Check(e[3] is { Role: "Figure", Alt: "A chart", HasBBox: true, X0: 40, Y0: 500, X1: 140, Y1: 550 } && e[3].Items.Count == 1);
    Check(e[3].Items[0] is { Kind: StructItemKind.Content, Mcid: 2, InForm: false });
    Check(e[0].Items[2] is { Kind: StructItemKind.Element, Element: 3 });

    using PdfPage page = doc.LoadPage(0);
    using PdfText text = page.Text();
    var body = text.FindMarkedContent(1);
    Check(body is { } b1 && text.Range(b1.Index, b1.Count) == "Body text");
    Check(text.FindMarkedContent(0) is { } t0 && text.Range(t0.Index, t0.Count) == "Title");
    Check(text.FindMarkedContent(2) is null && text.FindMarkedContent(1, body!.Value.Index + body.Value.Count) is null);
    Check(text.Char(text.Find("Footer")!.Value.Index).Mcid == -1 && text.Char(body!.Value.Index).Mcid == 1);
    Check(text.Blocks().Any(b => b.Element == 1) && text.Blocks().All(b => !b.RightToLeft));
    var images = page.Images();
    Check(images.Count == 1 && images[0] is { Mcid: 2, Width: 2, Height: 2, Stencil: false, X0: 40, Y0: 500, X1: 140, Y1: 550 });
}
{
    string gray = new(Enumerable.Range(0, 16).Select(i => (char)(i * 16)).ToArray());
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Resources << /XObject << /Im0 5 0 R /Fm0 6 0 R >> >> >>",
        Strm("", "q 200 0 0 200 100 150 cm /Im0 Do Q q 1 0 0 1 400 600 cm /Fm0 Do Q"),
        Strm("/Type /XObject /Subtype /Image /Width 4 /Height 4 /ColorSpace /DeviceGray /BitsPerComponent 8", gray),
        Strm("/Type /XObject /Subtype /Form /BBox [0 0 1 1] /Matrix [50 0 0 25 0 0] /Resources << /XObject << /Im0 5 0 R >> >>", "/Im0 Do"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    var images = page.Images();
    Check(images.Count == 2 && images[0] is { X0: 100, Y0: 150, X1: 300, Y1: 350, Width: 4, Height: 4, Stencil: false, Mcid: -1 });
    Check(images[1] is { X0: 400, Y0: 600, X1: 450, Y1: 625 } && images[1].Matrix.SequenceEqual([50.0, 0, 0, 25, 400, 600]));
}

// ---- content box
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R >>",
        Strm("", "0.93 0.88 0.72 rg 0 0 600 800 re f 0 g 100 200 50 60 re f"),
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 6 0 R >>",
        Strm("", "0.9 g 0 0 600 800 re f"),
    ]));
    using (PdfPage page = doc.LoadPage(0))
    {
        var b = page.ContentBox(resolution: 4);
        Check(b is { } r && Math.Abs(r.X0 - 100) <= 0.25 && Math.Abs(r.Y0 - 200) <= 0.25 && Math.Abs(r.X1 - 150) <= 0.25 &&
              Math.Abs(r.Y1 - 260) <= 0.25, $"{b}");
        Check(Throws<LeyendaException>(() => page.ContentBox(threshold: 0))?.Status == Status.Argument);
    }
    using (PdfPage empty = doc.LoadPage(1))
        Check(empty.ContentBox() is null);
}
// ---- erasers
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] >>",
    ]));
    string id = doc.AddInk(0, [new InkStroke(new float[] { 100, 400, 300, 400 })],
                           new InkStyle { Color = new RgbColor(1, 0, 0), Width = 2 });
    IReadOnlyList<Annotation> Annots()
    {
        using PdfPage page = doc.LoadPage(0);
        using PdfAnnotations list = page.Annotations();
        return list.ToList();
    }
    Annotation a0 = Annots()[0];
    Check(doc.Erase(0, [200, 350, 200, 450], EraseMode.Area) == 1);
    var cut = Annots();
    Check(cut.Count == 1 && cut[0].Name == id && Math.Abs(cut[0].X0 - a0.X0) < 0.5 && Math.Abs(cut[0].X1 - a0.X1) < 0.5);
    Check(doc.Erase(0, [90, 400, 310, 400]) == 1 && Annots().Count == 0);
    doc.Undo();
    Check(Annots().Count == 1);
    Check(doc.Erase(0, [10, 790]) == 0);
    Check(doc.Erase(0, [90, 400, 310, 400], highlightersOnly: true) == 0);
    Check(Throws<LeyendaException>(() => doc.Erase(0, [200, 400], radius: 0))?.Status == Status.Argument);
    var zigzag = new float[20];
    for (int i = 0; i < 10; ++i) (zigzag[2 * i], zigzag[2 * i + 1]) = (i % 2 * 40, i);
    Check(InkStroke.IsScribble(zigzag) && !InkStroke.IsScribble([0, 0, 40, 0]));
}
// ---- ink snapped to text
{
    // every character 10 units wide: "brave" spans x 70 to 120
    string font = "/F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica /FirstChar 32 /LastChar 126 /Widths [" +
                  string.Join(" ", Enumerable.Repeat("500", 95)) + "] >>";
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        $"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Resources << /Font << {font} >> >> >>",
        Strm("", "BT /F1 20 Tf 10 80 Td (Hello brave world) Tj ET"),
    ]));
    var stroke = new float[48];
    for (int i = 0; i < 24; ++i) (stroke[2 * i], stroke[2 * i + 1]) = (72 + 2 * i, 78 + (i % 2 == 0 ? 0.4f : -0.4f));
    InkSnap? snap;
    using (PdfPage page = doc.LoadPage(0))
    {
        using (PdfText text = page.Text())
        {
            snap = text.SnapInk(stroke);
            Check(snap is { Kind: MarkupKind.Underline } && snap.Quads.Count == 1);
            Check(snap is not null && text.Range(snap.First, snap.Count) == "brave");
            Check(text.SnapInk([200, 400, 260, 400]) is null);
        }
        Check(page.SnapInkToImageText([200, 400, 260, 400]) is null);
    }
    if (snap is not null)
    {
        string ink = doc.AddInk(0, [new InkStroke(stroke)], new InkStyle { Color = new RgbColor(1, 0, 0), Width = 1 });
        string id = doc.SnapInk(0, ink, snap);
        IReadOnlyList<Annotation> Annots()
        {
            using PdfPage page = doc.LoadPage(0);
            using PdfAnnotations list = page.Annotations();
            return list.ToList();
        }
        var a = Annots();
        Check(a.Count == 1 && a[0].Type == "Underline" && a[0].Name == id && a[0].Snapped);
        Check(doc.UnsnapInk(0, id) == ink);
        var b = Annots();
        Check(b.Count == 1 && b[0].Type == "Ink" && !b[0].Snapped);
        Check(Throws<LeyendaException>(() => doc.UnsnapInk(0, ink))?.Status == Status.Argument);
    }
}

// ---- ink text
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] >>",
    ]));
    string id = doc.AddInk(0, [new InkStroke(new float[] { 100, 400, 300, 400 })]);
    static Quad At(double x) => new(x, 410, x + 50, 410, x, 390, x + 50, 390);
    doc.SetInkText(0, id, [new InkWord("Café", At(100)), new InkWord("con", At(160)), new InkWord("leche", At(220))]);
    using (PdfPage page = doc.LoadPage(0))
    using (PdfAnnotations list = page.Annotations())
    {
        Check(list[0].Contents == "Café con leche");
        Check(list[0].InkWords.Count == 3 && list[0].InkWords[2] == new InkWord("leche", At(220)));
        var found = list.Find("cafe con");
        Check(found.Count == 1 && found[0].Annotation == 0 && found[0].FirstWord == 0 && found[0].WordCount == 2);
        Check(list.Find("cafe", new SearchOptions { MatchDiacritics = true }).Count == 0);
    }
    doc.SetInkText(0, id, []);
    using (PdfPage page = doc.LoadPage(0))
    using (PdfAnnotations list = page.Annotations())
        Check(list.Find("cafe con").Count == 0);
    string sq = doc.AddMarkup(0, new Markup(MarkupKind.Square) { X0 = 100, Y0 = 100, X1 = 200, Y1 = 150 });
    Check(Throws<LeyendaException>(() => doc.SetInkText(0, sq, [new InkWord("x", At(100))]))?.Status == Status.Argument);
}

// ---- ink shapes
{
    InkShape? line = InkShape.Fit([new InkStroke(new float[] { 10, 10, 50, 30, 90, 50 })]);
    Check(line is { Kind: InkShapeKind.Line } && line.Points.Length == 4);

    float[][] corners = [[20, 20], [80, 20], [80, 60], [20, 60]];
    var xy = new List<float>();
    for (int c = 0; c < 4; ++c)
    {
        float[] a = corners[c], b = corners[(c + 1) % 4];
        for (int i = 0; i < 20; ++i)
        {
            float t = i / 20f, w = i % 2 == 0 ? 0.75f : -0.75f;
            xy.Add(a[0] + (b[0] - a[0]) * t + (a[1] == b[1] ? 0 : w));
            xy.Add(a[1] + (b[1] - a[1]) * t + (a[1] == b[1] ? w : 0));
        }
    }
    xy.Add(20);
    xy.Add(20);
    InkShape? rect = InkShape.Fit([new InkStroke(xy.ToArray())]);
    Check(rect is { Kind: InkShapeKind.Rectangle, Level: true });
    if (rect is not null)
    {
        Check(Math.Abs(rect.Box.X0 - 20) < 3 && Math.Abs(rect.Box.Y0 - 20) < 3 && Math.Abs(rect.Box.X1 - 80) < 3 &&
              Math.Abs(rect.Box.Y1 - 60) < 3);
        using var doc = PdfDocument.Open(ctx, Build([
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
        ]));
        string id = doc.AddShape(0, rect, new RgbColor(0, 0, 1), 2);
        using PdfPage page = doc.LoadPage(0);
        using PdfAnnotations list = page.Annotations();
        Check(list.Count == 1 && list[0].Name == id && list[0].Type == "Square");
    }

    uint seed = 12345;
    var scrawl = new float[80];
    for (int i = 0; i < scrawl.Length; ++i)
    {
        seed = unchecked(seed * 1103515245 + 12345);
        scrawl[i] = (seed >> 16) % 100;
    }
    Check(InkShape.Fit([new InkStroke(scrawl)]) is null);
    Check(Throws<ArgumentException>(() => InkShape.Fit([])) is not null);
}

// ---- annotation geometry: lasso, transform, restyle
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] >>",
    ]));
    string id = doc.AddInk(0, [new InkStroke(new float[] { 100, 400, 300, 400, 500, 400 })],
                           new InkStyle { Color = new RgbColor(1, 0, 0), Width = 4 });
    Annotation Ink()
    {
        using PdfPage page = doc.LoadPage(0);
        using PdfAnnotations list = page.Annotations();
        return list[0];
    }
    using (PdfPage page = doc.LoadPage(0))
    using (PdfAnnotations list = page.Annotations())
    {
        Check(list.Lasso([50, 350, 550, 350, 550, 450, 50, 450]) is [0]);
        Check(list.Lasso([0, 0, 10, 0, 10, 10]).Count == 0);
    }
    Annotation a0 = Ink();
    doc.TransformAnnotations(0, [id], [1, 0, 0, 1, 5, -10]);
    Annotation a1 = Ink();
    Check(Math.Abs(a1.X0 - a0.X0 - 5) < 0.01 && Math.Abs(a1.Y0 - a0.Y0 + 10) < 0.01 && Math.Abs(a1.X1 - a0.X1 - 5) < 0.01 &&
          Math.Abs(a1.Y1 - a0.Y1 + 10) < 0.01, $"{a1.X0} {a1.Y0} from {a0.X0} {a0.Y0}");
    doc.Undo();
    Check(Ink() is var back && back.X0 == a0.X0 && back.Y1 == a0.Y1);
    doc.RestyleAnnotations(0, [id], color: new RgbColor(0, 0, 1), width: 8);
    Annotation a2 = Ink();
    Check(a2.Color == new RgbColor(0, 0, 1) && a2.Y1 - a2.Y0 > a0.Y1 - a0.Y0, $"{a2.Color} {a2.Y1 - a2.Y0}");
    Check(Throws<LeyendaException>(() => doc.RestyleAnnotations(0, [id]))?.Status == Status.Argument);
    string line = doc.AddMarkup(0, new Markup(MarkupKind.Line) { Points = new float[] { 10, 10, 90, 90 } });
    Check(Throws<LeyendaException>(() => doc.RestyleAnnotations(0, [id, line], opacity: 0.5f))?.Status == Status.Unsupported);

    using var textDoc = PdfDocument.Open(ctx, tmp);
    using PdfPage textPage = textDoc.LoadPage(0);
    using PdfText text = textPage.Text();
    PageBox b = textPage.Box;
    Check(text.Lasso([b.X0, b.Y0, b.X1, b.Y0, b.X1, b.Y1, b.X0, b.Y1]).Count >= 1);
}
// ---- OCR
{
    using var doc = PdfDocument.Open(ctx, tmp);
    string seen = "";
    OcrWord Word(string text, double x0, double x1) => new(text, new Quad(x0, 10, x1, 10, x1, 25, x0, 25), 0.9f);
    IReadOnlyList<OcrWord> Fake(RenderedImage image, string? languages, CancelToken? cancel)
    {
        seen = $"{image.Width}x{image.Height} {image.Rgba.Length} {languages}";
        return [Word("Zebra", 10, 60), Word("Quokka", 70, 130)];
    }
    Check(doc.OcrInfo(0) is null);
    int done = doc.Ocr(0, 1, Fake, "Fake", "1.0", resolution: 1, languages: "en", pages: OcrPages.All);
    int w = (int)Math.Ceiling(doc.PageBox(0).X1 - doc.PageBox(0).X0);
    Check(done == 1 && seen.StartsWith($"{w}x") && seen.EndsWith(" en"), $"{done} {seen}");
    using (PdfPage page = doc.LoadPage(0))
    using (PdfText text = page.Text())
        Check(text.ToString().Contains("Zebra") && text.ToString().Contains("Quokka"), text.ToString());
    Check(doc.OcrInfo(0) is { Provider: "Fake", Version: "1.0", Words: 2, Languages: "en", Deterministic: false },
          $"{doc.OcrInfo(0)}");
    doc.RemoveOcr(0);
    Check(doc.OcrInfo(0) is null);
    Check(Throws<ArithmeticException>(() => doc.Ocr(0, 1, (_, _, _) => throw new ArithmeticException(), "Fake",
                                                    resolution: 1, pages: OcrPages.All)) is not null);
    Check(Throws<LeyendaException>(() => doc.Ocr(0, 1, (_, _, _) => throw new LeyendaException(Status.Unsupported, "no"),
                                                 "Fake", resolution: 1, pages: OcrPages.All))?.Status == Status.Unsupported);
    Check(doc.OcrInfo(0) is null);
    Check(Throws<LeyendaException>(() => doc.Ocr(0, 1, Fake, "", pages: OcrPages.All))?.Status == Status.Argument);
}
// ---- scan crops
{
    using var doc = PdfDocument.Open(ctx, tmp);
    using (PdfPage page = doc.LoadPage(0))
    {
        PageBox b = page.Box;
        PageRect c = page.ScanCrop();
        Check(c.X1 > c.X0 && c.Y1 > c.Y0 && c.X0 >= b.X0 && c.Y0 >= b.Y0 && c.X1 <= b.X1 && c.Y1 <= b.Y1, $"{c} {b}");
        Check(Throws<LeyendaException>(() => page.ScanCrop(margin: -1))?.Status == Status.Argument);
    }
    PageRect[] crops = doc.ScanCrops(0, 1);
    Check(crops.Length == 1 && crops[0].X1 > crops[0].X0 && crops[0].Y1 > crops[0].Y0);
    Check(Throws<LeyendaException>(() => doc.ScanCrops(0, 0))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.ScanCrops(0, doc.PageCount + 1))?.Status == Status.Argument);
}

// ---- measurement
{
    const string vp = "/VP [<< /Type /Viewport /BBox [0 0 300 300] /Name (Plan) /Measure << /Type /Measure /Subtype /RL " +
        "/R (1 in = 36 ft) /X [<< /U (ft) /C 0.5 >>] /D [<< /U (ft) /C 0.5 >>] /A [<< /U (sq ft) /C 0.25 >>] >> >> " +
        "<< /Type /Viewport /BBox [300 300 600 700] /Name (Map) /Measure << /Type /Measure /Subtype /GEO " +
        "/LPTS [0 1 0 0 1 0 1 1] /GPTS [41 2 40 2 40 3 41 3] /PDU [/KM /SQKM /DEG] >> >>]";
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] " + vp + " >>",
    ]));
    using PdfPage page = doc.LoadPage(0);
    var vps = page.Viewports();
    Check(vps.Count == 2 && vps[0].Kind == MeasureKind.Scale && vps[0].Ratio == "1 in = 36 ft" && vps[1].LengthUnits == "km");
    Check(page.ViewportAt(400, 400) == 1);
    var len = page.MeasureLength(0, 0, 30, 40);
    Check(len.Kind == MeasureKind.Scale && Math.Abs(len.Value - 25) < 1e-9 && len.Units == "ft");
    Check(Math.Abs(page.MeasureArea(0, 0, 30, 0, 30, 40).Value - 150) < 1e-9);
    var p = page.MeasurePoint(450, 700);
    Check(p.Kind == MeasureKind.Geo && Math.Abs(p.Latitude - 41) < 1e-9 && Math.Abs(p.Longitude - 2.5) < 1e-9);
    var q = page.PointAt(40.5, 2.5, 1);
    Check(Math.Abs(q.X - 450) < 1e-9 && Math.Abs(q.Y - 500) < 1e-9);
    Check(Math.Abs(page.MeasureLength(300, 700, 300, 300).Value - 111.0443) < 0.0005);
}

// ---- visual diff
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 4 0 R >>",
        "<< /Length 25 >> stream\n0 0 1 rg 20 20 60 40 re f\nendstream",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents 6 0 R >>",
        "<< /Length 48 >> stream\n0 0 1 rg 20 20 60 40 re f 0 g 100 100 30 30 re f\nendstream",
    ]));
    using PdfPage a = doc.LoadPage(0), b = doc.LoadPage(1);
    Check(a.Diff(a).Regions.Count == 0);
    var d = a.Diff(b);
    Check(d.Regions.Count == 1 && d.Regions[0].Kind == DiffKind.Added && d.Regions[0].Pixels == 3600);
    Check(Math.Abs(d.Regions[0].X0 - 100) < 0.75 && d.Mask.Length == d.Width * d.Height);
    Check(d.Mask.Count(v => v == (byte)DiffKind.Added) == 3600);
    Check(b.Diff(a).Regions[0].Kind == DiffKind.Removed);
    Throws<LeyendaException>(() => a.Diff(b, new DiffOptions { Threshold = 0 }));
}

// ---- handwriting
{
    // joined-up writing: words of loops (a prolate cycloid) whose heights and baseline wander
    uint seed = 7;
    double Rnd()
    {
        seed = unchecked(seed * 1103515245 + 12345);
        return ((seed >> 16) & 0x7fff) / 32767.0;
    }
    var cursive = new System.Text.StringBuilder("0.1 0.2 0.7 RG 1 w 1 J 1 j ");
    double x = 40;
    for (int w = 0; w < 5; ++w)
    {
        int loops = 3 + (int)(Rnd() * 4);
        double drift = (Rnd() - 0.5) * 3;
        for (int i = 0; i <= loops * 16; ++i)
        {
            double t = i * 2 * Math.PI / 16, h = 5 + 3 * Math.Sin(t * 0.37 + w) + 2 * Rnd();
            cursive.Append(string.Format(System.Globalization.CultureInfo.InvariantCulture, i == 0 ? "{0:F2} {1:F2} m " : "{0:F2} {1:F2} l ",
                x + 1.1 * t - 2.2 * Math.Sin(t), 150 + drift * t / (loops * 6.28) + h * 0.5 * (1 - Math.Cos(t))));
        }
        cursive.Append("S ");
        x += 1.1 * loops * 6.28 + 9;
    }
    // print in a Type 3 font of stroked letter shapes (drawn without substitute fonts)
    string lower = string.Join(" ", "abcdefghijklmnopqrstuvwxyz".Select(ch => "bdfhklt".Contains(ch) ? "/t" : "/x"));
    string font = "/F1 << /Type /Font /Subtype /Type3 /FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] " +
                  "/CharProcs << /x 5 0 R /t 6 0 R /sp 7 0 R >> /Encoding << /Type /Encoding /Differences [32 /sp 65 " +
                  string.Join(" ", Enumerable.Repeat("/t", 26)) + $" 97 {lower}] >> /FirstChar 32 /LastChar 122 " +
                  $"/Widths [{string.Join(" ", Enumerable.Range(32, 91).Select(c => c == 32 ? "280" : "560"))}] >>";
    string text = "BT /F1 12 Tf 40 250 Td (The quick brown fox jumps) Tj 0 -20 Td (over the lazy dog again) Tj " +
                  "0 -20 Td (and runs into the woods) Tj ET";
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        $"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Resources << /Font << {font} >> >> >>",
        Strm("", $"{text} {cursive}"),
        Strm("", "560 0 0 0 480 520 d1 60 0 70 520 re f 350 0 70 520 re f 60 450 360 70 re f"),
        Strm("", "560 0 0 0 480 720 d1 60 0 70 720 re f 350 0 70 520 re f 60 450 360 70 re f"),
        Strm("", "280 0 d0"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    Check(page.Handwriting().Count == 0);
    var regions = page.Handwriting(resolution: 3, allPages: true);
    Check(regions.Any(r => !r.Handwritten && Math.Abs((r.Rect.Y0 + r.Rect.Y1) / 2 - 254) < 6));
    // the printed rows span y 208 to 262
    Check(!regions.Any(r => r.Handwritten && r.Rect.Y1 > 208 && r.Rect.Y0 < 262));
    Check(regions.All(r => r.Rect.X0 <= r.Rect.X1 && r.Rect.Y0 <= r.Rect.Y1 && r.Confidence >= 0.5f && r.Confidence <= 1));
    Check(Throws<LeyendaException>(() => page.Handwriting(resolution: -1))?.Status == Status.Argument);
}

// ---- text lines of images
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 400] /Contents 4 0 R >>",
        Strm("", "1 0 0 rg 0 0 300 400 re f"),
    ]));
    using (PdfPage page = doc.LoadPage(0))
    {
        Check(page.ImageTextLines().Lines.Count == 0);
        Check(Throws<LeyendaException>(() => page.ImageTextLines(resolution: 0))?.Status == Status.Argument);
    }
    var grey = new byte[400 * 120];
    Array.Fill(grey, (byte)230);
    for (int r = 0; r < 3; ++r)  // baselines at rows 30, 65, 100; a space every sixth mark
        for (int k = 0, x = 10; k < 24; ++k)
        {
            int h = k % 5 == 1 ? 18 : 12, wd = 2 + k % 3;
            for (int y = 30 + 35 * r - h; y < 30 + 35 * r; ++y) grey.AsSpan(y * 400 + x, wd).Fill(20);
            x += wd + (k % 6 == 5 ? 12 : 3);
        }
    var t = ImageTextLines.FromGrey(grey, 400, 120, 400);
    Check(t.Lines.Count == 3 && t.Words.Count == 12, $"{t.Lines.Count} lines, {t.Words.Count} words");
    var l = t.Lines[1];
    Check(l.FirstWord == 4 && l.WordCount == 4 && t.Words[4].Line == 1);
    Check(l.By0 > 64 && l.By0 < 66 && l.XHeight > 11 && l.XHeight < 13, $"{l}");
    Check(Throws<LeyendaException>(() => ImageTextLines.FromGrey(grey, 400, 120, 100))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => ImageTextLines.FromGrey(grey, 400, 121, 400))?.Status == Status.Argument);
}

// ---- loading in pieces
{
    var big = new StringBuilder("0 0 1 RG ");
    for (int i = 0; big.Length < 300_000; ++i) big.Append($"{i % 600} {i * 7 % 800} m {i * 3 % 600} {i * 11 % 800} l S\n");
    string Page(int contents) => $"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents {contents} 0 R >>";
    string Content(string c) => $"<< /Length {c.Length} >> stream\n{c}\nendstream";
    byte[] bytes = Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>",
        Page(4), Content("1 0 0 rg 100 100 200 200 re f"),
        Page(6), Content("0 1 0 rg 100 100 200 200 re f"),
        Page(8), Content(big.ToString()),
    ]);
    using var whole = PdfDocument.Open(ctx, bytes);
    using var loader = new Loader(ctx, bytes.Length);
    bool Serve()
    {
        var need = loader.Needed;
        foreach (var r in need) loader.Add(r.Offset, bytes.AsSpan((int)r.Offset, (int)r.Length));
        return need.Count > 0;
    }
    PdfDocument? doc = null;
    for (int k = 0; k < 32 && (doc = loader.Open()) == null && Serve(); ++k) { }
    Check(doc != null);
    using (doc)
    {
        var e = Throws<LeyendaException>(() => doc!.LoadPage(2));
        Check(e?.Status == Status.Pending);
        for (int k = 0; k < 32 && !doc!.IsPageReady(1) && Serve(); ++k) { }
        Check(doc!.IsPageReady(1) && loader.Received < bytes.Length / 2 && !loader.IsComplete);
        using PdfPage a = doc.LoadPage(1), b = whole.LoadPage(1);
        Check(a.Render(60).Rgba.AsSpan().SequenceEqual(b.Render(60).Rgba));
        loader.Add(0, bytes);
        Check(loader.IsComplete && loader.Needed.Count == 0 && doc.IsPageReady(2));
    }
}

// ---- display profile
{
    byte[] linear = Convert.FromBase64String(
        "AAACTGxjbXMCEAAAbW50clJHQiBYWVogB+oADAAUABIAIQA0YWNzcEFQUEwAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAPbWAAEAAAAA0y1sY21zAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAALZGVzYwAAAQgAAABwY3BydAAAAXgAAAAhd3RwdAAAAZwAAAAUY2hhZAAAAbAAAAAsclhZWgAAAdwAAAAUYlhZWgAAAfAAAAAUZ1hZWgAAAgQAAAAUclRSQwAAAhgAAAAOZ1RSQwAAAhgAAAAOYlRSQwAAAhgAAAAOY2hybQAAAigAAAAkZGVzYwAAAAAAAAAHTGluZWFyAAAAAAAAAAAHAEwAaQBuAGUAYQByAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAHRleHQAAAAATm8gY29weXJpZ2h0LCB1c2UgZnJlZWx5AAAAAFhZWiAAAAAAAAD21gABAAAAANMtc2YzMgAAAAAAAQxCAAAF3v//8yUAAAeTAAD9kP//+6H///2iAAAD3AAAwG5YWVogAAAAAAAAb6AAADj1AAADkFhZWiAAAAAAAAAknwAAD4QAALbDWFlaIAAAAAAAAGKXAAC3hwAAGNljdXJ2AAAAAAAAAAEBAAAAY2hybQAAAAAAAwAAAACj1wAAVHsAAEzNAACZmgAAJmYAAA9c");
    using var display = DisplayProfile.Create(linear);
    uint grey = display.Color(0x808080);
    Check(!display.IsSrgb && display.Name == "Linear" && Math.Abs((int)(grey & 0xFF) - 0x37) <= 2 && grey == (grey & 0xFF) * 0x010101u);
    Check(display.Color(0xFFFFFF) == 0xFFFFFF);
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R >>",
        "<< /Length 23 >> stream\n0.5 g 0 0 600 800 re f\nendstream",
    ]));
    using PdfPage page = doc.LoadPage(0);
    var buf = new byte[10 * 4];
    page.Render(buf, 10, 1, 40, [1, 0, 0, -1, 0, 400], options: new RenderOptions { Display = display });
    Check(Math.Abs(buf[0] - (int)(grey & 0xFF)) <= 1);
    Throws<LeyendaException>(() => DisplayProfile.Create(new byte[200]));
}

// ---- snapping
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R >>",
        Strm("", "50 50 m 150 150 l S 50 150 m 150 50 l S"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    Check(page.Snap(103, 98, 6) is { Kind: SnapKinds.Intersection } c && Math.Abs(c.X - 100) < 1e-9 && Math.Abs(c.Y - 100) < 1e-9);
    Check(page.Snap(53, 52, 6) is { Kind: SnapKinds.Endpoint });
    Check(page.Snap(103, 98, 6, SnapKinds.Endpoint) is null && page.Snap(300, 300, 6) is null);
}

// ---- object at a point
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R >>",
        Strm("", "1 0 0 rg 100 100 50 50 re f 0 0 1 RG 3 w 0 125 m 200 125 l S"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    var line = page.ObjectAt(120, 126);
    Check(line is { Kind: PageObjectKind.Path, Stroked: true, StrokeColor: 0xFF0000FF } l && Math.Abs(l.LineWidth - 3) < 1e-9);
    Check(page.ObjectAt(120, 140) is { Filled: true, FillColor: 0xFFFF0000, Layer: null });
    Check(page.ObjectAt(300, 300) is null && page.ObjectAt(205, 125, 6) is not null);
}

// ---- stored thumbnails
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R 6 0 R] /Count 4 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 7 0 R >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 8 0 R >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 20] /Thumb 9 0 R >>",
        Strm("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8", "\xff\x00\x00\x00\x00\xff"),
        Strm("/Width 2 /Height 1 /ColorSpace [/Indexed /DeviceRGB 1 <00ff00ffffff>] /BitsPerComponent 8", "\x00\x01"),
        Strm("/Width 2 /Height 1 /ColorSpace /DeviceRGB /BitsPerComponent 8", ""),
    ]));
    Check(doc.ThumbnailSize(0) == (2, 1));
    Check(doc.ThumbnailSize(1) is null && doc.Thumbnail(1, 2) is null);
    Check(Throws<LeyendaException>(() => doc.ThumbnailSize(4))?.Status == Status.Argument);
    RenderedImage? t = doc.Thumbnail(0, 2, 1);
    Check(t is { Width: 2, Height: 1 } && t.Rgba.SequenceEqual(new byte[] { 255, 0, 0, 255, 0, 0, 255, 255 }));
    t = doc.Thumbnail(0, 4);  // the stored aspect ratio
    Check(t is { Width: 4, Height: 2 } && t.Rgba.Length == 4 * 2 * 4);
    Check(t!.Rgba.Take(4).SequenceEqual(new byte[] { 255, 0, 0, 255 }) && t.Rgba.Skip(12).Take(4).SequenceEqual(new byte[] { 0, 0, 255, 255 }));
    Check(doc.Thumbnail(0, 5) is { Height: 3 } && doc.Thumbnail(0, 1) is { Height: 1 });
    Check(doc.Thumbnail(0, 1, 1)!.Rgba.SequenceEqual(new byte[] { 128, 0, 128, 255 }));
    Check(doc.Thumbnail(2, 2)!.Rgba.SequenceEqual(new byte[] { 0, 255, 0, 255, 255, 255, 255, 255 }));
    Check(Throws<LeyendaException>(() => doc.Thumbnail(3, 2))?.Status == Status.Format);
    Throws<ArgumentOutOfRangeException>(() => doc.Thumbnail(0, 0));
    Throws<ArgumentOutOfRangeException>(() => doc.Thumbnail(0, 2, 0));
}

// ---- text: hit testing, words, selection and fonts
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R /Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >> >> >> >>",
        Strm("", "BT /F1 20 Tf 72 700 Td [(Hello) -400 (World)] TJ ( again) Tj 0 -24 Td (second line) Tj 0 -200 Td (Far \\351t\\351) Tj ET"),
    ]));
    using PdfPage page = doc.LoadPage(0);
    using PdfText text = page.Text();
    Check(text.ToString() == "Hello World again\nsecond line\n\nFar été", text.ToString());
    int w = text.Find("world")!.Value.Index;
    TextChar c = text.Char(w);
    Check(text.Hit((c.Quad[0] + c.Quad[4]) / 2, (c.Quad[1] + c.Quad[5]) / 2) == w);
    Check(text.Hit(300, 400, 5) is null && text.Hit(71, 705, 5) == 0);
    Check(text.Word(w + 2) == (w, 5) && text.Word(5) is null);  // 5: the space between the words
    int from = text.Find("again")!.Value.Index;
    var quads = text.Selection(from, text.Find("line")!.Value.Index + 4 - from);
    Check(quads.Count == 2 && quads[1].Y0 < quads[0].Y0 - 20);
    Check(text.Selection(0, 0).Count == 0);
    TextFont? font = text.Font(c.Font);
    Check(font is { } f && f.Name.Contains("Helvetica") && f.Style.HasFlag(FontStyle.Bold), font?.ToString() ?? "");
    Check(text.Font(1000) is null);
}

// ---- fonts
{
    // without installed fonts: the substitutes' names are the same on every machine
    using var own = new LeyendaContext(systemFonts: false);
    using var doc = PdfDocument.Open(own, Build([
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [] /DR << /Font << /ZaDb 9 0 R >> >> >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Resources << /Font << /A 4 0 R /B 5 0 R /C 6 0 R >> >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-BoldOblique >>",
        "<< /Type /Font /Subtype /Type0 /BaseFont /KozMin /Encoding /UniJIS-UCS2-H >>",
        "<< /Type /Font /Subtype /Type0 /BaseFont /X /Encoding 7 0 R /DescendantFonts [8 0 R] >>",
        Strm("/Type /CMap /CMapName /Custom-H", "begincmap endcmap"),
        "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /ABCDEF+X /FontDescriptor << /Flags 1 >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /ZapfDingbats >>",
    ]));
    var fonts = doc.Fonts();
    Check(fonts.Count == 4, string.Join("; ", fonts));
    Check(fonts[0] is { Name: "Helvetica-BoldOblique", Type: FontType.Type1, Embedded: false, Substitute: "texgyreheros-bolditalic", SubstituteAvailable: false, Page: 0 });
    Check(fonts[1] is { Type: FontType.Type0, Composite: true, Embedded: false, Encoding: "UniJIS-UCS2-H" });
    Check(fonts[2] is { Type: FontType.CidType0, Encoding: "Custom-H", Substitute: "LiberationMono-Regular" });
    Check(fonts[3] is { Name: "ZapfDingbats", Page: -1 });
}

// ---- repairs, problems and dropped content
{
    const string content = "BT /F1 12 Tf 10 10 Td (Hi) Tj ET q 20 0 0 20 50 50 cm /Im1 Do Q /X1 Do 0 0 m 10 10 l S\n";
    byte[] Doc(string c) => Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Resources << /Font << /F1 5 0 R >> /XObject << /X1 6 0 R /Im1 7 0 R >> >> /Contents 4 0 R >>",
        Strm("", c),
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        Strm("/Type /XObject /Subtype /Form /BBox [0 0 10 10]", "0 0 5 5 re f"),
        Strm("/Type /XObject /Subtype /Image /Width 2 /Height 2 /ColorSpace /DeviceGray /BitsPerComponent 8", "\x00\xff\xff\x00"),
    ]);
    (IReadOnlyList<Repair> Repairs, PageProblems Problems, DroppedContent Dropped) Inspect(byte[] file)
    {
        using var doc = PdfDocument.Open(ctx, file);
        doc.CompletePages();
        using PdfPage page = doc.LoadPage(0);
        page.Render(64);
        return (doc.Repairs(), page.Problems, page.Dropped);
    }
    byte[] healthy = Doc(content);
    var ok = Inspect(healthy);
    Check(ok.Repairs.Count == 0 && ok.Problems == PageProblems.None && ok.Dropped == DroppedContent.None);
    string text = Encoding.Latin1.GetString(healthy);
    var cut = Inspect(Encoding.Latin1.GetBytes(text[..text.IndexOf("startxref")]));
    Check(cut.Repairs.SequenceEqual([new Repair(RepairCode.XrefRebuilt, 1), new Repair(RepairCode.Truncated, 1)]), string.Join(", ", cut.Repairs));
    Check(Inspect(Doc(content + "/X9 Do\n")).Problems == PageProblems.MissingResource);
    Check(Inspect(Doc(content + "0 0 m 10 10 lx S\n")).Problems == PageProblems.ContentSyntax);

    var objects = new List<string>
    {
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Contents 4 0 R /Resources << /XObject << /F 5 0 R >> >> >>",
        Strm("", "/F Do"),
    };
    for (int k = 0; k < 70; ++k)  // past the form depth limit of 64
        objects.Add(Strm($"/Type /XObject /Subtype /Form /BBox [0 0 100 100] /Resources << /XObject << /F {6 + k} 0 R >> >>",
                         k == 69 ? "0 0 1 1 re f" : "/F Do"));
    Check(Inspect(Build(objects)).Dropped.HasFlag(DroppedContent.FormDepth));
}

// ---- revisions
{
    byte[] baseFile = Build([
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [4 0 R] >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots [4 0 R] >>",
        "<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R >>",
    ]);
    string text = Encoding.Latin1.GetString(baseFile);
    int startxref = text.LastIndexOf("startxref", StringComparison.Ordinal);
    int prev = int.Parse(text[(startxref + 9)..].Trim().Split('\n')[0]);
    var sb = new StringBuilder(text);
    int obj = sb.Length;
    sb.Append("4 0 obj\n<< /FT /Tx /T (Name) /Subtype /Widget /Rect [10 150 90 170] /P 3 0 R /V (Ana) >>\nendobj\n");
    int xref = sb.Length;
    sb.Append($"xref\n4 1\n{obj:D10} 00000 n \ntrailer\n<< /Size 5 /Root 1 0 R /Prev {prev} >>\nstartxref\n{xref}\n%%EOF\n");
    byte[] file = Encoding.Latin1.GetBytes(sb.ToString());

    var doc = PdfDocument.Open(ctx, file);
    IReadOnlyList<Revision> revs = doc.Revisions();
    Check(revs.Count == 2, string.Join(",", revs));
    if (revs.Count == 2)
    {
        Check(revs[0].Length == (ulong)baseFile.Length, revs[0].ToString());
        Check(revs[1] is { Objects: 1, Freed: 0 } && revs[1].Length == (ulong)file.Length, revs[1].ToString());
    }
    Check(doc.FormFields().Single(f => f.Name == "Name").Value == "Ana");
    Check(Throws<LeyendaException>(() => doc.OpenRevision(2))?.Status == Status.Argument);
    Check(Throws<LeyendaException>(() => doc.OpenRevision(-1))?.Status == Status.Argument);
    using PdfDocument first = doc.OpenRevision(0);
    doc.Dispose();  // the revision keeps the bytes alive
    Check(first.Revisions().Count == 1);
    Check(first.FormFields().Single(f => f.Name == "Name").Value == "");
    Check(first.PageCount == 1);
    Check(Throws<LeyendaException>(() => first.OpenRevision(1))?.Status == Status.Argument);
}

// ---- viewer preferences and file state
{
    using var doc = PdfDocument.Open(ctx, Build([
        "<< /Type /Catalog /Pages 2 0 R /PageLayout /TwoColumnRight /PageMode /UseOutlines /ViewerPreferences << /Direction /R2L /DisplayDocTitle true /FitWindow true /HideToolbar true /HideMenubar false /HideWindowUI true >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>",
    ]));
    Check(doc.ViewerPreferences == new ViewerPreferences(true, PageLayout.TwoColumnRight, PageMode.Outlines, true, true, true, false, true),
          doc.ViewerPreferences.ToString());
    using var plain = PdfDocument.Open(ctx, BuildPdf());
    Check(plain.ViewerPreferences == default && plain.FileState == FileState.Unknown);  // from memory
}
{
    string path = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-state-{Environment.ProcessId}.pdf");
    File.WriteAllBytes(path, BuildPdf());
    using (var doc = PdfDocument.Open(ctx, path))
    {
        Check(doc.FileState == FileState.Unchanged);
        if (!OperatingSystem.IsWindows())  // an open (mapped) file cannot be written there
        {
            using (var f = new FileStream(path, FileMode.Append)) f.Write("% appended\n"u8);
            Check(doc.FileState == FileState.Changed);
            File.Delete(path);
            Check(doc.FileState == FileState.Missing);
            Check(doc.PageCount == 2);  // still readable
        }
    }
    File.Delete(path);
}

// ---- editing
{
    string path = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-edit-{Environment.ProcessId}.pdf");
    string copy = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-edit-copy-{Environment.ProcessId}.pdf");
    byte[] original = BuildPdf();
    File.WriteAllBytes(path, original);
    // The pixel at page point (x, y) of page 0 (300 x 200) drawn at one pixel per unit, as R, G, B.
    static (int R, int G, int B) PixelAt(PdfDocument doc, int x, int y)
    {
        using PdfPage page = doc.LoadPage(0);
        RenderedImage img = page.Render(300);
        int at = ((200 - 1 - y) * 300 + x) * 4;
        return (img.Rgba[at], img.Rgba[at + 1], img.Rgba[at + 2]);
    }
    static IReadOnlyList<Annotation> AnnotationsOf(PdfDocument doc, int index)
    {
        using PdfPage page = doc.LoadPage(index);
        using PdfAnnotations annots = page.Annotations();
        return annots.ToList();
    }
    string id, pressed;
    // On Windows the file a document is open from cannot be written by other handles: the save goes to a copy there.
    string target = OperatingSystem.IsWindows() ? copy : path;
    using (var doc = PdfDocument.Open(ctx, path))
    {
        ulong gen = doc.Generation, page0 = doc.PageGeneration(0), page1 = doc.PageGeneration(1);
        Check(!doc.IsDirty && AnnotationsOf(doc, 0).Count == 2);
        using PdfPage before = doc.LoadPage(0);
        Check(before.Generation == page0);
        Check(PixelAt(doc, 100, 60) == (255, 255, 255));

        id = doc.AddInk(0, [new InkStroke(new float[] { 20, 60, 100, 60, 180, 60 })],
                        new InkStyle { Color = new RgbColor(1, 0, 0), Width = 6 });
        Check(id.Length is > 0 and < 64, id);
        Check(doc.IsDirty && doc.Generation != gen, $"{doc.Generation}");
        Check(doc.PageGeneration(0) != page0 && doc.PageGeneration(1) == page1);
        Check(before.Generation == page0);  // loaded before the edit
        using (PdfPage after = doc.LoadPage(0)) Check(after.Generation == doc.PageGeneration(0));
        var annots = AnnotationsOf(doc, 0);
        Check(annots.Count == 3 && annots.Count(a => a is { Type: "Ink" } && a.Name == id) == 1,
              string.Join(", ", annots.Select(a => $"{a.Type} {a.Name}")));
        var red = PixelAt(doc, 100, 60);
        Check(red.R > 200 && red.G < 80 && red.B < 80, red.ToString());

        pressed = doc.AddInk(0, [new InkStroke(new float[] { 20, 90, 100, 90, 180, 90 }, new float[] { 1, 3, 1 })]);
        Check(pressed != id && AnnotationsOf(doc, 0).Count == 4);
        var black = PixelAt(doc, 100, 90);
        Check(black.R < 80 && black.G < 80 && black.B < 80, black.ToString());

        // arguments checked here and by the library
        InkStroke line = new(new float[] { 10, 10, 20, 20 });
        Throws<ArgumentException>(() => doc.AddInk(0, []));
        Throws<ArgumentException>(() => doc.AddInk(0, [new InkStroke(new float[] { 10, 10, 20 })]));
        Throws<ArgumentException>(() => doc.AddInk(0, [new InkStroke(ReadOnlyMemory<float>.Empty)]));
        Throws<ArgumentException>(() => doc.AddInk(0, [new InkStroke(new float[] { 10, 10, 20, 20 }, new float[] { 1 })]));
        Throws<ArgumentNullException>(() => doc.AddInk(0, null!));
        Check(Throws<LeyendaException>(() => doc.AddInk(5, [line]))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.AddInk(0, [line], new InkStyle { Width = 0 }))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.AddInk(0, [new InkStroke(new float[] { 0, float.NaN })]))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetInkStyle(0, "no such id", new InkStyle()))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.DeleteAnnotation(1, id))?.Status == Status.Argument);  // on another page
        Check(AnnotationsOf(doc, 0).Count == 4);

        // saved as an incremental update
        ulong unsaved = doc.Generation;
        doc.Save(target);
        Check(!doc.IsDirty && doc.Generation != unsaved);
        byte[] saved = File.ReadAllBytes(target);
        Check(saved.Length > original.Length && saved.AsSpan(0, original.Length).SequenceEqual(original));
        using (var reopened = PdfDocument.Open(ctx, target))
        {
            var again = AnnotationsOf(reopened, 0);
            Check(again.Count == 4 && again.Any(a => a is { Type: "Ink" } && a.Name == id) && again.Any(a => a.Name == pressed));
            Check(reopened.Revisions().Count == 2);
        }

        // restyled: a blue highlighter
        doc.SetInkStyle(0, id, new InkStyle { Color = new RgbColor(0, 0, 1), Width = 6, Blend = InkBlend.Multiply });
        Check(doc.IsDirty);
        var blue = PixelAt(doc, 100, 60);
        Check(blue.R < 80 && blue.G < 80 && blue.B > 200, blue.ToString());
        Check(AnnotationsOf(doc, 0).Single(a => a.Name == id).Color == new RgbColor(0, 0, 1));

        // deleted
        doc.DeleteAnnotation(0, id);
        Check(PixelAt(doc, 100, 60) == (255, 255, 255));
        Check(AnnotationsOf(doc, 0) is { Count: 3 } left && left.All(a => a.Name != id));
        Check(Throws<LeyendaException>(() => doc.DeleteAnnotation(0, id))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetInkStyle(0, id, new InkStyle()))?.Status == Status.Argument);

        doc.Save(target);
        Check(!doc.IsDirty && File.ReadAllBytes(target).AsSpan(0, saved.Length).SequenceEqual(saved));
        using (var reopened = PdfDocument.Open(ctx, target))
        {
            var again = AnnotationsOf(reopened, 0);
            Check(again.Count == 3 && again.All(a => a.Name != id) && again.Any(a => a.Name == pressed));
            Check(reopened.Revisions().Count == 3);
        }

        // through a descriptor: the whole file
        if (!OperatingSystem.IsWindows())
        {
            doc.DeleteAnnotation(0, pressed);
            string whole = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-edit-fd-{Environment.ProcessId}.pdf");
            using (var handle = File.OpenHandle(whole, FileMode.Create, FileAccess.ReadWrite))
                doc.SaveFileDescriptor(checked((int)handle.DangerousGetHandle()));
            Check(!doc.IsDirty);
            using (var reopened = PdfDocument.Open(ctx, whole))
                Check(AnnotationsOf(reopened, 0).Count == 2 && reopened.Revisions().Count == 4);
            File.Delete(whole);
        }
        else
        {
            Check(Throws<LeyendaException>(() => doc.SaveFileDescriptor(0))?.Status == Status.Unsupported);
        }
    }
    File.Delete(path);
    File.Delete(copy);

    // markup annotations
    File.WriteAllBytes(path, original);
    using (var doc = PdfDocument.Open(ctx, path))
    {
        int before = AnnotationsOf(doc, 0).Count;
        var quad = new Quad(10, 180, 90, 180, 90, 192, 10, 192);
        const string note = "Nota: ñandú ✓";
        var highlight = new Markup(MarkupKind.Highlight) { Quads = [quad], Contents = note, Author = "Ana" };
        Check(highlight.Opacity == 1 && highlight.Fill is null && highlight.Color.R == 1);
        string hid = doc.AddMarkup(0, highlight);
        Check(hid.Length is > 0 and < 64, hid);
        Annotation h = AnnotationsOf(doc, 0).Single(a => a.Name == hid);
        Check(h is { Type: "Highlight", Contents: note, Author: "Ana" } && h.Quads.Count == 1, h.ToString());
        Check(Math.Abs(h.Quads[0].X0 - 10) < 0.01 && Math.Abs(h.Quads[0].Y0 - 180) < 0.01 &&
              Math.Abs(h.Quads[0].X2 - 90) < 0.01 && Math.Abs(h.Quads[0].Y2 - 192) < 0.01, h.Quads[0].ToString());

        string nid = doc.AddMarkup(0, new Markup(MarkupKind.Note) { Points = new float[] { 10, 150 }, Contents = "Revisar" });
        var freeText = new Markup(MarkupKind.FreeText)
        {
            X0 = 50, Y0 = 110, X1 = 190, Y1 = 150, Text = "Hola, mundo", Fill = new RgbColor(0.85f, 0.9f, 1),
        };
        Check(freeText.Width == 0 && freeText.FontSize == 12 && freeText.Color == new RgbColor(0, 0, 0));
        Check(new Markup(MarkupKind.Stamp).Text == "Approved");
        string fid = doc.AddMarkup(0, freeText);
        var annots = AnnotationsOf(doc, 0);
        Check(annots.Count == before + 3, annots.Count.ToString());
        Check(annots.Single(a => a.Name == nid) is { Type: "Text", Contents: "Revisar" });
        Check(annots.Single(a => a.Name == fid) is { Type: "FreeText" });

        doc.SetMarkup(0, fid, freeText with { Text = "Otro texto", FontSize = 10 });
        Check(AnnotationsOf(doc, 0).Single(a => a.Name == fid) is { Type: "FreeText" });
        doc.SetAnnotationContents(0, fid, "Adiós");
        Check(AnnotationsOf(doc, 0).Single(a => a.Name == fid).Contents == "Adiós");
        doc.SetAnnotationContents(0, hid, null);
        Check(AnnotationsOf(doc, 0).Single(a => a.Name == hid).Contents == "");

        // arguments checked here and by the library
        Check(Throws<LeyendaException>(() => doc.SetMarkup(0, fid, new Markup(MarkupKind.Square) { X0 = 10, Y0 = 10, X1 = 50, Y1 = 50 }))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.AddMarkup(0, new Markup(MarkupKind.Highlight)))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.AddMarkup(0, new Markup((MarkupKind)99)))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetAnnotationContents(0, "no such id", "x"))?.Status == Status.Argument);
        Throws<ArgumentException>(() => doc.AddMarkup(0, new Markup(MarkupKind.Line) { Points = new float[] { 1, 2, 3 } }));
        Throws<ArgumentNullException>(() => doc.AddMarkup(0, null!));
        Check(AnnotationsOf(doc, 0).Count == before + 3);

        doc.Save(target);
        using (var reopened = PdfDocument.Open(ctx, target))
        {
            var again = AnnotationsOf(reopened, 0);
            Check(again.Single(a => a.Name == hid) is { Type: "Highlight", Quads.Count: 1 } &&
                  again.Single(a => a.Name == fid).Contents == "Adiós");
        }
    }
    File.Delete(path);
    File.Delete(copy);

    // undo and redo
    File.WriteAllBytes(path, original);
    using (var doc = PdfDocument.Open(ctx, path))
    {
        Check(doc.UndoCount == 0 && doc.RedoCount == 0);
        Check(Throws<LeyendaException>(() => doc.Undo())?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.Redo())?.Status == Status.Argument);
        int before = AnnotationsOf(doc, 1).Count;
        string ink = doc.AddInk(1, [new InkStroke(new float[] { 20, 60, 100, 60 })]);
        Check(doc.IsDirty && doc.UndoCount == 1 && AnnotationsOf(doc, 1).Count == before + 1);
        Check(doc.Undo() == 1);
        Check(!doc.IsDirty && doc.UndoCount == 0 && doc.RedoCount == 1);
        Check(AnnotationsOf(doc, 1) is var undone && undone.Count == before && undone.All(a => a.Name != ink));
        Check(doc.Redo() == 1);
        Check(doc.IsDirty && doc.RedoCount == 0 && AnnotationsOf(doc, 1).Count(a => a.Name == ink) == 1);

        // taken back after a save: dirty again
        doc.Save(target);
        Check(!doc.IsDirty && doc.UndoCount == 1);
        Check(doc.Undo() == 1);
        Check(doc.IsDirty && AnnotationsOf(doc, 1).All(a => a.Name != ink));
        Check(Throws<LeyendaException>(() => doc.Undo())?.Status == Status.Argument);
    }
    File.Delete(path);
    File.Delete(copy);

    // a copy saved anew: the document still stands for its own file
    File.WriteAllBytes(path, original);
    using (var doc = PdfDocument.Open(ctx, path))
    {
        int before = AnnotationsOf(doc, 0).Count;
        string ink = doc.AddInk(0, [new InkStroke(new float[] { 20, 60, 100, 60 })]);
        doc.SaveCopy(copy);
        Check(doc.IsDirty);
        Check(File.ReadAllBytes(path).SequenceEqual(original));
        using var reopened = PdfDocument.Open(ctx, copy);
        Check(AnnotationsOf(reopened, 0) is var a && a.Count == before + 1 && a.Count(x => x.Name == ink) == 1);
    }
    File.Delete(path);
    File.Delete(copy);

    // encrypted: edits within its permissions, the copy kept encrypted or written plain
    using (var encrypted = PdfDocument.Open(ctx, EncryptedPdf(), "secret"))
    {
        Check(encrypted.Info.Encrypted);
        InkStroke line = new(new float[] { 10, 10, 20, 20 });
        // the user password allows no annotations
        Check(Throws<LeyendaException>(() => encrypted.AddInk(0, [line]))?.Status == Status.ReadOnly);
        Check(Throws<LeyendaException>(() => encrypted.DeleteAnnotation(0, "any"))?.Status == Status.ReadOnly);
        Check(!encrypted.IsDirty);
    }
    using (var encrypted = PdfDocument.Open(ctx, EncryptedPdf(), "owner"))
    {
        string ink = encrypted.AddInk(0, [new InkStroke(new float[] { 10, 10, 20, 20 })]);
        Check(encrypted.IsDirty);
        encrypted.SaveCopy(copy);
        Check(Throws<LeyendaException>(() => PdfDocument.Open(ctx, copy))?.Status == Status.Password);
        using (var reopened = PdfDocument.Open(ctx, copy, "secret"))
            Check(reopened.Info.Encrypted && AnnotationsOf(reopened, 0).Count(a => a.Name == ink) == 1);
        encrypted.SaveCopy(copy, decrypt: true);
        using (var reopened = PdfDocument.Open(ctx, copy))
            Check(!reopened.Info.Encrypted && AnnotationsOf(reopened, 0).Count(a => a.Name == ink) == 1);
    }
    File.Delete(copy);

    // damaged: takes edits, saved only as a copy
    byte[] broken = BuildPdf();
    int sx = Encoding.Latin1.GetString(broken).LastIndexOf("startxref", StringComparison.Ordinal) + 10;
    broken[sx] = (byte)'9';  // a wrong cross-reference offset: repaired on open
    File.WriteAllBytes(path, broken);
    using (var repaired = PdfDocument.Open(ctx, path))
    {
        Check(repaired.Info.Repaired);
        string ink = repaired.AddInk(0, [new InkStroke(new float[] { 10, 10, 20, 20 })]);
        Check(Throws<LeyendaException>(() => repaired.Save(path))?.Status == Status.ReadOnly);
        repaired.SaveCopy(copy);
        Check(repaired.IsDirty && File.ReadAllBytes(path).SequenceEqual(broken));
        using var reopened = PdfDocument.Open(ctx, copy);
        Check(!reopened.Info.Repaired && AnnotationsOf(reopened, 0).Count(a => a.Name == ink) == 1);
    }
    File.Delete(path);
    File.Delete(copy);
}

// ---- form field values
{
    string Xobj(string data) => Strm("/Type /XObject /Subtype /Form /BBox [0 0 20 20]", data);
    byte[] form = Build([
        "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [5 0 R 6 0 R 7 0 R 8 0 R 9 0 R] /DR << /Font << /Helv 4 0 R >> >> /DA (/Helv 0 Tf 0 g) >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 200 200] >>",
        "<< /Type /Page /Parent 2 0 R /Annots [5 0 R 6 0 R 7 0 R 8 0 R 9 0 R] >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>",
        "<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /Rect [10 160 190 190] /P 3 0 R >>",
        "<< /Type /Annot /Subtype /Widget /FT /Btn /T (agree) /Rect [10 120 30 140] /AS /Off /AP << /N << /Yes 10 0 R /Off 11 0 R >> >> >>",
        "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 131072 /T (size) /Opt [[(s) (Small)] [(m) (Medium)] [(l) (Large)]] /Rect [10 80 100 100] >>",
        "<< /Type /Annot /Subtype /Widget /FT /Ch /Ff 2097152 /T (tags) /Opt [(a) (b) (c)] /Rect [110 40 190 100] /DA (/Helv 12 Tf 0 g) >>",
        "<< /Type /Annot /Subtype /Widget /FT /Sig /T (sig) /Rect [0 0 0 0] >>",
        Xobj("0 1 0 rg 0 0 20 20 re f"),
        Xobj(""),
    ]);
    string path = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-form-{Environment.ProcessId}.pdf");
    string saved = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-form-saved-{Environment.ProcessId}.pdf");
    File.WriteAllBytes(path, form);
    FormField Field(PdfDocument d, string name) => d.FormFields().Single(f => f.Name == name);

    using (var doc = PdfDocument.Open(ctx, path))
    {
        Check(Field(doc, "agree").Type == FieldType.CheckBox && Field(doc, "tags").Flags.HasFlag(FieldFlags.MultiSelect));
        doc.SetField("name", "Deshacer");
        Check(Field(doc, "name").Value == "Deshacer" && doc.UndoCount == 1);
        Check(doc.Undo() == 0);
        Check(string.IsNullOrEmpty(Field(doc, "name").Value) && !doc.IsDirty && doc.RedoCount == 1);
        doc.SetField("name", "Hola Ñu (1)");
        Check(doc.IsDirty && Field(doc, "name").Value == "Hola Ñu (1)", Field(doc, "name").Value);
        doc.SetField("agree", "Yes");
        Check(Field(doc, "agree") is { Value: "Yes" } f1 && f1.Widgets[0].On, Field(doc, "agree").ToString());
        doc.SetField("agree", null);
        Check(Field(doc, "agree").Value == "Off");
        doc.SetField("agree", "Yes");
        doc.SetField("size", "Medium");  // by display text
        Check(Field(doc, "size").Value == "m", Field(doc, "size").Value);
        doc.SetField("size", "l");       // by export value
        Check(Field(doc, "size").Value == "l");
        doc.SetFieldValues("tags", ["a", "c"]);
        Check(Field(doc, "tags").Values.SequenceEqual(["a", "c"]), string.Join(",", Field(doc, "tags").Values));
        doc.SetFieldValues("tags", []);
        Check(Field(doc, "tags").Values.Count == 0);
        doc.SetFieldValues("tags", ["b", "c"]);

        Check(Throws<LeyendaException>(() => doc.SetField("nope", "x"))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetField("size", "XL"))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetFieldValues("nope", ["a"]))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetFieldValues("tags", ["z"]))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => doc.SetField("sig", "x"))?.Status == Status.Unsupported);
        Throws<ArgumentNullException>(() => doc.SetField(null!, "x"));
        Throws<ArgumentException>(() => doc.SetFieldValues("tags", [null!]));
        Check(Field(doc, "size").Value == "l" && Field(doc, "tags").Values.SequenceEqual(["b", "c"]));  // failures change nothing

        doc.Save(saved);
        Check(!doc.IsDirty);
    }
    using (var doc = PdfDocument.Open(ctx, saved))
    {
        Check(Field(doc, "name").Value == "Hola Ñu (1)");
        Check(Field(doc, "agree").Value == "Yes");
        Check(Field(doc, "size").Value == "l");
        Check(Field(doc, "tags").Values.SequenceEqual(["b", "c"]));
    }
    File.Delete(path);
    File.Delete(saved);
}

// ---- view
{
    string cacheDir = Path.Combine(Path.GetTempPath(), $"leyendapdf-dotnet-cache-{Environment.ProcessId}");
    using var cached = new LeyendaContext(threads: 2, diskCacheDirectory: cacheDir);
    Check(cached.DiskCacheUsage == 0);
    Check(ctx.DiskCacheUsage == 0 && Throws<LeyendaException>(() => ctx.ClearDiskCache())?.Status == Status.Unsupported);

    // three square pages: red, green, blue
    string[] colours = ["1 0 0", "0 1 0", "0 0 1"];
    var objects = new List<string> { "<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R 5 0 R 7 0 R] /Count 3 >>" };
    foreach (string c in colours)
    {
        objects.Add($"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Contents {objects.Count + 2} 0 R >>");
        objects.Add(Strm("", $"{c} rg 0 0 200 200 re f"));
    }
    byte[] file = Build(objects);
    ViewRect[] layout = [new(0, 0, 200, 200), new(0, 210, 200, 200), new(0, 420, 200, 200)];
    var options = new ViewOptions { Threads = 2, TileSize = 64, PreviewSize = 32, Format = PixelFormat.Rgba8 };
    var viewport = new Viewport(0, 0, 200, 410, 1);

    // Runs a view until it is complete and idle; returns the tiles the app holds and the last draw list.
    (Dictionary<ulong, ReadyTile> Held, ViewDrawList List) Settle(PdfView view, SemaphoreSlim signal)
    {
        var held = new Dictionary<ulong, ReadyTile>();
        ViewDrawList list = view.DrawList();
        var until = DateTime.UtcNow.AddSeconds(20);
        while (DateTime.UtcNow < until)
        {
            signal.Wait(50);
            foreach (ReadyTile t in view.TakeReady()) held[t.Tile.Id] = t;
            foreach (ulong id in view.TakeEvicted()) held.Remove(id);
            view.Update(viewport);
            list = view.DrawList();
            if (list.IsComplete && !list.IsBusy) break;
        }
        return (held, list);
    }

    int wakes = 0;
    using (var signal = new SemaphoreSlim(0))
    {
        var doc = PdfDocument.Open(cached, file);
        var view = new PdfView(doc, options, () =>
        {
            Interlocked.Increment(ref wakes);
            signal.Release();
        });
        doc.Dispose();  // the view keeps the document open
        Check(view.Document == doc);
        view.SetLayout(layout);
        view.SetCrops([]);
        view.SetRender(0xFFFFFFFF, new RenderOptions());
        view.Update(viewport);
        var (held, list) = Settle(view, signal);
        Check(list.IsComplete && !list.IsBusy, list.State.ToString());
        Check(Volatile.Read(ref wakes) > 0);
        Check(list.Items.Count > 0 && list.Items.All(d => held.ContainsKey(d.Id)));
        Check(held.Values.All(t => t.Tile.Stride == t.Tile.PixelWidth * 4 && t.Pixels.Length == t.Tile.Stride * t.Tile.PixelHeight &&
                                   t.Tile.Format == PixelFormat.Rgba8 && t.Tile.Id != 0));
        Check(held.Values.Any(t => t.Tile.IsPreview) && held.Values.Any(t => !t.Tile.IsPreview));
        // each sharp tile shows its page's colour
        bool coloured = true;
        foreach (ReadyTile t in held.Values.Where(t => !t.Tile.IsPreview && t.Tile.Page < 2))
        {
            int at = (t.Tile.PixelHeight / 2 * t.Tile.PixelWidth + t.Tile.PixelWidth / 2) * 4;
            byte[] want = t.Tile.Page == 0 ? [255, 0, 0, 255] : [0, 255, 0, 255];
            coloured &= t.Pixels.AsSpan(at, 4).SequenceEqual(want);
        }
        Check(coloured);
        // the sharp tiles cover page 0
        var sharp0 = held.Values.Where(t => !t.Tile.IsPreview && t.Tile.Page == 0 && t.Tile.Level == list.Items.Select(d => held[d.Id].Tile.Level).Max()).ToList();
        Check(sharp0.Sum(t => (double)t.Tile.Width * t.Tile.Height) >= 200 * 200 - 1e-6, sharp0.Count.ToString());

        ViewStats stats = view.Stats;
        Check(stats is { Rendered: > 0, Tiles: > 0, Previews: > 0, Queued: 0, Rendering: 0, HeldBack: 0, Cancelled: >= 0 }, stats.ToString());
        Check(stats.Budget == 256L << 20 && stats.Bytes > 0 && stats.Bytes <= stats.Budget && stats.PixelBytes == 0, stats.ToString());
        Check(stats.Updates >= 2 && stats.QueuedByPriority.Count == 4 && stats.QueuedByPriority.All(q => q == 0));
        Check(stats.RenderMilliseconds >= 0 && stats.RenderMillisecondsMax >= stats.RenderMillisecondsP95 && stats.PageLoads > 0);
        Check(stats.ScreenWanted >= stats.ScreenPresent && stats.ScreenPresent > 0);

        var infos = view.TileInfos();
        Check(infos.Count == stats.Tiles + stats.Previews && infos.All(i => i.State == TileState.Drawable && i.Priority == -1));
        Check(infos.Count == held.Count && infos.All(i => i.Width > 0 && i.Height > 0 && i.Milliseconds >= 0));
        Check(infos.Count(i => i.Level == PdfView.PreviewLevel) == stats.Previews);

        // a change of look evicts every tile
        view.SetRender(0xFFFFFFFF, new RenderOptions { Look = Look.Night });
        var evicted = view.TakeEvicted();
        Check(evicted.Count == held.Count && evicted.All(held.ContainsKey));
        var again = Settle(view, signal);
        Check(again.List.IsComplete && again.Held.Values.All(t => !held.ContainsKey(t.Tile.Id)));
        int spanTiles = view.TakeReady((in ViewTile _, ReadOnlySpan<byte> _) => { });
        Check(spanTiles == 0);

        Check(Throws<LeyendaException>(() => view.Update(viewport with { Scale = 0 }))?.Status == Status.Argument);
        view.Dispose();
        view.Dispose();
        Throws<ObjectDisposedException>(() => view.Update(viewport));
    }
    Check(cached.DiskCacheUsage > 0);

    // a second view of the same file reads its tiles back from the disk cache
    using (var doc = PdfDocument.Open(cached, file))
    using (var signal = new SemaphoreSlim(0))
    using (var view = new PdfView(doc, options, () => signal.Release()))
    {
        view.SetLayout(layout);
        view.Update(viewport);
        var (held, list) = Settle(view, signal);
        Check(list.IsComplete && view.Stats.FromDisk > 0, view.Stats.ToString());
        Check(view.TileInfos().Any(i => i.FromDisk) && view.Stats.DiskUsage > 0);
        // tiles taken through a span handler
        view.SetRender(0xFF000000);
        int taken = 0;
        bool sized = true;
        var until = DateTime.UtcNow.AddSeconds(20);
        while (taken == 0 && DateTime.UtcNow < until)
        {
            signal.Wait(50);
            view.Update(viewport);
            taken += view.TakeReady((in ViewTile t, ReadOnlySpan<byte> px) => sized &= px.Length == t.Stride * t.PixelHeight);
        }
        Check(taken > 0 && sized);
        Settle(view, signal);
        Check(view.Stats.PixelBytes == 0, view.Stats.ToString());  // every taken tile's pixels were freed
    }
    cached.ClearDiskCache();
    Check(cached.DiskCacheUsage == 0);

    using (var doc = PdfDocument.Open(ctx, file))
    {
        Check(Throws<LeyendaException>(() => new PdfView(doc, new ViewOptions { TileSize = 8 }))?.Status == Status.Argument);
        Check(Throws<LeyendaException>(() => new PdfView(doc, new ViewOptions { PreviewSize = -1 }))?.Status == Status.Argument);
        using var view = new PdfView(doc);  // no wake callback, no disk cache
        Check(view.DrawList().Items.Count == 0 && view.Stats.DiskUsage == 0 && view.TakeEvicted().Count == 0);
    }
    Directory.Delete(cacheDir, true);
}

// errors at open
Check(Throws<LeyendaException>(() => PdfDocument.Open(ctx, "no such file.pdf"))?.Status == Status.IO);
Check(Throws<LeyendaException>(() => PdfDocument.Open(ctx, "not a pdf"u8))?.Status == Status.Format);
// handles used after Dispose
var gone = PdfDocument.Open(ctx, pdf);
gone.Dispose();
gone.Dispose();
Throws<ObjectDisposedException>(() => _ = gone.Info);
Throws<ObjectDisposedException>(() => gone.LoadPage(0));
File.Delete(tmp);

Console.WriteLine($"dotnet: {checks} checks, {failures} failed");
return failures == 0 ? 0 : 1;

static string Strm(string dict, string data) => $"<< {dict} /Length {data.Length} >>\nstream\n{data}\nendstream";

// A file of the given objects, numbered from 1; characters above 0x7F stand for single bytes.
static byte[] Build(IReadOnlyList<string> objects, string trailerExtra = "")
{
    var sb = new StringBuilder("%PDF-1.7\n");
    var offsets = new List<int>();
    for (int i = 0; i < objects.Count; ++i)
    {
        offsets.Add(sb.Length);
        sb.Append($"{i + 1} 0 obj\n{objects[i]}\nendobj\n");
    }
    int xref = sb.Length;
    sb.Append($"xref\n0 {objects.Count + 1}\n0000000000 65535 f \n");
    foreach (int o in offsets) sb.Append($"{o:D10} 00000 n \n");
    sb.Append($"trailer\n<< /Size {objects.Count + 1} /Root 1 0 R {trailerExtra} >>\nstartxref\n{xref}\n%%EOF\n");
    return Encoding.Latin1.GetBytes(sb.ToString());
}

// One page encrypted with the standard security handler (RC4, 40-bit key), user password "secret".
static byte[] EncryptedPdf()
{
    byte[] pad = [0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E, 0x56, 0xFF, 0xFA, 0x01, 0x08,
                  0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68, 0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A];
    byte[] Padded(string password) => [.. Encoding.Latin1.GetBytes(password).Concat(pad).Take(32)];
    static byte[] Md5(params byte[][] parts) => System.Security.Cryptography.MD5.HashData(parts.SelectMany(p => p).ToArray());
    static byte[] Rc4(byte[] key, byte[] data)
    {
        int[] s = Enumerable.Range(0, 256).ToArray();
        for (int i = 0, j = 0; i < 256; ++i)
        {
            j = (j + s[i] + key[i % key.Length]) & 0xFF;
            (s[i], s[j]) = (s[j], s[i]);
        }
        var output = new byte[data.Length];
        for (int k = 0, a = 0, b = 0; k < data.Length; ++k)
        {
            a = (a + 1) & 0xFF;
            b = (b + s[a]) & 0xFF;
            (s[a], s[b]) = (s[b], s[a]);
            output[k] = (byte)(data[k] ^ s[(s[a] + s[b]) & 0xFF]);
        }
        return output;
    }
    const int permissions = -44;
    byte[] id = Md5(Encoding.Latin1.GetBytes("dotnet test"));
    byte[] o = Rc4(Md5(Padded("owner"))[..5], Padded("secret"));
    byte[] key = Md5(Padded("secret"), o, BitConverter.GetBytes(permissions), id)[..5];
    byte[] u = Rc4(key, pad);
    return Build([
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] >>",
        $"<< /Filter /Standard /V 1 /R 2 /Length 40 /O <{Convert.ToHexString(o)}> /U <{Convert.ToHexString(u)}> /P {permissions} >>",
    ], $"/Encrypt 4 0 R /ID [<{Convert.ToHexString(id)}> <{Convert.ToHexString(id)}>]");
}

// A row of 10 x 10 slots across a page drawn at 1 pixel per unit: 'k' where slot i is drawn dark, 'w' where it is blank.
static string Slots(PdfPage page, int slots, PdfLayers? layers = null)
{
    int w = slots * 10;
    var px = new byte[w * 10 * 4];
    page.Render(px, w, 10, w * 4, [1, 0, 0, -1, 0, 10], options: new RenderOptions { Layers = layers });
    return string.Concat(Enumerable.Range(0, slots).Select(i => px[(5 * w + i * 10 + 5) * 4] < 128 ? 'k' : 'w'));
}

// A stream that cannot seek.
sealed class UnseekableStream(byte[] data) : MemoryStream(data)
{
    public override bool CanSeek => false;
}
