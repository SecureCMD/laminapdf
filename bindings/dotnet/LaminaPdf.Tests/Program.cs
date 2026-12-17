// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Text;
using System.Threading.Tasks;
using LaminaPdf;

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
    string Stream(string data) => $"<< /Length {data.Length} >>\nstream\n{data}\nendstream";
    var objects = new List<string>
    {
        "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R /PageLabels << /Nums [0 << /S /r >>] >> >>",
        "<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Contents 4 0 R /Resources << /Font << /F1 7 0 R >> >> /Annots [11 0 R 12 0 R] >>",
        Stream("BT /F1 20 Tf 20 160 Td (Widgets) Tj ET BT /F1 10 Tf 20 120 Td (The widget turns the crank.) Tj ET " +
               "0 0 1 rg 200 20 80 40 re f"),
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 200] /Rotate 90 /Contents 6 0 R /Resources << /Font << /F1 7 0 R >> >> >>",
        Stream("BT /F1 20 Tf 20 160 Td (Gears) Tj ET BT /F1 10 Tf 20 120 Td (Gears mesh with the widget.) Tj ET"),
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        "<< /Title (Tool test) /Author (Lamina) >>",
        "<< /Type /Outlines /First 10 0 R /Last 10 0 R /Count 1 >>",
        "<< /Title (Gears) /Parent 9 0 R /Dest [5 0 R /Fit] >>",
        "<< /Type /Annot /Subtype /Highlight /Rect [120 115 160 132] /QuadPoints [120 132 160 132 120 115 160 115] /Contents (Check this) /T (Ana) >>",
        "<< /Type /Annot /Subtype /Text /Rect [10 10 20 20] /IRT 11 0 R /Contents (Done) /T (Ben) >>",
    };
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
    sb.Append($"trailer\n<< /Size {objects.Count + 1} /Root 1 0 R /Info 8 0 R >>\nstartxref\n{xref}\n%%EOF\n");
    return Encoding.ASCII.GetBytes(sb.ToString());
}

byte[] pdf = BuildPdf();
string tmp = Path.Combine(Path.GetTempPath(), $"laminapdf-dotnet-{Environment.ProcessId}.pdf");
File.WriteAllBytes(tmp, pdf);

// every struct passed to the library has the library's size
List<string> layouts = Native.LayoutMismatches();
Check(layouts.Count == 0, string.Join(", ", layouts));

Check(Lamina.Version >> 16 == 0 && Lamina.VersionString.StartsWith("0."), Lamina.VersionString);

using var ctx = new LaminaContext(threads: 2);
using (var fromFile = PdfDocument.Open(ctx, tmp))
using (var doc = PdfDocument.Open(ctx, pdf))
{
    // document
    DocumentInfo info = doc.Info;
    Check(info.PageCount == 2 && !info.Encrypted && !info.Repaired && info.Permissions == -1 && info.PdfVersion == 1.7, info.ToString());
    doc.CompletePages();
    Check(doc.PageCount == 2 && doc.Info.PagesComplete);
    Check(doc.Fingerprint.Length == 64 && doc.Fingerprint == fromFile.Fingerprint);
    Check(doc.Metadata("Title") == "Tool test" && doc.Metadata("Author") == "Lamina" && doc.Metadata("Nope") is null);
    Check(doc.Xmp is null);
    Check(doc.PageLabel(0) == "i" && doc.PageLabel(1) == "ii");
    PageBox box = doc.PageBox(1);
    Check(box.Width == 300 && box.Height == 200 && box.Rotate == 90);
    Throws<LaminaException>(() => doc.PageBox(5));
    var outline = doc.Outline();
    Check(outline.Count == 1 && outline[0] == new OutlineItem("Gears", 0, -1, 1, null));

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
        Throws<LaminaException>(() => text.Char(100000));
    }
    using (PdfPage bare = doc.LoadPage(1, annotations: false, text: false))
    {
        Check(bare.Render(100).Height == 150);  // rotated 90°: 200 x 300
        Check(Throws<LaminaException>(() => bare.Text())?.Status == Status.Unsupported);
    }
    Check(Throws<LaminaException>(() => doc.LoadPage(2))?.Status == Status.Argument);
    Check(Throws<LaminaException>(() => doc.LoadPage(-1))?.Status == Status.Argument);

    // search and chunks
    var hits = doc.Search("widget");
    Check(hits.Count == 3 && hits[2].Page == 1, string.Join("; ", hits));
    Check(hits.All(h => h.Snippet.Substring(h.SnippetOffset, h.SnippetLength).Equals("widget", StringComparison.OrdinalIgnoreCase)));
    Check(doc.Search("widget", new SearchOptions { WholeWord = true, MatchCase = true }).Count == 2);
    Check(doc.Search("widget", first: 1).Count == 1 && doc.Search("widget", maxResults: 1).Count == 1);
    Check(doc.Search("nothing like it").Count == 0);
    var sections = doc.Chunks();
    Check(sections.Count == 2 && sections[1].Text.StartsWith("# Gears") && sections[1].FirstPage == 1 && sections[1].Kind is null);
    var blocksChunks = doc.Chunks(ChunkMode.Blocks, markdown: false);
    Check(blocksChunks.Count == 4 && blocksChunks[0].Kind == BlockKind.Heading && blocksChunks[1].Headings == "Widgets",
          string.Join(" | ", blocksChunks));
    Check(doc.Chunks(maxChunks: 1).Count == 1);

    // tools for AI agents
    string tools = Lamina.ToolsJson;
    Check(tools.StartsWith("[{\"name\":\"document_info\"") && tools.Contains("\"region_image\""));
    ToolResult r = doc.CallTool("document_info");
    Check(!r.IsError && r.Text.Contains("\"pages\":2") && r.Image is null && r.ImageMimeType is null);
    r = doc.CallTool("region_image", "{\"page\":1,\"width\":64}");
    Check(!r.IsError && r.ImageMimeType == "image/png" && r.Image is { Length: > 8 } && r.Image[1] == (byte)'P' && r.Image[2] == (byte)'N');
    r = doc.CallTool("annotations");
    Check(r.Text.Contains("\"author\":\"Ana\"") && r.Text.Contains("\"text\":\"crank"), r.Text);
    r = doc.CallTool("page_text", "{\"page\":9}");
    Check(r.IsError && r.Text.Contains("from 1 to 2"));
    Check(Throws<LaminaException>(() => doc.CallTool("no_such_tool"))?.Status == Status.Argument);
    Check(Throws<LaminaException>(() => doc.CallTool("outline", "[1]"))?.Status == Status.Argument);

    // cancellation
    using (var cancel = new CancelToken())
    {
        cancel.Fire();
        Throws<OperationCanceledLaminaException>(() => doc.Search("widget", cancel: cancel));
        Throws<OperationCanceledLaminaException>(() => doc.CallTool("region_image", "{\"page\":1}", cancel));
        using (PdfPage p = doc.LoadPage(0))
            Throws<OperationCanceledLaminaException>(() => p.Render(200, cancel: cancel));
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

// errors at open
Check(Throws<LaminaException>(() => PdfDocument.Open(ctx, "no such file.pdf"))?.Status == Status.IO);
Check(Throws<LaminaException>(() => PdfDocument.Open(ctx, "not a pdf"u8))?.Status == Status.Format);
// handles used after Dispose
var gone = PdfDocument.Open(ctx, pdf);
gone.Dispose();
gone.Dispose();
Throws<ObjectDisposedException>(() => _ = gone.Info);
Throws<ObjectDisposedException>(() => gone.LoadPage(0));
File.Delete(tmp);

Console.WriteLine($"dotnet: {checks} checks, {failures} failed");
return failures == 0 ? 0 : 1;
