<!-- SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
     SPDX-License-Identifier: MIT -->
# Kotlin bindings

Kotlin access to LeyendaPDF for Android and desktop JVMs, package `com.securecmd.leyendapdf`: the Kotlin classes
in [`src/main/kotlin`](src/main/kotlin/com/securecmd/leyendapdf) over `libleyendapdf_jni`, a JNI library with the C
library linked in. The API uses no Android classes.

- `Context`, `Document`, `Page`, `Text`, `Layers`, `View` and `CancelToken` are `AutoCloseable`; close them, or use
  `use { }`. After `close()` a call throws `IllegalStateException`; the native handle is released when calls in
  progress on other threads have returned.
- Failures throw `LeyendaException` with a `Status` (the C API's `lp_status`) and the library's message.
- Pages are numbered from 0, as in the C API (the tools for AI agents number them from 1 in their JSON).
- Documents, pages and text objects may be used from several threads at once. Loaded pages, their text and views
  keep the document alive.
- Lists (links, annotations, attachments, form fields, fonts, structure, images, text characters and blocks) are
  plain Kotlin data.

Covered: version; contexts with a disk cache of page images; opening files, byte arrays, file descriptors (`openFd`,
for Android's `ParcelFileDescriptor`) and `DocumentReader`s, with a password; document information, metadata, XMP,
fingerprint, repair report, file state and viewer preferences; page labels and boxes; outline, links and named
destinations with their actions; layers with their panel, configurations and intents, applied when rendering;
annotations and their attached files, document attachments; form fields and the form report (XFA and scripts);
fonts; the logical structure; search with snippets, chunks and the tools for AI agents; page loading by render
intent and annotation filter, dropped content and page problems, images, rendering (fitted, a region, or into a
direct `ByteBuffer`; night, paper tint, darker text, contrast, levels of grey with dither, colour panel); page text
(plain, Markdown, JSON, snippets, find, characters, blocks, fonts, hit testing, words, selection quads, marked
content); tiled views for scrolling, zooming viewers (tiles copied into direct `ByteBuffer`s for texture upload,
evictions, draw lists, a wake listener, statistics and tile states); editing (ink annotations added, restyled
and removed; markup annotations of every kind added and changed; annotation comments set; pages arranged, deleted, moved, duplicated, rotated, extracted and inserted (blank, ruled, or from another document; documents merged); margins beyond a page; standard and custom stamps, image stamps and stickers added, moved and resized; text boxes, typewriter text and callouts with alignment; replaced and inserted text; tape, hidden and shown; files attached at a point; annotations put in layers; bookmarks added, changed, moved and deleted; comments and form values exported and imported as XFDF; edit generations, incremental saves to a path or a file descriptor); signing (PAdES baseline B-B in two steps, B-T time-stamps, B-LT validation data, B-LTA document time-stamps, sessions stored and resumed, the AGE signature policy, certification signatures, visible signatures with text, image and rotation on chosen pages or a page added, checks before signing); certificate summaries (holder, tax identifier, validity, key, uses); signature containers (ASiC-S, ASiC-E) read and their signatures checked; with cancellation, and progress while a document opens and a page loads.

```kotlin
import com.securecmd.leyendapdf.*

Context().use { ctx ->
    ctx.open("manual.pdf").use { doc ->
        println("${doc.pageCount} pages, ${doc.metadata("Title")}")
        doc.search("valve").forEach { println("page ${it.page}: ${it.snippet}") }
        doc.loadPage(0).use { page ->
            val bitmap = page.render(1200)          // RGBA, bitmap.width x bitmap.height
            page.text().use { println(it.markdown()) }
        }
    }
}
```

On Android, `Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888).copyPixelsFromBuffer(ByteBuffer.wrap(bitmap.pixels))`
takes the default `PixelFormat.RGBA_PREMULTIPLIED` as it is.

## Android archive

```sh
bindings/kotlin/build-aar.sh      # build/kotlin/leyendapdf-<version>.aar
```

The script needs the Android SDK and NDK, CMake, NASM (for `x86_64`), `kotlinc` and a JDK 17 or later (see its header for the
variables it reads). It builds `libleyendapdf_jni.so` for `arm64-v8a`, `armeabi-v7a` and `x86_64` (minimum API
level 24) and checks that the classes convert to DEX. The archive does not bundle the Kotlin standard library:
the application provides it.

## Desktop

```sh
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release -DLEYENDA_KOTLIN=ON
cmake --build build/release --target leyendapdf_jni
kotlinc bindings/kotlin/src/main/kotlin -d leyendapdf.jar
```

`LEYENDA_KOTLIN` needs the JNI headers of a JDK (`JAVA_HOME`). The library is loaded with
`System.loadLibrary("leyendapdf_jni")` (from `java.library.path`), or from the path in the system property
`leyendapdf.library`. With `LEYENDA_TESTS`, a JDK and `kotlinc`, the test `leyenda_kotlin` runs
[`src/test/kotlin/LeyendaTest.kt`](src/test/kotlin/LeyendaTest.kt).
