# LeyendaPDF

A PDF rendering engine and reader for documents that break ordinary viewers: architectural and engineering
sheets with millions of path segments, multi-gigabyte scanned maps, deep transparency stacks, and content
streams that decompress to hundreds of megabytes. Written from scratch in C++20 against ISO 32000-2.

Target platforms: Android, iOS, iPadOS, Windows, macOS and Linux.

> **Status:** early development. The core engine and a command-line renderer build and run; the
> platform applications are not public yet.

## Coverage of ISO 32000-2

| Area | Supported |
|---|---|
| File structure (§7.5) | Cross-reference tables and streams, hybrid files, incremental updates, object streams; repair of broken cross-references |
| Encryption (§7.6) | Standard security handler R2–R6: RC4 40–128, AESV2, AESV3 (AES-256), crypt filters, user and owner passwords |
| Filters (§7.4) | Flate, LZW and Brotli with PNG and TIFF predictors, ASCIIHex, ASCII85, RunLength, CCITTFax (G3 1-D/2-D, G4), JBIG2 (generic, refinement, text and halftone regions), DCT, JPX |
| Functions (§7.10) | Sampled, exponential, stitching, PostScript calculator |
| Graphics state (§8.4) | CTM, line width, caps, joins, miter limit, dashes, rendering intent, blend mode, constant alpha, soft masks, overprint (simulated, automatic for PDF/X) |
| Colour (§8.6) | DeviceGray/RGB/CMYK, CalGray, CalRGB, Lab, ICCBased, Indexed, Separation, DeviceN, output intents |
| Patterns and shadings (§8.7) | Tiling patterns (coloured and uncoloured, nested at any depth); shading types 1–7 as fills, patterns and `sh` |
| Images (§8.9) | 1–16 bits per component, `/Decode`, stencil and colour-key masks, `/SMask`, `/SMaskInData`, inline images |
| Form XObjects (§8.10) | Supported, including deep nesting |
| Optional content (§8.11) | OCGs, OCMDs with `/P` policies, marked-content nesting; layer list, panel order, configurations, radio-button groups, visibility chosen per render |
| Text (§9) | Type 1, CFF, TrueType, CID-keyed and Type 3 fonts; embedded CMaps; substitutes for non-embedded fonts; the document's fonts as data (type, embedding, subset, encoding, substitute); fill, stroke and invisible rendering modes (text clipping not yet) |
| Text extraction (§9.10) | ToUnicode CMaps, glyph names and font tables; lines and blocks, hit testing, selection, search with context snippets; font name, bold and italic per character |
| Page structure | Blocks by kind (heading with level, paragraph, list item, caption, table cell with row and column, running header and footer); Markdown and JSON per page; chunks by block or section with the headings above them; character ranges as stable references |
| Logical structure (§14.7–14.9) | Structure tree with types, standard roles, alternate text, ActualText and languages; marked content of text and images; block kinds of tagged pages |
| Figures | Images drawn on a page with their placement and pixel size; any region rendered alone |
| Tools for AI agents | A catalogue of read-only tools over a document (JSON Schemas, calls in JSON): information, outline, page text, search, page layout, region images, annotations, chunks; document fingerprint |
| Transparency (§11) | Isolated and knockout groups, luminosity and alpha soft masks, all 16 blend modes |
| Annotations (§12.5) | Appearance streams; standard and custom stamps, image stamps and stickers (RGBA or JPEG) added, moved and resized; text boxes, typewriter text and callouts with alignment; replaced and inserted text; tape, hidden and shown; files attached at a point; annotations put in layers; bookmarks added, changed, moved and deleted; comments and form values exported and imported as XFDF; as data: comments, reply threads, review states, popups, markup quadrilaterals, file attachments |
| Navigation (§12.3) | Outline, link annotations, explicit and named destinations, actions (GoTo, URI, GoToR, Launch, Named), page labels |
| Metadata (§14.3) | Document information dictionary, XMP packet |
| Forms (§12.7) | Fields as data: names, types, flags, values, options, widgets and their pages; XFA (hybrid or XFA-only), calculation and other scripts reported (no filling yet) |
| Digital signatures (§12.8) | Signing as an incremental update (PAdES baseline B-B, B-T, B-LT and B-LTA) in two steps, the key staying with its owner: RSA, RSA-PSS and ECDSA with SHA-256, SHA-384 or SHA-512, the Spanish government's AGE signature policy, approval and certification signatures, visible signatures (text from a template with dates and masked tax identifiers in an embedded font subset, an image, rotation, on chosen pages or a page added), sessions stored and resumed; time-stamp requests and replies, validation data (what is missing, OCSP requests, answers checked against it, the document security store) and document time-stamps, the network left to the application; checks before signing (certification, digests of earlier signatures, changes they do not allow); signatures as data: fields, signers, certificates, byte ranges, revisions and what later revisions changed; certificate summaries: holder, tax identifier (Spanish public-sector and citizen profiles), validity, key, uses, qualified-certificate statements |
| Signature containers (ETSI EN 319 162-1) | ASiC-S and ASiC-E read from their ZIP archive with limits for untrusted input: data objects, manifests and their digests, CAdES signatures, counter-signatures and time-stamp tokens checked over what they sign (message digest, signature value, signing certificate, signature time-stamp), baseline level, certificates and the objects each signature covers; XAdES signatures, evidence records and legacy BDOC containers listed |
| Embedded files (§7.11.4) | Document attachments with names, descriptions, dates and contents |
| Page tree (§7.7.3) | Pages deleted, moved, copied, rotated and extracted to a new file; blank, lined, grid and dotted pages inserted; pages inserted from another document (with their resources, annotations and layers) and documents merged; margins beyond a page, its content and trim box kept; links, outline, open action and page labels kept consistent; undo and incremental saves |

## Using the library

The public interface is a C API, [`include/leyendapdf/leyendapdf.h`](include/leyendapdf/leyendapdf.h), built as
`libleyendapdf` (static, or shared with `-DBUILD_SHARED_LIBS=ON`) and linked as the CMake target
`LeyendaPDF::leyendapdf`.

```c
lp_context* ctx;   lp_context_create(NULL, &ctx);
lp_document* doc;  lp_document_open_file(ctx, "drawing.pdf", NULL, &doc);
lp_page* page;     lp_page_load(doc, 0, NULL, &page);

lp_page_box box;          lp_page_box_init(&box);  lp_page_get_box(page, &box);
lp_render_params params;  lp_render_params_init(&params);
lp_fit_matrix(&box, 2000, 1.0, params.matrix);
lp_bitmap bitmap = { pixels, 2000, lp_fit_height(&box, 2000), 2000 * 4, LP_PIXEL_NATIVE };
lp_page_render(page, &params, &bitmap);

lp_text* text;     lp_page_text(page, &text);   /* characters with quads, in reading order */
int at, len;       lp_text_find(text, "valve", NULL, 0, &at, &len);
size_t n = lp_text_markdown(text, 0, NULL, 0);  /* headings, lists, tables; or lp_text_json */
lp_text_close(text);

lp_links* links;   lp_page_links(page, &links);  /* rectangles and targets */
lp_outline* toc;   lp_document_outline(doc, &toc);
lp_links_close(links);  lp_outline_close(toc);

lp_page_close(page);  lp_document_close(doc);  lp_context_destroy(ctx);
```

The API is not stable before version 1.0.

### Bindings

- .NET 10: [`bindings/dotnet`](bindings/dotnet/README.md), the `LeyendaPdf` NuGet package.
- Swift (macOS, iOS): [`bindings/swift`](bindings/swift/README.md), a Swift package with an XCFramework.
- Kotlin (Android AAR, desktop JVMs): [`bindings/kotlin`](bindings/kotlin/README.md).

### Example viewer

[`examples/viewer`](examples/viewer/viewer.c) is a minimal viewer written against the C API with SDL3: open a
file, move between pages, zoom and pan, find, select and copy text, follow links, browse the outline, show and hide layers, read comments. Build it with `-DLEYENDA_VIEWER=ON` (SDL3 is used if installed,
otherwise fetched).

```sh
leyenda-viewer [--page N] [--zoom F] [--fit-width] [--find TEXT] [--outline] [--layers] [--screenshot out.png] file.pdf
```

It responds to touch (pinch, drag, double tap, swipe, press and hold to select) as well as mouse and keyboard.
`examples/viewer/android/build.sh` packages it as an Android APK (arm64).

### MCP server for AI assistants

[`examples/ai-tools`](examples/ai-tools/mcp.c) builds `leyenda-mcp`, a [Model Context Protocol](https://modelcontextprotocol.io)
server over stdio that gives an AI assistant read-only access to the PDF files named on its command line (files, or
folders of them), with the library's tools for AI agents (`lp_tools_json`, `lp_tool_call`) and `list_documents`.
In a client's configuration:

```json
{ "mcpServers": { "pdf": { "command": "/path/to/leyenda-mcp", "args": ["/path/to/documents"] } } }
```

## Building

CMake 3.24+, a C++20 compiler (Clang, GCC or MSVC), warnings as errors; for x86 and x86-64 targets also
[NASM](https://www.nasm.us) (or Yasm), on `PATH` or given as `CMAKE_ASM_NASM_COMPILER`. Third-party components are
fetched at configure time from pinned releases verified by SHA-256 (see [third_party](third_party/README.md)).

```sh
cmake --preset release && cmake --build --preset release
ctest --test-dir build/release
build/release/tools/render-cli/leyenda-render file.pdf --page 1 --width 2000 --threads 8 --out page.png
```

| Option | Default | |
|---|---|---|
| `LEYENDA_TESTS` | top-level | Unit tests |
| `LEYENDA_TOOLS` | top-level | `leyenda-render` |
| `LEYENDA_FUZZ` | `OFF` | libFuzzer targets (Clang) |
| `LEYENDA_VIEWER` | `OFF` | Example viewer (SDL3) |
| `LEYENDA_AI_TOOLS` | top-level | `leyenda-mcp` |
| `LEYENDA_KOTLIN` | `OFF` | `libleyendapdf_jni` for the Kotlin bindings (needs a JDK) |
| `LEYENDA_SANITIZE` | empty | e.g. `address,undefined`; also the `asan` preset |
| `LEYENDA_WERROR` | `ON` | Warnings as errors |
| `LEYENDA_INSTALL` | `ON` | Install rules, CMake package and pkg-config file |
| `LEYENDA_DOTNET` | `OFF` | Tests of the .NET bindings (.NET 10 SDK, shared build) |
| `BUILD_SHARED_LIBS` | `OFF` | `libleyendapdf` as a shared library |
| `LEYENDA_REQUIRE_JPEG_SIMD` | `ON` | On x86 and x86-64, fail to configure without NASM; `OFF` builds the JPEG decoder without SIMD |

`cmake --install build/release --prefix /opt/leyendapdf` installs the header, the library (a static build gives
one archive with everything it uses), a CMake package and a pkg-config file:

```cmake
find_package(LeyendaPDF REQUIRED)
target_link_libraries(app PRIVATE LeyendaPDF::leyendapdf)
```

As a subproject (`add_subdirectory` or `FetchContent`), the cache variable `LEYENDA_SUBSTITUTE_FONT_DIR` names
the directory of the substitute fonts, to ship with the app and pass as `lp_context_options.font_dir`.

## License

[MIT](LICENSE). Copyright SECURE CODE METADYNAMICS SL. Third-party notices are in [third_party](third_party/README.md).
