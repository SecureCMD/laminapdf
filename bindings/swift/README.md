<!--
SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
SPDX-License-Identifier: MIT
-->
# LeyendaPDF for Swift

Swift bindings for the LeyendaPDF C API, for macOS 13 and iOS 16 or later. The package has two parts:

- `CLeyendaPDF`: the static C library as an XCFramework (macOS arm64 and x86_64, iOS arm64, iOS simulator
  arm64 and x86_64), with the C header and a module map.
- `LeyendaPDF`: Swift classes over it: `Context`, `Document`, `Page`, `Text`, `Layers`, `View`, `CancelToken`,
  value types for results, and `LeyendaError` for failures.

The bindings cover the whole C API:

- Context: threads, substitute fonts, the image cache, and a disk cache of page images with its usage and
  clearing.
- Opening: by path or URL, from a file descriptor, from `Data`, or from a read function; with a password, a cancel token and a progress handler.
- Document: information, metadata, XMP, fingerprint, page labels and the page for a label, page boxes, stored thumbnails,
  outline, named destinations, attachments, form fields and the form report (XFA, scripts), signatures,
  fonts, logical structure, layers, the repair report, viewer preferences (page layout, page mode,
  reading direction), and whether the file changed since it was opened.
- Pages: loading for an intent (view, print, export) with an annotation filter, rendering whole or by
  region with a layer state and a look (night, paper tint, darker text, contrast, levels of grey with
  dither, colour panel), links with hit testing, annotations with their attached files, images, and the
  content left out by limits or by damage.
- Text: plain, Markdown, JSON, characters, blocks, fonts, hit testing, words, selection quads, marked
  content, find and snippets; document search and chunks.
- Editing: ink annotations (pen and highlighter, pen pressure) added, restyled and removed, pages
  arranged, deleted, moved, duplicated, rotated, extracted and inserted (blank, ruled, or from another
  document; documents merged), margins beyond a page, standard and custom stamps, image stamps and
  stickers, text boxes, typewriter text and callouts with alignment, replaced and inserted text, tape
  (hidden and shown), files attached at a point, annotations in layers, bookmarks added, changed, moved and deleted, comments and form values as XFDF,
  undo and redo, edit generations, and
  incremental saves to a path or a descriptor.
- Signing: PAdES baseline B-B in two steps (the bytes to sign out, the signature value in), B-T time-stamps,
  B-LT validation data and B-LTA document time-stamps (requests out, replies in), sessions stored
  and resumed, the AGE signature policy, certification signatures, visible signatures (text from a template,
  image, rotation, chosen pages or a page added), checks before signing; certificate summaries (holder, tax identifier, validity, key, uses).
- Signature containers (ASiC-S, ASiC-E): data objects, manifests, and signatures with their checks, level,
  certificates and the objects they cover.
- View: tiles for a scrolling, zooming viewer with page previews, a wake callback, the draw list, evicted
  tiles, the disk cache, statistics and per-tile state.
- The tools for AI agents.

Pages are numbered from 0, as in the C API. The tools for AI agents (`Leyenda.toolsJSON()`,
`Document.callTool`) number pages from 1 in their JSON arguments and results.

Documents and pages may be used from several threads at once; a `Text` from one thread at a time. Calls on a
`View` are serialised; its wake callback runs on a render thread. Lists of
links, annotations and attachments, and `Layers`, stay valid after their page or document is closed. Every
object is released when it is deinitialised, or earlier by `close()`.

## Building the XCFramework

Requires Xcode, CMake and Ninja (and nasm for JPEG SIMD in the x86_64 slices). From the repository root:

```sh
bindings/swift/build-xcframework.sh
```

This writes `bindings/swift/CLeyendaPDF.xcframework`; the intermediate builds go to `build/swift`. Set
`SLICES="macos"` to build only for macOS. Then run the tests:

```sh
cd bindings/swift && swift test
```

## Adding the package

In Xcode, add `bindings/swift` as a local package (File > Add Package Dependencies > Add Local), or in a
`Package.swift`:

```swift
.package(path: "path/to/leyendapdf/bindings/swift"),
// in the target:
.product(name: "LeyendaPDF", package: "LeyendaPDF"),
```

## Example

```swift
import LeyendaPDF

let context = try Context()
let document = try Document(context: context, url: fileURL, password: nil)
print(try document.info().pageCount, try document.metadata("Title") ?? "")

let page = try document.page(0)
let bitmap = try page.render(width: 1200)          // RGBA, premultiplied alpha
let image = bitmap.cgImage                          // CGImage on Apple platforms

let text = try page.text()
print(try text.markdown())
for hit in try document.search("valve") { print(hit.page, hit.snippet) }

let links = try page.links()
if let i = links.hit(x: 120, y: 400), let target = links[i].action?.page { print("go to", target) }

let layers = try document.layers()
try layers.setVisible(0, false)
let withoutFirstLayer = try page.render(width: 1200, layers: layers)
```
