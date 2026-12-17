<!--
SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
SPDX-License-Identifier: MIT
-->
# LaminaPDF for Swift

Swift bindings for the LaminaPDF C API, for macOS 13 and iOS 16 or later. The package has two parts:

- `CLaminaPDF`: the static C library as an XCFramework (macOS arm64 and x86_64, iOS arm64, iOS simulator
  arm64 and x86_64), with the C header and a module map.
- `LaminaPDF`: Swift classes over it: `Context`, `Document`, `Page`, `Text`, `CancelToken`, value types for
  results, and `LaminaError` for failures.

Pages are numbered from 0, as in the C API. The tools for AI agents (`Lamina.toolsJSON()`,
`Document.callTool`) number pages from 1 in their JSON arguments and results.

Documents and pages may be used from several threads at once; a `Text` from one thread at a time. Every
object is released when it is deinitialised, or earlier by `close()`.

## Building the XCFramework

Requires Xcode, CMake and Ninja (and nasm for JPEG SIMD in the x86_64 slices). From the repository root:

```sh
bindings/swift/build-xcframework.sh
```

This writes `bindings/swift/CLaminaPDF.xcframework`; the intermediate builds go to `build/swift`. Set
`SLICES="macos"` to build only for macOS. Then run the tests:

```sh
cd bindings/swift && swift test
```

## Adding the package

In Xcode, add `bindings/swift` as a local package (File > Add Package Dependencies > Add Local), or in a
`Package.swift`:

```swift
.package(path: "path/to/laminapdf/bindings/swift"),
// in the target:
.product(name: "LaminaPDF", package: "LaminaPDF"),
```

## Example

```swift
import LaminaPDF

let context = try Context()
let document = try Document(context: context, url: fileURL, password: nil)
print(try document.info().pageCount, try document.metadata("Title") ?? "")

let page = try document.page(0)
let bitmap = try page.render(width: 1200)          // RGBA, premultiplied alpha
let image = bitmap.cgImage                          // CGImage on Apple platforms

let text = try page.text()
print(try text.markdown())
for hit in try document.search("valve") { print(hit.page, hit.snippet) }
```
