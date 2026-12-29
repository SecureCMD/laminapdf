# LeyendaPdf for .NET

.NET 10 bindings for [LeyendaPDF](https://github.com/SecureCMD/laminapdf): open PDF documents from a path, memory, a
stream, a file handle or a read callback; render them with layers, render intents, annotation filters and looks (night,
paper tint, darker text, contrast, grey levels with dither, colour e-paper panels); read text (characters, blocks, hit
testing, selection, fonts), Markdown, page layout, search with snippets, outline, links, named destinations, page
labels, metadata, viewer preferences, annotations, attachments, form fields, layers, the logical structure, images, fonts,
repair reports and chunks for indexing; tell whether a document's file changed; add, restyle and delete ink
annotations and save them as an incremental update; sign documents (PAdES baseline B-B in two steps, B-T, B-LT and B-LTA, the AGE
signature policy, certification and visible signatures, checks before signing) and read what a certificate says about its holder; read signature containers (ASiC-S, ASiC-E) and check their signatures; show documents in a scrolling, zooming
viewer through tiled views rendered in the background, with page previews and a disk cache; and a catalogue of read-only
tools for AI agents. The native library is included for each
supported platform (`runtimes/<rid>/native`).

```csharp
using LeyendaPdf;

using var context = new LeyendaContext();
using var doc = PdfDocument.Open(context, "manual.pdf");
Console.WriteLine($"{doc.PageCount} pages, {doc.Metadata("Title")}");

using (var page = doc.LoadPage(0))
{
    RenderedImage image = page.Render(width: 1200);   // RGBA pixels
    using var text = page.Text();
    Console.WriteLine(text.Markdown());
}

foreach (var hit in doc.Search("warranty"))
    Console.WriteLine($"page {hit.Page + 1}: {hit.Snippet}");

using (var layers = doc.Layers())
using (var page = doc.LoadPage(0, AnnotationFilter.Forms, intent: RenderIntent.Print))
{
    layers.ApplyIntent(RenderIntent.Print);
    RenderedImage printed = page.Render(2400, options: new RenderOptions { Layers = layers });
    using var links = page.Links();
    foreach (Link link in links) Console.WriteLine($"{link.Action.Kind} {link.Action.Uri ?? link.Action.Page.ToString()}");
}

foreach (FormField field in doc.FormFields())
    Console.WriteLine($"{field.Name} = {field.Value}");

ToolResult result = doc.CallTool("page_text", """{"page": 1}""");   // for an AI agent; see Leyenda.ToolsJson
```

Pages are numbered from 0, except in the arguments and results of the agent tools, which number them from 1.
Coordinates are page units (1/72 inch) with the origin at the bottom left. Lists of links, annotations and attachments
outlive the page or document they come from; dispose them when done.
Documents are thread-safe: pages can be loaded, drawn and read from several threads at once. Failures throw
`LeyendaException` with a `Status`; a fired `CancelToken` makes a call throw `OperationCanceledLeyendaException`.
Opening a document and loading a page take an optional `ProgressHandler`.
Pages are arranged, deleted, moved, duplicated, rotated, extracted to a new file and inserted (blank, ruled, or from
another document; documents merged), and widened with margins beyond the page, with undo and redo. Standard and custom
stamps, image stamps and stickers are added, moved and resized; text boxes, typewriter text and callouts take an
alignment; text is marked as replaced or inserted; tape is laid, lifted and laid again; files are attached at a point;
annotations are put in layers; bookmarks are added, changed, moved and deleted; comments and form values go out and come in as XFDF.

## Building

`build-nuget.sh` builds the native library for the machine it runs on and packs `LeyendaPdf.<version>.nupkg` into
`build/dotnet`. Native libraries built on other platforms are added with `NATIVE_DIRS` (folders holding
`runtimes/<rid>/native/`).

The tests run against a shared build of the library:

```sh
cmake -S . -B build/shared -DBUILD_SHARED_LIBS=ON -DLEYENDA_DOTNET=ON && cmake --build build/shared
ctest --test-dir build/shared -R dotnet
```
